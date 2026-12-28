#include "gh-send-ui.h"
#include "gh-contact-directory.h"

#include "gh-composer.h"
#include "gh-conversation-view.h"
#include "gh-delivery-indicator.h"
#include "gh-expiry.h"
#include "gh-message-row.h"
#include "gh-outbox.h"

#include <glib/gi18n.h>
#include <string.h>

#define SEND_UI_DATA "groundhog-send-ui"
/* Set on a GhMessage bound to its GhOutboxItem (holds a reference). */
#define BOUND_ITEM_DATA "groundhog-outbox-item"

#define MAX_DELEGATES 4

typedef struct {
  GhSendUiDelegate delegate;
  gpointer data;
} SendDelegate;

typedef struct {
  GtkWidget *window;          /* not owned: the struct is the window's data */
  GhComposer *composer;       /* template children of the window */
  GhConversationView *view;
  GhAccountController *accounts;
  GhConversationStore *model;
  GhAccountStore *store;
  GhDmInbox *inbox;
  GSettings *settings;
  GhOutbox *outbox;           /* the account store's current outbox */
  GhExpiry *expiry;           /* the open store's timers, or NULL */
  GHashTable *items;          /* rumor id -> GhOutboxItem (ref) of outbox */
  GHashTable *unknown;        /* rumor ids outbox has no entry for */
  GhConversation *shown;
  GhStoreConversations *drafts; /* where the shown conversation's draft lives */
  gchar *draft_room;
  GCancellable *composer_read;
  guint draft_revision, timer_revision;
  gint64 room_timer;         /* -1 until read or when the room uses the default */
  gboolean draft_unknown;
  gchar *draft_saved;         /* the stored draft, as far as this knows */
  gchar *no_inbox_rumor;      /* the shown room's newest own message if "Can't send" */
  GSimpleAction *check_inbox;
  GhContactDirectory *directory;
  GSimpleAction *retry_sync;  /* the draft status's Retry (nostrc-9lwl7.8) */
  gboolean updating;          /* in update_reason() (a lookup can re-enter it) */
  /* Other sending engines: G20b relay groups, qp24.13 encrypted groups. */
  SendDelegate delegates[MAX_DELEGATES];
  guint n_delegates;
  GhSendUiDraftHooks draft_hooks; /* NIP-37 draft sync (nostrc-9lwl7.8) */
  gpointer draft_hooks_data;
} GhSendUi;

static void update_reason(GhSendUi *ui);
static void refresh_mention_candidates(GhSendUi *ui);

/* The delegate that sends to conversation, or NULL (the NIP-17 outbox). */
static const SendDelegate *
delegate_of(GhSendUi *ui, GhConversation *conversation)
{
  for (guint i = 0; conversation && i < ui->n_delegates; i++)
    if (ui->delegates[i].delegate.handles(conversation, ui->delegates[i].data))
      return &ui->delegates[i];
  return NULL;
}

/* Handlers on objects that outlive the window are tied to the composer, so
 * they stop when the window's widgets go; they find the state here. */
static GhSendUi *
ui_of(GhComposer *composer)
{
  return g_object_get_data(G_OBJECT(composer), SEND_UI_DATA);
}

static void
send_ui_free(gpointer data)
{
  GhSendUi *ui = data;
  g_clear_pointer(&ui->items, g_hash_table_unref);
  g_clear_pointer(&ui->unknown, g_hash_table_unref);
  g_clear_object(&ui->outbox);
  g_clear_object(&ui->expiry);
  g_clear_object(&ui->shown);
  g_cancellable_cancel(ui->composer_read);
  g_clear_object(&ui->composer_read);
  g_clear_object(&ui->drafts);
  g_clear_object(&ui->accounts);
  g_clear_object(&ui->model);
  g_clear_object(&ui->store);
  g_clear_object(&ui->inbox);
  g_clear_object(&ui->settings);
  g_clear_object(&ui->check_inbox);
  g_clear_object(&ui->directory);
  g_clear_object(&ui->retry_sync);
  g_free(ui->draft_room);
  g_free(ui->draft_saved);
  g_free(ui->no_inbox_rumor);
  g_free(ui);
}

static void
toast(GhSendUi *ui, const gchar *text)
{
  adw_toast_overlay_add_toast(gh_window_get_toasts(GH_WINDOW(ui->window)), adw_toast_new(text));
}

/* Whether conversation is sent to by a delegate (a relay or encrypted
 * group). */
static gboolean
delegated(GhSendUi *ui, GhConversation *conversation)
{
  return delegate_of(ui, conversation) != NULL;
}

static gboolean
message_delegated(GhSendUi *ui, GhMessage *message)
{
  return message &&
         delegated(ui, gh_conversation_store_lookup(ui->model, gh_message_get_room_id(message)));
}

/* Whom a message in conversation goes to (transfer full): its other
 * participants, one or a NIP-17 room of up to GH_NIP17_MAX_SEND_RECIPIENTS
 * (W17), or the account itself in a note to self. NULL for a room larger
 * than NIP-17 allows (it can only receive) and for a group (NIP-29 or an
 * encrypted MLS group), which has no peers but is not a note to self: its
 * messages go through GhNip29Service or GhMlsService, never through the
 * NIP-17 outbox (G20b, qp24.13). */
static GStrv
recipients_of(GhSendUi *ui, GhConversation *conversation)
{
  if (!conversation || gh_conversation_get_backend(conversation) != GH_CONVERSATION_BACKEND_NIP17)
    return NULL;
  const gchar *const *peers = gh_conversation_get_peers(conversation);
  if (!peers || !peers[0]) {
    const gchar *account = gh_conversation_store_get_account(ui->model);
    if (!account)
      return NULL;
    const gchar *const self[] = { account, NULL };
    return g_strdupv((gchar **)self);
  }
  if (g_strv_length((gchar **)peers) > GH_NIP17_MAX_SEND_RECIPIENTS)
    return NULL;
  return g_strdupv((gchar **)peers);
}

static gboolean
is_room(GhConversation *conversation)
{
  const gchar *const *peers = conversation ? gh_conversation_get_peers(conversation) : NULL;
  return peers && peers[0] && peers[1];
}

/* ---- outbox items and message status -------------------------------------------- */

