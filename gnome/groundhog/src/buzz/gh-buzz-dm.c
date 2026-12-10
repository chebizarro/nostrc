#include "gh-buzz-dm.h"
#include "gh-buzz-workspace-private.h"
#include <stdlib.h>

G_DEFINE_AUTOPTR_CLEANUP_FUNC(NostrEvent, nostr_event_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(GhRelayPublish, gh_relay_publish_unref)

typedef struct {
  GHashTable *pending; /* Workspace-owned; entry removed on completion */
  guint64 epoch;
  gchar *key, *hide_id, *visibility_id, *added;
  GStrv members;
  gchar event_id[65];
  gboolean awaiting_visibility, ask;
  GCancellable *operation;
  GSource *cancel_source;
  GhRelayPublish *publish;
} Command;

static gboolean in_roster(GhBuzzWorkspace *, const gchar *key);

static gint
compare_keys(gconstpointer a, gconstpointer b)
{
  return strcmp(*(gchar *const *)a, *(gchar *const *)b);
}

GStrv
gh_buzz_dm_dup_members(GhBuzzChannelItem *item)
{
  if (!g_str_equal(gh_buzz_channel_item_get_metadata(item)->type, "dm"))
    return NULL;
  g_autoptr(GhNip29Room) room = gh_buzz_channel_item_dup_room(item);
  GStrv keys = NULL;
  if (room && gh_nip29_room_get_group(room))
    gh_nip29_group_dup_members(gh_nip29_room_get_group(room), &keys);
  if (keys)
    qsort(keys, g_strv_length(keys), sizeof(gchar *), compare_keys);
  return keys;
}

static void
command_free(gpointer data)
{
  Command *c = data;
  g_assert(!c->pending);
  g_clear_pointer(&c->publish, gh_relay_publish_unref);
  g_object_unref(c->operation);
  g_free(c->key);
  g_free(c->added);
  g_free(c->hide_id);
  g_free(c->visibility_id);
  g_strfreev(c->members);
  g_free(c);
}

static gboolean
command_current(GTask *task)
{
  Command *c = g_task_get_task_data(task);
  GhBuzzDmContext ctx;
  return c->pending && !g_cancellable_is_cancelled(c->operation) &&
    gh_buzz_workspace_dm_context(g_task_get_source_object(task), &ctx) && ctx.epoch == c->epoch;
}

static void
command_complete(GTask *task, GhBuzzChannelItem *item, GIOErrorEnum code, const gchar *message)
{
  g_autoptr(GTask) hold = g_object_ref(task);
  Command *c = g_task_get_task_data(task);
  if (!c->pending)
    return;
  GHashTable *pending = g_steal_pointer(&c->pending);
  if (c->cancel_source) {
    g_source_destroy(c->cancel_source);
    g_clear_pointer(&c->cancel_source, g_source_unref);
  }
  if (c->publish)
    gh_relay_publish_cancel(c->publish);
  g_cancellable_cancel(c->operation);
  g_hash_table_remove(pending, c->key);
  if (message)
    g_task_return_new_error(task, G_IO_ERROR, code, "%s", message);
  else
    g_task_return_pointer(task, item ? g_object_ref(item) : NULL, item ? g_object_unref : NULL);
}

static void
unconfirmed(GTask *task)
{
  command_complete(task, NULL, G_IO_ERROR_FAILED, "Workspace did not confirm the conversation");
}

static gboolean
command_cancelled(GCancellable *cancel, gpointer data)
{
  (void)cancel;
  command_complete(data, NULL, G_IO_ERROR_CANCELLED, "Workspace DM operation canceled");
  return G_SOURCE_REMOVE;
}

void
gh_buzz_dm_cancel_all(GHashTable *commands)
{
  while (g_hash_table_size(commands)) {
    GHashTableIter iter;
    gpointer task = NULL;
    g_hash_table_iter_init(&iter, commands);
    g_hash_table_iter_next(&iter, NULL, &task);
    command_cancelled(NULL, task);
  }
}

static gboolean
hide_confirmed(GTask *task)
{
  Command *c = g_task_get_task_data(task);
  GhBuzzWorkspace *workspace = g_task_get_source_object(task);
  return command_current(task) && gh_buzz_workspace_dm_is_hidden(workspace, c->hide_id) &&
    g_strcmp0(gh_buzz_workspace_dm_visibility_id(workspace), c->visibility_id) != 0;
}

void
gh_buzz_dm_visibility_changed(GHashTable *commands)
{
  g_autoptr(GPtrArray) done = g_ptr_array_new_with_free_func(g_object_unref);
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, commands);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Command *c = g_task_get_task_data(value);
    if (c->awaiting_visibility && hide_confirmed(value))
      g_ptr_array_add(done, g_object_ref(value));
  }
  for (guint i = 0; i < done->len; i++)
    command_complete(g_ptr_array_index(done, i), NULL, 0, NULL);
}

