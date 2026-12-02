/**
 * SPDX-License-Identifier: MIT
 *
 * GNostrPool: GObject wrapper for managing multiple Nostr relay connections.
 *
 * Replaces GNostrSimplePool with a proper GObject implementation:
 * - Properties with notify signals (relays)
 * - Signals for relay lifecycle (relay-added, relay-removed, relay-state-changed)
 * - Async query methods with GCancellable support
 * - GListStore-backed relay list for GtkListView integration
 * - Proper GIR annotations for language binding support
 */

#define G_LOG_DOMAIN "gnostr-pool"

/* Core libnostr headers first */
#include "nostr-relay.h"
#include "nostr-event.h"
#include "nostr-filter.h"
#include "nostr-subscription.h"
#include "json.h"
#include "context.h"
#include "error.h"

/* GObject wrapper headers - note: we do NOT include nostr_subscription.h here
 * because it transitively includes nostr_filter.h (GObject) which conflicts
 * with the core nostr-filter.h included above. GNostrSubscription is forward-
 * declared in nostr_pool.h. */
#include "nostr_pool.h"
#include "nostr_relay.h"
#include "channel.h"
#include "select.h"
#ifdef GNOSTR_TESTING
#include "nostr_pool_test_hooks.h"
#endif

/* Forward-declare subscription API to avoid include conflicts (nostrc-wjlt) */
GNostrSubscription *gnostr_subscription_new(GNostrRelay *relay, NostrFilters *filters);
gboolean gnostr_subscription_fire(GNostrSubscription *self, GError **error);
void gnostr_subscription_close(GNostrSubscription *self);
void gnostr_subscription_detach_filters(GNostrSubscription *self); /* nostrc-aaf0 */
void gnostr_subscription_set_lossless(GNostrSubscription *self, gboolean lossless);


#include <glib.h>
#include <gio/gio.h>
#include <string.h>

/* Property IDs */
enum {
    PROP_0,
    POOL_PROP_RELAYS,
    POOL_N_PROPERTIES
};

static GParamSpec *pool_properties[POOL_N_PROPERTIES] = { NULL, };

/* Signal IDs */
enum {
    POOL_SIGNAL_RELAY_ADDED,
    POOL_SIGNAL_RELAY_REMOVED,
    POOL_SIGNAL_RELAY_STATE_CHANGED,
    POOL_N_SIGNALS
};

static guint pool_signals[POOL_N_SIGNALS] = { 0 };

/* A caller's callback and user data, shared by the pool and by everyone that
 * may still call it after the pool lets go: query worker threads (event sink,
 * cache query) and relays (auth handler). The user data is destroyed when the
 * last holder lets go, never while one of them may still call it; the setters
 * used to destroy it at once (nostrc-flp7). */
typedef struct {
    gatomicrefcount ref_count;
    union {
        GNostrPoolEventSinkFunc event_sink;
        GNostrPoolCacheQueryFunc cache_query;
        GNostrRelayAuthSignFunc auth_sign;
    } func;
    gpointer user_data;
    GDestroyNotify destroy;
} PoolHook;

static PoolHook *
pool_hook_new(gpointer user_data, GDestroyNotify destroy)
{
    PoolHook *hook = g_new0(PoolHook, 1);
    g_atomic_ref_count_init(&hook->ref_count);
    hook->user_data = user_data;
    hook->destroy = destroy;
    return hook;
}

static PoolHook *
pool_hook_ref(PoolHook *hook)
{
    g_atomic_ref_count_inc(&hook->ref_count);
    return hook;
}

/* GDestroyNotify-compatible. NULL-safe. */
#ifdef GNOSTR_TESTING
static _Atomic(GNostrPoolSelectHook) query_select_hook;
void gnostr_pool_test_set_select_hook(GNostrPoolSelectHook hook) {
    atomic_store(&query_select_hook, hook);
}
#endif

static void
pool_hook_unref(gpointer data)
{
    PoolHook *hook = data;
    if (hook && g_atomic_ref_count_dec(&hook->ref_count)) {
        if (hook->destroy && hook->user_data)
            hook->destroy(hook->user_data);
        g_free(hook);
    }
}

/* The sign function each relay gets: its user data is a reference on the
 * pool's auth hook, which the relay drops when its handler is replaced or
 * the relay is finalized. */
static void
pool_auth_sign_trampoline(NostrEvent *event, GError **error, gpointer user_data)
{
    PoolHook *hook = user_data;
    hook->func.auth_sign(event, error, hook->user_data);
}

struct _GNostrPool {
    GObject parent_instance;

    GListStore *relays;          /* GListStore of GNostrRelay* */

    /* Internal: track state-changed signal handlers per relay */
    GHashTable *relay_handler_ids; /* url -> GSIZE_TO_POINTER(handler_id) */

    /* NIP-42 AUTH: pool-wide auth handler applied to all relays (nostrc-kn38) */
    PoolHook *auth_handler;      /* NULL when unset */

    /* Event sink: callback for persisting fetched events (e.g. nostrdb) */
    PoolHook *event_sink;        /* NULL when unset */

    /* Cache query: check local store before hitting the network */
    PoolHook *cache_query;       /* NULL when unset */
};

/* Gives @relay the pool's auth handler (a reference of its own on the hook),
 * or clears the relay's handler when the pool has none. */
static void
pool_apply_auth_handler(GNostrPool *self, GNostrRelay *relay)
{
    if (self->auth_handler)
        gnostr_relay_set_auth_handler(relay, pool_auth_sign_trampoline,
                                      pool_hook_ref(self->auth_handler),
                                      pool_hook_unref);
    else
        gnostr_relay_set_auth_handler(relay, NULL, NULL, NULL);
}

G_DEFINE_TYPE(GNostrPool, gnostr_pool, G_TYPE_OBJECT)

/* --- Internal helpers --- */

/**
 * Find a relay in the list store by URL. Returns the index or -1 if not found.
 */
static gint
find_relay_index(GNostrPool *self, const gchar *url)
{
    guint n = g_list_model_get_n_items(G_LIST_MODEL(self->relays));
    for (guint i = 0; i < n; i++) {
        g_autoptr(GNostrRelay) relay = g_list_model_get_item(G_LIST_MODEL(self->relays), i);
        const gchar *relay_url = gnostr_relay_get_url(relay);
        if (relay_url && g_strcmp0(relay_url, url) == 0)
            return (gint)i;
    }
    return -1;
}

/* GOBJ-01 (security review 2026-11-29): bind the callback's pool
 * pointer with a weak reference. watch_relay used to install a raw `self`;
 * a relay removed from the (mutable, caller-visible) store kept the handler
 * connected past pool finalization, so a later state transition ran the
 * callback on a freed pool. The weak ref resolves to NULL once the pool is
 * gone and the handler becomes a no-op. */
typedef struct {
    GWeakRef pool;
} RelayWatch;

static void
relay_watch_free(gpointer data, GClosure *closure)
{
    RelayWatch *watch = data;
    (void)closure;
    g_weak_ref_clear(&watch->pool);
    g_free(watch);
}

/**
 * Callback for relay state-changed signals. Re-emits as pool::relay-state-changed.
 */
static void
on_relay_state_changed(GNostrRelay      *relay,
                       GNostrRelayState  old_state,
                       GNostrRelayState  new_state,
                       gpointer          user_data)
{
    RelayWatch *watch = user_data;
    g_autoptr(GNostrPool) pool = g_weak_ref_get(&watch->pool);
    (void)old_state;

    if (pool)
        g_signal_emit(pool, pool_signals[POOL_SIGNAL_RELAY_STATE_CHANGED], 0,
                      relay, new_state);
}

/**
 * Connect relay state-changed signal and track the handler.
 */
static void
watch_relay(GNostrPool *self, GNostrRelay *relay)
{
    const gchar *url = gnostr_relay_get_url(relay);
    if (!url) return;

    RelayWatch *watch = g_new0(RelayWatch, 1);
    g_weak_ref_init(&watch->pool, self);
    gulong handler_id = g_signal_connect_data(relay, "state-changed",
                                              G_CALLBACK(on_relay_state_changed),
                                              watch, relay_watch_free, 0);
    g_hash_table_insert(self->relay_handler_ids,
                        g_strdup(url),
                        GSIZE_TO_POINTER((gsize)handler_id));
}