static void
on_item_status(GhOutboxItem *item, GParamSpec *pspec, GhMessage *message)
{
  (void)pspec;
  gh_message_set_status(message, gh_outbox_item_get_status(item));
}

/* The item's status is the message's (the same enum), from now on, for as
 * long as the message lives. */
static void
bind_status(GhOutboxItem *item, GhMessage *message)
{
  if (g_object_get_data(G_OBJECT(message), BOUND_ITEM_DATA) == item)
    return;
  g_object_set_data_full(G_OBJECT(message), BOUND_ITEM_DATA, g_object_ref(item),
                         g_object_unref);
  g_signal_connect_object(item, "notify::status", G_CALLBACK(on_item_status), message, 0);
  on_item_status(item, NULL, message);
}

/* The local echo of a queued message: the message the queued rumor is. The
 * store already holds it (T-enqueue), so the model lists it. */
static GhMessage *
echo(GhSendUi *ui, GhOutboxItem *item)
{
  const gchar *account = gh_conversation_store_get_account(ui->model);
  const gchar *rumor = gh_outbox_item_get_rumor_json(item);
  if (!account || !rumor)
    return NULL;
  g_autoptr(GError) error = NULL;
  g_autoptr(GhMessage) message = gh_message_new_from_rumor(account, rumor, &error);
  if (!message) {
    g_message("Groundhog could not show a queued message: %s", error->message);
    return NULL;
  }
  GhConversationAddResult result = gh_conversation_store_add_message(ui->model, message, &error);
  if (result != GH_CONVERSATION_ADD_NEW && result != GH_CONVERSATION_ADD_DUPLICATE) {
    g_message("Groundhog could not show a queued message: %s",
              error ? error->message : "not listed");
    return NULL;
  }
  /* NULL when it went into older history that is not listed yet. */
  return gh_conversation_store_lookup_message(ui->model, gh_message_get_rumor_id(message));
}

static void
track_item(GhSendUi *ui, GhOutboxItem *item, gboolean show)
{
  const gchar *rumor_id = gh_outbox_item_get_rumor_id(item);
  if (!rumor_id)
    return;
  g_hash_table_replace(ui->items, g_strdup(rumor_id), g_object_ref(item));
  g_hash_table_remove(ui->unknown, rumor_id);
  GhMessage *message = gh_conversation_store_lookup_message(ui->model, rumor_id);
  if (!message && show)
    message = echo(ui, item);
  if (message)
    bind_status(item, message);
}

/* A message sent (or first looked up): shown and bound at once. */
static void
on_item_added(GhComposer *composer, GhOutboxItem *item, GhOutbox *outbox)
{
  GhSendUi *ui = ui_of(composer);
  if (outbox != ui->outbox)
    return;
  track_item(ui, item, TRUE);
  update_reason(ui);
}

static void
on_item_removed(GhComposer *composer, GhOutboxItem *item, GhOutbox *outbox)
{
  GhSendUi *ui = ui_of(composer);
  const gchar *rumor_id = gh_outbox_item_get_rumor_id(item);
  if (outbox == ui->outbox && rumor_id && g_hash_table_lookup(ui->items, rumor_id) == item)
    g_hash_table_remove(ui->items, rumor_id);
}

/* The outbox item of an own message: sent from here, or looked up in the
 * store (a settled one too, after a restart), and bound to it. NULL for a
 * message this device did not send and incoming ones. */
static GhOutboxItem *
find_item(GhSendUi *ui, GhMessage *message)
{
  if (!ui->outbox || !gh_message_is_self(message) || message_delegated(ui, message))
    return NULL;
  const gchar *rumor_id = gh_message_get_rumor_id(message);
  GhOutboxItem *item = g_hash_table_lookup(ui->items, rumor_id);
  if (!item && !g_hash_table_contains(ui->unknown, rumor_id)) {
    /* Loading it emits "item-added", which tracks it. */
    g_autoptr(GhOutboxItem) found = gh_outbox_lookup_rumor(ui->outbox,
                                                           gh_message_get_room_id(message),
                                                           rumor_id);
    if (found) {
      track_item(ui, found, FALSE);
      item = g_hash_table_lookup(ui->items, rumor_id);
    } else {
      g_hash_table_add(ui->unknown, g_strdup(rumor_id));
    }
  }
  if (item)
    bind_status(item, message);
  return item;
}

