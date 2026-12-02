#define G_LOG_DOMAIN "gnostr-pool"

#include "nostr_simple_pool.h"
#include "nostr_query_batcher.h"  /* nostrc-ozlp: query batching */
#include "nostr_event_bus.h"      /* nostrc-7typ: EventBus integration */
#include "nostr_relay.h"
#include "nostr-error.h"          /* NOSTR_ERROR domain */
#include "nostr-subscription.h"
#include "nostr-filter.h"
#include "nostr-event.h"
#include "json.h"
#include "channel.h"
#include "select.h"
#include "nostr_pool_channel_wait.h"
#include "context.h"
#include "error.h"
#include "go.h"
#include "wait_group.h"
#include <nsync_time.h>
#include "hash_map.h"
#include "nostr/metrics.h"
#include <glib.h>
#include <gio/gio.h>
#include <string.h>
#include <stdbool.h>
#include <pthread.h>

/* ========================================================================
 * EventBus Integration Helpers (nostrc-7typ)
 * ======================================================================== */

/**
 * event_bus_emit_event:
 * @ev: The NostrEvent to emit
 *
 * Emits an event to the EventBus with topic "event::kind::X" where X is the event kind.
 * Passes the NostrEvent* directly to avoid JSON serialization on the worker thread
 * (which caused ASan stack overflow via json_dumps recursion — hq-somxz).
 */
static void event_bus_emit_event(NostrEvent *ev) {
    if (!ev) return;

    GNostrEventBus *bus = gnostr_event_bus_get_default();
    if (!bus) return;

    /* Get event kind to build topic */
    int kind = nostr_event_get_kind(ev);
    gchar *topic = gnostr_event_bus_format_event_topic(kind);
    if (!topic) return;

    /* Pass NostrEvent* directly — no serialization on hot path */
    gnostr_event_bus_emit(bus, topic, ev);

    g_free(topic);
}

/**
 * event_bus_emit_eose:
 * @subscription_id: The subscription ID that received EOSE
 *
 * Emits an EOSE notification to the EventBus with topic "eose::subscription-id".
 */
static void event_bus_emit_eose(const char *subscription_id) {
    if (!subscription_id) return;

    GNostrEventBus *bus = gnostr_event_bus_get_default();
    if (!bus) return;

    gchar *topic = gnostr_event_bus_format_eose_topic(subscription_id);
    if (topic) {
        gnostr_event_bus_emit(bus, topic, NULL);
        g_free(topic);
    }
}

/**
 * event_bus_emit_ok:
 * @event_id: The event ID that was acknowledged
 * @success: Whether the relay accepted the event
 * @message: Optional message from the relay
 *
 * Emits an OK acknowledgment to the EventBus with topic "ok::event-id".
 * Note: Currently unused in SimplePool but provided for future use when
 * event publishing is integrated. Publishing typically happens via NostrRelay.
 */
static void G_GNUC_UNUSED event_bus_emit_ok(const char *event_id, gboolean success, const char *message) {
    if (!event_id) return;

    GNostrEventBus *bus = gnostr_event_bus_get_default();
    if (!bus) return;

    gchar *topic = gnostr_event_bus_format_ok_topic(event_id);
    if (topic) {
        /* Build simple JSON payload for OK response */
        g_autofree gchar *payload = g_strdup_printf("{\"success\":%s,\"message\":\"%s\"}",
                                          success ? "true" : "false",
                                          message ? message : "");
        gnostr_event_bus_emit(bus, topic, (gpointer)payload);
        g_free(topic);
    }
}

/**
 * event_bus_emit_notice:
 * @relay_url: The relay URL that sent the notice
 * @message: The notice message
 *
 * Emits a notice to the EventBus with topic "notice::relay-url".
 * Note: Currently unused but provided for future use when NOTICE messages
 * from relays are captured and forwarded.
 */
static void G_GNUC_UNUSED event_bus_emit_notice(const char *relay_url, const char *message) {
    if (!relay_url) return;

    GNostrEventBus *bus = gnostr_event_bus_get_default();
    if (!bus) return;

    g_autofree gchar *topic = g_strdup_printf("notice::%s", relay_url);
    if (topic) {
        gnostr_event_bus_emit(bus, topic, (gpointer)message);
    }
}

/**
 * event_bus_emit_closed:
 * @relay_url: The relay URL that closed the subscription
 * @subscription_id: The subscription that was closed
 * @reason: The reason for closing (may be NULL)
 *
 * Emits a CLOSED notification to the EventBus. This is treated as a notice
 * since it's an informational message from the relay.
 */
static void event_bus_emit_closed(const char *relay_url, const char *subscription_id, const char *reason) {
    if (!relay_url) return;

    GNostrEventBus *bus = gnostr_event_bus_get_default();
    if (!bus) return;

    /* Build message for CLOSED notification */
    g_autofree gchar *message = g_strdup_printf("{\"type\":\"closed\",\"subscription_id\":\"%s\",\"reason\":\"%s\"}",
                                      subscription_id ? subscription_id : "",
                                      reason ? reason : "");
    g_autofree gchar *topic = g_strdup_printf("notice::%s", relay_url);
    if (topic) {
        gnostr_event_bus_emit(bus, topic, (gpointer)message);
    }
}

/* ========================================================================
 * Worker Thread Spawning (hq-oznk2)
 *
 * ASan inflates stack frames 3-4x.  The default ~8 MB thread stack
 * overflows on deep call chains (Go channel ops, relay negotiation).
 * Use pthread_create with 32 MB stack when ASan is active.
 * ======================================================================== */

/* __has_feature is a Clang builtin; GCC's preprocessor errors on the
 * __has_feature(...) token even when defined(__has_feature) is false (both
 * operands are macro-expanded before && is evaluated). Shim it to 0 so the
 * ASan detection below is portable to GCC (which uses __SANITIZE_ADDRESS__). */
#ifndef __has_feature
#define __has_feature(x) 0
#endif
#if defined(__SANITIZE_ADDRESS__) || \
    (defined(__has_feature) && __has_feature(address_sanitizer))
#define POOL_ASAN_ACTIVE 1
#else
#define POOL_ASAN_ACTIVE 0
#endif

#define POOL_ASAN_STACK_SIZE (32u * 1024u * 1024u)  /* 32 MB */

typedef struct {
    GThreadFunc func;
    gpointer    data;
} PoolThreadTrampoline;

static void *pool_thread_trampoline(void *arg) {
    PoolThreadTrampoline *t = arg;
    GThreadFunc func = t->func;
    gpointer    data = t->data;
    g_free(t);
    func(data);
    return NULL;
}

/**
 * spawn_worker_thread:
 * @name: thread name (for logging only)
 * @func: entry point
 * @data: user data passed to @func
 *
 * Creates a detached worker thread.  Under ASan (or when the
 * NOSTR_LARGE_STACK env var is set) uses pthread_create with a
 * 32 MB stack; otherwise delegates to g_thread_new.
 */
static void spawn_worker_thread(const char *name,
                                GThreadFunc func,
                                gpointer    data) {
    gboolean need_large_stack = POOL_ASAN_ACTIVE || g_getenv("NOSTR_LARGE_STACK");

    if (need_large_stack) {
        pthread_t      tid;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, POOL_ASAN_STACK_SIZE);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

        PoolThreadTrampoline *t = g_new(PoolThreadTrampoline, 1);
        t->func = func;
        t->data = data;

        int rc = pthread_create(&tid, &attr, pool_thread_trampoline, t);
        pthread_attr_destroy(&attr);

        if (rc != 0) {
            g_debug("[POOL] pthread_create('%s', 32MB stack) failed: %s — "
                    "falling back to g_thread_new", name, g_strerror(rc));
            g_free(t);
            GThread *thr = g_thread_new(name, func, data);
            g_thread_unref(thr);
        }
    } else {
        GThread *thr = g_thread_new(name, func, data);
        g_thread_unref(thr);
    }
}

/* GNostrSimplePool GObject implementation */
G_DEFINE_TYPE(GNostrSimplePool, gnostr_simple_pool, G_TYPE_OBJECT)

enum {
    SIGNAL_EVENTS,
    N_SIGNALS
};

static guint pool_signals[N_SIGNALS] = {0};

/* Forward decl for URL helpers used below */
static void free_urls(char **urls, size_t count);

 

static void nostr_simple_pool_finalize(GObject *object) {
    GNostrSimplePool *self = GNOSTR_SIMPLE_POOL(object);

    /* nostrc-ozlp: Free query batcher first (it may have refs to pool) */
    if (self->batcher) {
        nostr_query_batcher_free(self->batcher);
        self->batcher = NULL;
    }

    /* nostrc-ey0f: Atomically exchange pool pointer with NULL to prevent
     * any possibility of double-free if finalize is somehow called twice
     * or from concurrent paths. */
    NostrSimplePool *pool = __atomic_exchange_n(&self->pool, NULL, __ATOMIC_SEQ_CST);
    if (pool) {
        nostr_simple_pool_free(pool);
    }
    G_OBJECT_CLASS(gnostr_simple_pool_parent_class)->finalize(object);
}

/* paginator code moved below after dedup helpers */

static void gnostr_simple_pool_class_init(GNostrSimplePoolClass *klass) {
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->finalize = nostr_simple_pool_finalize;

    /* events: emitted with (GPtrArray* batch) where elements are strings or boxed events depending on emitter */
    pool_signals[SIGNAL_EVENTS] = g_signal_new(
        "events",
        G_TYPE_FROM_CLASS(klass),
        G_SIGNAL_RUN_LAST,
        0, /* class offset */
        NULL, NULL,
        NULL, /* default C marshaller for (POINTER) is fine */
        G_TYPE_NONE,
        1,
        G_TYPE_POINTER /* GPtrArray* */);
}

static void gnostr_simple_pool_init(GNostrSimplePool *self) {
    /* Force robust JSON backend to avoid inline compact parser issues */
    nostr_json_force_fallback(true);
    self->pool = nostr_simple_pool_new();
}

GNostrSimplePool *gnostr_simple_pool_new(void) {
    return g_object_new(GNOSTR_TYPE_SIMPLE_POOL, NULL);
}

void gnostr_simple_pool_add_relay(GNostrSimplePool *self, NostrRelay *relay) {
    if (!self || !self->pool || !relay) return;
    const char *url = nostr_relay_get_url_const(relay);
    if (url) nostr_simple_pool_ensure_relay(self->pool, url);
}

GPtrArray *gnostr_simple_pool_query_sync(GNostrSimplePool *self, NostrFilter *filter, GError **error) {
    (void)self; (void)filter;
    if (error) *error = g_error_new_literal(g_quark_from_static_string("nostr-simple-pool"), 1, "gnostr_simple_pool_query_sync is not implemented in this wrapper");
    return NULL;
}

/* Async scaffolding: subscribe-many (persistent live) */
typedef struct {
    GTask *task;
} SubscribeCtx;

static void subscribe_ctx_free(SubscribeCtx *c) {
    if (!c) return;
    if (c->task) g_object_unref(c->task);
    g_free(c);
}

typedef struct {
    GObject *self_obj; /* GNostrSimplePool* as GObject */
    char **urls;       /* owned deep copy */
    size_t url_count;
    NostrFilters *filters;    /* owned deep copy for thread lifetime */
    GCancellable *cancellable;/* borrowed */
} SubscribeManyCtx;

/* Helpers to deep-copy and free URL arrays */
static char **dup_urls(const char **urls, size_t count) {
    if (!urls || count == 0) return NULL;
    char **out = g_new0(char*, count);
    for (size_t i = 0; i < count; i++) {
        const char *u = urls[i];
        out[i] = u ? g_strdup(u) : NULL;
    }
    return out;
}

static void free_urls(char **urls, size_t count) {
    if (!urls) return;
    for (size_t i = 0; i < count; i++) {
        g_free(urls[i]);
    }
    g_free(urls);
}

static gboolean emit_events_on_main(gpointer data) {
    /* Takes ownership of arr */
    typedef struct { GObject *obj; GPtrArray *arr; } EmitCtx;
    EmitCtx *e = (EmitCtx *)data;
    g_signal_emit(e->obj, pool_signals[SIGNAL_EVENTS], 0, e->arr);
    g_ptr_array_unref(e->arr);
    g_object_unref(e->obj);
    g_free(e);
    return G_SOURCE_REMOVE;
}

/* ========================================================================
 * Batch Processing Configuration (nostrc-bhm)
 * ======================================================================== */

