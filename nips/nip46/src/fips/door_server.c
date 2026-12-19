#include "door.h"
#include "nip46_reply_sink_internal.h"

#include <nostr-event.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CONNECTIONS 36
#define SUBSCRIPTIONS 20
#define RECENT 4096 /* 240 seconds at 16/s plus burst. */
#define SKEW 120
#define RATE "rate-limited: too many requests in flight"
#define BAD_SIGNATURE "invalid: bad signature"
#define WRONG_KIND "blocked: this is a NIP-46 signer, not a relay"
#define PING_MS 60000
#define PONG_MS 30000
#define MAX_OUTSTANDING (CONNECTIONS * 8u + 64u)
#define PAIRED_RESERVE 32u
#define BAD_SIGNATURE_LIMIT 3

const DoorLimits door_default_limits = {
    .connections = 32, .reserved = 4, .per_peer = 4, .pairing = 2,
    .subs = SUBSCRIPTIONS, .inflight = 8, .held = 64,
    .prove_ms = 10000, .reserve_prove_ms = 2000, .grace_ms = 3000,
    .hold_ms = 120000, .request_ms = 300000
};

typedef NostrNip46FipsListener Server;
typedef struct Request Request;
typedef struct Conn Conn;
/* Sinks may outlive the server. They hold only this small guard after stop. */
typedef struct {
    pthread_mutex_t mu;
    atomic_uint refs;
    Server *server;
} Guard;

typedef struct {
    char id[DOOR_SUB_MAX + 1], author[65];
    int64_t since;
    uint64_t generation;
} Sub;

/* Thousandths of a token; refill rates are tokens per second. */
typedef struct { int64_t tokens, updated; } Bucket;

struct Conn {
    Server *server;
    DoorWake wake;
    unsigned slot, inflight, nproof, pairing, bad_signatures;
    bool used, closing, ready, reserved, paired, reserved_waiting;
    int fd;
    int64_t born, prove_until;
    Bucket unproven;
    char peer[FIPS_NPUB_MAX];
    char proof[SUBSCRIPTIONS][65];
    Sub subs[SUBSCRIPTIONS];
};

struct Request {
    Guard *guard;
    Request *next;
    Conn *source;
    NostrNip46ReplySink *sink;
    char author[65], peer[FIPS_NPUB_MAX];
    char *reply;
    size_t len;
    int64_t expires, hold_until, created;
    uint64_t sequence;
    uint32_t targets[CONNECTIONS];
    bool linked, cancelled, accepted, held, pairing, dispatching, deferred;
    NostrNip46FipsAdmission classification;
    bool classified;
};

struct NostrNip46FipsListener {
    Guard *guard;
    pthread_cond_t detached;
    pthread_t accept_worker;
    pthread_attr_t connection_attr;
    DoorWake wake;
    fips_listener *listener;
    int listen_fd, replacement_fd;
    int64_t replacement_until;
    char replacement_peer[FIPS_NPUB_MAX];
    bool stopping;
    NostrNip46FipsIngress ingress;
    void *data;
    DoorLimits limits;
    Conn conns[CONNECTIONS];
    unsigned workers, pending, cursor, outstanding;
    struct { char id[65]; int64_t until; } recent[RECENT];
    Bucket paired_budget, unproven_budget;
    uint64_t sequence;
    Request *requests;
};

static int64_t now(Server *s)
{
    return s->limits.now ? s->limits.now(s->limits.clock_data) : door_now();
}

static time_t wall(Server *s)
{
    return s->limits.wall ? s->limits.wall(s->limits.clock_data) : time(NULL);
}

static void guard_unref(Guard *g)
{
    if (atomic_fetch_sub_explicit(&g->refs, 1, memory_order_acq_rel) != 1) return;
    pthread_mutex_destroy(&g->mu);
    free(g);
}

static bool proved(const Conn *c, const char *author)
{
    for (unsigned i = 0; i < c->nproof; ++i)
        if (!strcmp(c->proof[i], author)) return true;
    return false;
}

static uint32_t matching(const Conn *c, const Request *q, int allowance)
{
    uint32_t mask = 0;
    if (!c->used || !c->ready || c->closing || (c->reserved && !c->paired) ||
        strcmp(c->peer, q->peer) || !proved(c, q->author)) return 0;
    for (unsigned i = 0; i < c->server->limits.subs; ++i) {
        const Sub *sub = &c->subs[i];
        if (sub->id[0] && !strcmp(sub->author, q->author) &&
            (q->created >= sub->since || (allowance && q->created >= sub->since - allowance)))
            mask |= UINT32_C(1) << i;
    }
    return mask;
}

static bool has_targets(const Request *q)
{
    for (unsigned i = 0; i < CONNECTIONS; ++i) if (q->targets[i]) return true;
    return false;
}

static void replay(Conn *c)
{
    Server *s = c->server;
    for (Request *q = s->requests; q; q = q->next)
        if (q->reply && q->held && !q->cancelled && !q->accepted && now(s) < q->hold_until)
            q->targets[c->slot] |= matching(c, q, 60);
    door_wake_signal(&c->wake);
}

static void end_pairing(Request *q)
{
    Conn *c = q->source;
    if (!c || !q->pairing) return;
    q->pairing = false;
    if (--c->pairing == 0 && !c->paired) {
        --c->server->pending;
        door_wake_signal(&c->wake);
    }
}

