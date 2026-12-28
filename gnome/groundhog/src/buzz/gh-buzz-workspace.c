#include "gh-buzz-presence.h"
#include "gh-buzz-read-state.h"
#include "gh-buzz-workspace-private.h"
#include "gh-buzz-dm.h"

#include "gh-auth-policy.h"
#include "gh-identity.h"
#include "gh-nip11.h"
#include "gh-buzz-media.h"
#include "gh-relay-auth.h"
#include "gh-relay-auth-refusal.h"
#include "gh-clock.h"
#include "gh-relay-deny-policy.h"
#include <nostr-filter.h>
#include <nostr-kinds.h>
#include <json-glib/json-glib.h>

#define PROFILE_BATCH 8
#define PROFILE_EPOCH_LIMIT 256
#define PROFILE_BYTES 4096
#define CATALOG_CAP (GH_NIP29_SERVICE_PAGE_LIMIT * GH_NIP29_SERVICE_MAX_PAGES)

G_DEFINE_AUTOPTR_CLEANUP_FUNC(NostrEvent, nostr_event_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(GhRelayScope, gh_relay_scope_unref)

struct _GhBuzzChannelItem {
  GObject parent_instance;
  GhBuzzChannel metadata;
  NostrEvent *event; /* owns the strings in metadata */
  GhNip29Room *room;
};
G_DEFINE_FINAL_TYPE(GhBuzzChannelItem, gh_buzz_channel_item, G_TYPE_OBJECT)

static void
gh_buzz_channel_item_finalize(GObject *object)
{
  GhBuzzChannelItem *item = GH_BUZZ_CHANNEL_ITEM(object);
  nostr_event_free(item->event);
  g_clear_object(&item->room);
  G_OBJECT_CLASS(gh_buzz_channel_item_parent_class)->finalize(object);
}

static void gh_buzz_channel_item_class_init(GhBuzzChannelItemClass *klass)
{
  G_OBJECT_CLASS(klass)->finalize = gh_buzz_channel_item_finalize;
}
static void gh_buzz_channel_item_init(GhBuzzChannelItem *self) { (void)self; }

const GhBuzzChannel *gh_buzz_channel_item_get_metadata(GhBuzzChannelItem *self)
{
  return &self->metadata;
}

GhNip29Room *gh_buzz_channel_item_dup_room(GhBuzzChannelItem *self)
{
  return self->room && gh_nip29_room_get_buzz_access(self->room) ? g_object_ref(self->room) : NULL;
}

struct _GhBuzzMember {
  GObject parent_instance;
  gchar *pubkey, *role;
};
G_DEFINE_FINAL_TYPE(GhBuzzMember, gh_buzz_member, G_TYPE_OBJECT)
static void gh_buzz_member_finalize(GObject *object)
{
  GhBuzzMember *item = GH_BUZZ_MEMBER(object);
  g_free(item->pubkey);
  g_free(item->role);
  G_OBJECT_CLASS(gh_buzz_member_parent_class)->finalize(object);
}
static void gh_buzz_member_class_init(GhBuzzMemberClass *klass)
{
  G_OBJECT_CLASS(klass)->finalize = gh_buzz_member_finalize;
}
static void gh_buzz_member_init(GhBuzzMember *self) { (void)self; }
const gchar *gh_buzz_member_get_pubkey(GhBuzzMember *self) { return self->pubkey; }
const gchar *gh_buzz_member_get_role(GhBuzzMember *self) { return self->role; }

typedef struct {
  gint64 at, removal_at;
  gchar *id, *wire;
  gboolean dm;
} Snapshot;

static const gchar *tag_value(const NostrEvent *, const gchar *key);

static void
snapshot_free(gpointer data)
{
  Snapshot *s = data;
  if (!s)
    return;
  g_free(s->id);
  g_free(s->wire);
  g_free(s);
}

static gboolean
newer(Snapshot *previous, const NostrEvent *event, const gchar *id)
{
  gint64 at = nostr_event_get_created_at(event);
  return !previous || at > previous->at || (at == previous->at && strcmp(id, previous->id) < 0);
}

static Snapshot *
snapshot_new(const NostrEvent *event, const GhRelayUpdate *update)
{
  Snapshot *s = g_new0(Snapshot, 1);
  s->at = nostr_event_get_created_at(event);
  s->id = g_strdup(update->event_id);
  s->wire = g_strdup(update->event_json);
  s->dm = g_strcmp0(tag_value(event, "t"), "dm") == 0;
  return s;
}

typedef enum { LIVE, DIRECTORY, MEMBERS, NAMED, N_SCOPES } ScopeKind;

struct _GhBuzzWorkspace {
  GObject parent_instance;
  GhStore *store;
  GhAccountController *accounts;
  GhBuzzMedia *media;
  GCancellable *media_cancel;
  GhNip29Service *groups;
  GhNetHttp *http;
  GhStoreBuzzWorkspace record;
  GhBuzzPresence *presence;
  GhBuzzReadState *read_state;
  gchar *ephemeral_channel;
  gboolean ephemeral_selected, ephemeral_foreground, ephemeral_writable;
  gchar *account, *detail, *roster_id, *named_id;
  GStrv extensions;
  gboolean named_metadata_seen;
  gint64 roster_at;
  guint64 epoch, generation;
  guint limit, refresh_idle;
  gboolean search_supported;
  gboolean former_access, roster_listed, roster_available, incomplete, removing;
  gboolean round_partial, membership_done, directory_done, reprobe_on_live;
  gboolean dm_only_round, dm_refresh_queued;
  GhBuzzWorkspaceState state;
  GhBuzzSignInFailure sign_in_failure;
  GCancellable *cancel;
  GhRelayScope *scopes[N_SCOPES];
  GHashTable *directory, *members, *round_members, *notices, *round_notices, *named, *notice_reads;
  Snapshot *named_members;
  GListStore *channels, *dms, *roster;
  GHashTable *roster_roles;
  GHashTable *profile_cache, *profile_batch, *profile_queue;
  GhRelayScope *profile_scope;
  guint profile_idle;
  guint64 profile_epoch;
  GTask *refresh, *lookup;
  GSource *refresh_cancel, *lookup_cancel;
  gchar *lookup_id;
  gboolean named_dm_metadata;
  gboolean visibility_ready, visibility_eose, visibility_valid, visibility_invalid;
  GHashTable *hidden_dms, *dm_commands, *community_targets;
  gchar *icon;
  Snapshot *visibility;
};

G_DEFINE_FINAL_TYPE(GhBuzzWorkspace, gh_buzz_workspace, G_TYPE_OBJECT)
enum { PROP_0, PROP_URL, PROP_NAME, PROP_ICON, PROP_STATE, PROP_DETAIL, PROP_INCOMPLETE,
       PROP_ROSTER_AVAILABLE, PROP_CHANNELS, PROP_DMS, PROP_ROSTER, PROP_DM_VISIBILITY_READY,
       N_PROPERTIES };
static GParamSpec *props[N_PROPERTIES];
static guint channel_read_finished;
static const gchar *types[] = {"stream", "forum", "dm", "workflow", "system"};

static void begin_round(GhBuzzWorkspace *, gboolean dm_only);
static void begin_named(GhBuzzWorkspace *);
static void rebuild_channels(GhBuzzWorkspace *);
static void sync_ephemeral(GhBuzzWorkspace *);
static void stop_profiles(GhBuzzWorkspace *);
static void sync_profile_titles(GhBuzzWorkspace *);
static void prune_profiles(GhBuzzWorkspace *);

static void
stop_media(GhBuzzWorkspace *self)
{
  if (self->media_cancel)
    g_cancellable_cancel(self->media_cancel);
  g_clear_object(&self->media_cancel);
  g_clear_object(&self->media);
}

static void
state_set(GhBuzzWorkspace *self, GhBuzzWorkspaceState state, const gchar *detail)
{
  g_object_freeze_notify(G_OBJECT(self));
  if (state != self->state) {
    self->state = state;
    if (state != GH_BUZZ_READY) {
      stop_media(self);
      stop_profiles(self);
      sync_profile_titles(self);
      gh_buzz_read_state_stop(self->read_state);
    }
    sync_ephemeral(self);
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATE]);
  }
  if (g_strcmp0(self->detail, detail) != 0) {
    g_free(self->detail);
    self->detail = g_strdup(detail);
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_DETAIL]);
  }
  g_object_thaw_notify(G_OBJECT(self));
}

static void
set_incomplete(GhBuzzWorkspace *self, gboolean incomplete)
{
  if (self->incomplete != incomplete) {
    self->incomplete = incomplete;
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_INCOMPLETE]);
  }
}

static void
close_scope(GhBuzzWorkspace *self, ScopeKind kind)
{
  g_autoptr(GhRelayScope) scope = g_steal_pointer(&self->scopes[kind]);
  if (scope)
    gh_relay_scope_cancel(scope);
}

static void
clear_source(GSource **source)
{
  if (*source) {
    g_source_destroy(*source);
    g_clear_pointer(source, g_source_unref);
  }
}

static void
finish_refresh(GhBuzzWorkspace *self, gboolean ok)
{
  gboolean start_dm = self->dm_refresh_queued && ok;
  self->dm_refresh_queued = FALSE;
  if (start_dm) {
    begin_round(self, TRUE);
    return;
  }
  clear_source(&self->refresh_cancel);
  g_autoptr(GTask) task = g_steal_pointer(&self->refresh);
  if (task) {
    if (ok)
      g_task_return_boolean(task, TRUE);
    else
      g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED,
                              "Workspace discovery did not complete");
  }
}

static GhBuzzChannelItem *
channel_item(GhBuzzWorkspace *self, const gchar *id, Snapshot *snapshot)
{
  g_autoptr(GhBuzzChannelItem) item = g_object_new(GH_TYPE_BUZZ_CHANNEL_ITEM, NULL);
  item->event = nostr_event_new();
  if (!snapshot ||
      nostr_event_deserialize_signed(item->event, snapshot->wire, NULL) != NOSTR_EVENT_VALIDATION_OK ||
      !gh_buzz_wire_channel(item->event, &item->metadata))
    return NULL;
  item->room = gh_nip29_service_lookup(self->groups, self->record.relay_url, id);
  return g_steal_pointer(&item);
}

static void
finish_lookup(GhBuzzWorkspace *self, const gchar *id, gboolean success)
{
  if (!self->lookup || (id && g_strcmp0(self->lookup_id, id) != 0))
    return;
  clear_source(&self->lookup_cancel);
  g_autoptr(GTask) task = g_steal_pointer(&self->lookup);
  g_autofree gchar *key = g_steal_pointer(&self->lookup_id);
  GhBuzzChannelItem *item = success ? channel_item(self, key, g_hash_table_lookup(self->directory, key)) : NULL;
  if (item && g_str_equal(item->metadata.type, "dm") &&
      (!self->named_dm_metadata || !item->room || !gh_nip29_room_get_buzz_access(item->room)))
    g_clear_object(&item);
  if (item)
    g_task_return_pointer(task, item, g_object_unref);
  else
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Workspace channel not available");
}

static void
set_visibility_ready(GhBuzzWorkspace *self, gboolean ready)
{
  if (self->visibility_ready != ready) {
    self->visibility_ready = ready;
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_DM_VISIBILITY_READY]);
  }
}

static void
clear_projections(GhBuzzWorkspace *self)
{
  gh_nip29_service_suspend_managed(self->groups, self->record.relay_url);
  g_hash_table_remove_all(self->directory);
  g_hash_table_remove_all(self->members);
  g_hash_table_remove_all(self->round_members);
  g_hash_table_remove_all(self->notices);
  g_hash_table_remove_all(self->round_notices);
  g_clear_pointer(&self->named_members, snapshot_free);
  g_hash_table_remove_all(self->named);
  g_hash_table_remove_all(self->notice_reads);
  g_clear_pointer(&self->named_id, g_free);
  g_list_store_remove_all(self->channels);
  g_list_store_remove_all(self->dms);
  set_visibility_ready(self, FALSE);
  self->visibility_eose = FALSE;
  self->visibility_valid = self->visibility_invalid = FALSE;
  g_clear_pointer(&self->roster_roles, g_hash_table_unref);
  g_list_store_remove_all(self->roster);
  g_clear_pointer(&self->roster_id, g_free);
  self->roster_listed = FALSE;
  if (self->roster_available) {
    self->roster_available = FALSE;
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ROSTER_AVAILABLE]);
  }
}

void
gh_buzz_workspace_suspend(GhBuzzWorkspace *self)
{
  if (!self->store)
    return;
  self->epoch++;
  stop_profiles(self);
  sync_profile_titles(self);
  stop_media(self);
  gh_buzz_read_state_stop(self->read_state);
  gh_buzz_presence_stop(self->presence);
  gh_buzz_dm_cancel_all(self->dm_commands);
  g_clear_handle_id(&self->refresh_idle, g_source_remove);
  if (self->cancel) {
    g_cancellable_cancel(self->cancel);
    g_clear_object(&self->cancel);
  }
  for (guint i = 0; i < N_SCOPES; i++)
    close_scope(self, i);
  finish_refresh(self, FALSE);
  finish_lookup(self, NULL, FALSE);
  self->reprobe_on_live = FALSE;
  clear_projections(self);
  state_set(self, GH_BUZZ_OFFLINE, NULL);
}

void
gh_buzz_workspace_detach(GhBuzzWorkspace *self)
{
  self->removing = TRUE;
  gh_buzz_workspace_suspend(self);
  self->store = NULL;
  self->accounts = NULL;
  self->groups = NULL;
  self->http = NULL;
}

static gboolean
current(GhBuzzWorkspace *self, guint64 epoch)
{
  return self->store && !self->removing && self->epoch == epoch && self->generation &&
    gh_account_controller_get_generation(self->accounts) == self->generation &&
    gh_account_controller_get_state(self->accounts) == GH_ACCOUNT_STATE_ACTIVE;
}