static void
sync_outbox(GhSendUi *ui)
{
  GhAccountStoreState state = gh_account_store_get_state(ui->store);
  GObject *object = state == GH_ACCOUNT_STORE_OPEN || state == GH_ACCOUNT_STORE_EPHEMERAL
                      ? gh_account_store_get_outbox(ui->store) : NULL;
  GhOutbox *outbox = GH_IS_OUTBOX(object) ? GH_OUTBOX(object) : NULL;
  if (outbox == ui->outbox)
    return;
  if (ui->outbox)
    g_signal_handlers_disconnect_by_data(ui->outbox, ui->composer);
  g_clear_object(&ui->outbox);
  g_hash_table_remove_all(ui->items);
  g_hash_table_remove_all(ui->unknown);
  if (!outbox)
    return;
  ui->outbox = g_object_ref(outbox);
  g_signal_connect_object(outbox, "item-added", G_CALLBACK(on_item_added), ui->composer,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(outbox, "item-removed", G_CALLBACK(on_item_removed), ui->composer,
                          G_CONNECT_SWAPPED);
  /* The messages it resumed at start (their rooms are restored already). */
  g_autoptr(GPtrArray) items = gh_outbox_dup_items(outbox);
  for (guint i = 0; i < items->len; i++)
    track_item(ui, g_ptr_array_index(items, i), FALSE);
}

/* ---- the shown conversation ---------------------------------------------------------- */

static void
on_shown_status(GhComposer *composer)
{
  update_reason(ui_of(composer));
}

static void
watch_message(GhSendUi *ui, GhMessage *message)
{
  if (!gh_message_is_self(message))
    return;
  g_signal_handlers_disconnect_by_func(message, on_shown_status, ui->composer);
  g_signal_connect_object(message, "notify::status", G_CALLBACK(on_shown_status),
                          ui->composer, G_CONNECT_SWAPPED);
  find_item(ui, message);
}

static void
on_shown_items(GhComposer *composer, guint position, guint removed, guint added,
               GListModel *conversation)
{
  GhSendUi *ui = ui_of(composer);
  (void)removed;
  for (guint i = position; i < position + added; i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(conversation, i);
    watch_message(ui, message);
  }
  if (added)
    refresh_mention_candidates(ui);
  update_reason(ui);
}

static void
unwatch_shown(GhSendUi *ui)
{
  if (!ui->shown)
    return;
  g_signal_handlers_disconnect_by_func(ui->shown, on_shown_items, ui->composer);
  GListModel *model = G_LIST_MODEL(ui->shown);
  for (guint i = 0; i < g_list_model_get_n_items(model); i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(model, i);
    g_signal_handlers_disconnect_by_func(message, on_shown_status, ui->composer);
  }
}

static void
watch_shown(GhSendUi *ui)
{
  if (!ui->shown)
    return;
  g_signal_connect_object(ui->shown, "items-changed", G_CALLBACK(on_shown_items),
                          ui->composer, G_CONNECT_SWAPPED);
  GListModel *model = G_LIST_MODEL(ui->shown);
  for (guint i = 0; i < g_list_model_get_n_items(model); i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(model, i);
    watch_message(ui, message);
  }
}

/* ---- the disappearing timer ---------------------------------------------------------- */

/* The shown conversation's timer, 0 (hidden) when there is nothing to say. */
static void
update_timer(GhSendUi *ui)
{
  gint64 seconds = 0;
  if (ui->expiry && ui->shown &&
      gh_conversation_get_backend(ui->shown) == GH_CONVERSATION_BACKEND_NIP17) {
    if (gh_store_has_worker(gh_account_store_get_store(ui->store))) {
      /* Timer changes already committed and projected into the room are
       * newer than the composer snapshot (including while expiry was absent). */
      if (!gh_conversation_get_timer_change(ui->shown, &seconds))
        seconds = ui->room_timer >= 0 ? ui->room_timer : gh_expiry_get_default_timer(ui->expiry);
    } else {
      g_autoptr(GError) error = NULL;
      if (!gh_expiry_get_timer(ui->expiry, gh_conversation_get_room_id(ui->shown), &seconds,
                               &error))
        g_message("Groundhog could not read a disappearing timer: %s", error->message);
    }
  }
  gh_composer_set_disappearing_timer(ui->composer, seconds);
}

static void
on_timer_changed(GhExpiry *expiry, const gchar *room_id, gint64 seconds, GhComposer *composer)
{
  GhSendUi *ui = ui_of(composer);
  if (expiry == ui->expiry && ui->shown &&
      g_strcmp0(room_id, gh_conversation_get_room_id(ui->shown)) == 0) {
    ui->timer_revision++;
    ui->room_timer = seconds;
    gh_composer_set_disappearing_timer(ui->composer, seconds);
  }
}

static void
use_expiry(GhSendUi *ui, GhExpiry *expiry)
{
  if (expiry != ui->expiry) {
    if (ui->expiry)
      g_signal_handlers_disconnect_by_data(ui->expiry, ui->composer);
    g_set_object(&ui->expiry, expiry);
    /* Tied to the composer: it stops with the window's widgets. */
    if (expiry)
      g_signal_connect_object(expiry, "timer-changed", G_CALLBACK(on_timer_changed),
                              ui->composer, 0);
  }
  update_timer(ui);
}

/* ---- drafts -------------------------------------------------------------------------- */

static void
on_draft_changed(GhComposer *composer, const gchar *text, gpointer data)
{
  GhSendUi *ui = data;
  (void)composer;
  const gchar *draft = text && *text ? text : NULL;
  if (!ui->drafts || !ui->draft_room ||
      (!ui->draft_unknown && g_strcmp0(draft, ui->draft_saved) == 0))
    return;
  ui->draft_revision++;
  g_autoptr(GError) error = NULL;
  if (!gh_store_conversations_set_draft(ui->drafts, ui->draft_room, draft, &error)) {
    g_message("Groundhog could not save a draft: %s", error->message);
    return;
  }
  g_free(ui->draft_saved);
  ui->draft_saved = g_strdup(draft);
  ui->draft_unknown = FALSE;
}

/* The shown conversation's draft, from the account's store. */
static const gchar *
sync_draft_room(GhSendUi *ui)
{
  return ui->shown && gh_conversation_get_backend(ui->shown) == GH_CONVERSATION_BACKEND_NIP17
    ? ui->draft_room : NULL;
}

typedef struct {
  GWeakRef composer;
  guint draft_revision, timer_revision;
} ComposerRead;

static void
composer_read_free(ComposerRead *read)
{
  g_weak_ref_clear(&read->composer);
  g_free(read);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ComposerRead, composer_read_free)

static void
composer_read_done(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(ComposerRead) read = data;
  g_autoptr(GhComposer) composer = g_weak_ref_get(&read->composer);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhStoreComposerState) state = gh_store_conversations_read_composer_finish(
    GH_STORE_CONVERSATIONS(source), result, &error);
  GhSendUi *ui = composer ? ui_of(composer) : NULL;
  if (!ui || ui->composer_read != g_task_get_cancellable(G_TASK(result)))
    return;
  g_clear_object(&ui->composer_read);
  if (!state) {
    if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      g_message("Groundhog could not read the composer state: %s", error->message);
    return;
  }
  if (read->draft_revision == ui->draft_revision) {
    ui->draft_unknown = FALSE;
    ui->draft_saved = g_steal_pointer(&state->draft);
    if (!gh_composer_get_draft_pending(composer))
      gh_composer_set_text(composer, ui->draft_saved);
  }
  if (read->timer_revision == ui->timer_revision) {
    ui->room_timer = state->timer;
    update_timer(ui);
  }
}

