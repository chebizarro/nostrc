/* Helper macro for marking intentionally unused static functions */
#if defined(__GNUC__)
#define UNUSED_FUNC __attribute__((unused))
#else
#define UNUSED_FUNC
#endif
#include "nostr-simple-pool.h"
#include "nostr-relay.h"
/* fp-ieg8: the redial worker needs the relay's internal dial-claim primitives.
 * relay-private.h is a libnostr/src-local header, same as this file. */
#include "relay-private.h"
#include "nostr-subscription.h"
#include "subscription-private.h"
#include "channel.h"
#include "context.h"
#include "hash_map.h"
#include "select.h"
#include "nostr/metrics.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/time.h>
#include <sys/types.h>

static char g_dedup_tombstone;
#define DEDUP_TOMBSTONE ((char *)&g_dedup_tombstone)

/* ========================================================================
 * PHASE 2: SUBSCRIPTION REGISTRY - Pool-level lifecycle management
 * ======================================================================== */

typedef struct PoolSubscriptionEntry {
    NostrSubscription *sub;
    NostrRelay *relay;
    GoContext *ctx;
    CancelFunc cancel;
    uint64_t created_at_ms;
    bool cleanup_requested;
    bool cleanup_in_progress;
    AsyncCleanupHandle *cleanup_handle;
    struct PoolSubscriptionEntry *next;
} PoolSubscriptionEntry;

struct NostrPoolSubscription {
    atomic_int refs;
    NostrSimplePool *pool;
    bool closed;                     /* delivery_mutex + pool_mutex */
    NostrFilters *filters;
    NostrRelay **relays;             /* borrowed from pool */
    size_t relay_count;
    bool unique;
    bool preserve_filters_on_recovery;
    GoHashMap *seen;
    char *seen_ring[4096];
    size_t seen_pos;
    NostrPoolEventFunc event;
    NostrPoolStateFunc state;
    void *data;
    struct NostrPoolSubscription *next;
};
typedef struct PoolOwnedSub {
    NostrSubscription *sub;
    NostrPoolSubscription *owner;
    struct PoolOwnedSub *next;
} PoolOwnedSub;

static void pool_handle_unref(NostrPoolSubscription *h) {
    if (!h || atomic_fetch_sub(&h->refs, 1) != 1) return;
    if (h->filters) nostr_filters_free(h->filters);
    if (h->seen) go_hash_map_destroy(h->seen);
    for (size_t i = 0; i < 4096; i++) free(h->seen_ring[i]);
    free(h->relays);
    free(h);
}

typedef struct PoolClosedBackoff {
    NostrRelay *relay; /* identity only, pool owns the relay */
    NostrPoolSubscription *owner;
    uint64_t due_ms;
    unsigned next_ms;
    struct PoolClosedBackoff *next;
} PoolClosedBackoff;

/* nostrc-7i6w: a CLOSED REQ the pool still owns. Its filters are the closed
 * subscription's own copy; it is reissued as its recovery says (see
 * NostrPoolRecovery) and dropped once reissued. Guarded by pool_mutex. */
typedef struct PoolParked {
    NostrRelay *relay; /* identity only, pool owns the relay */
    NostrFilters *filters;
    NostrPoolSubscription *owner;
    NostrPoolRecovery recovery;
    uint64_t connection_generation;
    uint64_t closed_sequence;
    struct PoolParked *next;
} PoolParked;

/* nostrc-7i6w: the pool as seen by its relays' listeners. A listener
 * registration holds a reference; free() clears @pool under @mu first, so a
 * listener running on a relay thread never touches a freed pool. */
typedef struct PoolLink {
    atomic_int refs;
    pthread_mutex_t mu;
    NostrSimplePool *pool;
} PoolLink;

typedef struct PoolListen {
    NostrRelay *relay;
    void *handle;
    struct PoolListen *next;
} PoolListen;

#define POOL_CLOSED_BACKOFF_INITIAL_MS 1000u
#define POOL_CLOSED_BACKOFF_MAX_MS 60000u
/* go_select_timeout() needs a bound; with no backoff deadline pending the
 * worker waits for an event (subscribe, frame, relay connect, AUTH result,
 * stop). Reaching this bound only runs an idempotent pass. */
#define POOL_WAIT_NO_DEADLINE_MS (24ull * 3600ull * 1000ull)

typedef struct SubscriptionRegistry {
    /* Serializes worker snapshots/delivery with handle close. Recursive so a
     * callback may close itself. Never acquire this while holding pool_mutex. */
    pthread_mutex_t delivery_mutex;
    NostrPoolSubscription *handles;
    PoolOwnedSub *owned_subs;
    PoolSubscriptionEntry *head;
    size_t count;
    pthread_mutex_t mutex;
    GoChannel *cleanup_queue;  // Queue of entries to cleanup
    _Atomic bool shutdown_requested; /* nostrc-val0v: polled by the cleanup worker, set by pool free */
    PoolClosedBackoff *closed_backoff; /* mutex protected */
    unsigned closed_initial_ms, closed_max_ms;
    _Atomic unsigned recovery_window; /* public setter / worker snapshot; no public layout change */
    PoolParked *parked;   /* nostrc-7i6w: pool_mutex */
    PoolLink *link;       /* nostrc-7i6w */
    PoolListen *listens;  /* nostrc-7i6w: pool_mutex */
    NostrDialPolicy dial_policy; /* immutable after pool construction */
} SubscriptionRegistry;

/* Caller holds pool_mutex (or delivery_mutex while membership is stable). */
static NostrPoolSubscription *pool_sub_owner(NostrSimplePool *pool, NostrSubscription *sub) {
    for (PoolOwnedSub *b = pool->sub_registry->owned_subs; b; b = b->next)
        if (b->sub == sub) return b->owner;
    return NULL;
}
static bool pool_sub_active(NostrSimplePool *pool, NostrSubscription *sub) {
    bool active = false;
    pthread_mutex_lock(&pool->pool_mutex);
    for (size_t i = 0; i < pool->subs_count; i++)
        if (pool->subs[i] == sub) { active = true; break; }
    pthread_mutex_unlock(&pool->pool_mutex);
    return active;
}

static void pool_remove_sub_locked(NostrSimplePool *pool, size_t j);

static void pool_link_unref(void *data) {
    PoolLink *link = data;
    if (!link || atomic_fetch_sub(&link->refs, 1) != 1) return;
    pthread_mutex_destroy(&link->mu);
    free(link);
}

static void pool_parked_free(PoolParked *p) {
    if (!p) return;
    if (p->filters) nostr_filters_free(p->filters);
    free(p);
}

static SubscriptionRegistry *subscription_registry_new(void) {
    SubscriptionRegistry *reg = (SubscriptionRegistry *)malloc(sizeof(SubscriptionRegistry));
    if (!reg) return NULL;
    
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&reg->delivery_mutex, &attr);
    pthread_mutexattr_destroy(&attr);
    reg->handles = NULL;
    reg->owned_subs = NULL;
    reg->closed_backoff = NULL;
    reg->closed_initial_ms = POOL_CLOSED_BACKOFF_INITIAL_MS;
    reg->closed_max_ms = POOL_CLOSED_BACKOFF_MAX_MS;
    reg->parked = NULL;
    reg->listens = NULL;
    reg->dial_policy = (NostrDialPolicy){0};
    reg->link = calloc(1, sizeof(*reg->link));
    if (reg->link) {
        atomic_init(&reg->link->refs, 1);
        pthread_mutex_init(&reg->link->mu, NULL);
    }
    reg->head = NULL;
    reg->count = 0;
    pthread_mutex_init(&reg->mutex, NULL);
    reg->cleanup_queue = go_channel_create(256);  // Buffered queue
    reg->shutdown_requested = false;
    reg->recovery_window = 0;
    
    return reg;
}

static void subscription_registry_free(SubscriptionRegistry *reg) {
    if (!reg) return;
    
    pthread_mutex_lock(&reg->mutex);
    
    while (reg->closed_backoff) {
        PoolClosedBackoff *next = reg->closed_backoff->next;
        free(reg->closed_backoff); reg->closed_backoff = next;
    }
    while (reg->parked) {
        PoolParked *next = reg->parked->next;
        pool_parked_free(reg->parked); reg->parked = next;
    }
    // Free all entries
    PoolSubscriptionEntry *entry = reg->head;
    while (entry) {
        PoolSubscriptionEntry *next = entry->next;
        
        // Cancel context if not already done
        if (entry->cancel && entry->ctx) {
            entry->cancel(entry->ctx);
        }
        
        // Abandon any in-progress cleanup
        if (entry->cleanup_handle) {
            nostr_subscription_cleanup_abandon(entry->cleanup_handle);
        }
        
        free(entry);
        entry = next;
    }
    
    pthread_mutex_unlock(&reg->mutex);
    
    go_channel_free(reg->cleanup_queue);
    while (reg->owned_subs) {
        PoolOwnedSub *b = reg->owned_subs;
        reg->owned_subs = b->next;
        free(b);
    }
    while (reg->handles) {
        NostrPoolSubscription *h = reg->handles;
        reg->handles = h->next;
        h->pool = NULL;
        h->closed = true;
        pool_handle_unref(h);
    }
    pthread_mutex_destroy(&reg->delivery_mutex);
    pthread_mutex_destroy(&reg->mutex);
    pool_link_unref(reg->link);
    free(reg);
}

/* nostrc-7i6w: a relay connected, or an AUTH ended: re-evaluate held REQs. */
static void pool_relay_event(NostrRelay *relay, NostrRelayListenEvent event, void *data) {
    (void)relay;
    PoolLink *link = data;
    pthread_mutex_lock(&link->mu);
    if (link->pool && event == NOSTR_RELAY_LISTEN_REDIAL_WAKE) {
        if (link->pool->redial_wake)
            (void)go_channel_try_send(link->pool->redial_wake, (void *)(uintptr_t)1);
    } else if (link->pool && link->pool->wake_ch) {
        (void)go_channel_try_send(link->pool->wake_ch, (void *)(uintptr_t)1);
    }
    pthread_mutex_unlock(&link->mu);
}

/* Caller holds pool_mutex; @relay was just added to pool->relays. */
static void pool_listen_locked(NostrSimplePool *pool, NostrRelay *relay) {
    SubscriptionRegistry *reg = pool->sub_registry;
    if (!reg || !reg->link || !relay) return;
    PoolListen *l = calloc(1, sizeof(*l));
    if (!l) return;
    atomic_fetch_add(&reg->link->refs, 1);
    l->handle = nostr_relay_add_listener(relay, pool_relay_event, reg->link, pool_link_unref);
    if (!l->handle) { free(l); return; }
    l->relay = relay;
    l->next = reg->listens;
    reg->listens = l;
}

/* Caller holds pool_mutex. Forgets @relay's listener and held REQs. */
static void pool_forget_relay_locked(NostrSimplePool *pool, NostrRelay *relay) {
    SubscriptionRegistry *reg = pool->sub_registry;
    if (!reg) return;
    for (PoolListen **l = &reg->listens; *l;) {
        if ((*l)->relay == relay) {
            PoolListen *gone = *l;
            *l = gone->next;
            nostr_relay_remove_listener(relay, gone->handle);
            free(gone);
        } else l = &(*l)->next;
    }
    for (PoolParked **p = &reg->parked; *p;) {
        if ((*p)->relay == relay) {
            PoolParked *gone = *p;
            *p = gone->next;
            pool_parked_free(gone);
        } else p = &(*p)->next;
    }
    pthread_mutex_lock(&reg->mutex);
    for (PoolClosedBackoff **b = &reg->closed_backoff; *b;) {
        if ((*b)->relay != relay) { b = &(*b)->next; continue; }
        PoolClosedBackoff *gone = *b; *b = gone->next; free(gone);
    }
    pthread_mutex_unlock(&reg->mutex);
}

/* Caller holds pool_mutex. */
static void pool_clear_parked_locked(NostrSimplePool *pool) {
    SubscriptionRegistry *reg = pool->sub_registry;
    while (reg && reg->parked) {
        PoolParked *next = reg->parked->next;
        pool_parked_free(reg->parked);
        reg->parked = next;
    }
}

static bool pool_has_parked_locked(NostrSimplePool *pool, NostrRelay *relay) {
    SubscriptionRegistry *reg = pool->sub_registry;
    for (PoolParked *p = reg ? reg->parked : NULL; p; p = p->next)
        if (p->relay == relay && !p->owner) return true;
    return false;
}

const char *nostr_simple_pool_recovery_name(NostrPoolRecovery recovery) {
    switch (recovery) {
    case NOSTR_POOL_RECOVERY_NONE: return "none";
    case NOSTR_POOL_RECOVERY_AWAIT_AUTH: return "await-auth";
    case NOSTR_POOL_RECOVERY_AUTH_REFUSED: return "auth-refused";
    case NOSTR_POOL_RECOVERY_BACKOFF: return "backoff";
    case NOSTR_POOL_RECOVERY_RECONNECT: return "reconnect";
    }
    return "unknown";
}

static bool reason_has_prefix(const char *reason, const char *prefix) {
    return reason && strncmp(reason, prefix, strlen(prefix)) == 0;
}

NostrPoolRecovery nostr_simple_pool_classify_closed(const char *reason,
                                                    const NostrRelayFrameInfo *frame) {
    if (reason_has_prefix(reason, "auth-required:"))
        return frame && frame->auth_state == NOSTR_RELAY_AUTH_STATE_ACCEPTED
            ? NOSTR_POOL_RECOVERY_AUTH_REFUSED : NOSTR_POOL_RECOVERY_AWAIT_AUTH;
    if (reason_has_prefix(reason, "rate-limited:") || reason_has_prefix(reason, "error:"))
        return NOSTR_POOL_RECOVERY_BACKOFF;
    return NOSTR_POOL_RECOVERY_RECONNECT;
}