GhBuzzMedia *
gh_buzz_workspace_dup_media(GhBuzzWorkspace *self)
{
  if (!current(self, self->epoch) || self->state != GH_BUZZ_READY || !self->cancel)
    return NULL;
  if (!self->media) {
    g_clear_object(&self->media_cancel);
    self->media_cancel = g_cancellable_new();
    self->media = gh_buzz_media_new(self->http, self->accounts, self->account, self->generation,
                                   self->record.relay_url, self->media_cancel);
  }
  return self->media ? g_object_ref(self->media) : NULL;
}

typedef struct {
  GhNip29Room *room;
  GCancellable *cancel, *epoch_cancel;
  gulong client_id, epoch_id, access_id, writable_id;
  guint64 epoch;
  gchar *expected, *body, *review_id, *review_body, *review_media;
  guint review_attachments;
  gboolean clear_media;
} EditSave;

static void
edit_save_free(gpointer data)
{
  EditSave *edit = data;
  if (edit->access_id)
    g_signal_handler_disconnect(edit->room, edit->access_id);
  if (edit->writable_id)
    g_signal_handler_disconnect(edit->room, edit->writable_id);
  if (edit->epoch_id)
    g_cancellable_disconnect(edit->epoch_cancel, edit->epoch_id);
  g_clear_object(&edit->epoch_cancel);
  g_object_unref(edit->cancel);
  g_object_unref(edit->room);
  g_free(edit->expected);
  g_free(edit->body);
  g_free(edit->review_id);
  g_free(edit->review_body);
  g_free(edit->review_media);
  g_free(edit);
}

static void
edit_cancel_forward(GCancellable *source, gpointer data)
{
  (void)source;
  g_cancellable_cancel(data);
}

static void
edit_room_changed(GObject *source, GParamSpec *property, gpointer data)
{
  (void)source;
  (void)property;
  g_cancellable_cancel(data);
}

static void
edit_head_ready(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autoptr(GTask) task = data;
  GhBuzzWorkspace *self = g_task_get_source_object(task);
  EditSave *edit = g_task_get_task_data(task);
  if (edit->client_id) {
    g_cancellable_disconnect(g_task_get_cancellable(task), edit->client_id);
    edit->client_id = 0;
  }
  g_autoptr(GError) error = NULL;
  g_autoptr(GhBuzzEditHead) head = gh_buzz_http_edit_head_finish(result, &error);
  if (g_task_return_error_if_cancelled(task))
    return;
  if (!current(self, edit->epoch) || self->state != GH_BUZZ_READY ||
      !gh_nip29_room_get_buzz_access(edit->room) || gh_nip29_room_get_buzz_read_only(edit->room) ||
      g_cancellable_is_cancelled(edit->cancel)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Workspace access changed");
    return;
  }
  if (!head) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  NostrEvent *original = nostr_event_new(), *replacement = head->edit ? nostr_event_new() : NULL;
  GhNip29Op *op = NULL;
  if (nostr_event_deserialize_signed(original, head->original, NULL) != NOSTR_EVENT_VALIDATION_OK ||
      (replacement && nostr_event_deserialize_signed(replacement, head->edit, NULL) != NOSTR_EVENT_VALIDATION_OK) ||
      !gh_buzz_wire_editable(original) || g_strcmp0(nostr_event_get_pubkey(original), self->account)) {
    g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "This message cannot be edited");
  } else {
    const NostrEvent *effective = replacement ? replacement : original;
    g_autofree gchar *actual = replacement ? nostr_event_get_id(replacement) : NULL;
    if (g_strcmp0(actual, edit->expected) != 0) {
      edit->review_id = g_strdup(actual);
      edit->review_body = !replacement && nostr_event_get_kind(original) == GH_BUZZ_KIND_RICH
        ? gh_buzz_wire_rich_text(original) : g_strdup(nostr_event_get_content(effective));
      const NostrTags *tags = nostr_event_get_tags(effective);
      GString *media = g_string_new(NULL);
      for (gsize i = 0; i < nostr_tags_size(tags); i++) {
        const NostrTag *tag = nostr_tags_get(tags, i);
        if (g_strcmp0(nostr_tag_get_key(tag), "imeta") != 0)
          continue;
        edit->review_attachments++;
        for (gsize j = 1; j < nostr_tag_size(tag); j++) {
          const gchar *field = nostr_tag_get(tag, j);
          if (g_str_has_prefix(field, "url ")) {
            g_string_append_printf(media, "\n%s", field + 4);
            break;
          }
        }
      }
      edit->review_media = g_string_free(media, FALSE);
      if (head->edit)
        gh_nip29_room_apply_buzz_edit_head(edit->room, head->edit, &error);
    } else {
      op = gh_nip29_room_enqueue_buzz_edit(edit->room, original, effective, edit->body,
                                          edit->clear_media, &error);
    }
  }
  nostr_event_free(original);
  if (replacement)
    nostr_event_free(replacement);
  if (error)
    g_task_return_error(task, g_steal_pointer(&error));
  else
    g_task_return_pointer(task, op, op ? g_object_unref : NULL);
}

void
gh_buzz_workspace_save_edit_async(GhBuzzWorkspace *self, GhNip29Room *room, const gchar *target,
                                 const gchar *expected, const gchar *body, gboolean clear_media,
                                 GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(self, cancel, callback, data);
  if (!current(self, self->epoch) || self->state != GH_BUZZ_READY || !self->cancel ||
      !gh_nip29_room_get_buzz_access(room) || gh_nip29_room_get_buzz_read_only(room) ||
      g_strcmp0(gh_nip29_room_get_relay_url(room), self->record.relay_url)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Workspace room is not writable");
    return;
  }
  EditSave *edit = g_new0(EditSave, 1);
  edit->room = g_object_ref(room);
  edit->epoch = self->epoch;
  edit->body = g_strdup(body);
  edit->expected = g_strdup(expected);
  edit->clear_media = clear_media;
  edit->cancel = g_cancellable_new();
  edit->epoch_cancel = g_object_ref(self->cancel);
  edit->epoch_id = g_cancellable_connect(self->cancel, G_CALLBACK(edit_cancel_forward), edit->cancel, NULL);
  if (cancel)
    edit->client_id = g_cancellable_connect(cancel, G_CALLBACK(edit_cancel_forward), edit->cancel, NULL);
  edit->access_id = g_signal_connect(room, "notify::buzz-access", G_CALLBACK(edit_room_changed), edit->cancel);
  edit->writable_id = g_signal_connect(room, "notify::buzz-read-only", G_CALLBACK(edit_room_changed), edit->cancel);
  g_task_set_task_data(task, edit, edit_save_free);
  gh_buzz_http_edit_head_async(self->http, self->accounts, self->account, self->generation,
    self->record.relay_url, gh_nip29_room_get_group_id(room), target, edit->cancel, edit_head_ready,
    g_object_ref(task));
}

GhNip29Op *
gh_buzz_workspace_save_edit_finish(GAsyncResult *result, gchar **review_id, gchar **review_body,
                                   guint *review_attachments, gchar **review_media, GError **error)
{
  GTask *task = G_TASK(result);
  GhNip29Op *op = g_task_propagate_pointer(task, error);
  EditSave *edit = g_task_get_task_data(task);
  if (review_id)
    *review_id = edit ? g_strdup(edit->review_id) : NULL;
  if (review_body)
    *review_body = edit ? g_strdup(edit->review_body) : NULL;
  if (review_attachments)
    *review_attachments = edit ? edit->review_attachments : 0;
  if (review_media)
    *review_media = edit ? g_strdup(edit->review_media) : NULL;
  return op;
}

static gboolean
supported(GhNip11Document *doc)
{
  const gchar *software = gh_nip11_document_get_software(doc);
  gsize n = software ? strlen(software) : 0;
  while (n && software[n-1] == '/')
    n--;
  gboolean identified = n == strlen("https://github.com/block/buzz") &&
    strncmp(software, "https://github.com/block/buzz", n) == 0;
  const gchar *const *ext = gh_nip11_document_get_supported_extensions(doc);
  if (!identified && ext && g_strv_contains(ext, "nip-cl")) {
    static const gchar *known[] = {"buzz-search-sort", "buzz-search-from", "buzz-unlisted-channels",
      "buzz-admin-adds", "buzz-solo-member-role", "buzz-dm-agents", "buzz-gif"};
    for (guint i = 0; i < G_N_ELEMENTS(known); i++)
      identified |= g_strv_contains(ext, known[i]);
  }
  gboolean n29 = FALSE, n42 = FALSE, n43 = FALSE;
  gsize count = 0;
  const guint *nips = gh_nip11_document_get_supported_nips(doc, &count);
  for (gsize i = 0; i < count; i++) {
    n29 |= nips[i] == 29;
    n42 |= nips[i] == 42;
    n43 |= nips[i] == 43;
  }
  return identified && n29 && n42 && n43 && gh_nip11_document_get_self(doc) &&
    !gh_nip11_document_has_federated_identity(doc) && !gh_nip11_document_get_requires_nip_fi(doc);
}

static gint64
now(GhBuzzWorkspace *self)
{
  return gh_clock_get_unix(gh_store_get_clock(self->store));
}

static gboolean
authoritative(GhBuzzWorkspace *self, const NostrEvent *event)
{
  gint64 at = nostr_event_get_created_at(event);
  return g_strcmp0(nostr_event_get_pubkey(event), self->record.relay_pubkey) == 0 &&
    at > 0 && at <= now(self) + GH_NIP29_MAX_FUTURE_SKEW_SECONDS;
}

static const gchar *
tag_value(const NostrEvent *event, const gchar *key)
{
  NostrTags *tags = nostr_event_get_tags(event);
  for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    if (g_strcmp0(nostr_tag_get_key(tag), key) == 0)
      return nostr_tag_get_value(tag);
  }
  return NULL;
}

static gboolean
has_tag(const NostrEvent *event, const gchar *key, const gchar *value)
{
  NostrTags *tags = nostr_event_get_tags(event);
  for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    if (g_strcmp0(nostr_tag_get_key(tag), key) == 0 &&
        g_strcmp0(nostr_tag_get_value(tag), value) == 0)
      return TRUE;
  }
  return FALSE;
}

static gboolean
channel_type(const gchar *type)
{
  for (guint i = 0; i < G_N_ELEMENTS(types); i++)
    if (g_strcmp0(type, types[i]) == 0)
      return TRUE;
  return FALSE;
}

static gboolean
verified_snapshot(GhBuzzWorkspace *self, const NostrEvent *event, const gchar *id)
{
  if (!id || !g_uuid_string_is_valid(id))
    return FALSE;
  g_autoptr(GhNip29GroupKey) key = gh_nip29_group_key_new(self->record.relay_url, id, NULL);
  g_autoptr(GhNip29Group) group = key ? gh_nip29_group_new(key, self->record.relay_pubkey, NULL) : NULL;
  return group && gh_nip29_group_admit_at(group, event, now(self)) == GH_NIP29_ADMISSION_ACCEPTED;
}

static gboolean
save_snapshot(GhBuzzWorkspace *self, GHashTable *table, const gchar *id,
              const NostrEvent *event, const GhRelayUpdate *update)
{
  Snapshot *old = g_hash_table_lookup(table, id);
  if (!old && g_hash_table_size(table) >= CATALOG_CAP) {
    self->round_partial = TRUE;
    set_incomplete(self, TRUE);
    return FALSE;
  }
  if (!newer(old, event, update->event_id))
    return FALSE;
  g_hash_table_replace(table, g_strdup(id), snapshot_new(event, update));
  return TRUE;
}

static gboolean
schedule_retry_cb(gpointer data)
{
  GhBuzzWorkspace *self = data;
  self->refresh_idle = 0;
  gh_buzz_workspace_retry(self);
  return G_SOURCE_REMOVE;
}

static void
schedule_retry(GhBuzzWorkspace *self)
{
  if (!self->refresh_idle && self->store && !self->removing)
    self->refresh_idle = g_idle_add_full(G_PRIORITY_DEFAULT, schedule_retry_cb,
                                        g_object_ref(self), g_object_unref);
}

void
gh_buzz_workspace_auth_refused(GhBuzzWorkspace *self, const gchar *detail)
{
  if (!current(self, self->epoch) || gh_relay_auth_reason_is_prior_state(detail))
    return;
  GhBuzzAuthRefusal reason = gh_buzz_wire_auth_refusal(detail);
  gh_buzz_workspace_suspend(self);
  if (reason == GH_BUZZ_AUTH_NOT_MEMBER) {
    /* A failed read on a fresh socket resolves uncertainty from a POST. */
    if (self->record.claim_pending) {
      self->record.claim_pending = FALSE;
      if (!gh_store_buzz_update_workspace(self->store, &self->record, NULL)) {
        self->record.claim_pending = TRUE;
        state_set(self, GH_BUZZ_ERROR, "Could not save Workspace admission state");
        return;
      }
    }
    state_set(self, self->former_access ? GH_BUZZ_ACCESS_REMOVED : GH_BUZZ_INVITE_REQUIRED, NULL);
  } else if (reason == GH_BUZZ_AUTH_FEDERATED_DENIAL) {
    state_set(self, GH_BUZZ_UNSUPPORTED, "This Workspace requires federated sign-in");
  } else {
    self->sign_in_failure = GH_BUZZ_SIGN_IN_RELAY_REFUSED;
    state_set(self, GH_BUZZ_AUTH_REFUSED, "This relay refused this account's sign-in");
  }
}