#define BATCH_SIZE_DEFAULT 50     /* Default max events per batch */
#define BATCH_SIZE_MIN     10     /* Minimum batch size */
#define BATCH_SIZE_MAX     500    /* Maximum batch size */

/* Get configured batch size from environment or use default */
static guint get_batch_size(void) {
    static guint cached_size = 0;
    static gboolean initialized = FALSE;

    if (!initialized) {
        const char *env = g_getenv("NOSTR_BATCH_SIZE");
        if (env && *env) {
            int v = atoi(env);
            if (v >= BATCH_SIZE_MIN && v <= BATCH_SIZE_MAX) {
                cached_size = (guint)v;
            } else {
                cached_size = BATCH_SIZE_DEFAULT;
            }
        } else {
            cached_size = BATCH_SIZE_DEFAULT;
        }
        initialized = TRUE;
        g_debug("[BATCH] Using batch size: %u", cached_size);
    }
    return cached_size;
}

/* Compare function for sorting events by created_at (ascending - oldest first) */
static gint compare_events_by_created_at(gconstpointer a, gconstpointer b) {
    const NostrEvent *ev_a = *(const NostrEvent **)a;
    const NostrEvent *ev_b = *(const NostrEvent **)b;

    int64_t ca_a = nostr_event_get_created_at(ev_a);
    int64_t ca_b = nostr_event_get_created_at(ev_b);

    if (ca_a < ca_b) return -1;
    if (ca_a > ca_b) return 1;
    return 0;
}

/* Sort batch by created_at and emit to main thread */
static void emit_batch_sorted(GObject *self_obj, GPtrArray *batch) {
    if (!batch || batch->len == 0) {
        if (batch) g_ptr_array_unref(batch);
        return;
    }

    /* Sort events by created_at (oldest first for chronological processing) */
    g_ptr_array_sort(batch, compare_events_by_created_at);

    /* CRITICAL: Save batch length BEFORE transferring ownership to main thread.
     * nostrc-sln: Fix heap-use-after-free - main thread may free batch before
     * we read batch->len at the end of this function. */
    guint batch_len = batch->len;

    /* Emit on main loop */
    typedef struct { GObject *obj; GPtrArray *arr; } EmitCtx;
    EmitCtx *e = g_new0(EmitCtx, 1);
    e->obj = g_object_ref(self_obj);
    e->arr = batch; /* transfer ownership - main thread will free */
    g_main_context_invoke_full(NULL, G_PRIORITY_DEFAULT, emit_events_on_main, e, NULL);

    /* Track batch metrics - use saved length, not batch->len (batch may be freed) */
    nostr_metric_counter_add("batch_emitted", 1);
    nostr_metric_counter_add("batch_events_total", batch_len);
}

/* Bounded de-dup set for event ids */
typedef struct {
    GHashTable *set; /* key: char* (id), value: gpointer(1) */
    GQueue *order;   /* holds same char* pointers in insertion order */
    gsize cap;
} DedupSet;

static DedupSet *dedup_set_new(gsize cap) {
    DedupSet *d = g_new0(DedupSet, 1);
    d->set = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    d->order = g_queue_new();
    d->cap = cap > 0 ? cap : 65536;
    return d;
}

static void dedup_set_free(DedupSet *d) {
    if (!d) return;
    if (d->order) {
        /* order nodes' data are same pointers as keys in set; do not free here */
        g_queue_free(d->order);
    }
    if (d->set) g_hash_table_destroy(d->set);
    g_free(d);
}

static gboolean dedup_set_seen(DedupSet *d, const char *id) {
    if (!d || !id || !*id) return FALSE;
    if (g_hash_table_contains(d->set, id)) return TRUE;
    /* Insert */
    char *key = g_strdup(id);
    g_hash_table_insert(d->set, key, GINT_TO_POINTER(1));
    g_queue_push_tail(d->order, key);
    /* Evict if over cap */
    while (g_hash_table_size(d->set) > d->cap) {
        char *old = g_queue_pop_head(d->order);
        if (!old) break;
        g_hash_table_remove(d->set, old); /* frees old via key destroy */
    }
    return FALSE;
}

/* Background paginator with interval */
typedef struct {
    GObject *self_obj;      /* GNostrSimplePool* as GObject */
    char **urls;            /* owned deep copy */
    size_t url_count;
    NostrFilter *base_filter; /* owned copy */
    guint interval_ms;
    GCancellable *cancellable; /* optional, ref-held */
    GTask *task;            /* for immediate async completion */
} PaginateCtx;

static void paginate_ctx_free(PaginateCtx *ctx) {
    if (!ctx) return;
    if (ctx->urls) {
        for (size_t i = 0; i < ctx->url_count; i++) g_free(ctx->urls[i]);
        g_free(ctx->urls);
    }
    if (ctx->base_filter) nostr_filter_free(ctx->base_filter);
    if (ctx->task) g_object_unref(ctx->task);
    if (ctx->cancellable) g_object_unref(ctx->cancellable);
    if (ctx->self_obj) g_object_unref(ctx->self_obj);
    g_free(ctx);
}

static gpointer paginate_with_interval_thread(gpointer user_data) {
    PaginateCtx *ctx = (PaginateCtx *)user_data;
    if (!ctx) return NULL;

    /* Session-level de-dup for event IDs across pages */
    DedupSet *seen = dedup_set_new(65536);

    /* Initialize until cursor from base filter */
    NostrTimestamp next_until = 0;
    if (ctx->base_filter) {
        next_until = (NostrTimestamp)nostr_filter_get_until_i64(ctx->base_filter);
    }

    const char *exit_reason = "";
    while (!(ctx->cancellable && g_cancellable_is_cancelled(ctx->cancellable))) {
        /* Build per-page filters: copy base and set until */
        NostrFilters *filters = nostr_filters_new();
        NostrFilter *f = nostr_filter_copy(ctx->base_filter);
        if (next_until > 0) {
            nostr_filter_set_until_i64(f, (int64_t)next_until);
        }
        nostr_filters_add(filters, f); /* moves contents; free the zeroed shell */
        nostr_filter_free(f);

        /* Prepare subs per URL */
        typedef struct { NostrRelay *relay; NostrSubscription *sub; gboolean eosed; } SubItem;
        GPtrArray *subs = g_ptr_array_new_with_free_func(NULL);
        GoContext *bg = go_context_background();
        for (size_t i = 0; i < ctx->url_count; i++) {
            if (ctx->cancellable && g_cancellable_is_cancelled(ctx->cancellable)) break;
            const char *url = ctx->urls[i];
            if (!url || !*url) continue;
            Error *err = NULL;
            NostrRelay *relay = nostr_relay_new(bg, url, &err);
            if (!relay) {
                if (err) { free_error(err); }
                continue;
            }
            /* Skip signature verification - nostrdb handles this during ingestion */
            relay->assume_valid = true;
            if (!nostr_relay_connect(relay, &err)) {
                if (err) { free_error(err); }
                nostr_relay_free(relay);
                continue;
            }
            /* Prepare subscription using shared filters (no ownership transfer) */
            NostrSubscription *sub = nostr_relay_prepare_subscription(relay, bg, filters);
            if (!sub || !nostr_subscription_fire(sub, &err)) {
                if (err) { free_error(err); }
                if (sub) { nostr_subscription_free(sub); }
                nostr_relay_disconnect(relay);
                nostr_relay_free(relay);
                continue;
            }
            SubItem item = { .relay = relay, .sub = sub, .eosed = FALSE };
            g_ptr_array_add(subs, g_memdup2(&item, sizeof(SubItem)));
        }
        go_context_unref(bg); /* each relay's connection context retains it */

        /* Drain page - nostrc-3gd6: replaced 1ms sleep with go_select_timeout */
        gboolean page_has_new = FALSE;
        gint64 min_created_at = -1;
        GPtrArray *batch = g_ptr_array_new_with_free_func((GDestroyNotify)nostr_event_free);
        /* nostrc-hmp: heap-allocate select cases OUTSIDE the loop. g_newa
         * (alloca) inside a loop accumulates until function return and
         * overflows the thread stack under heavy event traffic. */
        size_t max_cases = subs->len * 2;
        GoSelectCase *cases = g_new0(GoSelectCase, MAX(max_cases, 1));
        for (;;) {
            /* Build select cases for event+eose channels */
            {
                size_t nc = 0;
                for (guint i = 0; i < subs->len; i++) {
                    SubItem *it = (SubItem *)subs->pdata[i];
                    if (!it || !it->sub) continue;
                    GoChannel *ch = nostr_subscription_get_events_channel(it->sub);
                    if (ch) cases[nc++] = (GoSelectCase){.op = GO_SELECT_RECEIVE, .chan = ch, .recv_buf = NULL};
                    if (!it->eosed) {
                        ch = nostr_subscription_get_eose_channel(it->sub);
                        if (ch) cases[nc++] = (GoSelectCase){.op = GO_SELECT_RECEIVE, .chan = ch, .recv_buf = NULL};
                    }
                }
                if (nc > 0) pool_wait_channels(cases, nc, 50);
            }

            /* Drain all channels */
            for (guint i = 0; i < subs->len; i++) {
                SubItem *it = (SubItem *)subs->pdata[i];
                if (!it || !it->sub) continue;
                GoChannel *ch_eose = nostr_subscription_get_eose_channel(it->sub);
                gboolean got_eose = ch_eose && go_channel_try_receive(ch_eose, NULL) == 0;
                void *msg = NULL;
                GoChannel *ch_events = nostr_subscription_get_events_channel(it->sub);
                while (ch_events && go_channel_try_receive(ch_events, &msg) == 0) {
                    if (msg) {
                        NostrEvent *ev = (NostrEvent*)msg;
                        char *eid = nostr_event_get_id(ev);
                        if (eid && *eid && dedup_set_seen(seen, eid)) {
                            nostr_event_free(ev);
                        } else {
                            event_bus_emit_event(ev);
                            page_has_new = TRUE;
                            int64_t ca = nostr_event_get_created_at(ev);
                            if (min_created_at < 0 || (ca > 0 && ca < min_created_at)) {
                                min_created_at = ca;
                            }
                            g_ptr_array_add(batch, ev);
                        }
                        free(eid);
                    }
                    msg = NULL;
                }
                if (got_eose) {
                    it->eosed = TRUE;
                    const char *sid = nostr_subscription_get_id(it->sub);
                    event_bus_emit_eose(sid);
                }
            }

            /* Stop when all EOSE or cancelled */
            gboolean all_eosed = TRUE;
            for (guint i = 0; i < subs->len; i++) {
                SubItem *it = (SubItem *)subs->pdata[i];
                if (it && !it->eosed) { all_eosed = FALSE; break; }
            }
            if (all_eosed || (ctx->cancellable && g_cancellable_is_cancelled(ctx->cancellable))) break;
        }
        g_free(cases);

        /* Emit sorted batch if any (nostrc-bhm) */
        if (batch->len > 0) {
            emit_batch_sorted(ctx->self_obj, batch);
        } else {
            g_ptr_array_unref(batch);
        }

        /* Cleanup subs */
        for (guint i = 0; i < subs->len; i++) {
            SubItem *it = (SubItem*)subs->pdata[i];
            if (!it) continue;
            if (it->sub) { nostr_subscription_close(it->sub, NULL); nostr_subscription_free(it->sub); }
            if (it->relay) { nostr_relay_disconnect(it->relay); nostr_relay_free(it->relay); }
            g_free(it);
        }
        g_ptr_array_unref(subs);
        nostr_filters_free(filters);

        if (!page_has_new) break; /* stop if page had only repeats */
        if (min_created_at > 0) {
            next_until = (NostrTimestamp)min_created_at;
        }

        /* Sleep interval before next page */
        if (ctx->interval_ms > 0) g_usleep((gulong)ctx->interval_ms * 1000);
    }

    dedup_set_free(seen);
    paginate_ctx_free(ctx); /* ctx->task already completed in async setup */
    return NULL;
}

