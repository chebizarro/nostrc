/* Transport-neutral NIP-42 client session (nostrc-090as); see
 * nostr-auth-session.h. Also home of the AUTH event template and verifier
 * shared with the NostrRelay session (relay_auth.c). */
#include "nostr-auth-session.h"

#include "auth-private.h"
#include "nostr-event.h"
#include "nostr-kinds.h"
#include "nostr-tag.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- shared helpers ---------------------------------------------------- */

const char *nostr_auth_tag_value(const NostrEvent *ev, const char *key, size_t *count) {
    const char *value = NULL;
    *count = 0;
    size_t n = ev && ev->tags ? nostr_tags_size(ev->tags) : 0;
    for (size_t i = 0; i < n; i++) {
        NostrTag *tag = nostr_tags_get(ev->tags, i);
        const char *k = tag ? nostr_tag_get_key(tag) : NULL;
        if (k && strcmp(k, key) == 0) {
            if (!(*count)++) value = nostr_tag_get_value(tag);
        }
    }
    return value;
}

/* Equal, or equal but for one trailing '/'. */
static bool same_relay_url(const char *a, const char *b) {
    if (!a || !b) return false;
    size_t la = strlen(a), lb = strlen(b);
    if (la && a[la - 1] == '/') la--;
    if (lb && b[lb - 1] == '/') lb--;
    return la == lb && strncmp(a, b, la) == 0;
}

const char *nostr_auth_event_problem(const NostrEvent *ev, const char *url,
                                     const char *challenge, const char *expected_pubkey,
                                     char id_out[65]) {
    if (!ev) return "no event";
    if (ev->kind != NOSTR_KIND_CLIENT_AUTHENTICATION) return "not kind 22242";
    if (nostr_event_validate(ev, id_out) != NOSTR_EVENT_VALIDATION_OK)
        return "invalid id or signature";
    size_t n = 0;
    const char *relay = nostr_auth_tag_value(ev, "relay", &n);
    if (n != 1 || !same_relay_url(relay, url)) return "relay tag does not name this relay";
    const char *ch = nostr_auth_tag_value(ev, "challenge", &n);
    if (n != 1 || !ch || !challenge || strcmp(ch, challenge) != 0)
        return "challenge tag does not answer the current challenge";
    int64_t now = (int64_t)time(NULL);
    if (ev->created_at > now + NOSTR_AUTH_MAX_SKEW_SECONDS ||
        ev->created_at < now - NOSTR_AUTH_MAX_SKEW_SECONDS)
        return "created_at too far from now";
    if (expected_pubkey && (!ev->pubkey || strcmp(ev->pubkey, expected_pubkey) != 0))
        return "signed by another pubkey";
    return NULL;
}

NostrEvent *nostr_auth_template_new(const char *url, const char *challenge, uint64_t nonce,
                                    const char *expected_pubkey) {
    if (!url || !challenge) return NULL;
    NostrEvent *ev = nostr_event_new();
    if (!ev) return NULL;
    ev->kind = NOSTR_KIND_CLIENT_AUTHENTICATION;
    ev->created_at = (int64_t)time(NULL);
    char nonce_text[32];
    snprintf(nonce_text, sizeof(nonce_text), "%llu", (unsigned long long)nonce);
    nostr_event_set_tags(ev, nostr_tags_new(3, nostr_tag_new("relay", url, NULL),
                                            nostr_tag_new("challenge", challenge, NULL),
                                            nostr_tag_new("nonce", nonce_text, NULL)));
    nostr_event_set_content(ev, "");
    if (expected_pubkey) nostr_event_set_pubkey(ev, expected_pubkey);
    if (!ev->tags || !ev->content || (expected_pubkey && !ev->pubkey)) {
        nostr_event_free(ev);
        return NULL;
    }
    return ev;
}

/* ---- the session --------------------------------------------------------- */

typedef struct {
    char *key;
    char *reason; /* NULL: reported already, only the retry is pending */
} AuthHold;

/* AUTH events of this connection dropped before their OK, remembered so a
 * late OK is recognised as ours (the most recent ones). */
#define SUPERSEDED_IDS 8

