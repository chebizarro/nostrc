/*
 * notify_subs.c — subscription driver implementation.
 *
 * Threading model:
 *   - One "connector" thread per home_relay, spawned by
 *     nostr_notify_subs_start(). Each connects with libnostr's
 *     `nostr_relay_new()` + `nostr_relay_connect()`, fires two subs (kinds
 *     9-12 and kind 1059 with `#p`), then waits on BOTH subscriptions'
 *     event channels at once (notify_pump: one go_select over the pair),
 *     so a quiet subscription never delays the other (nostrc-a16c).
 *   - The connector thread is the only place that touches its NostrRelay
 *     handle. On EVENT it captures the fields the main thread needs
 *     (id, kind, first h-tag) into a small POD, snapshots the current
 *     generation, and posts a g_main_context_invoke_full() callback that
 *     runs on the main thread's context.
 *   - The main thread's callback re-checks the generation (mismatch →
 *     drop), coalesces per (kind, thread-key), then builds and dispatches
 *     the GNotification.
 *
 * Suppression contract (§3.3 D5 revised, Finding 12):
 *   - Every callback that touches user-visible state re-checks the
 *     generation at every yield boundary. If `nsn_guard_check()` returns
 *     false, drop silently.
 */
#include "notify_subs.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <glib.h>

/* libnostr client API. Headers are in libnostr/include; the daemon links
 * against `nostr` (the client lib) built by libnostr's CMakeLists. */
#include "channel.h"
#include "context.h"
#include "error.h"
#include "nostr-event.h"
#include "nostr-filter.h"
#include "nostr-relay.h"
#include "nostr-subscription.h"
#include "nostr-tag.h"

#include "notify_gnotification.h"
#include "notify_pump.h"
#include "notify_sound.h"
#include "notify_unread.h"

/* The main context owns everything except the immutable guard pointer
 * read by the connector threads. Keep the dispatcher across stops: queued
 * events still reference it and will see a stale generation. */
typedef struct {
  GApplication *app;
  gchar account[65];
  NostrNotifySuppressGuard *guard;
  NostrNotifyPrefs prefs;
  GHashTable *live_ids;
  GHashTable *pending;
  GHashTable *seen;
  GQueue seen_order;  /* borrowed keys from seen */
} NotifyDispatcher;

typedef struct {
  NotifyDispatcher *dispatcher;
  gchar *id;
  GNotification *notification;
  guint64 generation;
  guint timer;
  guint count;
} NotifyBatch;

static void batch_free(gpointer data) {
  NotifyBatch *batch = data;
  if (batch->timer) g_source_remove(batch->timer);
  g_clear_object(&batch->notification);
  g_free(batch->id);
  g_free(batch);
}

static gboolean batch_send(gpointer data) {
  NotifyBatch *batch = data;
  NotifyDispatcher *disp = batch->dispatcher;
  batch->timer = 0;
  if (nsn_guard_check(disp->guard, batch->generation)) {
    if (batch->count > 1) {
      g_autofree gchar *summary = g_strdup_printf("%u new messages", batch->count);
      g_notification_set_body(batch->notification, summary);
    }
    g_application_send_notification(disp->app, batch->id, batch->notification);
    if (disp->prefs.sound) (void)nostr_notify_play_sound();
    g_hash_table_add(disp->live_ids, g_strdup(batch->id));
  }
  g_hash_table_remove(disp->pending, batch->id);
  return G_SOURCE_REMOVE;
}

/*
 * Per-connector state.
 */
typedef struct {
  NostrNotifySubsCtx *ctx;
  char url[512];
  NostrRelay *relay;
  GMutex relay_mu;  /* publishes the handle to stop; connector owns the ref */
  NostrSubscription *sub_groups;    /* kinds 9-12 */
  NostrSubscription *sub_dms;       /* kind 1059 with #p */
  pthread_t thread;
  _Atomic int stop;
  NotifyDispatcher *dispatcher;
} SubsConnector;

/*
 * Cross-thread event payload posted to the main context. All strings owned;
 * freed after dispatch.
 */
