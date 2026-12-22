#include "gh-agent-live-inbox.h"
#include "gh-account-controller.h"
#include "gh-account-relays.h"
#include "gh-agent-activity.h"
#include "gh-auth-policy.h"
#include "gh-identity.h"
#include "gh-nip17-inbox.h"
#include "gh-relay-deny-policy.h"
#include "nostr-event.h"
#include "nostr-filter.h"
#include "nostr-tag.h"

#include <string.h>

enum { LIVE_KIND = 21059, ROOT_KIND = 1201, QUEUE_LIMIT = 64,
       STREAM_LIMIT = 64, SEEN_LIMIT = 4096, RELAY_LIMIT = 16 };
#define LIVE_TTL (15 * G_USEC_PER_SEC)

typedef struct {
  GhRelayScope *scope;
  gchar *url;
  guint64 instance, epoch;
  gboolean ready, auth_required;
} Endpoint;

typedef struct {
  GWeakRef inbox;
  guint64 generation, epoch, endpoint, req_epoch;
  gint64 received;
  gchar *json;
  GCancellable *cancel;
} Job;

typedef struct {
  GhAgentActivityItem *item;
  GhAgentActivityEvent *winner; /* content erased as soon as hidden */
  GhAgentActivityEvent *anchor; /* identity and placement only */
  guint64 endpoint;
  gint64 deadline;
} Stream;

typedef struct {
  GSource source;
  GhAgentLiveInbox *inbox; /* source is owned by the inbox */
} DeadlineSource;

struct _GhAgentLiveInbox {
  GObject parent_instance;
  GhAccountController *accounts;
  GhAccountRelays *relays;
  GMainContext *context;
  GhAgentLiveInboxOptions options;
  guint64 generation, epoch, next_instance;
  gboolean enabled, healthy, rebuilding;
  gchar *pubkey;
  GPtrArray *endpoints;
  GQueue waiting;
  Job *running; /* async callback owns it */
  GHashTable *wrap_ids, *rumor_ids; /* text-free IDs -> receipt expiry */
  GHashTable *streams, *feeds;     /* room/author/root -> Stream; room -> weak feed */
  GSource *expiry;
  gint64 next_deadline;
};

G_DEFINE_FINAL_TYPE(GhAgentLiveInbox, gh_agent_live_inbox, G_TYPE_OBJECT)
static GParamSpec *healthy_prop;
static void pump(GhAgentLiveInbox *self);

static gint64
now(GhAgentLiveInbox *self)
{
  return self->options.now ? self->options.now(self->options.data) : g_get_real_time();
}

static gboolean
local_signer_current(GhAgentLiveInbox *self)
{
  return self->enabled && self->generation &&
    gh_account_controller_is_current(self->accounts, self->generation) &&
    gh_account_controller_get_active_backend(self->accounts) == GH_SIGNER_BACKEND_GROTTO &&
    gh_account_controller_can_call_signer(self->accounts);
}

static void
update_health(GhAgentLiveInbox *self)
{
  gboolean healthy = FALSE;
  for (guint i = 0; i < self->endpoints->len; i++)
    healthy |= ((Endpoint *)self->endpoints->pdata[i])->ready;
  healthy = healthy && !self->rebuilding && local_signer_current(self);
  if (healthy != self->healthy) {
    self->healthy = healthy;
    g_object_notify_by_pspec(G_OBJECT(self), healthy_prop);
  }
}

gboolean
gh_agent_live_inbox_is_healthy(GhAgentLiveInbox *self, guint64 generation)
{
  return self && self->healthy && generation == self->generation && local_signer_current(self);
}

GhAgentActivityMode
gh_agent_live_inbox_get_mode(GhAgentLiveInbox *self, guint64 generation, gboolean enabled)
{
  if (!generation || !enabled)
    return GH_AGENT_ACTIVITY_NONE;
  return gh_agent_live_inbox_is_healthy(self, generation) ?
    GH_AGENT_ACTIVITY_SUMMARY_LIVE : GH_AGENT_ACTIVITY_SUMMARY;
}

