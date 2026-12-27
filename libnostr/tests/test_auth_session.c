/* nostrc-090as: the transport-neutral NIP-42 session (nostr-auth-session.h).
 * Pure state machine: no sockets, threads or sleeps. Signing uses a fixed
 * test key over the session's own template. */
#include "nostr-auth-session.h"
#include "nostr-event.h"
#include "nostr-keys.h"
#include "nostr-tag.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
    abort(); \
} } while (0)

#define URL "wss://relay.test.invalid"
#define SK "0000000000000000000000000000000000000000000000000000000000000003"
#define REQUIRED "auth-required: sign in"

typedef enum { SIGN_OK, SIGN_DROP_NONCE, SIGN_WRONG_CHALLENGE, SIGN_CONTENT, SIGN_BAD_SIG } SignMode;

static const char *tag_of(NostrEvent *ev, const char *key) {
    NostrTags *tags = nostr_event_get_tags(ev);
    for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
        NostrTag *tag = nostr_tags_get(tags, i);
        if (strcmp(nostr_tag_get_key(tag), key) == 0) return nostr_tag_get_value(tag);
    }
    return NULL;
}

/* Signs @session's template for @attempt with SK, altered per @mode. */
static char *sign_attempt(NostrAuthSession *session, uint64_t attempt, SignMode mode) {
    char *template_json = nostr_auth_session_attempt_template(session, attempt);
    CHECK(template_json);
    NostrEvent *ev = nostr_event_new();
    CHECK(nostr_event_deserialize_compact(ev, template_json, NULL) == 1);
    free(template_json);
    CHECK(nostr_event_get_kind(ev) == 22242);
    CHECK(strcmp(tag_of(ev, "relay"), URL) == 0);
    CHECK(strcmp(tag_of(ev, "challenge"), nostr_auth_session_get_challenge(session)) == 0);
    CHECK(tag_of(ev, "nonce"));
    if (mode == SIGN_DROP_NONCE || mode == SIGN_WRONG_CHALLENGE) {
        char *relay = strdup(tag_of(ev, "relay"));
        char *challenge = strdup(mode == SIGN_WRONG_CHALLENGE ? "other" : tag_of(ev, "challenge"));
        char *nonce = strdup(tag_of(ev, "nonce"));
        if (mode == SIGN_DROP_NONCE)
            nostr_event_set_tags(ev, nostr_tags_new(2, nostr_tag_new("relay", relay, NULL),
                                                    nostr_tag_new("challenge", challenge, NULL)));
        else
            nostr_event_set_tags(ev, nostr_tags_new(3, nostr_tag_new("relay", relay, NULL),
                                                    nostr_tag_new("challenge", challenge, NULL),
                                                    nostr_tag_new("nonce", nonce, NULL)));
        free(relay);
        free(challenge);
        free(nonce);
    }
    if (mode == SIGN_CONTENT) nostr_event_set_content(ev, "not empty");
    CHECK(nostr_event_sign(ev, SK) == 0);
    char *json = nostr_event_serialize_compact(ev);
    nostr_event_free(ev);
    CHECK(json);
    if (mode == SIGN_BAD_SIG) {
        char *sig = strstr(json, "\"sig\":\"");
        CHECK(sig);
        sig += strlen("\"sig\":\"");
        *sig = *sig == '0' ? '1' : '0';
    }
    return json;
}

/* Signs and hands back @attempt; returns the AUTH id to answer. */
static void send_auth(NostrAuthSession *session, uint64_t attempt, char id[65]) {
    char *json = sign_attempt(session, attempt, SIGN_OK);
    CHECK(nostr_auth_session_signed(session, attempt, json, NULL, id));
    free(json);
    CHECK(strlen(id) == 64);
    CHECK(nostr_auth_session_get_state(session) == NOSTR_RELAY_AUTH_STATE_SENT);
}

static void expect_resolution(NostrAuthSession *session, NostrAuthHoldAction action,
                              const char *key, const char *reason, const char *detail_part) {
    NostrAuthResolution r;
    CHECK(nostr_auth_session_pop_resolution(session, &r));
    CHECK(r.action == action);
    CHECK(strcmp(r.key, key) == 0);
    CHECK(reason ? (r.reason && strcmp(r.reason, reason) == 0) : !r.reason);
    if (detail_part) CHECK(r.detail && strstr(r.detail, detail_part));
    if (action == NOSTR_AUTH_HOLD_RETRY) CHECK(!r.detail);
    nostr_auth_resolution_clear(&r);
}

static void expect_no_resolution(NostrAuthSession *session) {
    NostrAuthResolution r;
    CHECK(!nostr_auth_session_pop_resolution(session, &r));
}