static void
load_draft(GhSendUi *ui)
{
  g_cancellable_cancel(ui->composer_read);
  g_clear_object(&ui->composer_read);
  g_clear_object(&ui->drafts);
  g_clear_pointer(&ui->draft_room, g_free);
  g_clear_pointer(&ui->draft_saved, g_free);
  ui->draft_unknown = FALSE;
  ui->room_timer = -1;
  GhConversationBackend backend = ui->shown ? gh_conversation_get_backend(ui->shown) : 0;
  GhStoreConversations *drafts = (backend == GH_CONVERSATION_BACKEND_NIP17 ||
                                  backend == GH_CONVERSATION_BACKEND_NIP29)
    ? gh_account_store_get_conversations(ui->store) : NULL;
  if (drafts) {
    ui->drafts = g_object_ref(drafts);
    ui->draft_room = g_strdup(gh_conversation_get_room_id(ui->shown));
    g_autoptr(ComposerRead) read = g_new0(ComposerRead, 1);
    g_weak_ref_init(&read->composer, ui->composer);
    read->draft_revision = ui->draft_revision;
    read->timer_revision = ui->timer_revision;
    ui->composer_read = g_cancellable_new();
    if (gh_store_conversations_try_read_composer_worker(drafts, ui->draft_room,
          ui->composer_read, composer_read_done, read)) {
      g_steal_pointer(&read);
      ui->draft_unknown = TRUE;
      gh_composer_set_text(ui->composer, NULL);
      return;
    }
    g_clear_object(&ui->composer_read);
    g_autoptr(GError) error = NULL;
    if (!gh_store_conversations_get_draft(drafts, ui->draft_room, &ui->draft_saved, &error))
      g_message("Groundhog could not read a draft: %s", error->message);
  }
  gh_composer_set_text(ui->composer, ui->draft_saved);
}

static void
refresh_mention_candidates(GhSendUi *ui)
{
  g_autoptr(GStrvBuilder) keys = g_strv_builder_new();
  g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  GhConversation *shown = ui->shown;
  if (shown) {
    const gchar *const *peers = gh_conversation_get_peers(shown);
    for (guint i = 0; peers && peers[i]; i++)
      if (g_hash_table_add(seen, g_strdup(peers[i])))
        g_strv_builder_add(keys, peers[i]);
    if (gh_conversation_get_backend(shown) != GH_CONVERSATION_BACKEND_NIP17) {
      /* Group snapshots can be partial; include authors already present in
       * the room and cached contacts, without making a network lookup. */
      GListModel *messages = G_LIST_MODEL(shown);
      for (guint i = 0; i < g_list_model_get_n_items(messages); i++) {
        g_autoptr(GhMessage) message = g_list_model_get_item(messages, i);
        const gchar *sender = gh_message_get_sender(message);
        if (sender && g_hash_table_add(seen, g_strdup(sender)))
          g_strv_builder_add(keys, sender);
      }
      GListModel *rooms = G_LIST_MODEL(ui->model);
      for (guint i = 0; i < g_list_model_get_n_items(rooms); i++) {
        g_autoptr(GhConversation) room = g_list_model_get_item(rooms, i);
        if (gh_conversation_get_backend(room) != GH_CONVERSATION_BACKEND_NIP17 ||
            gh_conversation_get_is_request(room))
          continue;
        const gchar *const *contacts = gh_conversation_get_peers(room);
        for (guint j = 0; contacts && contacts[j]; j++)
          if (g_hash_table_add(seen, g_strdup(contacts[j])))
            g_strv_builder_add(keys, contacts[j]);
      }
    }
  }
  g_auto(GStrv) candidates = g_strv_builder_end(keys);
  gh_composer_set_mention_candidates(ui->composer, (const gchar *const *) candidates);
}

static void
on_view_conversation(GhComposer *composer)
{
  GhSendUi *ui = ui_of(composer);
  GhConversation *conversation = gh_conversation_view_get_conversation(ui->view);
  if (conversation == ui->shown)
    return;
  /* The draft of the conversation being left is saved first. */
  gh_composer_flush_draft(ui->composer);
  gh_composer_set_error(ui->composer, NULL);
  unwatch_shown(ui);
  g_set_object(&ui->shown, conversation);
  gh_composer_set_mention_room(ui->composer,
                               conversation ? gh_conversation_get_room_id(conversation) : NULL);
  refresh_mention_candidates(ui);
  load_draft(ui);
  watch_shown(ui);
  update_timer(ui);
  update_reason(ui);
  gh_composer_revalidate(ui->composer);
  if (ui->draft_hooks.shown)
    ui->draft_hooks.shown(sync_draft_room(ui), ui->draft_hooks_data);
}

/* ---- why sending is unavailable ---------------------------------------------------- */

static gchar *
store_reason(GhSendUi *ui)
{
  switch (gh_account_store_get_state(ui->store)) {
  case GH_ACCOUNT_STORE_INACTIVE:
  case GH_ACCOUNT_STORE_OPENING:
    return g_strdup(_("Opening message storage…"));
  case GH_ACCOUNT_STORE_LOCKED:
    return g_strdup(_("Message storage is locked. Unlock it to send messages."));
  case GH_ACCOUNT_STORE_UNAVAILABLE:
    return g_strdup(_("Messages can't be sent without private storage on this device."));
  case GH_ACCOUNT_STORE_KEY_MISSING:
    return g_strdup(_("Message storage can't be opened without its key, so messages "
                      "can't be sent."));
  case GH_ACCOUNT_STORE_CORRUPT:
    return g_strdup(_("Message storage is damaged, so messages can't be sent."));
  case GH_ACCOUNT_STORE_ERROR:
    return g_strdup(_("Message storage couldn't be opened, so messages can't be sent."));
  case GH_ACCOUNT_STORE_OPEN:
  case GH_ACCOUNT_STORE_EPHEMERAL:
  default:
    return ui->outbox ? NULL
                      : g_strdup(_("Sending couldn't start on this device, so messages "
                                   "can't be sent."));
  }
}

/* The shown room's newest own message, if the recipient has no message
 * inbox (charter §7.15 state 11). */
static GhMessage *
newest_without_inbox(GhSendUi *ui)
{
  GListModel *model = G_LIST_MODEL(ui->shown);
  for (guint i = g_list_model_get_n_items(model); i > 0; i--) {
    g_autoptr(GhMessage) message = g_list_model_get_item(model, i - 1);
    if (gh_message_is_self(message))
      return gh_message_get_status(message) == GH_MESSAGE_STATUS_CANNOT_SEND_NO_INBOX
               ? message : NULL;
  }
  return NULL;
}