static void
roster_event(GhBuzzWorkspace *self, const NostrEvent *event, const GhRelayUpdate *update)
{
  gint64 at = nostr_event_get_created_at(event);
  if (self->roster_id && (at < self->roster_at ||
      (at == self->roster_at && strcmp(update->event_id, self->roster_id) >= 0)))
    return;
  g_autoptr(GHashTable) roster = gh_buzz_wire_roster(event);
  if (!roster)
    return;
  gboolean listed = g_hash_table_contains(roster, self->account);
  if (!update->stored && self->roster_listed && !listed) {
    gh_buzz_workspace_suspend(self);
    state_set(self, GH_BUZZ_CONNECTING, "Checking Workspace access");
    schedule_retry(self);
    return;
  }
  self->roster_listed = listed;
  self->roster_at = at;
  g_free(self->roster_id);
  self->roster_id = g_strdup(update->event_id);
  GHashTableIter iter;
  gpointer key, role;
  g_hash_table_iter_init(&iter, roster);
  g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_object_unref);
  while (g_hash_table_iter_next(&iter, &key, &role)) {
    GhBuzzMember *item = g_object_new(GH_TYPE_BUZZ_MEMBER, NULL);
    item->pubkey = g_strdup(key);
    item->role = g_strdup(role);
    g_ptr_array_add(items, item);
  }
  g_clear_pointer(&self->roster_roles, g_hash_table_unref);
  self->roster_roles = g_steal_pointer(&roster);
  prune_profiles(self);
  g_list_store_splice(self->roster, 0, g_list_model_get_n_items(G_LIST_MODEL(self->roster)),
                      items->pdata, items->len);
  gh_buzz_presence_roster_changed(self->presence);
  if (!self->roster_available) {
    self->roster_available = TRUE;
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ROSTER_AVAILABLE]);
  }
  if (self->state == GH_BUZZ_READY)
    gh_nip29_outbox_access_changed(gh_nip29_service_get_outbox(self->groups), self->record.relay_url);
}

static gboolean
adopt_one(GhBuzzWorkspace *self, const gchar *id, gboolean *pending)
{
  if (pending)
    *pending = FALSE;
  Snapshot *meta = g_hash_table_lookup(self->directory, id);
  Snapshot *members = g_hash_table_lookup(self->members, id);
  if (meta && members && (!members->dm || self->visibility_ready)) {
    g_autoptr(GhNip29Room) room = gh_nip29_service_adopt_managed(self->groups,
      self->record.relay_url, self->generation, self->epoch, meta->wire, members->wire,
      self->visibility_ready, NULL);
    if (!room)
      set_incomplete(self, TRUE);
    else if (pending)
      *pending = !gh_nip29_room_get_buzz_access(room);
    return room && gh_nip29_room_get_buzz_access(room);
  }
  return FALSE;
}

static gint
by_channel_id(gconstpointer a, gconstpointer b)
{
  GhBuzzChannelItem *const *x = a, *const *y = b;
  return strcmp((*x)->metadata.id, (*y)->metadata.id);
}

static void
rebuild_channels(GhBuzzWorkspace *self)
{
  GHashTableIter iter;
  gpointer key, value;
  g_hash_table_iter_init(&iter, self->directory);
  g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_object_unref);
  g_autoptr(GPtrArray) dms = g_ptr_array_new_with_free_func(g_object_unref);
  while (g_hash_table_iter_next(&iter, &key, &value)) {
    g_autoptr(GhBuzzChannelItem) item = channel_item(self, key, value);
    if (!item)
      continue;
    if (g_str_equal(item->metadata.type, "dm")) {
      if (self->visibility_ready && item->room && gh_nip29_room_get_buzz_access(item->room) &&
          !gh_buzz_workspace_dm_is_hidden(self, key))
        g_ptr_array_add(dms, g_steal_pointer(&item));
      continue;
    }
    if (item->room || (item->metadata.is_public && !item->metadata.is_private &&
                       !item->metadata.hidden && !item->metadata.unlisted))
      g_ptr_array_add(items, g_steal_pointer(&item));
  }
  g_ptr_array_sort(items, by_channel_id);
  g_list_store_splice(self->channels, 0, g_list_model_get_n_items(G_LIST_MODEL(self->channels)),
                      items->pdata, items->len);
  g_ptr_array_sort(dms, by_channel_id);
  g_list_store_splice(self->dms, 0, g_list_model_get_n_items(G_LIST_MODEL(self->dms)),
                      dms->pdata, dms->len);
}

static void
room_prepared(GhNip29Service *groups, const gchar *url, const gchar *channel, gboolean ok,
              GhBuzzWorkspace *self)
{
  if (groups != self->groups || g_strcmp0(url, self->record.relay_url) ||
      !current(self, self->epoch))
    return;
  if (!ok)
    set_incomplete(self, TRUE);
  gboolean pending = FALSE;
  if (ok) {
    ok = adopt_one(self, channel, &pending);
    if (ok)
      gh_buzz_read_state_refresh(self->read_state, channel);
    rebuild_channels(self);
  }
  if (!pending && !g_hash_table_contains(self->named, channel) &&
      g_strcmp0(self->named_id, channel) != 0) {
    finish_lookup(self, channel, ok);
    g_signal_emit(self, channel_read_finished, 0, channel);
  }
}

static void
finish_round(GhBuzzWorkspace *self)
{
  if (!self->directory_done || !self->membership_done)
    return;
  if (self->state != GH_BUZZ_READY)
    return;
  GHashTableIter iter;
  gpointer key;
  gpointer value;
  g_hash_table_iter_init(&iter, self->members);
  while (g_hash_table_iter_next(&iter, &key, &value)) {
    if (self->dm_only_round && !((Snapshot *)value)->dm)
      continue;
    if (g_hash_table_contains(self->directory, key)) {
      g_autoptr(GhNip29Room) previous = gh_nip29_service_lookup(self->groups, self->record.relay_url, key);
      gboolean verified = previous && gh_nip29_room_get_buzz_access(previous);
      if (adopt_one(self, key, NULL) && !verified)
        gh_buzz_read_state_refresh(self->read_state, key);
    } else if (g_hash_table_size(self->named) < CATALOG_CAP)
      g_hash_table_add(self->named, g_strdup(key));
  }
  rebuild_channels(self);
  if (self->record.sync_read_state)
    gh_buzz_read_state_start(self->read_state, self->generation);
  if (g_hash_table_size(self->named) || self->scopes[NAMED]) {
    begin_named(self);
    return;
  }
  finish_refresh(self, !self->incomplete);
}

void
gh_buzz_workspace_membership_changed(GhBuzzWorkspace *self, const gchar *id, gboolean left)
{
  if (self->state != GH_BUZZ_READY || !current(self, self->epoch))
    return;
  if (left) {
    g_hash_table_remove(self->members, id);
    g_hash_table_remove(self->round_members, id);
    gh_nip29_service_suspend_managed_room(self->groups, self->record.relay_url, id);
    gh_buzz_read_state_forget(self->read_state, id);
    rebuild_channels(self);
  }
  g_hash_table_add(self->round_notices, g_strdup(id));
  g_hash_table_add(self->notice_reads, g_strdup(id));
  g_hash_table_add(self->named, g_strdup(id));
  begin_named(self);
}

static void
apply_membership_round(GhBuzzWorkspace *self, gboolean complete)
{
  GHashTableIter iter;
  gpointer key, value;
  if (complete) {
    g_hash_table_iter_init(&iter, self->members);
    while (g_hash_table_iter_next(&iter, &key, &value))
      if ((!self->dm_only_round || ((Snapshot *)value)->dm) &&
          !g_hash_table_contains(self->round_members, key) && !g_hash_table_contains(self->round_notices, key) &&
          g_strcmp0(self->named_id, key) != 0) {
        gh_nip29_service_suspend_managed_room(self->groups, self->record.relay_url, key);
        gh_buzz_read_state_forget(self->read_state, key);
        g_hash_table_iter_remove(&iter);
      }
  }
  g_hash_table_iter_init(&iter, self->round_members);
  while (g_hash_table_iter_next(&iter, &key, &value)) {
    if (g_hash_table_contains(self->round_notices, key) || g_strcmp0(self->named_id, key) == 0)
      continue;
    g_hash_table_iter_steal(&iter);
    g_hash_table_replace(self->members, key, value);
  }
  /* Suspension drops the in-memory membership map. Reconcile its durable
   * read state only after a full, authenticated membership round. */
  if (complete && !self->dm_only_round) {
    g_autoptr(GPtrArray) channels = gh_store_buzz_list_read_channels(self->store, self->record.relay_url, NULL);
    for (guint i = 0; channels && i < channels->len; i++) {
      const gchar *id = g_ptr_array_index(channels, i);
      if (!g_hash_table_contains(self->members, id) && !g_hash_table_contains(self->round_notices, id) &&
          !g_hash_table_contains(self->notice_reads, id) && !g_hash_table_contains(self->named, id) &&
          g_strcmp0(self->named_id, id) != 0)
        gh_buzz_read_state_forget(self->read_state, id);
    }
  }
}

static void
stop_round(GhBuzzWorkspace *self)
{
  close_scope(self, DIRECTORY);
  close_scope(self, MEMBERS);
  self->directory_done = self->membership_done = TRUE;
  set_incomplete(self, TRUE);
  finish_refresh(self, FALSE);
}