void gnostr_simple_pool_paginate_with_interval_async(GNostrSimplePool *self,
                                                     const char **urls,
                                                     size_t url_count,
                                                     const NostrFilter *filter,
                                                     guint interval_ms,
                                                     GCancellable *cancellable,
                                                     GAsyncReadyCallback cb,
                                                     gpointer user_data) {
    g_return_if_fail(GNOSTR_IS_SIMPLE_POOL(self));
    g_return_if_fail(urls != NULL || url_count == 0);
    g_return_if_fail(filter != NULL);

    PaginateCtx *ctx = g_new0(PaginateCtx, 1);
    ctx->self_obj = g_object_ref(G_OBJECT(self));
    ctx->urls = g_new0(char*, url_count);
    ctx->url_count = url_count;
    for (size_t i = 0; i < url_count; i++) ctx->urls[i] = g_strdup(urls[i]);
    ctx->base_filter = nostr_filter_copy(filter);
    ctx->interval_ms = interval_ms;
    ctx->cancellable = cancellable ? g_object_ref(cancellable) : NULL;
    ctx->task = g_task_new(G_OBJECT(self), cancellable, cb, user_data);

    /* Spawn worker */
    spawn_worker_thread("nostr-paginate", paginate_with_interval_thread, ctx);

    /* Immediate async success */
    g_task_return_boolean(ctx->task, TRUE);
    g_object_unref(ctx->task);
    ctx->task = NULL;
}

gboolean gnostr_simple_pool_paginate_with_interval_finish(GNostrSimplePool *self,
                                                          GAsyncResult *res,
                                                          GError **error) {
    (void)self;
    return g_task_propagate_boolean(G_TASK(res), error);
}

static gpointer subscribe_many_thread(gpointer user_data) {
    SubscribeManyCtx *ctx = (SubscribeManyCtx *)user_data;
    /* For each URL, set up a subscription.
     * CRITICAL: Store url_copy so we don't access relay after it might be freed by main thread.
     * The relay pointer is only valid during the subscription loop; after cancellation,
     * the main thread may remove/free relays via sync_relays(). */
    typedef struct { NostrRelay *relay; NostrSubscription *sub; gchar *url_copy; gboolean eosed; gboolean eose_pending; size_t eose_remaining; guint64 emitted; gint64 start_us; gint64 eose_us; } SubItem;
    GPtrArray *subs = g_ptr_array_new_with_free_func(NULL);

    GNostrSimplePool *gobj_pool = GNOSTR_SIMPLE_POOL(ctx->self_obj);
    
    for (size_t i = 0; i < ctx->url_count; i++) {
        if (ctx->cancellable && g_cancellable_is_cancelled(ctx->cancellable)) break;
        const char *url = ctx->urls[i];
        if (!url || !*url) continue; /* skip empty */
        
        /* CRITICAL: Check if relay already exists in pool - reuse it instead of creating duplicate! */
        NostrRelay *relay = NULL;
        gboolean relay_is_from_pool = FALSE;

        if (gobj_pool && gobj_pool->pool) {
            pthread_mutex_lock(&gobj_pool->pool->pool_mutex);
            for (size_t j = 0; j < gobj_pool->pool->relay_count; j++) {
                if (gobj_pool->pool->relays[j] &&
                    gobj_pool->pool->relays[j]->url &&
                    strcmp(gobj_pool->pool->relays[j]->url, url) == 0) {
                    relay = gobj_pool->pool->relays[j];
                    relay_is_from_pool = TRUE;
                    g_debug("simple_pool: Reusing existing relay %s from pool", url);
                    break;
                }
            }
            pthread_mutex_unlock(&gobj_pool->pool->pool_mutex);
        }

        /* If relay found in pool, ensure it's connected */
        if (relay && relay_is_from_pool && !nostr_relay_is_connected(relay)) {
            g_debug("simple_pool: Relay %s from pool is disconnected, reconnecting...", url);
            Error *err = NULL;
            if (!nostr_relay_connect(relay, &err)) {
                g_debug("simple_pool: reconnect failed for %s: %s", url, (err && err->message) ? err->message : "(no detail)");
                if (err) free_error(err);
                /* Skip this relay but don't remove from pool - it may connect later */
                continue;
            }
            g_debug("simple_pool: Relay %s reconnected successfully", url);
        }

        /* Only create new relay if not found in pool */
        if (!relay) {
            Error *err = NULL;
            relay = nostr_relay_new(NULL, url, &err);
            if (!relay) {
                g_debug("simple_pool: failed to create relay for %s: %s", url, (err && err->message) ? err->message : "(no detail)");
                if (err) free_error(err);
                continue;
            }
            /* Skip signature verification - nostrdb handles this during ingestion */
            relay->assume_valid = true;
            if (!nostr_relay_connect(relay, &err)) {
                g_debug("simple_pool: connect failed for %s: %s", url, (err && err->message) ? err->message : "(no detail)");
                if (err) free_error(err);
                nostr_relay_free(relay);
                continue;
            }
            
            /* Add new relay to pool */
            if (gobj_pool && gobj_pool->pool) {
                nostr_simple_pool_add_relay(gobj_pool->pool, relay);
                relay_is_from_pool = TRUE; /* Now it's in the pool */
                g_debug("simple_pool: Added NEW relay %s to pool (now has %zu relays)", url, gobj_pool->pool->relay_count);
            }
        }
        
        NostrSubscription *sub = nostr_relay_prepare_subscription(relay, NULL, ctx->filters);
        if (!sub) {
            g_debug("simple_pool: prepare_subscription failed for %s", url);
            /* DON'T free relay if it's in the pool! */
            if (!relay_is_from_pool) {
                nostr_relay_disconnect(relay);
                nostr_relay_free(relay);
            }
            continue;
        }
        Error *err = NULL;
        if (!nostr_subscription_fire(sub, &err)) {
            g_debug("simple_pool: subscription_fire failed for %s: %s", url, (err && err->message) ? err->message : "(no detail)");
            if (err) free_error(err);
            nostr_subscription_close(sub, NULL);
            nostr_subscription_free(sub);
            /* DON'T free relay if it's in the pool! */
            if (!relay_is_from_pool) {
                nostr_relay_disconnect(relay);
                nostr_relay_free(relay);
            }
            continue;
        }
        SubItem item = { .relay = relay, .sub = sub, .url_copy = g_strdup(url), .eosed = FALSE, .emitted = 0, .start_us = g_get_monotonic_time(), .eose_us = -1 };
        g_ptr_array_add(subs, g_memdup2(&item, sizeof(SubItem)));
    }

    /* Streaming loop with batch processing (nostrc-bhm) */
    DedupSet *dedup = dedup_set_new(65536);
    gboolean bootstrap_emitted = FALSE;
    guint max_batch_size = get_batch_size();

    /* nostrc-hmp: heap-allocate select cases OUTSIDE the loop. g_newa
     * (alloca) inside this long-lived streaming loop accumulated stack
     * every iteration until the pump thread overflowed its guard page. */
    size_t stream_max_cases = subs->len * 2;
    GoSelectCase *stream_cases = g_new0(GoSelectCase, MAX(stream_max_cases, 1));
    /* nostrc-3gd6: Replaced 5ms adaptive sleep with go_select_timeout.
     * Blocks until any subscription channel is ready, then drains. */
    while (!(ctx->cancellable && g_cancellable_is_cancelled(ctx->cancellable))) {
        /* Block until any event channel is ready (50ms timeout for cancellation checks) */
        {
            GoSelectCase *cases = stream_cases;
            size_t nc = 0;
            for (guint i = 0; i < subs->len; i++) {
                SubItem *it = (SubItem *)subs->pdata[i];
                if (!it || !it->sub) continue;
                GoChannel *ch = nostr_subscription_get_events_channel(it->sub);
                if (ch) cases[nc++] = (GoSelectCase){.op = GO_SELECT_RECEIVE, .chan = ch, .recv_buf = NULL};
                if (!it->eosed) {
                    ch = nostr_subscription_get_eose_channel(it->sub);
                    if (ch) cases[nc++] = (GoSelectCase){.op = GO_SELECT_RECEIVE, .chan = ch, .recv_buf = NULL};
                }
            }
            if (nc > 0) pool_wait_channels(cases, nc, 50);
        }

        GPtrArray *batch = g_ptr_array_new_with_free_func((GDestroyNotify)nostr_event_free);

        /* Drain all subscriptions non-blocking, up to max_batch_size events */
        for (guint i = 0; i < subs->len && batch->len < max_batch_size; i++) {
            SubItem *it = (SubItem *)subs->pdata[i];
            if (!it || !it->sub) continue;
            GoChannel *ch_events = nostr_subscription_get_events_channel(it->sub);
            GoChannel *ch_eose = nostr_subscription_get_eose_channel(it->sub);
            if (!it->eosed && !it->eose_pending && ch_eose &&
                go_channel_try_receive(ch_eose, NULL) == 0) {
                it->eose_pending = TRUE;
                it->eose_remaining = go_channel_get_depth(ch_events);
            }
            void *msg = NULL;

            while (batch->len < max_batch_size &&
                   !(it->eose_pending && it->eose_remaining == 0) &&
                   ch_events && go_channel_try_receive(ch_events, &msg) == 0) {
                if (it->eose_pending) it->eose_remaining--;
                if (msg) {
                    NostrEvent *ev = (NostrEvent*)msg;
                    char *eid = nostr_event_get_id(ev);
                    if (eid && *eid && dedup_set_seen(dedup, eid)) {
                        nostr_event_free(ev);
                    } else {
                        event_bus_emit_event(ev);
                        g_ptr_array_add(batch, ev);
                        it->emitted++;
                    }
                    free(eid);
                }
                msg = NULL;
            }

            /* Drain EOSE signals */
            if (it->eose_pending && it->eose_remaining == 0) {
                it->eose_pending = FALSE;
                it->eosed = TRUE;
                if (it->eose_us < 0 && it->start_us > 0) {
                    it->eose_us = g_get_monotonic_time() - it->start_us;
                }
                const char *sid = nostr_subscription_get_id(it->sub);
                g_message("[EOSE] relay=%s sid=%s latency=%.1fms",
                          it->url_copy ? it->url_copy : "<unknown>", sid ? sid : "null",
                          it->eose_us >= 0 ? it->eose_us / 1000.0 : -1.0);
                event_bus_emit_eose(sid);
            }
        }

        /* Emit sorted batch to main thread */
        if (batch->len > 0) {
            emit_batch_sorted(ctx->self_obj, batch);
        } else {
            g_ptr_array_unref(batch);
        }
        /* Mark bootstrap complete when all relays have sent EOSE (log only once) */
        if (!bootstrap_emitted && subs->len > 0) {
            gboolean all_eosed = TRUE;
            for (guint i = 0; i < subs->len; i++) {
                SubItem *it = (SubItem *)subs->pdata[i];
                if (it && !it->eosed) { all_eosed = FALSE; break; }
            }
            if (all_eosed) {
                bootstrap_emitted = TRUE;
                g_debug("simple_pool: bootstrap complete (EOSE from all relays)");
            }
        }
    }
    g_free(stream_cases);

    /* Print per-subscription stats - use url_copy since relay may be freed by main thread */
    for (guint i = 0; i < subs->len; i++) {
        SubItem *it = (SubItem*)subs->pdata[i];
        if (!it || !it->sub) continue;
        unsigned long long enq = nostr_subscription_events_enqueued(it->sub);
        unsigned long long drop = nostr_subscription_events_dropped(it->sub);
        double eose_ms = (it->eose_us >= 0) ? (it->eose_us / 1000.0) : -1.0;
        g_debug("simple_pool: stats url=%s enqueued=%llu emitted=%" G_GUINT64_FORMAT " dropped=%llu eose_ms=%.3f",
                it->url_copy ? it->url_copy : "<null>", enq, it->emitted, drop, eose_ms);
    }

    /* Cleanup - use url_copy for logging since relay may be freed by main thread */
    dedup_set_free(dedup);
    for (guint i = 0; i < subs->len; i++) {
        SubItem *it = (SubItem*)subs->pdata[i];
        if (it) {
            if (it->sub) {
                const char *sid = nostr_subscription_get_id(it->sub);
                g_message("[SUB_CLOSE] relay=%s sid=%s", it->url_copy ? it->url_copy : "<unknown>", sid ? sid : "null");
                nostr_subscription_close(it->sub, NULL);
                nostr_subscription_unsubscribe(it->sub);  /* Signal lifecycle thread to exit */
                nostr_subscription_free(it->sub);
            }
            /* DON'T free relay - it's from the pool and shared */
            g_free(it->url_copy);  /* Free our owned copy of the URL */
            g_free(it);
        }
    }
    g_ptr_array_unref(subs);
    free_urls(ctx->urls, ctx->url_count);
    if (ctx->filters) {
        /* Free thread-owned filters after all subscriptions are cleaned up */
        nostr_filters_free(ctx->filters);
        ctx->filters = NULL;
    }
    if (ctx->cancellable) {
        g_object_unref(ctx->cancellable);
        ctx->cancellable = NULL;
    }
    g_object_unref(ctx->self_obj);
    g_free(ctx);
    g_debug("simple_pool: subscribe_many_thread exiting (cleanup complete)");
    return NULL;
}