static void
weak_ref_free(GWeakRef *ref)
{
  g_weak_ref_clear(ref);
  g_free(ref);
}

static GListStore *
lookup_feed(GhAgentLiveInbox *self, const gchar *room)
{
  GWeakRef *ref = g_hash_table_lookup(self->feeds, room);
  return ref ? g_weak_ref_get(ref) : NULL;
}

static void
unpublish(GhAgentLiveInbox *self, Stream *stream)
{
  gh_agent_activity_item_replace_presentation(stream->item, NULL);
  if (stream->winner && stream->winner->content) {
    for (volatile gchar *p = stream->winner->content; *p; p++)
      *p = 0;
    g_clear_pointer(&stream->winner->content, g_free);
  }
  g_autoptr(GListStore) feed = lookup_feed(self, gh_agent_activity_item_get_room_key(stream->item));
  guint pos;
  if (feed && g_list_store_find(feed, stream->item, &pos))
    g_list_store_remove(feed, pos);
}

static void
stream_free(Stream *stream)
{
  g_object_unref(stream->item);
  gh_agent_activity_event_free(stream->winner);
  gh_agent_activity_event_free(stream->anchor);
  g_free(stream);
}

static void
expire(GhAgentLiveInbox *self, gint64 at)
{
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, self->streams);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Stream *stream = value;
    if (stream->deadline <= at) {
      unpublish(self, stream);
      g_hash_table_iter_remove(&iter);
    }
  }
}

static gboolean
deadline_prepare(GSource *source, gint *timeout)
{
  GhAgentLiveInbox *self = ((DeadlineSource *)source)->inbox;
  gint64 remaining = self->next_deadline - now(self);
  *timeout = remaining <= 0 ? 0 : (gint)MIN(1 + (remaining - 1) / 1000, G_MAXINT);
  return remaining <= 0;
}

static gboolean
deadline_check(GSource *source)
{
  gint timeout;
  return deadline_prepare(source, &timeout);
}

static void
stop_deadline(GhAgentLiveInbox *self)
{
  if (self->expiry) {
    g_source_destroy(self->expiry);
    g_clear_pointer(&self->expiry, g_source_unref);
  }
}

static void schedule_deadline(GhAgentLiveInbox *self);

static gboolean
deadline_dispatch(GSource *source, GSourceFunc callback, gpointer data)
{
  (void)callback;
  (void)data;
  g_autoptr(GhAgentLiveInbox) self = g_object_ref(((DeadlineSource *)source)->inbox);
  expire(self, now(self));
  schedule_deadline(self);
  return G_SOURCE_CONTINUE;
}

static GSourceFuncs deadline_funcs = {
  .prepare = deadline_prepare, .check = deadline_check, .dispatch = deadline_dispatch,
};

static void
schedule_deadline(GhAgentLiveInbox *self)
{
  if (!g_hash_table_size(self->streams)) {
    stop_deadline(self);
    return;
  }
  self->next_deadline = G_MAXINT64;
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, self->streams);
  while (g_hash_table_iter_next(&iter, NULL, &value))
    self->next_deadline = MIN(self->next_deadline, ((Stream *)value)->deadline);
  if (!self->expiry) {
    self->expiry = g_source_new(&deadline_funcs, sizeof(DeadlineSource));
    ((DeadlineSource *)self->expiry)->inbox = self;
    g_source_set_name(self->expiry, "Groundhog live activity expiry");
    g_source_attach(self->expiry, self->context);
  }
}