/**
 * Disconnect relay state-changed signal handler.
 */
static void
unwatch_relay(GNostrPool *self, GNostrRelay *relay)
{
    const gchar *url = gnostr_relay_get_url(relay);
    if (!url) return;

    gpointer val = NULL;
    if (g_hash_table_lookup_extended(self->relay_handler_ids, url, NULL, &val)) {
        gulong handler_id = (gulong)GPOINTER_TO_SIZE(val);
        if (handler_id > 0 && g_signal_handler_is_connected(relay, handler_id)) {
            g_signal_handler_disconnect(relay, handler_id);
        }
        g_hash_table_remove(self->relay_handler_ids, url);
    }
}

/* --- GObject boilerplate --- */

static void
gnostr_pool_get_property(GObject    *object,
                         guint       property_id,
                         GValue     *value,
                         GParamSpec *pspec)
{
    GNostrPool *self = GNOSTR_POOL(object);

    switch (property_id) {
    case POOL_PROP_RELAYS:
        g_value_set_object(value, self->relays);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, property_id, pspec);
        break;
    }
}

static void
gnostr_pool_set_property(GObject      *object,
                         guint         property_id,
                         const GValue *value,
                         GParamSpec   *pspec)
{
    GNostrPool *self = GNOSTR_POOL(object);

    switch (property_id) {
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, property_id, pspec);
        break;
    }
}

static void
gnostr_pool_finalize(GObject *object)
{
    GNostrPool *self = GNOSTR_POOL(object);

    /* Disconnect all relay watchers */
    guint n = g_list_model_get_n_items(G_LIST_MODEL(self->relays));
    for (guint i = 0; i < n; i++) {
        g_autoptr(GNostrRelay) relay = g_list_model_get_item(G_LIST_MODEL(self->relays), i);
        unwatch_relay(self, relay);
    }

    /* Drop the pool's references on its hooks. Relays that were given the
     * auth handler, and queries still running, keep theirs (nostrc-flp7). */
    g_clear_pointer(&self->auth_handler, pool_hook_unref);
    g_clear_pointer(&self->event_sink, pool_hook_unref);
    g_clear_pointer(&self->cache_query, pool_hook_unref);

    g_clear_pointer(&self->relay_handler_ids, g_hash_table_destroy);
    g_clear_object(&self->relays);

    G_OBJECT_CLASS(gnostr_pool_parent_class)->finalize(object);
}

static void
gnostr_pool_class_init(GNostrPoolClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->get_property = gnostr_pool_get_property;
    object_class->set_property = gnostr_pool_set_property;
    object_class->finalize = gnostr_pool_finalize;

    /**
     * GNostrPool:relays:
     *
     * The list of relays in the pool as a GListStore.
     * Items are #GNostrRelay objects.
     */
    pool_properties[POOL_PROP_RELAYS] =
        g_param_spec_object("relays",
                            "Relays",
                            "GListStore of GNostrRelay objects",
                            G_TYPE_LIST_STORE,
                            G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_object_class_install_properties(object_class, POOL_N_PROPERTIES, pool_properties);

    /* Signals */

    /**
     * GNostrPool::relay-added:
     * @self: the pool
     * @relay: the #GNostrRelay that was added
     *
     * Emitted when a relay is added to the pool.
     */
    pool_signals[POOL_SIGNAL_RELAY_ADDED] =
        g_signal_new("relay-added",
                     G_TYPE_FROM_CLASS(klass),
                     G_SIGNAL_RUN_FIRST,
                     0, NULL, NULL, NULL,
                     G_TYPE_NONE, 1,
                     GNOSTR_TYPE_RELAY);

    /**
     * GNostrPool::relay-removed:
     * @self: the pool
     * @relay: the #GNostrRelay that was removed
     *
     * Emitted when a relay is removed from the pool.
     */
    pool_signals[POOL_SIGNAL_RELAY_REMOVED] =
        g_signal_new("relay-removed",
                     G_TYPE_FROM_CLASS(klass),
                     G_SIGNAL_RUN_FIRST,
                     0, NULL, NULL, NULL,
                     G_TYPE_NONE, 1,
                     GNOSTR_TYPE_RELAY);

    /**
     * GNostrPool::relay-state-changed:
     * @self: the pool
     * @relay: the #GNostrRelay whose state changed
     * @state: the new #GNostrRelayState
     *
     * Emitted when any relay in the pool changes connection state.
     */
    pool_signals[POOL_SIGNAL_RELAY_STATE_CHANGED] =
        g_signal_new("relay-state-changed",
                     G_TYPE_FROM_CLASS(klass),
                     G_SIGNAL_RUN_FIRST,
                     0, NULL, NULL, NULL,
                     G_TYPE_NONE, 2,
                     GNOSTR_TYPE_RELAY,
                     GNOSTR_TYPE_RELAY_STATE);
}

static void
gnostr_pool_init(GNostrPool *self)
{
    self->relays = g_list_store_new(GNOSTR_TYPE_RELAY);
    self->relay_handler_ids = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                     g_free, NULL);
}

/* --- Public API --- */

GNostrPool *
gnostr_pool_new(void)
{
    return g_object_new(GNOSTR_TYPE_POOL, NULL);
}

GNostrRelay *
gnostr_pool_add_relay(GNostrPool *self, const gchar *url)
{
    g_return_val_if_fail(GNOSTR_IS_POOL(self), NULL);
    g_return_val_if_fail(url != NULL, NULL);

    /* Check if already present */
    gint idx = find_relay_index(self, url);
    if (idx >= 0) {
        g_autoptr(GNostrRelay) existing = g_list_model_get_item(G_LIST_MODEL(self->relays), idx);
        return existing;
    }

    /* Create new relay and add */
    GNostrRelay *relay = gnostr_relay_new(url);
    if (!relay)
        return NULL;

    /* NIP-42: Apply pool-wide auth handler to new relay (nostrc-kn38) */
    if (self->auth_handler)
        pool_apply_auth_handler(self, relay);

    g_list_store_append(self->relays, relay);
    watch_relay(self, relay);

    g_signal_emit(self, pool_signals[POOL_SIGNAL_RELAY_ADDED], 0, relay);
    g_debug("Added relay: %s (total: %u)", url,
            g_list_model_get_n_items(G_LIST_MODEL(self->relays)));

    /* Return borrowed ref - the list store owns it */
    g_object_unref(relay);

    /* Look up again to return the store-owned ref */
    idx = find_relay_index(self, url);
    if (idx >= 0) {
        g_autoptr(GNostrRelay) r = g_list_model_get_item(G_LIST_MODEL(self->relays), idx);
        return r;
    }
    return NULL;
}

gboolean
gnostr_pool_add_relay_object(GNostrPool *self, GNostrRelay *relay)
{
    g_return_val_if_fail(GNOSTR_IS_POOL(self), FALSE);
    g_return_val_if_fail(GNOSTR_IS_RELAY(relay), FALSE);

    const gchar *url = gnostr_relay_get_url(relay);
    if (!url)
        return FALSE;

    /* Check if already present */
    if (find_relay_index(self, url) >= 0)
        return FALSE;

    /* Apply pool-wide NIP-42 AUTH handler if set (nostrc-kn38) */
    if (self->auth_handler)
        pool_apply_auth_handler(self, relay);

    g_list_store_append(self->relays, relay);
    watch_relay(self, relay);

    g_signal_emit(self, pool_signals[POOL_SIGNAL_RELAY_ADDED], 0, relay);
    g_debug("Added relay object: %s (total: %u)", url,
            g_list_model_get_n_items(G_LIST_MODEL(self->relays)));

    return TRUE;
}