struct NostrAuthSession {
    char *url;
    NostrRelayAuthPolicy policy;
    unsigned flags;
    /* identity */
    bool enabled;
    uint64_t identity_generation;
    char *expected_pubkey;
    /* the current connection */
    uint64_t connection_generation;
    uint64_t auth_generation;
    NostrRelayAuthState state;
    char *challenge;
    bool demanded;          /* a refusal waits for this challenge's AUTH */
    bool authenticated;     /* some AUTH of this connection was accepted */
    unsigned rejections;
    uint64_t attempt;       /* last attempt token; the one being signed while SIGNING */
    char *template_json;    /* SIGNING: the template of attempt */
    char nonce[32];         /* SIGNING: the template's nonce */
    char event_id[65];      /* SENT: the AUTH awaiting its OK; then the last answered */
    char superseded[SUPERSEDED_IDS][65];
    unsigned n_superseded;  /* ring: total ever stored on this connection */
    AuthHold *holds;
    size_t n_holds, cap_holds;
    /* resolutions not yet taken: queue[head..len) */
    NostrAuthResolution *queue;
    size_t head, len, cap;
};

static char *dup_nullable(const char *s) { return s ? strdup(s) : NULL; }

static bool same_nullable(const char *a, const char *b) {
    return (!a && !b) || (a && b && strcmp(a, b) == 0);
}

static bool is_current(const NostrAuthSession *s, uint64_t connection_generation) {
    return connection_generation == 0 || connection_generation == s->connection_generation;
}

static bool in_flight(const NostrAuthSession *s) {
    return s->state == NOSTR_RELAY_AUTH_STATE_SIGNING || s->state == NOSTR_RELAY_AUTH_STATE_SENT;
}

static void clear_holds(NostrAuthSession *s) {
    for (size_t i = 0; i < s->n_holds; i++) {
        free(s->holds[i].key);
        free(s->holds[i].reason);
    }
    s->n_holds = 0;
}

static void clear_queue(NostrAuthSession *s) {
    for (size_t i = s->head; i < s->len; i++) nostr_auth_resolution_clear(&s->queue[i]);
    s->head = s->len = 0;
}

/* Takes ownership of @key and @reason. */
static void enqueue(NostrAuthSession *s, NostrAuthHoldAction action, char *key, char *reason,
                    const char *detail) {
    if (s->head > 0 && s->len == s->cap) {
        memmove(s->queue, s->queue + s->head, (s->len - s->head) * sizeof(*s->queue));
        s->len -= s->head;
        s->head = 0;
    }
    if (s->len == s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 4;
        NostrAuthResolution *grown = realloc(s->queue, cap * sizeof(*grown));
        if (!grown) {
            free(key);
            free(reason);
            return;
        }
        s->queue = grown;
        s->cap = cap;
    }
    s->queue[s->len++] = (NostrAuthResolution) {
        .action = action,
        .key = key,
        .reason = reason,
        .detail = action == NOSTR_AUTH_HOLD_REPORT ? dup_nullable(detail) : NULL,
    };
}

/* Every hold ends: RETRY after an accepted AUTH, REPORT otherwise. */
static void resolve_holds(NostrAuthSession *s, NostrAuthHoldAction action, const char *detail) {
    for (size_t i = 0; i < s->n_holds; i++)
        enqueue(s, action, s->holds[i].key, s->holds[i].reason, detail);
    s->n_holds = 0;
}

static bool hold(NostrAuthSession *s, const char *key, const char *reason) {
    for (size_t i = 0; i < s->n_holds; i++) {
        if (strcmp(s->holds[i].key, key) != 0) continue;
        if (reason) { /* the latest refusal is the one to report */
            char *copy = strdup(reason);
            if (!copy) return false;
            free(s->holds[i].reason);
            s->holds[i].reason = copy;
        }
        return true;
    }
    if (s->n_holds == s->cap_holds) {
        size_t cap = s->cap_holds ? s->cap_holds * 2 : 4;
        AuthHold *grown = realloc(s->holds, cap * sizeof(*grown));
        if (!grown) return false;
        s->holds = grown;
        s->cap_holds = cap;
    }
    char *k = strdup(key);
    char *r = dup_nullable(reason);
    if (!k || (reason && !r)) {
        free(k);
        free(r);
        return false;
    }
    s->holds[s->n_holds++] = (AuthHold) { .key = k, .reason = r };
    return true;
}

/* Forgets the attempt being signed or sent: its token no longer matches. A
 * sent AUTH's id is kept so its late OK is not mistaken for another one. */