GListModel *
gh_agent_live_inbox_get_room_feed(GhAgentLiveInbox *self, const gchar *room_key)
{
  g_return_val_if_fail(GH_IS_AGENT_LIVE_INBOX(self) && room_key, NULL);
  expire(self, now(self));
  schedule_deadline(self);
  GListStore *feed = lookup_feed(self, room_key);
  if (feed)
    return G_LIST_MODEL(feed);

  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, self->feeds);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    g_autoptr(GObject) alive = g_weak_ref_get(value);
    if (!alive)
      g_hash_table_iter_remove(&iter);
  }
  feed = g_list_store_new(GH_TYPE_AGENT_ACTIVITY_ITEM);
  GWeakRef *ref = g_new0(GWeakRef, 1);
  g_weak_ref_init(ref, feed);
  g_hash_table_insert(self->feeds, g_strdup(room_key), ref);
  g_hash_table_iter_init(&iter, self->streams);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Stream *stream = value;
    if (stream->winner->content && g_str_equal(room_key, gh_agent_activity_item_get_room_key(stream->item)))
      g_list_store_append(feed, stream->item);
  }
  return G_LIST_MODEL(feed);
}

static gboolean
remember(GHashTable *ids, const gchar *id, gint64 deadline, gint64 at)
{
  gint64 *known = g_hash_table_lookup(ids, id);
  if (known && *known > at)
    return FALSE;
  if (g_hash_table_size(ids) >= SEEN_LIMIT) {
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, ids);
    while (g_hash_table_iter_next(&iter, NULL, &value))
      if (*(gint64 *)value <= at)
        g_hash_table_iter_remove(&iter);
    if (g_hash_table_size(ids) >= SEEN_LIMIT)
      return FALSE;
  }
  gint64 *expiry = g_new(gint64, 1);
  *expiry = deadline;
  g_hash_table_replace(ids, g_strdup(id), expiry);
  return TRUE;
}

static gint
compare_rank(const GhAgentActivityEvent *a, const GhAgentActivityEvent *b)
{
  if (a->version != b->version)
    return a->version > b->version ? 1 : -1;
  if (a->created_at != b->created_at)
    return a->created_at > b->created_at ? 1 : -1;
  return strcmp(a->event_id, b->event_id);
}

static gboolean
consistent(const GhAgentActivityEvent *a, const GhAgentActivityEvent *b)
{
  return g_str_equal(a->turn_id, b->turn_id) && g_str_equal(a->request_id, b->request_id) &&
    g_str_equal(a->item_id, b->item_id);
}

static void
set_anchor(Stream *stream, const GhAgentActivityEvent *event)
{
  gh_agent_activity_event_free(stream->anchor);
  GhAgentActivityEvent *anchor = stream->anchor = g_new0(GhAgentActivityEvent, 1);
  anchor->kind = event->kind;
  anchor->event_id = g_strdup(event->event_id);
  anchor->root_id = g_strdup(event->root_id);
  anchor->turn_id = g_strdup(event->turn_id);
  anchor->request_id = g_strdup(event->request_id);
  anchor->created_at = event->created_at;
  anchor->wire_seq = event->wire_seq;
}