static void
update_reason(GhSendUi *ui)
{
  if (ui->updating)
    return;
  ui->updating = TRUE;
  /* Offline is not a reason: the outbox waits for the connection. */
  g_autofree gchar *reason = gh_account_controller_describe_limits(ui->accounts, TRUE);
  if (!reason)
    reason = store_reason(ui);
  GhMessage *no_inbox = NULL;
  gboolean missing_inbox = FALSE;
  gboolean room = is_room(ui->shown);
  if (!reason && ui->shown) {
    g_auto(GStrv) recipients = delegated(ui, ui->shown) ? NULL : recipients_of(ui, ui->shown);
    const SendDelegate *delegate = delegate_of(ui, ui->shown);
    if (delegate)
      reason = delegate->delegate.reason(ui->shown, delegate->data);
    else if (gh_conversation_get_backend(ui->shown) == GH_CONVERSATION_BACKEND_NIP29)
      /* A relay group without its sending engine (G20b's delegate). */
      reason = g_strdup(_("Replying in group conversations isn't possible yet."));
    else if (gh_conversation_get_backend(ui->shown) == GH_CONVERSATION_BACKEND_MLS)
      /* Only a build without the encrypted-group UI (gh-mls-ui.c's delegate
       * sends otherwise; GH_FEATURE_ENCRYPTED_GROUPS). */
      reason = g_strdup(_("Encrypted groups aren't available in this version yet."));
    else if (!recipients)
      reason = g_strdup(_("Messages can't be sent in private conversations with more than "
                          "10 people."));
    else {
      gboolean cached_missing = ui->directory != NULL && recipients[0] != NULL;
      gboolean cached_found = FALSE;
      for (guint i = 0; ui->directory && recipients[i]; i++) {
        GhInboxStatus status;
        if (!gh_contact_directory_peek_inbox(ui->directory, recipients[i], &status))
          cached_missing = FALSE;
        else if (status == GH_INBOX_FOUND) {
          cached_found = TRUE;
          cached_missing = FALSE;
        }
      }
      if (!cached_found)
        no_inbox = newest_without_inbox(ui);
      missing_inbox = cached_missing || no_inbox != NULL;
    }
    if (missing_inbox)
      reason = room
        ? g_strdup(_("No one in this conversation has set up private messaging yet, so "
                     "messages can't be sent."))
        : g_strdup_printf(_("%s hasn't set up private messaging yet, so messages "
                            "can't be sent to them."),
                          gh_conversation_get_title(ui->shown));
  }

  g_free(ui->no_inbox_rumor);
  ui->no_inbox_rumor = no_inbox ? g_strdup(gh_message_get_rumor_id(no_inbox)) : NULL;
  GhOutboxItem *item = no_inbox ? find_item(ui, no_inbox) : NULL;
  g_simple_action_set_enabled(ui->check_inbox, item && gh_outbox_item_get_can_retry(item));
  gh_composer_set_disabled_reason(ui->composer, reason);
  gh_composer_set_disabled_action(ui->composer, no_inbox ? _("_Check Again") : NULL,
                                  "send.check-inbox");
  /* The banner names the one person, or says nobody in a room has one
   * (nostrc-lff5); the composer gives the reason too. */
  gh_conversation_view_set_recipient_without_inbox(ui->view, missing_inbox && !room
                                                     ? gh_conversation_get_title(ui->shown)
                                                     : NULL);
  gh_conversation_view_set_room_without_inbox(ui->view, missing_inbox && room);
  ui->updating = FALSE;
}

static void
on_directory_changed(GhComposer *composer)
{
  update_reason(ui_of(composer));
}

static void
on_state_source(GhComposer *composer)
{
  GhSendUi *ui = ui_of(composer);
  sync_outbox(ui);
  update_reason(ui);
  gh_composer_revalidate(ui->composer);
}

/* ---- sending ------------------------------------------------------------------------- */

static const gchar *
send_error(const GError *error)
{
  if (g_error_matches(error, GH_STORE_ERROR, GH_STORE_ERROR_FULL))
    return _("Storage is full, so this message was not sent. It is kept here.");
  if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT))
    return _("This message can't be sent privately. It is kept here.");
  return _("This message couldn't be queued for sending. It is kept here.");
}

static gboolean
on_send(GhComposer *composer, const gchar *text, gpointer data)
{
  GhSendUi *ui = data;
  const SendDelegate *delegate = delegate_of(ui, ui->shown);
  g_autoptr(GPtrArray) emoji_tags = gh_composer_dup_emoji_tags(composer);
  if (delegate) {
    g_autoptr(GError) error = NULL;
    if (!delegate->delegate.send(ui->shown, text, emoji_tags, delegate->data, &error)) {
      gh_composer_set_error(composer, error ? error->message
                                            : _("This message can't be sent right now. It is "
                                                "kept here."));
      return FALSE;
    }
    ui->draft_revision++;
    ui->draft_unknown = FALSE;
    g_clear_pointer(&ui->draft_saved, g_free);
    return TRUE;
  }
  g_auto(GStrv) recipients = recipients_of(ui, ui->shown);
  if (!ui->outbox || !recipients) {
    gh_composer_set_error(composer, _("This message can't be sent right now. It is kept here."));
    return FALSE;
  }
  g_autoptr(GError) error = NULL;
  /* T-enqueue: stored with the draft cleared before any signer call, one
   * rumor for everyone in the room (W17). Its "item-added" already showed
   * and bound the message. */
  g_autoptr(GhOutboxItem) item =
    gh_outbox_send_room_with_tags(ui->outbox, (const gchar *const *)recipients, text, emoji_tags, &error);
  if (!item) {
    g_message("Groundhog could not queue a message: %s", error->message);
    gh_composer_set_error(composer, send_error(error));
    return FALSE;
  }
  ui->draft_revision++;
  ui->draft_unknown = FALSE;
  g_clear_pointer(&ui->draft_saved, g_free);
  track_item(ui, item, TRUE);
  return TRUE;
}