gboolean
gnostr_pool_remove_relay(GNostrPool *self, const gchar *url)
{
    g_return_val_if_fail(GNOSTR_IS_POOL(self), FALSE);
    g_return_val_if_fail(url != NULL, FALSE);

    gint idx = find_relay_index(self, url);
    if (idx < 0)
        return FALSE;

    g_autoptr(GNostrRelay) relay = g_list_model_get_item(G_LIST_MODEL(self->relays), idx);

    /* Unwatch before removal; relay stays alive if other pools hold refs */
    unwatch_relay(self, relay);

    /* Remove from store (this unrefs the relay) */
    g_list_store_remove(self->relays, idx);

    g_signal_emit(self, pool_signals[POOL_SIGNAL_RELAY_REMOVED], 0, relay);
    g_debug("Removed relay: %s (remaining: %u)", url,
            g_list_model_get_n_items(G_LIST_MODEL(self->relays)));

    return TRUE;
}

GNostrRelay *
gnostr_pool_get_relay(GNostrPool *self, const gchar *url)
{
    g_return_val_if_fail(GNOSTR_IS_POOL(self), NULL);
    g_return_val_if_fail(url != NULL, NULL);

    gint idx = find_relay_index(self, url);
    if (idx < 0)
        return NULL;

    g_autoptr(GNostrRelay) relay = g_list_model_get_item(G_LIST_MODEL(self->relays), idx);
    return relay;
}

GListStore *
gnostr_pool_get_relays(GNostrPool *self)
{
    g_return_val_if_fail(GNOSTR_IS_POOL(self), NULL);
    return self->relays;
}

guint
gnostr_pool_get_relay_count(GNostrPool *self)
{
    g_return_val_if_fail(GNOSTR_IS_POOL(self), 0);
    return g_list_model_get_n_items(G_LIST_MODEL(self->relays));
}

void
gnostr_pool_sync_relays(GNostrPool *self, const gchar **urls, gsize url_count)
{
    g_return_if_fail(GNOSTR_IS_POOL(self));

    /* nostrc-kw9r: Make sync_relays additive (union) instead of destructive (exact match).
     * The shared query pool is synced before every query with that query's relay list.
     * Removing relays not in the current query causes constant connection churn as
     * different queries use different relay sets. Instead, accumulate all relays used
     * by any query and keep their connections alive for reuse.
     * 
     * For pools that need exact sync (e.g., user's main pool when settings change),
     * call gnostr_pool_clear() first, then sync_relays to get exact replacement. */

    /* Add relays that aren't already present */
    for (gsize i = 0; i < url_count; i++) {
        if (urls[i] && find_relay_index(self, urls[i]) < 0) {
            gnostr_pool_add_relay(self, urls[i]);
        }
    }
}

/* --- Async query implementation --- */

/* nostrc-snap: Relay snapshot entry — captured on main thread, read-only on
 * worker thread.  Prevents races with sync_relays() / add_relay() mutating
 * the GListStore concurrently (GListStore is NOT thread-safe). */
typedef struct {
    gchar *url;
    NostrRelay *core_relay;     /* borrowed from GNostrRelay (ref held below) */
    GNostrRelay *grelay_ref;    /* ref held to keep core_relay alive */
    gboolean connected;
} RelaySnapshotEntry;

static void
relay_snapshot_entry_free(gpointer p)
{
    RelaySnapshotEntry *e = p;
    if (!e) return;
    g_free(e->url);
    g_clear_object(&e->grelay_ref);
    g_free(e);
}

typedef struct {
    GNostrPool *pool;           /* weak ref */
    GPtrArray *results;         /* collected event JSON strings */
    GHashTable *seen_ids;       /* dedup set */
    /* nostrc-snap: Immutable relay list snapshot for worker thread */
    GPtrArray *relay_snapshots; /* RelaySnapshotEntry* (owned) */
    gchar **query_urls;         /* owned, NULL-terminated for worker-built snapshots */
    gsize n_query_urls;
    /* The pool's event sink and cache query when the query started, each a
     * reference of the query's own: replacing either on the pool cannot
     * destroy user data this worker is still calling (nostrc-flp7). */
    PoolHook *event_sink;       /* nullable */
    PoolHook *cache_query;      /* nullable */
} QueryAsyncData;

static void
query_async_data_free(QueryAsyncData *data)
{
    if (!data) return;
    g_clear_pointer(&data->seen_ids, g_hash_table_destroy);
    g_clear_pointer(&data->relay_snapshots, g_ptr_array_unref);
    g_clear_pointer(&data->query_urls, g_strfreev);
    g_clear_pointer(&data->event_sink, pool_hook_unref);
    g_clear_pointer(&data->cache_query, pool_hook_unref);
    /* NULL once handed to the GTask; still ours after an early return (a
     * cache hit or no relays), which used to leak it. */
    g_clear_pointer(&data->results, g_ptr_array_unref);
    g_free(data);
}

static GPtrArray *
relay_snapshots_new_from_urls(const gchar **urls, gsize url_count)
{
    GPtrArray *snapshots = g_ptr_array_new_with_free_func(relay_snapshot_entry_free);

    for (gsize i = 0; i < url_count; i++) {
        const gchar *url = urls[i];
        if (!url || *url == '\0')
            continue;

        GNostrRelay *grelay = gnostr_relay_new(url);
        if (!grelay)
            continue;

        RelaySnapshotEntry *entry = g_new0(RelaySnapshotEntry, 1);
        entry->url = g_strdup(url);
        entry->core_relay = gnostr_relay_get_core_relay(grelay);
        entry->grelay_ref = grelay; /* transfer owned ref */
        entry->connected = gnostr_relay_get_connected(grelay);
        g_ptr_array_add(snapshots, entry);
    }

    return snapshots;
}

/* nostrc-snap: Worker thread for async query.
 * Uses relay_snapshots (captured on main thread) instead of self->relays
 * to avoid racing with sync_relays() / add_relay() / disconnect_all()
 * that other features call on the shared pool from the main thread.
 * GListStore is NOT thread-safe — direct access caused 100+ commits of
 * broken NIP-66, follows, threads, and profile loading. */