/* The list owns a sink ref. Transfer that ref to the retirement list under
 * the guard and settle it outside the guard. An in-progress write holds its
 * own ref and will discard a cancelled frame (or close on a partial write). */
static void retire(Server *s, Request **link, Request **retired)
{
    Request *q = *link;
    *link = q->next;
    q->next = *retired;
    *retired = q;
    q->linked = false;
    for (unsigned i = 0; i < CONNECTIONS; ++i)
        if (q->targets[i]) door_wake_signal(&s->conns[i].wake);
    free(q->reply);
    q->reply = NULL; /* An outstanding frame owns its encoded bytes. */
    --s->outstanding;
    if (q->source) {
        --q->source->inflight;
        end_pairing(q);
        q->source = NULL;
    }
}

static void settle(Request *retired)
{
    while (retired) {
        Request *q = retired;
        retired = q->next;
        if (q->accepted) nostr_nip46_reply_sink_finish(q->sink, 1);
        else nostr_nip46_reply_sink_cancel(q->sink);
        nostr_nip46_reply_sink_unref(q->sink);
    }
}

/* Reap deadlines, returns earliest remaining deadline for the accept poll.
 * A reply becomes held when all of its original targets disappear without a
 * completed write. Held age is measured from response production, not retry. */
static int64_t reap(Server *s, Request **retired)
{
    int64_t t = now(s), next = INT64_MAX;
    unsigned held = 0;
    for (Request **p = &s->requests; *p;) {
        Request *q = *p;
        bool targets = has_targets(q);
        if (q->cancelled || (q->accepted && !targets) ||
            (q->reply ? q->hold_until <= t : q->expires <= t)) {
            retire(s, p, retired);
            continue;
        }
        if (q->reply && !q->dispatching && !q->deferred && !q->accepted && !targets && !q->held) {
            q->held = true;
            for (unsigned i = 0; i < CONNECTIONS; ++i) {
                q->targets[i] = matching(&s->conns[i], q, 60);
                if (q->targets[i]) door_wake_signal(&s->conns[i].wake);
            }
        }
        if (q->held && !q->accepted) ++held;
        int64_t deadline = q->reply ? q->hold_until : q->expires;
        if (deadline < next) next = deadline;
        p = &q->next;
    }
    while (held > s->limits.held) {
        Request **old = NULL;
        for (Request **p = &s->requests; *p; p = &(*p)->next)
            if ((*p)->held && !(*p)->accepted && (!old || (*p)->sequence < (*old)->sequence)) old = p;
        retire(s, old, retired);
        --held;
    }
    return next;
}

/* A synchronous reply is staged until ingress has returned and the source
 * can prove its author. Use live matching before falling back to held replay. */
static void target_reply(Server *s, Request *q)
{
    for (unsigned i = 0; i < CONNECTIONS; ++i) {
        q->targets[i] = matching(&s->conns[i], q, 0);
        if (q->targets[i]) door_wake_signal(&s->conns[i].wake);
    }
}

static int enqueue(void *arg, NostrNip46ReplySink *sink, char *json, size_t len,
    NostrNip46CancelHandle *cancel)
{
    (void)sink;
    Request *q = arg;
    json_t *ev = door_parse(json, len);
    json_t *stamp = json_object_get(ev, "created_at");
    bool valid = json_is_integer(stamp) && json_integer_value(stamp) >= 0;
    int64_t created = json_integer_value(stamp);
    json_decref(ev);
    if (!valid) return -1;
    Guard *g = q->guard;
    Request *retired = NULL;
    pthread_mutex_lock(&g->mu);
    Server *s = g->server;
    if (!s || s->stopping || !q->linked || q->cancelled || now(s) >= q->expires ||
        nostr_nip46_cancel_handle_is_cancelled(cancel)) {
        pthread_mutex_unlock(&g->mu);
        return -1;
    }
    q->reply = json;
    q->len = len;
    q->created = created;
    q->hold_until = now(s) + s->limits.hold_ms;
    q->sequence = ++s->sequence;
    if (!q->dispatching && !q->deferred) target_reply(s, q);
    (void)reap(s, &retired);
    door_wake_signal(&s->wake);
    pthread_mutex_unlock(&g->mu);
    settle(retired);
    return 0;
}

static void cancel_request(void *arg)
{
    Request *q = arg;
    Guard *g = q->guard;
    pthread_mutex_lock(&g->mu);
    q->cancelled = true;
    end_pairing(q);
    Server *s = g->server;
    if (s && q->linked) {
        door_wake_signal(&s->wake);
        for (unsigned i = 0; i < CONNECTIONS; ++i)
            if (q->targets[i]) door_wake_signal(&s->conns[i].wake);
    }
    pthread_mutex_unlock(&g->mu);
}

static void finish_request(void *arg, int accepted)
{
    if (!accepted) { cancel_request(arg); return; }
    Request *q = arg;
    pthread_mutex_lock(&q->guard->mu);
    end_pairing(q);
    pthread_mutex_unlock(&q->guard->mu);
}

static void destroy_request(void *arg)
{
    Request *q = arg;
    free(q->reply);
    guard_unref(q->guard);
    free(q);
}