static NostrAuthSession *session_new(NostrRelayAuthPolicy policy, unsigned flags) {
    NostrAuthSession *session = nostr_auth_session_new(URL, policy, flags);
    CHECK(session);
    CHECK(nostr_auth_session_set_identity(session, true, 7, NULL) == 0);
    CHECK(nostr_auth_session_new_connection(session) == 1);
    return session;
}

/* ON_DEMAND: a challenge alone signs nothing; the refusal does, once; OK
 * true resolves every hold RETRY; a refusal after acceptance is reported. */
static void test_accept(void) {
    NostrAuthSession *s = session_new(NOSTR_RELAY_AUTH_ON_DEMAND, NOSTR_AUTH_SESSION_DEFAULT);
    CHECK(nostr_auth_session_challenge(s, 0, "c1") == 0);
    CHECK(nostr_auth_session_get_state(s) == NOSTR_RELAY_AUTH_STATE_CHALLENGED);
    CHECK(nostr_auth_session_refused(s, 0, "sub", "blocked: no", NULL) == NOSTR_AUTH_REFUSAL_REPORT);
    uint64_t attempt = 0;
    CHECK(nostr_auth_session_refused(s, 0, "sub", REQUIRED, &attempt) == NOSTR_AUTH_REFUSAL_HELD);
    CHECK(attempt);
    CHECK(nostr_auth_session_get_state(s) == NOSTR_RELAY_AUTH_STATE_SIGNING);
    uint64_t second = 1;
    CHECK(nostr_auth_session_refused(s, 0, "event", REQUIRED, &second) == NOSTR_AUTH_REFUSAL_HELD);
    CHECK(second == 0); /* joins the attempt in flight */
    CHECK(nostr_auth_session_is_held(s, "sub") && nostr_auth_session_is_held(s, "event"));
    char id[65];
    send_auth(s, attempt, id);
    CHECK(nostr_auth_session_ok(s, 0, "00", true, NULL) == NOSTR_AUTH_OK_NOT_OURS);
    CHECK(nostr_auth_session_ok(s, 0, id, true, "") == NOSTR_AUTH_OK_ACCEPTED);
    CHECK(nostr_auth_session_is_authenticated(s));
    CHECK(!nostr_auth_session_is_held(s, NULL));
    expect_resolution(s, NOSTR_AUTH_HOLD_RETRY, "sub", REQUIRED, NULL);
    expect_resolution(s, NOSTR_AUTH_HOLD_RETRY, "event", REQUIRED, NULL);
    expect_no_resolution(s);
    /* The retried request refused again: the identity is not enough. */
    CHECK(nostr_auth_session_refused(s, 0, "sub", REQUIRED, &attempt) == NOSTR_AUTH_REFUSAL_REPORT);
    CHECK(attempt == 0);
    /* A new challenge allows one more AUTH, still only on demand. */
    CHECK(nostr_auth_session_challenge(s, 0, "c2") == 0);
    CHECK(nostr_auth_session_is_authenticated(s));
    CHECK(nostr_auth_session_refused(s, 0, "sub", REQUIRED, &attempt) == NOSTR_AUTH_REFUSAL_HELD);
    CHECK(attempt);
    nostr_auth_session_free(s);
}

/* OK false: held refusals are reported with the relay's reason; the
 * rejection is held for this challenge. */
static void test_reject(void) {
    NostrAuthSession *s = session_new(NOSTR_RELAY_AUTH_ON_DEMAND, NOSTR_AUTH_SESSION_DEFAULT);
    nostr_auth_session_challenge(s, 0, "c1");
    uint64_t attempt = 0;
    CHECK(nostr_auth_session_refused(s, 0, "sub", REQUIRED, &attempt) == NOSTR_AUTH_REFUSAL_HELD);
    char id[65];
    send_auth(s, attempt, id);
    CHECK(nostr_auth_session_ok(s, 0, id, false, "restricted: not a member") == NOSTR_AUTH_OK_REJECTED);
    CHECK(nostr_auth_session_get_rejections(s) == 1);
    CHECK(!nostr_auth_session_is_authenticated(s));
    expect_resolution(s, NOSTR_AUTH_HOLD_REPORT, "sub", REQUIRED, "restricted: not a member");
    expect_no_resolution(s);
    CHECK(nostr_auth_session_ok(s, 0, id, true, NULL) == NOSTR_AUTH_OK_NOT_OURS);
    CHECK(nostr_auth_session_refused(s, 0, "sub", REQUIRED, &attempt) == NOSTR_AUTH_REFUSAL_REPORT);
    CHECK(attempt == 0);
    nostr_auth_session_free(s);
}

/* Before any challenge: REPORT_UNCHALLENGED reports now and retries once
 * after a later challenge's accepted AUTH; the default holds until a
 * challenge or the caller's fail(). */