static void
scope_update(GhRelayScope *scope, const GhRelayUpdate *update, gpointer data)
{
  g_autoptr(GhBuzzWorkspace) self = g_object_ref(data);
  if (!current(self, self->epoch) || g_strcmp0(update->url, self->record.relay_url) != 0)
    return;
  ScopeKind which;
  for (which = LIVE; which < N_SCOPES && self->scopes[which] != scope; which++) {}
  if (which == N_SCOPES)
    return;
  if (update->notice == GH_RELAY_NOTICE_AUTH_REFUSED) {
    gh_buzz_workspace_auth_refused(self, update->detail);
    return;
  }
  if (which == LIVE && (update->notice == GH_RELAY_NOTICE_DISCONNECTED ||
                        update->notice == GH_RELAY_NOTICE_ERROR)) {
    /* Keep only the live connection's backoff/reconnect machinery. A fresh
     * authenticated EOSE there triggers a fresh NIP-11 and admission epoch. */
    gh_nip29_service_suspend_managed(self->groups, self->record.relay_url);
    for (ScopeKind k = DIRECTORY; k < N_SCOPES; k++)
      close_scope(self, k);
    self->reprobe_on_live = TRUE;
    set_visibility_ready(self, FALSE);
    gh_buzz_dm_cancel_all(self->dm_commands);
    g_list_store_remove_all(self->dms);
    set_incomplete(self, TRUE);
    finish_refresh(self, FALSE);
    finish_lookup(self, NULL, FALSE);
    g_list_store_remove_all(self->channels);
    state_set(self, GH_BUZZ_OFFLINE, NULL);
    return;
  }
  if (update->notice == GH_RELAY_NOTICE_CLOSED && gh_relay_auth_is_required(update->detail)) {
    GhAuthPolicy *policy = gh_auth_policy_get_for_accounts(self->accounts);
    if (gh_auth_policy_get_account_state(policy, self->record.relay_url) == GH_AUTH_ACCOUNT_STATE_DECLINED) {
      gh_buzz_workspace_suspend(self);
      self->sign_in_failure = GH_BUZZ_SIGN_IN_SIGNER_DECLINED;
      state_set(self, GH_BUZZ_AUTH_REFUSED, "The signer declined Workspace sign-in");
      return;
    }
    if (update->auth_retry_pending)
      return; /* The scope can still authenticate and reissue this REQ. */
  }
  if (update->notice == GH_RELAY_NOTICE_RELAY_NOTICE &&
      gh_buzz_wire_auth_refusal(update->detail) == GH_BUZZ_AUTH_FEDERATED_DENIAL) {
    gh_buzz_workspace_auth_refused(self, update->detail);
    return;
  }
  if (update->notice == GH_RELAY_NOTICE_ERROR || update->notice == GH_RELAY_NOTICE_CLOSED ||
      update->notice == GH_RELAY_NOTICE_DISCONNECTED) {
    if (which == LIVE || self->state == GH_BUZZ_CONNECTING) {
      set_incomplete(self, TRUE);
      gh_buzz_workspace_suspend(self);
      state_set(self, GH_BUZZ_OFFLINE, "Workspace discovery was interrupted");
      return;
    }
    if (which == NAMED) {
      set_incomplete(self, TRUE);
      close_scope(self, NAMED);
      finish_lookup(self, self->named_id, FALSE);
      g_signal_emit(self, channel_read_finished, 0, self->named_id);
      g_hash_table_remove(self->notice_reads, self->named_id);
      g_clear_pointer(&self->named_id, g_free);
      g_clear_pointer(&self->named_members, snapshot_free);
      finish_refresh(self, FALSE);
      begin_named(self);
    } else {
      stop_round(self);
    }
    return;
  }
  if (update->notice == GH_RELAY_NOTICE_EOSE) {
    if (!update->authenticated) {
      gh_buzz_workspace_suspend(self);
      self->sign_in_failure = GH_BUZZ_SIGN_IN_UNCONFIRMED;
      state_set(self, GH_BUZZ_AUTH_REFUSED, "The Workspace did not confirm authenticated access");
      return;
    }
    if (which == LIVE) {
      if (self->reprobe_on_live)
        schedule_retry(self);
      else {
        self->visibility_eose = !update->incomplete;
        if (!self->visibility_ready && self->visibility_eose &&
            (self->visibility_valid || !self->visibility_invalid)) {
          if (!self->visibility_valid) {
            g_clear_pointer(&self->hidden_dms, g_hash_table_unref);
            g_clear_pointer(&self->visibility, snapshot_free);
          }
          set_visibility_ready(self, TRUE);
        }
        begin_round(self, FALSE);
      }
      return;
    }
    close_scope(self, which);
    gboolean complete = !update->incomplete && (which == NAMED || !self->round_partial);
    if (!complete)
      set_incomplete(self, TRUE);
    if (which == DIRECTORY)
      self->directory_done = TRUE;
    else if (which == MEMBERS) {
      self->membership_done = TRUE;
      apply_membership_round(self, complete);
      if (self->state == GH_BUZZ_CONNECTING) {
        gboolean pending = self->record.claim_pending;
        self->record.claim_pending = FALSE;
        if (pending && !gh_store_buzz_update_workspace(self->store, &self->record, NULL)) {
          self->record.claim_pending = TRUE;
          gh_buzz_workspace_suspend(self);
          state_set(self, GH_BUZZ_ERROR, "Could not save Workspace admission state");
          return;
        }
        self->former_access = TRUE;
        gh_nip29_service_open_managed(self->groups, self->record.relay_url,
          self->record.relay_pubkey, self->generation, self->epoch, self->limit, self);
        state_set(self, GH_BUZZ_READY, NULL);
        gh_nip29_outbox_access_changed(gh_nip29_service_get_outbox(self->groups), self->record.relay_url);
      }
    } else {
      g_autofree gchar *finished_id = NULL;
      gboolean adoption_pending = FALSE;
      if (self->named_id) {
        if (g_hash_table_contains(self->named, self->named_id)) {
          /* A newer notice arrived during this query. Re-read. */
        } else if (complete && self->named_members) {
          g_hash_table_replace(self->members, g_strdup(self->named_id),
                               g_steal_pointer(&self->named_members));
          if (adopt_one(self, self->named_id, &adoption_pending))
            gh_buzz_read_state_refresh(self->read_state, self->named_id);
        } else if (complete) {
          /* A signed removal notice followed by a complete named read with
           * no accessible metadata also removes any stale directory row. */
          if (!self->named_metadata_seen && g_hash_table_contains(self->notice_reads, self->named_id))
            g_hash_table_remove(self->directory, self->named_id);
          g_hash_table_remove(self->members, self->named_id);
          gh_nip29_service_suspend_managed_room(self->groups, self->record.relay_url, self->named_id);
          gh_buzz_read_state_forget(self->read_state, self->named_id);
        }
        if (!g_hash_table_contains(self->named, self->named_id))
          g_hash_table_remove(self->notice_reads, self->named_id);
        g_clear_pointer(&self->named_members, snapshot_free);
        if (!adoption_pending && !g_hash_table_contains(self->named, self->named_id)) {
          finish_lookup(self, self->named_id, complete);
          finished_id = g_strdup(self->named_id);
        }
        g_clear_pointer(&self->named_id, g_free);
      }
      rebuild_channels(self);
      if (finished_id)
        g_signal_emit(self, channel_read_finished, 0, finished_id);
      begin_named(self);
      return;
    }
    finish_round(self);
    return;
  }
  if (update->notice != GH_RELAY_NOTICE_EVENT || !update->authenticated ||
      (which == LIVE && self->reprobe_on_live))
    return;
  g_autoptr(NostrEvent) event = nostr_event_new();
  if (nostr_event_deserialize_signed(event, update->event_json, NULL) != NOSTR_EVENT_VALIDATION_OK)
    return;
  gint kind = nostr_event_get_kind(event);
  if (!authoritative(self, event)) {
    if (which == LIVE && kind == GH_BUZZ_KIND_DM_VISIBILITY && !self->visibility_ready)
      self->visibility_invalid = TRUE;
    return;
  }
  if (which == LIVE) {
    if (kind == GH_BUZZ_KIND_ROSTER) {
      roster_event(self, event, update);
    } else if (kind == GH_BUZZ_KIND_DM_VISIBILITY) {
      g_autoptr(GHashTable) hidden = gh_buzz_wire_hidden_dms(event, self->account);
      if (!hidden) {
        if (!self->visibility_ready)
          self->visibility_invalid = TRUE;
        return;
      }
      self->visibility_valid = TRUE;
      gboolean admit = !self->visibility_ready && self->visibility_eose;
      if (newer(self->visibility, event, update->event_id)) {
        g_clear_pointer(&self->visibility, snapshot_free);
        self->visibility = snapshot_new(event, update);
        g_clear_pointer(&self->hidden_dms, g_hash_table_unref);
        self->hidden_dms = g_steal_pointer(&hidden);
        if (self->visibility_ready && self->state == GH_BUZZ_READY) {
          rebuild_channels(self);
          gh_buzz_dm_visibility_changed(self->dm_commands);
        }
      }
      if (admit) {
        set_visibility_ready(self, TRUE);
        finish_round(self);
      }
    } else if (!update->stored && (kind == GH_BUZZ_KIND_MEMBER_ADDED || kind == GH_BUZZ_KIND_MEMBER_REMOVED) &&
               channel_type(tag_value(event, "t")) && has_tag(event, "p", self->account)) {
      const gchar *id = tag_value(event, "h");
      if (!id || !g_uuid_string_is_valid(id))
        return;
      Snapshot *previous = g_hash_table_lookup(self->notices, id);
      gint64 at = nostr_event_get_created_at(event);
      if ((previous && (at < previous->at || g_str_equal(previous->id, update->event_id))) ||
          (!previous && g_hash_table_size(self->notices) >= CATALOG_CAP))
        return;
      Snapshot *notice = snapshot_new(event, update);
      notice->removal_at = kind == GH_BUZZ_KIND_MEMBER_REMOVED ? at :
        previous ? previous->removal_at : 0;
      g_hash_table_replace(self->notices, g_strdup(id), notice);
      g_hash_table_add(self->round_notices, g_strdup(id));
      g_hash_table_add(self->notice_reads, g_strdup(id));
      g_hash_table_add(self->named, g_strdup(id));
      if (self->state == GH_BUZZ_READY)
        gh_buzz_workspace_membership_changed(self, id, kind == GH_BUZZ_KIND_MEMBER_REMOVED);
    }
    return;
  }
  const gchar *id = tag_value(event, "d");
  if (!id || (which == NAMED && g_strcmp0(id, self->named_id) != 0) ||
      !verified_snapshot(self, event, id))
    return;
  if (kind == NOSTR_KIND_SIMPLE_GROUP_METADATA && (which == DIRECTORY || which == NAMED)) {
    GhBuzzChannel channel = {0};
    if (gh_buzz_wire_channel(event, &channel) && channel_type(channel.type)) {
      if (which == NAMED) {
        self->named_metadata_seen = TRUE;
        if (g_str_equal(channel.type, "dm"))
          self->named_dm_metadata = TRUE;
      }
      if (which == NAMED || !g_str_equal(channel.type, "dm"))
        save_snapshot(self, self->directory, id, event, update);
    }
  } else if (kind == NOSTR_KIND_SIMPLE_GROUP_MEMBERS && (which == MEMBERS || which == NAMED) &&
             channel_type(tag_value(event, "t")) && has_tag(event, "p", self->account) &&
             (which != MEMBERS || ((!self->dm_only_round || g_str_equal(tag_value(event, "t"), "dm")) &&
                                   !g_hash_table_contains(self->round_notices, id)))) {
    if (which == MEMBERS)
      save_snapshot(self, self->round_members, id, event, update);
    else {
      Snapshot *notice = g_hash_table_lookup(self->notices, id);
      /* Buzz publishes 39002 before 44100; their timestamps need not
       * match. Only a removal sets a lower bound on membership evidence. */
      if ((!notice || nostr_event_get_created_at(event) >= notice->removal_at) &&
          newer(self->named_members, event, update->event_id)) {
        g_clear_pointer(&self->named_members, snapshot_free);
        self->named_members = snapshot_new(event, update);
      }
    }
  }
}

static void
add_filter(GhBuzzWorkspace *self, NostrFilters *filters, const int *kinds, guint n_kinds,
           const gchar *id, gboolean own, gboolean type_filter, guint limit)
{
  NostrFilter *filter = nostr_filter_new();
  nostr_filter_set_kinds(filter, kinds, n_kinds);
  const gchar *authors[] = { self->record.relay_pubkey };
  nostr_filter_set_authors(filter, authors, 1);
  if (id)
    nostr_filter_tags_append(filter, "d", id, NULL);
  if (own)
    nostr_filter_tags_append(filter, "p", self->account, NULL);
  if (type_filter)
    for (guint i = 0; i < G_N_ELEMENTS(types); i++)
      if ((kinds[0] != NOSTR_KIND_SIMPLE_GROUP_METADATA || !g_str_equal(types[i], "dm")) &&
          !(own && kinds[0] == NOSTR_KIND_SIMPLE_GROUP_MEMBERS && self->dm_only_round &&
            !g_str_equal(types[i], "dm")))
        nostr_filter_tags_append(filter, "t", types[i], NULL);
  if (limit)
    nostr_filter_set_limit(filter, limit);
  nostr_filters_add(filters, filter);
  nostr_filter_free(filter);
}

gboolean
gh_buzz_workspace_configure_scope(GhBuzzWorkspace *self, GhRelayScope *scope)
{
  const gchar *url = self->record.relay_url; /* exact confirmed persisted record */
  if (!current(self, self->epoch) || !gh_relay_scope_add_url(scope, url, NULL) ||
      !gh_relay_scope_set_url_address_user_selected(scope, url, TRUE, NULL) ||
      !gh_auth_policy_apply_scope(gh_auth_policy_get_for_accounts(self->accounts), scope,
                                  GH_AUTH_PURPOSE_BUZZ_WORKSPACE, url, NULL))
    return FALSE;
  gh_relay_scope_require_authenticated_events(scope);
  return TRUE;
}


static void
sync_profile_titles(GhBuzzWorkspace *self)
{
  GListModel *dms = G_LIST_MODEL(self->dms);
  for (guint i = 0; i < g_list_model_get_n_items(dms); ++i) {
    g_autoptr(GhBuzzChannelItem) item = g_list_model_get_item(dms, i);
    if (item->room)
      gh_nip29_room_set_buzz_dm_names(item->room, self->profile_cache);
  }
}

static void
close_profile_scope(GhBuzzWorkspace *self)
{
  g_autoptr(GhRelayScope) scope = g_steal_pointer(&self->profile_scope);
  if (scope)
    gh_relay_scope_cancel(scope);
}

static void
stop_profiles(GhBuzzWorkspace *self)
{
  g_clear_handle_id(&self->profile_idle, g_source_remove);
  close_profile_scope(self);
  g_hash_table_remove_all(self->profile_batch);
  g_hash_table_remove_all(self->profile_queue);
  g_hash_table_remove_all(self->profile_cache);
}

static gboolean
unlisted_profile(gpointer key, gpointer value, gpointer data)
{
  (void)value;
  return !gh_buzz_workspace_get_member_role(data, key);
}

static void
prune_profiles(GhBuzzWorkspace *self)
{
  g_hash_table_foreach_remove(self->profile_queue, unlisted_profile, self);
  if (g_hash_table_foreach_remove(self->profile_cache, unlisted_profile, self)) {
    sync_profile_titles(self);
    g_signal_emit_by_name(self, "member-names-changed");
  }
}