static Request *new_request(Conn *c, const char *author)
{
    static const NostrNip46ReplySinkOps ops = {
        .enqueue = enqueue, .cancel = cancel_request, .destroy = destroy_request,
        .max_event_bytes = DOOR_EVENT_MAX
    };
    Server *s = c->server;
    Request *q = calloc(1, sizeof *q);
    if (!q) return NULL;
    q->guard = s->guard;
    atomic_fetch_add_explicit(&q->guard->refs, 1, memory_order_relaxed);
    q->sink = nip46_reply_sink_new(&ops, q, finish_request);
    if (!q->sink) { destroy_request(q); return NULL; }
    memcpy(q->author, author, sizeof q->author);
    memcpy(q->peer, c->peer, sizeof q->peer);
    q->source = c;
    q->expires = now(s) + s->limits.request_ms;
    q->next = s->requests;
    q->linked = true;
    s->requests = q;
    ++c->inflight;
    ++s->outstanding;
    nostr_nip46_reply_sink_ref(q->sink); /* ingress worker */
    door_wake_signal(&s->wake);
    return q;
}

typedef struct {
    DoorFrame frame;
    Request *reply;
    uint32_t sub_bit;
    unsigned sub_index;
    uint64_t sub_generation;
    Request *ingress;
    char *event;
    size_t event_len;
    bool event_message, close_after;
} Output;

static void clear_output(Output *out)
{
    door_frame_clear(&out->frame);
    if (out->reply) nostr_nip46_reply_sink_unref(out->reply->sink);
    if (out->ingress) nostr_nip46_reply_sink_unref(out->ingress->sink);
    free(out->event);
    *out = (Output){0};
}

static int text(Output *out, Nip46Ws *ws, json_t *msg)
{
    return door_text(&out->frame, ws, msg, door_now() + DOOR_WRITE_MS);
}

static int notice(Output *out, Nip46Ws *ws, const char *reason)
{
    return text(out, ws, json_pack("[s,s]", "NOTICE", reason));
}

static int ok(Output *out, Nip46Ws *ws, const char *id, const char *reason)
{
    return text(out, ws, json_pack("[s,s,b,s]", "OK", id, !reason, reason ? reason : ""));
}

static void clear_sub(Conn *c, unsigned i)
{
    c->subs[i].id[0] = 0;
    ++c->subs[i].generation;
    for (Request *q = c->server->requests; q; q = q->next)
        q->targets[c->slot] &= ~(UINT32_C(1) << i);
    door_wake_signal(&c->server->wake);
}

static int subscription(Conn *c, Nip46Ws *ws, Output *out, json_t *msg, bool remove)
{
    const char *id, *author = NULL;
    int64_t since = 0;
    if (!door_subscription(msg, remove, &id, &author, &since))
        return notice(out, ws, remove ? "invalid: not a NIP-01 message" : "invalid: REQ");
    Server *s = c->server;
    pthread_mutex_lock(&s->guard->mu);
    unsigned i = 0, free_slot = s->limits.subs;
    for (; i < s->limits.subs; ++i) {
        if (!strcmp(c->subs[i].id, id)) break;
        if (!c->subs[i].id[0] && free_slot == s->limits.subs) free_slot = i;
    }
    if (i < s->limits.subs) clear_sub(c, i);
    else i = free_slot;
    if (!remove && i < s->limits.subs) {
        strcpy(c->subs[i].id, id);
        memcpy(c->subs[i].author, author, 65);
        c->subs[i].since = since;
        replay(c);
    }
    pthread_mutex_unlock(&s->guard->mu);
    if (remove) return 0;
    return text(out, ws, i < s->limits.subs ? json_pack("[s,s]", "EOSE", id) :
        json_pack("[s,s,s]", "CLOSED", id, "error: too many subscriptions"));
}

static void refill(Bucket *b, int64_t t, int64_t rate, int64_t burst)
{
    int64_t elapsed = t - b->updated;
    if (elapsed <= 0) return;
    b->tokens += (elapsed > 2000 ? 2000 : elapsed) * rate;
    if (b->tokens > burst) b->tokens = burst;
    b->updated = t;
}

/* Check again after verification: concurrent workers can admit requests
 * while this worker is outside the guard. */
static bool request_capacity(const Conn *c)
{
    const Server *s = c->server;
    return c->inflight < s->limits.inflight &&
        s->outstanding < MAX_OUTSTANDING - (c->paired ? 0 : PAIRED_RESERVE);
}

static bool take_token(Conn *c)
{
    Server *s = c->server;
    if (!request_capacity(c)) return false;
    int64_t t = now(s);
    Bucket *global = c->paired ? &s->paired_budget : &s->unproven_budget;
    refill(global, t, c->paired ? 12 : 4, c->paired ? 24000 : 8000);
    if (!c->paired) refill(&c->unproven, t, 2, 4000);
    if (global->tokens < 1000 || (!c->paired && c->unproven.tokens < 1000)) return false;
    global->tokens -= 1000;
    if (!c->paired) c->unproven.tokens -= 1000;
    return true;
}

static bool duplicate(Server *s, const char *id)
{
    int64_t t = now(s);
    for (unsigned i = 0; i < RECENT; ++i)
        if (s->recent[i].until > t && !strcmp(s->recent[i].id, id)) return true;
    unsigned i = s->cursor++ % RECENT;
    memcpy(s->recent[i].id, id, 65);
    s->recent[i].until = t + 2 * SKEW * 1000;
    return false;
}