void gnostr_simple_pool_subscribe_many_async(GNostrSimplePool *self,
                                             const char **urls,
                                             size_t url_count,
                                             NostrFilters *filters,
                                             GCancellable *cancellable,
                                             GAsyncReadyCallback cb,
                                             gpointer user_data) {
    /* Start background streaming thread */
    SubscribeManyCtx *ctx = g_new0(SubscribeManyCtx, 1);
    ctx->self_obj = G_OBJECT(g_object_ref(self));
    /* Deep copy URLs for thread lifetime */
    ctx->urls = dup_urls(urls, url_count);
    ctx->url_count = url_count;
    /* Deep-copy filters to decouple from caller lifetime */
    if (filters) {
        NostrFilters *copy = nostr_filters_new();
        if (filters->count > 0 && filters->filters) {
            for (size_t i = 0; i < filters->count; i++) {
                NostrFilter *fc = nostr_filter_copy(&filters->filters[i]);
                if (fc) {
                    /* moves contents; free the zeroed shell */
                    nostr_filters_add(copy, fc);
                    nostr_filter_free(fc);
                }
            }
        }
        ctx->filters = copy;
    } else {
        ctx->filters = NULL;
    }
    ctx->cancellable = cancellable ? g_object_ref(cancellable) : NULL;
    spawn_worker_thread("nostr-subscribe-many", subscribe_many_thread, ctx);

    /* Immediate success for async setup */
    GTask *task = g_task_new(G_OBJECT(self), cancellable, cb, user_data);
    g_task_return_boolean(task, TRUE);
    g_object_unref(task);
}

gboolean gnostr_simple_pool_subscribe_many_finish(GNostrSimplePool *self,
                                                  GAsyncResult *res,
                                                  GError **error) {
    (void)self;
    return g_task_propagate_boolean(G_TASK(res), error);
}

typedef struct {
    GObject *self_obj;  /* GNostrSimplePool* as GObject */
    char **urls;        /* owned deep copy */
    size_t url_count;
    NostrFilter *filter; /* owned copy of filter */
    GCancellable *cancellable;  /* borrowed */
    GTask *task;        /* owned ref to GTask for async completion */
    GPtrArray *results; /* collected results */
    gboolean stream_events; /* If TRUE, emit events via "events" signal as they arrive */
} QuerySingleCtx;

/* Helper to free query context */
static void query_single_ctx_free(QuerySingleCtx *ctx) {
    if (!ctx) return;
    if (ctx->urls) {
        for (size_t i = 0; i < ctx->url_count; i++) {
            g_free(ctx->urls[i]);
        }
        g_free(ctx->urls);
    }
    if (ctx->filter) {
        nostr_filter_free(ctx->filter);
    }
    if (ctx->task) g_object_unref(ctx->task);
    if (ctx->results) g_ptr_array_unref(ctx->results);
    if (ctx->cancellable) g_object_unref(ctx->cancellable);
    if (ctx->self_obj) g_object_unref(ctx->self_obj);
    g_free(ctx);
}

static gboolean query_single_complete_ok(gpointer data) {
    GTask *task = G_TASK(data);
    g_task_return_boolean(task, TRUE);
    return G_SOURCE_REMOVE;
}

static gpointer query_single_thread(gpointer user_data) {
    QuerySingleCtx *ctx = (QuerySingleCtx *)user_data;
    GNostrSimplePool *gobj_pool = GNOSTR_SIMPLE_POOL(ctx->self_obj);

    g_debug("query_single_thread: starting, will query %zu relays", ctx->url_count);

    // Create results array
    ctx->results = g_ptr_array_new_with_free_func(g_free);

    // Track relays we created (not from pool) for cleanup
    GPtrArray *created_relays = g_ptr_array_new();

    // Query each relay sequentially (with short timeout per relay)
    for (size_t i = 0; i < ctx->url_count; i++) {
        if (ctx->cancellable && g_cancellable_is_cancelled(ctx->cancellable)) {
            break;
        }

        const char *url = ctx->urls[i];
        if (!url || !*url) continue;

        // REUSE existing relay from pool if available (like subscribe_many_thread)
        NostrRelay *relay = NULL;
        gboolean relay_from_pool = FALSE;

        if (gobj_pool && gobj_pool->pool) {
            pthread_mutex_lock(&gobj_pool->pool->pool_mutex);
            for (size_t j = 0; j < gobj_pool->pool->relay_count; j++) {
                if (gobj_pool->pool->relays[j] &&
                    gobj_pool->pool->relays[j]->url &&
                    strcmp(gobj_pool->pool->relays[j]->url, url) == 0) {
                    relay = gobj_pool->pool->relays[j];
                    relay_from_pool = TRUE;
                    g_debug("query_single: Reusing existing relay %s from pool", url);
                    break;
                }
            }
            pthread_mutex_unlock(&gobj_pool->pool->pool_mutex);
        }

        // Only create new relay if not found in pool
        if (!relay) {
            Error *err = NULL;
            GoContext *gctx = go_context_background();
            g_debug("query_single: relay %zu/%zu creating new connection to %s",
                    i + 1, ctx->url_count, url);
            relay = nostr_relay_new(gctx, url, &err);
            go_context_unref(gctx); /* the relay's connection context retains it */
            if (!relay) {
                g_debug("query_single: Failed to create relay for %s: %s", url,
                         err ? err->message : "unknown error");
                if (err) { free_error(err); err = NULL; }
                continue;
            }
            /* Skip signature verification - nostrdb handles this during ingestion */
            relay->assume_valid = true;

            // Connect to the relay with logging
            g_debug("query_single: relay %zu/%zu connecting to %s...",
                    i + 1, ctx->url_count, url);
            if (!nostr_relay_connect(relay, &err)) {
                g_debug("query_single: Failed to connect to %s: %s", url,
                         err ? err->message : "unknown error");
                if (err) { free_error(err); err = NULL; }
                nostr_relay_free(relay);
                continue;
            }
            g_debug("query_single: relay %zu/%zu connected to %s",
                    i + 1, ctx->url_count, url);

            // DO NOT add hint relays to pool - they should be temporary connections
            // that are cleaned up after the query completes. Adding them to the pool
            // causes relay connection accumulation as users scroll through notes with
            // different relay hints. Only configured relays should stay in the pool.
            g_ptr_array_add(created_relays, relay);
        }

        // Check if relay is connected
        if (!nostr_relay_is_connected(relay)) {
            g_debug("query_single: Relay %s is not connected, skipping", url);
            continue;
        }

        // Create a subscription with the filter
        NostrFilters *filters = nostr_filters_new();
        NostrFilter *fcopy = nostr_filter_copy(ctx->filter);
        nostr_filters_add(filters, fcopy); /* moves contents; free the zeroed shell */
        nostr_filter_free(fcopy);
        NostrSubscription *sub = nostr_relay_prepare_subscription(relay, NULL, filters);

        if (!sub) {
            g_debug("query_single: Failed to prepare subscription for %s", url);
            nostr_filters_free(filters);
            continue;
        }

        // Fire the subscription
        Error *err = NULL;
        const char *sid = nostr_subscription_get_id(sub);

        /* hq-3xato: Add debug logging for thread subscription EOSE tracking */
        gboolean debug_eose = (g_getenv("NOSTR_DEBUG_EOSE") != NULL);
        if (debug_eose) {
            g_message("[QUERY_SINGLE] Firing subscription sid=%s to relay %s",
                      sid ? sid : "null", url);
        }

        if (!nostr_subscription_fire(sub, &err)) {
            g_debug("query_single: Failed to fire subscription to %s: %s", url,
                     err ? err->message : "unknown error");
            if (err) { free_error(err); err = NULL; }
            nostr_subscription_close(sub, NULL);
            nostr_subscription_free(sub);
            nostr_filters_free(filters); /* borrowed by the subscription */
            continue;
        }

        if (debug_eose) {
            g_message("[QUERY_SINGLE] Subscription sid=%s fired successfully, waiting for events/EOSE",
                      sid ? sid : "null");
        }

        /* Wait for events until EOSE or connection drops
         * We exit when:
         * 1. EOSE received (normal completion)
         * 2. Subscription closed by relay (CLOSED message)
         * 3. Connection dropped (websocket closed/failed)
         * 4. Cancellation requested
         * 5. Safety timeout reached (10s per relay) */
        /* nostrc-3gd6: Replaced try_receive + 10ms sleep loop with go_select_timeout.
         * Blocks until any channel (events/eose/closed) is ready or 100ms timeout,
         * then drains all available data. Reduces latency from ~10ms to ~1ms. */
        bool done = false;
        guint events_received = 0;
        GoChannel *ch_events = nostr_subscription_get_events_channel(sub);
        GoChannel *ch_eose = nostr_subscription_get_eose_channel(sub);
        GoChannel *ch_closed = nostr_subscription_get_closed_channel(sub);

        /* Event-driven query - no arbitrary timeout. Relays signal completion via EOSE/CLOSED.
         * Nostr is pub/sub, not REST. */

        while (!done) {
            /* Check cancellation */
            if (ctx->cancellable && g_cancellable_is_cancelled(ctx->cancellable)) {
                g_debug("query_single: cancelled for %s", url);
                break;
            }

            /* Check connection state - if relay disconnected, stop waiting */
            if (!nostr_relay_is_connected(relay)) {
                g_debug("query_single: connection dropped for %s after %u events", url, events_received);
                break;
            }

            /* Block until any channel is ready (100ms timeout for periodic checks) */
            {
                GoSelectCase cases[3];
                size_t nc = 0;
                if (ch_events) { cases[nc++] = (GoSelectCase){.op = GO_SELECT_RECEIVE, .chan = ch_events, .recv_buf = NULL}; }
                if (ch_eose) { cases[nc++] = (GoSelectCase){.op = GO_SELECT_RECEIVE, .chan = ch_eose, .recv_buf = NULL}; }
                if (ch_closed) { cases[nc++] = (GoSelectCase){.op = GO_SELECT_RECEIVE, .chan = ch_closed, .recv_buf = NULL}; }
                if (nc > 0) pool_wait_channels(cases, nc, 100);
            }

            bool got_eose = ch_eose && go_channel_try_receive(ch_eose, NULL) == 0;
            /* Drain all available events after observing the boundary. */
            NostrEvent *evt = NULL;
            GPtrArray *batch = ctx->stream_events ?
                g_ptr_array_new_with_free_func((GDestroyNotify)nostr_event_free) : NULL;

            while (ch_events && go_channel_try_receive(ch_events, (void**)&evt) == 0) {
                events_received++;
                /* nostrc-7typ: Emit to EventBus */
                event_bus_emit_event(evt);
                if (ctx->stream_events && batch) {
                    g_ptr_array_add(batch, evt);
                } else {
                    char *json = nostr_event_serialize(evt);
                    if (json) {
                        g_ptr_array_add(ctx->results, json);
                    }
                    nostr_event_free(evt);
                }
                evt = NULL;
            }

            /* Emit batch via "events" signal if streaming and we have events */
            if (ctx->stream_events && batch && batch->len > 0) {
                emit_batch_sorted(ctx->self_obj, batch);
                batch = NULL;
            } else if (batch) {
                g_ptr_array_unref(batch);
            }

            /* Check for EOSE (normal completion) */
            if (got_eose) {
                g_debug("query_single: EOSE from %s with %u events", url, events_received);
                event_bus_emit_eose(sid);
                done = true;
                break;
            }

            /* Check for CLOSED (relay closed subscription) */
            if (ch_closed && go_channel_try_receive(ch_closed, NULL) == 0) {
                g_debug("query_single: subscription closed by %s after %u events", url, events_received);
                event_bus_emit_closed(url, sid, NULL);
                break;
            }
        }

        // Cleanup subscription (but NOT relay if from pool)
        // Must unsubscribe first to cancel context and allow lifecycle worker to exit
        nostr_subscription_unsubscribe(sub);
        nostr_subscription_close(sub, NULL);
        nostr_subscription_free(sub);
        nostr_filters_free(filters); /* borrowed by the subscription */

        g_message("query_single: relay %zu/%zu done (%s), got %u events, total: %u",
                  i + 1, ctx->url_count, url, events_received, ctx->results->len);

        /* NOTE: We intentionally do NOT break early here even if we got results.
         * For thread fetching, different relays may have different events
         * (e.g., the root event might only be on one relay, replies on another).
         * We query ALL relays and deduplicate later. The thread view handles
         * deduplication via events_by_id hash table. */
    }

    // Cleanup only relays we created that weren't added to pool
    for (guint i = 0; i < created_relays->len; i++) {
        NostrRelay *r = (NostrRelay*)created_relays->pdata[i];
        if (r) {
            nostr_relay_disconnect(r);
            nostr_relay_free(r);
        }
    }
    g_ptr_array_free(created_relays, TRUE);

    // Schedule completion on the main thread; task owns ctx via task_data
    GTask *task = g_steal_pointer(&ctx->task);
    g_main_context_invoke_full(NULL, G_PRIORITY_DEFAULT, query_single_complete_ok,
                               task, (GDestroyNotify)g_object_unref);

    return NULL;
}