static void drop_attempt(NostrAuthSession *s) {
    if (s->state == NOSTR_RELAY_AUTH_STATE_SENT && s->event_id[0])
        memcpy(s->superseded[s->n_superseded++ % SUPERSEDED_IDS], s->event_id, 65);
    s->attempt++;
    free(s->template_json);
    s->template_json = NULL;
    s->nonce[0] = '\0';
    s->event_id[0] = '\0';
}

/* Starts an attempt if the session allows one: an enabled identity, a
 * challenge not yet attempted and, ON_DEMAND, a refusal waiting for it. */
static uint64_t maybe_start(NostrAuthSession *s) {
    if (!s->enabled || !s->challenge || s->state != NOSTR_RELAY_AUTH_STATE_CHALLENGED) return 0;
    if (s->policy == NOSTR_RELAY_AUTH_ON_DEMAND && !s->demanded) return 0;
    uint64_t attempt = s->attempt + 1;
    NostrEvent *ev = nostr_auth_template_new(s->url, s->challenge, attempt, s->expected_pubkey);
    char *json = ev ? nostr_event_serialize_compact(ev) : NULL;
    nostr_event_free(ev);
    s->demanded = false;
    if (!json) {
        s->state = NOSTR_RELAY_AUTH_STATE_FAILED;
        resolve_holds(s, NOSTR_AUTH_HOLD_REPORT, "could not build the AUTH event");
        return 0;
    }
    s->attempt = attempt;
    free(s->template_json);
    s->template_json = json;
    snprintf(s->nonce, sizeof(s->nonce), "%llu", (unsigned long long)attempt);
    s->event_id[0] = '\0';
    s->state = NOSTR_RELAY_AUTH_STATE_SIGNING;
    return attempt;
}

NostrAuthSession *nostr_auth_session_new(const char *relay_url, NostrRelayAuthPolicy policy,
                                         unsigned flags) {
    if (!relay_url) return NULL;
    NostrAuthSession *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->url = strdup(relay_url);
    if (!s->url) {
        free(s);
        return NULL;
    }
    s->policy = policy;
    s->flags = flags;
    s->state = NOSTR_RELAY_AUTH_STATE_NONE;
    return s;
}

void nostr_auth_session_free(NostrAuthSession *s) {
    if (!s) return;
    clear_holds(s);
    clear_queue(s);
    free(s->holds);
    free(s->queue);
    free(s->template_json);
    free(s->challenge);
    free(s->expected_pubkey);
    free(s->url);
    free(s);
}

uint64_t nostr_auth_session_set_identity(NostrAuthSession *s, bool enabled,
                                         uint64_t identity_generation,
                                         const char *expected_pubkey) {
    if (!s) return 0;
    if (s->enabled == enabled && s->identity_generation == identity_generation &&
        same_nullable(s->expected_pubkey, expected_pubkey))
        return 0;
    char *pubkey = dup_nullable(expected_pubkey);
    if (expected_pubkey && !pubkey) enabled = false; /* never sign as an unchecked key */
    free(s->expected_pubkey);
    s->expected_pubkey = pubkey;
    s->enabled = enabled;
    s->identity_generation = identity_generation;
    /* An attempt of the old identity, signing or awaiting its OK, is forgotten. */
    if (in_flight(s)) {
        drop_attempt(s);
        s->state = NOSTR_RELAY_AUTH_STATE_CHALLENGED;
    }
    if (!enabled) {
        s->demanded = false;
        resolve_holds(s, NOSTR_AUTH_HOLD_REPORT, "AUTH is not enabled for this relay");
        return 0;
    }
    if (s->n_holds) s->demanded = true; /* answer them under the new identity */
    return maybe_start(s);
}

uint64_t nostr_auth_session_new_connection(NostrAuthSession *s) {
    if (!s) return 0;
    s->attempt++; /* any attempt of the old connection is stale */
    free(s->template_json);
    s->template_json = NULL;
    free(s->challenge);
    s->challenge = NULL;
    s->connection_generation++;
    s->auth_generation++;
    s->state = NOSTR_RELAY_AUTH_STATE_NONE;
    s->demanded = false;
    s->authenticated = false;
    s->rejections = 0;
    s->event_id[0] = '\0';
    s->n_superseded = 0;
    clear_holds(s);
    clear_queue(s);
    return s->connection_generation;
}