static void
query_thread_func(GTask         *task,
                  gpointer       source_object,
                  gpointer       task_data,
                  GCancellable  *cancellable)
{
    QueryAsyncData *data = (QueryAsyncData *)task_data;
    NostrFilters *filters = g_object_get_data(G_OBJECT(task), "filters");

#define POOL_QUERY_DEBUG(...) g_debug(__VA_ARGS__)

    if (!data->relay_snapshots && data->query_urls) {
        data->relay_snapshots = relay_snapshots_new_from_urls((const gchar **)data->query_urls,
                                                              data->n_query_urls);
        POOL_QUERY_DEBUG("[POOL_QUERY] built %u relay snapshots from URL list on worker",
                         data->relay_snapshots ? data->relay_snapshots->len : 0);
    }

    /* Check local cache first — avoid network round-trip if data exists */
    if (data->cache_query && filters) {
        GPtrArray *cached = data->cache_query->func.cache_query(filters,
                                                                data->cache_query->user_data);
        if (cached && cached->len > 0) {
            POOL_QUERY_DEBUG("[POOL_QUERY] cache HIT — %u results, skipping network", cached->len);
            g_task_return_pointer(task, cached, (GDestroyNotify)g_ptr_array_unref);
            return;
        }
        POOL_QUERY_DEBUG("[POOL_QUERY] cache MISS (cached=%p len=%u)",
                         (void *)cached, cached ? cached->len : 0);
        if (cached) g_ptr_array_unref(cached);
    } else {
        POOL_QUERY_DEBUG("[POOL_QUERY] no cache func or no filters (cache=%p filters=%p)",
                         (void *)data->cache_query, (void *)filters);
    }

    /* nostrc-snap: Use snapshot captured on main thread, NOT self->relays */
    guint n_relays = data->relay_snapshots ? data->relay_snapshots->len : 0;
    POOL_QUERY_DEBUG("[POOL_QUERY] START: %u relays (snapshot), filters=%p (count=%zu)",
                     n_relays, (void *)filters, filters ? filters->count : 0);
    if (n_relays == 0) {
        POOL_QUERY_DEBUG("[POOL_QUERY] 0 relays - returning empty");
        g_task_return_pointer(task,
                              g_ptr_array_new_with_free_func(g_free),
                              (GDestroyNotify)g_ptr_array_unref);
        return;
    }

    /* Create subscriptions per relay */
    typedef struct {
        NostrRelay *core_relay;
        struct NostrSubscription *sub;
        gboolean eosed;
        gboolean eose_received;
    } RelaySubItem;

    GPtrArray *items = g_ptr_array_new();

    for (guint i = 0; i < n_relays; i++) {
        if (cancellable && g_cancellable_is_cancelled(cancellable))
            break;

        /* nostrc-snap: Read from immutable snapshot, not GListStore */
        RelaySnapshotEntry *snap = g_ptr_array_index(data->relay_snapshots, i);
        NostrRelay *core_relay = snap->core_relay;
        const gchar *url = snap->url;
        if (!url || !core_relay) continue;

        /* Connect the relay if not already connected.
         * nostr_relay_connect() returns immediately when relay->connection
         * is already set (e.g. connected by connect_all_async in another
         * thread, or shared via the relay registry).  Otherwise it blocks
         * on DNS + TLS + WS handshake — fine for a worker thread.
         * The connection persists on the real relay for future queries,
         * unlike the old temp-relay approach which created throwaway
         * connections every single query. */
        Error *conn_err = NULL;
        gint64 t0 = g_get_monotonic_time();
        POOL_QUERY_DEBUG("[POOL_QUERY] relay[%u] %s: connecting (connection=%p)...",
                         i, url, (void *)core_relay->connection);
        if (!nostr_relay_connect(core_relay, &conn_err)) {
            gint64 dt = g_get_monotonic_time() - t0;
            POOL_QUERY_DEBUG("[POOL_QUERY] relay[%u] %s: CONNECT FAILED after %lldms: %s",
                             i, url, (long long)(dt / 1000),
                             conn_err ? conn_err->message : "unknown");
            if (conn_err) free_error(conn_err);
            continue;
        }
        gint64 dt = g_get_monotonic_time() - t0;
        POOL_QUERY_DEBUG("[POOL_QUERY] relay[%u] %s: connected OK in %lldms",
                         i, url, (long long)(dt / 1000));

        struct NostrSubscription *sub = nostr_relay_prepare_subscription(core_relay, NULL, filters); /* ctx unused */
        if (!sub) {
            POOL_QUERY_DEBUG("[POOL_QUERY] relay[%u] %s: prepare_subscription FAILED (filters=%p count=%zu)",
                             i, url, (void *)filters, filters ? filters->count : 0);
            continue;
        }

        Error *fire_err = NULL;
        if (!nostr_subscription_fire(sub, &fire_err)) {
            POOL_QUERY_DEBUG("[POOL_QUERY] relay[%u] %s: FIRE FAILED: %s",
                             i, url, fire_err ? fire_err->message : "unknown");
            if (fire_err) free_error(fire_err);
            nostr_subscription_free(sub);
            continue;
        }

        POOL_QUERY_DEBUG("[POOL_QUERY] relay[%u] %s: subscription FIRED OK", i, url);
        RelaySubItem *item = g_new0(RelaySubItem, 1);
        item->core_relay = core_relay;
        item->sub = sub;
        g_ptr_array_add(items, item);
    }

    POOL_QUERY_DEBUG("[POOL_QUERY] %u active subscriptions across relays", items->len);
    if (items->len == 0) {
        POOL_QUERY_DEBUG("[POOL_QUERY] 0 subscriptions - returning %u results", data->results->len);
        g_ptr_array_unref(items);
        g_task_return_pointer(task,
                              g_steal_pointer(&data->results),
                              (GDestroyNotify)g_ptr_array_unref);
        return;
    }

    /* Timeout-audit: Event-driven EOSE-based query loop using go_select.
     *
     * Instead of polling channels with try_receive + g_usleep(10ms), we build
     * a go_select case array covering every subscription's events + eose
     * channels. go_select blocks until at least one channel has data, then
     * we greedy-drain all channels before blocking again.
     *
     * A 500ms select timeout handles cancellation checks and the 30s safety
     * timeout for misbehaving relays. */
    gint64 query_start = g_get_monotonic_time();
    const gint64 MAX_QUERY_TIME_US = 30 * G_USEC_PER_SEC; /* 30s safety timeout */
    g_debug("pool_query_thread: waiting for EOSE from %u relays", items->len);

    /* Pre-build select cases: 2 channels per relay (events + eose).
     * We rebuild each iteration to skip already-eosed relays. */
    const guint max_cases = items->len * 2;
    GoSelectCase *cases = g_new0(GoSelectCase, max_cases);
    void **recv_bufs = g_new0(void *, max_cases);
    /* nostrc-hmp: case->item mapping arrays. MUST be heap-allocated and
     * hoisted out of the loop — the previous per-iteration g_newa (alloca)
     * accumulated until function return; one iteration runs per received
     * event, so large queries overflowed the worker thread stack (guard-
     * page EXC_BAD_ACCESS crashes on pool-N threads). */
    guint *case_item_idx = g_new0(guint, max_cases);
    gboolean *case_is_eose = g_new0(gboolean, max_cases);

    for (;;) {
        if (cancellable && g_cancellable_is_cancelled(cancellable)) {
            g_debug("[POOL_QUERY] cancelled");
            break;
        }

        /* Safety timeout — don't hang forever if relays misbehave */
        if (g_get_monotonic_time() - query_start > MAX_QUERY_TIME_US) {
            g_debug("[POOL_QUERY] safety timeout after 30s");
            break;
        }

        /* Check for completion and build select cases for active relays */
        gboolean all_done = TRUE;
        size_t n_cases = 0;


        for (guint i = 0; i < items->len; i++) {
            RelaySubItem *item = g_ptr_array_index(items, i);
            if (!item || !item->sub || item->eosed) continue;

            /* Check if relay disconnected or subscription closed */
            if (nostr_subscription_is_closed(item->sub) ||
                !nostr_relay_is_connected(item->core_relay)) {
                item->eosed = TRUE;
                g_debug("[POOL_QUERY] relay[%u] %s", i,
                        nostr_subscription_is_closed(item->sub) ? "CLOSED" : "disconnected");
                continue;
            }

            all_done = FALSE;

            /* Add events channel case */
            GoChannel *ch_events = nostr_subscription_get_events_channel(item->sub);
            if (ch_events) {
                recv_bufs[n_cases] = NULL;
                cases[n_cases].op = GO_SELECT_RECEIVE;
                cases[n_cases].chan = ch_events;
                cases[n_cases].recv_buf = &recv_bufs[n_cases];
                case_item_idx[n_cases] = i;
                case_is_eose[n_cases] = FALSE;
                n_cases++;
            }

            /* Add eose channel case */
            GoChannel *ch_eose = nostr_subscription_get_eose_channel(item->sub);
            if (ch_eose) {
                recv_bufs[n_cases] = NULL;
                cases[n_cases].op = GO_SELECT_RECEIVE;
                cases[n_cases].chan = ch_eose;
                cases[n_cases].recv_buf = &recv_bufs[n_cases];
                case_item_idx[n_cases] = i;
                case_is_eose[n_cases] = TRUE;
                n_cases++;
            }
        }

        if (all_done) {
            g_debug("[POOL_QUERY] all relays done after %lldms, %u results",
                    (long long)((g_get_monotonic_time() - query_start) / 1000),
                    data->results->len);
            break;
        }

        /* Block until any channel fires (500ms timeout for cancellation checks) */
        GoSelectResult sel = { .selected_case = -1 };
        if (n_cases > 0) {
#ifdef GNOSTR_TESTING
            GNostrPoolSelectHook hook = atomic_load(&query_select_hook);
            sel = hook ? hook(cases, n_cases, 500) : go_select_timeout(cases, n_cases, 500);
#else
            sel = go_select_timeout(cases, n_cases, 500);
#endif
        }

        /* If select returned a specific case, handle the received value */
        if (sel.selected_case >= 0) {
            size_t sc = (size_t)sel.selected_case;
            guint idx = case_item_idx[sc];
            RelaySubItem *item = g_ptr_array_index(items, idx);

            if (case_is_eose[sc]) {
                /* EOSE received for this relay */
                if (item) {
                    item->eose_received = TRUE;
                    g_debug("[POOL_QUERY] relay[%u] EOSE after %lldms, %u results",
                            idx, (long long)((g_get_monotonic_time() - query_start) / 1000),
                            data->results->len);
                }
            } else if (recv_bufs[sc]) {
                /* Event received — process it */
                NostrEvent *ev = (NostrEvent *)recv_bufs[sc];
                char *eid = nostr_event_get_id(ev);
                if (eid && *eid && !g_hash_table_contains(data->seen_ids, eid)) {
                    g_hash_table_add(data->seen_ids, g_strdup(eid));
                    char *json = nostr_event_serialize(ev);
                    if (json)
                        g_ptr_array_add(data->results, json);
                }
                free(eid);
                nostr_event_free(ev);
            }
        }

        /* Greedy-drain ALL channels (events arrived on other relays too) */
        for (guint i = 0; i < items->len; i++) {
            RelaySubItem *item = g_ptr_array_index(items, i);
            if (!item || !item->sub || item->eosed) continue;

            /* Taking EOSE before the drain establishes that every stored EVENT
             * is already queued. Mark done only after delivering that queue. */
            GoChannel *ch_eose = nostr_subscription_get_eose_channel(item->sub);
            gboolean got_eose = item->eose_received ||
                (ch_eose && go_channel_try_receive(ch_eose, NULL) == 0);
            /* Drain events */
            GoChannel *ch_events = nostr_subscription_get_events_channel(item->sub);
            void *msg = NULL;
            while (ch_events && go_channel_try_receive(ch_events, &msg) == 0) {
                if (msg) {
                    NostrEvent *ev = (NostrEvent *)msg;
                    char *eid = nostr_event_get_id(ev);
                    if (eid && *eid && !g_hash_table_contains(data->seen_ids, eid)) {
                        g_hash_table_add(data->seen_ids, g_strdup(eid));
                        char *json = nostr_event_serialize(ev);
                        if (json)
                            g_ptr_array_add(data->results, json);
                    }
                    free(eid);
                    nostr_event_free(ev);
                }
                msg = NULL;
            }

            /* Check EOSE */
            if (got_eose) {
                item->eosed = TRUE;
                g_debug("[POOL_QUERY] relay[%u] EOSE after %lldms, %u results",
                        i, (long long)((g_get_monotonic_time() - query_start) / 1000),
                        data->results->len);
            }
        }
    }

    g_free(cases);
    g_free(recv_bufs);
    g_free(case_item_idx);
    g_free(case_is_eose);

    /* nostrc-blk1: Deliver results BEFORE subscription cleanup.
     * nostr_subscription_close/free can block waiting on lifecycle worker
     * wait groups, which would prevent g_task_return_pointer from ever
     * being called — causing 0 results delivered to the UI despite
     * events being received from relays. */

    /* 1. Persist fetched events via the event sink (e.g. nostrdb).
     * Build a copy of the JSON strings since the sink takes ownership. */
    if (data->event_sink && data->results->len > 0) {
        GPtrArray *copy = g_ptr_array_new_with_free_func(g_free);
        for (guint i = 0; i < data->results->len; i++) {
            const char *json = g_ptr_array_index(data->results, i);
            if (json)
                g_ptr_array_add(copy, g_strdup(json));
        }
        data->event_sink->func.event_sink(copy, data->event_sink->user_data);
    }

    /* 2. Return results to the caller immediately */
    g_debug("Query completed with %u results — returning before cleanup",
            data->results->len);
    POOL_QUERY_DEBUG("[POOL_QUERY] returning %u results to caller", data->results->len);
    g_task_return_pointer(task, data->results,
                          (GDestroyNotify)g_ptr_array_unref);
    data->results = NULL; /* ownership transferred to GTask */

    /* 3. Now do subscription cleanup — may block, but results already delivered */
    for (guint i = 0; i < items->len; i++) {
        RelaySubItem *item = g_ptr_array_index(items, i);
        if (!item) continue;
        if (item->sub) {
            nostr_subscription_close(item->sub, NULL);
            /* nostrc-ws2: Cancel subscription context + wait for lifecycle
             * worker BEFORE free.  Without this, subscription_destroy blocks
             * forever in go_wait_group_wait because the lifecycle thread is
             * stuck in go_channel_receive(done) waiting for context
             * cancellation that never comes — the relay is still alive.
             * This leaks GTask worker threads; after enough thread-view
             * opens/closes the GLib thread pool is exhausted and the entire
             * app appears frozen. */
            nostr_subscription_wait(item->sub);
            nostr_subscription_free(item->sub);
        }
        /* Relay is owned by the pool snapshot (grelay_ref keeps it alive).
         * Do NOT disconnect — connection persists for future queries. */
        g_free(item);
    }
    g_ptr_array_unref(items);
    POOL_QUERY_DEBUG("[POOL_QUERY] subscription cleanup done");
#undef POOL_QUERY_DEBUG
}