static void test_unchallenged(void) {
    NostrAuthSession *s = session_new(NOSTR_RELAY_AUTH_ON_DEMAND, NOSTR_AUTH_SESSION_REPORT_UNCHALLENGED);
    uint64_t attempt = 1;
    CHECK(nostr_auth_session_refused(s, 0, "sub", REQUIRED, &attempt) ==
          NOSTR_AUTH_REFUSAL_REPORT_RETRY_PENDING);
    CHECK(attempt == 0 && nostr_auth_session_is_held(s, "sub"));
    attempt = nostr_auth_session_challenge(s, 0, "late");
    CHECK(attempt);
    char id[65];
    send_auth(s, attempt, id);
    CHECK(nostr_auth_session_ok(s, 0, id, true, NULL) == NOSTR_AUTH_OK_ACCEPTED);
    expect_resolution(s, NOSTR_AUTH_HOLD_RETRY, "sub", NULL, NULL);
    nostr_auth_session_free(s);

    s = session_new(NOSTR_RELAY_AUTH_ON_DEMAND, NOSTR_AUTH_SESSION_DEFAULT);
    CHECK(nostr_auth_session_refused(s, 0, "event", REQUIRED, &attempt) == NOSTR_AUTH_REFUSAL_HELD);
    CHECK(attempt == 0);
    CHECK(nostr_auth_session_fail(s, NULL));
    expect_resolution(s, NOSTR_AUTH_HOLD_REPORT, "event", REQUIRED, NULL);
    CHECK(!nostr_auth_session_fail(s, "again")); /* nothing pending */
    nostr_auth_session_free(s);
}

/* Local verification: every bad signature fails the attempt (FAILED, held)
 * and reports the holds; nothing is to be sent. */
static void test_verification(void) {
    const SignMode bad[] = { SIGN_DROP_NONCE, SIGN_WRONG_CHALLENGE, SIGN_CONTENT, SIGN_BAD_SIG };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        NostrAuthSession *s = session_new(NOSTR_RELAY_AUTH_ON_DEMAND, NOSTR_AUTH_SESSION_DEFAULT);
        nostr_auth_session_challenge(s, 0, "c1");
        uint64_t attempt = 0;
        nostr_auth_session_refused(s, 0, "sub", REQUIRED, &attempt);
        char *json = sign_attempt(s, attempt, bad[i]);
        char id[65] = "x";
        CHECK(!nostr_auth_session_signed(s, attempt, json, NULL, id));
        CHECK(id[0] == '\0');
        free(json);
        CHECK(nostr_auth_session_get_state(s) == NOSTR_RELAY_AUTH_STATE_FAILED);
        expect_resolution(s, NOSTR_AUTH_HOLD_REPORT, "sub", REQUIRED, "invalid AUTH event");
        CHECK(nostr_auth_session_refused(s, 0, "sub", REQUIRED, NULL) == NOSTR_AUTH_REFUSAL_REPORT);
        nostr_auth_session_free(s);
    }
    /* Expected pubkey: another key's signature is refused. */
    NostrAuthSession *s = nostr_auth_session_new(URL, NOSTR_RELAY_AUTH_ON_DEMAND, 0);
    char *other = nostr_key_get_public("0000000000000000000000000000000000000000000000000000000000000004");
    nostr_auth_session_set_identity(s, true, 1, other);
    free(other);
    nostr_auth_session_challenge(s, 0, "c1");
    uint64_t attempt = 0;
    nostr_auth_session_refused(s, 0, "sub", REQUIRED, &attempt);
    char *json = sign_attempt(s, attempt, SIGN_OK);
    CHECK(!nostr_auth_session_signed(s, attempt, json, NULL, NULL));
    free(json);
    expect_resolution(s, NOSTR_AUTH_HOLD_REPORT, "sub", REQUIRED, "another pubkey");
    nostr_auth_session_free(s);
    /* The signer refused. */
    s = session_new(NOSTR_RELAY_AUTH_ON_DEMAND, 0);
    nostr_auth_session_challenge(s, 0, "c1");
    nostr_auth_session_refused(s, 0, "sub", REQUIRED, &attempt);
    CHECK(!nostr_auth_session_signed(s, attempt, NULL, "user declined", NULL));
    expect_resolution(s, NOSTR_AUTH_HOLD_REPORT, "sub", REQUIRED, "user declined");
    nostr_auth_session_free(s);
}

/* Generations: a new challenge drops the attempt for the old one (and
 * re-answers the holds), a new connection forgets everything, frames of an
 * earlier connection change nothing. */