typedef struct {
  NotifyDispatcher *dispatcher;
  uint64_t generation_snapshot;
  int kind;
  char *event_id_hex; /* lowercase 64-char */
  char *h_tag;        /* NIP-29 only; NULL for DMs */
  char *content;      /* NIP-29 only; NULL for DMs */
  char *relay_url;    /* relay it arrived on: deep-link relay hint */
} DispatchedEvent;

static void dispatched_event_free(gpointer p) {
  DispatchedEvent *e = p;
  if (!e) return;
  g_free(e->event_id_hex);
  g_free(e->h_tag);
  g_free(e->content);
  g_free(e->relay_url);
  g_free(e);
}

/* ------------------------------------------------------------------- */
/* Main-thread dispatch                                                */
/* ------------------------------------------------------------------- */

static gboolean dispatch_on_main(gpointer user_data) {
  DispatchedEvent *ev = user_data;
  if (!ev || !ev->dispatcher || !ev->dispatcher->app) return G_SOURCE_REMOVE;

  /* Re-check the generation on the main thread. This is the last chance
   * before we side-effect. */
  if (!nsn_guard_check(ev->dispatcher->guard, ev->generation_snapshot))
    return G_SOURCE_REMOVE;

  NostrNotifyBuild build; memset(&build, 0, sizeof build);
  GNotification *n = NULL;

  if (ev->kind == 1059) {
    n = nostr_notify_build_dm(ev->event_id_hex, ev->relay_url, ev->dispatcher->account, &build);
  } else {
    /* NIP-29 preview. group_display_name is looked up from the daemon's
     * metadata cache — for v1 the cache is trivial and returns NULL, so
     * the title is "<h> · <relay host>" (still markup-safe). A cache MUST
     * be keyed by nostr_notify_group_key(relay_url, h): the same h on two
     * relays is two groups (nostrc-a33z). */
    n = nostr_notify_build_group(NULL, ev->h_tag, ev->event_id_hex, ev->kind,
                                 ev->content,
                                 ev->relay_url, ev->dispatcher->account, &build);
  }

  if (!n || !build.withdraw_id) {
    nostr_notify_build_dispose(&build);
    if (n) g_object_unref(n);
    return G_SOURCE_REMOVE;
  }

  NotifyDispatcher *disp = ev->dispatcher;
  if (!g_hash_table_contains(disp->seen, ev->event_id_hex)) {
    gchar *id = g_strdup(ev->event_id_hex);
    g_hash_table_add(disp->seen, id);
    g_queue_push_tail(&disp->seen_order, id);
    if (g_queue_get_length(&disp->seen_order) > 8192)
      g_hash_table_remove(disp->seen, g_queue_pop_head(&disp->seen_order));

    NotifyBatch *batch = g_hash_table_lookup(disp->pending, build.withdraw_id);
    if (!batch) {
      batch = g_new0(NotifyBatch, 1);
      batch->dispatcher = disp;
      batch->id = g_strdup(build.withdraw_id);
      batch->generation = ev->generation_snapshot;
      g_hash_table_insert(disp->pending, batch->id, batch);
      /* Fixed window, not a debounce: steady traffic cannot starve alerts. */
      batch->timer = g_timeout_add(1000, batch_send, batch);
    }
    g_set_object(&batch->notification, n);
    batch->count++;
    if (ev->kind == 1059) nostr_notify_unread_add((int64_t)time(NULL));
  }

  nostr_notify_build_dispose(&build);
  g_object_unref(n);
  return G_SOURCE_REMOVE;
}

/*
 * Withdraw every currently-live notification id. Called from the main
 * thread when GNostr claims its bus name (suppression edge).
 */
static void withdraw_all(GApplication *app, NotifyDispatcher *disp) {
  if (!app || !disp) return;
  g_hash_table_remove_all(disp->pending);
  GHashTableIter it;
  gpointer key, value;
  (void)value;
  g_hash_table_iter_init(&it, disp->live_ids);
  while (g_hash_table_iter_next(&it, &key, &value)) {
    g_application_withdraw_notification(app, (const char *)key);
  }
  g_hash_table_remove_all(disp->live_ids);

}

/* ------------------------------------------------------------------- */
/* Event extraction on the connector thread                            */
/* ------------------------------------------------------------------- */

/*
 * Extract an "h" tag value from an event. Returns a newly-allocated string
 * (caller frees) or NULL if no h tag is present.
 */