static int request(Conn *c, Nip46Ws *ws, Output *out, json_t *obj)
{
    Server *s = c->server;
    const char *id = door_string(json_object_get(obj, "id"));
    out->event_message = true;
    pthread_mutex_lock(&s->guard->mu);
    bool waiting = c->reserved_waiting;
    out->close_after = c->reserved && !c->paired && !waiting;
    pthread_mutex_unlock(&s->guard->mu);
    if (!door_hex(id, 64)) return notice(out, ws, "invalid: not a NIP-01 message");
    /* A later EVENT cannot replace the deferred first EVENT as reserved proof. */
    if (waiting) return ok(out, ws, id, RATE);
    if (json_integer_value(json_object_get(obj, "kind")) != 24133)
        return ok(out, ws, id, WRONG_KIND);
    json_t *stamp = json_object_get(obj, "created_at");
    int64_t created = json_integer_value(stamp), t = wall(s);
    if (!json_is_integer(stamp) || created < t - SKEW || created > t + SKEW)
        return ok(out, ws, id, "invalid: created_at too far from now");
    pthread_mutex_lock(&s->guard->mu);
    bool allowed = !s->stopping && !c->closing && take_token(c);
    pthread_mutex_unlock(&s->guard->mu);
    if (!allowed) return ok(out, ws, id, RATE);
    char *event = json_dumps(obj, JSON_COMPACT);
    if (!event) return ENOMEM;
    size_t len = strlen(event);
    NostrEvent *ev = NULL;
    if (nostr_nip46_event_verify(event, len, &ev) != NOSTR_NIP46_EVENT_VERIFIED) {
        free(event);
        pthread_mutex_lock(&s->guard->mu);
        if (!c->paired && ++c->bad_signatures >= BAD_SIGNATURE_LIMIT) out->close_after = true;
        pthread_mutex_unlock(&s->guard->mu);
        return ok(out, ws, id, BAD_SIGNATURE);
    }
    pthread_mutex_lock(&s->guard->mu);
    const char *reason = NULL;
    if (s->stopping || c->closing || !request_capacity(c)) reason = RATE;
    else if (duplicate(s, id)) reason = "duplicate: already taken";
    else {
        const char *author = nostr_event_get_pubkey(ev);
        const char *cipher = nostr_event_get_content(ev);
        if (c->nproof == SUBSCRIPTIONS && !proved(c, author)) out->close_after = true;
        else if (cipher && !strstr(cipher, "?iv=")) {
            out->ingress = new_request(c, author);
            if (!out->ingress) reason = RATE;
        }
    }
    pthread_mutex_unlock(&s->guard->mu);
    nostr_event_free(ev);
    if (out->ingress) { out->event = event; out->event_len = len; }
    else free(event);
    return ok(out, ws, id, reason);
}

static bool nip01_prefix(const char *p, size_t n)
{
    size_t i = 0;
    while (i < n && p[i] && strchr(" \t\r\n", p[i])) ++i;
    if (i == n || p[i++] != '[') return false;
    while (i < n && p[i] && strchr(" \t\r\n", p[i])) ++i;
    return i < n && p[i] == '"';
}

static int message(Conn *c, Nip46Ws *ws, Output *out, const void *data, size_t len)
{
    if (!nip01_prefix(data, len)) return notice(out, ws, "invalid: not a NIP-01 message");
    json_t *msg = door_parse(data, len);
    const char *verb = door_string(json_array_get(msg, 0));
    int rc;
    if (!verb) rc = notice(out, ws, "invalid: not a NIP-01 message");
    else if (!strcmp(verb, "REQ") || !strcmp(verb, "CLOSE"))
        rc = subscription(c, ws, out, msg, !strcmp(verb, "CLOSE"));
    else if (!strcmp(verb, "EVENT") && json_array_size(msg) == 2)
        rc = request(c, ws, out, json_array_get(msg, 1));
    else if (!strcmp(verb, "AUTH") && json_array_size(msg) == 2) {
        const char *id = door_string(json_object_get(json_array_get(msg, 1), "id"));
        rc = door_hex(id, 64) ? ok(out, ws, id, NULL) : notice(out, ws, "invalid: not a NIP-01 message");
    } else if (!strcmp(verb, "EVENT") || !strcmp(verb, "AUTH")) {
        rc = notice(out, ws, "invalid: not a NIP-01 message");
    } else {
        char reason[80];
        snprintf(reason, sizeof reason, "unsupported: %s", strlen(verb) <= 64 ? verb : "message type");
        rc = notice(out, ws, reason);
    }
    json_decref(msg);
    return rc;
}

static bool alive(Conn *c);

/* Apply the host's final decision under the guard. */
static bool apply_admission(Conn *c, Request *q, NostrNip46FipsAdmission admission)
{
    Server *s = c->server;
    q->deferred = false;
    if (admission == NOSTR_NIP46_FIPS_NOT_FOR_US) {
        q->cancelled = true;
        return c->reserved && !c->paired;
    }
    bool new_proof = !proved(c, q->author);
    if (new_proof && c->nproof == SUBSCRIPTIONS) return true;
    if (admission == NOSTR_NIP46_FIPS_ADMITTED_PAIRED) {
        if (!c->paired && c->pairing) --s->pending;
        c->paired = true;
    } else if (admission == NOSTR_NIP46_FIPS_ADMITTED_UNPAIRED && !c->paired &&
               q->linked && nip46_reply_sink_live_context(q->sink, enqueue)) {
        if (c->reserved || (!c->pairing && s->pending >= s->limits.pairing)) return true;
        q->pairing = true;
        if (!c->pairing++) ++s->pending;
    }
    if (c->reserved && !c->paired) return true;
    if (new_proof) memcpy(c->proof[c->nproof++], q->author, sizeof q->author);
    if (q->reply) target_reply(s, q);
    return false;
}