void gnostr_simple_pool_query_single_async(GNostrSimplePool *self,
                                          const char **urls,
                                          size_t url_count,
                                          const NostrFilter *filter,
                                          GCancellable *cancellable,
                                          GAsyncReadyCallback callback,
                                          gpointer user_data) {
    g_return_if_fail(GNOSTR_IS_SIMPLE_POOL(self));
    g_return_if_fail(urls != NULL || url_count == 0);
    g_return_if_fail(filter != NULL);

    /* nostrc-ozlp: Route through query batcher when batching is enabled.
     * The batcher combines multiple queries to the same relay into a single
     * subscription with OR'd filters, reducing subscription overhead. */
    if (self->batching_enabled && self->batcher && url_count > 0) {
        for (size_t i = 0; i < url_count; i++) {
            if (urls[i] && *urls[i]) {
                nostr_query_batcher_submit(self->batcher, urls[i], filter,
                                           cancellable, callback, user_data);
            }
        }
        return;
    }

    // Create and populate context
    QuerySingleCtx *ctx = g_new0(QuerySingleCtx, 1);
    ctx->self_obj = g_object_ref(G_OBJECT(self));
    ctx->urls = g_new0(char *, url_count);
    ctx->url_count = url_count;
    ctx->filter = nostr_filter_copy(filter);
    ctx->cancellable = cancellable ? g_object_ref(cancellable) : NULL;
    ctx->task = g_task_new(G_OBJECT(self), cancellable, callback, user_data);
    g_task_set_task_data(ctx->task, ctx, (GDestroyNotify)query_single_ctx_free);

    // Deep copy URLs
    for (size_t i = 0; i < url_count; i++) {
        ctx->urls[i] = g_strdup(urls[i]);
    }

    // Start worker thread
    spawn_worker_thread("nostr-query-single", query_single_thread, g_steal_pointer(&ctx));
}

/**
 * gnostr_simple_pool_query_single_streaming_async:
 * @self: a #GNostrSimplePool
 * @urls: array of relay URLs to query
 * @url_count: number of URLs
 * @filter: the filter to apply
 * @cancellable: (nullable): optional #GCancellable
 * @callback: callback when complete
 * @user_data: user data for callback
 *
 * Like query_single_async but emits events via the "events" signal as they
 * arrive, enabling streaming updates. The callback is invoked when all
 * relays have been queried (after EOSE from each).
 *
 * Key differences from subscribe_many_async:
 * - One-shot query, not persistent subscription
 * - Does NOT add relays to the pool (temporary connections)
 * - Automatically cleans up relay connections after completion
 * - Better for discovery/search where you don't need persistent connections
 *
 * Connect to the "events" signal before calling this to receive batches
 * of NostrEvent* as they arrive from each relay.
 */
void gnostr_simple_pool_query_single_streaming_async(GNostrSimplePool *self,
                                                      const char **urls,
                                                      size_t url_count,
                                                      const NostrFilter *filter,
                                                      GCancellable *cancellable,
                                                      GAsyncReadyCallback callback,
                                                      gpointer user_data) {
    g_return_if_fail(GNOSTR_IS_SIMPLE_POOL(self));
    g_return_if_fail(urls != NULL || url_count == 0);
    g_return_if_fail(filter != NULL);

    // Create and populate context
    QuerySingleCtx *ctx = g_new0(QuerySingleCtx, 1);
    ctx->self_obj = g_object_ref(G_OBJECT(self));
    ctx->urls = g_new0(char *, url_count);
    ctx->url_count = url_count;
    ctx->filter = nostr_filter_copy(filter);
    ctx->cancellable = cancellable ? g_object_ref(cancellable) : NULL;
    ctx->task = g_task_new(G_OBJECT(self), cancellable, callback, user_data);
    ctx->stream_events = TRUE;  /* Enable streaming via "events" signal */
    g_task_set_task_data(ctx->task, ctx, (GDestroyNotify)query_single_ctx_free);

    // Deep copy URLs
    for (size_t i = 0; i < url_count; i++) {
        ctx->urls[i] = g_strdup(urls[i]);
    }

    // Start worker thread
    spawn_worker_thread("nostr-query-streaming", query_single_thread, g_steal_pointer(&ctx));
}

GPtrArray *gnostr_simple_pool_query_single_finish(GNostrSimplePool *self,
                                                 GAsyncResult *res,
                                                 GError **error) {
    g_return_val_if_fail(GNOSTR_IS_SIMPLE_POOL(self), NULL);
    g_return_val_if_fail(g_task_is_valid(res, self), NULL);

    // Get the task data
    gpointer data = g_task_get_task_data(G_TASK(res));
    if (!data) {
        g_set_error_literal(error, NOSTR_ERROR, NOSTR_ERROR_INVALID_STATE,
                          "Invalid task data in query_single_finish");
        return NULL;
    }
    QuerySingleCtx *ctx = data;

    // Propagate any error from the task
    if (g_task_propagate_boolean(G_TASK(res), error)) {
        // On success, return the results (transfer full ownership to caller)
        return g_steal_pointer(&ctx->results);
    } else {
        // On failure, ensure we have an error set
        if (error && *error == NULL) {
            g_set_error_literal(error, NOSTR_ERROR, NOSTR_ERROR_RELAY_ERROR,
                              "Failed to complete query_single operation");
        }
        return NULL;
    }
}

/* ================= NIP-45 COUNT query (nostrc-x8z3.2) ================= */

typedef struct {
    GObject *self_obj;
    char **urls;
    size_t url_count;
    NostrFilter *filter;  /* owned copy */
    GCancellable *cancellable;
    GTask *task;
    gint64 result_count;  /* -1 on error */
} CountCtx;

static void count_ctx_free(CountCtx *ctx) {
    if (!ctx) return;
    if (ctx->self_obj) g_object_unref(ctx->self_obj);
    if (ctx->urls) {
        for (size_t i = 0; i < ctx->url_count; i++) g_free(ctx->urls[i]);
        g_free(ctx->urls);
    }
    if (ctx->filter) nostr_filter_free(ctx->filter);
    if (ctx->cancellable) g_object_unref(ctx->cancellable);
    g_free(ctx);
}

static void *count_thread_func(void *arg) {
    CountCtx *ctx = (CountCtx *)arg;
    GNostrSimplePool *gobj_pool = GNOSTR_SIMPLE_POOL(ctx->self_obj);
    NostrSimplePool *pool = gobj_pool->pool;

    g_debug("[COUNT] Starting count query on %zu relays", ctx->url_count);

    /* Ensure relays are connected */
    for (size_t i = 0; i < ctx->url_count; i++) {
        const char *url = ctx->urls[i];
        if (!url || !*url) continue;
        nostr_simple_pool_ensure_relay(pool, url);
    }

    /* Try to get count from each relay, return first successful result */
    gint64 count = -1;
    for (size_t i = 0; i < ctx->url_count && count < 0; i++) {
        const char *url = ctx->urls[i];
        if (!url || !*url) continue;

        /* Find the relay in the pool - MUST hold mutex during relay array access
         * to prevent heap-use-after-free when ensure_relay reallocs the array */
        NostrRelay *relay = NULL;
        pthread_mutex_lock(&pool->pool_mutex);
        for (size_t j = 0; j < pool->relay_count; j++) {
            if (pool->relays[j] && g_strcmp0(pool->relays[j]->url, url) == 0) {
                relay = pool->relays[j];
                break;
            }
        }
        pthread_mutex_unlock(&pool->pool_mutex);

        if (!relay) {
            g_debug("[COUNT] Relay %s not found in pool, skipping", url);
            continue;
        }

        /* Check if relay supports NIP-45 (via NIP-11 info) */
        /* For now, try the count and handle errors gracefully */

        /* Create a cancellable context for the count query */
        GoContext *root_ctx = go_context_background();
        CancelContextResult cancel_ctx = go_context_with_cancel(root_ctx);
        go_context_unref(root_ctx); /* the child retains its parent */
        GoContext *query_ctx = cancel_ctx.context;
        if (!query_ctx) {
            g_debug("[COUNT] Failed to create context");
            continue;
        }

        Error *err = NULL;
        gint64 relay_count = nostr_relay_count(relay, query_ctx, ctx->filter, &err);

        cancel_ctx.cancel(query_ctx);
        go_context_unref(query_ctx);

        if (err) {
            g_debug("[COUNT] Relay %s count error: %s", url, err->message);
            free(err);  /* Error is allocated with malloc */
            continue;
        }

        if (relay_count >= 0) {
            count = relay_count;
            g_debug("[COUNT] Got count=%lld from relay %s", (long long)count, url);
        }
    }

    ctx->result_count = count;

    /* Complete the task on the main thread */
    g_task_return_boolean(ctx->task, count >= 0);
    g_object_unref(ctx->task);
    count_ctx_free(ctx);

    return NULL;
}

void gnostr_simple_pool_count_async(GNostrSimplePool *self,
                                    const char **urls,
                                    size_t url_count,
                                    const NostrFilter *filter,
                                    GCancellable *cancellable,
                                    GAsyncReadyCallback callback,
                                    gpointer user_data) {
    g_return_if_fail(GNOSTR_IS_SIMPLE_POOL(self));
    g_return_if_fail(urls != NULL || url_count == 0);
    g_return_if_fail(filter != NULL);

    CountCtx *ctx = g_new0(CountCtx, 1);
    ctx->self_obj = g_object_ref(G_OBJECT(self));
    ctx->urls = g_new0(char *, url_count);
    ctx->url_count = url_count;
    for (size_t i = 0; i < url_count; i++) {
        ctx->urls[i] = g_strdup(urls[i]);
    }
    ctx->filter = nostr_filter_copy(filter);
    ctx->cancellable = cancellable ? g_object_ref(cancellable) : NULL;
    ctx->result_count = -1;

    ctx->task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_task_data(ctx->task, ctx, NULL);  /* ctx freed in thread */

    /* Run count in a thread */
    spawn_worker_thread("count-query", count_thread_func, ctx);
}

gint64 gnostr_simple_pool_count_finish(GNostrSimplePool *self,
                                       GAsyncResult *res,
                                       GError **error) {
    g_return_val_if_fail(GNOSTR_IS_SIMPLE_POOL(self), -1);
    g_return_val_if_fail(g_task_is_valid(res, self), -1);

    gpointer data = g_task_get_task_data(G_TASK(res));
    if (!data) {
        g_set_error_literal(error, NOSTR_ERROR, NOSTR_ERROR_INVALID_STATE,
                            "Invalid task data in count_finish");
        return -1;
    }
    CountCtx *ctx = data;

    if (g_task_propagate_boolean(G_TASK(res), error)) {
        return ctx->result_count;
    } else {
        if (error && *error == NULL) {
            g_set_error_literal(error, NOSTR_ERROR, NOSTR_ERROR_RELAY_ERROR,
                                "Failed to complete count operation");
        }
        return -1;
    }
}

/* ================= Batch fetch profiles by authors (kind 0) ================= */
typedef struct {
    GObject *self_obj;      /* GNostrSimplePool* as GObject */
    char **urls;            /* deep copy */
    size_t url_count;
    char **authors;         /* deep copy */
    size_t author_count;
    int limit;              /* optional per-relay limit */
    GCancellable *cancellable; /* optional */
    GTask *task;            /* async completion */
    GPtrArray *results;     /* char* JSON strings */
    
    /* Goroutine-specific fields (only used by goroutine implementation) */
    void *wg;               /* GoWaitGroup* - opaque pointer */
    GPtrArray *subs;        /* SubItem* array */
    void *dedup;            /* DedupSet* - opaque pointer */
    void *results_mutex;    /* GMutex* - opaque pointer */
} FetchProfilesCtx;