uint64_t nostr_auth_session_challenge(NostrAuthSession *s, uint64_t connection_generation,
                                      const char *challenge) {
    if (!s || !is_current(s, connection_generation) || !challenge || !*challenge) return 0;
    if (s->challenge && strcmp(s->challenge, challenge) == 0) return 0;
    char *copy = strdup(challenge);
    if (!copy) return 0;
    free(s->challenge);
    s->challenge = copy;
    s->auth_generation++;
    if (in_flight(s)) drop_attempt(s); /* it answers the old challenge */
    s->state = NOSTR_RELAY_AUTH_STATE_CHALLENGED;
    if (s->n_holds) s->demanded = true;
    return maybe_start(s);
}

NostrAuthRefusal nostr_auth_session_refused(NostrAuthSession *s, uint64_t connection_generation,
                                            const char *key, const char *reason,
                                            uint64_t *attempt_out) {
    if (attempt_out) *attempt_out = 0;
    if (!s) return NOSTR_AUTH_REFUSAL_REPORT;
    if (!is_current(s, connection_generation)) return NOSTR_AUTH_REFUSAL_STALE;
    if (!key || !s->enabled || !reason ||
        strncmp(reason, NOSTR_AUTH_REQUIRED_PREFIX, sizeof(NOSTR_AUTH_REQUIRED_PREFIX) - 1) != 0)
        return NOSTR_AUTH_REFUSAL_REPORT;
    switch (s->state) {
    case NOSTR_RELAY_AUTH_STATE_ACCEPTED: /* the identity is not enough */
    case NOSTR_RELAY_AUTH_STATE_REJECTED: /* held until a new challenge */
    case NOSTR_RELAY_AUTH_STATE_FAILED:
        return NOSTR_AUTH_REFUSAL_REPORT;
    case NOSTR_RELAY_AUTH_STATE_SIGNING:
    case NOSTR_RELAY_AUTH_STATE_SENT:
        return hold(s, key, reason) ? NOSTR_AUTH_REFUSAL_HELD : NOSTR_AUTH_REFUSAL_REPORT;
    case NOSTR_RELAY_AUTH_STATE_CHALLENGED: {
        if (!hold(s, key, reason)) return NOSTR_AUTH_REFUSAL_REPORT;
        s->demanded = true;
        uint64_t attempt = maybe_start(s);
        if (attempt_out) *attempt_out = attempt;
        return NOSTR_AUTH_REFUSAL_HELD; /* a failed start already resolved it */
    }
    case NOSTR_RELAY_AUTH_STATE_NONE:
        break;
    }
    bool report_now = (s->flags & NOSTR_AUTH_SESSION_REPORT_UNCHALLENGED) != 0;
    if (!hold(s, key, report_now ? NULL : reason)) return NOSTR_AUTH_REFUSAL_REPORT;
    s->demanded = true;
    return report_now ? NOSTR_AUTH_REFUSAL_REPORT_RETRY_PENDING : NOSTR_AUTH_REFUSAL_HELD;
}

char *nostr_auth_session_attempt_template(const NostrAuthSession *s, uint64_t attempt) {
    if (!s || !attempt || attempt != s->attempt || s->state != NOSTR_RELAY_AUTH_STATE_SIGNING ||
        !s->template_json)
        return NULL;
    return strdup(s->template_json);
}

bool nostr_auth_session_signed(NostrAuthSession *s, uint64_t attempt,
                               const char *signed_event_json, const char *error_message,
                               char event_id_out[65]) {
    if (event_id_out) event_id_out[0] = '\0';
    if (!s || !attempt || attempt != s->attempt || s->state != NOSTR_RELAY_AUTH_STATE_SIGNING)
        return false; /* stale: dropped or superseded */
    char id[65] = "";
    char why[256] = "";
    if (!signed_event_json) {
        snprintf(why, sizeof(why), "%s",
                 error_message && *error_message ? error_message : "signer refused");
    } else {
        NostrEvent *ev = nostr_event_new();
        const char *problem = NULL;
        if (!ev || nostr_event_deserialize_signed(ev, signed_event_json, NULL) !=
                       NOSTR_EVENT_VALIDATION_OK)
            problem = "signed AUTH event did not parse";
        if (!problem)
            problem = nostr_auth_event_problem(ev, s->url, s->challenge, s->expected_pubkey, id);
        if (!problem) {
            size_t count = 0;
            const char *nonce = nostr_auth_tag_value(ev, "nonce", &count);
            if (count != 1 || !nonce || strcmp(nonce, s->nonce) != 0)
                problem = "signer did not preserve the attempt nonce";
        }
        if (!problem && ev->content && *ev->content) problem = "content is not empty";
        nostr_event_free(ev);
        if (problem) snprintf(why, sizeof(why), "invalid AUTH event: %s", problem);
    }
    free(s->template_json);
    s->template_json = NULL;
    if (why[0]) {
        s->state = NOSTR_RELAY_AUTH_STATE_FAILED;
        s->event_id[0] = '\0';
        resolve_holds(s, NOSTR_AUTH_HOLD_REPORT, why);
        return false;
    }
    s->state = NOSTR_RELAY_AUTH_STATE_SENT;
    memcpy(s->event_id, id, sizeof(s->event_id));
    if (event_id_out) memcpy(event_id_out, id, 65);
    return true;
}