static gboolean
text_fits(const gchar *text, gpointer data)
{
  GhSendUi *ui = data;
  g_auto(GStrv) recipients = recipients_of(ui, ui->shown);
  if (!ui->outbox || !recipients)
    return strlen(text) <= GH_COMPOSER_DEFAULT_MAX_BYTES;
  return gh_outbox_text_fits_room(ui->outbox, (const gchar *const *)recipients, text);
}

static void
retry(GhSendUi *ui, GhMessage *message)
{
  g_autoptr(GError) error = NULL;
  const SendDelegate *delegate = message
    ? delegate_of(ui, gh_conversation_store_lookup(ui->model, gh_message_get_room_id(message)))
    : NULL;
  if (delegate) {
    if (!delegate->delegate.retry ||
        !delegate->delegate.retry(message, delegate->data, &error)) {
      g_message("Groundhog could not retry a group message: %s",
                error ? error->message : "no retry");
      toast(ui, _("This message can't be sent again right now"));
    }
    return;
  }
  GhOutboxItem *item = message ? find_item(ui, message) : NULL;
  if (!item) {
    toast(ui, _("This message can't be sent again from this device"));
    return;
  }
  if (!gh_outbox_retry(ui->outbox, gh_outbox_item_get_outbox_id(item), &error)) {
    g_message("Groundhog could not retry a message: %s", error->message);
    toast(ui, _("This message can't be sent again right now"));
  }
}

static void
on_retry_requested(GhComposer *composer, GhMessage *message)
{
  retry(ui_of(composer), message);
}

static void
on_check_inbox(GSimpleAction *action, GVariant *parameter, gpointer data)
{
  GhSendUi *ui = data;
  (void)action;
  (void)parameter;
  GhMessage *message = ui->shown && ui->no_inbox_rumor
                         ? gh_conversation_lookup_message(ui->shown, ui->no_inbox_rumor)
                         : NULL;
  retry(ui, message);
}

/* "Bob", "Bob and Carol", "Bob, Carol and Dave": display names. */
static gchar *
join_names(GPtrArray *pubkeys)
{
  if (pubkeys->len == 0)
    return NULL;
  g_autofree gchar *last = gh_message_row_display_name(g_ptr_array_index(pubkeys, pubkeys->len - 1));
  if (pubkeys->len == 1)
    return g_steal_pointer(&last);
  GString *head = g_string_new(NULL);
  for (guint i = 0; i + 1 < pubkeys->len; i++) {
    g_autofree gchar *name = gh_message_row_display_name(g_ptr_array_index(pubkeys, i));
    if (i > 0)
      /* TRANSLATORS: separates names in a list, "Bob, Carol and Dave". */
      g_string_append(head, _(", "));
    g_string_append(head, name);
  }
  g_autofree gchar *first = g_string_free(head, FALSE);
  /* TRANSLATORS: the end of a list of names, "Bob, Carol and Dave". */
  return g_strdup_printf(_("%s and %s"), first, last);
}

/* A room message that reached some people: who has it and who doesn't
 * (W17, charter §3.6 "Sent to some people ... per recipient"). */
static gchar *
room_detail(GPtrArray *recipients)
{
  g_autoptr(GPtrArray) sent = g_ptr_array_new();
  g_autoptr(GPtrArray) pending = g_ptr_array_new();
  g_autoptr(GPtrArray) missing = g_ptr_array_new();
  for (guint i = 0; i < recipients->len; i++) {
    const GhOutboxRecipient *recipient = g_ptr_array_index(recipients, i);
    switch (recipient->state) {
    case GH_OUTBOX_RECIPIENT_SENT:
      g_ptr_array_add(sent, recipient->pubkey);
      break;
    case GH_OUTBOX_RECIPIENT_WAITING:
    case GH_OUTBOX_RECIPIENT_RETRYING:
      g_ptr_array_add(pending, recipient->pubkey);
      break;
    case GH_OUTBOX_RECIPIENT_NOT_SENT:
    case GH_OUTBOX_RECIPIENT_NO_INBOX:
    default:
      g_ptr_array_add(missing, recipient->pubkey);
      break;
    }
  }
  g_autofree gchar *sent_names = join_names(sent);
  g_autofree gchar *pending_names = join_names(pending);
  g_autofree gchar *missing_names = join_names(missing);
  /* "Sent" is relay acceptance, as everywhere (UX-5). */
  g_autoptr(GPtrArray) parts = g_ptr_array_new_with_free_func(g_free);
  if (sent_names)
    g_ptr_array_add(parts, g_strdup_printf(_("Sent to %s."), sent_names));
  if (pending_names)
    g_ptr_array_add(parts, g_strdup_printf(_("Still sending to %s."), pending_names));
  if (missing_names)
    g_ptr_array_add(parts, g_strdup_printf(_("Not sent to %s."), missing_names));
  g_ptr_array_add(parts, NULL);
  return g_strjoinv(" ", (gchar **)parts->pdata);
}

/* The description of a recipient without message relays. */
static const gchar *
no_relays_outcome(GhOutboxRecipientState state)
{
  return state == GH_OUTBOX_RECIPIENT_NO_INBOX
    ? _("They haven't set up private messaging yet, so nothing was sent to them.")
    : _("Groundhog couldn't look up their message relays yet.");
}

/* Delivery details (charter §3.6 "details on demand"): every recipient's
 * relays, in a room also those without any (nothing went out for them). */