static UNUSED_FUNC PoolSubscriptionEntry *subscription_registry_add(SubscriptionRegistry *reg,
                                                         NostrSubscription *sub,
                                                         NostrRelay *relay,
                                                         GoContext *ctx,
                                                         CancelFunc cancel) {
    if (!reg || !sub) return NULL;
    
    PoolSubscriptionEntry *entry = (PoolSubscriptionEntry *)malloc(sizeof(PoolSubscriptionEntry));
    if (!entry) return NULL;
    
    struct timeval tv;
    gettimeofday(&tv, NULL);
    
    entry->sub = sub;
    entry->relay = relay;
    entry->ctx = ctx;
    entry->cancel = cancel;
    entry->created_at_ms = (uint64_t)tv.tv_sec * 1000 + (uint64_t)tv.tv_usec / 1000;
    entry->cleanup_requested = false;
    entry->cleanup_in_progress = false;
    entry->cleanup_handle = NULL;
    entry->next = NULL;
    
    pthread_mutex_lock(&reg->mutex);
    
    // Add to head of list
    entry->next = reg->head;
    reg->head = entry;
    reg->count++;
    
    pthread_mutex_unlock(&reg->mutex);
    
    nostr_metric_counter_add("pool_sub_registered", 1);
    
    return entry;
}

static UNUSED_FUNC void subscription_registry_request_cleanup(SubscriptionRegistry *reg, PoolSubscriptionEntry *entry) {
    if (!reg || !entry) return;
    
    pthread_mutex_lock(&reg->mutex);
    
    if (!entry->cleanup_requested) {
        entry->cleanup_requested = true;
        // Queue for cleanup
        go_channel_send(reg->cleanup_queue, entry);
    }
    
    pthread_mutex_unlock(&reg->mutex);
}

static void subscription_registry_remove(SubscriptionRegistry *reg, PoolSubscriptionEntry *entry) {
    if (!reg || !entry) return;
    
    pthread_mutex_lock(&reg->mutex);
    
    // Find and remove from list
    PoolSubscriptionEntry **ptr = &reg->head;
    while (*ptr) {
        if (*ptr == entry) {
            *ptr = entry->next;
            reg->count--;
            
            // Abandon cleanup if in progress
            if (entry->cleanup_handle) {
                nostr_subscription_cleanup_abandon(entry->cleanup_handle);
            }
            
            free(entry);
            pthread_mutex_unlock(&reg->mutex);
            nostr_metric_counter_add("pool_sub_removed", 1);
            return;
        }
        ptr = &(*ptr)->next;
    }
    
    pthread_mutex_unlock(&reg->mutex);
}

/* Background cleanup worker thread */
static void *cleanup_worker_thread(void *arg) {
    NostrSimplePool *pool = (NostrSimplePool *)arg;
    SubscriptionRegistry *reg = pool->sub_registry;
    
    fprintf(stderr, "[pool] cleanup_worker: STARTED\n");
    
    const uint64_t CLEANUP_TIMEOUT_MS = 500;
    
    while (!reg->shutdown_requested) {
        // Wait for cleanup requests with timeout
        PoolSubscriptionEntry *entry = NULL;
        GoSelectCase cases[] = {
            { .op = GO_SELECT_RECEIVE, .chan = reg->cleanup_queue, .recv_buf = (void**)&entry }
        };
        GoSelectResult result = go_select_timeout(cases, 1, 1000); // 1s timeout for periodic checks
        
        if (result.selected_case == -1) {
            // Timeout - check for shutdown
            continue;
        }
        
        if (!result.ok || !entry) {
            // Channel closed or empty
            continue;
        }
        
        // Process cleanup request
        pthread_mutex_lock(&reg->mutex);
        
        if (entry->cleanup_in_progress) {
            // Already being cleaned up
            pthread_mutex_unlock(&reg->mutex);
            continue;
        }
        
        entry->cleanup_in_progress = true;
        NostrSubscription *sub = entry->sub;
        
        pthread_mutex_unlock(&reg->mutex);
        
        // Start async cleanup
        fprintf(stderr, "[pool] cleanup_worker: starting async cleanup for subscription\n");
        AsyncCleanupHandle *handle = nostr_subscription_free_async(sub, CLEANUP_TIMEOUT_MS);
        
        if (handle) {
            entry->cleanup_handle = handle;
            
            // Wait for completion
            bool success = nostr_subscription_cleanup_wait(handle, CLEANUP_TIMEOUT_MS + 500);
            
            if (success) {
                fprintf(stderr, "[pool] cleanup_worker: cleanup SUCCESS\n");
                nostr_metric_counter_add("pool_cleanup_success", 1);
            } else {
                fprintf(stderr, "[pool] cleanup_worker: cleanup TIMEOUT (leaked)\n");
                nostr_metric_counter_add("pool_cleanup_timeout", 1);
            }
            
            nostr_subscription_cleanup_abandon(handle);
            entry->cleanup_handle = NULL;
        } else {
            fprintf(stderr, "[pool] cleanup_worker: failed to start async cleanup\n");
            nostr_metric_counter_add("pool_cleanup_failed", 1);
        }
        
        // Remove entry from registry
        subscription_registry_remove(reg, entry);
    }
    
    fprintf(stderr, "[pool] cleanup_worker: EXITING\n");
    return NULL;
}

/* ========================================================================
 * fp-ieg8: BACKGROUND REDIAL WORKER
 *
 * A relay whose initial connect failed has no message_loop, and therefore no
 * reconnect/backoff loop -- nothing in libnostr ever dialled it again. Callers
 * compensated with periodic ticks of their own (signetd's health tick called
 * ensure_relay every 30s), which meant retry was a property of the CALLER, and
 * a caller that stopped ticking silently stopped retrying. Worse, those ticks
 * ran the blocking dial on whatever thread they lived on.
 *
 * This worker makes retry a property of the pool: one thread, dialling only
 * relays nobody else owns, on the same bounded exponential backoff (1s -> 5min
 * ceiling, jittered) that message_loop uses once a relay has connected at least
 * once.
 * ======================================================================== */

/* Longest idle wait between passes. Only an upper bound: the wait is cut short
 * by a nudge on redial_wake, or by the soonest relay coming due. */
#define POOL_REDIAL_IDLE_MS 1000

static void *pool_redial_thread(void *arg);

/* Test seam (fp-1r0k). Every environment we can test in completes or refuses a
 * local dial in milliseconds -- nostr_connection_new() only blocks when the LWS
 * service thread is stuck, typically in a synchronous DNS lookup for a mistyped
 * hostname -- so no arrangement of sockets reproduces the multi-second dial that
 * the "don't dial on the caller's thread" work is about. Setting
 * NOSTR_TEST_DIAL_DELAY_MS makes a pool dial genuinely slow, so a test can prove
 * the caller stayed responsive THROUGH one instead of asserting a bound that
 * would pass for the wrong reason. Unset (the normal case) this is a getenv. */
static void pool_dial_delay_hook(void) {
    const char *v = getenv("NOSTR_TEST_DIAL_DELAY_MS");
    if (!v || !*v) return;
    long ms = strtol(v, NULL, 10);
    if (ms <= 0) return;
    if (ms > 10000) ms = 10000;   /* capped: a stuck test is a failed test */
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000);
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    (void)nanosleep(&ts, NULL);
}

/* Nudge the redial worker: something was added, or a backoff was cleared. */
static void pool_redial_wake(NostrSimplePool *pool) {
    if (!pool || !pool->redial_wake) return;
    (void)go_channel_try_send(pool->redial_wake, (void *)(uintptr_t)1);
}

/* Perform one dial of @relay on this thread, with the pool's brown-list
 * bookkeeping and backoff accounting. Must NOT be called with pool_mutex held:
 * a dial can block for up to NOSTR_CONNECT_RESULT_TIMEOUT_MS. */
static bool pool_dial_relay(NostrSimplePool *pool, NostrRelay *relay,
                            const char *url) {
    if (!pool || !relay) return false;

    if (!nostr_relay_dial_try_claim(relay)) {
        /* Someone else is already dialling it, its own loop owns reconnection,
         * auto-reconnect is off, or it is being torn down. All four mean "not
         * ours to dial", and two concurrent nostr_connection_new() calls on one
         * relay would overwrite relay->connection and leak the loser. */
        return false;
    }

    pool_dial_delay_hook();

    Error *err = NULL;
    bool connected = nostr_relay_connect(relay, &err);
    if (err) free_error(err);

    nostr_relay_dial_release(relay, connected);

    if (nostr_simple_pool_get_brown_list_enabled(pool) && pool->brown_list && url) {
        if (connected) nostr_brown_list_record_success(pool->brown_list, url);
        else nostr_brown_list_record_failure(pool->brown_list, url);
    }

    return connected;
}

// Function to create a SimplePool
NostrSimplePool *nostr_simple_pool_new(void) {
    return nostr_simple_pool_new_with_dial_policy(NULL);
}

NostrSimplePool *nostr_simple_pool_new_with_dial_policy(const NostrDialPolicy *policy) {
    if (policy && (!policy->resolve || !policy->allow_address)) return NULL;
    NostrSimplePool *pool = (NostrSimplePool *)malloc(sizeof(NostrSimplePool));
    if (!pool)
        return NULL;

    pool->relays = NULL;
    pool->relay_count = 0;
    pthread_mutex_init(&pool->pool_mutex, NULL);
    pool->auth_handler = NULL;
    pool->event_middleware = NULL;
    pool->event_middleware_ex = NULL;
    pool->event_middleware_data = NULL;
    pool->batch_middleware = NULL;
    pool->signature_checker = NULL;
    pool->running = false;
    pool->subs = NULL;
    pool->subs_count = 0;
    pool->filters_shared = NULL;  /* nostrc-ey0f: prevent use-after-free on uninitialized pointer */
    pool->dedup_unique = true;
    pool->dedup_cap = 65536; /* align with GObject reference scale */
    pool->dedup_hash = NULL;
    pool->dedup_hash_sz = 0;
    pool->dedup_count = 0;
    pool->dedup_evict = NULL;
    pool->dedup_evict_head = 0;
    pool->dedup_tombstones = 0;
    // Behavior: auto-unsub on EOSE is off by default; env can enable
    pool->auto_unsub_on_eose = false;
    const char *auto_env = getenv("NOSTR_SIMPLE_POOL_AUTO_UNSUB_EOSE");
    if (auto_env && *auto_env && strcmp(auto_env, "0") != 0) {
        pool->auto_unsub_on_eose = true;
    }
    
    /* Phase 2: Initialize subscription registry and cleanup worker */
    pool->sub_registry = subscription_registry_new();
    if (policy) {
        if (!pool->sub_registry) {
            pthread_mutex_destroy(&pool->pool_mutex);
            free(pool);
            return NULL;
        }
        pool->sub_registry->dial_policy = *policy;
    }
    pool->cleanup_worker_running = false;

    /* Timeout-audit: wake channel for event-driven worker loop */
    pool->wake_ch = go_channel_create(1);
    /* nostrc-7i6w: relay listeners reach the pool through its link. */
    if (pool->sub_registry && pool->sub_registry->link)
        pool->sub_registry->link->pool = pool;

    if (pool->sub_registry) {
        // Start cleanup worker thread (joinable — NOT detached)
        if (pthread_create(&pool->cleanup_worker_thread, NULL, cleanup_worker_thread, pool) == 0) {
            pool->cleanup_worker_running = true;
            fprintf(stderr, "[pool] cleanup worker thread started\n");
        } else {
            fprintf(stderr, "[pool] WARNING: failed to start cleanup worker thread\n");
        }
    }

    /* nostrc-py1: Initialize brown list for persistently failing relays */
    pool->brown_list = nostr_brown_list_new();
    pool->brown_list_enabled = true;  /* Enabled by default */

    /* Allow environment override */
    const char *brown_env = getenv("NOSTR_BROWN_LIST_ENABLED");
    if (brown_env && strcmp(brown_env, "0") == 0) {
        pool->brown_list_enabled = false;
        fprintf(stderr, "[pool] brown list disabled via environment\n");
    }

    /* nostrc-ey0f: Initialize disposed flag */
    pool->disposed = 0;

    /* fp-ieg8: start the redial worker. Tied to the pool's lifetime, not
     * start()/stop()'s -- see the comment on the struct fields. A pool with no
     * relays registered costs one idle thread; the first ensure_relay_async
     * nudges it awake. */
    pool->redial_thread_running = false;
    pool->redial_stop = 0;
    pool->redial_enabled = true;
    pool->redial_wake = go_channel_create(1);
    if (pthread_create(&pool->redial_thread, NULL, pool_redial_thread, pool) == 0) {
        pool->redial_thread_running = true;
    } else {
        /* Not fatal: relays that connect still self-manage reconnection. What is
         * lost is retry for relays whose first dial fails, so say so rather than
         * failing silently the way the missing mechanism used to. */
        fprintf(stderr, "[pool] WARNING: failed to start redial worker; relays "
                        "whose initial connect fails will not be retried\n");
    }

    return pool;
}