static bool is_superseded(const NostrAuthSession *s, const char *event_id) {
    unsigned n = s->n_superseded < SUPERSEDED_IDS ? s->n_superseded : SUPERSEDED_IDS;
    for (unsigned i = 0; i < n; i++)
        if (strcmp(s->superseded[i], event_id) == 0) return true;
    return false;
}

NostrAuthOkMatch nostr_auth_session_ok(NostrAuthSession *s, uint64_t connection_generation,
                                       const char *event_id, bool ok, const char *reason) {
    if (!s || !is_current(s, connection_generation) || !event_id || !*event_id)
        return NOSTR_AUTH_OK_NOT_OURS;
    if (s->state != NOSTR_RELAY_AUTH_STATE_SENT || strcmp(s->event_id, event_id) != 0)
        return is_superseded(s, event_id) ? NOSTR_AUTH_OK_SUPERSEDED : NOSTR_AUTH_OK_NOT_OURS;
    if (ok) {
        s->state = NOSTR_RELAY_AUTH_STATE_ACCEPTED;
        s->authenticated = true;
        resolve_holds(s, NOSTR_AUTH_HOLD_RETRY, NULL);
        return NOSTR_AUTH_OK_ACCEPTED;
    }
    s->state = NOSTR_RELAY_AUTH_STATE_REJECTED;
    s->rejections++;
    resolve_holds(s, NOSTR_AUTH_HOLD_REPORT, reason && *reason ? reason : "relay refused AUTH");
    return NOSTR_AUTH_OK_REJECTED;
}

bool nostr_auth_session_fail(NostrAuthSession *s, const char *why) {
    if (!s) return false;
    bool pending = false;
    if (in_flight(s)) {
        drop_attempt(s);
        s->state = NOSTR_RELAY_AUTH_STATE_FAILED;
        pending = true;
    }
    if (s->n_holds) {
        resolve_holds(s, NOSTR_AUTH_HOLD_REPORT, why);
        pending = true;
    }
    s->demanded = false;
    return pending;
}

bool nostr_auth_session_pop_resolution(NostrAuthSession *s, NostrAuthResolution *out) {
    if (!s || !out || s->head == s->len) return false;
    *out = s->queue[s->head++];
    if (s->head == s->len) s->head = s->len = 0;
    return true;
}

void nostr_auth_resolution_clear(NostrAuthResolution *r) {
    if (!r) return;
    free(r->key);
    free(r->reason);
    free(r->detail);
    r->key = r->reason = r->detail = NULL;
}

NostrRelayAuthState nostr_auth_session_get_state(const NostrAuthSession *s) {
    return s ? s->state : NOSTR_RELAY_AUTH_STATE_NONE;
}
uint64_t nostr_auth_session_get_connection_generation(const NostrAuthSession *s) {
    return s ? s->connection_generation : 0;
}
uint64_t nostr_auth_session_get_auth_generation(const NostrAuthSession *s) {
    return s ? s->auth_generation : 0;
}
const char *nostr_auth_session_get_challenge(const NostrAuthSession *s) {
    return s ? s->challenge : NULL;
}
bool nostr_auth_session_in_flight(const NostrAuthSession *s) { return s && in_flight(s); }
bool nostr_auth_session_is_authenticated(const NostrAuthSession *s) {
    return s && s->authenticated;
}
unsigned nostr_auth_session_get_rejections(const NostrAuthSession *s) {
    return s ? s->rejections : 0;
}
bool nostr_auth_session_is_held(const NostrAuthSession *s, const char *key) {
    if (!s) return false;
    if (!key) return s->n_holds > 0;
    for (size_t i = 0; i < s->n_holds; i++)
        if (strcmp(s->holds[i].key, key) == 0) return true;
    return false;
}