static void
lookup_done(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data;
  Command *c = g_task_get_task_data(task);
  g_autoptr(GhBuzzChannelItem) item =
    gh_buzz_workspace_lookup_channel_finish(GH_BUZZ_WORKSPACE(source), result, NULL);
  if (!command_current(task))
    return;
  g_auto(GStrv) members = item ? gh_buzz_dm_dup_members(item) : NULL;
  gboolean verified = members != NULL;
  if (verified && c->added)
    verified = g_strv_contains((const gchar *const *)members, c->added);
  else if (verified)
    for (guint i = 0; c->members[i]; i++)
      if (!g_strv_contains((const gchar *const *)members, c->members[i])) {
        verified = FALSE;
        break;
      }
  if (verified)
    command_complete(task, item, 0, NULL);
  else
    unconfirmed(task);
}

static void
reconciled(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data;
  Command *c = g_task_get_task_data(task);
  GhBuzzWorkspace *workspace = GH_BUZZ_WORKSPACE(source);
  gboolean complete = gh_buzz_workspace_refresh_channels_finish(workspace, result, NULL);
  if (!command_current(task))
    return;
  g_autoptr(GhBuzzChannelItem) item = complete ?
    gh_buzz_workspace_match_dm(workspace, (const gchar *const *)c->members) : NULL;
  if (item)
    command_complete(task, item, 0, NULL);
  else
    unconfirmed(task);
}

static void
published(GhRelayPublish *publish, const GhRelayPublishResult *result, gpointer data)
{
  (void)publish;
  g_autoptr(GTask) task = g_object_ref(data);
  Command *c = g_task_get_task_data(task);
  GhBuzzWorkspace *workspace = g_task_get_source_object(task);
  if (!command_current(task) || g_strcmp0(result->url, gh_buzz_workspace_get_relay_url(workspace)))
    return;
  if (result->auth_refusal_detail) {
    gh_buzz_workspace_auth_refused(workspace, result->auth_refusal_detail);
    if (!command_current(task))
      return;
  }
  if (c->ask && result->outcome == GH_RELAY_PUBLISH_REJECTED &&
      g_strcmp0(result->message, "needs-choice: history") == 0) {
    command_complete(task, NULL, G_IO_ERROR_WOULD_BLOCK, "Relay requires a history choice");
    return;
  }
  gboolean accepted = result->outcome == GH_RELAY_PUBLISH_ACCEPTED;
  gboolean lost = result->outcome == GH_RELAY_PUBLISH_CONNECTION_FAILED;
  if (c->hide_id) {
    if ((accepted || lost) && hide_confirmed(task))
      command_complete(task, NULL, 0, NULL);
    else if (accepted)
      c->awaiting_visibility = TRUE;
    else if (lost)
      unconfirmed(task);
    else
      command_complete(task, NULL, G_IO_ERROR_PERMISSION_DENIED, "Relay refused to hide this DM");
  } else if (accepted || lost || result->prefix == GH_RELAY_OK_PREFIX_DUPLICATE) {
    g_autofree gchar *id = accepted ? gh_buzz_wire_dm_response(result->message, NULL) : NULL;
    if (id)
      gh_buzz_workspace_lookup_channel_async(workspace, id, c->operation, lookup_done, g_object_ref(task));
    else
      gh_buzz_workspace_refresh_dms_async(workspace, c->operation, reconciled, g_object_ref(task));
  } else {
    command_complete(task, NULL, G_IO_ERROR_PERMISSION_DENIED, "Relay refused the DM command");
  }
}