static gchar *
profile_name(const gchar *json)
{
  g_autoptr(JsonParser) parser = json_parser_new();
  if (!json || strlen(json) > PROFILE_BYTES || !json_parser_load_from_data(parser, json, -1, NULL))
    return NULL;
  JsonNode *root = json_parser_get_root(parser);
  if (!root || !JSON_NODE_HOLDS_OBJECT(root))
    return NULL;
  JsonObject *obj = json_node_get_object(root);
  const gchar *fields[] = { "display_name", "name" };
  for (guint i = 0; i < G_N_ELEMENTS(fields); ++i) {
    JsonNode *node = json_object_get_member(obj, fields[i]);
    if (!node || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
      continue;
    const gchar *value = json_node_get_string(node);
    if (!value)
      continue;
    g_autoptr(GString) name = g_string_new(NULL);
    for (guint n = 0; *value && n < 48; ++n, value = g_utf8_next_char(value)) {
      gunichar ch = g_utf8_get_char(value);
      if (g_unichar_isspace(ch))
        g_string_append_c(name, ' ');
      else if (!g_unichar_iscntrl(ch) && g_unichar_type(ch) != G_UNICODE_FORMAT)
        g_string_append_unichar(name, ch);
    }
    g_strstrip(name->str);
    if (*name->str)
      return g_string_free(g_steal_pointer(&name), FALSE);
  }
  return NULL;
}

static gboolean start_profile_read(gpointer data);

static void
queue_profile_read(GhBuzzWorkspace *self)
{
  if (!self->profile_idle && !self->profile_scope && g_hash_table_size(self->profile_queue))
    self->profile_idle = g_idle_add(start_profile_read, self);
}

static void
profile_update(GhRelayScope *scope, const GhRelayUpdate *update, gpointer data)
{
  GhBuzzWorkspace *self = data;
  if (scope != self->profile_scope || !current(self, self->profile_epoch) ||
      self->state != GH_BUZZ_READY || g_strcmp0(update->url, self->record.relay_url))
    return;

  if (update->notice == GH_RELAY_NOTICE_EVENT && update->stored && update->authenticated &&
      update->event_json && update->event_id && strlen(update->event_json) <= PROFILE_BYTES * 2) {
    g_autoptr(NostrEvent) event = nostr_event_new();
    if (nostr_event_deserialize_signed(event, update->event_json, NULL) != NOSTR_EVENT_VALIDATION_OK ||
        nostr_event_get_kind(event) != 0)
      return;
    const gchar *author = nostr_event_get_pubkey(event);
    Snapshot *previous = author ? g_hash_table_lookup(self->profile_batch, author) : NULL;
    if (author && g_hash_table_contains(self->profile_batch, author) &&
        gh_buzz_workspace_get_member_role(self, author) && newer(previous, event, update->event_id)) {
      Snapshot *profile = snapshot_new(event, update);
      g_free(profile->wire);
      profile->wire = profile_name(nostr_event_get_content(event));
      g_hash_table_replace(self->profile_batch, g_strdup(author), profile);
    }
    return;
  }

  if (update->notice != GH_RELAY_NOTICE_EOSE && update->notice != GH_RELAY_NOTICE_DISCONNECTED &&
      update->notice != GH_RELAY_NOTICE_ERROR && update->notice != GH_RELAY_NOTICE_AUTH_REFUSED &&
      !(update->notice == GH_RELAY_NOTICE_CLOSED && !update->auth_retry_pending))
    return;

  gboolean names_changed = FALSE;
  GHashTableIter iter;
  gpointer author, value;
  g_hash_table_iter_init(&iter, self->profile_batch);
  while (g_hash_table_iter_next(&iter, &author, &value)) {
    Snapshot *profile = value;
    if (!gh_buzz_workspace_get_member_role(self, author))
      continue;
    const gchar *name = update->notice == GH_RELAY_NOTICE_EOSE && update->authenticated &&
      !update->incomplete && profile ? profile->wire : NULL;
    g_hash_table_replace(self->profile_cache, g_strdup(author), g_strdup(name ? name : ""));
    names_changed |= name != NULL;
  }
  close_profile_scope(self);
  g_hash_table_remove_all(self->profile_batch);
  queue_profile_read(self);
  if (names_changed) {
    sync_profile_titles(self);
    g_signal_emit_by_name(self, "member-names-changed");
  }
}

static gboolean
start_profile_read(gpointer data)
{
  GhBuzzWorkspace *self = data;
  self->profile_idle = 0;
  if (!current(self, self->epoch) || self->state != GH_BUZZ_READY)
    return G_SOURCE_REMOVE;
  const int kind = 0;
  NostrFilters *filters = nostr_filters_new();
  GHashTableIter iter;
  gpointer key;
  g_hash_table_iter_init(&iter, self->profile_queue);
  while (g_hash_table_size(self->profile_batch) < PROFILE_BATCH &&
         g_hash_table_iter_next(&iter, &key, NULL)) {
    if (gh_buzz_workspace_get_member_role(self, key)) {
      const gchar *author = key;
      NostrFilter *filter = nostr_filter_new();
      nostr_filter_set_kinds(filter, &kind, 1);
      nostr_filter_set_authors(filter, &author, 1);
      nostr_filter_set_limit(filter, 1);
      nostr_filters_add(filters, filter);
      nostr_filter_free(filter);
      g_hash_table_insert(self->profile_batch, g_strdup(key), NULL);
    }
    g_hash_table_iter_remove(&iter);
  }
  if (!g_hash_table_size(self->profile_batch)) {
    nostr_filters_free(filters);
    return G_SOURCE_REMOVE;
  }
  g_autoptr(GhRelayScope) scope = gh_relay_scope_new(self->generation, filters, profile_update, self);
  if (gh_buzz_workspace_configure_scope(self, scope)) {
    self->profile_epoch = self->epoch;
    self->profile_scope = gh_relay_scope_ref(scope);
    gh_relay_scope_start(scope);
  } else {
    g_hash_table_remove_all(self->profile_batch);
  }
  return G_SOURCE_REMOVE;
}

const gchar *
gh_buzz_workspace_member_name(GhBuzzWorkspace *self, const gchar *pubkey)
{
  const gchar *name = gh_buzz_workspace_get_member_role(self, pubkey)
    ? g_hash_table_lookup(self->profile_cache, pubkey) : NULL;
  return name && *name ? name : NULL;
}

void
gh_buzz_workspace_request_member_name(GhBuzzWorkspace *self, const gchar *pubkey)
{
  if (!current(self, self->epoch) || self->state != GH_BUZZ_READY ||
      !gh_buzz_workspace_get_member_role(self, pubkey) ||
      g_hash_table_contains(self->profile_cache, pubkey) ||
      g_hash_table_contains(self->profile_batch, pubkey) ||
      g_hash_table_size(self->profile_cache) + g_hash_table_size(self->profile_batch) +
      g_hash_table_size(self->profile_queue) >= PROFILE_EPOCH_LIMIT)
    return;
  g_hash_table_add(self->profile_queue, g_strdup(pubkey));
  queue_profile_read(self);
}

void
gh_buzz_workspace_request_dm_names(GhBuzzWorkspace *self, GhNip29Room *room)
{
  if (!current(self, self->epoch) || self->state != GH_BUZZ_READY ||
      g_strcmp0(self->record.relay_url, gh_nip29_room_get_relay_url(room)))
    return;
  g_auto(GStrv) peers = gh_nip29_room_dup_buzz_dm_peers(room);
  if (!peers)
    return;
  gh_nip29_room_set_buzz_dm_names(room, self->profile_cache);
  for (guint i = 0; peers[i]; ++i)
    gh_buzz_workspace_request_member_name(self, peers[i]);
}

static gboolean
open_scope(GhBuzzWorkspace *self, ScopeKind which, NostrFilters *filters)
{
  if (!current(self, self->epoch)) {
    nostr_filters_free(filters);
    return FALSE;
  }
  g_autoptr(GhRelayScope) scope = gh_relay_scope_new(self->generation, filters, scope_update, self);
  if (!gh_buzz_workspace_configure_scope(self, scope))
    return FALSE;
  if (which == DIRECTORY || which == MEMBERS)
    gh_relay_scope_set_backfill_paging(scope, self->limit, GH_NIP29_SERVICE_MAX_PAGES);
  self->scopes[which] = gh_relay_scope_ref(scope);
  gh_relay_scope_start(scope);
  return TRUE;
}

static void
begin_named(GhBuzzWorkspace *self)
{
  if (self->scopes[NAMED] || self->state != GH_BUZZ_READY)
    return;
  GHashTableIter iter;
  gpointer key;
  g_hash_table_iter_init(&iter, self->named);
  if (!g_hash_table_iter_next(&iter, &key, NULL)) {
    if (self->directory_done && self->membership_done) {
      finish_refresh(self, !self->incomplete);
    }
    return;
  }
  g_clear_pointer(&self->named_members, snapshot_free);
  self->named_dm_metadata = FALSE;
  self->named_metadata_seen = FALSE;
  self->named_id = g_strdup(key);
  g_hash_table_iter_remove(&iter);
  NostrFilters *filters = nostr_filters_new();
  const int kinds[] = {NOSTR_KIND_SIMPLE_GROUP_METADATA, NOSTR_KIND_SIMPLE_GROUP_MEMBERS};
  add_filter(self, filters, &kinds[0], 1, self->named_id, FALSE, FALSE, 1);
  add_filter(self, filters, &kinds[1], 1, self->named_id, FALSE, FALSE, 1);
  if (!open_scope(self, NAMED, filters)) {
    finish_lookup(self, self->named_id, FALSE);
    g_signal_emit(self, channel_read_finished, 0, self->named_id);
    g_hash_table_remove(self->notice_reads, self->named_id);
    g_clear_pointer(&self->named_id, g_free);
    set_incomplete(self, TRUE);
    finish_refresh(self, FALSE);
  }
}

static void
begin_round(GhBuzzWorkspace *self, gboolean dm_only)
{
  if (self->scopes[MEMBERS] || self->scopes[DIRECTORY])
    return;
  self->dm_only_round = dm_only;
  self->directory_done = dm_only;
  self->membership_done = self->round_partial = FALSE;
  set_incomplete(self, FALSE);
  g_hash_table_remove_all(self->round_members);
  g_hash_table_remove_all(self->round_notices);
  NostrFilters *members = nostr_filters_new();
  const int kinds[] = {NOSTR_KIND_SIMPLE_GROUP_METADATA, NOSTR_KIND_SIMPLE_GROUP_MEMBERS};
  add_filter(self, members, &kinds[1], 1, NULL, TRUE, TRUE, 0);
  if (dm_only) {
    if (!open_scope(self, MEMBERS, members))
      stop_round(self);
    return;
  }
  NostrFilters *directory = nostr_filters_new();
  add_filter(self, directory, &kinds[0], 1, NULL, FALSE, TRUE, 0);
  if (!open_scope(self, MEMBERS, members)) {
    nostr_filters_free(directory);
  } else if (open_scope(self, DIRECTORY, directory)) {
    return;
  }
  gh_buzz_workspace_suspend(self);
  state_set(self, GH_BUZZ_ERROR, "Could not open Workspace discovery");
}

typedef struct {
  GhBuzzWorkspace *workspace;
  guint64 epoch;
} Probe;

static void
probed(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  Probe *probe = data;
  g_autoptr(GhBuzzWorkspace) self = probe->workspace;
  guint64 epoch = probe->epoch;
  g_free(probe);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNip11Document) doc = gh_nip11_fetch_document_finish(result, &error);
  if (!current(self, epoch))
    return;
  if (!doc) {
    state_set(self, GH_BUZZ_OFFLINE, "Could not read the Workspace relay document");
    return;
  }
  if (!supported(doc)) {
    state_set(self, GH_BUZZ_UNSUPPORTED, "This relay does not advertise supported Workspace access");
    return;
  }
  gboolean key_changed = g_strcmp0(self->record.relay_pubkey, gh_nip11_document_get_self(doc)) != 0;
  if (!gh_buzz_read_state_configure(self->read_state, gh_nip11_document_get_buzz_v1(doc), key_changed)) {
    state_set(self, GH_BUZZ_ERROR, "Could not reset Workspace read state");
    return;
  }
  if (key_changed) {
    g_clear_pointer(&self->visibility, snapshot_free);
    g_clear_pointer(&self->hidden_dms, g_hash_table_unref);
  }
  g_strfreev(self->extensions);
  self->extensions = g_strdupv((gchar **)gh_nip11_document_get_supported_extensions(doc));
  g_free((gpointer)self->record.relay_pubkey);
  self->record.relay_pubkey = g_strdup(gh_nip11_document_get_self(doc));
  g_free((gpointer)self->record.display_name);
  self->record.display_name = g_strdup(gh_nip11_document_get_name(doc));
  if (!gh_store_buzz_update_workspace(self->store, &self->record, NULL)) {
    state_set(self, GH_BUZZ_ERROR, "Could not save Workspace information");
    return;
  }
  gh_buzz_workspace_observe_icon(self, doc);
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_NAME]);
  guint limit = gh_nip11_document_get_max_limit(doc);
  gsize n_nips = 0;
  const guint *nips = gh_nip11_document_get_supported_nips(doc, &n_nips);
  self->search_supported = FALSE;
  for (gsize i = 0; i < n_nips; i++)
    self->search_supported |= nips[i] == 50;
  self->limit = limit ? MIN(limit, GH_NIP29_SERVICE_PAGE_LIMIT) : GH_NIP29_SERVICE_PAGE_LIMIT;
  NostrFilters *filters = nostr_filters_new();
  const int roster = GH_BUZZ_KIND_ROSTER;
  const int notices[] = {GH_BUZZ_KIND_MEMBER_ADDED, GH_BUZZ_KIND_MEMBER_REMOVED};
  add_filter(self, filters, &roster, 1, NULL, FALSE, FALSE, 1);
  const int visibility = GH_BUZZ_KIND_DM_VISIBILITY;
  add_filter(self, filters, &visibility, 1, NULL, TRUE, FALSE, 1);
  add_filter(self, filters, notices, G_N_ELEMENTS(notices), NULL, TRUE, TRUE, self->limit);
  state_set(self, GH_BUZZ_CONNECTING, NULL);
  if (!open_scope(self, LIVE, filters)) {
    gh_buzz_workspace_suspend(self);
    state_set(self, GH_BUZZ_ERROR, "Could not open this Workspace");
  }
}

void
gh_buzz_workspace_retry(GhBuzzWorkspace *self)
{
  if (!self->store || self->removing || self->state == GH_BUZZ_CLAIMING)
    return;
  gh_buzz_workspace_suspend(self);
  const gchar *npub = gh_account_controller_get_active_npub(self->accounts);
  g_autofree gchar *active = npub ? gh_identity_pubkey_hex(npub) : NULL;
  self->generation = g_strcmp0(active, self->account) == 0 ?
    gh_account_controller_get_generation(self->accounts) : 0;
  if (!current(self, self->epoch) ||
      !gh_relay_deny_policy_check(self->generation, self->record.relay_url, FALSE, NULL)) {
    state_set(self, GH_BUZZ_OFFLINE, NULL);
    return;
  }
  self->cancel = g_cancellable_new();
  Probe *probe = g_new0(Probe, 1);
  probe->workspace = g_object_ref(self);
  probe->epoch = self->epoch;
  state_set(self, GH_BUZZ_PROBING, NULL);
  gh_nip11_fetch_document_async(self->http, self->record.relay_url, self->cancel, probed, probe);
}

GhNip29Op *
gh_buzz_workspace_join_channel(GhBuzzWorkspace *self, const gchar *id, GError **error)
{
  Snapshot *meta = id ? g_hash_table_lookup(self->directory, id) : NULL;
  if (current(self, self->epoch) && self->state == GH_BUZZ_READY && meta)
    return gh_nip29_service_join_managed(self->groups, self->record.relay_url, self->generation,
                                         self->epoch, meta->wire, error);
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                      "This Workspace channel is not available");
  return NULL;
}

static void
join_room_queued(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data;
  GhBuzzWorkspace *self = g_task_get_source_object(task);
  guint64 *epoch = g_task_get_task_data(task);
  g_autoptr(GError) error = NULL;
  GhNip29Op *op = gh_nip29_service_join_managed_finish(GH_NIP29_SERVICE(source), result, &error);
  if (!op)
    g_task_return_error(task, g_steal_pointer(&error));
  else if (!current(self, *epoch)) {
    g_object_unref(op);
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Workspace access changed");
  } else {
    g_task_return_pointer(task, op, g_object_unref);
  }
}