/* Made non-static so goroutine implementation can call it */
void fetch_profiles_ctx_free_full(FetchProfilesCtx *ctx) {
    if (!ctx) return;
    if (ctx->urls) { for (size_t i = 0; i < ctx->url_count; i++) g_free(ctx->urls[i]); g_free(ctx->urls); }
    if (ctx->authors) { for (size_t i = 0; i < ctx->author_count; i++) g_free(ctx->authors[i]); g_free(ctx->authors); }
    if (ctx->results) g_ptr_array_unref(ctx->results);
    if (ctx->task) g_object_unref(ctx->task);
    if (ctx->cancellable) g_object_unref(ctx->cancellable);
    if (ctx->self_obj) g_object_unref(ctx->self_obj);
    g_free(ctx);
}

static gboolean fetch_profiles_complete_ok(gpointer data) {
    GTask *task = G_TASK(data);
    g_task_return_boolean(task, TRUE);
    return G_SOURCE_REMOVE;
}

/* NEW ASYNC ARCHITECTURE: No blocking threads, use goroutines + GLib idle callbacks */

typedef struct {
    NostrRelay *relay;
    NostrSubscription *sub;
    GoChannel *raw;        /* Used by async implementation */
    char *relay_url;       /* Used by goroutine implementation for logging */
    gboolean eosed;
} SubItem;

typedef struct {
    FetchProfilesCtx *ctx;
    GPtrArray *subs;  /* SubItem* */
    DedupSet *dedup;
    GHashTable *authors_needed;
    GoContext *bg;
    NostrFilters *filters;
    guint64 t_start;
    guint64 t_last_activity;
    guint loop_iterations;
    gboolean done_all_authors;
    guint idle_source_id;
    gboolean cleanup_started;
} FetchProfilesState;

/* Forward declaration for goroutine implementation */
extern void fetch_profiles_goroutine_start(FetchProfilesCtx *ctx);

static void fetch_profiles_state_free(FetchProfilesState *state) {
    if (!state) return;
    
    g_debug("PROFILE_FETCH: Freeing state (subs=%u)", state->subs ? state->subs->len : 0);
    
    if (state->idle_source_id) {
        g_source_remove(state->idle_source_id);
        state->idle_source_id = 0;
    }
    
    /* Cleanup subscriptions asynchronously */
    if (state->subs && !state->cleanup_started) {
        state->cleanup_started = TRUE;
        const uint64_t CLEANUP_TIMEOUT_MS = 500;
        GPtrArray *cleanup_handles = g_ptr_array_new();
        
        for (guint i = 0; i < state->subs->len; i++) {
            SubItem *it = (SubItem*)state->subs->pdata[i];
            if (!it || !it->sub) {
                if (it) g_free(it);
                continue;
            }
            
            AsyncCleanupHandle *handle = nostr_subscription_free_async(it->sub, CLEANUP_TIMEOUT_MS);
            if (handle) {
                g_ptr_array_add(cleanup_handles, handle);
            }
            g_free(it);
        }
        
        /* Wait for cleanups - this is OK because we're in cleanup phase */
        guint timeout_count = 0;
        for (guint i = 0; i < cleanup_handles->len; i++) {
            AsyncCleanupHandle *handle = (AsyncCleanupHandle*)cleanup_handles->pdata[i];
            if (!handle) continue;
            
            if (!nostr_subscription_cleanup_wait(handle, CLEANUP_TIMEOUT_MS + 500)) {
                timeout_count++;
            }
            nostr_subscription_cleanup_abandon(handle);
        }
        
        if (timeout_count > 0) {
            g_debug("PROFILE_FETCH: cleanup leaked %u subscription(s)", timeout_count);
        }
        
        g_ptr_array_free(cleanup_handles, TRUE);
    }
    
    if (state->subs) g_ptr_array_free(state->subs, TRUE);
    if (state->dedup) dedup_set_free(state->dedup);
    if (state->authors_needed) g_hash_table_unref(state->authors_needed);
    if (state->filters) nostr_filters_free(state->filters);
    
    /* No cleanup needed - goroutines are lightweight */
    
    g_free(state);
}

/* ========================================================================
 * GOROUTINE-BASED PROFILE FETCHING
 * Consolidated from nostr_simple_pool_goroutine.c
 * Note: DedupSet helpers already defined above, reusing them here
 * ======================================================================== */

/* Cleanup timeout */
#define CLEANUP_TIMEOUT_MS 500

/* Note: SubItem and FetchProfilesCtx are already defined above at file scope */

/* Context for subscription goroutine */
typedef struct {
    SubItem *item;
    GoWaitGroup *wg;
} SubGoroutineCtx;

/* Forward declarations */
static gboolean fetch_profiles_complete_ok(gpointer data);

/* Goroutine function to fire a single subscription */
static void *subscription_goroutine(void *arg) {
    SubGoroutineCtx *ctx = (SubGoroutineCtx*)arg;
    if (!ctx || !ctx->item || !ctx->item->sub) {
        if (ctx && ctx->wg) go_wait_group_done(ctx->wg);
        g_free(ctx);
        return NULL;
    }
    
    SubItem *item = ctx->item;
    g_debug("[GOROUTINE] Starting subscription for relay %s (sub=%p)", item->relay_url, (void*)item->sub);
    
    /* Verify subscription has channels */
    GoChannel *ch_events = nostr_subscription_get_events_channel(item->sub);
    GoChannel *ch_eose = nostr_subscription_get_eose_channel(item->sub);
    g_debug("[GOROUTINE] Subscription channels: events=%p eose=%p", (void*)ch_events, (void*)ch_eose);
    
    /* Fire subscription - this may block, but we're in a goroutine so it's OK */
    Error *err = NULL;
    bool fire_result = nostr_subscription_fire(item->sub, &err);
    if (!fire_result) {
        g_critical("[GOROUTINE] subscription_fire FAILED for %s: %s",
                  item->relay_url, err ? err->message : "unknown");
        if (err) free_error(err);
        /* nostrc-d6j: Mark subscription as failed so polling loop doesn't wait for EOSE.
         * If fire fails, REQ was never sent so EOSE will never arrive. Setting sub=NULL
         * causes fired_count to exclude this subscription, preventing spurious timeouts.
         * Follow standard cleanup order: close, unsubscribe, wait, free. */
        nostr_subscription_close(item->sub, NULL);
        nostr_subscription_unsubscribe(item->sub);
        nostr_subscription_wait(item->sub);
        nostr_subscription_free(item->sub);
        item->sub = NULL;
    } else {
        g_debug("[GOROUTINE] Subscription fired successfully for %s", item->relay_url);
    }
    
    /* Signal completion */
    go_wait_group_done(ctx->wg);
    g_free(ctx);
    return NULL;
}