void
gnostr_pool_query_async(GNostrPool          *self,
                        NostrFilters         *filters,
                        GCancellable         *cancellable,
                        GAsyncReadyCallback   callback,
                        gpointer              user_data)
{
    g_return_if_fail(GNOSTR_IS_POOL(self));
    g_return_if_fail(filters != NULL);

    GTask *task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, gnostr_pool_query_async);
    /* nostrc-ns2k: Never discard results due to cancellation. The thread
     * checks cancellation itself and returns partial results. Without this,
     * g_task_propagate_pointer returns NULL + G_IO_ERROR_CANCELLED if the
     * GCancellable is cancelled, silently eating all collected events. */
    g_task_set_check_cancellable(task, FALSE);

    QueryAsyncData *data = g_new0(QueryAsyncData, 1);
    data->pool = self;
    data->results = g_ptr_array_new_with_free_func(g_free);
    data->seen_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    /* nostrc-snap: Snapshot relay list on main thread.
     *
     * CRITICAL FIX: The shared query pool's relay list is mutated by
     * sync_relays() from 29+ call sites across the codebase (NIP-66,
     * follows, threads, profiles, etc.).  Each feature overwrites the
     * list with its own relays before calling query_async().  Without
     * this snapshot, the worker thread reads self->relays (GListStore)
     * AFTER another feature has already replaced the relay list, causing
     * queries to run against the WRONG relays and return empty results.
     *
     * GListStore is also NOT thread-safe — concurrent access from the
     * worker thread and main thread is undefined behavior.
     *
     * By snapshotting here, each query gets its own immutable relay list
     * that cannot be trampled by subsequent sync_relays() calls. */
    data->relay_snapshots = g_ptr_array_new_with_free_func(relay_snapshot_entry_free);
    {
        guint n = g_list_model_get_n_items(G_LIST_MODEL(self->relays));
        for (guint i = 0; i < n; i++) {
            g_autoptr(GNostrRelay) grelay =
                g_list_model_get_item(G_LIST_MODEL(self->relays), i);
            RelaySnapshotEntry *entry = g_new0(RelaySnapshotEntry, 1);
            entry->url = g_strdup(gnostr_relay_get_url(grelay));
            entry->core_relay = gnostr_relay_get_core_relay(grelay);
            entry->grelay_ref = g_object_ref(grelay);
            entry->connected = gnostr_relay_get_connected(grelay);
            g_ptr_array_add(data->relay_snapshots, entry);
        }
        g_debug("pool_query_async: snapshot %u relays for worker thread", n);
    }

    /* Snapshot event sink and cache query for worker thread */
    data->event_sink = self->event_sink ? pool_hook_ref(self->event_sink) : NULL;
    data->cache_query = self->cache_query ? pool_hook_ref(self->cache_query) : NULL;

    g_task_set_task_data(task, data, (GDestroyNotify)query_async_data_free);

    /* nostrc-uaf3: Task takes ownership of filters so they survive for the
     * entire worker thread lifetime. Previously callers stashed filters on the
     * pool with g_object_set_data_full(pool, "qf", ...), but re-entrant calls
     * on the same pool replaced "qf" and freed the old filters while the worker
     * thread was still using them → heap-use-after-free in nostr_subscription_fire.
     * Now the GTask itself owns the filters via destroy notify. */
    g_object_set_data_full(G_OBJECT(task), "filters", filters,
                           (GDestroyNotify)nostr_filters_free);

    g_task_run_in_thread(task, query_thread_func);
    g_object_unref(task);
}