static void
signed_command(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autoptr(GTask) task = data;
  Command *c = g_task_get_task_data(task);
  GhBuzzWorkspace *workspace = g_task_get_source_object(task);
  g_autofree gchar *wire = gh_account_controller_sign_finish(result, NULL);
  if (!command_current(task))
    return;
  g_autoptr(NostrEvent) event = nostr_event_new();
  gchar id[65];
  if (!wire || nostr_event_deserialize_signed(event, wire, NULL) != NOSTR_EVENT_VALIDATION_OK ||
      nostr_event_compute_id(event, id) != NOSTR_EVENT_VALIDATION_OK || !g_str_equal(id, c->event_id)) {
    command_complete(task, NULL, G_IO_ERROR_PERMISSION_DENIED, "Signer did not authorize the DM command");
    return;
  }
  const gchar *account = gh_buzz_workspace_get_account(workspace);
  if (c->added || c->hide_id) {
    g_autoptr(GhBuzzChannelItem) current = gh_buzz_workspace_dup_dm(workspace, c->key);
    g_auto(GStrv) members = current && c->added ? gh_buzz_dm_dup_members(current) : NULL;
    gboolean same = !c->added || (members &&
      g_strv_length(members) + 1 == g_strv_length(c->members) &&
      !g_strv_contains((const gchar *const *)members, c->added));
    if (same && c->added)
      for (guint i = 0; members[i]; i++)
        if (!g_strv_contains((const gchar *const *)c->members, members[i])) {
          same = FALSE;
          break;
        }
    if (!current || !same || (c->added && !in_roster(workspace, c->added))) {
      command_complete(task, NULL, G_IO_ERROR_INVALID_ARGUMENT, "DM membership changed while signing");
      return;
    }
  } else {
    for (guint i = 0; c->members[i]; i++)
      if (!g_str_equal(c->members[i], account) && !in_roster(workspace, c->members[i])) {
        command_complete(task, NULL, G_IO_ERROR_INVALID_ARGUMENT, "Workspace roster changed while signing");
        return;
      }
  }
  if (c->hide_id && gh_buzz_workspace_dm_is_hidden(workspace, c->hide_id)) {
    command_complete(task, NULL, 0, NULL);
    return;
  }
  g_autoptr(GhRelayPublish) publish = gh_buzz_workspace_dm_publish_new(workspace, c->epoch, wire, published, task);
  if (!publish) {
    unconfirmed(task);
    return;
  }
  c->publish = gh_relay_publish_ref(publish);
  if (!gh_relay_publish_start(publish, NULL))
    unconfirmed(task);
}

static gboolean
in_roster(GhBuzzWorkspace *workspace, const gchar *key)
{
  if (!gh_buzz_workspace_get_roster_available(workspace) || !key)
    return FALSE;
  GListModel *model = gh_buzz_workspace_get_roster(workspace);
  for (guint i = 0, n = g_list_model_get_n_items(model); i < n; i++) {
    g_autoptr(GhBuzzMember) member = g_list_model_get_item(model, i);
    if (g_str_equal(gh_buzz_member_get_pubkey(member), key))
      return TRUE;
  }
  return FALSE;
}