static void
admit(GhAgentLiveInbox *self, const Job *job, GhAgentActivityEvent *incoming)
{
  g_autoptr(GhAgentActivityEvent) event = incoming;
  gint64 at = now(self);
  gint64 wire_expiry = MIN(event->live_until.value, G_MAXINT64 / G_USEC_PER_SEC) * G_USEC_PER_SEC;
  gint64 deadline = MIN(wire_expiry, job->received + LIVE_TTL);
  if (deadline <= at || !remember(self->rumor_ids, event->event_id, wire_expiry, at))
    return;
  expire(self, at);
  g_autofree gchar *key = g_strjoin("/", event->room_key, event->author, event->root_id, NULL);
  Stream *stream = g_hash_table_lookup(self->streams, key);
  gboolean compatible = !stream || consistent(event, stream->winner);
  gboolean root = event->kind == ROOT_KIND;
  if (!compatible && (!root || stream->anchor->kind == ROOT_KIND))
    return;
  if (!stream) {
    if (g_hash_table_size(self->streams) == STREAM_LIMIT)
      return;
    stream = g_new0(Stream, 1);
    stream->item = gh_agent_activity_item_new(GH_AGENT_ACTIVITY_NIP17,
      event->room_key, event->author, event->root_id);
    g_hash_table_insert(self->streams, g_steal_pointer(&key), stream);
  }
  /* A real root owns placement and can disqualify an inconsistent orphan.
   * Until it arrives, the earliest compatible snapshot supplies placement. */
  gboolean reanchor = !stream->anchor || root || (stream->anchor->kind != ROOT_KIND &&
    (event->created_at < stream->anchor->created_at ||
     (event->created_at == stream->anchor->created_at &&
      strcmp(event->event_id, stream->anchor->event_id) < 0)));
  if (reanchor)
    set_anchor(stream, event);
  if (!stream->winner || !compatible || compare_rank(event, stream->winner) > 0) {
    gh_agent_activity_event_free(stream->winner);
    stream->winner = g_steal_pointer(&event);
    stream->deadline = deadline;
    stream->endpoint = job->endpoint;
  } else if (!reanchor) {
    return;
  }
  schedule_deadline(self);
  if (stream->winner->state == GH_AGENT_ACTIVITY_DONE || !stream->winner->content) {
    unpublish(self, stream);
    return;
  }
  GhAgentActivityPresentation *p = gh_agent_activity_presentation_new(stream->anchor, stream->winner);
  p->live_deadline = stream->deadline;
  gh_agent_activity_item_replace_presentation(stream->item, p);
  g_autoptr(GListStore) feed = lookup_feed(self, gh_agent_activity_item_get_room_key(stream->item));
  if (feed && !g_list_store_find(feed, stream->item, NULL))
    g_list_store_append(feed, stream->item);
}

static Endpoint *
find_endpoint(GhAgentLiveInbox *self, guint64 instance)
{
  for (guint i = 0; i < self->endpoints->len; i++) {
    Endpoint *endpoint = self->endpoints->pdata[i];
    if (endpoint->instance == instance)
      return endpoint;
  }
  return NULL;
}

static gboolean
job_current(GhAgentLiveInbox *self, const Job *job)
{
  Endpoint *endpoint = find_endpoint(self, job->endpoint);
  return self->epoch == job->epoch && job->generation == self->generation &&
    local_signer_current(self) && endpoint && endpoint->ready && endpoint->epoch == job->req_epoch;
}

static void
job_free(Job *job)
{
  g_weak_ref_clear(&job->inbox);
  g_clear_object(&job->cancel);
  g_free(job->json);
  g_free(job);
}

static void
unwrapped(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  Job *job = data;
  g_autoptr(GhAgentLiveInbox) self = g_weak_ref_get(&job->inbox);
  g_autoptr(GhAgentActivityEvent) event = gh_nip17_unwrap_live_finish(result, NULL);
  if (self) {
    self->running = NULL;
    if (event && job_current(self, job))
      admit(self, job, g_steal_pointer(&event));
    pump(self);
  }
  job_free(job);
}

static void
pump(GhAgentLiveInbox *self)
{
  if (self->running || self->rebuilding)
    return;
  Job *job;
  while ((job = g_queue_pop_head(&self->waiting))) {
    if (!job_current(self, job) || job->received + LIVE_TTL <= now(self)) {
      job_free(job);
      continue;
    }
    self->running = job;
    job->cancel = g_cancellable_new();
    gh_nip17_unwrap_live_async(self->accounts, job->json, job->cancel, unwrapped, job);
    g_clear_pointer(&job->json, g_free);
    break;
  }
}

static gboolean
addressed(const gchar *json, const gchar *pubkey)
{
  NostrEvent *event = nostr_event_new();
  gboolean valid = event && nostr_event_deserialize_signed(event, json, NULL) == NOSTR_EVENT_VALIDATION_OK &&
    nostr_event_get_kind(event) == LIVE_KIND;
  guint recipients = 0;
  NostrTags *tags = valid ? nostr_event_get_tags(event) : NULL;
  for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    if (g_strcmp0(nostr_tag_get(tag, 0), "p") == 0) {
      recipients++;
      valid &= g_strcmp0(nostr_tag_get(tag, 1), pubkey) == 0;
    }
  }
  if (event)
    nostr_event_free(event);
  return valid && recipients == 1;
}