static GhDeliveryReport *
delivery_report(GhMessage *message, gpointer data)
{
  GhSendUi *ui = data;
  const SendDelegate *delegate = message
    ? delegate_of(ui, gh_conversation_store_lookup(ui->model, gh_message_get_room_id(message)))
    : NULL;
  if (delegate)
    return delegate->delegate.report ? delegate->delegate.report(message, delegate->data) : NULL;
  GhOutboxItem *item = find_item(ui, message);
  if (!item)
    return NULL;
  GhDeliveryReport *report = gh_delivery_report_new();
  g_autoptr(GPtrArray) targets = gh_outbox_item_dup_targets(item);
  g_autoptr(GPtrArray) recipients = gh_outbox_item_dup_recipients(item);
  gboolean room = recipients->len > 1;
  gboolean targetless_added = !room;
  for (guint i = 0; i <= targets->len; i++) {
    const GhOutboxTarget *target = i < targets->len ? g_ptr_array_index(targets, i) : NULL;
    gboolean self_copy = target && target->role == GH_STORE_OUTBOX_ROLE_SELF_WRAP;
    /* Recipients come first; those without relays close their part. */
    if (!targetless_added && (!target || self_copy)) {
      targetless_added = TRUE;
      for (guint j = 0; j < recipients->len; j++) {
        const GhOutboxRecipient *recipient = g_ptr_array_index(recipients, j);
        if (recipient->relays == 0 && recipient->state != GH_OUTBOX_RECIPIENT_WAITING)
          gh_delivery_report_add(report, recipient->pubkey, NULL, FALSE,
                                 no_relays_outcome(recipient->state));
      }
    }
    if (target)
      gh_delivery_report_add(report, self_copy ? NULL : target->pubkey, target->url,
                             target->target_class == GH_TARGET_CLASS_ACCEPTED,
                             target->description);
  }
  report->detail = room && gh_outbox_item_get_status(item) == GH_MESSAGE_STATUS_PARTIALLY_SENT
                     ? room_detail(recipients)
                     : g_strdup(gh_outbox_item_get_detail(item));
  report->next_attempt_at = gh_outbox_item_get_next_attempt_at(item);
  report->self_copy_missing = gh_outbox_item_get_self_copy_missing(item);
  return report;
}

/* ---- messages the signer has not unlocked (charter §7.15 state 12) ---------------------- */

static void
on_inbox_changed(GhComposer *composer)
{
  GhSendUi *ui = ui_of(composer);
  gh_conversation_view_set_locked_messages(ui->view, gh_dm_inbox_get_locked(ui->inbox),
                                           gh_dm_inbox_signer_is_grotto(ui->inbox));
}

static void
on_unlock_requested(GhComposer *composer)
{
  GhSendUi *ui = ui_of(composer);
  gh_dm_inbox_unlock(ui->inbox);
}

static void
on_retry_draft_sync(GSimpleAction *action, GVariant *parameter, gpointer data)
{
  (void) action; (void) parameter;
  GhSendUi *ui = data;
  if (ui->draft_hooks.retry)
    ui->draft_hooks.retry(ui->draft_hooks_data);
}

/* ---- public -------------------------------------------------------------------------- */

void
gh_send_ui_attach(GhWindow *window, const GhSendUiConfig *config)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  g_return_if_fail(config != NULL);
  g_return_if_fail(GH_IS_ACCOUNT_CONTROLLER(config->accounts));
  g_return_if_fail(GH_IS_CONVERSATION_STORE(config->conversations));
  g_return_if_fail(GH_IS_ACCOUNT_STORE(config->account_store));
  g_return_if_fail(!config->inbox || GH_IS_DM_INBOX(config->inbox));
  g_return_if_fail(!config->settings || G_IS_SETTINGS(config->settings));
  g_return_if_fail(!config->expiry || GH_IS_EXPIRY(config->expiry));
  g_return_if_fail(g_object_get_data(G_OBJECT(window), SEND_UI_DATA) == NULL);
  GhContentPage *content = gh_window_get_content(window);
  GtkWidget *view = gh_content_page_get_view(content);
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(view));

  GhSendUi *ui = g_new0(GhSendUi, 1);
  ui->room_timer = -1;
  ui->window = GTK_WIDGET(window);
  ui->composer = gh_content_page_get_composer(content);
  ui->view = GH_CONVERSATION_VIEW(view);
  ui->accounts = g_object_ref(config->accounts);
  ui->model = g_object_ref(config->conversations);
  ui->store = g_object_ref(config->account_store);
  ui->directory = config->directory ? g_object_ref(config->directory) : NULL;
  if (ui->directory)
    g_signal_connect_object(ui->directory, "changed", G_CALLBACK(on_directory_changed),
                            ui->composer, G_CONNECT_SWAPPED);
  ui->inbox = config->inbox ? g_object_ref(config->inbox) : NULL;
  ui->settings = config->settings ? g_object_ref(config->settings) : NULL;
  ui->items = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
  ui->unknown = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  g_object_set_data_full(G_OBJECT(window), SEND_UI_DATA, ui, send_ui_free);
  g_object_set_data(G_OBJECT(ui->composer), SEND_UI_DATA, ui);

  g_autoptr(GSimpleActionGroup) group = g_simple_action_group_new();
  ui->check_inbox = g_simple_action_new("check-inbox", NULL);
  g_simple_action_set_enabled(ui->check_inbox, FALSE);
  g_signal_connect(ui->check_inbox, "activate", G_CALLBACK(on_check_inbox), ui);
  g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(ui->check_inbox));
  ui->retry_sync = g_simple_action_new("retry-draft-sync", NULL);
  g_simple_action_set_enabled(ui->retry_sync, FALSE);
  g_signal_connect(ui->retry_sync, "activate", G_CALLBACK(on_retry_draft_sync), ui);
  g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(ui->retry_sync));
  gtk_widget_insert_action_group(GTK_WIDGET(window), "send", G_ACTION_GROUP(group));

  if (ui->settings) {
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(ui->settings, "settings-schema", &schema, NULL);
    if (schema && g_settings_schema_has_key(schema, "enter-sends"))
      g_settings_bind(ui->settings, "enter-sends", ui->composer, "enter-sends",
                      G_SETTINGS_BIND_GET);
  }
  gh_composer_set_length_func(ui->composer, text_fits, ui, NULL);
  g_signal_connect(ui->composer, "send", G_CALLBACK(on_send), ui);
  g_signal_connect(ui->composer, "draft-changed", G_CALLBACK(on_draft_changed), ui);

  gh_conversation_view_set_delivery_report_func(ui->view, delivery_report, ui, NULL);
  g_signal_connect_object(ui->view, "retry-requested", G_CALLBACK(on_retry_requested),
                          ui->composer, G_CONNECT_SWAPPED);
  g_signal_connect_object(ui->view, "notify::conversation", G_CALLBACK(on_view_conversation),
                          ui->composer, G_CONNECT_SWAPPED);
  if (ui->inbox) {
    g_signal_connect_object(ui->view, "unlock-requested", G_CALLBACK(on_unlock_requested),
                            ui->composer, G_CONNECT_SWAPPED);
    g_signal_connect_object(ui->inbox, "changed", G_CALLBACK(on_inbox_changed), ui->composer,
                            G_CONNECT_SWAPPED);
    on_inbox_changed(ui->composer);
  }
  g_signal_connect_object(ui->accounts, "changed", G_CALLBACK(on_state_source), ui->composer,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(ui->store, "changed", G_CALLBACK(on_state_source), ui->composer,
                          G_CONNECT_SWAPPED);
  sync_outbox(ui);
  use_expiry(ui, config->expiry);
  on_view_conversation(ui->composer);
  update_reason(ui);
}