/* Main goroutine that creates subscriptions and polls for events */
static void *fetch_profiles_goroutine(void *arg) {
    FetchProfilesCtx *ctx = (FetchProfilesCtx*)arg;
    if (!ctx) {
        g_critical("[GOROUTINE] ctx is NULL!");
        return NULL;
    }
    if (!ctx->self_obj) {
        g_critical("[GOROUTINE] ctx->self_obj is NULL!");
        return NULL;
    }
    
    g_debug("[GOROUTINE] Profile fetch starting (authors=%zu relays=%zu)", 
              ctx->author_count, ctx->url_count);
    
    /* Create background context with cancel */
    GoContext *root_ctx = go_context_background();
    CancelContextResult cancel_ctx = go_context_with_cancel(root_ctx);
    go_context_unref(root_ctx); /* the child retains its parent */
    GoContext *bg = cancel_ctx.context;
    CancelFunc cancel = cancel_ctx.cancel;
    
    /* Build filter */
    NostrFilters *filters = nostr_filters_new();
    NostrFilter *f = nostr_filter_new();
    int kinds[] = {0};
    nostr_filter_set_kinds(f, kinds, 1);
    
    if (ctx->author_count > 0) {
        const char **authv = (const char **)ctx->authors;
        nostr_filter_set_authors(f, authv, ctx->author_count);
        
        g_debug("[GOROUTINE] Requesting kind-0 for %zu authors", ctx->author_count);
        for (size_t i = 0; i < ctx->author_count && i < 3; i++) {
            g_debug("[GOROUTINE]   author[%zu]: %.16s...", i, ctx->authors[i] ? ctx->authors[i] : "(null)");
        }
        if (ctx->author_count > 3) {
            g_debug("[GOROUTINE]   ... and %zu more", ctx->author_count - 3);
        }
    }
    nostr_filters_add(filters, f); /* moves contents; free the zeroed shell */
    nostr_filter_free(f);
    
    /* First pass: Ensure all relays exist and are connected.
     * This is CRITICAL - the goroutine was previously just looking for existing relays
     * but not ensuring they were added to the pool first! */
    GNostrSimplePool *gobj_pool = GNOSTR_SIMPLE_POOL(ctx->self_obj);
    if (!gobj_pool || !gobj_pool->pool) {
        g_critical("[GOROUTINE] Pool GObject or underlying pool is NULL!");
        goto cleanup_and_exit;
    }
    NostrSimplePool *pool = gobj_pool->pool;
    
    g_debug("[GOROUTINE] Ensuring %zu relays are connected...", ctx->url_count);
    for (size_t i = 0; i < ctx->url_count; i++) {
        const char *url = ctx->urls[i];
        if (!url || !*url) continue;
        
        /* This will add the relay if not present, or reconnect if disconnected */
        nostr_simple_pool_ensure_relay(pool, url);
    }
    g_debug("[GOROUTINE] Pool now has %zu relays after ensure", pool->relay_count);
    
    /* Create subscriptions for each relay */
    for (size_t i = 0; i < ctx->url_count; i++) {
        const char *url = ctx->urls[i];
        if (!url || !*url) continue;
        
        /* Get relay from pool - should exist now after ensure_relay */
        NostrRelay *relay = NULL;
        pthread_mutex_lock(&pool->pool_mutex);
        for (size_t j = 0; j < pool->relay_count; j++) {
            if (pool->relays[j] && strcmp(pool->relays[j]->url, url) == 0) {
                relay = pool->relays[j];
                break;
            }
        }
        pthread_mutex_unlock(&pool->pool_mutex);
        
        if (!relay) {
            g_debug("[GOROUTINE] Relay not in pool after ensure (skipping): %s", url);
            continue;
        }
        
        if (!nostr_relay_is_connected(relay)) {
            g_debug("[GOROUTINE] Relay not connected after ensure (skipping): %s", url);
            continue;
        }
        
        /* Create subscription */
        NostrSubscription *sub = nostr_relay_prepare_subscription(relay, bg, filters);
        if (!sub) {
            g_debug("[GOROUTINE] prepare_subscription failed: %s", url);
            continue;
        }
        
        /* Create SubItem */
        SubItem *item = g_new0(SubItem, 1);
        item->relay = relay;
        item->sub = sub;
        item->relay_url = g_strdup(url);
        item->eosed = FALSE;
        g_ptr_array_add(ctx->subs, item);
        
        /* Debug: log subscription ID */
        const char *sid = nostr_subscription_get_id(sub);
        g_debug("[GOROUTINE] Created subscription sid=%s for relay %s", sid ? sid : "null", url);
        
        /* Launch goroutine to fire subscription */
        SubGoroutineCtx *sub_ctx = g_new0(SubGoroutineCtx, 1);
        sub_ctx->item = item;
        sub_ctx->wg = (GoWaitGroup*)ctx->wg;
        
        go_wait_group_add((GoWaitGroup*)ctx->wg, 1);
        if (go_fiber_compat(subscription_goroutine, sub_ctx) != 0) {
            g_critical("[GOROUTINE] Failed to launch subscription goroutine for %s", url);
            go_wait_group_done((GoWaitGroup*)ctx->wg);  /* Decrement since goroutine didn't start */
            g_free(sub_ctx);
            /* Mark subscription as failed so we don't wait for it */
            item->sub = NULL;
        }
    }
    
    if (ctx->subs->len == 0) {
        g_critical("[GOROUTINE] CRITICAL: Created ZERO subscriptions! No profiles will be fetched from relays!");
        g_critical("[GOROUTINE] Requested %zu relays, but none were available", ctx->url_count);
    } else {
        g_debug("[GOROUTINE] Created %u subscriptions (requested %zu relays), waiting for fire completion", 
                  ctx->subs->len, ctx->url_count);
    }
    
    /* Wait for all subscriptions to fire (with timeout to prevent infinite hang).
     * nostrc-3gd6: Replaced polling loop with proper blocking nsync_cv_wait_with_deadline.
     * Previously polled atomic counter every 10ms; now blocks until signaled or deadline. */
    g_debug("[GOROUTINE] Waiting for subscriptions to fire...");

    {
        GoWaitGroup *wg = (GoWaitGroup*)ctx->wg;
        nsync_time deadline = nsync_time_add(nsync_time_now(), nsync_time_ms(3000));

        nsync_mu_lock(&wg->mutex);
        while (atomic_load(&wg->counter) > 0) {
            int rc = nsync_cv_wait_with_deadline(&wg->cond, &wg->mutex, deadline, NULL);
            if (rc != 0) {
                /* ETIMEDOUT */
                int count = atomic_load(&wg->counter);
                g_debug("[GOROUTINE] Timeout waiting for subscriptions to fire (counter=%d), proceeding anyway", count);
                break;
            }
        }
        if (atomic_load(&wg->counter) == 0) {
            g_debug("[GOROUTINE] All subscriptions fired, proceeding to event collection");
        }
        nsync_mu_unlock(&wg->mutex);
    }
    
    /* Collect events with timeout */
    guint64 t_start = g_get_monotonic_time();
    
    /* No hard timeout — exit is EOSE-driven (all fired relays sent EOSE)
     * or cancellation-driven (GCancellable from caller). */
    
    /* nostrc-3gd6: Replaced try_receive + 10ms sleep loop with go_select_timeout.
     * Build a select case array from all subscription channels, block until any
     * channel is ready (or 100ms timeout for cancellation checks), then drain all.
     * nostrc-hmp: cases heap-allocated OUTSIDE the loop — per-iteration g_newa
     * (alloca) accumulated stack until the worker thread overflowed. */
    size_t sel_max_cases = ctx->subs->len * 3;
    GoSelectCase *sel_cases = g_new0(GoSelectCase, MAX(sel_max_cases, 1));
    while (TRUE) {
        guint64 now = g_get_monotonic_time();

        /* Check cancellation */
        if (ctx->cancellable && g_cancellable_is_cancelled(ctx->cancellable)) {
            g_debug("[GOROUTINE] Cancelled");
            break;
        }

        /* Build select cases from all active subscription channels */
        {
            GoSelectCase *cases = sel_cases;
            size_t nc = 0;

            for (guint i = 0; i < ctx->subs->len; i++) {
                SubItem *item = (SubItem*)ctx->subs->pdata[i];
                if (!item || !item->sub) continue;
                GoChannel *ch;
                ch = nostr_subscription_get_events_channel(item->sub);
                if (ch) cases[nc++] = (GoSelectCase){.op = GO_SELECT_RECEIVE, .chan = ch, .recv_buf = NULL};
                if (!item->eosed) {
                    ch = nostr_subscription_get_eose_channel(item->sub);
                    if (ch) cases[nc++] = (GoSelectCase){.op = GO_SELECT_RECEIVE, .chan = ch, .recv_buf = NULL};
                    ch = nostr_subscription_get_closed_channel(item->sub);
                    if (ch) cases[nc++] = (GoSelectCase){.op = GO_SELECT_RECEIVE, .chan = ch, .recv_buf = NULL};
                }
            }

            /* Block until any channel ready or 100ms timeout */
            if (nc > 0) pool_wait_channels(cases, nc, 100);
        }

        /* Drain all subscription channels (non-blocking) */
        for (guint i = 0; i < ctx->subs->len; i++) {
            SubItem *item = (SubItem*)ctx->subs->pdata[i];
            if (!item || !item->sub) continue;

            GoChannel *ch_eose = nostr_subscription_get_eose_channel(item->sub);
            gboolean got_eose = !item->eosed && ch_eose &&
                go_channel_try_receive(ch_eose, NULL) == 0;
            /* Drain events after observing EOSE. */
            GoChannel *ch_events = nostr_subscription_get_events_channel(item->sub);
            void *msg = NULL;

            while (ch_events && go_channel_try_receive(ch_events, &msg) == 0) {
                if (msg) {
                    NostrEvent *ev = (NostrEvent*)msg;
                    char *eid = nostr_event_get_id(ev);
                    const char *pk = nostr_event_get_pubkey(ev);

                    g_debug("[GOROUTINE] Received event id=%.16s... pubkey=%.16s...",
                              eid ? eid : "(null)", pk ? pk : "(null)");

                    if (eid && *eid && !dedup_set_seen((DedupSet*)ctx->dedup, eid)) {
                        event_bus_emit_event(ev);
                        char *json = nostr_event_serialize(ev);
                        if (json) {
                            g_mutex_lock((GMutex*)ctx->results_mutex);
                            g_ptr_array_add(ctx->results, json);
                            guint total = ctx->results->len;
                            g_mutex_unlock((GMutex*)ctx->results_mutex);

                            g_debug("[GOROUTINE] Added profile (total=%u)", total);
                        }
                    }
                    free(eid);
                    nostr_event_free(ev);
                }
                msg = NULL;
            }

            /* Check CLOSED */
            if (!item->eosed) {
                GoChannel *ch_closed = nostr_subscription_get_closed_channel(item->sub);
                char *closed_msg = NULL;
                if (ch_closed && go_channel_try_receive(ch_closed, (void**)&closed_msg) == 0) {
                    g_debug("[GOROUTINE] CLOSED received from %s: %s",
                              item->relay_url, closed_msg ? closed_msg : "(no reason)");
                    const char *sid = nostr_subscription_get_id(item->sub);
                    event_bus_emit_closed(item->relay_url, sid, closed_msg);
                    item->eosed = TRUE;
                    if (closed_msg) g_free(closed_msg);
                }
            }

            /* Check EOSE */
            if (!item->eosed) {
                if (got_eose) {
                    item->eosed = TRUE;
                    const char *sid = nostr_subscription_get_id(item->sub);
                    g_message("[EOSE] relay=%s sid=%s",
                              item->relay_url ? item->relay_url : "(null)",
                              sid ? sid : "null");
                    event_bus_emit_eose(sid);
                }
            }
        }

        /* Check if all FIRED relays have sent EOSE */
        guint eosed_count = 0;
        guint fired_count = 0;
        for (guint i = 0; i < ctx->subs->len; i++) {
            SubItem *item = (SubItem*)ctx->subs->pdata[i];
            if (item && item->sub) {
                fired_count++;
                if (item->eosed) eosed_count++;
            }
        }

        if (fired_count > 0 && eosed_count == fired_count) {
            g_debug("[GOROUTINE] All %u fired relays sent EOSE (out of %u total), exiting",
                      eosed_count, ctx->subs->len);
            break;
        }

        if (fired_count == 0 && (now - t_start) > 1000000) {
            g_warning("[GOROUTINE] No subscriptions fired successfully, giving up");
            break;
        }

        /* No hard timeout.  Loop exits when all relays EOSE, cancellation,
         * or zero fired subscriptions.  Broken relays that never send EOSE
         * are the relay's problem — the caller can cancel. */
    }
    g_free(sel_cases);
    
cleanup_and_exit:
    /* Cleanup filters */
    if (filters) {
        nostr_filters_free(filters);
    }
    
    /* IMPORTANT: Only close and cleanup subscriptions that have received EOSE.
     * Subscriptions that haven't received EOSE should remain open to continue
     * receiving events. This prevents EOSE_LATE messages and ensures proper
     * subscription lifecycle management.
     */
    
    for (guint i = 0; i < ctx->subs->len; i++) {
        SubItem *item = (SubItem*)ctx->subs->pdata[i];
        if (item && item->sub) {
            /* Copy subscription ID before freeing to avoid use-after-free */
            const char *sid_ptr = nostr_subscription_get_id(item->sub);
            char sid_copy[64] = {0};
            if (sid_ptr) {
                strncpy(sid_copy, sid_ptr, sizeof(sid_copy) - 1);
            }
            
            /* Only cleanup subscriptions that have received EOSE */
            if (item->eosed) {
                g_message("[SUB_CLOSE] relay=%s sid=%s (completed)",
                          item->relay_url ? item->relay_url : "(null)",
                          sid_copy[0] ? sid_copy : "null");

                /* Proper cleanup order for subscriptions that have completed:
                 * 1. Close (sends CLOSE message to relay)
                 * 2. Unsubscribe (cancels context, signals worker to exit)
                 * 3. Wait (ensures worker thread exits)
                 * 4. Free (releases resources) */

                nostr_subscription_close(item->sub, NULL);
                nostr_subscription_unsubscribe(item->sub);
                nostr_subscription_wait(item->sub);
                nostr_subscription_free(item->sub);
            } else {
                /* Subscription didn't receive EOSE - keep it open but cancel context
                 * to stop it from processing more events */
                g_message("[SUB_CLOSE] relay=%s sid=%s (timeout, no EOSE)",
                          item->relay_url ? item->relay_url : "(null)",
                          sid_copy[0] ? sid_copy : "null");

                /* Still need to cleanup even if no EOSE, but log it as abnormal */
                nostr_subscription_close(item->sub, NULL);
                nostr_subscription_unsubscribe(item->sub);
                nostr_subscription_wait(item->sub);
                nostr_subscription_free(item->sub);
            }
            
            item->sub = NULL;
        }
        if (item) {
            g_free(item->relay_url);
            g_free(item);
        }
    }
    
    /* Cancel the background context after cleanup */
    if (cancel) {
        cancel(bg);
    }
    
    /* Complete the task immediately - cleanup continues in background */
    g_task_return_boolean(ctx->task, TRUE);
    return NULL;
}

/* Cleanup context */
static void fetch_profiles_ctx_free(FetchProfilesCtx *ctx) {
    if (!ctx) return;
    
    /* FALSE because elements were already freed in goroutine cleanup */
    if (ctx->subs) g_ptr_array_free(ctx->subs, FALSE);
    if (ctx->dedup) dedup_set_free((DedupSet*)ctx->dedup);
    if (ctx->results_mutex) {
        g_mutex_clear((GMutex*)ctx->results_mutex);
        g_free(ctx->results_mutex);
    }
    if (ctx->wg) {
        go_wait_group_destroy((GoWaitGroup*)ctx->wg);
        g_free(ctx->wg);
    }
    
    /* Note: results, urls, authors, task are owned by caller */
}

/* Entry point - called from GObject wrapper */
void fetch_profiles_goroutine_start(FetchProfilesCtx *ctx) {
    if (!ctx || !ctx->self_obj) {
        g_critical("PROFILE_FETCH_GOROUTINE: Invalid context!");
        if (ctx && ctx->task) {
            g_task_return_new_error(ctx->task, NOSTR_ERROR, NOSTR_ERROR_INVALID_STATE, "Invalid context");
        }
        return;
    }
    
    g_debug("PROFILE_FETCH_GOROUTINE: Starting (authors=%zu relays=%zu)", 
              ctx->author_count, ctx->url_count);
    
    /* Initialize goroutine-specific fields */
    ctx->results = g_ptr_array_new_with_free_func(g_free);
    ctx->subs = g_ptr_array_new();
    ctx->dedup = (void*)dedup_set_new(65536);
    ctx->results_mutex = g_new0(GMutex, 1);
    g_mutex_init((GMutex*)ctx->results_mutex);
    ctx->wg = g_new0(GoWaitGroup, 1);
    go_wait_group_init((GoWaitGroup*)ctx->wg);
    
    /* Launch main goroutine */
    if (go_fiber_compat(fetch_profiles_goroutine, ctx) != 0) {
        g_critical("PROFILE_FETCH_GOROUTINE: Failed to launch goroutine!");
        g_task_return_new_error(ctx->task, NOSTR_ERROR, NOSTR_ERROR_INVALID_STATE, "Failed to launch goroutine");
        return;
    }
    
    g_debug("PROFILE_FETCH_GOROUTINE: Goroutine launched");
}