void
gh_buzz_workspace_dm_async(GhBuzzWorkspace *workspace, const gchar *channel,
                         const gchar *const *peers, GhBuzzDmHistory history, GCancellable *cancel,
                         GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(workspace, cancel, callback, data);
  if (g_task_return_error_if_cancelled(task))
    return;
  GhBuzzDmContext ctx;
  if (!gh_buzz_workspace_dm_context(workspace, &ctx)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED, "Workspace DMs are not available");
    return;
  }
  const gchar *account = gh_buzz_workspace_get_account(workspace);
  g_autoptr(GhBuzzChannelItem) existing = channel ? gh_buzz_workspace_dup_dm(workspace, channel) : NULL;
  gboolean hide = channel && !peers;
  guint n = peers ? g_strv_length((GStrv)peers) : 0;
  g_autoptr(NostrEvent) event = NULL;
  g_auto(GStrv) sorted = peers ? g_strdupv((GStrv)peers) : NULL;
  g_auto(GStrv) existing_keys = existing && peers ? gh_buzz_dm_dup_members(existing) : NULL;
  g_autofree gchar *key = NULL;
  g_autofree gchar *wire = NULL;
  g_autoptr(GPtrArray) members = NULL;
  if ((channel && !existing) || (!hide && (!n || n > 8 || (channel && (n != 1 || !existing_keys ||
      g_strv_length(existing_keys) >= 9 || history == GH_BUZZ_DM_HISTORY_AGENTS)))) ||
      (!channel && history != GH_BUZZ_DM_HISTORY_DEFAULT))
    goto invalid;
  if (n)
    qsort(sorted, n, sizeof(gchar *), compare_keys);
  for (guint i = 0; i < n; i++)
    if (g_str_equal(sorted[i], account) || !in_roster(workspace, sorted[i]) ||
        (i && g_str_equal(sorted[i], sorted[i - 1])) ||
        (existing_keys && g_strv_contains((const gchar *const *)existing_keys, sorted[i])))
      goto invalid;

  event = hide ? gh_buzz_wire_dm_hide(channel) : channel ? gh_buzz_wire_dm_add(channel, sorted[0], history) :
    gh_buzz_wire_dm_open((const gchar *const *)sorted, history);
  if (!event)
    goto invalid;

  key = channel ? g_strdup(channel) : g_strjoinv(",", sorted);
  if (g_hash_table_contains(ctx.commands, key)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PENDING, "DM command already pending");
    return;
  }
  members = g_ptr_array_new_with_free_func(g_free);
  if (!hide) {
    if (existing_keys) {
      for (guint i = 0; existing_keys[i]; i++)
        g_ptr_array_add(members, g_strdup(existing_keys[i]));
    } else {
      g_ptr_array_add(members, g_strdup(account));
    }
    for (guint i = 0; i < n; i++)
      g_ptr_array_add(members, g_strdup(sorted[i]));
    g_ptr_array_sort(members, compare_keys);
  }
  g_ptr_array_add(members, NULL);
  Command *c = g_new0(Command, 1);
  c->epoch = ctx.epoch;
  c->key = g_steal_pointer(&key);
  c->hide_id = hide ? g_strdup(channel) : NULL;
  c->visibility_id = hide ? g_strdup(gh_buzz_workspace_dm_visibility_id(workspace)) : NULL;
  c->added = channel && peers ? g_strdup(sorted[0]) : NULL;
  c->ask = history == GH_BUZZ_DM_HISTORY_ASK;
  c->members = (GStrv)g_ptr_array_free(g_steal_pointer(&members), FALSE);
  c->operation = g_cancellable_new();
  g_task_set_task_data(task, c, command_free);
  c->pending = ctx.commands;
  g_hash_table_insert(c->pending, g_strdup(c->key), g_object_ref(task));
  if (cancel) {
    c->cancel_source = g_cancellable_source_new(cancel);
    g_source_set_callback(c->cancel_source, G_SOURCE_FUNC(command_cancelled), task, NULL);
    g_source_attach(c->cancel_source, g_task_get_context(task));
  }

  nostr_event_set_pubkey(event, account);
  nostr_event_set_created_at(event, ctx.now);
  if (nostr_event_compute_id(event, c->event_id) != NOSTR_EVENT_VALIDATION_OK) {
    unconfirmed(task);
    return;
  }
  wire = nostr_event_serialize_compact(event);
  if (!wire) {
    unconfirmed(task);
    return;
  }
  gh_account_controller_sign_with_cancellable_async(ctx.accounts, wire, c->operation,
                                                    signed_command, g_object_ref(task));
  return;

invalid:
  g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid Workspace DM participants or channel");
}

gboolean
gh_buzz_workspace_dm_finish(GhBuzzWorkspace *workspace, GAsyncResult *result,
                           GhBuzzChannelItem **item, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, workspace), FALSE);
  g_autoptr(GError) failure = NULL;
  g_autoptr(GhBuzzChannelItem) room = g_task_propagate_pointer(G_TASK(result), &failure);
  if (item)
    *item = NULL;
  if (failure) {
    g_propagate_error(error, g_steal_pointer(&failure));
    return FALSE;
  }
  Command *c = g_task_get_task_data(G_TASK(result));
  GhBuzzDmContext ctx;
  if (!gh_buzz_workspace_dm_context(workspace, &ctx) || ctx.epoch != c->epoch) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Workspace access changed");
    return FALSE;
  }
  if (item)
    *item = g_steal_pointer(&room);
  return TRUE;
}