static void
lose_endpoint(GhAgentLiveInbox *self, Endpoint *endpoint)
{
  endpoint->ready = FALSE;
  endpoint->epoch++;
  update_health(self);
  if (self->running && self->running->endpoint == endpoint->instance)
    g_cancellable_cancel(self->running->cancel);
  for (GList *link = self->waiting.head, *next; link; link = next) {
    next = link->next;
    Job *job = link->data;
    if (job->endpoint == endpoint->instance) {
      g_queue_delete_link(&self->waiting, link);
      job_free(job);
    }
  }
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, self->streams);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Stream *stream = value;
    if (!self->healthy || stream->endpoint == endpoint->instance)
      unpublish(self, stream); /* IDs and rank survive, text does not */
  }
}

static void
received(GhRelayScope *scope, const GhRelayUpdate *update, gpointer data)
{
  g_autoptr(GhAgentLiveInbox) self = g_object_ref(data);
  if (!local_signer_current(self) || self->rebuilding)
    return;
  Endpoint *endpoint = NULL;
  for (guint i = 0; i < self->endpoints->len; i++) {
    Endpoint *e = self->endpoints->pdata[i];
    if (e->scope == scope && !g_strcmp0(e->url, update->url)) {
      endpoint = e;
      break;
    }
  }
  if (!endpoint)
    return;
  switch (update->notice) {
  case GH_RELAY_NOTICE_CLOSED:
    endpoint->auth_required |= update->auth_retry_pending;
    lose_endpoint(self, endpoint);
    break;
  case GH_RELAY_NOTICE_DISCONNECTED:
    endpoint->auth_required = FALSE;
    G_GNUC_FALLTHROUGH;
  case GH_RELAY_NOTICE_ERROR:
  case GH_RELAY_NOTICE_AUTH_REFUSED:
    lose_endpoint(self, endpoint);
    break;
  case GH_RELAY_NOTICE_EOSE:
    if (!update->incomplete && (!endpoint->auth_required || update->authenticated)) {
      endpoint->ready = TRUE;
      update_health(self);
    }
    break;
  case GH_RELAY_NOTICE_EVENT: {
    if (!endpoint->ready || update->backfill || update->stored || !update->event_id ||
        !update->event_json || strlen(update->event_json) > GH_NIP17_MAX_WRAP_JSON ||
        self->waiting.length >= QUEUE_LIMIT || !addressed(update->event_json, self->pubkey))
      break;
    gint64 at = now(self);
    if (!remember(self->wrap_ids, update->event_id, at + LIVE_TTL, at))
      break;
    Job *job = g_new0(Job, 1);
    g_weak_ref_init(&job->inbox, self);
    job->generation = self->generation;
    job->epoch = self->epoch;
    job->endpoint = endpoint->instance;
    job->req_epoch = endpoint->epoch;
    job->received = at;
    job->json = g_strdup(update->event_json);
    g_queue_push_tail(&self->waiting, job);
    pump(self);
    break;
  }
  case GH_RELAY_NOTICE_AUTH: /* challenge alone does not invalidate a REQ */
  case GH_RELAY_NOTICE_OK:   /* only the next eligible EOSE changes readiness */
  case GH_RELAY_NOTICE_RELAY_NOTICE:
    break;
  }
}

static void
endpoint_free(Endpoint *endpoint)
{
  gh_relay_scope_cancel(endpoint->scope);
  gh_relay_scope_unref(endpoint->scope);
  g_free(endpoint->url);
  g_free(endpoint);
}