void
gnostr_pool_query_urls_async(GNostrPool          *self,
                             const gchar        **urls,
                             gsize                url_count,
                             NostrFilters         *filters,
                             GCancellable         *cancellable,
                             GAsyncReadyCallback   callback,
                             gpointer              user_data)
{
    g_return_if_fail(GNOSTR_IS_POOL(self));
    g_return_if_fail(filters != NULL);

    GTask *task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, gnostr_pool_query_urls_async);
    g_task_set_check_cancellable(task, FALSE);

    QueryAsyncData *data = g_new0(QueryAsyncData, 1);
    data->pool = self;
    data->results = g_ptr_array_new_with_free_func(g_free);
    data->seen_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    data->query_urls = g_new0(gchar *, url_count + 1);
    data->n_query_urls = url_count;
    for (gsize i = 0; i < url_count; i++)
        data->query_urls[i] = g_strdup(urls[i]);
    data->event_sink = self->event_sink ? pool_hook_ref(self->event_sink) : NULL;
    data->cache_query = self->cache_query ? pool_hook_ref(self->cache_query) : NULL;

    g_task_set_task_data(task, data, (GDestroyNotify)query_async_data_free);
    g_object_set_data_full(G_OBJECT(task), "filters", filters,
                           (GDestroyNotify)nostr_filters_free);

    g_task_run_in_thread(task, query_thread_func);
    g_object_unref(task);
}

GPtrArray *
gnostr_pool_query_finish(GNostrPool   *self,
                         GAsyncResult *result,
                         GError      **error)
{
    g_return_val_if_fail(GNOSTR_IS_POOL(self), NULL);
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);

    return g_task_propagate_pointer(G_TASK(result), error);
}

/* --- Connect All --- */

typedef struct {
    guint total;
    guint completed;
    guint succeeded;
    gboolean returned;  /* TRUE after g_task_return called (exactly once) */
} ConnectAllData;

static void
connect_one_relay_cb(GObject      *source,
                     GAsyncResult *result,
                     gpointer      user_data)
{
    GNostrRelay *relay = GNOSTR_RELAY(source);
    GTask *task = G_TASK(user_data);
    ConnectAllData *data = g_task_get_task_data(task);

    g_autoptr(GError) error = NULL;
    if (gnostr_relay_connect_finish(relay, result, &error)) {
        data->succeeded++;
    } else {
        /* nostrc-8mb8.1: Include relay URL in connect failure log */
        const char *url = gnostr_relay_get_url(relay);
        g_debug("[RELAY] connect_failed url=%s error=%s",
                url ? url : "?", error ? error->message : "unknown");
    }

    data->completed++;

    /* Return as soon as we have an answer:
     * - First successful connection → return TRUE immediately (fast startup).
     *   Remaining relays keep connecting in the background.
     * - All relays failed → return FALSE. */
    if (!data->returned) {
        if (data->succeeded > 0) {
            data->returned = TRUE;
            g_task_return_boolean(task, TRUE);
        } else if (data->completed >= data->total) {
            data->returned = TRUE;
            g_task_return_boolean(task, FALSE);
        }
    }

    /* Only unref when ALL callbacks have fired, regardless of when
     * we returned the result.  This keeps data alive for late arrivals. */
    if (data->completed >= data->total) {
        g_object_unref(task);
    }
}

void
gnostr_pool_connect_all_async(GNostrPool         *self,
                              GCancellable       *cancellable,
                              GAsyncReadyCallback callback,
                              gpointer            user_data)
{
    g_return_if_fail(GNOSTR_IS_POOL(self));

    GTask *task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, gnostr_pool_connect_all_async);

    guint n = g_list_model_get_n_items(G_LIST_MODEL(self->relays));
    if (n == 0) {
        g_task_return_boolean(task, TRUE);
        g_object_unref(task);
        return;
    }

    ConnectAllData *data = g_new0(ConnectAllData, 1);
    data->total = n;
    g_task_set_task_data(task, data, g_free);

    for (guint i = 0; i < n; i++) {
        g_autoptr(GNostrRelay) relay = g_list_model_get_item(G_LIST_MODEL(self->relays), i);
        gnostr_relay_connect_async(relay, cancellable, connect_one_relay_cb, task);
    }
}