static void test_generations(void) {
    NostrAuthSession *s = session_new(NOSTR_RELAY_AUTH_ON_DEMAND, 0);
    nostr_auth_session_challenge(s, 0, "c1");
    uint64_t old_attempt = 0;
    nostr_auth_session_refused(s, 0, "sub", REQUIRED, &old_attempt);
    char *old_json = sign_attempt(s, old_attempt, SIGN_OK);
    CHECK(nostr_auth_session_challenge(s, 0, "c1") == 0); /* same challenge: nothing */
    uint64_t attempt = nostr_auth_session_challenge(s, 0, "c2");
    CHECK(attempt && attempt != old_attempt);
    CHECK(!nostr_auth_session_attempt_template(s, old_attempt));
    CHECK(!nostr_auth_session_signed(s, old_attempt, old_json, NULL, NULL));
    free(old_json);
    expect_no_resolution(s);
    CHECK(nostr_auth_session_get_state(s) == NOSTR_RELAY_AUTH_STATE_SIGNING);
    char id[65];
    send_auth(s, attempt, id);
    /* A sent AUTH dropped before its OK: the late OK is recognised, inert. */
    char dropped[65];
    memcpy(dropped, id, sizeof(dropped));
    attempt = nostr_auth_session_challenge(s, 0, "c3");
    CHECK(attempt);
    CHECK(nostr_auth_session_ok(s, 0, dropped, true, NULL) == NOSTR_AUTH_OK_SUPERSEDED);
    CHECK(nostr_auth_session_get_state(s) == NOSTR_RELAY_AUTH_STATE_SIGNING);
    CHECK(!nostr_auth_session_is_authenticated(s));
    expect_no_resolution(s);
    send_auth(s, attempt, id);
    CHECK(nostr_auth_session_fail(s, "write failed"));
    expect_resolution(s, NOSTR_AUTH_HOLD_REPORT, "sub", REQUIRED, "write failed");
    CHECK(nostr_auth_session_ok(s, 0, id, true, NULL) == NOSTR_AUTH_OK_SUPERSEDED);
    expect_no_resolution(s);
    uint64_t gen = nostr_auth_session_get_connection_generation(s);
    CHECK(nostr_auth_session_new_connection(s) == gen + 1);
    CHECK(nostr_auth_session_get_state(s) == NOSTR_RELAY_AUTH_STATE_NONE);
    CHECK(!nostr_auth_session_is_held(s, NULL));
    CHECK(nostr_auth_session_ok(s, 0, id, true, NULL) == NOSTR_AUTH_OK_NOT_OURS);
    expect_no_resolution(s);
    CHECK(nostr_auth_session_refused(s, gen, "sub", REQUIRED, NULL) == NOSTR_AUTH_REFUSAL_STALE);
    CHECK(nostr_auth_session_challenge(s, gen, "c3") == 0);
    CHECK(!nostr_auth_session_get_challenge(s));
    nostr_auth_session_free(s);
}

/* Identity: a change drops the attempt in flight and re-answers the holds;
 * disabling reports them; ON_CHALLENGE signs at once. */
static void test_identity(void) {
    NostrAuthSession *s = session_new(NOSTR_RELAY_AUTH_ON_DEMAND, 0);
    nostr_auth_session_challenge(s, 0, "c1");
    uint64_t attempt = 0;
    nostr_auth_session_refused(s, 0, "sub", REQUIRED, &attempt);
    CHECK(nostr_auth_session_set_identity(s, true, 7, NULL) == 0); /* unchanged */
    uint64_t next = nostr_auth_session_set_identity(s, true, 8, NULL);
    CHECK(next && next != attempt);
    CHECK(nostr_auth_session_set_identity(s, false, 8, NULL) == 0);
    CHECK(nostr_auth_session_get_state(s) == NOSTR_RELAY_AUTH_STATE_CHALLENGED);
    expect_resolution(s, NOSTR_AUTH_HOLD_REPORT, "sub", REQUIRED, "not enabled");
    CHECK(nostr_auth_session_refused(s, 0, "sub", REQUIRED, NULL) == NOSTR_AUTH_REFUSAL_REPORT);
    nostr_auth_session_free(s);

    s = session_new(NOSTR_RELAY_AUTH_ON_CHALLENGE, 0);
    attempt = nostr_auth_session_challenge(s, 0, "c1");
    CHECK(attempt);
    CHECK(nostr_auth_session_fail(s, "write failed"));
    CHECK(nostr_auth_session_get_state(s) == NOSTR_RELAY_AUTH_STATE_FAILED);
    CHECK(!nostr_auth_session_attempt_template(s, attempt));
    nostr_auth_session_free(s);
}

int main(void) {
    test_accept();
    test_reject();
    test_unchallenged();
    test_verification();
    test_generations();
    test_identity();
    printf("auth session: ok\n");
    return 0;
}