static void
reset(GhAgentLiveInbox *self)
{
  self->epoch++;
  self->rebuilding = TRUE;
  update_health(self);
  if (self->running)
    g_cancellable_cancel(self->running->cancel);
  g_queue_clear_full(&self->waiting, (GDestroyNotify)job_free);
  g_ptr_array_set_size(self->endpoints, 0);
  g_hash_table_remove_all(self->wrap_ids);
  g_hash_table_remove_all(self->rumor_ids);
  stop_deadline(self);
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, self->streams);
  while (g_hash_table_iter_next(&iter, NULL, &value))
    unpublish(self, value);
  g_hash_table_remove_all(self->streams);
  g_clear_pointer(&self->pubkey, g_free);
}

static NostrFilters *
live_filter(const gchar *pubkey)
{
  int kind = LIVE_KIND;
  NostrFilter *filter = nostr_filter_new();
  nostr_filter_set_kinds(filter, &kind, 1);
  nostr_filter_tags_append(filter, "p", pubkey, NULL);
  nostr_filter_set_limit_zero(filter, TRUE);
  NostrFilters *filters = nostr_filters_new();
  gboolean added = nostr_filters_add(filters, filter);
  nostr_filter_free(filter);
  if (!added) {
    nostr_filters_free(filters);
    return NULL;
  }
  return filters;
}

static GPtrArray *
wanted(GhAgentLiveInbox *self)
{
  GPtrArray *urls = g_ptr_array_new_with_free_func(g_free);
  if (!local_signer_current(self) || gh_account_relays_get_generation(self->relays) != self->generation)
    return urls;
  const gchar *const *inbox = gh_account_relays_get_inbox_relays(self->relays);
  for (guint i = 0; inbox && inbox[i] && urls->len < RELAY_LIMIT; i++)
    if (gh_relay_url_validate(inbox[i], NULL) &&
        gh_relay_deny_policy_check(self->generation, inbox[i], FALSE, NULL) &&
        !g_ptr_array_find_with_equal_func(urls, inbox[i], g_str_equal, NULL))
      g_ptr_array_add(urls, g_strdup(inbox[i]));
  return urls;
}

static void
rebuild(GhAgentLiveInbox *self, gboolean force)
{
  g_autoptr(GPtrArray) urls = wanted(self);
  if (!force && self->endpoints->len == urls->len) {
    gboolean same = TRUE;
    for (guint i = 0; i < self->endpoints->len; i++) {
      Endpoint *endpoint = self->endpoints->pdata[i];
      same &= g_ptr_array_find_with_equal_func(urls, endpoint->url, g_str_equal, NULL);
    }
    if (same)
      return;
  }
  reset(self);
  self->pubkey = urls->len ? gh_identity_pubkey_hex(gh_account_controller_get_active_npub(self->accounts)) : NULL;
  GhAuthPolicy *policy = self->pubkey ? gh_auth_policy_get_for_accounts(self->accounts) : NULL;
  for (guint i = 0; policy && i < urls->len; i++) {
    NostrFilters *filters = live_filter(self->pubkey);
    if (!filters)
      break;
    Endpoint *endpoint = g_new0(Endpoint, 1);
    endpoint->instance = ++self->next_instance;
    endpoint->url = g_strdup(urls->pdata[i]);
    endpoint->scope = self->options.transport ?
      gh_relay_scope_new_with_transport(self->generation, filters, self->options.transport,
                                        self->options.data, received, self) :
      gh_relay_scope_new(self->generation, filters, received, self);
    if (self->options.transport && self->options.auth)
      gh_relay_scope_set_auth_transport(endpoint->scope, self->options.auth);
    gh_relay_scope_set_live_only(endpoint->scope);
    if (gh_relay_scope_add_url(endpoint->scope, endpoint->url, NULL) &&
        gh_auth_policy_apply_scope(policy, endpoint->scope, GH_AUTH_PURPOSE_OWN_INBOX_READ,
                                   endpoint->url, NULL))
      g_ptr_array_add(self->endpoints, endpoint);
    else
      endpoint_free(endpoint);
  }
  self->rebuilding = FALSE;
  for (guint i = 0; i < self->endpoints->len; i++)
    gh_relay_scope_start(((Endpoint *)self->endpoints->pdata[i])->scope);
}