gboolean
gnostr_pool_connect_all_finish(GNostrPool   *self,
                               GAsyncResult *result,
                               GError      **error)
{
    g_return_val_if_fail(GNOSTR_IS_POOL(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

    return g_task_propagate_boolean(G_TASK(result), error);
}

void
gnostr_pool_disconnect_all(GNostrPool *self)
{
    g_return_if_fail(GNOSTR_IS_POOL(self));

    /* Release relays — shared relays survive if other pools hold refs,
     * unshared relays finalize and disconnect immediately. */
    guint n = g_list_model_get_n_items(G_LIST_MODEL(self->relays));
    for (gint i = (gint)n - 1; i >= 0; i--) {
        g_autoptr(GNostrRelay) relay = g_list_model_get_item(G_LIST_MODEL(self->relays), i);
        unwatch_relay(self, relay);
        g_list_store_remove(self->relays, i);
    }
}

/* --- Subscription API (nostrc-wjlt) --- */

GNostrSubscription *
gnostr_pool_subscribe(GNostrPool   *self,
                      NostrFilters *filters,
                      GError      **error)
{
    g_return_val_if_fail(GNOSTR_IS_POOL(self), NULL);
    g_return_val_if_fail(filters != NULL, NULL);

    /* Find first connected relay */
    GNostrRelay *connected_relay = NULL;
    guint n = g_list_model_get_n_items(G_LIST_MODEL(self->relays));
    for (guint i = 0; i < n; i++) {
        g_autoptr(GNostrRelay) relay = g_list_model_get_item(G_LIST_MODEL(self->relays), i);
        if (gnostr_relay_get_connected(relay)) {
            connected_relay = relay;
            break;
        }
    }

    if (!connected_relay) {
        g_set_error_literal(error, NOSTR_ERROR, NOSTR_ERROR_CONNECTION_FAILED,
                            "no connected relay in pool");
        return NULL;
    }

    GNostrSubscription *sub = gnostr_subscription_new(connected_relay, filters);
    if (!sub) {
        g_set_error_literal(error, NOSTR_ERROR, NOSTR_ERROR_CONNECTION_FAILED,
                            "failed to create subscription");
        return NULL;
    }
    /* Gnostr's UI subscription: bounded, as before nostrc-dha5 made
     * lossless the default (its events are persisted by the NDB ingest). */
    gnostr_subscription_set_lossless(sub, FALSE);

    if (!gnostr_subscription_fire(sub, error)) {
        /* Detach filters before unref so caller retains ownership on failure (nostrc-aaf0) */
        gnostr_subscription_detach_filters(sub);
        g_object_unref(sub);
        return NULL;
    }

    g_debug("Pool subscribe: created subscription on %s",
            gnostr_relay_get_url(connected_relay));

    return sub;
}

/* --- Multi-Relay Subscription Implementation --- */

/**
 * Per-relay subscription tracker for multi-relay subscriptions.
 */
typedef struct {
    GNostrRelay        *relay;         /* weak ref */
    GNostrSubscription *subscription;  /* owned */
    gchar              *relay_url;     /* owned */
    gulong              event_handler_id;
    gulong              eose_handler_id;
    gulong              closed_handler_id;
} RelaySubTracker;

struct _GNostrPoolMultiSub {
    GNostrPool *pool;  /* weak ref */
    NostrFilters *filters;  /* owned */
    
    /* User callbacks */
    GNostrPoolMultiSubEventFunc event_func;
    GNostrPoolMultiSubEoseFunc eose_func;
    gpointer user_data;
    GDestroyNotify destroy;
    
    /* Per-relay subscription trackers */
    GPtrArray *relay_subs;  /* array of RelaySubTracker* */
    
    /* Track relay additions/removals */
    gulong relay_added_handler_id;
    gulong relay_state_changed_handler_id;
    
    gboolean closed;
};

static void
relay_sub_tracker_free(RelaySubTracker *tracker)
{
    if (!tracker) return;
    
    if (tracker->subscription) {
        /* Disconnect signal handlers */
        if (tracker->event_handler_id > 0)
            g_signal_handler_disconnect(tracker->subscription, tracker->event_handler_id);
        if (tracker->eose_handler_id > 0)
            g_signal_handler_disconnect(tracker->subscription, tracker->eose_handler_id);
        if (tracker->closed_handler_id > 0)
            g_signal_handler_disconnect(tracker->subscription, tracker->closed_handler_id);
        
        gnostr_subscription_close(tracker->subscription);
        g_object_unref(tracker->subscription);
    }
    
    g_free(tracker->relay_url);
    g_free(tracker);
}

static void
on_multi_sub_event(GNostrSubscription *sub,
                   const gchar        *event_json,
                   gpointer            user_data)
{
    RelaySubTracker *tracker = user_data;
    GNostrPoolMultiSub *multi_sub = g_object_get_data(G_OBJECT(sub), "multi-sub");
    
    if (!multi_sub || multi_sub->closed || !multi_sub->event_func)
        return;
    
    multi_sub->event_func(multi_sub, tracker->relay_url, event_json, multi_sub->user_data);
}

static void
on_multi_sub_eose(GNostrSubscription *sub,
                  gpointer            user_data)
{
    RelaySubTracker *tracker = user_data;
    GNostrPoolMultiSub *multi_sub = g_object_get_data(G_OBJECT(sub), "multi-sub");
    
    if (!multi_sub || multi_sub->closed || !multi_sub->eose_func)
        return;
    
    multi_sub->eose_func(multi_sub, tracker->relay_url, multi_sub->user_data);
}

static void
on_multi_sub_closed(GNostrSubscription *sub,
                    const gchar        *reason,
                    gpointer            user_data)
{
    RelaySubTracker *tracker = user_data;
    const gchar *relay_url = (tracker && tracker->relay_url) ? tracker->relay_url : "(unknown relay)";
    g_debug("Multi-sub: relay subscription closed for %s: %s",
            relay_url,
            reason ? reason : "(no reason)");
}

static gboolean
multi_sub_subscribe_to_relay(GNostrPoolMultiSub *multi_sub, GNostrRelay *relay)
{
    if (multi_sub->closed)
        return FALSE;
    
    if (!gnostr_relay_get_connected(relay))
        return FALSE;
    
    const gchar *url = gnostr_relay_get_url(relay);
    if (!url)
        return FALSE;
    
    /* Check if already subscribed to this relay */
    for (guint i = 0; i < multi_sub->relay_subs->len; i++) {
        RelaySubTracker *existing = g_ptr_array_index(multi_sub->relay_subs, i);
        if (g_strcmp0(existing->relay_url, url) == 0)
            return TRUE;  /* already subscribed */
    }
    
    /* Ensure relay is actually connected at the core level */
    NostrRelay *core_relay = gnostr_relay_get_core_relay(relay);
    if (!core_relay) {
        g_warning("Multi-sub: relay %s has no core relay", url);
        return FALSE;
    }
    
    /* Connect the core relay if not already connected */
    if (!nostr_relay_is_connected(core_relay)) {
        Error *conn_err = NULL;
        if (!nostr_relay_connect(core_relay, &conn_err)) {
            g_warning("Multi-sub: failed to connect relay %s: %s", url,
                      conn_err && conn_err->message ? conn_err->message : "unknown");
            if (conn_err) free_error(conn_err);
            return FALSE;
        }
        g_debug("Multi-sub: connected relay %s at core level", url);
    }
    
    /* Deep copy filters for this subscription (each subscription takes ownership) */
    NostrFilters *filters_copy = nostr_filters_new();
    if (!filters_copy) {
        g_warning("Multi-sub: failed to allocate filters for %s", url);
        return FALSE;
    }
    for (size_t i = 0; i < multi_sub->filters->count; i++) {
        NostrFilter *f = nostr_filter_copy(&multi_sub->filters->filters[i]);
        if (!f || !nostr_filters_add(filters_copy, f)) {
            if (f) nostr_filter_free(f);
            nostr_filters_free(filters_copy);
            g_warning("Multi-sub: failed to copy filter for %s", url);
            return FALSE;
        }
        nostr_filter_free(f); /* contents moved; free the zeroed shell */
    }
    
    /* Create subscription for this relay */
    g_autoptr(GError) error = NULL;
    GNostrSubscription *sub = gnostr_subscription_new(relay, filters_copy);
    if (!sub) {
        nostr_filters_free(filters_copy);
        g_warning("Multi-sub: failed to create subscription for %s", url);
        return FALSE;
    }
    
    /* Gnostr's UI subscriptions stay bounded (nostrc-dha5, see
     * gnostr_pool_subscribe()). */
    gnostr_subscription_set_lossless(sub, FALSE);

    /* Store multi-sub reference in subscription for callbacks */
    g_object_set_data(G_OBJECT(sub), "multi-sub", multi_sub);
    
    RelaySubTracker *tracker = g_new0(RelaySubTracker, 1);
    tracker->relay = relay;
    tracker->subscription = sub;
    tracker->relay_url = g_strdup(url);
    
    /* Connect signal handlers */
    tracker->event_handler_id = g_signal_connect(sub, "event",
                                                  G_CALLBACK(on_multi_sub_event), tracker);
    tracker->eose_handler_id = g_signal_connect(sub, "eose",
                                                 G_CALLBACK(on_multi_sub_eose), tracker);
    tracker->closed_handler_id = g_signal_connect(sub, "closed",
                                                   G_CALLBACK(on_multi_sub_closed), tracker);
    
    /* Fire the subscription */
    if (!gnostr_subscription_fire(sub, &error)) {
        g_warning("Multi-sub: failed to fire subscription on %s: %s",
                  url, error ? error->message : "unknown error");
        g_clear_error(&error);
        relay_sub_tracker_free(tracker);
        return FALSE;
    }
    
    g_ptr_array_add(multi_sub->relay_subs, tracker);
    g_warning("Multi-sub: subscribed to relay %s (total: %u)", url, multi_sub->relay_subs->len);
    
    return TRUE;
}

static void
on_multi_sub_relay_added(GNostrPool  *pool,
                         GNostrRelay *relay,
                         gpointer     user_data)
{
    GNostrPoolMultiSub *multi_sub = user_data;
    
    if (gnostr_relay_get_connected(relay)) {
        multi_sub_subscribe_to_relay(multi_sub, relay);
    }
}

static void
on_multi_sub_relay_state_changed(GNostrPool       *pool,
                                 GNostrRelay      *relay,
                                 GNostrRelayState  new_state,
                                 gpointer          user_data)
{
    GNostrPoolMultiSub *multi_sub = user_data;
    
    if (new_state == GNOSTR_RELAY_STATE_CONNECTED) {
        multi_sub_subscribe_to_relay(multi_sub, relay);
    }
}

GNostrPoolMultiSub *
gnostr_pool_subscribe_multi(GNostrPool                   *pool,
                            NostrFilters                 *filters,
                            GNostrPoolMultiSubEventFunc   event_func,
                            GNostrPoolMultiSubEoseFunc    eose_func,
                            gpointer                      user_data,
                            GDestroyNotify                destroy,
                            GError                      **error)
{
    g_return_val_if_fail(GNOSTR_IS_POOL(pool), NULL);
    g_return_val_if_fail(filters != NULL, NULL);
    g_return_val_if_fail(event_func != NULL, NULL);
    
    GNostrPoolMultiSub *multi_sub = g_new0(GNostrPoolMultiSub, 1);
    multi_sub->pool = pool;
    g_object_add_weak_pointer(G_OBJECT(pool), (gpointer *)&multi_sub->pool);
    
    /* Deep copy filters for multi-sub lifetime */
    multi_sub->filters = nostr_filters_new();
    if (!multi_sub->filters) {
        g_set_error_literal(error, NOSTR_ERROR, NOSTR_ERROR_CONNECTION_FAILED,
                            "failed to allocate filters");
        g_object_remove_weak_pointer(G_OBJECT(pool), (gpointer *)&multi_sub->pool);
        g_free(multi_sub);
        return NULL;
    }
    
    for (size_t i = 0; i < filters->count; i++) {
        NostrFilter *filter_copy = nostr_filter_copy(&filters->filters[i]);
        if (!filter_copy) {
            g_set_error_literal(error, NOSTR_ERROR, NOSTR_ERROR_CONNECTION_FAILED,
                                "failed to copy filter");
            nostr_filters_free(multi_sub->filters);
            g_free(multi_sub);
            return NULL;
        }
        bool added = nostr_filters_add(multi_sub->filters, filter_copy);
        nostr_filter_free(filter_copy); /* contents moved (or still owned) */
        if (!added) {
            g_set_error_literal(error, NOSTR_ERROR, NOSTR_ERROR_CONNECTION_FAILED,
                                "failed to add filter");
            nostr_filters_free(multi_sub->filters);
            g_free(multi_sub);
            return NULL;
        }
    }
    
    multi_sub->event_func = event_func;
    multi_sub->eose_func = eose_func;
    multi_sub->user_data = user_data;
    multi_sub->destroy = destroy;
    multi_sub->relay_subs = g_ptr_array_new_with_free_func((GDestroyNotify)relay_sub_tracker_free);
    multi_sub->closed = FALSE;
    
    /* Subscribe to all currently connected relays */
    guint n = g_list_model_get_n_items(G_LIST_MODEL(pool->relays));
    guint subscribed_count = 0;
    
    for (guint i = 0; i < n; i++) {
        g_autoptr(GNostrRelay) relay = g_list_model_get_item(G_LIST_MODEL(pool->relays), i);
        if (multi_sub_subscribe_to_relay(multi_sub, relay)) {
            subscribed_count++;
        }
    }
    
    if (subscribed_count == 0) {
        g_set_error_literal(error, NOSTR_ERROR, NOSTR_ERROR_CONNECTION_FAILED,
                            "no connected relays available for multi-subscription");
        gnostr_pool_multi_sub_close(multi_sub);
        return NULL;
    }
    
    /* Watch for new relay connections */
    multi_sub->relay_added_handler_id =
        g_signal_connect(pool, "relay-added",
                        G_CALLBACK(on_multi_sub_relay_added), multi_sub);
    multi_sub->relay_state_changed_handler_id =
        g_signal_connect(pool, "relay-state-changed",
                        G_CALLBACK(on_multi_sub_relay_state_changed), multi_sub);
    
    g_debug("Multi-sub: created with %u/%u relay subscriptions", subscribed_count, n);
    
    return multi_sub;
}

void
gnostr_pool_multi_sub_close(GNostrPoolMultiSub *multi_sub)
{
    if (!multi_sub)
        return;
    
    if (multi_sub->closed)
        return;
    
    multi_sub->closed = TRUE;
    
    /* Disconnect pool signal handlers */
    if (multi_sub->pool) {
        if (multi_sub->relay_added_handler_id > 0)
            g_signal_handler_disconnect(multi_sub->pool, multi_sub->relay_added_handler_id);
        if (multi_sub->relay_state_changed_handler_id > 0)
            g_signal_handler_disconnect(multi_sub->pool, multi_sub->relay_state_changed_handler_id);
        g_object_remove_weak_pointer(G_OBJECT(multi_sub->pool), (gpointer *)&multi_sub->pool);
        multi_sub->pool = NULL;
    }
    
    /* Close all relay subscriptions */
    if (multi_sub->relay_subs) {
        g_debug("Multi-sub: closing %u relay subscriptions", multi_sub->relay_subs->len);
        g_ptr_array_unref(multi_sub->relay_subs);
        multi_sub->relay_subs = NULL;
    }
    
    /* Clean up user data */
    if (multi_sub->destroy && multi_sub->user_data) {
        multi_sub->destroy(multi_sub->user_data);
        multi_sub->user_data = NULL;
    }
    
    /* Free filters */
    if (multi_sub->filters) {
        nostr_filters_free(multi_sub->filters);
        multi_sub->filters = NULL;
    }
    
    g_free(multi_sub);
}

guint
gnostr_pool_multi_sub_get_relay_count(GNostrPoolMultiSub *multi_sub)
{
    g_return_val_if_fail(multi_sub != NULL, 0);
    g_return_val_if_fail(!multi_sub->closed, 0);
    
    return multi_sub->relay_subs ? multi_sub->relay_subs->len : 0;
}

/* --- NIP-42 AUTH handler API (nostrc-kn38) --- */

void
gnostr_pool_set_auth_handler(GNostrPool              *self,
                              GNostrRelayAuthSignFunc   sign_func,
                              gpointer                 user_data,
                              GDestroyNotify            destroy)
{
    g_return_if_fail(GNOSTR_IS_POOL(self));

    /* The old handler's user data is destroyed once no relay holds it any
     * more: every relay given it keeps a reference until its handler is
     * replaced (below, for this pool's relays) or it is finalized. It used
     * to be destroyed here while relays still held the bare pointer
     * (nostrc-flp7). */
    PoolHook *old = self->auth_handler;
    self->auth_handler = NULL;
    if (sign_func) {
        self->auth_handler = pool_hook_new(user_data, destroy);
        self->auth_handler->func.auth_sign = sign_func;
    } else if (destroy && user_data) {
        destroy(user_data); /* nothing will call a cleared handler */
    }

    /* Apply to all existing relays */
    guint n = g_list_model_get_n_items(G_LIST_MODEL(self->relays));
    for (guint i = 0; i < n; i++) {
        g_autoptr(GNostrRelay) relay = g_list_model_get_item(G_LIST_MODEL(self->relays), i);
        pool_apply_auth_handler(self, relay);
    }
    pool_hook_unref(old);

    g_debug("NIP-42: auth handler %s for pool (%u relays)",
            sign_func ? "set" : "cleared", n);
}

/* --- Event Sink API --- */

void
gnostr_pool_set_event_sink(GNostrPool              *self,
                            GNostrPoolEventSinkFunc  sink_func,
                            gpointer                 user_data,
                            GDestroyNotify           destroy)
{
    g_return_if_fail(GNOSTR_IS_POOL(self));

    /* A query still running keeps the old sink until it finishes. */
    PoolHook *old = self->event_sink;
    self->event_sink = NULL;
    if (sink_func) {
        self->event_sink = pool_hook_new(user_data, destroy);
        self->event_sink->func.event_sink = sink_func;
    } else if (destroy && user_data) {
        destroy(user_data);
    }
    pool_hook_unref(old);
}

/* --- Cache Query API --- */

void
gnostr_pool_set_cache_query(GNostrPool                *self,
                             GNostrPoolCacheQueryFunc   query_func,
                             gpointer                  user_data,
                             GDestroyNotify             destroy)
{
    g_return_if_fail(GNOSTR_IS_POOL(self));

    /* A query still running keeps the old cache query until it finishes. */
    PoolHook *old = self->cache_query;
    self->cache_query = NULL;
    if (query_func) {
        self->cache_query = pool_hook_new(user_data, destroy);
        self->cache_query->func.cache_query = query_func;
    } else if (destroy && user_data) {
        destroy(user_data);
    }
    pool_hook_unref(old);
}