static bool classification_live(Request *q)
{
    return q->linked && q->source && !q->accepted && !q->cancelled && alive(q->source) &&
        now(q->source->server) < q->expires && nip46_reply_sink_live_context(q->sink, enqueue);
}

const char *nostr_nip46_fips_reply_peer(NostrNip46ReplySink *sink)
{
    Request *q = nip46_reply_sink_live_context(sink, enqueue);
    return q ? q->peer : NULL;
}

void nostr_nip46_fips_classify(NostrNip46ReplySink *sink, NostrNip46FipsAdmission admission)
{
    if (admission != NOSTR_NIP46_FIPS_NOT_FOR_US &&
        admission != NOSTR_NIP46_FIPS_ADMITTED_PAIRED &&
        admission != NOSTR_NIP46_FIPS_ADMITTED_UNPAIRED &&
        admission != NOSTR_NIP46_FIPS_ADMITTED_REPLY_ONLY) return;
    Request *q = nip46_reply_sink_live_context(sink, enqueue);
    if (!q) return;
    Guard *g = q->guard;
    pthread_mutex_lock(&g->mu);
    if ((q->dispatching || q->deferred) && !q->classified && classification_live(q)) {
        q->classified = true;
        q->classification = admission;
        if (q->deferred) {
            Conn *c = q->source;
            c->reserved_waiting = false;
            if (apply_admission(c, q, admission)) {
                c->closing = true;
                door_wake_signal(&c->wake);
            } else if (!q->cancelled) replay(c);
            door_wake_signal(&c->server->wake);
        }
    }
    pthread_mutex_unlock(&g->mu);
}

/* Run ingress after the full OK write, outside the guard. The owner may
 * classify before ingress returns; only DEFERRED commits that decision. */
static void dispatch(Conn *c, Output *out)
{
    Server *s = c->server;
    Request *q = out->ingress;
    if (!out->event_message) return;
    pthread_mutex_lock(&s->guard->mu);
    bool live = q && q->linked && !q->cancelled && !s->stopping && !c->closing;
    if (live) q->dispatching = true;
    pthread_mutex_unlock(&s->guard->mu);
    NostrNip46FipsAdmission result = live ? s->ingress(out->event, out->event_len,
        c->peer, q->sink, s->data) : NOSTR_NIP46_FIPS_NOT_FOR_US;
    bool fail = false;
    pthread_mutex_lock(&s->guard->mu);
    if (q) {
        q->dispatching = false;
        if (!alive(c)) {
            result = NOSTR_NIP46_FIPS_NOT_FOR_US;
            out->close_after = true;
        }
        switch (result) {
        case NOSTR_NIP46_FIPS_ADMITTED_DEFERRED:
            q->deferred = true;
            if (q->classified && classification_live(q)) {
                out->close_after = apply_admission(c, q, q->classification);
            } else if (out->close_after && c->reserved) {
                c->reserved_waiting = true;
                out->close_after = false;
            }
            break;
        case NOSTR_NIP46_FIPS_ADMITTED_PAIRED:
            out->close_after = apply_admission(c, q, result);
            break;
        default:
            if (apply_admission(c, q, result)) out->close_after = true;
            break;
        }
        fail = q->cancelled;
        if (out->close_after) c->closing = true;
        door_wake_signal(&s->wake);
    }
    if (!out->close_after) replay(c);
    pthread_mutex_unlock(&s->guard->mu);
    if (fail) nostr_nip46_reply_sink_cancel(q->sink);
}

/* Matching and queue ownership are guarded; frame encoding uses the worker's
 * codec only. At most one copy of a queued reply is active on this worker. */
static int prepare_reply(Conn *c, Nip46Ws *ws, Output *out)
{
    Server *s = c->server;
    Request *best = NULL;
    unsigned slot = c->slot;
    for (Request *q = s->requests; q; q = q->next)
        if (q->targets[slot] && !q->cancelled && now(s) < q->hold_until &&
            (!best || q->sequence < best->sequence)) best = q;
    if (!best) return 0;
    unsigned sub = (unsigned)__builtin_ctz(best->targets[slot]);
    json_t *value = json_string(c->subs[sub].id);
    char *id = value ? json_dumps(value, JSON_ENCODE_ANY | JSON_COMPACT) : NULL;
    json_decref(value);
    if (!id) return ENOMEM;
    size_t n = strlen(id) + best->len + 11;
    char *buffer = malloc(n);
    if (!buffer) { free(id); return ENOMEM; }
    int used = snprintf(buffer, n, "[\"EVENT\",%s,", id);
    free(id);
    memcpy(buffer + used, best->reply, best->len);
    buffer[used + best->len] = ']';
    int rc = door_frame(&out->frame, ws, NIP46_WS_TEXT, buffer, (size_t)used + best->len + 1,
        door_now() + DOOR_WRITE_MS);
    free(buffer);
    if (!rc) {
        out->reply = best;
        out->sub_bit = UINT32_C(1) << sub;
        out->sub_index = sub;
        out->sub_generation = c->subs[sub].generation;
        nostr_nip46_reply_sink_ref(best->sink);
    }
    return rc;
}