void
gh_agent_live_inbox_bind(GhAgentLiveInbox *self, guint64 generation, gboolean enabled)
{
  if (self->generation == generation && self->enabled == enabled)
    return;
  self->generation = generation;
  self->enabled = enabled;
  rebuild(self, TRUE);
}

void
gh_agent_live_inbox_network_changed(GhAgentLiveInbox *self)
{
  rebuild(self, TRUE);
}

static void
account_or_relays_changed(GObject *object, gpointer data)
{
  (void)object;
  rebuild(data, FALSE);
}

static void
policy_changed(GObject *object, gpointer data)
{
  (void)object;
  gh_agent_live_inbox_network_changed(data);
}

static void
get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  GhAgentLiveInbox *self = GH_AGENT_LIVE_INBOX(object);
  if (pspec == healthy_prop)
    g_value_set_boolean(value, gh_agent_live_inbox_is_healthy(self, self->generation));
  else
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}

static void
dispose(GObject *object)
{
  GhAgentLiveInbox *self = GH_AGENT_LIVE_INBOX(object);
  if (self->accounts) {
    g_signal_handlers_disconnect_by_data(self->accounts, self);
    g_signal_handlers_disconnect_by_data(self->relays, self);
    g_signal_handlers_disconnect_by_data(gh_relay_deny_policy_get_default(), self);
    self->enabled = FALSE;
    reset(self);
    g_clear_object(&self->accounts);
    g_clear_object(&self->relays);
  }
  G_OBJECT_CLASS(gh_agent_live_inbox_parent_class)->dispose(object);
}

static void
finalize(GObject *object)
{
  GhAgentLiveInbox *self = GH_AGENT_LIVE_INBOX(object);
  g_ptr_array_unref(self->endpoints);
  g_hash_table_unref(self->wrap_ids);
  g_hash_table_unref(self->rumor_ids);
  g_hash_table_unref(self->streams);
  g_hash_table_unref(self->feeds);
  g_main_context_unref(self->context);
  G_OBJECT_CLASS(gh_agent_live_inbox_parent_class)->finalize(object);
}

static void
gh_agent_live_inbox_class_init(GhAgentLiveInboxClass *klass)
{
  GObjectClass *object = G_OBJECT_CLASS(klass);
  object->get_property = get_property;
  object->dispose = dispose;
  object->finalize = finalize;
  healthy_prop = g_param_spec_boolean("healthy", NULL, NULL, FALSE,
                                      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  g_object_class_install_property(object, 1, healthy_prop);
}

static void
gh_agent_live_inbox_init(GhAgentLiveInbox *self)
{
  self->context = g_main_context_ref_thread_default();
  self->endpoints = g_ptr_array_new_with_free_func((GDestroyNotify)endpoint_free);
  self->wrap_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  self->rumor_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  self->streams = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)stream_free);
  self->feeds = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)weak_ref_free);
}

GhAgentLiveInbox *
gh_agent_live_inbox_new(GhAccountController *accounts, GhAccountRelays *relays,
                        const GhAgentLiveInboxOptions *options)
{
  GhAgentLiveInbox *self = g_object_new(GH_TYPE_AGENT_LIVE_INBOX, NULL);
  self->accounts = g_object_ref(accounts);
  self->relays = g_object_ref(relays);
  if (options)
    self->options = *options;
  g_signal_connect(accounts, "changed", G_CALLBACK(account_or_relays_changed), self);
  g_signal_connect(relays, "changed", G_CALLBACK(account_or_relays_changed), self);
  g_signal_connect(gh_relay_deny_policy_get_default(), "changed", G_CALLBACK(policy_changed), self);
  return self;
}