/* Convenience configuration API implementations */
typedef struct PoolObserver {
    NostrSimplePool *pool;
    NostrPoolSubscriptionCallback callback;
    void *data;
    struct PoolObserver *next;
} PoolObserver;
static pthread_mutex_t observer_mutex = PTHREAD_MUTEX_INITIALIZER;
static PoolObserver *observers;
void nostr_simple_pool_set_subscription_callback(NostrSimplePool *pool, NostrPoolSubscriptionCallback cb, void *data) {
    if (!pool) return;
    pthread_mutex_lock(&observer_mutex);
    PoolObserver **p = &observers;
    while (*p && (*p)->pool != pool) p = &(*p)->next;
    if (*p) { PoolObserver *old = *p; *p = old->next; free(old); }
    if (cb) {
        PoolObserver *o = calloc(1, sizeof(*o));
        if (o) { o->pool = pool; o->callback = cb; o->data = data; o->next = observers; observers = o; }
    }
    pthread_mutex_unlock(&observer_mutex);
}
bool nostr_simple_pool_set_recovery_window(NostrSimplePool *pool, unsigned seconds) {
    SubscriptionRegistry *registry = pool ? pool->sub_registry : NULL;
    if (!registry) return false;
    atomic_store(&registry->recovery_window, seconds);
    return true;
}
bool nostr_simple_pool_set_closed_backoff(NostrSimplePool *pool, unsigned initial_ms, unsigned max_ms) {
    SubscriptionRegistry *reg = pool ? pool->sub_registry : NULL;
    if (!reg || (initial_ms && max_ms < initial_ms)) return false;
    if (!initial_ms) { initial_ms = POOL_CLOSED_BACKOFF_INITIAL_MS; max_ms = POOL_CLOSED_BACKOFF_MAX_MS; }
    pthread_mutex_lock(&reg->mutex);
    reg->closed_initial_ms = initial_ms; reg->closed_max_ms = max_ms;
    pthread_mutex_unlock(&reg->mutex);
    if (pool->wake_ch) (void)go_channel_try_send(pool->wake_ch, (void *)(uintptr_t)1);
    return true;
}
static uint64_t closed_backoff_now(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
/* Called under pool_mutex by reconcile, or from its sole worker at a frame
 * boundary. Lock order is pool_mutex -> registry mutex, never the reverse.
 * Drop the registry mutex before any subscription I/O, wait or callback.
 * One entry per pool relay. Returns the milliseconds until @relay may be
 * sent a REQ again (0: now; UINT64_MAX: refused, allocation failed).
 * Actions: 0 query, 1 a BACKOFF CLOSED, -1 EOSE, 2 relay removed. */
static uint64_t pool_closed_backoff_for(NostrSimplePool *pool, NostrRelay *relay, NostrPoolSubscription *owner, int action) {
    SubscriptionRegistry *reg = pool->sub_registry;
    if (!reg) return 0;
    pthread_mutex_lock(&reg->mutex);
    PoolClosedBackoff **slot = &reg->closed_backoff;
    while (*slot && ((*slot)->relay != relay || (*slot)->owner != owner)) slot = &(*slot)->next;
    if (action == 2) { /* removal; do not retain a freed relay identity */
        if (*slot) { PoolClosedBackoff *old = *slot; *slot = old->next; free(old); }
        pthread_mutex_unlock(&reg->mutex); return 0;
    }
    if (!*slot && action != 1) { pthread_mutex_unlock(&reg->mutex); return 0; }
    if (!*slot) {
        *slot = calloc(1, sizeof(**slot));
        if (!*slot) {
            pthread_mutex_unlock(&reg->mutex);
            fprintf(stderr, "[pool] CLOSED backoff allocation failed; recovery refused\n");
            return UINT64_MAX;
        }
        (*slot)->relay = relay; (*slot)->owner = owner; (*slot)->next_ms = reg->closed_initial_ms;
    }
    PoolClosedBackoff *b = *slot;
    uint64_t now = closed_backoff_now();
    if (action == 1) { /* CLOSED: schedule, do not tear down authenticated socket */
        b->due_ms = UINT64_MAX - now < b->next_ms ? UINT64_MAX : now + b->next_ms;
        b->next_ms = b->next_ms < reg->closed_max_ms / 2 ? b->next_ms * 2 : reg->closed_max_ms;
    } else if (action == -1) { /* EOSE is the successful catch-up boundary */
        b->due_ms = 0; b->next_ms = reg->closed_initial_ms;
    }
    uint64_t remaining = !b->due_ms || now >= b->due_ms ? 0 : b->due_ms - now;
    pthread_mutex_unlock(&reg->mutex); return remaining;
}
static uint64_t pool_closed_backoff(NostrSimplePool *pool, NostrRelay *relay, int action) {
    return pool_closed_backoff_for(pool, relay, NULL, action);
}
static unsigned pool_recovery_window(NostrSimplePool *pool) {
    SubscriptionRegistry *registry = pool->sub_registry;
    return registry ? atomic_load(&registry->recovery_window) : 0;
}
static _Thread_local NostrSimplePool *middleware_pool;
static _Thread_local NostrSubscription *middleware_subscription;
static _Thread_local uint64_t middleware_generation;
static _Thread_local int64_t middleware_live_since;
static _Thread_local const NostrPoolCallbackInfo *middleware_info;

bool nostr_simple_pool_get_callback_info(NostrSimplePool *pool, NostrPoolCallbackInfo *out) {
    if (!out) return false;
    if (!pool || pool != middleware_pool || !middleware_info) {
        memset(out, 0, sizeof(*out));
        return false;
    }
    *out = *middleware_info;
    return true;
}

const struct NostrSubscription *nostr_simple_pool_get_callback_subscription(NostrSimplePool *pool) {
    return pool && pool == middleware_pool ? middleware_subscription : NULL;
}

int64_t nostr_simple_pool_get_callback_live_since(NostrSimplePool *pool) {
    if (!pool || pool != middleware_pool || !middleware_subscription) return 0;
    return nostr_subscription_ordered_live_since(middleware_subscription,
        middleware_generation, middleware_live_since);
}

static void pool_subscription_notify(NostrSimplePool *pool, NostrRelay *relay,
                                     NostrSubscription *sub,
                                     const char *state, const char *reason,
                                     const NostrOrderedDelivery *delivery,
                                     const NostrPoolCallbackInfo *info) {
    NostrSimplePool *previous_pool = middleware_pool;
    NostrSubscription *previous_sub = middleware_subscription;
    uint64_t previous_generation = middleware_generation;
    int64_t previous_since = middleware_live_since;
    const NostrPoolCallbackInfo *previous_info = middleware_info;
    NostrPoolCallbackInfo fallback = { .frame = delivery->frame };
    middleware_pool = pool;
    middleware_subscription = sub;
    middleware_generation = delivery->generation;
    middleware_live_since = delivery->live_since;
    middleware_info = info ? info : &fallback;
    NostrPoolSubscription *h = pool_sub_owner(pool, sub);
    if (h) {
        atomic_fetch_add(&h->refs, 1);
        if (!h->closed && h->state)
            h->state(h, relay, state, reason, middleware_info, h->data);
        pool_handle_unref(h);
    }
    pthread_mutex_lock(&observer_mutex);
    for (PoolObserver *o = observers; o; o = o->next)
        if (o->pool == pool) { o->callback(relay, state, reason, o->data); break; }
    pthread_mutex_unlock(&observer_mutex);
    middleware_pool = previous_pool;
    middleware_subscription = previous_sub;
    middleware_generation = previous_generation;
    middleware_live_since = previous_since;
    middleware_info = previous_info;
}

void nostr_simple_pool_set_event_middleware(NostrSimplePool *pool,
                                             void (*cb)(NostrIncomingEvent *)) {
    if (!pool) return;
    pthread_mutex_lock(&pool->pool_mutex);
    pool->event_middleware = cb;
    pool->event_middleware_ex = NULL;
    pool->event_middleware_data = NULL;
    pthread_mutex_unlock(&pool->pool_mutex);
}

void nostr_simple_pool_set_event_middleware_ex(NostrSimplePool *pool,
                                               void (*cb)(NostrIncomingEvent *, void *),
                                               void *user_data) {
    if (!pool) return;
    pthread_mutex_lock(&pool->pool_mutex);
    pool->event_middleware = NULL;  /* clear legacy callback */
    pool->event_middleware_ex = cb;
    pool->event_middleware_data = user_data;
    pthread_mutex_unlock(&pool->pool_mutex);
}

void nostr_simple_pool_set_batch_middleware(NostrSimplePool *pool,
                                            void (*cb)(NostrIncomingEvent *items, size_t count)) {
    if (!pool) return;
    pthread_mutex_lock(&pool->pool_mutex);
    pool->batch_middleware = cb;
    pthread_mutex_unlock(&pool->pool_mutex);
}

void nostr_simple_pool_set_auto_unsub_on_eose(NostrSimplePool *pool, bool enable) {
    if (!pool) return;
    pthread_mutex_lock(&pool->pool_mutex);
    pool->auto_unsub_on_eose = enable;
    pthread_mutex_unlock(&pool->pool_mutex);
    /* nostrc-7i6w: reconcile is event-driven; this changes its answer. */
    if (pool->wake_ch) (void)go_channel_try_send(pool->wake_ch, (void *)(uintptr_t)1);
}

// Function to free a SimplePool
static int pool_worker_claim_join(NostrSimplePool *pool, pthread_t *out_t);
void nostr_simple_pool_free(NostrSimplePool *pool) {
    if (!pool) return;

    /* nostrc-ey0f: Atomic check to prevent double-free from concurrent paths
     * (e.g., background thread and main thread idle callbacks both unreffing) */
    int expected = 0;
    if (!__atomic_compare_exchange_n(&pool->disposed, &expected, 1,
                                     0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        /* Already disposed by another thread/path */
        return;
    }

    nostr_simple_pool_set_subscription_callback(pool, NULL, NULL);

    /* nostrc-7i6w: relay listeners stop reaching this pool before anything
     * they touch (wake_ch) goes. */
    if (pool->sub_registry && pool->sub_registry->link) {
        pthread_mutex_lock(&pool->sub_registry->link->mu);
        pool->sub_registry->link->pool = NULL;
        pthread_mutex_unlock(&pool->sub_registry->link->mu);
    }

    /* fp-ieg8: retire the redial worker before anything it touches is torn
     * down. It holds a ref on any relay it is dialling, so the relay itself
     * cannot be freed underneath it, but it must be gone before pool->relays,
     * the brown list and pool_mutex are destroyed.
     *
     * Cost of this join: at most ONE in-flight connect (the worker re-checks
     * redial_stop between relays), which is the same bound the rest of the
     * shutdown path already accepts. */
    atomic_store_explicit(&pool->redial_stop, 1, memory_order_release);
    pool_redial_wake(pool);
    if (pool->redial_thread_running) {
        pthread_join(pool->redial_thread, NULL);
        pool->redial_thread_running = false;
    }
    if (pool->redial_wake) {
        go_channel_close(pool->redial_wake);
        go_channel_unref(pool->redial_wake);
        pool->redial_wake = NULL;
    }

    /* Phase 2: Shutdown cleanup worker first */
    if (pool->sub_registry) {
        fprintf(stderr, "[pool] shutting down cleanup worker...\n");
        pool->sub_registry->shutdown_requested = true;

        // Close cleanup queue to wake up worker — it checks shutdown_requested
        // on every go_select_timeout cycle and will exit its loop.
        go_channel_close(pool->sub_registry->cleanup_queue);

        // Join the cleanup worker (blocks until it exits — no arbitrary sleep)
        if (pool->cleanup_worker_running) {
            pthread_join(pool->cleanup_worker_thread, NULL);
            pool->cleanup_worker_running = false;
        }

        fprintf(stderr, "[pool] cleanup worker shutdown complete\n");
    }

    /* Ensure stopped (nostrc-9bygk: claim the handle under pool_mutex; a
     * concurrent start() publishes pool->thread before setting running, so
     * this never joins an uninitialized pthread_t). */
    {
        pthread_t worker;
        if (pool_worker_claim_join(pool, &worker)) {
            if (pool->wake_ch)
                (void)go_channel_try_send(pool->wake_ch, (void *)(uintptr_t)1);
            pthread_join(worker, NULL);
        }
    }

    /* Phase 2: Cancel all registered subscriptions */
    if (pool->sub_registry) {
        fprintf(stderr, "[pool] cancelling %zu registered subscriptions...\n",
                pool->sub_registry->count);

        pthread_mutex_lock(&pool->sub_registry->mutex);
        PoolSubscriptionEntry *entry = pool->sub_registry->head;
        while (entry) {
            if (entry->cancel && entry->ctx) {
                entry->cancel(entry->ctx);
            }
            entry = entry->next;
        }
        pthread_mutex_unlock(&pool->sub_registry->mutex);

        /* No arbitrary sleep — the cleanup worker (already joined above)
         * handled in-flight cleanups. Remaining subscriptions in the
         * registry have had their contexts cancelled; they'll tear down
         * when their threads observe the cancellation. */

        pthread_mutex_lock(&pool->pool_mutex);
        while (pool->sub_registry->listens) {
            PoolListen *l = pool->sub_registry->listens;
            pool->sub_registry->listens = l->next;
            nostr_relay_remove_listener(l->relay, l->handle);
            free(l);
        }
        pthread_mutex_unlock(&pool->pool_mutex);
        while (pool->sub_registry->handles) {
            NostrPoolSubscription *h = pool->sub_registry->handles;
            nostr_pool_subscription_close(h);
            pool->sub_registry->handles = h->next;
            h->pool = NULL;
            pool_handle_unref(h);
        }
        subscription_registry_free(pool->sub_registry);
        fprintf(stderr, "[pool] subscription registry freed\n");
    }

    /* Close subscriptions */
    if (pool->subs) {
        for (size_t i = 0; i < pool->subs_count; i++) {
            NostrSubscription *sub = pool->subs[i];
            if (sub) {
                nostr_subscription_close(sub, NULL);
                nostr_subscription_free(sub);
            }
        }
        free(pool->subs);
    }

    /* Free dedup hash and eviction ring */
    if (pool->dedup_hash) {
        for (size_t i = 0; i < pool->dedup_hash_sz; i++) {
            if (pool->dedup_hash[i] && pool->dedup_hash[i] != DEDUP_TOMBSTONE) {
                free(pool->dedup_hash[i]);
            }
        }
        free(pool->dedup_hash);
    }
    if (pool->dedup_evict) {
        free(pool->dedup_evict);
    }

    if (pool->filters_shared) {
        nostr_filters_free(pool->filters_shared);
        pool->filters_shared = NULL;
    }

    for (size_t i = 0; i < pool->relay_count; i++) {
        nostr_relay_free(pool->relays[i]);
    }
    free(pool->relays);

    /* nostrc-py1: Free brown list */
    if (pool->brown_list) {
        nostr_brown_list_free(pool->brown_list);
        pool->brown_list = NULL;
    }

    /* Timeout-audit: Free wake channel */
    if (pool->wake_ch) {
        go_channel_close(pool->wake_ch);
        go_channel_unref(pool->wake_ch);
        pool->wake_ch = NULL;
    }

    pthread_mutex_destroy(&pool->pool_mutex);
    free(pool);
}

/* fp-ieg8: make @url a member of the pool without dialling it.
 *
 * Creating a NostrRelay is cheap and local (nostr_relay_new does no I/O); it is
 * nostr_relay_connect that can block. Splitting the two is what lets a caller on
 * a latency-sensitive thread register its relay set and hand the dialling to the
 * redial worker.
 *
 * Returns a borrowed pointer to the pool's relay for @url, or NULL if it could
 * not be created or registered. Sets @out_is_new when a relay was created.
 */
static NostrRelay *pool_register_relay(NostrSimplePool *pool, const char *url,
                                       bool *out_is_new) {
    if (out_is_new) *out_is_new = false;
    if (!pool || !url || !*url) return NULL;

    pthread_mutex_lock(&pool->pool_mutex);
    for (size_t i = 0; i < pool->relay_count; i++) {
        if (pool->relays[i] && pool->relays[i]->url &&
            strcmp(pool->relays[i]->url, url) == 0) {
            NostrRelay *found = pool->relays[i];
            pthread_mutex_unlock(&pool->pool_mutex);
            return found;
        }
    }
    pthread_mutex_unlock(&pool->pool_mutex);

    Error *err = NULL;
    const NostrDialPolicy *policy = pool->sub_registry && pool->sub_registry->dial_policy.resolve
        ? &pool->sub_registry->dial_policy : NULL;
    NostrRelay *relay = nostr_relay_new_with_dial_policy(NULL, url, policy, &err);
    if (err) free_error(err);
    if (!relay) {
        /* nostrc-py1: Record failure even if relay creation fails */
        if (nostr_simple_pool_get_brown_list_enabled(pool) && pool->brown_list) {
            nostr_brown_list_record_failure(pool->brown_list, url);
        }
        return NULL;
    }

    /* Skip signature verification - nostrdb handles this during ingestion.
     * This avoids duplicate verification and "Signature verification failed" warnings. */
    relay->assume_valid = true;

    NostrRelay *registered = relay;
    pthread_mutex_lock(&pool->pool_mutex);
    /* Another thread may have registered the same URL while we were allocating. */
    for (size_t i = 0; i < pool->relay_count; i++) {
        if (pool->relays[i] && pool->relays[i]->url &&
            strcmp(pool->relays[i]->url, url) == 0) {
            registered = pool->relays[i];
            break;
        }
    }
    if (registered == relay) {
        // Use a temp so a realloc failure does not leak the existing array.
        NostrRelay **grown = (NostrRelay **)realloc(
            pool->relays, (pool->relay_count + 1) * sizeof(NostrRelay *));
        if (grown) {
            pool->relays = grown;
            pool->relays[pool->relay_count++] = relay;
            pool_listen_locked(pool, relay);
        } else {
            /* OOM — keep existing pool, drop this relay rather than crash. */
            registered = NULL;
        }
    }
    pthread_mutex_unlock(&pool->pool_mutex);

    if (registered != relay) {
        nostr_relay_free(relay);   /* lost the race, or could not be stored */
    } else if (out_is_new) {
        *out_is_new = true;
    }

    return registered;
}

// Function to ensure a relay connection
void nostr_simple_pool_ensure_relay(NostrSimplePool *pool, const char *url) {
    if (!pool || !url || !*url) return;

    /* nostrc-py1: Check brown list before connecting */
    if (nostr_simple_pool_get_brown_list_enabled(pool) && pool->brown_list) {
        if (nostr_brown_list_should_skip(pool->brown_list, url)) {
            int remaining = nostr_brown_list_get_time_remaining(pool->brown_list, url);
            fprintf(stderr, "[pool] Skipping browned relay: %s (retry in %ds)\n", url, remaining);
            nostr_metric_counter_add("pool_relay_browned_skip", 1);
            return;
        }
    }

    NostrRelay *relay = pool_register_relay(pool, url, NULL);
    if (!relay) return;

    if (nostr_relay_is_connected(relay)) return;

    /* Dial without pool_mutex held: a connect can block for up to
     * NOSTR_CONNECT_RESULT_TIMEOUT_MS.
     *
     * fp-ieg8: this no longer disconnects an existing-but-unconnected relay
     * first. nostr_relay_disconnect() goes through nostr_relay_close(), which
     * cancels the relay's connection context permanently -- and
     * nostr_relay_connect() reuses that same context, so the reconnected relay
     * came up with a live socket whose reader and writer workers exited
     * immediately. It looked connected and received nothing. A relay that has
     * been explicitly disconnected is finished; register a new one.
     *
     * If the relay's own message_loop is alive it already owns reconnection, so
     * the claim inside pool_dial_relay declines and this returns without
     * fighting it. */
    (void)pool_dial_relay(pool, relay, url);
    /* The background worker may have won the initial dial claim between
     * registration and pool_dial_relay(). This is the synchronous API: join
     * that attempt instead of reporting an unconnected relay while it is
     * still being dialled. The async API deliberately does not wait. */
    nostr_relay_wait_for_dial(relay);
}

void nostr_simple_pool_ensure_relay_async(NostrSimplePool *pool, const char *url) {
    if (!pool || !url || !*url) return;

    /* No brown-list check here: registration is not a connection attempt, and
     * the redial worker consults the brown list before every dial. Registering
     * a browned relay keeps it visible to get_urls()/reconcile so it rejoins
     * once its brown-list entry expires. */
    if (!pool_register_relay(pool, url, NULL)) return;

    /* Dial promptly rather than on the worker's next idle tick. */
    pool_redial_wake(pool);
}

// Function to add an existing relay to the pool
void nostr_simple_pool_add_relay(NostrSimplePool *pool, NostrRelay *relay) {
    if (!pool || !relay || (pool->sub_registry && pool->sub_registry->dial_policy.resolve)) return;

    pthread_mutex_lock(&pool->pool_mutex);

    // Check if relay already exists (by URL)
    for (size_t i = 0; i < pool->relay_count; i++) {
        if (pool->relays[i] == relay ||
            (pool->relays[i]->url && relay->url && strcmp(pool->relays[i]->url, relay->url) == 0)) {
            pthread_mutex_unlock(&pool->pool_mutex);
            return; // Already in pool
        }
    }

    // Add relay to pool (temp ptr so realloc failure doesn't leak the array).
    {
        NostrRelay **grown = (NostrRelay **)realloc(
            pool->relays, (pool->relay_count + 1) * sizeof(NostrRelay *));
        if (grown) {
            pool->relays = grown;
            pool->relays[pool->relay_count++] = relay;
            pool_listen_locked(pool, relay);
        }
    }

    pthread_mutex_unlock(&pool->pool_mutex);
}

// Function to remove a relay from the pool by URL (live relay switching)
bool nostr_simple_pool_remove_relay(NostrSimplePool *pool, const char *url) {
    if (!pool || !url || !*url) return false;

    pthread_mutex_lock(&pool->sub_registry->delivery_mutex);
    pthread_mutex_lock(&pool->pool_mutex);

    for (size_t i = 0; i < pool->relay_count; i++) {
        if (pool->relays[i] && pool->relays[i]->url &&
            strcmp(pool->relays[i]->url, url) == 0) {
            NostrRelay *relay = pool->relays[i];

            // Shift remaining relays down
            for (size_t j = i + 1; j < pool->relay_count; j++) {
                pool->relays[j - 1] = pool->relays[j];
            }
            pool->relay_count--;
            pool_forget_relay_locked(pool, relay);
            for (NostrPoolSubscription *h = pool->sub_registry->handles; h; h = h->next)
                for (size_t r = 0; r < h->relay_count;)
                    if (h->relays[r] == relay) h->relays[r] = h->relays[--h->relay_count];
                    else r++;
            for (size_t j = 0; j < pool->subs_count;) {
                NostrSubscription *sub = pool->subs[j];
                if (!pool_sub_owner(pool, sub) || nostr_subscription_get_relay(sub) != relay) { j++; continue; }
                nostr_subscription_unsubscribe(sub);
                nostr_subscription_close(sub, NULL);
                pool_remove_sub_locked(pool, j);
                nostr_subscription_free(sub);
            }

            // Resize array (or set to NULL if empty)
            if (pool->relay_count == 0) {
                free(pool->relays);
                pool->relays = NULL;
            } else {
                pool->relays = (NostrRelay **)realloc(pool->relays,
                    pool->relay_count * sizeof(NostrRelay *));
            }

            pthread_mutex_unlock(&pool->pool_mutex);

            pool_closed_backoff(pool, relay, 2);
            // Disconnect and free relay outside of lock
            fprintf(stderr, "[pool] Removing relay: %s\n", url);
            nostr_relay_disconnect(relay);
            nostr_relay_free(relay);

            pthread_mutex_unlock(&pool->sub_registry->delivery_mutex);
            return true;
        }
    }

    pthread_mutex_unlock(&pool->pool_mutex);
    pthread_mutex_unlock(&pool->sub_registry->delivery_mutex);
    return false;
}

// Function to disconnect all relays in the pool (live relay switching)
void nostr_simple_pool_disconnect_all(NostrSimplePool *pool) {
    if (!pool) return;

    pthread_mutex_lock(&pool->pool_mutex);

    fprintf(stderr, "[pool] Disconnecting all %zu relays\n", pool->relay_count);

    /* fp-ieg8: an explicit disconnect must stick. Without this the redial worker
     * would dial every one of them back on its next pass. Re-armed by start(). */
    pool->redial_enabled = false;

    for (size_t i = 0; i < pool->relay_count; i++) {
        if (pool->relays[i]) {
            nostr_relay_disconnect(pool->relays[i]);
        }
    }

    pthread_mutex_unlock(&pool->pool_mutex);
}

/* fp-ieg8: the pool's retry engine. See the block comment above
 * nostr_simple_pool_new() for why it exists and why its lifetime is the pool's
 * rather than start()/stop()'s. */
static void *pool_redial_thread(void *arg) {
    NostrSimplePool *pool = (NostrSimplePool *)arg;
    if (!pool) return NULL;

    while (!atomic_load_explicit(&pool->redial_stop, memory_order_acquire)) {
        NostrRelay **due = NULL;
        size_t n_due = 0;
        uint64_t wait_ms = POOL_REDIAL_IDLE_MS;

        /* Pick the relays nobody else is responsible for. Refs are taken under
         * pool_mutex so a concurrent remove_relay() or pool free cannot pull a
         * relay out from under the dial below. */
        pthread_mutex_lock(&pool->pool_mutex);
        if (pool->redial_enabled && pool->relay_count > 0) {
            due = (NostrRelay **)calloc(pool->relay_count, sizeof(NostrRelay *));
            for (size_t i = 0; due && i < pool->relay_count; i++) {
                NostrRelay *r = pool->relays[i];
                if (!r) continue;
                if (nostr_relay_is_connected(r)) continue;
                /* The relay connected at least once and its own message_loop is
                 * doing the reconnecting. Touching it here would race that loop
                 * and double-dial the same URL. */
                if (nostr_relay_reconnect_is_self_managed(r)) continue;
                uint64_t remaining = nostr_relay_get_next_reconnect_ms(r);
                if (remaining > 0) {
                    /* Not due yet -- but don't oversleep past it either. */
                    if (remaining < wait_ms) wait_ms = remaining;
                    continue;
                }
                due[n_due++] = nostr_relay_ref(r);
            }
        }
        pthread_mutex_unlock(&pool->pool_mutex);

        for (size_t i = 0; i < n_due; i++) {
            /* Re-check between relays: a pool being freed then waits out at most
             * ONE in-flight connect rather than one per configured relay. */
            if (atomic_load_explicit(&pool->redial_stop, memory_order_acquire)) break;

            NostrRelay *r = due[i];
            const char *url = nostr_relay_get_url_const(r);

            /* Honour the brown list, exactly as ensure_relay does, so a relay
             * that fails persistently while others work is parked instead of
             * being dialled forever. Note the brown list deliberately does not
             * brown anything while NO relay has ever connected, so a
             * single-relay daemon keeps retrying its only relay. */
            if (nostr_simple_pool_get_brown_list_enabled(pool) && pool->brown_list && url &&
                nostr_brown_list_should_skip(pool->brown_list, url)) {
                continue;
            }

            nostr_metric_counter_add("pool_redial_attempt", 1);
            if (pool_dial_relay(pool, r, url)) {
                nostr_metric_counter_add("pool_redial_success", 1);
                fprintf(stderr, "[pool] redial connected: %s\n", url ? url : "(null)");
                /* Wake the event worker so its reconcile pass fires the shared
                 * subscription on this relay now rather than up to 200ms later. */
                if (pool->wake_ch)
                    (void)go_channel_try_send(pool->wake_ch, (void *)(uintptr_t)1);
                wait_ms = 0;   /* re-evaluate immediately */
            } else if (nostr_relay_has_reconnect_policy(r) &&
                       nostr_relay_get_connection_state(r) == NOSTR_RELAY_STATE_BACKOFF) {
                uint64_t remaining = nostr_relay_get_next_reconnect_ms(r);
                if (remaining && remaining < wait_ms) wait_ms = remaining;
            }
        }

        for (size_t i = 0; i < n_due; i++) nostr_relay_unref(due[i]);
        free(due);

        if (atomic_load_explicit(&pool->redial_stop, memory_order_acquire)) break;

        /* Block rather than spin. Woken by ensure_relay_async (new relay to
         * dial) or by _free() retiring the worker. */
        if (wait_ms > 0 && pool->redial_wake) {
            void *ignored = NULL;
            GoSelectCase wake_case = {
                .op = GO_SELECT_RECEIVE,
                .chan = pool->redial_wake,
                .recv_buf = &ignored,
            };
            (void)go_select_timeout(&wake_case, 1, wait_ms);
        }
    }

    return NULL;
}

// Thread function for SimplePool
static uint64_t dedup_hash_id(const char *id) {
    uint64_t h = 1469598103934665603ULL;
    const unsigned char *p = (const unsigned char *)id;
    while (p && *p) {
        h ^= (uint64_t)*p++;
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

static size_t dedup_next_pow2(size_t n) {
    size_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

static int pool_dedup_init(NostrSimplePool *pool) {
    if (!pool || pool->dedup_cap == 0) return 0;
    if (pool->dedup_hash && pool->dedup_evict) return 1;

    size_t hash_sz = dedup_next_pow2(pool->dedup_cap * 2);
    if (hash_sz < 16) hash_sz = 16;
    pool->dedup_hash = (char **)calloc(hash_sz, sizeof(char *));
    pool->dedup_evict = (char **)calloc(pool->dedup_cap, sizeof(char *));
    if (!pool->dedup_hash || !pool->dedup_evict) {
        free(pool->dedup_hash);
        free(pool->dedup_evict);
        pool->dedup_hash = NULL;
        pool->dedup_evict = NULL;
        pool->dedup_hash_sz = 0;
        return 0;
    }
    pool->dedup_hash_sz = hash_sz;
    pool->dedup_count = 0;
    pool->dedup_evict_head = 0;
    pool->dedup_tombstones = 0;
    return 1;
}

static ssize_t dedup_find_slot(NostrSimplePool *pool, const char *id, int *found) {
    if (!pool || !pool->dedup_hash || pool->dedup_hash_sz == 0 || !id) return -1;
    size_t mask = pool->dedup_hash_sz - 1;
    size_t idx = (size_t)dedup_hash_id(id) & mask;
    ssize_t first_tombstone = -1;

    for (size_t probes = 0; probes < pool->dedup_hash_sz; probes++) {
        char *cur = pool->dedup_hash[idx];
        if (!cur) {
            *found = 0;
            return first_tombstone >= 0 ? first_tombstone : (ssize_t)idx;
        }
        if (cur == DEDUP_TOMBSTONE) {
            if (first_tombstone < 0) first_tombstone = (ssize_t)idx;
        } else if (strcmp(cur, id) == 0) {
            *found = 1;
            return (ssize_t)idx;
        }
        idx = (idx + 1) & mask;
    }

    *found = 0;
    return first_tombstone;
}

/* Caller holds pool_mutex, including for the mutable dedup table. */
static int pool_seen(NostrSimplePool *pool, const char *id) {
    if (!pool->dedup_unique || !id || !*id) return 0;
    if (pool->dedup_cap == 0 || !pool_dedup_init(pool)) return 0;

    int found = 0;
    ssize_t slot = dedup_find_slot(pool, id, &found);
    if (found) return 1;
    if (slot < 0) return 0;

    size_t evict_insert_pos = (size_t)-1;
    if (pool->dedup_count == pool->dedup_cap) {
        evict_insert_pos = pool->dedup_evict_head;
        char *evict = pool->dedup_evict[pool->dedup_evict_head];
        if (evict) {
            int evict_found = 0;
            ssize_t evict_slot = dedup_find_slot(pool, evict, &evict_found);
            if (evict_found && evict_slot >= 0) {
                pool->dedup_hash[evict_slot] = DEDUP_TOMBSTONE;
                pool->dedup_tombstones++;
            }
            free(evict);
            pool->dedup_evict[pool->dedup_evict_head] = NULL;
        }
        pool->dedup_count--;
        slot = dedup_find_slot(pool, id, &found);
        if (found) return 1;
        if (slot < 0) return 0;
    }

    char *copy = strdup(id);
    if (!copy) return 0;
    if (pool->dedup_hash[slot] == DEDUP_TOMBSTONE && pool->dedup_tombstones > 0) {
        pool->dedup_tombstones--;
    }
    pool->dedup_hash[slot] = copy;
    size_t pos = (evict_insert_pos != (size_t)-1)
        ? evict_insert_pos
        : (pool->dedup_evict_head + pool->dedup_count) % pool->dedup_cap;
    pool->dedup_evict[pos] = copy;
    pool->dedup_count++;
    if (evict_insert_pos != (size_t)-1) {
        pool->dedup_evict_head = (evict_insert_pos + 1) % pool->dedup_cap;
    }
    return 0;
}

/* Helper: add an event to the batch, growing the buffer as needed.
 * Returns 1 if added, 0 if allocation failed (caller frees ev). */
typedef struct {
    NostrIncomingEvent incoming;
    NostrSubscription *subscription; /* borrowed until this batch is delivered */
    NostrPoolSubscription *owner; /* retained by this batch */
    uint64_t generation;
    int64_t live_since;
} PoolIncomingEvent;

static int batch_add(PoolIncomingEvent **batch, size_t *len, size_t *cap,
                     NostrEvent *ev, NostrRelay *relay, NostrSubscription *sub,
                     const NostrOrderedDelivery *delivery, NostrPoolSubscription *owner) {
    if (*len == *cap) {
        size_t new_cap = *cap ? *cap * 2 : 64;
        PoolIncomingEvent *nb = realloc(*batch, new_cap * sizeof(PoolIncomingEvent));
        if (!nb) return 0;
        *batch = nb;
        *cap = new_cap;
    }
    if (owner) atomic_fetch_add(&owner->refs, 1);
    (*batch)[(*len)++] = (PoolIncomingEvent){
        .owner = owner,
        .incoming = {.event = ev, .relay = relay}, .subscription = sub,
        .generation = delivery->generation, .live_since = delivery->live_since };
    return 1;
}

/* Deliver before a boundary callback or teardown, always outside pool_mutex.
 * Middleware takes ownership of the events; retain only the reusable buffer. */
static void pool_deliver_batch(NostrSimplePool *pool, PoolIncomingEvent *batch,
                               size_t *len) {
    if (*len == 0) return;
    /* Setters publish callback + data as one unit. Snapshot under the same
     * mutex, then invoke outside it so middleware can re-enter pool APIs. */
    pthread_mutex_lock(&pool->pool_mutex);
    void (*batch_cb)(NostrIncomingEvent *, size_t) = pool->batch_middleware;
    void (*event_cb)(NostrIncomingEvent *) = pool->event_middleware;
    void (*event_ex_cb)(NostrIncomingEvent *, void *) = pool->event_middleware_ex;
    void *event_data = pool->event_middleware_data;
    pthread_mutex_unlock(&pool->pool_mutex);
    size_t legacy_len = 0;
    size_t total = *len;
    for (size_t i = 0; i < total; i++) {
        NostrPoolSubscription *h = batch[i].owner;
        if (!h) { batch[legacy_len++] = batch[i]; continue; }
        NostrSimplePool *prev_pool = middleware_pool;
        NostrSubscription *prev_sub = middleware_subscription;
        uint64_t prev_generation = middleware_generation;
        int64_t prev_since = middleware_live_since;
        middleware_pool = pool;
        middleware_subscription = batch[i].subscription;
        middleware_generation = batch[i].generation;
        middleware_live_since = batch[i].live_since;
        if (!h->closed && h->event) h->event(h, &batch[i].incoming, h->data);
        else nostr_event_free(batch[i].incoming.event);
        middleware_pool = prev_pool;
        middleware_subscription = prev_sub;
        middleware_generation = prev_generation;
        middleware_live_since = prev_since;
        pool_handle_unref(h);
    }
    *len = legacy_len;
    if (batch_cb) {
        NostrSimplePool *previous_pool = middleware_pool;
        NostrSubscription *previous_sub = middleware_subscription;
        middleware_pool = NULL;
        middleware_subscription = NULL;
        NostrIncomingEvent *events = malloc(*len * sizeof(*events));
        if (events) {
            for (size_t i = 0; i < *len; i++) events[i] = batch[i].incoming;
            batch_cb(events, *len);
            free(events);
        } else {
            /* Preserve delivery even if the contiguous public view cannot
             * be allocated. Neither public event layout nor ownership changes. */
            for (size_t i = 0; i < *len; i++)
                batch_cb(&batch[i].incoming, 1);
        }
        middleware_pool = previous_pool;
        middleware_subscription = previous_sub;
    } else {
        for (size_t i = 0; i < *len; i++) {
            NostrSimplePool *previous_pool = middleware_pool;
            NostrSubscription *previous_sub = middleware_subscription;
            uint64_t previous_generation = middleware_generation;
            int64_t previous_since = middleware_live_since;
            middleware_pool = pool;
            middleware_subscription = batch[i].subscription;
            middleware_generation = batch[i].generation;
            middleware_live_since = batch[i].live_since;
            if (event_ex_cb)
                event_ex_cb(&batch[i].incoming, event_data);
            else if (event_cb)
                event_cb(&batch[i].incoming);
            else
                nostr_event_free(batch[i].incoming.event);
            middleware_pool = previous_pool;
            middleware_subscription = previous_sub;
            middleware_generation = previous_generation;
            middleware_live_since = previous_since;
        }
    }
    *len = 0;
}

static void pool_collect_event(NostrSimplePool *pool, NostrSubscription *sub,
                                const NostrOrderedDelivery *delivery,
                                PoolIncomingEvent **batch, size_t *len, size_t *cap) {
    NostrEvent *ev = delivery->event;
    char *computed_id = NULL;
    pthread_mutex_lock(&pool->pool_mutex);
    NostrPoolSubscription *h = pool_sub_owner(pool, sub);
    const char *eid = NULL;
    if (h ? h->unique : pool->dedup_unique) {
        eid = delivery->verified_wire ? ev->id : (computed_id = nostr_event_get_id(ev));
    }
    int seen = 0;
    if (h && eid) {
        seen = go_hash_map_get_string(h->seen, eid) != NULL;
        if (!seen) {
            char *copy = strdup(eid);
            if (copy) {
                char **slot = &h->seen_ring[h->seen_pos];
                if (*slot) { go_hash_map_remove_str(h->seen, *slot); free(*slot); }
                *slot = copy;
                h->seen_pos = (h->seen_pos + 1) % 4096;
                go_hash_map_insert_str(h->seen, copy, (void *)(uintptr_t)1);
            }
        }
    } else if (!h && eid) seen = pool_seen(pool, eid);
    bool has_middleware = h ? (!h->closed && h->event) :
        (pool->event_middleware_ex || pool->event_middleware || pool->batch_middleware);
    pthread_mutex_unlock(&pool->pool_mutex);
    free(computed_id);
    if (!seen && has_middleware && batch_add(batch, len, cap, ev, nostr_subscription_get_relay(sub), sub, delivery, h))
        return;
    nostr_event_free(ev);
}

/* Helper: remove subscription at index j from pool->subs (caller holds pool_mutex). */
static void pool_remove_sub_locked(NostrSimplePool *pool, size_t j) {
    for (PoolOwnedSub **b = &pool->sub_registry->owned_subs; *b; b = &(*b)->next) {
        if ((*b)->sub == pool->subs[j]) {
            PoolOwnedSub *gone = *b;
            *b = gone->next;
            free(gone);
            break;
        }
    }
    for (size_t k = j + 1; k < pool->subs_count; k++)
        pool->subs[k - 1] = pool->subs[k];
    pool->subs_count--;
    if (pool->subs_count == 0) { free(pool->subs); pool->subs = NULL; }
}

/* Deep copy of a filter set; NULL on allocation failure. */
static NostrFilters *pool_filters_copy(const NostrFilters *filters) {
    NostrFilters *owned = filters ? nostr_filters_new() : NULL;
    if (!owned) return NULL;
    for (size_t i = 0; i < filters->count; i++) {
        NostrFilter *dup = nostr_filter_copy(&filters->filters[i]);
        if (!dup) { nostr_filters_free(owned); return NULL; }
        bool added = nostr_filters_add(owned, dup);
        if (!added) nostr_filter_clear(dup);
        free(dup);
        if (!added) { nostr_filters_free(owned); return NULL; }
    }
    return owned;
}

/* nostrc-7i6w: called under pool_mutex for a CLOSED subscription about to be
 * freed. Wakes the worker: the AUTH OK that releases it may already be in. */
static void pool_park_locked(NostrSimplePool *pool, NostrRelay *relay,
                             NostrSubscription *sub, const NostrPoolCallbackInfo *info) {
    SubscriptionRegistry *reg = pool->sub_registry;
    PoolParked *p = reg ? calloc(1, sizeof(*p)) : NULL;
    if (p) p->filters = pool_filters_copy(sub->filters);
    if (!p || !p->filters) {
        free(p);
        fprintf(stderr, "[pool] could not keep CLOSED REQ on %s; the template refires it\n",
                nostr_relay_get_url_const(relay));
        return;
    }
    p->relay = relay;
    p->owner = pool_sub_owner(pool, sub);
    p->recovery = info->recovery;
    p->connection_generation = info->frame.connection_generation;
    p->closed_sequence = info->frame.sequence;
    p->next = reg->parked;
    reg->parked = p;
    if (pool->wake_ch) (void)go_channel_try_send(pool->wake_ch, (void *)(uintptr_t)1);
}

/* Every receive consults producer-position fences under the producer mutex.
 * This is also required in an already-running bounded drain: a later EOSE may
 * precede the next EVENT even though it was absent at the start of this pass. */
static void pool_drain_all(NostrSimplePool *pool,
                           NostrSubscription **subs, size_t count, size_t budget,
                           PoolIncomingEvent **batch, size_t *batch_len,
                           size_t *batch_cap) {
    for (size_t i = 0; i < count; i++) {
        NostrSubscription *sub = subs[i];
        if (!sub) continue;
        size_t remaining = budget;
        while (remaining && pool_sub_active(pool, sub)) {
            NostrOrderedDelivery delivery;
            NostrOrderedKind kind = nostr_subscription_next_ordered(sub, &delivery);
            if (kind == NOSTR_ORDERED_STOP) {
                /* Cancelled and fully drained: a retired REQ is not live, so
                 * it must neither count as this relay's subscription nor
                 * accumulate (nostrc-c8rjw). */
                pthread_mutex_lock(&pool->pool_mutex);
                for (size_t j = 0; j < pool->subs_count; j++) {
                    if (pool->subs[j] != sub) continue;
                    nostr_subscription_free(sub);
                    pool_remove_sub_locked(pool, j);
                    break;
                }
                pthread_mutex_unlock(&pool->pool_mutex);
                break;
            }
            if (kind == NOSTR_ORDERED_NONE) break;
            if (kind == NOSTR_ORDERED_EVENT) {
                remaining--;
                pool_collect_event(pool, sub, &delivery, batch, batch_len, batch_cap);
                continue;
            }
            pool_deliver_batch(pool, *batch, batch_len);
            /* Event middleware may close this handle reentrantly. The snapshot
             * retains the sub's storage, but its boundary is now retired. */
            if (!pool_sub_active(pool, sub)) { free(delivery.reason); break; }
            NostrRelay *relay = nostr_subscription_get_relay(sub);
            /* nostrc-7i6w: decide this CLOSED's recovery from its own frame
             * stamp (wire order), not from when this worker gets to it. */
            NostrPoolCallbackInfo info = { .frame = delivery.frame };
            pthread_mutex_lock(&pool->pool_mutex);
            NostrPoolSubscription *owner = pool_sub_owner(pool, sub);
            bool reissuing = owner || !pool->auto_unsub_on_eose;
            pthread_mutex_unlock(&pool->pool_mutex);
            if (kind == NOSTR_ORDERED_CLOSED && reissuing)
                info.recovery = nostr_simple_pool_classify_closed(delivery.reason, &delivery.frame);
            if (kind == NOSTR_ORDERED_EOSE) {
                (void)pool_closed_backoff_for(pool, relay, owner, -1);
            } else if (info.recovery == NOSTR_POOL_RECOVERY_BACKOFF) {
                uint64_t delay = pool_closed_backoff_for(pool, relay, owner, 1);
                info.retry_after_ms = delay == UINT64_MAX ? 0 : delay;
            }
            if (kind == NOSTR_ORDERED_EOSE)
                pool_subscription_notify(pool, relay, sub, "EOSE", NULL, &delivery, &info);
            else
                pool_subscription_notify(pool, relay, sub, "CLOSED", delivery.reason,
                                         &delivery, &info);
            free(delivery.reason);
            pthread_mutex_lock(&pool->pool_mutex);
            if (kind == NOSTR_ORDERED_CLOSED || (!owner && pool->auto_unsub_on_eose)) {
                for (size_t j = 0; j < pool->subs_count; j++) {
                    if (pool->subs[j] == sub) {
                        /* nostrc-7i6w: the pool keeps owning the closed REQ
                         * (its filters and recovery) past this drain. */
                        if (kind == NOSTR_ORDERED_CLOSED && info.recovery != NOSTR_POOL_RECOVERY_NONE)
                            pool_park_locked(pool, relay, sub, &info);
                        if (kind == NOSTR_ORDERED_EOSE) nostr_subscription_unsubscribe(sub);
                        nostr_subscription_close(sub, NULL);
                        nostr_subscription_free(sub);
                        pool_remove_sub_locked(pool, j);
                        /* Snapshot keeps its reference until delivery completes. */
                        break;
                    }
                }
                pthread_mutex_unlock(&pool->pool_mutex);
                break;
            }
            pthread_mutex_unlock(&pool->pool_mutex);
        }
        /* A bounded drain leaves a known accepted backlog, not a timer poll.
         * Re-signal once so fairness does not strand data after coalesced wakes. */
        if (!remaining && subs[i] && pool->wake_ch)
            (void)go_channel_try_send(pool->wake_ch, NULL);
    }
}

/* Stop is an explicit cancellation boundary. Quiesce producers, then deliver
 * accepted events and any queued protocol boundaries on the worker thread,
 * before stop/free releases subscriptions. */
static void pool_drain_stopped(NostrSimplePool *pool) {
    pthread_mutex_lock(&pool->pool_mutex);
    size_t count = pool->subs_count;
    NostrSubscription **subs = count ? malloc(count * sizeof(*subs)) : NULL;
    if (subs) for (size_t i = 0; i < count; i++)
        subs[i] = nostr_subscription_ref(pool->subs[i]);
    pthread_mutex_unlock(&pool->pool_mutex);
    if (!subs) return;

    for (size_t i = 0; i < count; i++) {
        if (!subs[i]) continue;
        nostr_subscription_unsubscribe(subs[i]);
        /* Lifecycle closes EVENT under sub_mutex, after in-flight dispatch. */
        nostr_subscription_wait(subs[i]);
    }
    PoolIncomingEvent *batch = NULL;
    size_t len = 0, cap = 0;
    pool_drain_all(pool, subs, count, SIZE_MAX, &batch, &len, &cap);
    pool_deliver_batch(pool, batch, &len);
    free(batch);
    for (size_t i = 0; i < count; i++) nostr_subscription_unref(subs[i]);
    free(subs);
}

/* Each subscription outlives the pool's replaceable reconnect template.
 * Own its snapshot until the last subscription reference is released, including
 * references held by an in-flight relay refire. Called with pool_mutex held. */
static NostrSubscription *pool_prepare_subscription(NostrSimplePool *pool, NostrRelay *relay,
                                                   const NostrFilters *filters) {
    if (!filters) return NULL;
    NostrFilters *owned = nostr_filters_new();
    if (!owned) return NULL;
    for (size_t i = 0; i < filters->count; i++) {
        NostrFilter *dup = nostr_filter_copy(&filters->filters[i]);
        if (!dup) {
            nostr_filters_free(owned);
            return NULL;
        }
        bool added = nostr_filters_add(owned, dup);
        if (!added) nostr_filter_clear(dup);
        free(dup);
        if (!added) {
            nostr_filters_free(owned);
            return NULL;
        }
    }
    NostrSubscription *sub = nostr_relay_prepare_subscription(relay, NULL, owned);
    if (!sub) {
        nostr_filters_free(owned);
        return NULL;
    }
    nostr_subscription_set_filters(sub, owned);
    if (!nostr_subscription_enable_ordered(sub, pool->wake_ch)) {
        nostr_subscription_free(sub);
        return NULL;
    }
    return sub;
}

/* Fires @filters on @relay and adds the subscription to pool->subs.
 * Called with pool_mutex held. */
static bool pool_fire_locked(NostrSimplePool *pool, NostrRelay *relay,
                             const NostrFilters *filters, const char *what,
                             NostrPoolSubscription *owner, bool recovery) {
    NostrSubscription *sub = pool_prepare_subscription(pool, relay, filters);
    if (!sub) return false;
    /* A CLOSED during reconnect must not restore the original pre-recovery
     * filters when AUTH accepts it later. Recompute from local time, never an
     * event's timestamp, just like the relay's live-subscription refire. */
    unsigned window = pool_recovery_window(pool);
    bool preserve = owner && owner->preserve_filters_on_recovery;
    if (recovery && window && !preserve) {
        int64_t since = (int64_t)time(NULL) - window;
        for (size_t i = 0; i < sub->filters->count; i++)
            sub->filters->filters[i].since = since;
    }
    PoolOwnedSub *binding = owner ? calloc(1, sizeof(*binding)) : NULL;
    if (owner && !binding) { nostr_subscription_free(sub); return false; }
    nostr_subscription_set_duplicate_delivery(sub, owner ? !owner->unique : !pool->dedup_unique);
    nostr_subscription_set_recovery_window(sub, window);
    if (preserve) nostr_subscription_preserve_filters_on_recovery(sub);
    Error *err = NULL;
    if (!nostr_subscription_fire(sub, &err)) {
        fprintf(stderr, "[simplepool] %s fire failed on %s: %s\n", what,
                nostr_relay_get_url_const(relay),
                (err && err->message) ? err->message : "(unknown)");
        if (err) free_error(err);
        nostr_subscription_close(sub, NULL);
        nostr_subscription_free(sub);
        free(binding);
        return false;
    }
    NostrSubscription **grown = (NostrSubscription **)realloc(
        pool->subs, (pool->subs_count + 1) * sizeof(NostrSubscription *));
    if (!grown) {
        nostr_subscription_close(sub, NULL);
        nostr_subscription_free(sub);
        free(binding);
        return false;
    }
    pool->subs = grown;
    pool->subs[pool->subs_count++] = sub;
    if (binding) {
        binding->sub = sub; binding->owner = owner;
        binding->next = pool->sub_registry->owned_subs;
        pool->sub_registry->owned_subs = binding;
    }
    fprintf(stderr, "[simplepool] %s on %s\n", what, nostr_relay_get_url_const(relay));
    return true;
}

/* nostrc-7i6w: is the held REQ @p due on its relay now? Sets *@wait_ms to
 * a backoff deadline that is still ahead. Called with pool_mutex held. */
static bool pool_parked_due(NostrSimplePool *pool, const PoolParked *p, uint64_t *wait_ms) {
    if (nostr_relay_get_connection_generation(p->relay) != p->connection_generation &&
        !(p->recovery == NOSTR_POOL_RECOVERY_BACKOFF && nostr_relay_has_reconnect_policy(p->relay)))
        return true; /* keep legacy cross-connection recovery; opt-in respects CLOSED backoff */
    switch (p->recovery) {
    case NOSTR_POOL_RECOVERY_BACKOFF: {
        uint64_t remaining = pool_closed_backoff_for(pool, p->relay, p->owner, 0);
        if (remaining && remaining != UINT64_MAX && remaining < *wait_ms) *wait_ms = remaining;
        return remaining == 0;
    }
    case NOSTR_POOL_RECOVERY_AWAIT_AUTH:
    case NOSTR_POOL_RECOVERY_AUTH_REFUSED: {
        /* Exactly once per AUTH OK: an OK true on this connection that the
         * relay sent after this CLOSED. The reissued REQ's own CLOSED, if
         * any, comes later still and waits for the next one. */
        NostrRelayAuthStatus status;
        return nostr_relay_get_auth_status(p->relay, &status) &&
               status.state == NOSTR_RELAY_AUTH_STATE_ACCEPTED &&
               status.connection_generation == p->connection_generation &&
               status.sequence > p->closed_sequence;
    }
    case NOSTR_POOL_RECOVERY_RECONNECT:
    case NOSTR_POOL_RECOVERY_NONE:
        return false;
    }
    return false;
}

/* nostrc-el92 / nostrc-7i6w: one reconcile pass, run by the worker when
 * something changed (a relay connected, an AUTH ended, a REQ was held, a
 * subscribe) or a backoff deadline passed; never on a cadence.
 *  - Held CLOSED REQs (PoolParked) are reissued with their own filters when
 *    their recovery says so (pool_parked_due), and only then.
 *  - The shared template fires on a connected relay that has neither a live
 *    nor a held REQ: one that connected after subscribe(), or whose REQ the
 *    pool could not keep. A relay's own reconnect refires its live REQs.
 * Skipped for auto_unsub_on_eose pools, which drop subs after EOSE on
 * purpose. Returns the ms until the next backoff deadline, or
 * POOL_WAIT_NO_DEADLINE_MS. */
static uint64_t pool_reconcile_subs(NostrSimplePool *pool) {
    uint64_t wait_ms = POOL_WAIT_NO_DEADLINE_MS;

    if (!pool) return wait_ms;
    pthread_mutex_lock(&pool->pool_mutex);

    SubscriptionRegistry *reg = pool->sub_registry;
    for (PoolParked **pp = reg ? &reg->parked : NULL; pp && *pp;) {
        PoolParked *p = *pp;
        if (!nostr_relay_is_connected(p->relay) || !pool_parked_due(pool, p, &wait_ms) ||
            !pool_fire_locked(pool, p->relay, p->filters,
                              nostr_simple_pool_recovery_name(p->recovery), p->owner, true)) {
            pp = &p->next;
            continue;
        }
        *pp = p->next;
        pool_parked_free(p);
    }
    for (size_t i = 0; !pool->auto_unsub_on_eose && pool->filters_shared && i < pool->relay_count; i++) {
        NostrRelay *relay = pool->relays[i];
        if (!relay || !nostr_relay_is_connected(relay) || pool_has_parked_locked(pool, relay))
            continue;
        uint64_t remaining = pool_closed_backoff(pool, relay, 0);
        if (remaining) {
            if (remaining != UINT64_MAX && remaining < wait_ms) wait_ms = remaining;
            continue;
        }
        bool has_sub = false;
        for (size_t j = 0; j < pool->subs_count; j++) {
            if (pool->subs[j] && !pool_sub_owner(pool, pool->subs[j]) && nostr_subscription_get_relay(pool->subs[j]) == relay) {
                has_sub = true;
                break;
            }
        }
        if (!has_sub) (void)pool_fire_locked(pool, relay, pool->filters_shared, "(re)subscribed", NULL, false);
    }
    for (NostrPoolSubscription *h = reg ? reg->handles : NULL; h; h = h->next) {
        if (h->closed) continue;
        for (size_t r = 0; r < h->relay_count; r++) {
            NostrRelay *relay = h->relays[r];
            if (!nostr_relay_is_connected(relay)) continue;
            bool exists = false;
            for (PoolOwnedSub *b = reg->owned_subs; b; b = b->next)
                if (b->owner == h && nostr_subscription_get_relay(b->sub) == relay) exists = true;
            for (PoolParked *p = reg->parked; p; p = p->next)
                if (p->owner == h && p->relay == relay) exists = true;
            if (!exists) (void)pool_fire_locked(pool, relay, h->filters, "handle", h, false);
        }
    }
    pthread_mutex_unlock(&pool->pool_mutex);
    return wait_ms;
}

void *simple_pool_thread_func(void *arg) {
    NostrSimplePool *pool = (NostrSimplePool *)arg;

    /* EVENT/EOSE/CLOSED producers, pool lifecycle changes and relay
     * listeners (connected, AUTH result: nostrc-7i6w) share a retained,
     * coalesced wake channel. Payloads stay in their public channels; the
     * ordered receiver checks producer fences before every EVENT receive.
     * The wait's only deadline is the next CLOSED backoff (nostrc-7i6w:
     * reconcile used to run on a 200ms cadence). */
    uint64_t wait_ms = POOL_WAIT_NO_DEADLINE_MS;

    while (atomic_load_explicit(&pool->running, memory_order_acquire)) {
        /* Consume the coalesced wake before reconcile and the snapshot.
         * A later wake remains for the wait below; new subscriptions cannot
         * be stranded behind a snapshot taken before the worker slept. */
        if (pool->wake_ch) {
            void *dummy = NULL;
            (void)go_channel_try_receive(pool->wake_ch, &dummy);
        }

        pthread_mutex_lock(&pool->sub_registry->delivery_mutex);
        /* 2. nostrc-el92 / nostrc-7i6w: reissue held CLOSED REQs that are due
         * and fire the shared template on relays that (re)connected. */
        wait_ms = POOL_WAIT_NO_DEADLINE_MS;
        if (atomic_load_explicit(&pool->running, memory_order_acquire))
            wait_ms = pool_reconcile_subs(pool);

        /* 3. Snapshot subscriptions under lock, after reconcile, so REQs it
         * just fired are drained in this pass. pool_fire_locked sends a REQ
         * and records it under the same pool_mutex, so a wake caused by its
         * first frame cannot be consumed above without the snapshot seeing
         * the subscription. */
        pthread_mutex_lock(&pool->pool_mutex);
        size_t local_count = pool->subs_count;
        NostrSubscription **local_subs = NULL;
        if (local_count > 0 && pool->subs) {
            local_subs = malloc(local_count * sizeof(NostrSubscription *));
            if (local_subs)
                for (size_t i = 0; i < local_count; i++)
                    local_subs[i] = nostr_subscription_ref(pool->subs[i]);
        }
        pthread_mutex_unlock(&pool->pool_mutex);

        /* 4. Bounded ordered drain of every snapshotted subscription. A drain
         * that hits its budget re-signals the wake channel. */
        PoolIncomingEvent *batch = NULL;
        size_t batch_len = 0, batch_cap = 0;

        if (local_subs && local_count > 0) {
            pool_drain_all(pool, local_subs, local_count, 256,
                           &batch, &batch_len, &batch_cap);
        }

        /* 5. Deliver batch to middleware outside of any locks */
        pool_deliver_batch(pool, batch, &batch_len);

        free(batch);
        for (size_t i = 0; local_subs && i < local_count; i++)
            nostr_subscription_unref(local_subs[i]);
        free(local_subs);
        pthread_mutex_unlock(&pool->sub_registry->delivery_mutex);

        /* 6. Sleep until a producer, lifecycle change or relay listener
         * signals, or the next CLOSED backoff deadline. Never let select
         * consume a raw EVENT ahead of EOSE: payloads stay in their own
         * channels and only this retained wake channel is selected. */
        if (pool->wake_ch && atomic_load_explicit(&pool->running, memory_order_acquire)) {
            GoSelectCase wake_case = { .op = GO_SELECT_RECEIVE, .chan = pool->wake_ch };
            go_select_timeout(&wake_case, 1, wait_ms);
        }
    }

    pthread_mutex_lock(&pool->sub_registry->delivery_mutex);
    pool_drain_stopped(pool);
    pthread_mutex_unlock(&pool->sub_registry->delivery_mutex);
    return NULL;
}

// Function to start the SimplePool
void nostr_simple_pool_start(NostrSimplePool *pool) {
    if (!pool) return;

    /* fp-ieg8: idempotent. This used to pthread_create unconditionally and
     * overwrite pool->thread, orphaning the previous worker -- never joined,
     * still draining subscriptions. Callers had to serialize start() themselves
     * (signet claims the transition under its own mutex for exactly this
     * reason); a second call is now a no-op instead of a leak.
     *
     * nostrc-9bygk: the thread is created WHILE holding pool_mutex and
     * running is set in the same critical section, so a concurrent
     * stop()/free() can never observe running==true before pool->thread is
     * a valid handle and join an uninitialized pthread_t. */
    pthread_mutex_lock(&pool->pool_mutex);
    if (pool->running) {
        pthread_mutex_unlock(&pool->pool_mutex);
        return;
    }
    /* Set running BEFORE creating the thread (both under pool_mutex): the
     * worker's first loop check must already see true (nostrc-q9lp0 review),
     * and a concurrent claim in stop()/free() blocks on pool_mutex until the
     * handle is valid. On create failure, roll back. */
    bool old_redial_enabled = pool->redial_enabled;
    atomic_store_explicit(&pool->running, true, memory_order_release);
    /* Re-arm background redial: an explicit disconnect_all()/disconnecting
     * stop() suspended it so it would not immediately dial back what the
     * caller just dropped. */
    pool->redial_enabled = true;
    int rc = pthread_create(&pool->thread, NULL, simple_pool_thread_func, (void *)pool);
    if (rc != 0) {
        atomic_store_explicit(&pool->running, false, memory_order_release);
        pool->redial_enabled = old_redial_enabled;
    }
    pthread_mutex_unlock(&pool->pool_mutex);

    if (rc != 0) {
        fprintf(stderr, "[pool] ERROR: failed to start pool worker thread\n");
        return;
    }

    /* Anything registered while the pool was down is due now. */
    pool_redial_wake(pool);
}

/* nostrc-9bygk: claim the pool worker for joining. Returns 1 with @out_t
 * set to a valid, not-yet-joined thread handle; 0 when no worker runs.
 * The handle is copied under pool_mutex (start() publishes it there), so
 * the join can never target an uninitialized or reused pthread_t. A second
 * concurrent claim sees running==false and returns 0, so the worker is
 * joined exactly once. */
static int pool_worker_claim_join(NostrSimplePool *pool, pthread_t *out_t) {
    pthread_mutex_lock(&pool->pool_mutex);
    if (!atomic_load_explicit(&pool->running, memory_order_acquire)) {
        pthread_mutex_unlock(&pool->pool_mutex);
        return 0;
    }
    atomic_store_explicit(&pool->running, false, memory_order_release);
    *out_t = pool->thread;
    pthread_mutex_unlock(&pool->pool_mutex);
    return 1;
}

// Function to stop the SimplePool
void nostr_simple_pool_stop(NostrSimplePool *pool) {
    if (!pool) return;

    /* Mirror of start()'s idempotence: joining pool->thread when no worker was
     * ever created means joining an uninitialized pthread_t. */
    pthread_t worker;
    if (!pool_worker_claim_join(pool, &worker)) return;

    /* Wake the worker so it sees running=false immediately */
    if (pool->wake_ch) {
        go_channel_try_send(pool->wake_ch, (void *)(uintptr_t)1);
    }
    pthread_join(worker, NULL);
    // On stop: unsubscribe/close/free any active subs and clear list
    pthread_mutex_lock(&pool->pool_mutex);
    if (pool->subs) {
        for (size_t i = 0; i < pool->subs_count; i++) {
            NostrSubscription *sub = pool->subs[i];
            if (!sub) continue;
            nostr_subscription_unsubscribe(sub);
            nostr_subscription_close(sub, NULL);
            nostr_subscription_free(sub);
        }
        while (pool->subs_count) pool_remove_sub_locked(pool, pool->subs_count - 1);
    }
    pool_clear_parked_locked(pool); /* nostrc-7i6w: stop ends held REQs too */
    // Optionally disconnect relays on stop when NOSTR_SIMPLE_POOL_DISCONNECT=1
    const char *disc = getenv("NOSTR_SIMPLE_POOL_DISCONNECT");
    int do_disc = (disc && *disc && strcmp(disc, "0") != 0) ? 1 : 0;
    if (do_disc && pool->relays) {
        /* fp-ieg8: the caller asked for the connections to be dropped, so
         * suspend redial rather than racing it to bring them straight back. */
        pool->redial_enabled = false;
        for (size_t i = 0; i < pool->relay_count; i++) {
            if (pool->relays[i]) nostr_relay_disconnect(pool->relays[i]);
        }
    }
    pthread_mutex_unlock(&pool->pool_mutex);
}

/* fp-1r0k: the shared body of subscribe()/subscribe_async(). The only
 * difference is whether relays are dialled on the caller's thread. Everything
 * after that -- the shared filter set, firing on connected relays, waking the
 * worker -- is identical, and must stay identical: the async caller relies on
 * filters_shared being published so the worker's reconcile pass can fire the
 * same subscription on relays that connect later. */
static void pool_subscribe_impl(NostrSimplePool *pool, const char **urls,
                                size_t url_count, NostrFilters filters,
                                bool unique, bool dial_inline) {
    if (!pool || !urls || url_count == 0) return;
    // Ensure relays exist (and, for the blocking variant, are connected)
    for (size_t i = 0; i < url_count; i++) {
        if (!urls[i] || !*urls[i]) continue;
        if (dial_inline) nostr_simple_pool_ensure_relay(pool, urls[i]);
        else nostr_simple_pool_ensure_relay_async(pool, urls[i]);
    }
    // Build deep-copied shared filters object for subscriptions
    NostrFilters *owned = nostr_filters_new();
    if (owned) {
        for (size_t i = 0; i < filters.count; i++) {
            NostrFilter *dup = nostr_filter_copy(&filters.filters[i]);
            if (dup) {
                /* Move contents out of dup into vector, then free shell */
                NostrFilter tmp = *dup;
                free(dup);
                (void)nostr_filters_add(owned, &tmp);
            }
        }
    }
    /* Publish the reconnect template and duplicate policy together. Both
     * reconcile/preparation and event dedup read them under pool_mutex. */
    pthread_mutex_lock(&pool->pool_mutex);
    pool->dedup_unique = unique;
    if (pool->filters_shared) {
        nostr_filters_free(pool->filters_shared);
    }
    pool->filters_shared = owned;
    /* nostrc-7i6w: a new subscription supersedes held CLOSED REQs. */
    for (PoolParked **p = &pool->sub_registry->parked; *p;) {
        if ((*p)->owner) { p = &(*p)->next; continue; }
        PoolParked *gone = *p; *p = gone->next; pool_parked_free(gone);
    }
    // Create and fire subscriptions per relay
    for (size_t i = 0; i < pool->relay_count; i++) {
        NostrRelay *relay = pool->relays[i];
        if (!relay || pool_closed_backoff(pool, relay, 0)) continue;
        NostrSubscription *sub = pool_prepare_subscription(pool, relay, pool->filters_shared);
        if (!sub) continue;
        nostr_subscription_set_duplicate_delivery(sub, !pool->dedup_unique);
        nostr_subscription_set_recovery_window(sub, pool_recovery_window(pool));
        Error *err = NULL;
        if (!nostr_subscription_fire(sub, &err)) {
            /* nostrc-el92: log instead of swallowing; the worker loop's
             * reconcile pass will retry once the relay is connected. */
            fprintf(stderr, "[simplepool] subscribe fire failed on %s (will retry on connect): %s\n",
                    nostr_relay_get_url_const(relay),
                    (err && err->message) ? err->message : "(unknown)");
            if (err) free_error(err);
            nostr_subscription_close(sub, NULL);
            nostr_subscription_free(sub);
            continue;
        }
        pool->subs = (NostrSubscription **)realloc(pool->subs, (pool->subs_count + 1) * sizeof(NostrSubscription *));
        pool->subs[pool->subs_count++] = sub;
    }
    pthread_mutex_unlock(&pool->pool_mutex);

    /* Wake the worker loop so it picks up the new subscriptions immediately */
    if (pool->wake_ch)
        go_channel_try_send(pool->wake_ch, (void *)(uintptr_t)1);
}

// Function to subscribe to multiple relays
void nostr_simple_pool_subscribe(NostrSimplePool *pool, const char **urls, size_t url_count, NostrFilters filters, bool unique) {
    pool_subscribe_impl(pool, urls, url_count, filters, unique, true);
}

void nostr_simple_pool_subscribe_async(NostrSimplePool *pool, const char **urls, size_t url_count, NostrFilters filters, bool unique) {
    pool_subscribe_impl(pool, urls, url_count, filters, unique, false);
}

// Function to query a single event from multiple relays
void nostr_simple_pool_query_single(NostrSimplePool *pool, const char **urls, size_t url_count, NostrFilter filter) {
    if (!pool || !urls || url_count == 0) return;

    // Feature gate: ONESHOT behavior (block until first event or EOSE/CLOSED), else delegate to subscribe
    // nostrc-9o1: Removed arbitrary timeout - use proper signals (EOSE, CLOSED, disconnect)
    const char *oneshot_env = getenv("NOSTR_SIMPLE_POOL_ONESHOT");
    int oneshot = (oneshot_env && *oneshot_env && strcmp(oneshot_env, "0") != 0) ? 1 : 0;

    if (!oneshot) {
        // Ensure relays exist/connected
        for (size_t i = 0; i < url_count; i++) {
            if (urls[i] && *urls[i]) nostr_simple_pool_ensure_relay(pool, urls[i]);
        }
        // Wrap the single filter into a Filters container and delegate to subscribe with de-dup enabled.
        NostrFilters one;
        memset(&one, 0, sizeof(one));
        one.count = 1;
        one.filters = (NostrFilter *)calloc(1, sizeof(NostrFilter));
        if (!one.filters) return;
        NostrFilter *dup = nostr_filter_copy(&filter);
        if (dup) { one.filters[0] = *dup; free(dup); } else { memset(&one.filters[0], 0, sizeof(NostrFilter)); }
        nostr_simple_pool_subscribe(pool, urls, url_count, one, true /* unique/dedup */);
        free(one.filters);
        return;
    }

    // ONESHOT path: create ephemeral subscriptions, deliver first event via middleware, then close.
    for (size_t i = 0; i < url_count; i++) {
        const char *url = urls[i];
        if (!url || !*url) continue;
        nostr_simple_pool_ensure_relay(pool, url);
        // Find the relay object
        NostrRelay *relay = NULL;
        pthread_mutex_lock(&pool->pool_mutex);
        for (size_t r = 0; r < pool->relay_count; r++) {
            if (pool->relays[r] && strcmp(pool->relays[r]->url, url) == 0) { relay = pool->relays[r]; break; }
        }
        pthread_mutex_unlock(&pool->pool_mutex);
        if (!relay) continue;

        // Build a filters object with the single filter
        NostrFilters *fs = nostr_filters_new();
        if (!fs) continue;
        NostrFilter *dup = nostr_filter_copy(&filter);
        if (dup) { NostrFilter tmp = *dup; free(dup); (void)nostr_filters_add(fs, &tmp); } else { NostrFilter tmp = {0}; (void)nostr_filters_add(fs, &tmp); }

        NostrSubscription *sub = nostr_relay_prepare_subscription(relay, NULL, fs);
        if (!sub) { nostr_filters_free(fs); continue; }
        nostr_subscription_set_filters(sub, fs);
        GoChannel *notify = go_channel_create(1);
        if (!notify || !nostr_subscription_enable_ordered(sub, notify)) {
            if (notify) go_channel_unref(notify);
            nostr_subscription_free(sub);
            continue;
        }
        Error *err = NULL;
        if (!nostr_subscription_fire(sub, &err)) {
            if (err) free_error(err);
            nostr_subscription_close(sub, NULL);
            nostr_subscription_free(sub);
            go_channel_close(notify);
            go_channel_unref(notify);
            continue;
        }

        /* Same ordered primitive as the persistent worker. Waiting consumes a
         * coalesced wake only, never an EVENT ahead of its producer EOSE fence. */
        NostrOrderedDelivery delivery;
        NostrOrderedKind kind;
        while ((kind = nostr_subscription_next_ordered(sub, &delivery)) == NOSTR_ORDERED_NONE) {
            GoSelectCase ready = { .op = GO_SELECT_RECEIVE, .chan = notify };
            go_select(&ready, 1);
        }
        PoolIncomingEvent *batch = NULL;
        size_t len = 0, cap = 0;
        if (kind == NOSTR_ORDERED_EVENT)
            pool_collect_event(pool, sub, &delivery, &batch, &len, &cap);
        pool_deliver_batch(pool, batch, &len);
        free(batch);
        if (kind == NOSTR_ORDERED_EOSE || kind == NOSTR_ORDERED_CLOSED)
            pool_subscription_notify(pool, relay, sub,
                kind == NOSTR_ORDERED_EOSE ? "EOSE" : "CLOSED", delivery.reason, &delivery, NULL);
        free(delivery.reason);

        // Close/free ephemeral subscription
        nostr_subscription_close(sub, NULL);
        nostr_subscription_free(sub);
        go_channel_close(notify);
        go_channel_unref(notify);
        // fs freed by sub free via nostr_subscription_set_filters ownership
    }
}

/* ========================================================================
 * nostrc-py1: Relay Brown List API
 * ======================================================================== */

void nostr_simple_pool_set_brown_list_enabled(NostrSimplePool *pool, bool enabled) {
    if (!pool) return;
    pthread_mutex_lock(&pool->pool_mutex);
    pool->brown_list_enabled = enabled;
    pthread_mutex_unlock(&pool->pool_mutex);

    fprintf(stderr, "[pool] brown list %s\n", enabled ? "enabled" : "disabled");
}

bool nostr_simple_pool_get_brown_list_enabled(NostrSimplePool *pool) {
    if (!pool) return false;
    pthread_mutex_lock(&pool->pool_mutex);
    bool result = pool->brown_list_enabled;
    pthread_mutex_unlock(&pool->pool_mutex);
    return result;
}

NostrBrownList *nostr_simple_pool_get_brown_list(NostrSimplePool *pool) {
    if (!pool) return NULL;
    return pool->brown_list;
}

bool nostr_simple_pool_is_relay_browned(NostrSimplePool *pool, const char *url) {
    if (!pool || !pool->brown_list || !url) return false;
    return nostr_brown_list_is_browned(pool->brown_list, url);
}

void nostr_simple_pool_clear_brown_list(NostrSimplePool *pool) {
    if (!pool || !pool->brown_list) return;
    nostr_brown_list_clear_all(pool->brown_list);
    fprintf(stderr, "[pool] brown list cleared\n");
}

bool nostr_simple_pool_clear_relay_brown(NostrSimplePool *pool, const char *url) {
    if (!pool || !pool->brown_list || !url) return false;
    return nostr_brown_list_clear_relay(pool->brown_list, url);
}

void nostr_simple_pool_get_brown_list_stats(NostrSimplePool *pool, NostrBrownListStats *stats) {
    if (!stats) return;
    memset(stats, 0, sizeof(NostrBrownListStats));
    if (!pool || !pool->brown_list) return;
    nostr_brown_list_get_stats(pool->brown_list, stats);
}

/* Independent subscriptions use the same relays, ordered worker and AUTH/CLOSED
 * recovery machinery as the legacy template, but never replace that template. */
NostrPoolSubscription *nostr_simple_pool_subscription_open(
    NostrSimplePool *pool, const char **urls, size_t count, const NostrFilters *filters,
    bool unique, NostrPoolEventFunc event, NostrPoolStateFunc state, void *data) {
    return nostr_simple_pool_subscription_open_full(pool, urls, count, filters, unique,
                                                    false, event, state, data);
}

NostrPoolSubscription *nostr_simple_pool_subscription_open_full(
    NostrSimplePool *pool, const char **urls, size_t count, const NostrFilters *filters,
    bool unique, bool preserve_filters_on_recovery,
    NostrPoolEventFunc event, NostrPoolStateFunc state, void *data) {
    if (!pool || !pool->sub_registry || !urls || !count || !filters || !filters->count)
        return NULL;
    NostrPoolSubscription *h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    atomic_init(&h->refs, 1);
    h->filters = pool_filters_copy(filters);
    h->relays = calloc(count, sizeof(*h->relays));
    h->seen = unique ? go_hash_map_create(4096) : NULL;
    if (!h->filters || !h->relays || (unique && !h->seen)) {
        pool_handle_unref(h); return NULL;
    }
    SubscriptionRegistry *reg = pool->sub_registry;
    pthread_mutex_lock(&reg->delivery_mutex);
    for (size_t i = 0; i < count; i++) {
        NostrRelay *r = pool_register_relay(pool, urls[i], NULL);
        if (!r) {
            pthread_mutex_unlock(&reg->delivery_mutex);
            pool_handle_unref(h); return NULL;
        }
        bool duplicate = false;
        for (size_t j = 0; j < h->relay_count; j++)
            if (h->relays[j] == r) duplicate = true;
        if (!duplicate) h->relays[h->relay_count++] = r;
    }
    h->pool = pool; h->unique = unique;
    h->preserve_filters_on_recovery = preserve_filters_on_recovery;
    h->event = event; h->state = state; h->data = data;
    pthread_mutex_lock(&pool->pool_mutex);
    atomic_fetch_add(&h->refs, 1); /* registry ownership */
    h->next = reg->handles; reg->handles = h;
    pthread_mutex_unlock(&pool->pool_mutex);
    pthread_mutex_unlock(&reg->delivery_mutex);
    pool_redial_wake(pool);
    if (pool->wake_ch) (void)go_channel_try_send(pool->wake_ch, NULL);
    return h;
}

void nostr_pool_subscription_close(NostrPoolSubscription *h) {
    if (!h || !h->pool) return;
    NostrSimplePool *pool = h->pool;
    SubscriptionRegistry *reg = pool->sub_registry;
    pthread_mutex_lock(&reg->delivery_mutex);
    pthread_mutex_lock(&pool->pool_mutex);
    if (!h->closed) {
        h->closed = true;
        for (size_t i = 0; i < pool->subs_count;) {
            NostrSubscription *sub = pool->subs[i];
            if (pool_sub_owner(pool, sub) != h) { i++; continue; }
            nostr_subscription_unsubscribe(sub);
            nostr_subscription_close(sub, NULL);
            pool_remove_sub_locked(pool, i);
            nostr_subscription_free(sub);
        }
        for (PoolParked **p = &reg->parked; *p;) {
            if ((*p)->owner != h) { p = &(*p)->next; continue; }
            PoolParked *gone = *p; *p = gone->next; pool_parked_free(gone);
        }
        pthread_mutex_lock(&reg->mutex);
        for (PoolClosedBackoff **b = &reg->closed_backoff; *b;) {
            if ((*b)->owner != h) { b = &(*b)->next; continue; }
            PoolClosedBackoff *gone = *b; *b = gone->next; free(gone);
        }
        pthread_mutex_unlock(&reg->mutex);
        nostr_filters_free(h->filters); h->filters = NULL;
        if (h->seen) { go_hash_map_destroy(h->seen); h->seen = NULL; }
        for (size_t i = 0; i < 4096; i++) { free(h->seen_ring[i]); h->seen_ring[i] = NULL; }
        free(h->relays); h->relays = NULL; h->relay_count = 0;
    }
    pthread_mutex_unlock(&pool->pool_mutex);
    pthread_mutex_unlock(&reg->delivery_mutex);
}

void nostr_pool_subscription_free(NostrPoolSubscription *h) {
    if (!h) return;
    nostr_pool_subscription_close(h);
    if (h->pool) {
        NostrSimplePool *pool = h->pool;
        SubscriptionRegistry *reg = pool->sub_registry;
        pthread_mutex_lock(&reg->delivery_mutex);
        pthread_mutex_lock(&pool->pool_mutex);
        NostrPoolSubscription **p = &reg->handles;
        while (*p && *p != h) p = &(*p)->next;
        if (*p) { *p = h->next; pool_handle_unref(h); }
        h->pool = NULL;
        pthread_mutex_unlock(&pool->pool_mutex);
        pthread_mutex_unlock(&reg->delivery_mutex);
    }
    pool_handle_unref(h);
}

bool nostr_simple_pool_snapshot_relays(NostrSimplePool *pool,
    NostrPoolRelaySnapshot **out, size_t *count) {
    if (out) *out = NULL;
    if (count) *count = 0;
    if (!pool || !out || !count) return false;
    pthread_mutex_lock(&pool->pool_mutex);
    size_t n = pool->relay_count;
    NostrPoolRelaySnapshot *items = n ? calloc(n, sizeof(*items)) : NULL;
    if (n && !items) { pthread_mutex_unlock(&pool->pool_mutex); return false; }
    for (size_t i = 0; i < n; i++) {
        NostrRelay *r = pool->relays[i];
        items[i].url = strdup(nostr_relay_get_url_const(r));
        if (!items[i].url) {
            pthread_mutex_unlock(&pool->pool_mutex);
            nostr_simple_pool_snapshot_relays_free(items, n); return false;
        }
        items[i].connection_state = nostr_relay_get_connection_state(r);
        (void)nostr_relay_get_auth_status(r, &items[i].auth);
        items[i].reconnect_after_ms = nostr_relay_get_next_reconnect_ms(r);
        items[i].browned = pool->brown_list_enabled && pool->brown_list &&
            nostr_brown_list_should_skip(pool->brown_list, items[i].url);
        SubscriptionRegistry *reg = pool->sub_registry;
        uint64_t now = closed_backoff_now();
        pthread_mutex_lock(&reg->mutex);
        for (PoolClosedBackoff *b = reg->closed_backoff; b; b = b->next)
            if (b->relay == r && b->due_ms > now &&
                b->due_ms - now > items[i].closed_backoff_ms)
                items[i].closed_backoff_ms = b->due_ms - now;
        pthread_mutex_unlock(&reg->mutex);
    }
    pthread_mutex_unlock(&pool->pool_mutex);
    *out = items; *count = n;
    return true;
}

void nostr_simple_pool_snapshot_relays_free(NostrPoolRelaySnapshot *items, size_t count) {
    if (!items) return;
    for (size_t i = 0; i < count; i++) free(items[i].url);
    free(items);
}