static bool alive(Conn *c)
{
    Server *s = c->server;
    return !s->stopping && !c->closing && (c->paired || c->pairing || now(s) < c->prove_until);
}

static bool stale_reply(Conn *c, const Output *out)
{
    Request *q = out->reply;
    return q && (!q->linked || q->cancelled || now(c->server) >= q->hold_until ||
        !(q->targets[c->slot] & out->sub_bit) ||
        out->sub_generation != c->subs[out->sub_index].generation ||
        nostr_nip46_reply_sink_is_cancelled(q->sink));
}

static void *connection(void *arg)
{
    Conn *c = arg;
    Server *s = c->server;
    Guard *g = s->guard;
    Nip46Ws *ws = NULL;
    Output tx = {0}, control = {0};
    bool finishing = false, oversized = false;
    int64_t quiet = now(s) + PING_MS, pong_deadline = INT64_MAX;
    int upgrade_ms = door_wait_ms(now(s), c->prove_until);
    if (upgrade_ms > 5000) upgrade_ms = 5000;
    if (!upgrade_ms || door_set_nonblocking(c->fd) ||
        nip46_ws_new(&ws, c->fd, c->wake.rd, NIP46_WS_SERVER, DOOR_INBOUND) ||
        nip46_ws_upgrade(ws, NULL, door_until(door_now() + upgrade_ms))) goto done;
    pthread_mutex_lock(&g->mu);
    c->ready = true;
    pthread_mutex_unlock(&g->mu);
    for (;;) {
        pthread_mutex_lock(&g->mu);
        door_wake_drain(&c->wake);
        if (!alive(c)) { pthread_mutex_unlock(&g->mu); break; }
        if (stale_reply(c, &tx)) {
            pthread_mutex_unlock(&g->mu);
            if (tx.frame.off) break;
            clear_output(&tx);
            continue;
        }
        int64_t t = now(s), next = c->paired || c->pairing ? INT64_MAX : c->prove_until;
        if (pong_deadline != INT64_MAX && t >= pong_deadline) { pthread_mutex_unlock(&g->mu); break; }
        if (!tx.frame.bytes && control.frame.bytes) {
            tx = control;
            control = (Output){0};
        }
        if (!tx.frame.bytes && !finishing && t >= quiet && pong_deadline == INT64_MAX) {
            if (door_frame(&tx.frame, ws, NIP46_WS_PING, NULL, 0, door_now() + DOOR_WRITE_MS)) {
                pthread_mutex_unlock(&g->mu); break;
            }
            pong_deadline = t + PONG_MS;
        }
        int64_t ping_at = pong_deadline != INT64_MAX ? pong_deadline : quiet;
        if (ping_at < next && (ping_at > t || !tx.frame.bytes)) next = ping_at;
        if (!tx.frame.bytes && !finishing && prepare_reply(c, ws, &tx)) {
            pthread_mutex_unlock(&g->mu); break;
        }
        pthread_mutex_unlock(&g->mu);
        if (!tx.frame.bytes && finishing) {
            if (oversized) {
                const uint8_t close_size[] = {0x03, 0xf1}; /* 1009 */
                oversized = false;
                if (door_frame(&tx.frame, ws, NIP46_WS_CLOSE, close_size, sizeof close_size,
                    door_now() + DOOR_WRITE_MS)) break;
            } else break;
        }
        int ms = door_wait_ms(t, next);
        if (tx.frame.bytes) {
            int out_ms = door_wait_ms(door_now(), tx.frame.deadline);
            if (!out_ms) break;
            if (ms < 0 || out_ms < ms) ms = out_ms;
        }
        bool reading = !finishing && !control.frame.bytes && !tx.event_message;
        struct pollfd p[] = {{c->fd, (reading ? POLLIN : 0) |
                                  (tx.frame.bytes ? POLLOUT : 0), 0}, {c->wake.rd, POLLIN, 0}};
        int ready = poll(p, 2, ms);
        if (!ready || (ready < 0 && errno == EINTR) || p[1].revents) continue;
        if (ready < 0) break;
        if (p[0].revents & POLLOUT) {
            pthread_mutex_lock(&g->mu);
            Request *q = tx.reply;
            bool live = alive(c), invalid = stale_reply(c, &tx);
            int rc = !live || door_now() >= tx.frame.deadline ? EPIPE :
                invalid ? ECANCELED : nip46_ws_try_send(ws, tx.frame.bytes, tx.frame.len, &tx.frame.off);
            bool notify = false;
            if (q && !rc) {
                q->targets[c->slot] &= ~tx.sub_bit;
                if (proved(c, q->author) && !q->accepted) {
                    notify = q->accepted = true;
                    if (q->pairing) {
                        int64_t until = now(s) + s->limits.prove_ms;
                        if (!c->paired) c->prove_until = until;
                        if (q->source && !q->source->paired) q->source->prove_until = until;
                    }
                    end_pairing(q);
                }
                door_wake_signal(&s->wake);
            }
            pthread_mutex_unlock(&g->mu);
            if (!rc) {
                if (notify) nostr_nip46_reply_sink_finish(q->sink, 1);
                dispatch(c, &tx);
                bool close_after = tx.close_after;
                clear_output(&tx);
                if (close_after) break;
            } else if (rc == ECANCELED && !tx.frame.off) {
                clear_output(&tx);
            } else if (rc != EAGAIN) break;
        }
        if (!(p[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) continue;
        if (!reading || finishing || control.frame.bytes) break;
        Nip46WsEvent event;
        const uint8_t *bytes;
        size_t len;
        int rc = nip46_ws_try_recv(ws, &event, &bytes, &len);
        if (rc == EAGAIN) continue;
        if (rc == EMSGSIZE) {
            oversized = finishing = true;
            if (notice(&control, ws, "invalid: message too large")) break;
            continue;
        }
        if (rc == EPROTO || rc == EILSEQ) {
            const uint8_t close_bad[] = {0x03, rc == EPROTO ? 0xea : 0xef};
            finishing = true;
            if (door_frame(&control.frame, ws, NIP46_WS_CLOSE, close_bad, sizeof close_bad,
                    door_now() + DOOR_WRITE_MS)) break;
            continue;
        }
        if (rc) break;
        quiet = now(s) + PING_MS;
        if (event == NIP46_WS_PONG) pong_deadline = INT64_MAX;
        else if (event == NIP46_WS_PING || event == NIP46_WS_CLOSE) {
            finishing = event == NIP46_WS_CLOSE;
            if (door_frame(&control.frame, ws, finishing ? NIP46_WS_CLOSE : NIP46_WS_PONG,
                    bytes, len, door_now() + DOOR_WRITE_MS)) break;
        } else if (event == NIP46_WS_TEXT && message(c, ws, &control, bytes, len)) break;
    }
done:
    if (tx.ingress) nostr_nip46_reply_sink_cancel(tx.ingress->sink);
    if (control.ingress) nostr_nip46_reply_sink_cancel(control.ingress->sink);
    clear_output(&tx);
    clear_output(&control);
    nip46_ws_free(ws);
    pthread_mutex_lock(&g->mu);
    close(c->fd);
    if (c->pairing && !c->paired) --s->pending;
    for (Request *q = s->requests; q; q = q->next) {
        q->targets[c->slot] = 0;
        if (q->source == c) q->source = NULL;
    }
    door_wake_close(&c->wake);
    c->used = false;
    --s->workers;
    door_wake_signal(&s->wake);
    pthread_cond_broadcast(&s->detached);
    pthread_mutex_unlock(&g->mu);
    return NULL;
}

void door_admit_fd(Server *s, int fd, const char *peer)
{
    pthread_mutex_lock(&s->guard->mu);
    do {
        if (s->stopping || !peer || !*peer) break;
        unsigned regular = 0, reserved = 0;
        unsigned same_peer = s->replacement_fd >= 0 && !strcmp(s->replacement_peer, peer);
        Conn *free_slot = NULL;
        int64_t t = now(s);
        Conn *victim = NULL;
        for (unsigned i = 0; i < CONNECTIONS; ++i) {
            Conn *c = &s->conns[i];
            if (!c->used) { if (!free_slot) free_slot = c; continue; }
            if (c->reserved) ++reserved;
            else ++regular;
            if (!strcmp(c->peer, peer)) ++same_peer;
            if (!c->reserved && !c->closing && !c->paired && !c->pairing && t - c->born >= s->limits.grace_ms &&
                (!victim || c->born < victim->born)) victim = c;
        }
        if (same_peer >= s->limits.per_peer) break;
        bool reserve = regular >= s->limits.connections;
        if (reserve && victim && s->replacement_fd < 0) {
            /* Keep one accepted replacement while the victim relinquishes
             * its slot. Never block the accept worker in host ingress. */
            victim->closing = true;
            door_wake_signal(&victim->wake);
            s->replacement_fd = fd;
            s->replacement_until = door_now() + 5000;
            snprintf(s->replacement_peer, sizeof s->replacement_peer, "%s", peer);
            fd = -1;
            door_wake_signal(&s->wake);
            break;
        }
        if (!free_slot || (reserve && reserved >= s->limits.reserved)) break;
        Conn *c = free_slot;
        *c = (Conn){.server = s, .slot = (unsigned)(c - s->conns), .fd = fd, .born = t, .reserved = reserve,
            .prove_until = t + (reserve ? s->limits.reserve_prove_ms : s->limits.prove_ms),
            .unproven = {4000, t}};
        if (door_wake_open(&c->wake)) break;
        snprintf(c->peer, sizeof c->peer, "%s", peer);
        c->used = true;
        pthread_t thread;
        int rc = pthread_create(&thread, &s->connection_attr, connection, c);
        if (rc) { c->used = false; door_wake_close(&c->wake); break; }
        ++s->workers;
        fd = -1;
    } while (0);
    pthread_mutex_unlock(&s->guard->mu);
    if (fd >= 0) close(fd);
}

static void *accept_connections(void *arg)
{
    Server *s = arg;
    bool listen = true;
    for (;;) {
        Request *retired = NULL;
        pthread_mutex_lock(&s->guard->mu);
        door_wake_drain(&s->wake);
        bool stopping = s->stopping;
        int64_t next = reap(s, &retired);
        int ms = door_wait_ms(now(s), next), replacement = -1;
        bool replace = false;
        char peer_name[FIPS_NPUB_MAX];
        if (s->replacement_fd >= 0) {
            unsigned regular = 0;
            for (unsigned i = 0; i < CONNECTIONS; ++i)
                if (s->conns[i].used && !s->conns[i].reserved) ++regular;
            int remaining = door_wait_ms(door_now(), s->replacement_until);
            if (stopping || !remaining || regular < s->limits.connections) {
                replacement = s->replacement_fd;
                s->replacement_fd = -1;
                replace = !stopping && remaining;
                memcpy(peer_name, s->replacement_peer, sizeof peer_name);
            } else if (ms < 0 || remaining < ms) ms = remaining;
        }
        pthread_mutex_unlock(&s->guard->mu);
        settle(retired);
        if (replacement >= 0) {
            if (replace) door_admit_fd(s, replacement, peer_name);
            else close(replacement);
        }
        if (stopping) break;
        struct pollfd p[] = {{listen ? s->listen_fd : -1, POLLIN, 0}, {s->wake.rd, POLLIN, 0}};
        int rc = poll(p, 2, ms);
        if (rc < 0 && errno != EINTR) break;
        if (rc <= 0 || p[1].revents || !p[0].revents) continue;
        int fd;
        char peer[FIPS_NPUB_MAX] = {0};
        rc = fips_stream_accept(s->listener, 50, &fd, peer, NULL);
        if (!rc) door_admit_fd(s, fd, peer);
        else if (rc != ETIMEDOUT) listen = false;
    }
    return NULL;
}

int door_listener_start(fips_node *node, uint16_t port, NostrNip46FipsIngress ingress, void *data,
    const DoorLimits *limits, Server **out, uint16_t *actual_port)
{
    if (!out) return EINVAL;
    *out = NULL;
    if (!node || !ingress || !limits || limits->connections > 32 || limits->reserved > 4 ||
        limits->subs > SUBSCRIPTIONS) return EINVAL;
    if (fips_node_abi_version() < 6) return ENOTSUP;
    Server *s = calloc(1, sizeof *s);
    Guard *g = calloc(1, sizeof *g);
    if (!s || !g) { free(s); free(g); return ENOMEM; }
    s->guard = g;
    s->limits = *limits;
    s->wake = (DoorWake){-1, -1};
    s->replacement_fd = -1;
    s->ingress = ingress;
    s->data = data;
    int64_t t = now(s);
    s->paired_budget = (Bucket){24000, t};
    s->unproven_budget = (Bucket){8000, t};
    g->server = s;
    atomic_init(&g->refs, 1);
    int rc = pthread_mutex_init(&g->mu, NULL);
    if (rc) { free(s); free(g); return rc; }
    rc = pthread_cond_init(&s->detached, NULL);
    if (rc) { guard_unref(g); free(s); return rc; }
    rc = pthread_attr_init(&s->connection_attr);
    bool have_attr = !rc;
    if (!rc) rc = pthread_attr_setdetachstate(&s->connection_attr, PTHREAD_CREATE_DETACHED);
    if (!rc) rc = door_wake_open(&s->wake);
    if (!rc) rc = fips_stream_listen(node, port, &s->listener);
    if (!rc) rc = fips_listener_fd(s->listener, &s->listen_fd);
    if (!rc) rc = pthread_create(&s->accept_worker, NULL, accept_connections, s);
    if (rc) {
        if (have_attr) pthread_attr_destroy(&s->connection_attr);
        fips_listener_close(s->listener);
        door_wake_close(&s->wake);
        pthread_cond_destroy(&s->detached);
        guard_unref(g);
        free(s);
        return rc;
    }
    if (actual_port) *actual_port = fips_listener_port(s->listener);
    *out = s;
    return 0;
}

int nostr_nip46_fips_listener_start(fips_node *node, uint16_t port, NostrNip46FipsIngress ingress,
    void *data, Server **out)
{
    return door_listener_start(node, port, ingress, data, &door_default_limits, out, NULL);
}

void door_listener_wake(Server *s)
{
    pthread_mutex_lock(&s->guard->mu);
    door_wake_signal(&s->wake);
    for (unsigned i = 0; i < CONNECTIONS; ++i)
        if (s->conns[i].used) door_wake_signal(&s->conns[i].wake);
    pthread_mutex_unlock(&s->guard->mu);
}

void nostr_nip46_fips_listener_stop(Server *s)
{
    if (!s || !s->listener) return;
    pthread_mutex_lock(&s->guard->mu);
    s->stopping = true;
    pthread_cond_broadcast(&s->detached);
    pthread_mutex_unlock(&s->guard->mu);
    door_listener_wake(s);
    pthread_join(s->accept_worker, NULL);
    if (s->replacement_fd >= 0) {
        close(s->replacement_fd);
        s->replacement_fd = -1;
    }
    Request *retired = NULL;
    pthread_mutex_lock(&s->guard->mu);
    while (s->workers) pthread_cond_wait(&s->detached, &s->guard->mu);
    while (s->requests) retire(s, &s->requests, &retired);
    s->guard->server = NULL;
    pthread_mutex_unlock(&s->guard->mu);
    settle(retired);
    fips_listener_close(s->listener);
    s->listener = NULL;
}

void nostr_nip46_fips_listener_free(Server *s)
{
    if (!s) return;
    nostr_nip46_fips_listener_stop(s);
    door_wake_close(&s->wake);
    pthread_attr_destroy(&s->connection_attr);
    pthread_cond_destroy(&s->detached);
    guard_unref(s->guard);
    free(s);
}
