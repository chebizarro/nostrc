#define _POSIX_C_SOURCE 200809L
#include "nostr/sweep_wait.h"
#include "nostr/runtime.h"
#include "nostr/internal.h"
#include "nostr/inbox.h"
#include "nostr/signal_route.h"
#include "log.h"
#include "host_os.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <limits.h>
#include <stdio.h>
#include <nostr-simple-pool.h>
#include <nostr-subscription.h>
#include <error_codes.h>
#include <select.h>
#include <ticker.h>
#include <sodium.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

#define PEER_MAX 4096u
#define RELAY_MAX (FIPSD_NOSTR_RELAYS_MAX * 2u)
#define RETRY_MAX_MS UINT64_C(300000)
typedef enum { EVENT, EOSE, CLOSED, AUTH, DISCONNECTED, TRACK, REFETCH, SEND, FINISH, RESULT, LOCAL_READY, RESEND,
    OVERLAY, REOFFER, UNTRACK, RECONSIDER } message_kind;
typedef struct {
    message_kind kind;
    size_t relay;
    unsigned query;
    uint64_t handle; /* main-pool subscription handle serial (sub_handle) */
    NostrPoolRecovery recovery; /* CLOSED: what the pool does with it */
    size_t limit; /* REOFFER */
    uintptr_t connection;
    bool live, success, mismatch;
    bool failed_handoff; /* RECONSIDER */
    NostrEvent *event;
    char peer[65], event_id[65], reason[FIPSD_NOSTR_REASON_MAX + 1];
    fipsd_nostr_traversal *signal;
} message;
/* One libnostr subscription handle (nostrc-9vzd3) on one relay: its own REQ,
 * reissued by the pool's CLOSED/AUTH recovery, and CLOSEd only by
 * close_handle. The serial ties queued EOSE/CLOSED to the handle that saw them. */