void
gh_buzz_workspace_join_channel_async(GhBuzzWorkspace *self, const gchar *id,
                                     GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(self, NULL, callback, data);
  g_task_set_source_tag(task, gh_buzz_workspace_join_channel_async);
  Snapshot *meta = id ? g_hash_table_lookup(self->directory, id) : NULL;
  if (!current(self, self->epoch) || self->state != GH_BUZZ_READY || !meta) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                            "This Workspace channel is not available");
    return;
  }
  g_task_set_task_data(task, g_memdup2(&self->epoch, sizeof self->epoch), g_free);
  gh_nip29_service_join_managed_async(self->groups, self->record.relay_url, self->generation,
                                     self->epoch, meta->wire, join_room_queued,
                                     g_steal_pointer(&task));
}

GhNip29Op *
gh_buzz_workspace_join_channel_finish(GhBuzzWorkspace *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self) &&
                      g_async_result_is_tagged(result, gh_buzz_workspace_join_channel_async), NULL);
  return g_task_propagate_pointer(G_TASK(result), error);
}

typedef struct {
  guint64 epoch;
  GCancellable *cancel, *workspace, *caller;
  gulong workspace_id, caller_id;
} Request;

static void
cancel_request(GCancellable *source, gpointer data)
{
  (void)source;
  g_cancellable_cancel(data);
}

static void
request_free(gpointer data)
{
  Request *r = data;
  if (r->workspace_id) g_cancellable_disconnect(r->workspace, r->workspace_id);
  if (r->caller_id) g_cancellable_disconnect(r->caller, r->caller_id);
  g_clear_object(&r->workspace);
  g_clear_object(&r->caller);
  g_clear_object(&r->cancel);
  g_free(r);
}

static Request *
request_new(GhBuzzWorkspace *self, GTask *task, GCancellable *caller)
{
  Request *r = g_new0(Request, 1);
  r->epoch = self->epoch;
  r->workspace = g_object_ref(self->cancel);
  r->cancel = g_cancellable_new();
  r->workspace_id = g_cancellable_connect(r->workspace, G_CALLBACK(cancel_request), r->cancel, NULL);
  if (caller) {
    r->caller = g_object_ref(caller);
    r->caller_id = g_cancellable_connect(caller, G_CALLBACK(cancel_request), r->cancel, NULL);
  }
  g_task_set_task_data(task, r, request_free);
  return r;
}

gboolean
gh_buzz_workspace_can_search(GhBuzzWorkspace *self, GhNip29Room *room)
{
  return self->search_supported && self->state == GH_BUZZ_READY && self->cancel &&
    current(self, self->epoch) && gh_nip29_room_get_buzz_access(room) &&
    !gh_nip29_room_get_buzz_dm(room) &&
    g_strcmp0(gh_nip29_room_get_relay_url(room), self->record.relay_url) == 0;
}

typedef struct {
  GhNip29Room *room;
  GhRelayScope *scope;
  GSource *cancel;
  GPtrArray *hits;
  GHashTable *seen;
  gulong access;
  gchar *id;
  guint limit;
} Search;

static void
search_projected(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data;
  g_autoptr(GError) error = NULL;
  GPtrArray *hits = gh_nip29_room_project_search_hits_finish(GH_NIP29_ROOM(source), result, &error);
  if (hits)
    g_task_return_pointer(task, hits, (GDestroyNotify)g_ptr_array_unref);
  else
    g_task_return_error(task, g_steal_pointer(&error));
}

static void
search_complete(GTask *task, gint code)
{
  Search *search = g_object_steal_data(G_OBJECT(task), "search");
  gh_relay_scope_cancel(search->scope);
  gh_relay_scope_unref(search->scope);
  g_source_destroy(search->cancel);
  g_source_unref(search->cancel);
  g_signal_handler_disconnect(search->room, search->access);
  g_hash_table_unref(search->seen);
  if (code < 0) {
    /* Project only at EOSE: a deletion or edit may have committed after an
     * EVENT. Only verified and bounded candidates reach the store worker. */
    Request *r = g_task_get_task_data(task);
    gh_nip29_room_project_search_hits_async(search->room, search->hits, r->cancel,
                                           search_projected, task);
  } else {
    g_task_return_new_error(task, G_IO_ERROR, code, "Workspace search did not complete");
    g_object_unref(task);
  }
  g_ptr_array_unref(search->hits);
  g_free(search->id);
  g_free(search);
}

static gboolean
search_cancelled(GCancellable *cancel, gpointer data)
{
  (void)cancel;
  search_complete(data, G_IO_ERROR_CANCELLED);
  return G_SOURCE_REMOVE;
}

static void
search_access_changed(GhNip29Room *room, GParamSpec *pspec, GTask *task)
{
  (void)pspec;
  if (!gh_nip29_room_get_buzz_access(room))
    search_complete(task, G_IO_ERROR_CANCELLED);
}

static void
search_update(GhRelayScope *scope, const GhRelayUpdate *update, gpointer data)
{
  (void)scope;
  GTask *task = data;
  GhBuzzWorkspace *self = g_task_get_source_object(task);
  Request *r = g_task_get_task_data(task);
  Search *search = g_object_get_data(G_OBJECT(task), "search");
  if (g_strcmp0(update->url, self->record.relay_url) != 0)
    return;
  if (g_cancellable_is_cancelled(r->cancel) || !current(self, r->epoch) ||
      !gh_buzz_workspace_can_search(self, search->room)) {
    search_complete(task, G_IO_ERROR_CANCELLED);
  } else if (update->notice == GH_RELAY_NOTICE_EOSE) {
    search_complete(task, update->authenticated && !update->incomplete ? -1 : G_IO_ERROR_FAILED);
  } else if (update->notice == GH_RELAY_NOTICE_DISCONNECTED || update->notice == GH_RELAY_NOTICE_ERROR ||
             update->notice == GH_RELAY_NOTICE_AUTH_REFUSED ||
             (update->notice == GH_RELAY_NOTICE_CLOSED && !update->auth_retry_pending)) {
    search_complete(task, G_IO_ERROR_FAILED);
  } else if (update->notice == GH_RELAY_NOTICE_EVENT && update->authenticated && update->stored &&
             search->hits->len < search->limit) {
    g_autoptr(GhMessage) hit = gh_nip29_room_decode_search_event(search->room, update->event_json);
    gint kind = hit ? gh_message_get_kind(hit) : 0;
    gboolean forum = gh_nip29_room_get_buzz_forum(search->room);
    if (hit && (forum ? (kind == GH_BUZZ_KIND_FORUM_POST || kind == GH_BUZZ_KIND_FORUM_COMMENT)
                     : kind != GH_BUZZ_KIND_FORUM_POST) &&
        (!search->id || g_str_equal(search->id, gh_message_get_rumor_id(hit))) &&
        (!gh_message_get_expires_at(hit) || gh_message_get_expires_at(hit) > now(self)) &&
        g_hash_table_add(search->seen, g_strdup(gh_message_get_rumor_id(hit))))
      g_ptr_array_add(search->hits, g_steal_pointer(&hit));
  }
}

static void
search_read(GhBuzzWorkspace *self, GhNip29Room *room, const gchar *query, const gchar *id,
            GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(self, cancel, callback, data);
  if (g_task_return_error_if_cancelled(task))
    return;
  if ((id ? strlen(id) != 64 || strspn(id, "0123456789abcdef") != 64 : !query || !*query) ||
      !gh_buzz_workspace_can_search(self, room)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Channel search unavailable");
    return;
  }
  Request *r = request_new(self, task, cancel);
  g_object_set_data_full(G_OBJECT(task), "search-room", g_object_ref(room), g_object_unref);
  guint limit = id ? 1 : MIN(50, self->limit);
  NostrFilters *filters = nostr_filters_new();
  NostrFilter *filter = nostr_filter_new();
  const int kinds[] = { 9, GH_BUZZ_KIND_RICH };
  const int forum_kinds[] = { GH_BUZZ_KIND_FORUM_POST, GH_BUZZ_KIND_FORUM_COMMENT };
  nostr_filter_set_kinds(filter, gh_nip29_room_get_buzz_forum(room) ? forum_kinds : kinds,
                        G_N_ELEMENTS(kinds));
  nostr_filter_tags_append(filter, "h", gh_nip29_room_get_group_id(room), NULL);
  if (id)
    nostr_filter_set_ids(filter, &id, 1);
  else
    nostr_filter_set_search(filter, query);
  nostr_filter_set_limit(filter, limit);
  nostr_filters_add(filters, filter);
  nostr_filter_free(filter);
  g_autoptr(GhRelayScope) scope = gh_relay_scope_new(self->generation, filters, search_update, task);
  if (!gh_buzz_workspace_configure_scope(self, scope)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not open channel search");
    return;
  }
  Search *search = g_new0(Search, 1);
  search->room = room; /* retained by the task through completion */
  search->scope = gh_relay_scope_ref(scope);
  search->hits = g_ptr_array_new_with_free_func(g_object_unref);
  search->seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  search->limit = limit;
  search->id = g_strdup(id);
  search->access = g_signal_connect(room, "notify::buzz-access", G_CALLBACK(search_access_changed), task);
  search->cancel = g_cancellable_source_new(r->cancel);
  g_source_set_callback(search->cancel, G_SOURCE_FUNC(search_cancelled), task, NULL);
  g_source_attach(search->cancel, g_task_get_context(task));
  g_object_set_data(G_OBJECT(task), "search", search);
  /* The running search owns the task until the first terminal boundary. */
  g_steal_pointer(&task);
  gh_relay_scope_start(scope);
}

void
gh_buzz_workspace_search_async(GhBuzzWorkspace *self, GhNip29Room *room, const gchar *query,
                              GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  search_read(self, room, query, NULL, cancel, callback, data);
}

void
gh_buzz_workspace_lookup_search_message_async(GhBuzzWorkspace *self, GhNip29Room *room, const gchar *id,
                                              GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  search_read(self, room, NULL, id, cancel, callback, data);
}

GPtrArray *
gh_buzz_workspace_search_finish(GhBuzzWorkspace *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self), NULL);
  Request *r = g_task_get_task_data(G_TASK(result));
  GhNip29Room *room = g_object_get_data(G_OBJECT(result), "search-room");
  if (r && (!current(self, r->epoch) || !gh_buzz_workspace_can_search(self, room))) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Workspace access changed");
    return NULL;
  }
  return g_task_propagate_pointer(G_TASK(result), error);
}

static gboolean
invite_available(GhBuzzWorkspace *self, GTask *task)
{
  if (current(self, self->epoch) &&
      (self->state == GH_BUZZ_INVITE_REQUIRED || self->state == GH_BUZZ_ACCESS_REMOVED) &&
      !self->record.claim_pending)
    return TRUE;
  g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                          "Workspace admission must be checked before claiming an invite");
  return FALSE;
}

static void
workspace_policy_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autoptr(GTask) task = data;
  GhBuzzWorkspace *self = g_task_get_source_object(task);
  Request *r = g_task_get_task_data(task);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhBuzzPolicy) policy = gh_buzz_http_policy_finish(result, &error);
  if (!current(self, r->epoch))
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Workspace access changed");
  else if (!policy)
    g_task_return_error(task, g_steal_pointer(&error));
  else
    g_task_return_pointer(task, g_steal_pointer(&policy), (GDestroyNotify)gh_buzz_http_policy_free);
}

void
gh_buzz_workspace_policy_async(GhBuzzWorkspace *self, GCancellable *cancel,
                              GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(self, cancel, callback, data);
  if (!invite_available(self, task))
    return;
  if (!self->cancel)
    self->cancel = g_cancellable_new();
  Request *r = request_new(self, task, cancel);
  gh_buzz_http_policy_async(self->http, self->record.relay_url, self->generation,
                            r->cancel, workspace_policy_done, g_object_ref(task));
}

GhBuzzPolicy *
gh_buzz_workspace_policy_finish(GhBuzzWorkspace *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self), NULL);
  return g_task_propagate_pointer(G_TASK(result), error);
}

static void
workspace_claim_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autoptr(GTask) task = data;
  GhBuzzWorkspace *self = g_task_get_source_object(task);
  Request *r = g_task_get_task_data(task);
  g_autoptr(GError) error = NULL;
  gboolean accepted = gh_buzz_http_claim_finish(result, &error);
  if (!current(self, r->epoch)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "Workspace changed; the invite use may already have been consumed");
    return;
  }
  /* Even cancelled or malformed responses may have committed remotely. */
  state_set(self, GH_BUZZ_CONNECTING, NULL);
  gh_buzz_workspace_retry(self);
  if (accepted)
    g_task_return_boolean(task, TRUE);
  else
    g_task_return_error(task, g_steal_pointer(&error));
}