void
gh_send_ui_set_expiry(GhWindow *window, GhExpiry *expiry)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  g_return_if_fail(!expiry || GH_IS_EXPIRY(expiry));
  GhSendUi *ui = g_object_get_data(G_OBJECT(window), SEND_UI_DATA);
  if (ui)
    use_expiry(ui, expiry);
}

static void
delegates_changed(GhSendUi *ui)
{
  /* The shown conversation may change hands: its draft and reason too. */
  load_draft(ui);
  update_reason(ui);
  gh_composer_revalidate(ui->composer);
}

void
gh_send_ui_set_delegate(GhWindow *window, const GhSendUiDelegate *delegate, gpointer data)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  g_return_if_fail(!delegate || (delegate->handles && delegate->reason && delegate->send));
  GhSendUi *ui = g_object_get_data(G_OBJECT(window), SEND_UI_DATA);
  if (!ui)
    return;
  memset(ui->delegates, 0, sizeof ui->delegates);
  ui->n_delegates = 0;
  if (delegate) {
    ui->delegates[0].delegate = *delegate;
    ui->delegates[0].data = data;
    ui->n_delegates = 1;
  }
  delegates_changed(ui);
}

void
gh_send_ui_add_delegate(GhWindow *window, const GhSendUiDelegate *delegate, gpointer data)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  g_return_if_fail(delegate && delegate->handles && delegate->reason && delegate->send);
  GhSendUi *ui = g_object_get_data(G_OBJECT(window), SEND_UI_DATA);
  if (!ui)
    return;
  guint slot = 0;
  while (slot < ui->n_delegates && ui->delegates[slot].delegate.handles != delegate->handles)
    slot++;
  g_return_if_fail(slot < MAX_DELEGATES);
  ui->delegates[slot].delegate = *delegate;
  ui->delegates[slot].data = data;
  if (slot == ui->n_delegates)
    ui->n_delegates++;
  delegates_changed(ui);
}

void
gh_send_ui_set_draft_hooks(GhWindow *window, const GhSendUiDraftHooks *hooks, gpointer data)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  GhSendUi *ui = g_object_get_data(G_OBJECT(window), SEND_UI_DATA);
  if (!ui)
    return;
  ui->draft_hooks = hooks ? *hooks : (GhSendUiDraftHooks) { 0 };
  ui->draft_hooks_data = hooks ? data : NULL;
  if (ui->draft_hooks.shown)
    ui->draft_hooks.shown(sync_draft_room(ui), ui->draft_hooks_data);
}

static void
draft_room_opened(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GhConversation) room = gh_conversation_store_open_room_finish(
    GH_CONVERSATION_STORE(source), result, &error);
  if (!room && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    g_message("Groundhog could not list a conversation with a synced draft: %s", error->message);
}

void
gh_send_ui_apply_remote_draft(GhWindow *window, const gchar *room_key, const gchar *text)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  g_return_if_fail(room_key != NULL);
  GhSendUi *ui = g_object_get_data(G_OBJECT(window), SEND_UI_DATA);
  if (!ui)
    return;
  if (text && !*text)
    text = NULL;
  if (!gh_conversation_store_lookup(ui->model, room_key)) {
    /* A draft written elsewhere for a room this device has not listed:
     * the room's other participants (or the account itself). */
    g_auto(GStrv) members = g_strsplit(room_key, ",", -1);
    g_autoptr(GStrvBuilder) peers = g_strv_builder_new();
    const gchar *account = gh_conversation_store_get_account(ui->model);
    for (guint i = 0; members[i]; i++)
      if (g_strv_length(members) == 1 || g_strcmp0(members[i], account))
        g_strv_builder_add(peers, members[i]);
    g_auto(GStrv) list = g_strv_builder_end(peers);
    gh_conversation_store_open_room_async(ui->model, (const gchar *const *)list, NULL,
                                          draft_room_opened, NULL);
  }
  if (!ui->draft_room || g_strcmp0(ui->draft_room, room_key))
    return; /* not shown: the store already holds it for when it is */
  /* A programmatic update: no draft-changed, and the saved-draft memory
   * follows so a later edit back to this text is still saved. */
  ui->draft_revision++;
  ui->draft_unknown = FALSE;
  gh_composer_set_text(ui->composer, text);
  g_free(ui->draft_saved);
  ui->draft_saved = g_strdup(text);
}

gboolean
gh_send_ui_composer_focused(GhWindow *window, const gchar *room_key)
{
  g_return_val_if_fail(GH_IS_WINDOW(window), FALSE);
  GhSendUi *ui = g_object_get_data(G_OBJECT(window), SEND_UI_DATA);
  if (!ui || !ui->draft_room || g_strcmp0(ui->draft_room, room_key))
    return FALSE;
  GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(window));
  return focus && gtk_widget_is_ancestor(focus, GTK_WIDGET(ui->composer));
}

void
gh_send_ui_set_draft_status(GhWindow *window, const gchar *status, gboolean can_retry)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  GhSendUi *ui = g_object_get_data(G_OBJECT(window), SEND_UI_DATA);
  if (!ui)
    return;
  gboolean retry = can_retry && status && *status && ui->draft_hooks.retry;
  gh_composer_set_status(ui->composer, status);
  gh_composer_set_status_action(ui->composer, retry ? _("_Retry") : NULL, "send.retry-draft-sync");
  g_simple_action_set_enabled(ui->retry_sync, retry);
}

void
gh_send_ui_refresh(GhWindow *window)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  GhSendUi *ui = g_object_get_data(G_OBJECT(window), SEND_UI_DATA);
  if (ui)
    update_reason(ui);
}