void gnostr_simple_pool_fetch_profiles_by_authors_async(GNostrSimplePool *self,
                                                        const char **urls,
                                                        size_t url_count,
                                                        const char *const *authors,
                                                        size_t author_count,
                                                        int limit,
                                                        GCancellable *cancellable,
                                                        GAsyncReadyCallback cb,
                                                        gpointer user_data) {
    g_debug("PROFILE_FETCH_GOROUTINE: ENTRY (authors=%zu relays=%zu)", author_count, url_count);
    
    /* DEBUG: Check if self is valid BEFORE g_return_if_fail */
    if (!self) {
        g_critical("PROFILE_FETCH_GOROUTINE: self is NULL!");
        return;
    }
    if (!GNOSTR_IS_SIMPLE_POOL(self)) {
        g_critical("PROFILE_FETCH_GOROUTINE: self is NOT a valid GNostrSimplePool! (type check failed)");
        return;
    }
    
    /* Goroutines are lightweight - no need to serialize fetches */
    g_debug("PROFILE_FETCH_GOROUTINE: Starting (authors=%zu relays=%zu)", author_count, url_count);
    
    FetchProfilesCtx *ctx = g_new0(FetchProfilesCtx, 1);
    ctx->self_obj = g_object_ref(G_OBJECT(self));
    
    ctx->urls = g_new0(char*, url_count);
    ctx->url_count = url_count;
    for (size_t i = 0; i < url_count; i++) ctx->urls[i] = g_strdup(urls ? urls[i] : NULL);
    ctx->authors = g_new0(char*, author_count);
    ctx->author_count = author_count;
    for (size_t i = 0; i < author_count; i++) ctx->authors[i] = g_strdup(authors ? authors[i] : NULL);
    ctx->limit = limit;
    ctx->cancellable = cancellable ? g_object_ref(cancellable) : NULL;
    ctx->task = g_task_new(G_OBJECT(self), cancellable, cb, user_data);
    
    /* Set task data WITHOUT destroy notify!
     * The callback must manually free the context after extracting results.
     * If we set a destroy notify, it runs immediately when task completes,
     * freeing the context before the callback can access ctx->results! */
    g_task_set_task_data(ctx->task, ctx, NULL);

    /* NEW: Use goroutine implementation - lightweight, non-blocking */
    fetch_profiles_goroutine_start(ctx);
}

GPtrArray *gnostr_simple_pool_fetch_profiles_by_authors_finish(GNostrSimplePool *self,
                                                               GAsyncResult *res,
                                                               GError **error) {
    g_return_val_if_fail(GNOSTR_IS_SIMPLE_POOL(self), NULL);
    g_return_val_if_fail(g_task_is_valid(res, self), NULL);
    FetchProfilesCtx *ctx = g_task_get_task_data(G_TASK(res));
    if (!ctx) {
        g_set_error_literal(error, NOSTR_ERROR, NOSTR_ERROR_INVALID_STATE, "Invalid task data for fetch_profiles_finish");
        return NULL;
    }
    if (!g_task_propagate_boolean(G_TASK(res), error)) {
        /* Task failed - free context and return NULL */
        fetch_profiles_ctx_free_full(ctx);
        return NULL;
    }
    
    /* Extract results before freeing context */
    GPtrArray *results = g_steal_pointer(&ctx->results);
    
    /* Now free the context - we're done with it */
    fetch_profiles_ctx_free_full(ctx);
    
    return results;
}

/* Check if a relay is connected */
gboolean gnostr_simple_pool_is_relay_connected(GNostrSimplePool *self, const char *url) {
    g_return_val_if_fail(GNOSTR_IS_SIMPLE_POOL(self), FALSE);
    g_return_val_if_fail(url != NULL, FALSE);
    
    if (!self->pool) return FALSE;
    
    /* Check if relay exists in pool by iterating through relays */
    NostrSimplePool *pool = self->pool;
    pthread_mutex_lock(&pool->pool_mutex);
    
    gboolean is_connected = FALSE;
    for (size_t i = 0; i < pool->relay_count; i++) {
        if (pool->relays[i] && pool->relays[i]->url && 
            strcmp(pool->relays[i]->url, url) == 0) {
            /* Found the relay, check if it's connected */
            is_connected = nostr_relay_is_connected(pool->relays[i]);
            break;
        }
    }
    
    pthread_mutex_unlock(&pool->pool_mutex);
    return is_connected;
}

/* Get list of relay URLs currently in the pool */
GPtrArray *gnostr_simple_pool_get_relay_urls(GNostrSimplePool *self) {
    g_return_val_if_fail(GNOSTR_IS_SIMPLE_POOL(self), NULL);

    GPtrArray *urls = g_ptr_array_new_with_free_func(g_free);

    if (!self->pool) return urls;

    /* Access the pool's relay list */
    NostrSimplePool *pool = self->pool;
    pthread_mutex_lock(&pool->pool_mutex);

    for (size_t i = 0; i < pool->relay_count; i++) {
        if (pool->relays[i] && pool->relays[i]->url) {
            g_ptr_array_add(urls, g_strdup(pool->relays[i]->url));
        }
    }

    pthread_mutex_unlock(&pool->pool_mutex);

    return urls;
}

/* --- Live Relay Switching Implementation (nostrc-36y.4) --- */

gboolean gnostr_simple_pool_remove_relay(GNostrSimplePool *self, const char *url) {
    g_return_val_if_fail(GNOSTR_IS_SIMPLE_POOL(self), FALSE);
    g_return_val_if_fail(url != NULL, FALSE);

    if (!self->pool) return FALSE;

    return nostr_simple_pool_remove_relay(self->pool, url);
}

void gnostr_simple_pool_disconnect_all_relays(GNostrSimplePool *self) {
    g_return_if_fail(GNOSTR_IS_SIMPLE_POOL(self));

    if (!self->pool) return;

    nostr_simple_pool_disconnect_all(self->pool);
}

void gnostr_simple_pool_sync_relays(GNostrSimplePool *self, const char **urls, size_t url_count) {
    g_return_if_fail(GNOSTR_IS_SIMPLE_POOL(self));

    if (!self->pool) return;

    g_debug("[RELAY_SYNC] Syncing pool with %zu relay URLs", url_count);

    /* Build set of new URLs for fast lookup */
    GHashTable *new_urls = g_hash_table_new(g_str_hash, g_str_equal);
    for (size_t i = 0; i < url_count; i++) {
        if (urls[i] && *urls[i]) {
            g_hash_table_add(new_urls, (gpointer)urls[i]);
        }
    }

    /* Get current relay URLs */
    GPtrArray *current = gnostr_simple_pool_get_relay_urls(self);

    /* Remove relays not in new list */
    for (guint i = 0; i < current->len; i++) {
        const char *url = g_ptr_array_index(current, i);
        if (!g_hash_table_contains(new_urls, url)) {
            g_debug("[RELAY_SYNC] Removing relay: %s", url);
            gnostr_simple_pool_remove_relay(self, url);
        }
    }

    /* Add new relays not currently in pool */
    for (size_t i = 0; i < url_count; i++) {
        if (!urls[i] || !*urls[i]) continue;

        gboolean found = FALSE;
        for (guint j = 0; j < current->len; j++) {
            if (g_strcmp0(urls[i], g_ptr_array_index(current, j)) == 0) {
                found = TRUE;
                break;
            }
        }

        if (!found) {
            g_debug("[RELAY_SYNC] Adding relay: %s", urls[i]);
            nostr_simple_pool_ensure_relay(self->pool, urls[i]);
        }
    }

    g_ptr_array_unref(current);
    g_hash_table_destroy(new_urls);

    g_debug("[RELAY_SYNC] Sync complete, pool now has %zu relays", self->pool->relay_count);
}

/* --- Queue Health Metrics API (nostrc-sjv) --- */

/* Context for aggregating metrics via hash map iteration */
typedef struct {
    GnostrQueueMetrics *out;
} MetricsAggCtx;

/* Callback for go_hash_map_for_each to aggregate subscription metrics */
static bool metrics_agg_callback(HashKey *key, void *value) {
    (void)key; /* unused */
    NostrSubscription *sub = (NostrSubscription *)value;
    if (!sub) return true; /* continue iteration */

    /* Get the aggregation context from thread-local storage (set before iteration) */
    extern __thread MetricsAggCtx *g_metrics_agg_ctx;
    if (!g_metrics_agg_ctx || !g_metrics_agg_ctx->out) return true;

    GnostrQueueMetrics *out = g_metrics_agg_ctx->out;
    NostrQueueMetrics m;
    nostr_subscription_get_queue_metrics(sub, &m);

    out->events_enqueued += m.events_enqueued;
    out->events_dequeued += m.events_dequeued;
    out->events_dropped += m.events_dropped;
    out->current_depth += m.current_depth;
    out->total_capacity += m.queue_capacity;
    out->total_wait_time_us += m.total_wait_time_us;
    out->subscription_count++;

    /* Track max peak depth */
    if (m.peak_depth > out->peak_depth) {
        out->peak_depth = m.peak_depth;
    }

    /* Track most recent timestamps */
    if (m.last_enqueue_time_us > out->last_enqueue_time_us) {
        out->last_enqueue_time_us = m.last_enqueue_time_us;
    }
    if (m.last_dequeue_time_us > out->last_dequeue_time_us) {
        out->last_dequeue_time_us = m.last_dequeue_time_us;
    }

    return true; /* continue iteration */
}

/* Thread-local storage for metrics aggregation context */
__thread MetricsAggCtx *g_metrics_agg_ctx = NULL;

void gnostr_simple_pool_get_queue_metrics(GNostrSimplePool *self, GnostrQueueMetrics *out) {
    g_return_if_fail(out != NULL);
    memset(out, 0, sizeof(*out));

    if (!GNOSTR_IS_SIMPLE_POOL(self) || !self->pool) return;

    NostrSimplePool *pool = self->pool;
    pthread_mutex_lock(&pool->pool_mutex);

    /* Set up thread-local context for callback */
    MetricsAggCtx ctx = { .out = out };
    g_metrics_agg_ctx = &ctx;

    /* Aggregate metrics from all relays' subscriptions */
    for (size_t i = 0; i < pool->relay_count; i++) {
        NostrRelay *relay = pool->relays[i];
        if (!relay || !relay->subscriptions) continue;

        go_hash_map_for_each(relay->subscriptions, metrics_agg_callback);
    }

    g_metrics_agg_ctx = NULL;
    pthread_mutex_unlock(&pool->pool_mutex);

    /* Log metrics summary at DEBUG level if enabled */
    static gint64 last_log_time = 0;
    gint64 now = g_get_monotonic_time();
    if (last_log_time == 0 || (now - last_log_time) >= 60000000) { /* 60 seconds */
        last_log_time = now;
        if (out->subscription_count > 0) {
            double drop_rate = out->events_enqueued > 0
                ? (double)out->events_dropped / (double)out->events_enqueued * 100.0
                : 0.0;
            double utilization = out->total_capacity > 0
                ? (double)out->current_depth / (double)out->total_capacity * 100.0
                : 0.0;
            double avg_latency_ms = out->events_dequeued > 0
                ? (double)out->total_wait_time_us / (double)out->events_dequeued / 1000.0
                : 0.0;

            g_debug("[QUEUE_METRICS] subs=%u enq=%lu deq=%lu drop=%lu "
                    "depth=%u/%u peak=%u drop_rate=%.2f%% util=%.1f%% latency=%.1fms",
                    out->subscription_count,
                    (unsigned long)out->events_enqueued,
                    (unsigned long)out->events_dequeued,
                    (unsigned long)out->events_dropped,
                    out->current_depth, out->total_capacity, out->peak_depth,
                    drop_rate, utilization, avg_latency_ms);
        }
    }
}

/* --- Query Batching API (nostrc-ozlp) --- */

void gnostr_simple_pool_set_batching_enabled(GNostrSimplePool *self, gboolean enabled) {
    g_return_if_fail(GNOSTR_IS_SIMPLE_POOL(self));

    if (enabled && !self->batcher) {
        /* Create batcher on first enable */
        self->batcher = nostr_query_batcher_new(self);
        g_info("[BATCHER] Query batching enabled with %ums window",
               nostr_query_batcher_get_window_ms(self->batcher));
    }

    self->batching_enabled = enabled;

    if (!enabled && self->batcher) {
        /* Flush any pending batches when disabling */
        nostr_query_batcher_flush(self->batcher);
    }
}

gboolean gnostr_simple_pool_get_batching_enabled(GNostrSimplePool *self) {
    g_return_val_if_fail(GNOSTR_IS_SIMPLE_POOL(self), FALSE);
    return self->batching_enabled;
}

void gnostr_simple_pool_set_batch_window_ms(GNostrSimplePool *self, guint window_ms) {
    g_return_if_fail(GNOSTR_IS_SIMPLE_POOL(self));

    if (!self->batcher) {
        /* Create batcher if not yet created */
        self->batcher = nostr_query_batcher_new(self);
    }

    nostr_query_batcher_set_window_ms(self->batcher, window_ms);
}

guint gnostr_simple_pool_get_batch_window_ms(GNostrSimplePool *self) {
    g_return_val_if_fail(GNOSTR_IS_SIMPLE_POOL(self), 0);

    if (!self->batcher) {
        return 75;  /* Default */
    }

    return nostr_query_batcher_get_window_ms(self->batcher);
}