static char *event_first_h_tag(NostrEvent *ev) {
  if (!ev) return NULL;
  void *tags_opaque = nostr_event_get_tags(ev);
  if (!tags_opaque) return NULL;
  NostrTags *tags = (NostrTags *)tags_opaque;
  size_t n = nostr_tags_size(tags);
  for (size_t i = 0; i < n; i++) {
    NostrTag *t = nostr_tags_get(tags, i);
    if (!t) continue;
    const char *k = nostr_tag_get_key(t);
    if (k && strcmp(k, "h") == 0) {
      const char *v = nostr_tag_get_value(t);
      if (v && *v) return g_strdup(v);
    }
  }
  return NULL;
}

static bool hex64_ok(const char *s) {
  if (!s) return false;
  size_t n = strlen(s);
  if (n != 64) return false;
  for (size_t i = 0; i < 64; i++) {
    char c = s[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

/*
 * Handle one event from either subscription (connector thread): catch-up
 * guard, field extraction, generation snapshot, cursor, post to main.
 */
static void connector_on_event(void *user_data, size_t idx, void *item) {
  (void)idx;
  SubsConnector *c = user_data;
  NostrNotifySubsCtx *ctx = c->ctx;
  NostrEvent *ev = (NostrEvent *)item;

  int kind = nostr_event_get_kind(ev);
  char *eid = nostr_event_get_id(ev);
  const char *content = nostr_event_get_content(ev);
  /* Only forward valid hex event ids. Something rejected here is
   * malformed and should not surface as an obscure notification. */
  if (!hex64_ok(eid)) { free(eid); return; }

  char *h_tag = NULL;
  if (kind == 9 || kind == 10 || kind == 11 || kind == 12) {
    h_tag = event_first_h_tag(ev);
    /* Untagged kind-9/10/11/12 events are not in any group — drop. */
    if (!h_tag) { free(eid); return; }
  }

  /* Snapshot the generation on the connector thread. The main-thread
   * dispatch will re-check on delivery. This is the "at every yield
   * boundary" contract from the plan. */
  uint64_t gen = nsn_guard_current(c->dispatcher->guard);
  if (!nsn_guard_check(c->dispatcher->guard, gen)) {
    free(eid); g_free(h_tag); return;
  }

  DispatchedEvent *dev = g_new0(DispatchedEvent, 1);
  dev->dispatcher = c->dispatcher;
  dev->generation_snapshot = gen;
  dev->kind = kind;
  dev->event_id_hex = g_strdup(eid);
  dev->h_tag = h_tag; /* transferred */
  if (kind != 1059 && ctx->prefs.group_preview)
    dev->content = g_strdup(content ? content : "");
  dev->relay_url = g_strdup(c->url);
  free(eid);

  /* Always enqueue, never invoke inline from a connector. The lease,
   * notification state and withdrawal all belong to the main context. */
  g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, dispatch_on_main, dev,
                  dispatched_event_free);
}

/*
 * Connector thread: pull events off the subscription channels and post to
 * the main context.
 */
static void *connector_thread(void *arg) {
  SubsConnector *c = (SubsConnector *)arg;
  NostrNotifySubsCtx *ctx = c->ctx;

  Error *err = NULL;
  NostrRelay *relay = nostr_relay_new(NULL, c->url, &err);
  if (!relay) {
    fprintf(stderr, "nostr-notify: relay_new(%s): %s\n", c->url,
            (err && err->message) ? err->message : "?");
    if (err) free_error(err);
    return NULL;
  }
  if (!nostr_relay_connect(relay, &err)) {
    fprintf(stderr, "nostr-notify: connect(%s): %s\n", c->url,
            (err && err->message) ? err->message : "?");
    if (err) free_error(err);
    nostr_relay_unref(relay);
    return NULL;
  }
  g_mutex_lock(&c->relay_mu);
  c->relay = relay;
  g_mutex_unlock(&c->relay_mu);
  if (atomic_load(&c->stop))
    goto disconnect;

  /* Filter 1: NIP-29 kinds 9-12. Server-side h-tag filter would require
   * the daemon's cached group set; v1 subscribes broadly and drops on
   * the client side (matching the plan text's "group set discovered from
   * cached 39000-39003 metadata — minimal in-daemon cache"). */
  /* Only what the user asked for is subscribed to (notify_groups /
   * notify_dms): a disabled class costs no relay traffic at all. */
  if (ctx->prefs.notify_groups) {
    NostrFilters *f_groups = nostr_filters_new();
    NostrFilter *f = nostr_filter_new();
    const int kinds[] = {9, 10, 11, 12};
    nostr_filter_set_kinds(f, kinds, sizeof kinds / sizeof *kinds);
    /* Groundhog owns catch-up. Replaying stored events after a restart
     * or lease handoff would alert again for messages it already showed. */
    nostr_filter_set_limit_zero(f, true);
    nostr_filters_add(f_groups, f);
    c->sub_groups = nostr_subscription_new(c->relay, f_groups);
    if (!nostr_subscription_fire(c->sub_groups, &err)) {
      fprintf(stderr, "nostr-notify: sub_groups.fire: %s\n",
              (err && err->message) ? err->message : "?");
      if (err) { free_error(err); err = NULL; }
    }
  }

  /* Filter 2: NIP-17 kind 1059 with #p = user_pubkey. */
  if (ctx->prefs.notify_dms) {
    NostrFilters *f_dms = nostr_filters_new();
    NostrFilter *f = nostr_filter_new();
    int kind = 1059;
    nostr_filter_set_kinds(f, &kind, 1);
    nostr_filter_set_limit_zero(f, true);
    /* Tag filter: {"#p":[user_pubkey_hex]} */
    NostrTag *ptag = nostr_tag_new("p", ctx->user_pubkey_hex, NULL);
    NostrTags *tags = nostr_tags_new(1, ptag);
    nostr_filter_set_tags(f, tags);
    nostr_filters_add(f_dms, f);
    c->sub_dms = nostr_subscription_new(c->relay, f_dms);
    if (!nostr_subscription_fire(c->sub_dms, &err)) {
      fprintf(stderr, "nostr-notify: sub_dms.fire: %s\n",
              (err && err->message) ? err->message : "?");
      if (err) { free_error(err); err = NULL; }
    }
  }

  /* Wait on both subscription channels at once until told to stop (the
   * 1 s tick bounds stop latency; subs_stop also disconnects the relay,
   * which closes the channels). */
  GoChannel *chans[2] = {
    c->sub_groups ? nostr_subscription_get_events_channel(c->sub_groups) : NULL,
    c->sub_dms ? nostr_subscription_get_events_channel(c->sub_dms) : NULL,
  };
  (void)nsn_pump_run(chans, 2, &c->stop, 1000, connector_on_event, c);

  /* Teardown. Close subs, then relay. */
  if (c->sub_groups) {
    nostr_subscription_close(c->sub_groups, NULL);
    nostr_subscription_free(c->sub_groups);
    c->sub_groups = NULL;
  }
  if (c->sub_dms) {
    nostr_subscription_close(c->sub_dms, NULL);
    nostr_subscription_free(c->sub_dms);
    c->sub_dms = NULL;
  }
disconnect:
  g_mutex_lock(&c->relay_mu);
  c->relay = NULL;
  g_mutex_unlock(&c->relay_mu);
  nostr_relay_disconnect(relay);
  nostr_relay_unref(relay);
  return NULL;
}

/* ------------------------------------------------------------------- */
/* Public API                                                          */
/* ------------------------------------------------------------------- */

/*
 * A single opaque dispatcher owned by the daemon main. `subs.c` internal
 * holder; declared in the .c so headers stay ABI-light.
 */
static NotifyDispatcher *g_dispatcher = NULL;
static SubsConnector **g_connectors = NULL;
static size_t g_connectors_n = 0;

bool nostr_notify_subs_start(NostrNotifySubsCtx *ctx) {
  if (!ctx || !ctx->app || !ctx->guard) return false;
  if (!ctx->user_pubkey_hex[0]) {
    fprintf(stderr,
            "nostr-notify: no pubkey (signer idle); daemon will not "
            "subscribe.\n");
    return false;
  }

  if (ctx->mode == NSN_UPSTREAM_SESSION_RELAY) {
    fprintf(stderr,
            "nostr-notify: session_relay mode requires a Unix-socket ws "
            "client (libnostr today speaks ws://+wss:// only); falling "
            "back to home_relays direct.\n");
    ctx->mode = NSN_UPSTREAM_DIRECT;
  }

  if (!ctx->prefs.notify_groups && !ctx->prefs.notify_dms) {
    fprintf(stderr,
            "nostr-notify: notify_groups and notify_dms are both off; daemon "
            "will not subscribe.\n");
    return false;
  }

  if (ctx->home_relays_count == 0) {
    fprintf(stderr,
            "nostr-notify: no home_relays configured; daemon will not "
            "subscribe.\n");
    return false;
  }

  /* Reuse an existing dispatcher on restart — freeing it would break any
   * dispatch_on_main callbacks still queued from the previous run. */
  if (!g_dispatcher) {
    g_dispatcher = g_new0(NotifyDispatcher, 1);
    g_dispatcher->live_ids = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                   g_free, NULL);
    g_dispatcher->pending = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                  NULL, batch_free);
    g_dispatcher->seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  }
  g_dispatcher->app = ctx->app;
  g_dispatcher->guard = ctx->guard;
  g_dispatcher->prefs = ctx->prefs;
  g_strlcpy(g_dispatcher->account, ctx->user_pubkey_hex, sizeof g_dispatcher->account);

  g_connectors_n = ctx->home_relays_count;
  g_connectors = g_new0(SubsConnector *, g_connectors_n);
  for (size_t i = 0; i < g_connectors_n; i++) {
    SubsConnector *c = g_new0(SubsConnector, 1);
    g_mutex_init(&c->relay_mu);
    c->ctx = ctx;
    c->dispatcher = g_dispatcher;
    snprintf(c->url, sizeof c->url, "%s", ctx->home_relays[i]);
    if (pthread_create(&c->thread, NULL, connector_thread, c) != 0) {
      fprintf(stderr, "nostr-notify: pthread_create(%s): %s\n", c->url,
              strerror(errno));
      g_mutex_clear(&c->relay_mu);
      g_free(c);
      continue;
    }
    g_connectors[i] = c;
  }
  return true;
}