void
gh_buzz_workspace_claim_async(GhBuzzWorkspace *self, const gchar *invite, const gchar *version,
                             gboolean age, GCancellable *cancel, GAsyncReadyCallback callback,
                             gpointer data)
{
  g_autoptr(GTask) task = g_task_new(self, cancel, callback, data);
  if (g_task_return_error_if_cancelled(task) || !invite_available(self, task))
    return;
  g_autoptr(GError) error = NULL;
  g_autofree gchar *code = gh_buzz_http_invite_code(self->record.relay_url, invite, &error);
  if (!code) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  self->record.claim_pending = TRUE;
  if (!gh_store_buzz_update_workspace(self->store, &self->record, &error)) {
    self->record.claim_pending = FALSE;
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  if (!self->cancel)
    self->cancel = g_cancellable_new();
  Request *r = request_new(self, task, cancel);
  state_set(self, GH_BUZZ_CLAIMING, NULL);
  gh_buzz_http_claim_async(self->http, self->accounts, self->account, self->generation,
    self->record.relay_url, code, version, age, r->cancel, workspace_claim_done, g_object_ref(task));
}

gboolean
gh_buzz_workspace_claim_finish(GhBuzzWorkspace *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
  return g_task_propagate_boolean(G_TASK(result), error);
}

static gboolean
refresh_cancelled(GCancellable *cancel, gpointer data)
{
  (void)cancel;
  g_autoptr(GhBuzzWorkspace) self = g_object_ref(data);
  if (self->directory_done && self->membership_done && self->named_id &&
      g_strcmp0(self->lookup_id, self->named_id) != 0) {
    close_scope(self, NAMED);
    if (g_hash_table_contains(self->notice_reads, self->named_id))
      g_hash_table_add(self->named, g_strdup(self->named_id));
    g_clear_pointer(&self->named_id, g_free);
    g_clear_pointer(&self->named_members, snapshot_free);
  }
  stop_round(self);
  begin_named(self);
  return G_SOURCE_REMOVE;
}

static gboolean
lookup_cancelled(GCancellable *cancel, gpointer data)
{
  (void)cancel;
  g_autoptr(GhBuzzWorkspace) self = g_object_ref(data);
  const gchar *id = self->lookup_id;
  gboolean reconcile = id && (g_hash_table_contains(self->notice_reads, id) ||
    (g_hash_table_contains(self->members, id) && !g_hash_table_contains(self->directory, id)));
  if (id && g_strcmp0(self->named_id, id) == 0) {
    close_scope(self, NAMED);
    g_clear_pointer(&self->named_id, g_free);
    g_clear_pointer(&self->named_members, snapshot_free);
  }
  if (id) {
    if (reconcile)
      g_hash_table_add(self->named, g_strdup(id));
    else
      g_hash_table_remove(self->named, id);
  }
  finish_lookup(self, NULL, FALSE);
  begin_named(self);
  return G_SOURCE_REMOVE;
}

static GSource *
watch_cancel(GTask *task, GCancellable *cancel, GCancellableSourceFunc function)
{
  if (!cancel)
    return NULL;
  GSource *source = g_cancellable_source_new(cancel);
  g_source_set_callback(source, G_SOURCE_FUNC(function), g_task_get_source_object(task), NULL);
  g_source_attach(source, g_task_get_context(task));
  return source;
}

static void
refresh_async(GhBuzzWorkspace *self, gboolean dm_only, GCancellable *cancel,
              GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(self, cancel, callback, data);
  if (g_task_return_error_if_cancelled(task))
    return;
  if (!current(self, self->epoch) || self->state != GH_BUZZ_READY || self->refresh) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PENDING,
                            "Cannot refresh this Workspace right now");
    return;
  }
  self->refresh = g_object_ref(task);
  self->refresh_cancel = watch_cancel(task, cancel, refresh_cancelled);
  if (dm_only && (self->scopes[DIRECTORY] || self->scopes[MEMBERS] || self->scopes[NAMED]))
    self->dm_refresh_queued = TRUE;
  else
    begin_round(self, dm_only);
}

void
gh_buzz_workspace_refresh_channels_async(GhBuzzWorkspace *self, GCancellable *cancel,
                                         GAsyncReadyCallback callback, gpointer data)
{
  refresh_async(self, FALSE, cancel, callback, data);
}

void
gh_buzz_workspace_refresh_dms_async(GhBuzzWorkspace *self, GCancellable *cancel,
                                    GAsyncReadyCallback callback, gpointer data)
{
  refresh_async(self, TRUE, cancel, callback, data);
}

gboolean
gh_buzz_workspace_refresh_channels_finish(GhBuzzWorkspace *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
  return g_task_propagate_boolean(G_TASK(result), error);
}

void
gh_buzz_workspace_lookup_channel_async(GhBuzzWorkspace *self, const gchar *id, GCancellable *cancel,
                                       GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(self, cancel, callback, data);
  if (g_task_return_error_if_cancelled(task))
    return;
  if (!id || !g_uuid_string_is_valid(id) || self->lookup || !current(self, self->epoch) ||
      self->state != GH_BUZZ_READY) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PENDING, "Cannot look up this channel");
    return;
  }
  self->lookup = g_object_ref(task);
  self->lookup_cancel = watch_cancel(task, cancel, lookup_cancelled);
  self->lookup_id = g_strdup(id);
  if (g_strcmp0(self->named_id, id) != 0)
    g_hash_table_add(self->named, g_strdup(id));
  begin_named(self);
}

GhBuzzChannelItem *
gh_buzz_workspace_lookup_channel_finish(GhBuzzWorkspace *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self), NULL);
  return g_task_propagate_pointer(G_TASK(result), error);
}

gboolean
gh_buzz_workspace_supports_extension(GhBuzzWorkspace *self, const gchar *extension)
{
  return self->state == GH_BUZZ_READY && self->extensions &&
    g_strv_contains((const gchar *const *)self->extensions, extension);
}

GhNip29Room *
gh_buzz_workspace_dup_channel_room(GhBuzzWorkspace *self, const gchar *id)
{
  if (!current(self, self->epoch) || self->state != GH_BUZZ_READY)
    return NULL;
  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup(self->groups, self->record.relay_url, id);
  if (!room || !gh_nip29_room_get_buzz_access(room) || gh_nip29_room_get_buzz_dm(room))
    return NULL;
  return g_steal_pointer(&room);
}

static void
admin_receipt(GhNip29Op *op, GParamSpec *pspec, GhBuzzWorkspace *self)
{
  (void)pspec;
  GhNip29OpResult result = gh_nip29_op_get_result(op);
  if (!gh_nip29_op_result_is_final(result))
    return;
  g_signal_handlers_disconnect_by_func(op, admin_receipt, self);
  if (!current(self, self->epoch) || self->state != GH_BUZZ_READY ||
      (result != GH_NIP29_OP_ACCEPTED && result != GH_NIP29_OP_DUPLICATE))
    return;
  /* Receipt schedules a read; it is never applied to the channel model. */
  g_hash_table_add(self->named, g_strdup(gh_nip29_op_get_group_id(op)));
  begin_named(self);
}

GhNip29Op *
gh_buzz_workspace_enqueue_admin(GhBuzzWorkspace *self, const gchar *id, NostrEvent *event,
                               GError **error)
{
  if (!current(self, self->epoch) || self->state != GH_BUZZ_READY) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Workspace access changed");
    return NULL;
  }
  GhNip29Op *op = gh_nip29_service_enqueue_buzz_admin(self->groups, self->record.relay_url,
    self->generation, self->epoch, id, event, error);
  if (op) {
    g_signal_connect_object(op, "notify::result", G_CALLBACK(admin_receipt), self, 0);
    admin_receipt(op, NULL, self);
  }
  return op;
}

static void
admin_enqueued(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data;
  GhBuzzWorkspace *self = g_task_get_source_object(task);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNip29Op) op = gh_nip29_service_enqueue_buzz_admin_finish(GH_NIP29_SERVICE(source),
                                                                      result, &error);
  if (!op) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  const guint64 *epoch = g_task_get_task_data(task);
  if (!current(self, *epoch) || self->state != GH_BUZZ_READY) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Workspace access changed");
    return;
  }
  g_signal_connect_object(op, "notify::result", G_CALLBACK(admin_receipt), self, 0);
  admin_receipt(op, NULL, self);
  g_task_return_pointer(task, g_steal_pointer(&op), g_object_unref);
}

void
gh_buzz_workspace_enqueue_admin_async(GhBuzzWorkspace *self, const gchar *id, NostrEvent *event,
                                     GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(self, NULL, callback, data);
  if (!current(self, self->epoch) || self->state != GH_BUZZ_READY) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Workspace access changed");
    return;
  }
  guint64 *epoch = g_new(guint64, 1);
  *epoch = self->epoch;
  g_task_set_task_data(task, epoch, g_free);
  gh_nip29_service_enqueue_buzz_admin_async(self->groups, self->record.relay_url, self->generation,
                                            *epoch, id, event, admin_enqueued, g_steal_pointer(&task));
}

GhBuzzSignInFailure
gh_buzz_workspace_get_sign_in_failure(GhBuzzWorkspace *self)
{
  return self->sign_in_failure;
}

static void
get_property(GObject *object, guint prop, GValue *value, GParamSpec *pspec)
{
  GhBuzzWorkspace *self = GH_BUZZ_WORKSPACE(object);
  switch (prop) {
  case PROP_URL: g_value_set_string(value, self->record.relay_url); break;
  case PROP_ICON: g_value_set_string(value, self->icon); break;
  case PROP_NAME: g_value_set_string(value, gh_buzz_workspace_get_display_name(self)); break;
  case PROP_DETAIL: g_value_set_string(value, self->detail); break;
  case PROP_STATE: g_value_set_uint(value, self->state); break;
  case PROP_INCOMPLETE: g_value_set_boolean(value, self->incomplete); break;
  case PROP_ROSTER_AVAILABLE: g_value_set_boolean(value, self->roster_available); break;
  case PROP_CHANNELS: g_value_set_object(value, self->channels); break;
  case PROP_DMS: g_value_set_object(value, self->dms); break;
  case PROP_DM_VISIBILITY_READY: g_value_set_boolean(value, self->visibility_ready); break;
  case PROP_ROSTER: g_value_set_object(value, self->roster); break;
  default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop, pspec);
  }
}

static void
gh_buzz_workspace_finalize(GObject *object)
{
  GhBuzzWorkspace *self = GH_BUZZ_WORKSPACE(object);
  stop_profiles(self);
  g_hash_table_unref(self->profile_batch);
  g_hash_table_unref(self->profile_queue);
  g_hash_table_unref(self->profile_cache);
  g_free((gpointer)self->record.relay_url);
  g_free((gpointer)self->record.display_name);
  g_free((gpointer)self->record.relay_pubkey);
  gh_buzz_presence_free(self->presence);
  gh_buzz_read_state_free(self->read_state);
  g_free(self->ephemeral_channel);
  g_free(self->account);
  g_free(self->detail);
  g_free(self->roster_id);
  g_strfreev(self->extensions);
  g_free(self->named_id);
  g_hash_table_unref(self->directory);
  g_hash_table_unref(self->members);
  g_hash_table_unref(self->round_members);
  g_hash_table_unref(self->notices);
  g_hash_table_unref(self->round_notices);
  g_clear_pointer(&self->named_members, snapshot_free);
  g_hash_table_unref(self->named);
  g_hash_table_unref(self->notice_reads);
  g_object_unref(self->channels);
  g_clear_pointer(&self->hidden_dms, g_hash_table_unref);
  g_clear_pointer(&self->visibility, snapshot_free);
  g_hash_table_unref(self->dm_commands);
  g_hash_table_unref(self->community_targets);
  g_free(self->icon);
  g_object_unref(self->dms);
  g_object_unref(self->roster);
  g_clear_pointer(&self->roster_roles, g_hash_table_unref);
  G_OBJECT_CLASS(gh_buzz_workspace_parent_class)->finalize(object);
}