typedef struct {
    struct fipsd_nostr_runtime *owner;
    NostrPoolSubscription *sub;
    size_t relay;
    uint64_t serial;
    int kind; /* the one kind its REQ asks for */
} sub_handle;
typedef struct {
    char url[FIPSD_NOSTR_URL_MAX + 1];
    NostrRelay *relay;
    /* Per relay: the 21059 traversal REQ (signal relays) lives as long as the
     * connection; an author change replaces only the 37195 advert REQ, make
     * before break (advert_next until its EOSE). nostrc-da3zw. */
    sub_handle *traversal, *advert, *advert_next;
    bool traversal_eose, advert_eose;
    int max_subs; /* NIP-11 limitation.max_subscriptions; 0: none stated */
    bool adverts, signals, usable, live;
    bool probing;        /* NIP-11 fetch failed: re-probe at retry_at, not yet a pool member */
    bool advert_refused; /* OK false with a final NIP-01 reason for the current endpoint set */
    uint64_t retry_at, backoff, auth_generation;
    uint64_t advert_at;  /* transient advert refusal: republish here, on the same ladder */
} relay_slot;
typedef struct {
    /* configured: held (a configured peer, or one TRACKed); listed: in the
     * startup configuration's peers, which an UNTRACK never releases. */
    bool used, configured, listed, traversal_configured, delivered;
    char key[65], id[65];
    uint64_t created, expires;
    fipsd_nostr_advert *advert;
} peer_slot;
enum { EARLY_OFFER_SLOTS = 16, EARLY_OFFER_MS = 10000 };
typedef struct {
    NostrEvent *event;
    uint8_t sender[32];
    uint64_t until;
} early_offer;
typedef struct {
    char sender[64], session[FIPSD_NOSTR_SESSION_MAX + 1];
    uint64_t expires;
    bool active, outbound;
    fipsd_nostr_traversal *offer;
} session_slot;
typedef struct {
    struct fipsd_nostr_runtime *owner;
    NostrSimplePool *pool;
    unsigned id;
} callback_source;
struct fipsd_nostr_runtime {
    fipsd_subsystem subsystem;
    const fips_identity *identity;
    const fipsd_node_context *node;
    fipsd_rendezvous_driver driver;
    fips_secp *secp;
    uint64_t mismatch_ms, offer_warn_at, offer_refused;
    char *app, key[65];
    bool open, disabled, advertise, started;
    bool starting; /* startup probes all relays, then subscribes once */
    bool adverts_dirty; /* the held author set changed: replace the advert REQs */
    uint64_t handle_serial;
    uint64_t advert_ttl, refresh, signal_ttl, replay;
    size_t peer_cap, session_cap, outgoing_cap, incoming_cap, sender_cap;
    fn_sweep startup_sweep;
    GoChannel *sweep_wake;
    fn_sweep_wait sweep_stop;
    pthread_t sweep_thread;
    bool sweep_thread_started;
    uint64_t sweep_delay_ms;
    size_t reoffer_next; /* re-offers rotate through the cache */
    peer_slot *peers;
    session_slot *sessions, *outgoing;
    relay_slot relays[RELAY_MAX];
    size_t relay_count;
    fipsd_nostr_inbox inbox;
    fipsd_nostr_advert local;
    char *advertised; /* canonical content of the last built publishable advert; NULL: none */
    uint64_t advert_created; /* created_at of the last local advert published */
    fipsd_nostr_failure_state failures;
    fipsd_signal_router router;
    bool router_ready;
    GoChannel *incoming, *commands;
    CancelContextResult cancel;
    pthread_t thread;
    callback_source main_source, query_source;
    unsigned query_serial;
    char query_peer[65];
    uint64_t query_eose, query_expected, query_deadline;
    bool query_any;
    bool query_retried; /* sent again after a cap's CLOSED: a second one fails it */
    uint64_t query_retry_at; /* rate-limited: the refetch for query_peer is sent again then */
    uint64_t forged_adverts;
    NostrEvent *query_best;
    Ticker *ticker;
    /* The host's runtime peers (fipsd_nostr_runtime_add_peer): x-only keys
     * whose traversal offers are admitted. Written by any thread and read by
     * the actor, under admit_mu; each change enqueues its TRACK/UNTRACK under
     * the same lock, so the actor applies them in the order the set changed. */
    pthread_mutex_t admit_mu;
    bool admit_ready;
    uint8_t (*admitted)[32];
    size_t admitted_count, admitted_cap;
    bool defer_early_offers;
    early_offer early[EARLY_OFFER_SLOTS]; /* actor-owned, not admission slots */
    /* Host-visible health (nostrc-edu77): recomputed by the actor after each
     * event it handles; the published copy is read under health_mu. */
    GoContext *host_context;  /* the host runtime's: its shutdown cancels it before stop() */
    atomic_bool stopping;     /* stop() began: leaving the loop is no error */
    bool probed;              /* startup's NIP-11 round is done */
    bool failed;              /* startup failed, or the actor stopped on an error */
    bool advert_acked;        /* a relay accepted (OK) the current local advert */
    pthread_mutex_t health_mu;
    bool health_ready;
    fipsd_nostr_health health;
    GoChannel *health_changed;
};
static uint64_t clock_ms(clockid_t clock)
{
    struct timespec t; clock_gettime(clock, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
static uint64_t wall(void) { return clock_ms(CLOCK_REALTIME); }
static uint64_t mono(void) { return clock_ms(CLOCK_MONOTONIC); }
/* go_select_timeout on a pthread waits on CLOCK_REALTIME. Use a one-shot
 * relative wait to wake the actor independently of
 * wall-clock changes. This worker never touches relay or peer state. */
static void *sweep_timer(void *user)
{
    fipsd_nostr_runtime *r = user;
    const uint64_t due = r->startup_sweep.due;
    for (;;) {
        uint64_t now = mono();
        if (now >= due) {
            (void)go_channel_try_send(r->sweep_wake, NULL);
            break;
        }
        uint64_t remaining = due - now;
        int rc = fn_sweep_wait_for(&r->sweep_stop, remaining > INT_MAX ? INT_MAX : (int)remaining);
        if (rc > 0) break;
        if (rc < 0) {
            FIPSD_ERROR("nostr", "startup sweep timer failed");
            r->cancel.cancel(r->cancel.context);
            break;
        }
    }
    return NULL;
}
static bool arm_sweep(fipsd_nostr_runtime *r)
{
    if (r->startup_sweep.armed) return true;
    fn_sweep_eose(&r->startup_sweep, mono(), r->sweep_delay_ms);
    if (!r->sweep_delay_ms) return true; /* serviced directly by the actor */
    if (!fn_sweep_wait_init(&r->sweep_stop)) return false;
    if (pthread_create(&r->sweep_thread, NULL, sweep_timer, r) == 0) {
        r->sweep_thread_started = true;
        return true;
    }
    fn_sweep_wait_destroy(&r->sweep_stop);
    return false;
}
static void stop_sweep_timer(fipsd_nostr_runtime *r)
{
    if (!r->sweep_thread_started) return;
    fn_sweep_wait_stop(&r->sweep_stop);
    pthread_join(r->sweep_thread, NULL);
    fn_sweep_wait_destroy(&r->sweep_stop);
    r->sweep_thread_started = false;
}
static bool canceled(void *user)
{ return go_context_is_canceled(((fipsd_nostr_runtime *)user)->cancel.context); }
static bool key_valid(const char *key)
{
    uint8_t b[32]; return key && strlen(key) == 64 && sodium_hex2bin(b, 32, key, 64, NULL, NULL, NULL) == 0;
}
static void discard(message *m)
{ if (m) { nostr_event_free(m->event); free(m->signal); free(m); } }
static message *new_message(message_kind kind)
{ message *m = calloc(1, sizeof(*m)); if (m) m->kind = kind; return m; }
static void enqueue(fipsd_nostr_runtime *r, GoChannel *queue, message *m)
{
    if (!m || go_channel_try_send(queue, m)) {
        discard(m);
        /* A lost EOSE/CLOSED/AUTH would masquerade as healthy progress. Fail
         * the actor visibly, never infer an empty refetch or a live boundary. */
        FIPSD_ERROR("nostr", "rendezvous mailbox exhausted; stopping relay runtime");
        r->cancel.cancel(r->cancel.context);
    }
}
static size_t relay_index(const fipsd_nostr_runtime *r, const NostrRelay *relay)
{
    for (size_t i = 0; i < r->relay_count; ++i) if (!strcmp(r->relays[i].url, nostr_relay_get_url_const(relay))) return i;
    return RELAY_MAX;
}
static void middleware(NostrIncomingEvent *in, void *user)
{
    callback_source *source = user; fipsd_nostr_runtime *r = source->owner;
    message *m = new_message(EVENT);
    if (!m) { nostr_event_free(in->event); enqueue(r, r->incoming, NULL); return; }
    m->event = in->event; m->relay = relay_index(r, in->relay); m->connection = (uintptr_t)in->relay; m->query = source->id;
    m->live = nostr_simple_pool_get_callback_live_since(source->pool) != 0;
    enqueue(r, r->incoming, m);
}
static void subscription(NostrRelay *relay, const char *state, const char *reason, void *user)
{
    callback_source *source = user; fipsd_nostr_runtime *r = source->owner;
    bool closed = !strcmp(state, "CLOSED");
    message *m = new_message(closed ? CLOSED : EOSE);
    if (m) {
        m->relay = relay_index(r, relay); m->connection = (uintptr_t)relay; m->query = source->id;
        if (reason) snprintf(m->reason, sizeof(m->reason), "%s", reason);
    }
    enqueue(r, r->incoming, m);
}
/* Main-pool handle callbacks, on the pool worker: route or enqueue only. */
static void handle_event(NostrPoolSubscription *sub, NostrIncomingEvent *in, void *user)
{
    (void)sub; sub_handle *h = user; fipsd_nostr_runtime *r = h->owner;
    /* A relay may send any event on any REQ; only the kind the REQ asked for
     * is taken. Each REQ is delivered in wire order, but the pool drains one
     * REQ after another, so a signal taken from an advert REQ would overtake
     * an earlier one still queued on the traversal REQ (nostrc-q9vyo). */
    if (in->event->kind != h->kind) { nostr_event_free(in->event); return; }
    if (h->kind == NOSTR_KIND_FIPS_TRAVERSAL) {
        fipsd_signal_router_route(&r->router, in->event, mono(), wall()); return;
    }
    message *m = new_message(EVENT);
    if (!m) { nostr_event_free(in->event); enqueue(r, r->incoming, NULL); return; }
    m->event = in->event; m->relay = h->relay; m->connection = (uintptr_t)in->relay; m->handle = h->serial;
    m->live = nostr_simple_pool_get_callback_live_since(r->main_source.pool) != 0;
    enqueue(r, r->incoming, m);
}
static void handle_state(NostrPoolSubscription *sub, NostrRelay *relay, const char *state,
    const char *reason, const NostrPoolCallbackInfo *info, void *user)
{
    (void)sub; sub_handle *h = user; fipsd_nostr_runtime *r = h->owner;
    bool closed = !strcmp(state, "CLOSED");
    message *m = new_message(closed ? CLOSED : EOSE);
    if (m) {
        m->relay = h->relay; m->connection = (uintptr_t)relay; m->handle = h->serial;
        if (closed) m->recovery = info ? info->recovery : nostr_simple_pool_classify_closed(reason, NULL);
        if (reason) snprintf(m->reason, sizeof(m->reason), "%s", reason);
    }
    enqueue(r, r->incoming, m);
}
static void auth_challenge(NostrRelay *relay, const char *challenge, void *user)
{
    (void)challenge; fipsd_nostr_runtime *r = user; message *m = new_message(AUTH);
    if (m) { m->relay = relay_index(r, relay); m->connection = (uintptr_t)relay; }
    enqueue(r, r->commands, m);
}
static void connection_state(NostrRelay *relay, NostrRelayConnectionState old, NostrRelayConnectionState state, void *user)
{
    (void)old;
    if (state != NOSTR_RELAY_STATE_DISCONNECTED) return;
    fipsd_nostr_runtime *r = user; message *m = new_message(DISCONNECTED);
    if (m) { m->relay = relay_index(r, relay); m->connection = (uintptr_t)relay; }
    enqueue(r, r->commands, m);
}
static bool nip(const RelayInformationDocument *doc, int n)
{
    for (int i = 0; i < doc->supported_nips_count; ++i) if (doc->supported_nips[i] == n) return true;
    return false;
}
/* Every REQ fipsd sends carries one filter: traversal (21059 #p), the advert
 * REQ and its replacement (37195 #d), and the one-result refetch. */
#define FILTERS_PER_REQ 1
/* The REQs a relay carries at once on its one connection (nostrc-iyyk8):
 * traversal on a signal relay; on an advert relay the advert REQ and the
 * one-result refetch, which shares the connection. The advert REQ's
 * replacement overlaps only where the cap leaves room (break-before-make
 * otherwise: resubscribe_adverts, swap_advert_now). */
static int subscriptions_needed(bool adverts, bool signals) { return (signals ? 1 : 0) + (adverts ? 2 : 0); }
bool fipsd_nostr_relay_capable(const RelayInformationDocument *doc, bool adverts, bool signals)
{
    /* 21059 is NIP-01 ephemeral; NIP-59 is client-side crypto. */
    if (!doc || !nip(doc, 1) || !nip(doc, 40)) return false;
    const RelayLimitationDocument *l = doc->limitation;
    return !l || ((!l->auth_required || nip(doc, 42)) && !l->payment_required && !l->min_pow_difficulty &&
        (!l->max_filters || l->max_filters >= FILTERS_PER_REQ) &&
        (!l->max_subscriptions || l->max_subscriptions >= subscriptions_needed(adverts, signals)));
}
fipsd_nostr_refetch_outcome fipsd_nostr_refetch_decide(bool complete, bool any,
    bool matching, bool valid, bool room, bool cached, uint64_t old, uint64_t next)
{
    if (!complete) return FIPSD_REFETCH_SKIPPED;
    if (!any) return FIPSD_REFETCH_EVICTED;
    if (!matching) return FIPSD_REFETCH_SKIPPED;
    if (cached && next <= old) return FIPSD_REFETCH_SAME_ADVERT;
    return valid && room ? FIPSD_REFETCH_REFRESHED : FIPSD_REFETCH_SKIPPED;
}
static peer_slot *peer(fipsd_nostr_runtime *r, const char *key, bool insert)
{
    peer_slot *empty = NULL; uint64_t now = wall();
    for (size_t i = 0; i < r->peer_cap; ++i) {
        peer_slot *p = &r->peers[i];
        if (p->used && !strcmp(p->key, key)) return p;
        if (p->used && !p->configured && p->expires <= now) {
            free(p->advert); *p = (peer_slot){0};
        }
        if (!p->used && !empty) empty = p;
    }
    if (!insert || !empty) return NULL;
    *empty = (peer_slot){.used = true}; memcpy(empty->key, key, 65); return empty;
}
static peer_slot *make_room(fipsd_nostr_runtime *r, const char *key)
{
    peer_slot *victim = NULL;
    for (size_t i = 0; i < r->peer_cap; ++i) {
        peer_slot *p = &r->peers[i];
        if (p->used && !p->configured && (!victim || p->expires < victim->expires)) victim = p;
    }
    if (!victim) return NULL;
    free(victim->advert); *victim = (peer_slot){0};
    return peer(r, key, true);
}
static bool advert_authentic(fipsd_nostr_runtime *r, const NostrEvent *e)
{
    if (nostr_event_validate(e, NULL) == NOSTR_EVENT_VALIDATION_OK) return true;
    uint64_t total = ++r->forged_adverts;
    FIPSD_DEBUG("nostr", "bad event id/signature: kind=%d author=%.64s", e->kind, e->pubkey);
    if (total && !(total & (total - 1)))
        FIPSD_WARN("nostr", "bad event id/signature: kind=%d refused=%llu", e->kind, (unsigned long long)total);
    return false;
}

static bool cache_decoded(fipsd_nostr_runtime *r, const NostrEvent *e,
    const fipsd_nostr_advert *a, uint64_t expires, uint64_t now, bool live)
{
    peer_slot *p = peer(r, e->pubkey, r->open);
    if (!p || (r->disabled && !p->configured)) return false;
    uint64_t created = (uint64_t)e->created_at > now / 1000 ? now / 1000 : (uint64_t)e->created_at;
    if (p->advert && (created < p->created || (created == p->created && strcmp(e->id, p->id) >= 0))) return true;
    if (!p->advert) p->advert = malloc(sizeof(*a));
    if (!p->advert) return false;
    p->delivered = false;
    *p->advert = *a; p->advert->created_at = p->created = created; p->expires = expires; memcpy(p->id, e->id, 65);
    memcpy(p->advert->event_id, e->id, 65);
    if (r->driver.advert_cached) r->driver.advert_cached(r->driver.user, p->key, live);
    /* History is cached first. EOSE publishes its catch-up candidates; live
     * events can produce effects immediately. Cache replacement is idempotent. */
    const fipsd_nostr_failure *failure = fipsd_nostr_failure_get(&r->failures, p->key);
    /* A candidate the driver declines (e.g. an author with an active link) stays
     * cached and undelivered: its endpoints serve a later catch-up/reconnect. */
    if (live && !r->disabled && (!failure || failure->cooldown_ms <= now) && r->driver.dial_candidate)
        p->delivered = r->driver.dial_candidate(r->driver.user, p->key, p->advert, false);
    return true;
}
static void cache(fipsd_nostr_runtime *r, const NostrEvent *e, bool live)
{
    /* Dedupe by event.id before any signature work: the same advert from
     * another relay, from a replacement advert REQ's replay or from a
     * reconnect's backfill is the cached one, already acted on. */
    peer_slot *held = e->id && key_valid(e->pubkey) ? peer(r, e->pubkey, false) : NULL;
    if (held && held->advert && !strcmp(held->id, e->id)) return;
    if (fn_advert_screen(e, r->app) != FIPSD_NOSTR_OK ||
        !key_valid(e->pubkey) || !strcmp(e->pubkey, r->key) || !advert_authentic(r, e)) return;
    fipsd_nostr_advert a; uint64_t expires, now = wall();
    if (fn_advert_decode(e, now, fn_mul1000(r->advert_ttl), &a, &expires) == FIPSD_NOSTR_OK)
        cache_decoded(r, e, &a, expires, now, live);
}

/* Startup applies the node's maximum age filter. Later EOSEs catch up
 * without running the initial sweep again; budget re-offers are bounded and
 * resume where the last re-offer stopped. */
static void catchup(fipsd_nostr_runtime *r, bool sweep, size_t limit)
{
    if (r->disabled || !r->driver.dial_candidate || !r->peer_cap) return;
    size_t start = sweep ? 0 : r->reoffer_next % r->peer_cap;
    for (size_t k = 0; k < r->peer_cap && limit; ++k) {
        size_t i = (start + k) % r->peer_cap;
        peer_slot *p = &r->peers[i];
        const fipsd_nostr_failure *failure = p->used ? fipsd_nostr_failure_get(&r->failures, p->key) : NULL;
        if (p->used && p->advert && p->expires > wall() && !p->delivered &&
            (!failure || failure->cooldown_ms <= wall())) {
            p->delivered = r->driver.dial_candidate(r->driver.user, p->key, p->advert, sweep);
            if (!sweep && !p->configured && !--limit) r->reoffer_next = i + 1;
        }
    }
}
static bool filter_add(NostrFilters *all, NostrFilter *f)
{
    bool ok = f && nostr_filters_add(all, f);
    if (f) { if (!ok) nostr_filter_clear(f); free(f); }
    return ok;
}
static NostrFilter *advert_filter(fipsd_nostr_runtime *r, const char *only, bool fetch)
{
    NostrFilter *f = nostr_filter_new(); if (!f) return NULL;
    int kind = NOSTR_KIND_FIPS_OVERLAY_ADVERT; nostr_filter_set_kinds(f, &kind, 1);
    NostrTags *tags = nostr_tags_new(1, nostr_tag_new("d", FIPSD_NOSTR_IDENTIFIER, NULL));
    nostr_filter_set_tags(f, tags);
    if (only) nostr_filter_set_authors(f, &only, 1);
    else if (!r->open) {
        const char *keys[PEER_MAX]; size_t n = 0;
        for (size_t i = 0; i < r->peer_cap; ++i) if (r->peers[i].used) keys[n++] = r->peers[i].key;
        /* Empty author arrays mean wildcard in NIP-01, not no authors. */
        if (!n) keys[n++] = r->key;
        nostr_filter_set_authors(f, keys, n);
    }
    uint64_t now = wall() / 1000;
    nostr_filter_set_since_i64(f, fetch ? 0 : (int64_t)(now > r->advert_ttl ? now - r->advert_ttl : 0));
    if (fetch) { nostr_filter_set_until_i64(f, (int64_t)now); nostr_filter_set_limit(f, 1); }
    /* No aggregate limit on history: the bounded replaceable cache, not an
     * arbitrary page truncation, controls admission. Open discovery is #d scoped. */
    return f;
}
static NostrFilter *traversal_filter(fipsd_nostr_runtime *r)
{
    NostrFilter *s = nostr_filter_new(); if (!s) return NULL;
    int kind = NOSTR_KIND_FIPS_TRAVERSAL; nostr_filter_set_kinds(s, &kind, 1);
    nostr_filter_set_tags(s, nostr_tags_new(1, nostr_tag_new("p", r->key, NULL)));
    nostr_filter_set_since_i64(s, (int64_t)(wall() / 1000)); nostr_filter_set_limit_zero(s, true);
    return s;
}
/* Takes the filter. Unique=false: the signal router's replay set and the
 * advert cache dedupe by event.id, and refetches must see an unchanged advert. */
static sub_handle *open_handle(fipsd_nostr_runtime *r, size_t relay, NostrFilter *f, int kind)
{
    NostrFilters *fs = nostr_filters_new();
    if (!fs) { if (f) { nostr_filter_clear(f); free(f); } return NULL; }
    sub_handle *h = filter_add(fs, f) ? calloc(1, sizeof(*h)) : NULL;
    if (h) {
        *h = (sub_handle){r, NULL, relay, ++r->handle_serial, kind};
        const char *url = r->relays[relay].url;
        h->sub = nostr_simple_pool_subscription_open(r->main_source.pool, &url, 1, fs, false, handle_event, handle_state, h);
        if (!h->sub) { free(h); h = NULL; }
    }
    nostr_filters_free(fs); return h;
}
/* Sends its CLOSE; no callback runs once this returns, so h can go. */
static void close_handle(sub_handle **h)
{
    if (!*h) return;
    nostr_pool_subscription_free((*h)->sub); free(*h); *h = NULL;
}
static void close_relay(relay_slot *s)
{
    close_handle(&s->advert_next); close_handle(&s->advert); close_handle(&s->traversal);
    s->traversal_eose = s->advert_eose = false;
}
/* Whether the one-result refetch holds a REQ on relay i: sent there and
 * not yet past its EOSE (auto-unsubscribed at EOSE). */
static bool query_open(const fipsd_nostr_runtime *r, size_t i)
{
    uint64_t bit = UINT64_C(1) << i;
    return r->query_source.pool && (r->query_expected & bit) && !(r->query_eose & bit);
}
/* The REQs open on relay i's connection, the refetch's included. */
static int subscriptions_open(const fipsd_nostr_runtime *r, size_t i)
{
    const relay_slot *s = &r->relays[i];
    return !!s->traversal + !!s->advert + !!s->advert_next + (query_open(r, i) ? 1 : 0);
}
/* A relay at its subscription cap with a replacement advert REQ in flight:
 * the replacement takes over at once, break-before-make, as at a cap's
 * CLOSED (nostrc-da3zw). Its history covers the gap; traversal is untouched.
 * False when there was no overlap to give up. */
static bool swap_advert_now(relay_slot *s)
{
    if (!s->advert_next) return false;
    close_handle(&s->advert); s->advert = s->advert_next; s->advert_next = NULL; s->advert_eose = false;
    return true;
}
/* A connected relay's REQs, scoped as upstream's: traversal on the signal
 * (dm) relays, adverts on the advert relays. */
static bool open_relay(fipsd_nostr_runtime *r, relay_slot *s)
{
    size_t i = (size_t)(s - r->relays);
    s->traversal_eose = !s->signals; s->advert_eose = !s->adverts;
    if (s->signals && !s->traversal && !(s->traversal = open_handle(r, i, traversal_filter(r), NOSTR_KIND_FIPS_TRAVERSAL))) return false;
    return !s->adverts || s->advert || (s->advert = open_handle(r, i, advert_filter(r, NULL, false), NOSTR_KIND_FIPS_OVERLAY_ADVERT));
}
/* The held author set changed (coalesced TRACK/UNTRACKs). Each subscribed
 * advert relay gets a replacement REQ; the one it supersedes is CLOSEd at
 * the replacement's EOSE on that relay (or at its CLOSED for a cap, a rate
 * limit or AUTH; any other refusal keeps the old one), and the traversal
 * REQ is never touched, so no ephemeral offer can fall into a CLOSE->REQ
 * gap. A newer change supersedes a replacement still awaiting its EOSE. The
 * replacement replays the held authors' stored adverts since now - ttl,
 * one replaceable event per author: it must, for the added authors, and a
 * later `since` would drop a skewed publisher's live adverts, which the
 * advert filter admits for the whole TTL. The replay is deduped by event.id
 * against the cache. A relay whose NIP-11 caps subscriptions below the
 * overlap swaps its advert REQ break-before-make: adverts are stored, so the
 * replay covers that gap; traversal is still untouched. */
static bool resubscribe_adverts(fipsd_nostr_runtime *r)
{
    for (size_t i = 0; i < r->relay_count; ++i) {
        relay_slot *s = &r->relays[i];
        if (!s->advert) continue; /* not subscribed yet: opens with the current set */
        close_handle(&s->advert_next);
        /* The overlap: traversal, the advert REQ, its replacement, and a
         * refetch the relay still carries. */
        int needed = (s->signals ? 1 : 0) + 2 + (query_open(r, i) ? 1 : 0);
        if (s->max_subs > 0 && s->max_subs < needed) {
            close_handle(&s->advert); s->advert_eose = false;
            if (!(s->advert = open_handle(r, i, advert_filter(r, NULL, false), NOSTR_KIND_FIPS_OVERLAY_ADVERT))) return false;
        } else if (!(s->advert_next = open_handle(r, i, advert_filter(r, NULL, false), NOSTR_KIND_FIPS_OVERLAY_ADVERT))) return false;
    }
    return true;
}
/* One per-relay ladder (connection retries, NIP-11 re-probes, transient
 * advert refusals): the deadline is now + backoff, then the backoff doubles. */
static uint64_t ladder(relay_slot *s)
{
    uint64_t at = fn_add(mono(), s->backoff);
    s->backoff = s->backoff < RETRY_MAX_MS / 2 ? s->backoff * 2 : RETRY_MAX_MS;
    return at;
}
/* NIP-01 machine-readable OK prefixes. libnostr wraps the relay's reason in
 * its own envelope; match that, never a prefix quoted inside an untrusted
 * reason. No OK at all (timeout, dropped socket) is transient by definition. */
static bool transient_refusal(const Error *err, const char *id)
{
    if (!err || !err->message || err->code == ERR_WEBSOCKET_CLOSED) return true;
    char prefix[128]; int n = snprintf(prefix, sizeof prefix, "relay rejected event %s: ", id);
    if (n <= 0 || (size_t)n >= sizeof prefix || strncmp(err->message, prefix, (size_t)n)) return true;
    const char *reason = err->message + n;
    /* auth-required: is answered by the NIP-42 AUTH this actor performs. */
    return !strncmp(reason, "rate-limited:", 13) || !strncmp(reason, "error:", 6) ||
        !strncmp(reason, "auth-required:", 14);
}
static bool published(fipsd_nostr_runtime *r, relay_slot *s, NostrEvent *event)
{
    Error *err = NULL;
    bool ok = nostr_relay_publish_and_wait(s->relay, event, 1000, &err);
    const char *why = err && err->message ? err->message : "no OK";
    if (event->kind != NOSTR_KIND_FIPS_OVERLAY_ADVERT) {
        if (!ok) FIPSD_WARN("nostr", "publish kind %d refused by %s: %s", event->kind, s->url, why);
    } else if (ok) {
        s->advert_refused = false; s->advert_at = 0; s->backoff = 1000; r->advert_acked = true;
    } else if (transient_refusal(err, event->id)) {
        /* A dropped socket's reconnect EOSE republishes; do not climb twice. */
        s->advert_at = nostr_relay_is_connected(s->relay) ? ladder(s) : 0;
        FIPSD_WARN("nostr", "advert refused by %s: %s; retrying on its backoff ladder", s->url, why);
    } else {
        /* A policy verdict on this content: once, until the endpoint set changes. */
        s->advert_refused = true; s->advert_at = 0;
        FIPSD_WARN("nostr", "advert refused by %s: %s; not retried until the endpoint set changes", s->url, why);
    }
    if (r->driver.publish_result) r->driver.publish_result(r->driver.user, s->url, event->kind, ok);
    if (err) free_error(err);
    return ok;
}
/* Rebuild the local advert from the driver's endpoint inputs (upstream
 * set_local_advert + plan_publish). A changed endpoint set republishes the
 * replaceable 37195 to every live relay; an unchanged one is published only
 * to `only` (a relay that just reached its live boundary) or, on `refresh`,
 * to every live relay before the NIP-40 expiry. Otherwise nothing is sent. */
static void publish_local(fipsd_nostr_runtime *r, relay_slot *only, bool refresh)
{
    if (!r->advertise) return;
    fipsd_nostr_advert a = r->local; char *content = NULL;
    if (r->driver.local_advert && r->driver.local_advert(r->driver.user, &a) && fipsd_nostr_advert_publishable(&a))
        content = fipsd_nostr_advert_content(&a);
    bool changed = !content != !r->advertised || (content && strcmp(content, r->advertised));
    if (changed) {
        if (content) FIPSD_INFO("nostr", "local advert endpoint set changed: %s", content);
        else FIPSD_INFO("nostr", "local advert has no publishable endpoint; the published one ages out by NIP-40 expiration");
        free(r->advertised); r->advertised = content; content = NULL; only = NULL; r->advert_acked = false;
        for (size_t i = 0; i < r->relay_count; ++i) r->relays[i].advert_refused = false;
    } else if (refresh) only = NULL;
    free(content);
    if (!r->advertised || (!changed && !refresh && !only)) return;
    /* NIP-01 keeps the lowest id among equal-timestamp replaceable events, and
     * so do peers' caches: a new set in the same second as its predecessor
     * would be dropped as "duplicate". Each new content gets a later second. */
    uint64_t at = wall() / 1000;
    if (changed && at <= r->advert_created) at = r->advert_created + 1;
    else if (at < r->advert_created) at = r->advert_created;
    r->advert_created = at;
    NostrEvent *e = NULL, *inbox = NULL;
    if (fipsd_nostr_advert_build(r->identity, &a, r->app, at, r->advert_ttl, &e) != FIPSD_NOSTR_OK) {
        FIPSD_WARN("nostr", "local advert refused (no bounded usable endpoints/relay/STUN inputs)"); return;
    }
    if (r->inbox.count) fipsd_nostr_inbox_build(r->identity, &r->inbox, wall() / 1000, &inbox);
    for (size_t i = 0; i < r->relay_count && !canceled(r); ++i) {
        relay_slot *s = &r->relays[i];
        if (!s->usable || !s->live || (only && s != only) || !nostr_relay_is_connected(s->relay)) continue;
        if (s->adverts && !s->advert_refused) published(r, s, e);
        if (s->signals && inbox) published(r, s, inbox);
    }
    nostr_event_free(e); nostr_event_free(inbox);
}
static _Thread_local const fips_identity *auth_identity;
static void sign_auth(NostrEvent *e, Error **err)
{
    if (!auth_identity || fn_sign(e, auth_identity) != FIPSD_NOSTR_OK)
        *err = new_error(1, "FIPS AUTH signing failed");
}
static void authenticate(fipsd_nostr_runtime *r, relay_slot *s)
{
    uint64_t generation; char *challenge = nostr_relay_get_auth_challenge(s->relay, &generation);
    if (!challenge || s->auth_generation == generation) { free(challenge); return; }
    free(challenge); s->auth_generation = generation;
    Error *err = NULL; auth_identity = r->identity;
    (void)nostr_relay_auth_wait(s->relay, sign_auth, 5000, &err); auth_identity = NULL;
    if (r->driver.publish_result) r->driver.publish_result(r->driver.user, s->url, NOSTR_KIND_CLIENT_AUTHENTICATION, err == NULL);
    if (err) { FIPSD_WARN("nostr", "AUTH %s: %s", s->url, err->message); free_error(err); }

}
static void finish_query(fipsd_nostr_runtime *, bool);
static void drop_query(fipsd_nostr_runtime *);
static void abandon_query_retry(fipsd_nostr_runtime *);
static void start_query(fipsd_nostr_runtime *, const char *, bool);
static NostrRelay *create_relay(fipsd_nostr_runtime *r, const char *url)
{
    Error *err = NULL; NostrRelay *relay = nostr_relay_new(r->cancel.context, url, &err);
    if (err) free_error(err);
    if (relay) {
        nostr_relay_set_auto_reconnect(relay, false);
        nostr_relay_set_auth_callback(relay, auth_challenge, r);
        nostr_relay_set_state_callback(relay, connection_state, r);
    }
    return relay;
}
static void retry(fipsd_nostr_runtime *r, relay_slot *s)
{
    if (s->retry_at || canceled(r)) return;
    /* close() is terminal in libnostr: a closed relay cannot be dialled again.
     * Retire its subscriptions while the pool worker is joined, then install
     * a fresh relay before releasing the old identity (generation fence).
     * All accepted old EVENTs remain queued; stale control frames are inert. */
    if (r->query_source.pool) finish_query(r, false);
    abandon_query_retry(r);
    /* Only this relay's handles go; every other relay keeps its REQs. */
    close_relay(s);
    NostrRelay *old = s->relay, *next = create_relay(r, s->url);
    if (!next) { r->cancel.cancel(r->cancel.context); return; }
    nostr_relay_set_auth_callback(old, NULL, NULL);
    nostr_relay_set_state_callback(old, NULL, NULL);
    nostr_simple_pool_remove_relay(r->main_source.pool, s->url);
    s->relay = next; s->auth_generation = 0; s->live = false;
    s->advert_at = 0; /* the reconnect's EOSE republishes */
    nostr_simple_pool_add_relay(r->main_source.pool, nostr_relay_ref(next));
    nostr_relay_unref(old);
    s->retry_at = ladder(s);
}
static void connect_relay(fipsd_nostr_runtime *r, relay_slot *s)
{
    s->retry_at = 0; Error *err = NULL;
    if (!nostr_relay_connect_with_context(s->relay, r->cancel.context, &err)) {
        FIPSD_WARN("nostr", "connect %s: %s", s->url, err ? err->message : "failed");
        if (err) free_error(err);
        retry(r, s); return;
    }
    authenticate(r, s);
    /* Startup opens every relay's REQs once its probes are done. */
    if (!r->starting && !open_relay(r, s)) r->cancel.cancel(r->cancel.context);
}
/* NIP-11 is the capability gate. A document that names a missing capability
 * refuses the relay for this run; a fetch that failed says nothing about the
 * relay, so it is re-probed on the relay's own backoff ladder and joins the
 * pool (event-driven from then on) once a document arrives. */
static bool probe(fipsd_nostr_runtime *r, relay_slot *s)
{
    s->retry_at = 0;
    char info_url[FIPSD_NOSTR_URL_MAX + 3];
    bool tls = !strncmp(s->url, "wss://", 6);
    snprintf(info_url, sizeof(info_url), "%s%s", tls ? "https://" : "http://", s->url + (tls ? 6 : 5));
    RelayInformationDocument *info = nostr_nip11_fetch_info_cancellable(info_url, canceled, r);
    if (!info) {
        if (canceled(r)) return true;
        bool first = !s->probing; s->probing = true; s->retry_at = ladder(s);
        uint64_t delay = s->retry_at - mono();
        if (first) {
            FIPSD_WARN("nostr", "NIP-11 %s: fetch failed; relay unavailable, re-probing in %llu ms", s->url, (unsigned long long)delay);
            if (r->driver.boundary) r->driver.boundary(r->driver.user, s->url, false, "NIP-11 unavailable; retrying");
        } else FIPSD_DEBUG("nostr", "NIP-11 %s: fetch failed again; re-probing in %llu ms", s->url, (unsigned long long)delay);
        return true;
    }
    bool retried = s->probing; s->probing = false;
    s->usable = fipsd_nostr_relay_capable(info, s->adverts, s->signals);
    s->max_subs = info->limitation ? info->limitation->max_subscriptions : 0;
    FIPSD_INFO("nostr", "NIP-11 %s: nip1=%d nip40=%d nip42=%d auth=%d capable=%d", s->url,
        nip(info, 1), nip(info, 40), nip(info, 42), info->limitation ? info->limitation->auth_required : 0, s->usable);
    nostr_nip11_free_info(info);
    if (!s->usable) {
        if (r->driver.boundary) r->driver.boundary(r->driver.user, s->url, false, "NIP-11 incompatible");
        return true;
    }
    if (retried) FIPSD_INFO("nostr", "NIP-11 %s: fetched after earlier failure; relay now usable", s->url);
    s->relay = create_relay(r, s->url);
    if (!s->relay) return false;
    /* One retry owner: auto-reconnect is off, so neither the pool's redial
     * nor the relay's message loop dials it. Joining the running pool leaves
     * the other relays' REQs alone. */
    nostr_simple_pool_add_relay(r->main_source.pool, nostr_relay_ref(s->relay));
    connect_relay(r, s);
    return true;
}
static session_slot *find_session(session_slot *slots, size_t cap, const char *id)
{
    uint64_t now = mono();
    for (size_t i = 0; i < cap; ++i) {
        session_slot *s = &slots[i];
        if (s->expires && s->expires <= now) { free(s->offer); *s = (session_slot){0}; }
        if (s->expires && !strcmp(s->session, id)) return s;
    }
    return NULL;
}
static session_slot *reserve_session(fipsd_nostr_runtime *r, const fipsd_nostr_traversal *p, bool outbound)
{
    session_slot *slots = outbound ? r->outgoing : r->sessions;
    size_t cap = outbound ? r->outgoing_cap : r->session_cap;
    if (find_session(slots, cap, p->session_id)) return NULL;
    size_t active = 0, sender = 0; session_slot *empty = NULL;
    for (size_t i = 0; i < cap; ++i) {
        session_slot *s = &slots[i];
        if (outbound && s->active && s->offer && !strcmp(s->offer->recipient_npub, p->recipient_npub)) return NULL;
        if (!s->expires && !empty) empty = s;
        if (s->active && !s->outbound) { ++active; if (!strcmp(s->sender, p->sender_npub)) ++sender; }
    }
    if (!empty || (!outbound && ((r->incoming_cap && active >= r->incoming_cap) ||
        (r->sender_cap && sender >= r->sender_cap)))) return NULL;
    /* Refuse when full: never evict a remembered unexpired session to admit an
     * attacker-selected fresh session (upstream 2026-11-12 replay guarantee). */
    *empty = (session_slot){.expires = fn_add(mono(), fn_mul1000(r->replay)), .active = true, .outbound = outbound};
    memcpy(empty->sender, p->sender_npub, sizeof(empty->sender));
    memcpy(empty->session, p->session_id, sizeof(empty->session));
    if (outbound) {
        empty->offer = malloc(sizeof(*p));
        if (!empty->offer) { *empty = (session_slot){0}; return NULL; }
        *empty->offer = *p;
    }
    return empty;
}
static void awaiting(fipsd_nostr_runtime *r)
{
    bool any = false;
    for (size_t i = 0; i < r->outgoing_cap; ++i) if (r->outgoing[i].active) any = true;
    fipsd_signal_router_awaiting(&r->router, any);
}
static bool traversal_peer(const fipsd_config_value *p)
{
    if (fipsd_config_bool(fipsd_config_member(p, "via_nostr"))) return true;
    const fipsd_config_value *addresses = fipsd_config_member(p, "addresses");
    for (size_t i = 0; i < fipsd_config_count(addresses); ++i) {
        const fipsd_config_value *a = fipsd_config_at(addresses, i);
        const char *transport = fipsd_config_string(fipsd_config_member(a, "transport"));
        const char *addr = fipsd_config_string(fipsd_config_member(a, "addr"));
        if (transport && addr && !strcmp(transport, "udp") && !strcmp(addr, "nat")) return true;
    }
    return false;
}

static size_t admitted_index(const fipsd_nostr_runtime *r, const uint8_t key[32])
{
    size_t i = 0;
    while (i < r->admitted_count && memcmp(r->admitted[i], key, 32)) ++i;
    return i;
}
bool fipsd_nostr_runtime_peer_admitted(fipsd_nostr_runtime *r, const uint8_t key[32])
{
    pthread_mutex_lock(&r->admit_mu);
    bool admitted = admitted_index(r, key) < r->admitted_count;
    pthread_mutex_unlock(&r->admit_mu);
    return admitted;
}
/* Upstream's offer peer set: the configured peers that use Nostr traversal,
 * which Node::update_peers also changes at run time. Here those are the
 * published configuration's and the host's runtime peers. */
static bool traversal_allowed(fipsd_nostr_runtime *r, const fips_peer_identity *sender)
{
    if (fipsd_nostr_runtime_peer_admitted(r, sender->pubkey.bytes)) return true;
    if (!r->node) {
        /* Standalone runtime has no reload source; use the validated startup set. */
        char hex[65]; sodium_bin2hex(hex, sizeof hex, sender->pubkey.bytes, 32);
        peer_slot *p = peer(r, hex, false);
        return p && p->traversal_configured;
    }
    /* For configured peers a published config is the authority, not a TRACK
     * command or cached advert. Hold one immutable generation through the
     * admission decision. */
    GoRefPtr ref = fipsd_node_config(r->node);
    if (!ref.ptr) return false;
    const fipsd_config_value *peers = fipsd_config_get(ref.ptr, "peers");
    bool allowed = false;
    for (size_t i = 0; !allowed && i < fipsd_config_count(peers); ++i) {
        const fipsd_config_value *p = fipsd_config_at(peers, i);
        const char *npub = fipsd_config_string(fipsd_config_member(p, "npub"));
        fips_peer_identity configured;
        allowed = traversal_peer(p) && npub &&
            fips_peer_identity_from_npub(r->secp, npub, strlen(npub), &configured) == FIPS_IDENTITY_OK &&
            !memcmp(sender->pubkey.bytes, configured.pubkey.bytes, sizeof sender->pubkey.bytes);
    }
    go_refptr_release(&ref);
    return allowed;
}

static void clear_early(early_offer *slot)
{
    nostr_event_free(slot->event);
    *slot = (early_offer){0};
}

static void expire_early(fipsd_nostr_runtime *r, uint64_t now)
{
    for (size_t i = 0; i < EARLY_OFFER_SLOTS; ++i)
        if (r->early[i].event && r->early[i].until <= now) clear_early(&r->early[i]);
}

/* The enclosing, already-verified event is revalidated when admitted:
 * both NIP-40 and the inner offer have their own expiry. Do not answer,
 * reserve a session, or share candidates for an unadmitted sender. */
static bool hold_early(fipsd_nostr_runtime *r, const uint8_t key[32], NostrEvent *event, uint64_t now)
{
    expire_early(r, now);
    early_offer *empty = NULL;
    for (size_t i = 0; i < EARLY_OFFER_SLOTS; ++i) {
        early_offer *slot = &r->early[i];
        if (!slot->event && !empty) empty = slot;
        if (slot->event && !memcmp(slot->sender, key, 32)) return false;
    }
    if (!empty) return false;
    *empty = (early_offer){.event = event, .until = fn_add(now, EARLY_OFFER_MS)};
    memcpy(empty->sender, key, 32);
    return true;
}
static void receive_signal(fipsd_nostr_runtime *r, NostrEvent *e, bool may_defer)
{
    fipsd_nostr_traversal p; fipsd_nostr_freshness fresh;
    fipsd_nostr_status status = fipsd_nostr_traversal_open(r->identity, e, wall(), fn_mul1000(r->signal_ttl), &p, &fresh);
    if (status != FIPSD_NOSTR_OK) { nostr_event_free(e); return; }
    if (p.answer) {
        session_slot *s = NULL;
        for (size_t i = 0; i < r->outgoing_cap; ++i) {
            session_slot *candidate = &r->outgoing[i];
            if (candidate->active && candidate->outbound && candidate->offer &&
                !strcmp(candidate->offer->nonce, p.in_reply_to) &&
                !strcmp(candidate->offer->recipient_npub, p.sender_npub)) { s = candidate; break; }
        }
        if (s && fipsd_nostr_traversal_answer_for_offer(s->offer, &p, wall(), fn_mul1000(r->signal_ttl), &fresh) == FIPSD_NOSTR_OK) {
            uint64_t now = wall(), received = p.offer_received_at;
            uint64_t distance = received > now ? received - now : now - received;
            if (p.has_offer_received_at && distance <= fn_add(fn_mul1000(r->signal_ttl), FIPSD_NOSTR_SKEW_MS) &&
                now <= INT64_MAX && received <= INT64_MAX && p.issued_at <= INT64_MAX && s->offer->issued_at <= INT64_MAX) {
                int64_t first = (int64_t)received - (int64_t)s->offer->issued_at;
                int64_t second = (int64_t)p.issued_at - (int64_t)now;
                int64_t skew = first / 2 + second / 2 + (first % 2 + second % 2) / 2;
                fips_peer_identity sender;
                if (fips_peer_identity_from_npub(r->secp, p.sender_npub, strlen(p.sender_npub), &sender) == FIPS_IDENTITY_OK) {
                    char hex[65]; sodium_bin2hex(hex, sizeof(hex), sender.pubkey.bytes, 32);
                    fipsd_nostr_failure_skew(&r->failures, hex, skew, now);
                }
            }
            free(s->offer); *s = (session_slot){0};
            if (r->driver.traversal_answer) r->driver.traversal_answer(r->driver.user, &p);
        }
    } else {
        fips_peer_identity sender;
        bool valid_sender = fips_peer_identity_from_npub(r->secp, p.sender_npub,
            strlen(p.sender_npub), &sender) == FIPS_IDENTITY_OK;
        bool allowed = r->open || (valid_sender && traversal_allowed(r, &sender));
        if (!allowed) {
            uint64_t now = mono();
            ++r->offer_refused;
            FIPSD_DEBUG("nostr", "traversal offer from non-traversal peer refused sender=%s", p.sender_npub);
            if (now >= r->offer_warn_at) {
                FIPSD_WARN("nostr", "traversal offers from non-traversal peers refused sender=%s count=%llu",
                    p.sender_npub, (unsigned long long)r->offer_refused);
                r->offer_warn_at = fn_add(now, 60000); r->offer_refused = 0;
            }
            if (may_defer && r->defer_early_offers && !r->disabled && valid_sender &&
                hold_early(r, sender.pubkey.bytes, e, now)) {
                FIPSD_DEBUG("nostr", "traversal offer held pending runtime admission");
                if (r->driver.signal_admission) r->driver.signal_admission(r->driver.user, p.session_id, false);
                return;
            }
        }
        session_slot *s = allowed ? reserve_session(r, &p, false) : NULL;
        if (r->driver.signal_admission) r->driver.signal_admission(r->driver.user, p.session_id, s != NULL);
        if (s && (!r->driver.traversal_offer || !r->driver.traversal_offer(r->driver.user, &p))) {
            s->active = false;
            FIPSD_DEBUG("nostr", "traversal offer refused by driver (8hvs6.3 attachment seam)");
        }
    }
    awaiting(r); nostr_event_free(e);
}
static void take_early(fipsd_nostr_runtime *r, const char *hex, bool apply)
{
    if (!r->defer_early_offers) return;
    expire_early(r, mono());
    uint8_t key[32];
    if (sodium_hex2bin(key, sizeof key, hex, 64, NULL, NULL, NULL)) return;
    for (size_t i = 0; i < EARLY_OFFER_SLOTS; ++i) {
        early_offer *slot = &r->early[i];
        if (!slot->event || memcmp(slot->sender, key, 32)) continue;
        if (apply && !fipsd_nostr_runtime_peer_admitted(r, key)) return;
        NostrEvent *event = slot->event;
        *slot = (early_offer){0};
        if (apply) {
            FIPSD_DEBUG("nostr", "replaying deferred traversal offer after runtime admission");
            receive_signal(r, event, false);
        } else nostr_event_free(event);
        break;
    }
}
/* A refetch waiting out a relay's rate limit fails with its connection or
 * the actor: SKIPPED, as any refetch that could not complete. */
static void abandon_query_retry(fipsd_nostr_runtime *r)
{
    if (!r->query_retry_at) return;
    r->query_retry_at = 0;
    if (r->driver.refetch_result) r->driver.refetch_result(r->driver.user, r->query_peer, FIPSD_REFETCH_SKIPPED);
}
/* The refetch's pool and result go; no outcome is reported. */
static void drop_query(fipsd_nostr_runtime *r)
{
    nostr_simple_pool_set_subscription_callback(r->query_source.pool, NULL, NULL);
    nostr_simple_pool_stop(r->query_source.pool);
    nostr_simple_pool_free(r->query_source.pool); r->query_source.pool = NULL;
    nostr_event_free(r->query_best); r->query_best = NULL; r->query_deadline = 0;
}
static void finish_query(fipsd_nostr_runtime *r, bool complete)
{
    if (!r->query_source.pool) return;
    peer_slot *p = peer(r, r->query_peer, false);
    bool valid = false; uint64_t next = 0, expires = 0, now = wall(); fipsd_nostr_advert advert;
    if (r->query_best) {
        next = (uint64_t)r->query_best->created_at;
        if (next > now / 1000) next = now / 1000;
        valid = fn_advert_decode(r->query_best, now, fn_mul1000(r->advert_ttl), &advert, &expires) == FIPSD_NOSTR_OK;
    }
    if (!p && valid) p = peer(r, r->query_peer, true);
    fipsd_nostr_refetch_outcome outcome = fipsd_nostr_refetch_decide(complete,
        r->query_any, r->query_best != NULL, valid, p != NULL,
        p && p->advert, p ? p->created : 0, next);
    if (outcome == FIPSD_REFETCH_REFRESHED && !cache_decoded(r, r->query_best, &advert, expires, now, false)) outcome = FIPSD_REFETCH_SKIPPED;
    if (outcome == FIPSD_REFETCH_EVICTED && p) {
        free(p->advert); p->advert = NULL; p->expires = 0; p->created = 0; p->id[0] = 0;
    }
    if (outcome == FIPSD_REFETCH_REFRESHED || outcome == FIPSD_REFETCH_EVICTED)
        fipsd_nostr_failure_refresh(&r->failures, r->query_peer);
    drop_query(r);
    if (r->driver.refetch_result) r->driver.refetch_result(r->driver.user, r->query_peer, outcome);
}
static void start_query(fipsd_nostr_runtime *r, const char *key, bool retry)
{
    if (r->query_source.pool || r->query_retry_at || r->query_serial == UINT_MAX) {
        if (r->driver.refetch_result) r->driver.refetch_result(r->driver.user, key, FIPSD_REFETCH_SKIPPED);
        return;
    }
    uint64_t expected = 0; const char *urls[RELAY_MAX]; size_t n = 0;
    /* An advert relay whose NIP-11 is still unknown counts as offline too. */
    for (size_t i = 0; i < r->relay_count; ++i) if (r->relays[i].probing && r->relays[i].adverts) goto skipped;
    for (size_t i = 0; i < r->relay_count; ++i) if (r->relays[i].usable && r->relays[i].adverts) {
        /* Absence requires every configured compatible advert relay. A relay
         * offline at fetch start is failure, never evidence of absence. */
        if (!nostr_relay_is_connected(r->relays[i].relay)) goto skipped;
        expected |= UINT64_C(1) << i; urls[n++] = r->relays[i].url;
    }
    if (!n) goto skipped;
    /* Counted against each relay's stated cap (nostrc-iyyk8): an overlapping
     * replacement advert REQ takes over first; a relay still without room
     * (the gate admits none such) makes the refetch fail, not overrun it. */
    for (size_t i = 0; i < r->relay_count; ++i) if (expected & (UINT64_C(1) << i)) {
        relay_slot *s = &r->relays[i];
        if (s->max_subs > 0 && subscriptions_open(r, i) + 1 > s->max_subs && !swap_advert_now(s)) goto skipped;
    }
    NostrSimplePool *pool = nostr_simple_pool_new(); if (!pool) goto skipped;
    r->query_source = (callback_source){r, pool, ++r->query_serial};
    r->query_eose = 0; r->query_expected = expected; r->query_any = false; r->query_retried = retry;
    memcpy(r->query_peer, key, 65);
    r->query_deadline = fn_add(mono(), 10000); /* failure deadline, NEVER successful completion */
    nostr_simple_pool_set_auto_unsub_on_eose(pool, true);
    nostr_simple_pool_set_event_middleware_ex(pool, middleware, &r->query_source);
    nostr_simple_pool_set_subscription_callback(pool, subscription, &r->query_source);
    for (size_t i = 0; i < r->relay_count; ++i) if (expected & (UINT64_C(1) << i))
        nostr_simple_pool_add_relay(pool, nostr_relay_ref(r->relays[i].relay));
    NostrFilters *fs = nostr_filters_new();
    if (!fs || !filter_add(fs, advert_filter(r, key, true))) {
        if (fs) nostr_filters_free(fs);
        finish_query(r, false); return;
    }
    nostr_simple_pool_subscribe_async(pool, urls, n, *fs, false); nostr_filters_free(fs);
    nostr_simple_pool_start(pool);
    if (!atomic_load(&pool->running)) finish_query(r, false);
    return;
skipped:
    if (r->driver.refetch_result) r->driver.refetch_result(r->driver.user, key, FIPSD_REFETCH_SKIPPED);
}
static void send_signal(fipsd_nostr_runtime *r, message *m)
{
    fipsd_nostr_traversal *p = m->signal; NostrEvent *e = NULL;
    session_slot *s = NULL;
    if (!p->answer) {
        s = m->kind == RESEND ? find_session(r->outgoing, r->outgoing_cap, p->session_id) : reserve_session(r, p, true);
        if (!s || (m->kind == RESEND && (!s->active || !s->offer || strcmp(s->offer->nonce, p->nonce)))) {
            if (r->driver.signal_result) r->driver.signal_result(r->driver.user, p->session_id, false, m->kind == RESEND);
            return;
        }
    }
    awaiting(r);
    if (fipsd_nostr_traversal_build(r->identity, m->peer, p, wall() / 1000, r->signal_ttl, &e) != FIPSD_NOSTR_OK) {
        if (s) { free(s->offer); *s = (session_slot){0}; }
        awaiting(r);
        if (r->driver.signal_result) r->driver.signal_result(r->driver.user, p->session_id, false, m->kind == RESEND);
        return;
    }
    bool accepted = false;
    peer_slot *target = peer(r, m->peer, false);
    for (size_t i = 0; i < r->relay_count && !canceled(r); ++i) {
        relay_slot *relay = &r->relays[i]; bool selected = relay->signals;
        /* Remote hints are bounded and may choose only probed configured
         * relays: never let an advert turn into arbitrary network destinations. */
        if (target && target->advert && target->advert->has_relays) {
            selected = false;
            for (size_t j = 0; j < target->advert->relay_count; ++j)
                if (!strcmp(relay->url, target->advert->relays[j])) selected = true;
        }
        if (relay->usable && selected && nostr_relay_is_connected(relay->relay)) {
            bool ok = published(r, relay, e); accepted = accepted || ok;
        }
    }
    nostr_event_free(e);
    if (s && !accepted) { free(s->offer); *s = (session_slot){0}; awaiting(r); }
    if (r->driver.signal_result) r->driver.signal_result(r->driver.user, p->session_id, accepted, m->kind == RESEND);
}
static void record_failure(fipsd_nostr_runtime *r, const char *key)
{
    fipsd_nostr_failure_decision decision = fipsd_nostr_failure_record(&r->failures, key, wall());
    if (decision.warn) FIPSD_WARN("nostr", "peer traversal failed; streak=%u", decision.streak);
    if (decision.crossed_threshold) start_query(r, key, false);
}
static void process(fipsd_nostr_runtime *r, message *m)
{
    if (m->query) {
        if (!r->query_source.pool || m->query != r->query_source.id) return;
        if (m->kind == EVENT) {
            const NostrEvent *e = m->event;
            if (!e || !e->pubkey || strcmp(e->pubkey, r->query_peer) ||
                e->kind != NOSTR_KIND_FIPS_OVERLAY_ADVERT) return;
            if (fn_advert_screen(e, r->app) != FIPSD_NOSTR_OK) {
                r->query_any = true; /* malformed matching response isn't proof of absence */
                return;
            }
            if (!advert_authentic(r, e)) return; /* a forgery is not a result */
            r->query_any = true;
            if (!r->query_best || e->created_at > r->query_best->created_at ||
                (e->created_at == r->query_best->created_at && strcmp(e->id, r->query_best->id) < 0)) {
                nostr_event_free(r->query_best); r->query_best = m->event; m->event = NULL;
            }
        } else if (m->kind == EOSE && m->relay < r->relay_count) {
            r->query_eose |= UINT64_C(1) << m->relay;
            if (r->query_eose == r->query_expected) finish_query(r, true);
        } else if (m->kind == CLOSED) {
            /* The refetch is sent again once (nostrc-iyyk8, as nostrc-da3zw
             * recovers its replacement advert REQ):
             *   "error:" (a cap)   at once, where an overlapping replacement
             *                      advert REQ takes over to make room;
             *   "rate-limited:"    not before the relay's backoff deadline
             *                      (its ladder), which the actor's select
             *                      waits for.
             * Any other refusal, a second CLOSED, or a cap with no room to
             * make fails the refetch. */
            relay_slot *s = m->relay < r->relay_count ? &r->relays[m->relay] : NULL;
            bool again = !r->query_retried && s &&
                nostr_simple_pool_classify_closed(m->reason, NULL) == NOSTR_POOL_RECOVERY_BACKOFF;
            if (again && !strncmp(m->reason, "rate-limited:", 13)) {
                r->query_retry_at = ladder(s);
                FIPSD_WARN("nostr", "CLOSED %s: %s; refetch sent again in %llu ms", s->url, m->reason,
                    (unsigned long long)(r->query_retry_at - mono()));
                drop_query(r);
            } else if (again && swap_advert_now(s)) {
                FIPSD_WARN("nostr", "CLOSED %s: %s; refetch sent again after its advert REQ swap", s->url, m->reason);
                char key[65]; memcpy(key, r->query_peer, sizeof key);
                drop_query(r);
                start_query(r, key, true);
            } else finish_query(r, false);
        }
        return;
    }
    relay_slot *s = m->relay < r->relay_count ? &r->relays[m->relay] : NULL;
    if (s && m->connection && m->connection != (uintptr_t)s->relay && m->kind != EVENT && m->kind != CLOSED) return;
    switch (m->kind) {
    case EVENT: cache(r, m->event, m->live); break;
    case EOSE:
        if (!s) break;
        if (s->advert_next && m->handle == s->advert_next->serial) {
            /* Make before break: the replacement has its history, so the
             * superseded advert REQ goes now; newly held authors' adverts are
             * offered at once if the relay is already live. */
            close_handle(&s->advert); s->advert = s->advert_next; s->advert_next = NULL; s->advert_eose = true;
        } else if (s->advert && m->handle == s->advert->serial) s->advert_eose = true;
        else if (s->traversal && m->handle == s->traversal->serial) s->traversal_eose = true;
        else break; /* a closed handle's */
        if (s->live) {
            /* A replacement advert REQ's history on a live relay. */
            if (s->adverts && r->startup_sweep.done) catchup(r, false, SIZE_MAX);
            break;
        }
        /* The live boundary: every REQ this relay carries has reached EOSE. */
        if (!s->advert_eose || !s->traversal_eose) break;
        /* A pending advert retry keeps its ladder position. */
        s->live = true; if (!s->advert_at) s->backoff = 1000;
        if (s->adverts) {
            if (r->startup_sweep.done) catchup(r, false, SIZE_MAX);
            else if (!arm_sweep(r)) {
                FIPSD_ERROR("nostr", "could not arm startup sweep timer");
                r->cancel.cancel(r->cancel.context);
                break;
            }
        }
        if (r->driver.boundary) r->driver.boundary(r->driver.user, s->url, true, NULL);
        publish_local(r, s, false);
        break;
    case CLOSED:
        if (!s) break;
        if (s->advert_next && m->handle == s->advert_next->serial) {
            if (m->recovery != NOSTR_POOL_RECOVERY_BACKOFF && m->recovery != NOSTR_POOL_RECOVERY_AWAIT_AUTH) {
                /* A verdict on this connection ("restricted:", "blocked:",
                 * ...): keep the advert REQ the relay serves. The relay's next
                 * connection opens one with the current author set. */
                FIPSD_WARN("nostr", "CLOSED %s: %s; keeping the current advert subscription", s->url, m->reason);
                close_handle(&s->advert_next);
                break;
            }
            /* A subscription cap or rate limit ("error:", "rate-limited:"), or
             * AUTH first: make room. The pool reissues the replacement on its
             * backoff or after AUTH, and its replay covers the advert gap;
             * traversal stays subscribed. */
            (void)swap_advert_now(s);
        } else if (s->advert && m->handle == s->advert->serial) s->advert_eose = false;
        else if (s->traversal && m->handle == s->traversal->serial) s->traversal_eose = false;
        else break; /* a closed handle's */
        FIPSD_WARN("nostr", "CLOSED %s: %s", s->url, m->reason);
        if (r->driver.boundary) r->driver.boundary(r->driver.user, s->url, false, m->reason);
        s->live = false;
        break;
    case DISCONNECTED:
        if (s && s->usable && !nostr_relay_is_connected(s->relay) && !s->retry_at) {
            if (r->driver.boundary) r->driver.boundary(r->driver.user, s->url, false, "connection lost");
            retry(r, s);
        }
        break;
    case AUTH: if (s && s->usable) authenticate(r, s); break;
    case TRACK: {
        take_early(r, m->peer, true);
        /* Held authors never exceed the cache (add_peer's bound), so an
         * open-discovery entry, the one nearest expiry, makes room. */
        peer_slot *p = peer(r, m->peer, true);
        if (!p) p = make_room(r, m->peer);
        if (p && !p->configured) {
            /* A cached advert is offered again, now as a held one, at the
             * replacement advert REQ's EOSE (catchup). Open discovery's filter
             * names no authors, so it needs no replacement. */
            p->configured = true; p->delivered = false;
            if (!r->open) r->adverts_dirty = true;
        }
        break;
    }
    case UNTRACK: {
        take_early(r, m->peer, false);
        peer_slot *p = peer(r, m->peer, false);
        if (p && p->configured && !p->listed) {
            free(p->advert); *p = (peer_slot){0};
            if (!r->open) r->adverts_dirty = true;
        }
        break;
    }
    case REFETCH: start_query(r, m->peer, false); break;
    case SEND: case RESEND: send_signal(r, m); break;
    case LOCAL_READY: publish_local(r, NULL, false); break;
    case OVERLAY: {
        /* Only an author the node took counts as delivered; a refused one
         * stays cached and undelivered for the next catch-up or re-offer. */
        peer_slot *p = peer(r, m->peer, false);
        if (p && p->advert && !strcmp(p->id, m->event_id)) {
            if (m->success) p->delivered = true;
            else FIPSD_DEBUG("nostr", "advert from %.16s not taken by the node: %s", m->peer, m->reason);
        }
        break;
    }
    case REOFFER:
        if (r->startup_sweep.done) catchup(r, false, m->limit);
        break;
    case RECONSIDER: {
        /* nostrc-ka1el: an IK leg toward this held author ended with no link,
         * after the traversal actor declined this advert because the leg was
         * pending, or after the advert's own traversal handed off that leg.
         * The handoff counted as a success; its IK failure is a traversal
         * failure, so a peer that never authenticates reaches the streak's
         * cooldown rather than retrying without bound. Then offer the advert
         * again only while it is still the author's cached, unexpired one and
         * the author is held and out of cooldown; a newer advert was offered
         * on its own arrival. */
        if (m->failed_handoff) record_failure(r, m->peer);
        peer_slot *p = peer(r, m->peer, false);
        const fipsd_nostr_failure *failure = p ? fipsd_nostr_failure_get(&r->failures, p->key) : NULL;
        if (p && p->configured && p->advert && !strcmp(p->id, m->event_id) &&
            p->expires > wall() && !r->disabled && r->driver.dial_candidate &&
            (!failure || failure->cooldown_ms <= wall())) {
            FIPSD_DEBUG("nostr", "advert from %.16s: IK leg ended unlinked, cached advert reconsidered", p->key);
            p->delivered = r->driver.dial_candidate(r->driver.user, p->key, p->advert, false);
        }
        break;
    }
    case FINISH: {
        session_slot *q = find_session(r->sessions, r->session_cap, m->reason); if (q) q->active = false;
        q = find_session(r->outgoing, r->outgoing_cap, m->reason); if (q) { free(q->offer); *q = (session_slot){0}; }
        awaiting(r); break;
    }
    case RESULT:
        if (m->success) fipsd_nostr_failure_success(&r->failures, m->peer, wall());
        else if (m->mismatch) fipsd_nostr_failure_mismatch(&r->failures, m->peer, wall(),
            r->mismatch_ms);
        else record_failure(r, m->peer);
        break;
    }
}
/* Whether the actor is asked to leave (the host stops) rather than failing. */
static bool leaving(fipsd_nostr_runtime *r)
{ return atomic_load(&r->stopping) || go_context_is_canceled(r->host_context); }
/* Recompute the health from the relay slots and publish a change: a token
 * on health_changed for whoever follows it (libfipsnode's notice fiber). */
static void publish_health(fipsd_nostr_runtime *r)
{
    fipsd_nostr_health h = {.state = FIPSD_NOSTR_HEALTH_CONNECTING, .relays = (unsigned)r->relay_count,
        .advert = r->advert_acked};
    bool adverts = false, signals = false, advert_live = false, signal_live = false, possible = false;
    for (size_t i = 0; i < r->relay_count; ++i) {
        const relay_slot *s = &r->relays[i];
        adverts |= s->adverts; signals |= s->signals;
        possible |= s->usable || s->probing;
        if (!s->usable) continue;
        ++h.usable;
        if (s->live) { ++h.live; advert_live |= s->adverts; signal_live |= s->signals; }
    }
    if (r->failed || (r->probed && !possible)) h.state = FIPSD_NOSTR_HEALTH_FAILED;
    else if (h.live && (!adverts || advert_live) && (!signals || signal_live)) h.state = FIPSD_NOSTR_HEALTH_UP;
    pthread_mutex_lock(&r->health_mu);
    bool changed = memcmp(&h, &r->health, sizeof h) != 0;
    if (changed) r->health = h;
    pthread_mutex_unlock(&r->health_mu);
    if (changed) (void)go_channel_try_send(r->health_changed, NULL);
}
static bool startup(fipsd_nostr_runtime *r)
{
    NostrSimplePool *pool = nostr_simple_pool_new();
    if (!pool) return false;
    /* Main-pool REQs are handles only (open_relay); no shared template. */
    r->main_source = (callback_source){r, pool, 0};
    nostr_simple_pool_set_auto_unsub_on_eose(pool, false);
    if (!nostr_simple_pool_set_recovery_window(pool, (unsigned)r->advert_ttl) ||
        !nostr_simple_pool_set_closed_backoff(pool, 1000, (unsigned)RETRY_MAX_MS)) return false;
    size_t candidates = 0; r->starting = true;
    for (size_t i = 0; i < r->relay_count && !canceled(r); ++i) {
        relay_slot *s = &r->relays[i];
        if (!probe(r, s)) return false;
        if (s->usable || s->probing) ++candidates;
    }
    r->starting = false; r->probed = true;
    if (!candidates || canceled(r)) return false;
    nostr_simple_pool_start(pool);
    if (!atomic_load(&pool->running)) return false;
    for (size_t i = 0; i < r->relay_count; ++i)
        if (r->relays[i].usable && !r->relays[i].retry_at && !open_relay(r, &r->relays[i])) return false;
    if (r->advertise) { r->ticker = create_ticker((size_t)fn_mul1000(r->refresh)); if (!r->ticker) return false; }
    return true;
}
static void *run(void *user)
{
    fipsd_nostr_runtime *r = user;
    bool up = startup(r);
    if (!up) {
        FIPSD_ERROR("nostr", "rendezvous startup failed; no compatible relay runtime");
        if (!leaving(r)) r->failed = true;
    }
    publish_health(r);
    if (up) while (!canceled(r)) {
        uint64_t now = mono(), deadline = UINT64_MAX;
        if (r->query_deadline) deadline = r->query_deadline;
        if (r->query_retry_at && r->query_retry_at < deadline) deadline = r->query_retry_at;
        for (size_t i = 0; i < r->relay_count; ++i) {
            if (r->relays[i].retry_at && r->relays[i].retry_at < deadline) deadline = r->relays[i].retry_at;
            if (r->relays[i].advert_at && r->relays[i].advert_at < deadline) deadline = r->relays[i].advert_at;
        }
        for (size_t i = 0; i < r->session_cap; ++i)
            if (r->sessions[i].expires && r->sessions[i].expires < deadline) deadline = r->sessions[i].expires;
        for (size_t i = 0; i < r->outgoing_cap; ++i)
            if (r->outgoing[i].expires && r->outgoing[i].expires < deadline) deadline = r->outgoing[i].expires;
        if (r->defer_early_offers)
            for (size_t i = 0; i < EARLY_OFFER_SLOTS; ++i)
                if (r->early[i].event && r->early[i].until < deadline) deadline = r->early[i].until;
        void *payload = NULL;
        GoSelectCase cases[] = {
            {.op = GO_SELECT_RECEIVE, .chan = go_context_done(r->cancel.context)},
            {.op = GO_SELECT_RECEIVE, .chan = r->commands, .recv_buf = &payload},
            {.op = GO_SELECT_RECEIVE, .chan = r->incoming, .recv_buf = &payload},
            {.op = GO_SELECT_RECEIVE, .chan = r->router.signals, .recv_buf = &payload},
            {.op = GO_SELECT_RECEIVE, .chan = r->ticker ? r->ticker->c : NULL},
            {.op = GO_SELECT_RECEIVE, .chan = r->sweep_wake}
        };
        size_t count = sizeof(cases) / sizeof(cases[0]);
        GoSelectResult selected = deadline == UINT64_MAX ?
            (GoSelectResult){.selected_case = go_select(cases, count)} :
            go_select_timeout(cases, count, deadline > now ? deadline - now : 0);
        if (selected.selected_case == 0) break;
        if (selected.selected_case == 1 || selected.selected_case == 2) { process(r, payload); discard(payload); }
        else if (selected.selected_case == 3) receive_signal(r, payload, true);
        else if (selected.selected_case == 4) publish_local(r, NULL, true);
        /* Coalesce a burst of TRACK/UNTRACKs (host peer_add/_remove) into one
         * advert REQ replacement: take the commands already queued, in order. */
        for (size_t k = 0; r->adverts_dirty && k < 64 && !canceled(r); ++k) {
            void *more = NULL;
            if (go_channel_try_receive(r->commands, &more)) break;
            process(r, more); discard(more);
        }
        if (r->adverts_dirty && !canceled(r)) {
            r->adverts_dirty = false;
            if (!resubscribe_adverts(r)) r->cancel.cancel(r->cancel.context);
        }
        now = mono();
        if (r->defer_early_offers) expire_early(r, now);
        if (fn_sweep_take(&r->startup_sweep, now)) {
            stop_sweep_timer(r);
            if (!canceled(r)) catchup(r, true, SIZE_MAX);
        }
        if (r->query_deadline && r->query_deadline <= now) finish_query(r, false);
        if (r->query_retry_at && r->query_retry_at <= now && !canceled(r)) {
            r->query_retry_at = 0;
            char key[65]; memcpy(key, r->query_peer, sizeof key);
            start_query(r, key, true);
        }
        for (size_t i = 0; i < r->relay_count && !canceled(r); ++i) {
            relay_slot *s = &r->relays[i];
            if (s->retry_at && s->retry_at <= now) {
                if (!s->probing) connect_relay(r, s);
                else if (!probe(r, s)) r->cancel.cancel(r->cancel.context);
            }
            if (s->advert_at && s->advert_at <= now) {
                s->advert_at = 0; /* not live: its next EOSE republishes */
                if (s->live && nostr_relay_is_connected(s->relay)) publish_local(r, s, false);
            }
        }
        /* Reap timed-out reservations, without a periodic relay query. */
        find_session(r->sessions, r->session_cap, ""); find_session(r->outgoing, r->outgoing_cap, ""); awaiting(r);
        publish_health(r);
    }
    /* Leaving while the host runs on: the mailbox ran out, or a REQ or a
     * relay could not be made. The rendezvous is gone for this run. */
    if (up && !leaving(r)) {
        FIPSD_ERROR("nostr", "rendezvous runtime stopped on an error; no relay runtime until the node restarts");
        r->failed = true;
    }
    for (size_t i = 0; i < r->relay_count; ++i) r->relays[i].live = false;
    publish_health(r);
    stop_sweep_timer(r);
    if (r->ticker) { stop_ticker(r->ticker); r->ticker = NULL; }
    if (r->query_source.pool) finish_query(r, false);
    abandon_query_retry(r);
    if (r->main_source.pool) {
        for (size_t i = 0; i < r->relay_count; ++i) close_relay(&r->relays[i]);
        nostr_simple_pool_stop(r->main_source.pool);
        for (size_t i = 0; i < r->relay_count; ++i) if (r->relays[i].relay) {
            nostr_relay_set_auth_callback(r->relays[i].relay, NULL, NULL);
            nostr_relay_set_state_callback(r->relays[i].relay, NULL, NULL);
            nostr_relay_request_close(r->relays[i].relay);
        }
        nostr_simple_pool_free(r->main_source.pool); r->main_source.pool = NULL;
    }
    for (size_t i = 0; i < r->relay_count; ++i) if (r->relays[i].relay) {
        nostr_relay_unref(r->relays[i].relay); r->relays[i].relay = NULL;
    }
    return NULL;
}
static int start(fipsd_subsystem *sub, fipsd_runtime *host)
{
    fipsd_nostr_runtime *r = sub->user;
    if (!r->identity && r->node) r->identity = fipsd_node_identity(r->node);
    if (!r->identity || r->started) return -1;
    fips_xonly_pubkey key = fips_identity_pubkey(r->identity);
    sodium_bin2hex(r->key, sizeof(r->key), key.bytes, 32);
    r->host_context = fipsd_runtime_context(host);
    r->cancel = go_context_with_cancel(r->host_context);
    if (!r->cancel.context) return -1;
    if (!fipsd_signal_router_init(&r->router, r->key, mono(), fn_mul1000(r->replay))) return -1;
    r->router_ready = true;
    if (r->driver.start && r->driver.start(r->driver.user, host, r->identity)) return -1;
    if (pthread_create(&r->thread, NULL, run, r)) {
        if (r->driver.stop) r->driver.stop(r->driver.user);
        return -1;
    }
    r->started = true; return 0;
}
static void stop(fipsd_subsystem *sub, fipsd_runtime *host)
{
    (void)host; fipsd_nostr_runtime *r = sub->user;
    if (!r->started) return;
    atomic_store(&r->stopping, true);
    r->cancel.cancel(r->cancel.context);
    pthread_join(r->thread, NULL); r->started = false;
    if (r->driver.stop) r->driver.stop(r->driver.user);
}
static uint64_t setting(const fipsd_config *c, const char *name)
{
    char path[160]; snprintf(path, sizeof(path), "node.rendezvous.nostr.%s", name);
    return fipsd_config_uint(fipsd_config_get(c, path));
}
static bool add_relays(fipsd_nostr_runtime *r, const fipsd_config *config, const char *path, bool signals)
{
    const fipsd_config_value *list = fipsd_config_get(config, path);
    if (fipsd_config_count(list) > FIPSD_NOSTR_RELAYS_MAX) return false;
    for (size_t i = 0; i < fipsd_config_count(list); ++i) {
        char url[FIPSD_NOSTR_URL_MAX + 1];
        if (!fn_relay_normalize(fipsd_config_string(fipsd_config_at(list, i)), url)) return false;
        size_t j = 0;
        while (j < r->relay_count && strcmp(r->relays[j].url, url)) ++j;
        if (j == r->relay_count) {
            if (j == RELAY_MAX) return false;
            memcpy(r->relays[j].url, url, strlen(url) + 1); r->relays[j].backoff = 1000; ++r->relay_count;
        }
        if (signals) {
            r->relays[j].signals = true;
            memcpy(r->inbox.relays[r->inbox.count++], url, strlen(url) + 1);
        } else r->relays[j].adverts = true;
    }
    return true;
}
fipsd_nostr_runtime *fipsd_nostr_runtime_create(const fipsd_config *c, const fips_identity *id,
    const fipsd_node_context *node, fipsd_rendezvous_driver driver)
{
    fipsd_nostr_runtime *r = calloc(1, sizeof(*r)); if (!r) return NULL;
    r->subsystem = (fipsd_subsystem){"nostr-rendezvous", start, stop, r};
    r->sweep_delay_ms = fn_mul1000(setting(c, "startup_sweep_delay_secs"));
    r->identity = id; r->node = node; r->driver = driver;
    const char *app = fipsd_config_string(fipsd_config_get(c, "node.rendezvous.nostr.app"));
    const char *policy = fipsd_config_string(fipsd_config_get(c, "node.rendezvous.nostr.policy"));
    r->app = app ? strdup(app) : NULL; r->open = policy && !strcmp(policy, "open");
    r->disabled = !policy || !strcmp(policy, "disabled");
    r->advertise = fipsd_config_bool(fipsd_config_get(c, "node.rendezvous.nostr.advertise"));
    r->advert_ttl = setting(c, "advert_ttl_secs"); r->refresh = setting(c, "advert_refresh_secs");
    r->signal_ttl = setting(c, "signal_ttl_secs"); r->replay = setting(c, "replay_window_secs");
    r->peer_cap = (size_t)setting(c, "advert_cache_max_entries");
    r->session_cap = (size_t)setting(c, "seen_sessions_max_entries");
    r->outgoing_cap = (size_t)setting(c, "open_discovery_max_pending");
    if (!r->outgoing_cap || r->outgoing_cap > r->peer_cap) r->outgoing_cap = r->peer_cap;
    r->incoming_cap = (size_t)setting(c, "max_concurrent_incoming_offers");
    r->sender_cap = (size_t)setting(c, "max_concurrent_offers_per_npub");
    r->mismatch_ms = fn_mul1000(setting(c, "protocol_mismatch_cooldown_secs"));
    if (!r->app || strlen(r->app) > 256 || r->advert_ttl < 2 || r->advert_ttl > UINT_MAX ||
        !r->signal_ttl || r->signal_ttl > UINT_MAX || !r->replay || r->replay > UINT_MAX || !r->peer_cap || r->peer_cap > PEER_MAX ||
        !r->session_cap || r->session_cap > 65536 || !r->refresh) goto fail;
    if (r->refresh >= r->advert_ttl) r->refresh = r->advert_ttl > 1 ? r->advert_ttl / 2 : 1;
    r->peers = calloc(r->peer_cap, sizeof(*r->peers)); r->sessions = calloc(r->session_cap, sizeof(*r->sessions));
    r->outgoing = calloc(r->outgoing_cap, sizeof(*r->outgoing));
    r->incoming = go_channel_create(4096); r->commands = go_channel_create(64);
    r->sweep_wake = go_channel_create(1); r->health_changed = go_channel_create(1);
    if (!r->peers || !r->sessions || !r->outgoing || !r->incoming || !r->commands || !r->sweep_wake ||
        !r->health_changed ||
        fips_identity_init_secp(fipsd_host_os_entropy(), &r->secp) != FIPS_IDENTITY_OK ||
        !fipsd_nostr_failure_init(&r->failures, (size_t)setting(c, "failure_state_max_entries"),
            (uint32_t)setting(c, "failure_streak_threshold"), fn_mul1000(setting(c, "extended_cooldown_secs")),
            fn_mul1000(setting(c, "warn_log_interval_secs")))) goto fail;
    if (!add_relays(r, c, "node.rendezvous.nostr.advert_relays", false) ||
        !add_relays(r, c, "node.rendezvous.nostr.dm_relays", true) || !r->relay_count) goto fail;
    r->local.has_relays = true; r->local.relay_count = r->inbox.count;
    memcpy(r->local.relays, r->inbox.relays, sizeof(r->local.relays));
    const fipsd_config_value *stun = fipsd_config_get(c, "node.rendezvous.nostr.stun_servers");
    r->local.stun_count = fipsd_config_count(stun); r->local.has_stun = true;
    if (r->local.stun_count > FIPSD_NOSTR_STUN_MAX) goto fail;
    for (size_t i = 0; i < r->local.stun_count; ++i) {
        const char *s = fipsd_config_string(fipsd_config_at(stun, i));
        if (!s || strlen(s) > FIPSD_NOSTR_URL_MAX) goto fail;
        memcpy(r->local.stun[i], s, strlen(s) + 1);
    }
    const fipsd_config_value *peers = fipsd_config_get(c, "peers");
    for (size_t i = 0; i < fipsd_config_count(peers); ++i) {
        const fipsd_config_value *p = fipsd_config_at(peers, i);
        const char *npub = fipsd_config_string(fipsd_config_member(p, "npub")); fips_peer_identity identity;
        if (!npub || fips_peer_identity_from_npub(r->secp, npub, strlen(npub), &identity) != FIPS_IDENTITY_OK) goto fail;
        char key[65]; sodium_bin2hex(key, sizeof(key), identity.pubkey.bytes, 32);
        peer_slot *slot = peer(r, key, true); if (!slot) goto fail; slot->configured = slot->listed = true;
        slot->traversal_configured = traversal_peer(p);
    }
    /* Runtime peers take the cache slots the configured ones leave. */
    for (size_t i = 0; i < r->peer_cap; ++i) if (!r->peers[i].listed) ++r->admitted_cap;
    r->admitted = r->admitted_cap ? calloc(r->admitted_cap, sizeof *r->admitted) : NULL;
    if ((r->admitted_cap && !r->admitted) || pthread_mutex_init(&r->admit_mu, NULL)) goto fail;
    r->admit_ready = true;
    if (pthread_mutex_init(&r->health_mu, NULL)) goto fail;
    r->health_ready = true;
    r->health = (fipsd_nostr_health){.state = FIPSD_NOSTR_HEALTH_CONNECTING, .relays = (unsigned)r->relay_count};
    if (r->driver.prepare && !r->driver.prepare(r->driver.user, c, r)) goto fail;
    return r;
fail:
    fipsd_nostr_runtime_destroy(r); return NULL;
}
fipsd_subsystem *fipsd_nostr_runtime_subsystem(fipsd_nostr_runtime *r) { return r ? &r->subsystem : NULL; }
void fipsd_nostr_runtime_defer_early_offers(fipsd_nostr_runtime *r)
{
    if (r) r->defer_early_offers = !r->open && !r->disabled;
}
void fipsd_nostr_runtime_destroy(fipsd_nostr_runtime *r)
{
    if (!r) return;
    if (r->started) stop(&r->subsystem, NULL);
    if (r->driver.destroy) r->driver.destroy(r->driver.user);
    if (r->cancel.context) { r->cancel.cancel(r->cancel.context); go_context_unref(r->cancel.context); }
    if (r->router_ready) fipsd_signal_router_clear(&r->router);
    for (size_t i = 0; i < EARLY_OFFER_SLOTS; ++i) clear_early(&r->early[i]);
    if (r->peers) for (size_t i = 0; i < r->peer_cap; ++i) free(r->peers[i].advert);
    if (r->sessions) for (size_t i = 0; i < r->session_cap; ++i) free(r->sessions[i].offer);
    if (r->outgoing) for (size_t i = 0; i < r->outgoing_cap; ++i) free(r->outgoing[i].offer);
    GoChannel *queues[] = {r->commands, r->incoming};
    for (size_t i = 0; i < 2; ++i) if (queues[i]) {
        void *m; while (go_channel_try_receive(queues[i], &m) == 0) discard(m); go_channel_unref(queues[i]);
    }
    fips_identity_destroy_secp(r->secp); fipsd_nostr_failure_clear(&r->failures);
    if (r->sweep_wake) go_channel_unref(r->sweep_wake);
    if (r->health_changed) go_channel_unref(r->health_changed);
    if (r->admit_ready) pthread_mutex_destroy(&r->admit_mu);
    if (r->health_ready) pthread_mutex_destroy(&r->health_mu);
    free(r->admitted);
    free(r->peers); free(r->sessions); free(r->outgoing); free(r->app); free(r->advertised); free(r);
}
static message *peer_command(message_kind kind, const char *key)
{
    if (!key_valid(key)) return NULL;
    message *m = new_message(kind); if (m) {
        uint8_t bytes[32]; sodium_hex2bin(bytes, 32, key, 64, NULL, NULL, NULL);
        sodium_bin2hex(m->peer, sizeof(m->peer), bytes, 32);
    }
    return m;
}
static bool command(fipsd_nostr_runtime *r, message *m)
{
    if (!m) return false;
    if (!r || go_channel_try_send(r->commands, m)) { discard(m); return false; }
    return true;
}
bool fipsd_nostr_runtime_track_peer(fipsd_nostr_runtime *r, const char *key) { return command(r, peer_command(TRACK, key)); }
bool fipsd_nostr_runtime_refetch(fipsd_nostr_runtime *r, const char *key) { return command(r, peer_command(REFETCH, key)); }
bool fipsd_nostr_runtime_peer_result(fipsd_nostr_runtime *r, const char *key, bool success, bool mismatch)
{
    message *m = peer_command(RESULT, key); if (m) { m->success = success; m->mismatch = mismatch; } return command(r, m);
}
bool fipsd_nostr_runtime_send_signal(fipsd_nostr_runtime *r, const char *key, const fipsd_nostr_traversal *p)
{
    message *m = peer_command(SEND, key);
    if (m && p) { m->signal = malloc(sizeof(*p)); if (m->signal) *m->signal = *p; }
    if (!m || !m->signal) { discard(m); return false; }
    return command(r, m);
}
bool fipsd_nostr_runtime_session_finished(fipsd_nostr_runtime *r, const char *id)
{
    if (!id || strlen(id) > FIPSD_NOSTR_SESSION_MAX) return false;
    message *m = new_message(FINISH); if (m) memcpy(m->reason, id, strlen(id) + 1); return command(r, m);
}

bool fipsd_nostr_runtime_overlay_result(fipsd_nostr_runtime *r, const char *key, const char *event_id, bool accepted, const char *reason)
{
    if (!key_valid(event_id)) return false;
    message *m = peer_command(OVERLAY, key);
    if (m) { memcpy(m->event_id, event_id, 65); m->success = accepted; snprintf(m->reason, sizeof m->reason, "%s", reason ? reason : ""); }
    return command(r, m);
}
bool fipsd_nostr_runtime_reconsider(fipsd_nostr_runtime *r, const char *key, const char *event_id, bool failed_handoff)
{
    if (!key_valid(event_id)) return false;
    message *m = peer_command(RECONSIDER, key);
    if (m) { memcpy(m->event_id, event_id, 65); m->failed_handoff = failed_handoff; }
    return command(r, m);
}
bool fipsd_nostr_runtime_reoffer(fipsd_nostr_runtime *r, size_t limit)
{
    message *m = new_message(REOFFER); if (m) m->limit = limit; return command(r, m);
}
bool fipsd_nostr_runtime_author_held(const fipsd_nostr_runtime *r, const char *key)
{
    for (size_t i = 0; r && key && i < r->peer_cap; ++i)
        if (r->peers[i].used && !strcmp(r->peers[i].key, key)) return r->peers[i].configured;
    return false;
}
bool fipsd_nostr_runtime_refresh_advert(fipsd_nostr_runtime *r)
{ return command(r, new_message(LOCAL_READY)); }
/* The set and the actor's queue change together, under admit_mu: a failed
 * enqueue leaves both as they were. */
static int runtime_peer(fipsd_nostr_runtime *r, const uint8_t key[32], bool add)
{
    char hex[65]; sodium_bin2hex(hex, sizeof hex, key, 32);
    message *m = peer_command(add ? TRACK : UNTRACK, hex);
    if (!m) return ENOMEM;
    pthread_mutex_lock(&r->admit_mu);
    size_t i = admitted_index(r, key);
    bool present = i < r->admitted_count;
    int rc = 0;
    if (present == add) {
        /* Already in the requested state: nothing to change or enqueue. */
    } else if (add && r->admitted_count == r->admitted_cap) {
        rc = ENOSPC;
    } else if (go_channel_try_send(r->commands, m)) {
        rc = EAGAIN;
    } else {
        m = NULL;
        if (add) memcpy(r->admitted[r->admitted_count++], key, 32);
        else memmove(r->admitted[i], r->admitted[--r->admitted_count], 32);
    }
    pthread_mutex_unlock(&r->admit_mu);
    discard(m);
    return rc;
}
int fipsd_nostr_runtime_add_peer(fipsd_nostr_runtime *r, const uint8_t key[32])
{ return r && key ? runtime_peer(r, key, true) : EINVAL; }
int fipsd_nostr_runtime_remove_peer(fipsd_nostr_runtime *r, const uint8_t key[32])
{ return r && key ? runtime_peer(r, key, false) : EINVAL; }
bool fipsd_nostr_runtime_resend_signal(fipsd_nostr_runtime *r, const char *key, const fipsd_nostr_traversal *p)
{
    message *m = peer_command(RESEND, key);
    if (m && p) { m->signal = malloc(sizeof(*p)); if (m->signal) *m->signal = *p; }
    if (!m || !m->signal) { discard(m); return false; }
    return command(r, m);
}
void fipsd_nostr_runtime_health(fipsd_nostr_runtime *r, fipsd_nostr_health *out)
{
    pthread_mutex_lock(&r->health_mu);
    *out = r->health;
    pthread_mutex_unlock(&r->health_mu);
}
GoChannel *fipsd_nostr_runtime_health_changed(fipsd_nostr_runtime *r) { return r ? r->health_changed : NULL; }