void nostr_notify_subs_stop(NostrNotifySubsCtx *ctx) {
  (void)ctx;
  if (!g_connectors) return;
  /* Signal each connector to stop, then join. Closing the subs from the
   * connector thread avoids racing with libnostr's callback machinery. */
  for (size_t i = 0; i < g_connectors_n; i++) {
    if (g_connectors[i]) atomic_store(&g_connectors[i]->stop, 1);
  }
  /* Nudge the connectors by disconnecting the relays — this unblocks any
   * in-flight go_channel_receive by closing the channel. Done from THIS
   * thread deliberately: nostr_relay_disconnect() is documented as
   * thread-safe. */
  for (size_t i = 0; i < g_connectors_n; i++) {
    SubsConnector *c = g_connectors[i];
    if (!c) continue;
    g_mutex_lock(&c->relay_mu);
    if (c->relay)
      nostr_relay_disconnect(c->relay);
    g_mutex_unlock(&c->relay_mu);
  }
  for (size_t i = 0; i < g_connectors_n; i++) {
    if (!g_connectors[i]) continue;
    pthread_join(g_connectors[i]->thread, NULL);
    g_mutex_clear(&g_connectors[i]->relay_mu);
    g_free(g_connectors[i]);
  }
  g_free(g_connectors);
  g_connectors = NULL;
  g_connectors_n = 0;

  if (g_dispatcher) {
    /* Withdraw first so the shell state matches the stopped daemon. */
    withdraw_all(g_dispatcher->app, g_dispatcher);
    /* Invalidate — do NOT free. Any dispatch_on_main callbacks still queued
     * on the default GMainContext (posted by the connector threads before
     * they were joined) may still dereference `ev->dispatcher`. Freeing
     * the struct here is a use-after-free (Oracle review Q4). Instead we
     * clear `app` so `dispatch_on_main`'s early-return on `!dispatcher->app`
     * drops any stragglers safely. The dispatcher is intentionally leaked
     * across the process lifetime — a small, bounded cost. */
    g_dispatcher->app = NULL;
  }
}