static void
gh_buzz_workspace_class_init(GhBuzzWorkspaceClass *klass)
{
  GObjectClass *object = G_OBJECT_CLASS(klass);
  object->get_property = get_property;
  object->finalize = gh_buzz_workspace_finalize;
  g_signal_new("member-names-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
               0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  g_signal_new("ephemeral-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
               0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  g_signal_new("read-state-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
               0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  GParamFlags flags = G_PARAM_READABLE | G_PARAM_STATIC_STRINGS;
  props[PROP_URL] = g_param_spec_string("relay-url", NULL, NULL, NULL, flags);
  props[PROP_ICON] = g_param_spec_string("icon", NULL, NULL, NULL, flags);
  props[PROP_NAME] = g_param_spec_string("display-name", NULL, NULL, NULL, flags);
  props[PROP_DETAIL] = g_param_spec_string("detail", NULL, NULL, NULL, flags);
  props[PROP_STATE] = g_param_spec_uint("state", NULL, NULL, GH_BUZZ_PROBING, GH_BUZZ_ERROR,
                                        GH_BUZZ_PROBING, flags);
  props[PROP_INCOMPLETE] = g_param_spec_boolean("discovery-incomplete", NULL, NULL, FALSE, flags);
  props[PROP_ROSTER_AVAILABLE] = g_param_spec_boolean("roster-available", NULL, NULL, FALSE, flags);
  props[PROP_CHANNELS] = g_param_spec_object("channels", NULL, NULL, G_TYPE_LIST_MODEL, flags);
  props[PROP_DMS] = g_param_spec_object("dms", NULL, NULL, G_TYPE_LIST_MODEL, flags);
  props[PROP_DM_VISIBILITY_READY] = g_param_spec_boolean("dm-visibility-ready", NULL, NULL, FALSE, flags);
  props[PROP_ROSTER] = g_param_spec_object("roster", NULL, NULL, G_TYPE_LIST_MODEL, flags);
  g_object_class_install_properties(object, N_PROPERTIES, props);
  /* UI may stop showing receipt progress when the evidence read terminates.
   * This signal doesn't mean the read was successful or verified. */
  channel_read_finished = g_signal_new("channel-read-finished", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
gh_buzz_workspace_init(GhBuzzWorkspace *self)
{
  self->channels = g_list_store_new(GH_TYPE_BUZZ_CHANNEL_ITEM);
  self->dms = g_list_store_new(GH_TYPE_BUZZ_CHANNEL_ITEM);
  self->community_targets = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  self->dm_commands = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
  self->roster = g_list_store_new(GH_TYPE_BUZZ_MEMBER);
  self->profile_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  self->profile_batch = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, snapshot_free);
  self->profile_queue = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  self->directory = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, snapshot_free);
  self->members = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, snapshot_free);
  self->round_members = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, snapshot_free);
  self->notices = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, snapshot_free);
  self->round_notices = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  self->named = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  self->notice_reads = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

GhBuzzWorkspace *
gh_buzz_workspace_new(const GhStoreBuzzWorkspace *row, GhStore *store,
                      GhAccountController *accounts, GhNip29Service *groups, GhNetHttp *http)
{
  GhBuzzWorkspace *self = g_object_new(GH_TYPE_BUZZ_WORKSPACE, NULL);
  self->record = *row;
  self->record.relay_url = g_strdup(row->relay_url);
  self->record.display_name = g_strdup(row->display_name);
  self->record.relay_pubkey = g_strdup(row->relay_pubkey);
  self->account = g_strdup(gh_store_get_account_pubkey(store));
  self->store = store;
  self->accounts = accounts;
  self->groups = groups;
  g_signal_connect_object(groups, "managed-room-prepared", G_CALLBACK(room_prepared), self, 0);
  self->http = http;
  self->presence = gh_buzz_presence_new(self, accounts, http, gh_store_get_clock(store),
                                       self->account, row->relay_url);
  self->read_state = gh_buzz_read_state_new(self, store, accounts, groups, http);
  return self;
}

const gchar *gh_buzz_workspace_get_relay_url(GhBuzzWorkspace *self) { return self->record.relay_url; }
const gchar *gh_buzz_workspace_get_display_name(GhBuzzWorkspace *self)
{
  return self->record.display_name ? self->record.display_name : self->record.relay_url;
}
GhBuzzWorkspaceState gh_buzz_workspace_get_state(GhBuzzWorkspace *self) { return self->state; }
const gchar *gh_buzz_workspace_get_detail(GhBuzzWorkspace *self) { return self->detail; }
gboolean gh_buzz_workspace_get_discovery_incomplete(GhBuzzWorkspace *self) { return self->incomplete; }
gboolean gh_buzz_workspace_get_roster_available(GhBuzzWorkspace *self) { return self->roster_available; }

const gchar *
gh_buzz_workspace_get_member_role(GhBuzzWorkspace *self, const gchar *pubkey)
{
  return self->roster_roles && pubkey ? g_hash_table_lookup(self->roster_roles, pubkey) : NULL;
}

const gchar *gh_buzz_workspace_get_account(GhBuzzWorkspace *self) { return self->account; }
gboolean gh_buzz_workspace_get_dm_visibility_ready(GhBuzzWorkspace *self) { return self->visibility_ready; }

gboolean
gh_buzz_workspace_dm_is_hidden(GhBuzzWorkspace *self, const gchar *id)
{
  return self->visibility_ready && self->hidden_dms && g_hash_table_contains(self->hidden_dms, id);
}

const gchar *gh_buzz_workspace_dm_visibility_id(GhBuzzWorkspace *self)
{
  return self->visibility_ready && self->visibility ? self->visibility->id : NULL;
}

gboolean
gh_buzz_workspace_dm_context(GhBuzzWorkspace *self, GhBuzzDmContext *out)
{
  if (!current(self, self->epoch) || self->state != GH_BUZZ_READY || !self->visibility_ready)
    return FALSE;
  *out = (GhBuzzDmContext){ self->accounts, self->generation, self->epoch, now(self), self->dm_commands };
  return TRUE;
}

GhRelayPublish *
gh_buzz_workspace_dm_publish_new(GhBuzzWorkspace *self, guint64 epoch, const gchar *wire,
                                 GhRelayPublishUpdateFunc update, gpointer data)
{
  return self->visibility_ready ? gh_buzz_workspace_publish_new(self, epoch, wire, update, data) : NULL;
}

gboolean
gh_buzz_workspace_community_context(GhBuzzWorkspace *self, GhBuzzCommunityContext *out)
{
  if (!current(self, self->epoch) || self->state != GH_BUZZ_READY || !self->roster_available)
    return FALSE;
  *out = (GhBuzzCommunityContext){ self->accounts, self->http, self->cancel,
    self->community_targets, self->generation, self->epoch, now(self) };
  return TRUE;
}

const gchar *gh_buzz_workspace_get_icon(GhBuzzWorkspace *self) { return self->icon; }

gboolean
gh_buzz_workspace_observe_icon(GhBuzzWorkspace *self, const GhNip11Document *doc)
{
  if (!doc || !self->record.relay_pubkey ||
      g_strcmp0(gh_nip11_document_get_self(doc), self->record.relay_pubkey) != 0)
    return FALSE;
  const gchar *icon = gh_nip11_document_get_icon(doc);
  if (g_strcmp0(self->icon, icon) != 0) {
    g_free(self->icon);
    self->icon = g_strdup(icon);
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ICON]);
  }
  return TRUE;
}

GhRelayPublish *
gh_buzz_workspace_publish_new(GhBuzzWorkspace *self, guint64 epoch, const gchar *wire,
                              GhRelayPublishUpdateFunc update, gpointer data)
{
  if (!current(self, epoch) || self->state != GH_BUZZ_READY)
    return NULL;
  const gchar *url = self->record.relay_url;
  GhRelayPublish *publish = gh_relay_publish_new(self->generation, wire, update, NULL, data, NULL);
  if (publish && (!gh_relay_publish_add_url(publish, url, NULL) ||
      !gh_relay_publish_set_url_address_user_selected(publish, url, TRUE, NULL) ||
      !gh_auth_policy_apply_publish(gh_auth_policy_get_for_accounts(self->accounts), publish,
                                    GH_AUTH_PURPOSE_BUZZ_WORKSPACE, url, NULL))) {
    gh_relay_publish_unref(publish);
    return NULL;
  }
  return publish;
}

GhBuzzChannelItem *
gh_buzz_workspace_dup_dm(GhBuzzWorkspace *self, const gchar *id)
{
  if (!self->visibility_ready || self->state != GH_BUZZ_READY || !id)
    return NULL;
  g_autoptr(GhBuzzChannelItem) item = channel_item(self, id, g_hash_table_lookup(self->directory, id));
  g_autoptr(GhNip29Room) room = item ? gh_buzz_channel_item_dup_room(item) : NULL;
  return room && g_str_equal(item->metadata.type, "dm") ? g_steal_pointer(&item) : NULL;
}

GhBuzzChannelItem *
gh_buzz_workspace_match_dm(GhBuzzWorkspace *self, const gchar *const *members)
{
  GHashTableIter iter;
  gpointer key;
  g_autoptr(GhBuzzChannelItem) match = NULL;
  g_hash_table_iter_init(&iter, self->members);
  while (g_hash_table_iter_next(&iter, &key, NULL)) {
    g_autoptr(GhBuzzChannelItem) item = gh_buzz_workspace_dup_dm(self, key);
    g_auto(GStrv) peers = item ? gh_buzz_dm_dup_members(item) : NULL;
    if (!peers || !g_strv_equal((const gchar *const *)peers, members))
      continue;
    if (match)
      return NULL;
    match = g_steal_pointer(&item);
  }
  return g_steal_pointer(&match);
}
GListModel *gh_buzz_workspace_get_channels(GhBuzzWorkspace *self) { return G_LIST_MODEL(self->channels); }
GListModel *gh_buzz_workspace_get_dms(GhBuzzWorkspace *self) { return G_LIST_MODEL(self->dms); }
GListModel *gh_buzz_workspace_get_roster(GhBuzzWorkspace *self) { return G_LIST_MODEL(self->roster); }

static void
sync_ephemeral(GhBuzzWorkspace *self)
{
  if (!current(self, self->epoch) || self->state != GH_BUZZ_READY) {
    gh_buzz_presence_stop(self->presence);
    g_signal_emit_by_name(self, "ephemeral-changed");
    return;
  }
  if (!self->ephemeral_selected) {
    gh_buzz_presence_leave(self->presence, self->record.share_presence);
    g_signal_emit_by_name(self, "ephemeral-changed");
    return;
  }
  gh_buzz_presence_sharing(self->presence, self->record.share_presence, self->record.share_typing,
                           self->ephemeral_foreground);
  gh_buzz_presence_start(self->presence, self->generation, self->record.relay_pubkey);
  gh_buzz_presence_channel(self->presence, self->ephemeral_channel, self->ephemeral_writable);
}

void
gh_buzz_workspace_get_sharing(GhBuzzWorkspace *self, gboolean *presence, gboolean *typing)
{
  if (presence)
    *presence = self->record.share_presence;
  if (typing)
    *typing = self->record.share_typing;
}

gboolean
gh_buzz_workspace_set_sharing(GhBuzzWorkspace *self, gboolean presence, gboolean typing,
                             GError **error)
{
  if (!self->store || self->removing) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Workspace is closed");
    return FALSE;
  }
  GhStoreBuzzWorkspace row = self->record;
  row.share_presence = !!presence;
  row.share_typing = !!typing;
  if (!gh_store_buzz_update_workspace(self->store, &row, error))
    return FALSE;
  self->record = row;
  sync_ephemeral(self);
  return TRUE;
}

void
gh_buzz_workspace_select_ephemeral(GhBuzzWorkspace *self, gboolean selected, gboolean foreground,
                                  const gchar *channel, gboolean writable)
{
  if (self->ephemeral_selected == selected && self->ephemeral_foreground == foreground &&
      self->ephemeral_writable == writable && !g_strcmp0(self->ephemeral_channel, channel))
    return;
  self->ephemeral_selected = selected;
  self->ephemeral_foreground = foreground;
  self->ephemeral_writable = writable;
  g_free(self->ephemeral_channel);
  self->ephemeral_channel = g_strdup(channel);
  sync_ephemeral(self);
}

void gh_buzz_workspace_user_activity(GhBuzzWorkspace *self)
{
  gh_buzz_presence_activity(self->presence, NULL, NULL, NULL);
}

void
gh_buzz_workspace_thread_activity(GhBuzzWorkspace *self, const gchar *channel,
                                  const gchar *root, const gchar *parent, GCancellable *scope)
{
  if (root && *root && channel && !g_strcmp0(channel, self->ephemeral_channel))
    gh_buzz_presence_activity(self->presence, root, parent, scope);
}

guint
gh_buzz_workspace_thread_typing_count(GhBuzzWorkspace *self, const gchar *channel,
                                     const gchar *root)
{
  return root && *root && channel && !g_strcmp0(channel, self->ephemeral_channel)
    ? gh_buzz_presence_typing_count(self->presence, root) : 0;
}

gboolean gh_buzz_workspace_presence_available(GhBuzzWorkspace *self)
{
  return gh_buzz_presence_available(self->presence);
}

GhBuzzMemberPresence gh_buzz_workspace_member_presence(GhBuzzWorkspace *self, const gchar *pubkey)
{
  return gh_buzz_presence_get(self->presence, pubkey);
}

guint gh_buzz_workspace_typing_count(GhBuzzWorkspace *self, const gchar *root)
{
  return gh_buzz_presence_typing_count(self->presence, root);
}

void
gh_buzz_workspace_read_live(GhBuzzWorkspace *self, const gchar *id, guint kind)
{
  gh_buzz_read_state_live(self->read_state, id, kind);
}

gboolean
gh_buzz_workspace_read_sync_pending(GhBuzzWorkspace *self)
{
  return gh_buzz_read_state_pending(self->read_state);
}

void
gh_buzz_workspace_refresh_read_state(GhBuzzWorkspace *self)
{
  gh_buzz_read_state_refresh(self->read_state, NULL);
}

GPtrArray *
gh_buzz_workspace_read_rows(GhBuzzWorkspace *self, const gchar *id)
{
  return gh_buzz_read_state_rows(self->read_state, id);
}

void
gh_buzz_workspace_read_rows_async(GhBuzzWorkspace *self, const gchar *id, GCancellable *cancel,
                                 GAsyncReadyCallback callback, gpointer data)
{
  gh_buzz_read_state_rows_async(self->read_state, id, cancel, callback, data);
}

GPtrArray *
gh_buzz_workspace_read_rows_finish(GhBuzzWorkspace *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self) &&
    g_async_result_is_tagged(result, gh_buzz_read_state_rows_async), NULL);
  return g_task_propagate_pointer(G_TASK(result), error);
}

void
gh_buzz_workspace_mark_through(GhBuzzWorkspace *self, const gchar *id, const gchar *root,
                              const gchar *observed_anchor)
{
  gh_buzz_read_state_mark(self->read_state, id, root, observed_anchor);
}

gboolean
gh_buzz_workspace_read_sync_supported(GhBuzzWorkspace *self)
{
  return gh_buzz_read_state_supported(self->read_state);
}

gboolean
gh_buzz_workspace_get_read_sync(GhBuzzWorkspace *self)
{
  return self->record.sync_read_state;
}

gboolean
gh_buzz_workspace_set_read_sync(GhBuzzWorkspace *self, gboolean enabled, GError **error)
{
  if (!current(self, self->epoch))
    return FALSE;
  if (enabled == self->record.sync_read_state)
    return TRUE;
  GhStoreBuzzWorkspace row = self->record;
  row.sync_read_state = enabled;
  if (!gh_store_buzz_update_workspace(self->store, &row, error))
    return FALSE;
  self->record.sync_read_state = enabled;
  if (enabled && self->state == GH_BUZZ_READY)
    gh_buzz_read_state_start(self->read_state, self->generation);
  else
    gh_buzz_read_state_stop(self->read_state);
  g_signal_emit_by_name(self, "read-state-changed");
  return TRUE;
}

GhAuthPurpose gh_buzz_workspace_auth_purpose(void)
{
  return GH_AUTH_PURPOSE_BUZZ_WORKSPACE;
}
