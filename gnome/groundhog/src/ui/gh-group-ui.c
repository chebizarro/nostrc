#include "gh-dialog-close.h"
#include "gh-announce.h"
#include "gh-group-ui.h"

#include "gh-composer.h"
#include "gh-conversation-view.h"
#include "gh-group-copy.h"
#include "gh-group-join-page.h"
#include "gh-group-restore-dialog.h"
#include "gh-new-group-page.h"
#include "gh-send-ui.h"
#include "gh-store.h"
#include "gh-store-nip29.h"

#include <glib/gi18n.h>

#define GROUP_UI_DATA "groundhog-group-ui"

typedef struct {
  GhWindow *window; /* not owned: the struct is its data */
  GhConversationStore *model;
  GhGroupUiServiceFunc service_func;
  gpointer service_data;
  GhGroupNameFunc display_name;
  gpointer names_data;
  GhConversationListLoadOlder load_older;
  GhConversationListLoadOlder load_newer;
  GhConversationListLoadOlder reset_latest;
  gpointer load_older_data;
  GSimpleAction *join_action;
  GSimpleAction *new_action;
  GhNip29Service *watched; /* weak: whose rooms refresh the composer */
  GhGroupUiNewGroupFunc extend_new; /* qp24.13 part 2: the encrypted page */
  gpointer extend_new_data;
  GhGroupUiGroupListFunc list_func;  /* nostrc-90jof */
  GhNip29GroupList *watched_list;    /* weak */
  GtkWidget *restore_dialog;         /* weak: the one presented */
  gulong map_handler;
} GroupUi;

static GhNip29Service *
current(GroupUi *ui)
{
  return ui->service_func(ui->service_data);
}

static GroupUi *
ui_of(GhWindow *window)
{
  return g_object_get_data(G_OBJECT(window), GROUP_UI_DATA);
}

/* ---- the composer's reason and member suggestions follow the rooms ------------------- */

static void
sync_mention_members(GhWindow *window)
{
  GroupUi *ui = ui_of(window);
  GhContentPage *content = gh_window_get_content(window);
  GhComposer *composer = content ? gh_content_page_get_composer(content) : NULL;
  GhConversationView *view = content ? GH_CONVERSATION_VIEW(gh_content_page_get_view(content))
                                     : NULL;
  GhConversation *conversation = view ? gh_conversation_view_get_conversation(view) : NULL;
  GhNip29Service *service = ui ? current(ui) : NULL;
  if (!composer || !conversation || !service ||
      gh_conversation_get_backend(conversation) != GH_CONVERSATION_BACKEND_NIP29)
    return;
  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup_room(
    service, gh_conversation_get_room_id(conversation));
  const GhNip29Group *group = room ? gh_nip29_room_get_group(room) : NULL;
  g_auto(GStrv) members = NULL;
  if (group)
    gh_nip29_group_dup_members(group, &members);
  gh_composer_set_mention_members(composer, gh_conversation_get_room_id(conversation),
                                   (const gchar *const *) members);
}


static GhNip29Room *
shown_room(GhConversationView *view, GroupUi *ui)
{
  GhConversation *conversation = gh_conversation_view_get_conversation(view);
  GhNip29Service *service = ui ? current(ui) : NULL;
  if (!service || !conversation ||
      gh_conversation_get_backend(conversation) != GH_CONVERSATION_BACKEND_NIP29)
    return NULL;
  return gh_nip29_service_lookup_room(service, gh_conversation_get_room_id(conversation));
}

static GhGroupGate
removal_gate(GhConversationView *view, GhMessage *message, GhWindow *window)
{
  GroupUi *ui = ui_of(window);
  g_autoptr(GhNip29Room) room = shown_room(view, ui);
  if (!room || g_strcmp0(gh_message_get_room_id(message), gh_nip29_room_get_room_id(room)) ||
      g_strcmp0(gh_message_get_account(message), gh_nip29_service_get_account(current(ui))) ||
      (gh_message_is_self(message) && gh_message_get_status(message) != GH_MESSAGE_STATUS_SENT))
    return GH_GROUP_GATE_HIDDEN;
  return gh_group_room_gate(room, NOSTR_PERMISSION_DELETE_EVENT);
}

static gboolean
can_remove_group_message(GhConversationView *view, GhMessage *message, GhWindow *window)
{
  return removal_gate(view, message, window) != GH_GROUP_GATE_HIDDEN;
}

static void
removal_toast(GhWindow *window, const gchar *text)
{
  AdwToast *toast = adw_toast_new(text);
  adw_toast_set_use_markup(toast, FALSE);
  adw_toast_overlay_add_toast(gh_window_get_toasts(window), toast);
  gh_accessible_announce(GTK_ACCESSIBLE(window), text, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
}

static void
on_removal_result(GhNip29Op *op, GParamSpec *pspec, GhWindow *window)
{
  (void)pspec;
  GhNip29OpResult result = gh_nip29_op_get_result(op);
  if (!gh_nip29_op_result_is_final(result))
    return;
  g_signal_handlers_disconnect_by_func(op, on_removal_result, window);
  g_autofree gchar *reason = gh_group_relay_reason(gh_nip29_op_get_relay_message(op));
  g_autofree gchar *text = NULL;
  if (result == GH_NIP29_OP_ACCEPTED || result == GH_NIP29_OP_DUPLICATE)
    text = g_strdup(_("The relay accepted the removal"));
  else if (result == GH_NIP29_OP_REJECTED)
    text = reason ? g_strdup_printf(_("The relay refused to remove the message: %s"), reason)
                  : g_strdup(_("The relay refused to remove the message"));
  else
    text = reason ? g_strdup_printf(_("Removal request not sent: %s"), reason)
                  : g_strdup(_("Removal request not sent"));
  removal_toast(window, text);
}

static void
on_confirm_removal(AdwAlertDialog *dialog, const gchar *response, GhWindow *window)
{
  if (!g_str_equal(response, "remove"))
    return;
  GroupUi *ui = ui_of(window);
  GhContentPage *content = gh_window_get_content(window);
  GtkWidget *widget = content ? gh_content_page_get_view(content) : NULL;
  if (!GH_IS_CONVERSATION_VIEW(widget))
    return;
  GhConversationView *view = GH_CONVERSATION_VIEW(widget);
  GhMessage *message = g_object_get_data(G_OBJECT(dialog), "message");
  GhConversation *conversation = gh_conversation_view_get_conversation(view);
  const gchar *event_id = gh_message_get_rumor_id(message);
  if (!conversation || gh_conversation_lookup_message(conversation, event_id) != message ||
      !gh_conversation_view_can_remove_group_message(view, message))
    return;
  g_autoptr(GhNip29Room) room = shown_room(view, ui);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNip29Op) op = gh_nip29_service_delete_event(current(ui), room, event_id, NULL, &error);
  if (!op) {
    removal_toast(window, _("Removal request not sent"));
    return;
  }
  g_signal_connect_object(op, "notify::result", G_CALLBACK(on_removal_result), window, 0);
  on_removal_result(op, NULL, window);
}

static void
on_remove_group_message(GhConversationView *view, GhMessage *message, GhWindow *window)
{
  GhGroupGate gate = removal_gate(view, message, window);
  if (gate == GH_GROUP_GATE_HIDDEN)
    return;
  const gchar *body = gate == GH_GROUP_GATE_RELAY_DECIDES
    ? _("Ask the relay to remove this message from the group. The relay decides whether you’re allowed.")
    : _("Ask the relay to remove this message from the group. Other people may already have seen it.");
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(_("Remove Message?"), body));
  adw_alert_dialog_add_responses(dialog, "cancel", _("_Cancel"), "remove", _("_Remove"), NULL);
  adw_alert_dialog_set_response_appearance(dialog, "remove", ADW_RESPONSE_DESTRUCTIVE);
  adw_alert_dialog_set_default_response(dialog, "cancel");
  adw_alert_dialog_set_close_response(dialog, "cancel");
  g_object_set_data_full(G_OBJECT(dialog), "message", g_object_ref(message), g_object_unref);
  g_signal_connect_object(dialog, "response", G_CALLBACK(on_confirm_removal), window, 0);
  adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(view));
}

static void
sync_group_banner(GhWindow *window)
{
  GhContentPage *content = gh_window_get_content(window);
  GtkWidget *widget = content ? gh_content_page_get_view(content) : NULL;
  if (!GH_IS_CONVERSATION_VIEW(widget))
    return;
  GhConversationView *view = GH_CONVERSATION_VIEW(widget);
  g_autoptr(GhNip29Room) room = shown_room(view, ui_of(window));
  g_autofree gchar *title = NULL;
  gboolean retry = FALSE;
  if (room) {
    GhNip29JoinState join = gh_nip29_room_get_join_state(room);
    GhNip29ReadState read = gh_nip29_room_get_read_state(room);
    const gchar *detail = gh_nip29_room_get_detail(room);
    if (join != GH_NIP29_JOIN_MEMBER) {
      g_autoptr(GhNip29Op) op = gh_nip29_room_dup_request_op(room);
      g_autofree gchar *host = gh_group_relay_host(gh_nip29_room_get_relay_url(room));
      g_autoptr(GhGroupStateCopy) copy = gh_group_join_copy(join, op, FALSE, detail, host);
      g_autofree gchar *reason = join == GH_NIP29_JOIN_NOT_SENT || join == GH_NIP29_JOIN_DENIED ||
        join == GH_NIP29_JOIN_REMOVED ? gh_group_relay_reason(detail) : NULL;
      title = reason ? g_strdup_printf(_("%s: %s"), copy->title, reason) : g_strdup(copy->title);
      retry = join == GH_NIP29_JOIN_NOT_SENT && op && gh_nip29_op_get_can_retry(op);
    } else if (read != GH_NIP29_READ_LIVE) {
      g_autofree gchar *reason = read == GH_NIP29_READ_REFUSED || read == GH_NIP29_READ_AUTH_REQUIRED
        ? gh_group_relay_reason(detail) : NULL;
      title = reason ? g_strdup_printf(_("%s. The relay said: “%s”"), gh_group_read_copy(read), reason)
                     : g_strdup(gh_group_read_copy(read));
    }
  }
  gh_conversation_view_set_group_banner(view, title, retry);
}

static void
on_group_retry(GhConversationView *view, GhWindow *window)
{
  GroupUi *ui = ui_of(window);
  g_autoptr(GhNip29Room) room = shown_room(view, ui);
  if (!room || gh_nip29_room_get_join_state(room) != GH_NIP29_JOIN_NOT_SENT)
    return;
  g_autoptr(GhNip29Op) op = gh_nip29_room_dup_request_op(room);
  if (!op || !gh_nip29_op_get_can_retry(op))
    return;
  g_autoptr(GError) error = NULL;
  if (!gh_nip29_outbox_retry(gh_nip29_service_get_outbox(current(ui)), op, &error))
    adw_toast_overlay_add_toast(gh_window_get_toasts(window),
                              adw_toast_new(_("The join request couldn’t be retried")));
}

static void
refresh_composer(GhWindow *window)
{
  gh_send_ui_refresh(window);
}

static void
watch_rooms(GroupUi *ui)
{
  if (!ui->watched)
    return;
  GListModel *rooms = G_LIST_MODEL(ui->watched);
  for (guint i = 0; i < g_list_model_get_n_items(rooms); i++) {
    g_autoptr(GhNip29Room) room = g_list_model_get_item(rooms, i);
    g_signal_handlers_disconnect_by_func(room, refresh_composer, ui->window);
    g_signal_connect_object(room, "notify::join-state", G_CALLBACK(refresh_composer),
                            ui->window, G_CONNECT_SWAPPED);
    g_signal_connect_object(room, "notify::is-restricted", G_CALLBACK(refresh_composer),
                            ui->window, G_CONNECT_SWAPPED);
    g_signal_connect_object(room, "notify::buzz-read-only", G_CALLBACK(refresh_composer),
                            ui->window, G_CONNECT_SWAPPED);
    g_signal_handlers_disconnect_by_func(room, sync_group_banner, ui->window);
    g_signal_connect_object(room, "notify::join-state", G_CALLBACK(sync_group_banner),
                            ui->window, G_CONNECT_SWAPPED);
    g_signal_connect_object(room, "notify::read-state", G_CALLBACK(sync_group_banner),
                            ui->window, G_CONNECT_SWAPPED);
    g_signal_connect_object(room, "notify::detail", G_CALLBACK(sync_group_banner),
                            ui->window, G_CONNECT_SWAPPED);
    g_signal_handlers_disconnect_by_func(room, sync_mention_members, ui->window);
    g_signal_connect_object(room, "group-changed", G_CALLBACK(sync_mention_members),
                            ui->window, G_CONNECT_SWAPPED);
  }
}

static void
on_rooms_changed(GhWindow *window)
{
  GroupUi *ui = ui_of(window);
  if (ui) {
    watch_rooms(ui);
    gh_send_ui_refresh(window);
    sync_mention_members(window);
    sync_group_banner(window);
  }
}

static void sync_service(GroupUi *ui);

/* ---- Restore Groups (nostrc-90jof) ---------------------------------------------------- */

static GhNip29GroupList *
current_list(GroupUi *ui)
{
  return ui->list_func ? ui->list_func(ui->service_data) : NULL;
}

static void offer_restore(GroupUi *ui);

static void
on_restore_response(AdwAlertDialog *dialog, const gchar *response, gpointer data)
{
  GroupUi *ui = data;
  GhNip29GroupList *list = current_list(ui);
  if (!list || list != ui->watched_list)
    return;
  if (g_strcmp0(response, GH_GROUP_RESTORE_RESPONSE_RESTORE) == 0) {
    g_autoptr(GPtrArray) chosen = gh_group_restore_dialog_dup_selected(
      GH_GROUP_RESTORE_DIALOG(dialog));
    g_autoptr(GError) error = NULL;
    guint started = gh_nip29_group_list_restore(list, chosen, &error);
    if (error)
      g_message("Groundhog could not restore every group: %s", error->message);
    g_autofree gchar *text = started == chosen->len
      ? g_strdup_printf(g_dngettext(NULL, "Asked %u group to let you in again",
                                    "Asked %u groups to let you in again", started), started)
      : g_strdup_printf(_("Asked %u of %u groups to let you in again"), started, chosen->len);
    adw_toast_overlay_add_toast(gh_window_get_toasts(ui->window), adw_toast_new(text));
  }
  /* Whatever was not restored is not offered again this session. */
  gh_nip29_group_list_dismiss(list);
}

static void
on_window_mapped(GtkWidget *window, gpointer data)
{
  GroupUi *ui = data;
  g_clear_signal_handler(&ui->map_handler, window);
  offer_restore(ui);
}

static void
offer_restore(GroupUi *ui)
{
  GhNip29GroupList *list = ui->watched_list;
  if (!list || ui->restore_dialog || ui->map_handler)
    return;
  g_autoptr(GPtrArray) groups = gh_nip29_group_list_dup_restorable(list);
  if (!groups->len)
    return;
  if (!gtk_widget_get_mapped(GTK_WIDGET(ui->window))) {
    /* In the background: asked once the window is shown. */
    ui->map_handler = g_signal_connect(ui->window, "map", G_CALLBACK(on_window_mapped), ui);
    return;
  }
  GhGroupRestoreDialog *dialog = gh_group_restore_dialog_new(groups);
  ui->restore_dialog = GTK_WIDGET(dialog);
  g_object_add_weak_pointer(G_OBJECT(dialog), (gpointer *)&ui->restore_dialog);
  g_signal_connect(dialog, "response", G_CALLBACK(on_restore_response), ui);
  adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(ui->window));
}

static void
on_list_changed(GtkWidget *window)
{
  GroupUi *ui = ui_of(GH_WINDOW(window));
  if (ui)
    offer_restore(ui);
}

static void
on_list_gone(gpointer data, GObject *where)
{
  GroupUi *ui = data;
  (void)where;
  ui->watched_list = NULL;
}

static void
sync_list(GroupUi *ui)
{
  GhNip29GroupList *list = current_list(ui);
  if (list == ui->watched_list)
    return;
  if (ui->watched_list) {
    g_signal_handlers_disconnect_by_func(ui->watched_list, on_list_changed, ui->window);
    g_object_weak_unref(G_OBJECT(ui->watched_list), on_list_gone, ui);
  }
  if (ui->restore_dialog)
    gh_dialog_force_close(ADW_DIALOG(ui->restore_dialog));
  ui->watched_list = list;
  if (list) {
    g_object_weak_ref(G_OBJECT(list), on_list_gone, ui);
    g_signal_connect_object(list, "changed", G_CALLBACK(on_list_changed), ui->window,
                            G_CONNECT_SWAPPED);
    offer_restore(ui);
  }
}

static void
on_watched_gone(gpointer data, GObject *where)
{
  GroupUi *ui = data;
  (void)where;
  ui->watched = NULL;
  g_simple_action_set_enabled(ui->join_action, FALSE);
  g_simple_action_set_enabled(ui->new_action, FALSE);
}

static void
sync_service(GroupUi *ui)
{
  GhNip29Service *service = current(ui);
  g_simple_action_set_enabled(ui->join_action, service != NULL);
  g_simple_action_set_enabled(ui->new_action, service != NULL);
  if (service != ui->watched) {
    if (ui->watched) {
      g_signal_handlers_disconnect_by_func(ui->watched, on_rooms_changed, ui->window);
      g_object_weak_unref(G_OBJECT(ui->watched), on_watched_gone, ui);
    }
    ui->watched = service;
    if (service) {
      g_object_weak_ref(G_OBJECT(service), on_watched_gone, ui);
      g_signal_connect_object(service, "items-changed", G_CALLBACK(on_rooms_changed),
                              ui->window, G_CONNECT_SWAPPED);
      watch_rooms(ui);
    }
  }
  sync_list(ui);
  gh_send_ui_refresh(ui->window);
  sync_mention_members(ui->window);
  sync_group_banner(ui->window);
}

static void
on_state_changed(GhWindow *window)
{
  GroupUi *ui = ui_of(window);
  if (ui)
    sync_service(ui);
}

/* ---- the composer delegate ------------------------------------------------------------- */

static gboolean
delegate_handles(GhConversation *conversation, gpointer data)
{
  (void)data;
  return gh_conversation_get_backend(conversation) == GH_CONVERSATION_BACKEND_NIP29;
}

static gchar *
delegate_reason(GhConversation *conversation, gpointer data)
{
  return gh_group_room_send_reason(current(data), gh_conversation_get_room_id(conversation));
}

static gboolean
delegate_send(GhConversation *conversation, const gchar *text, GPtrArray *emoji_tags,
              gpointer data, GError **error)
{
  GhNip29Service *service = current(data);
  g_autoptr(GhNip29Room) room = service ? gh_nip29_service_lookup_room(
                                            service, gh_conversation_get_room_id(conversation))
                                        : NULL;
  if (!room) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                        _("This group isn’t available, so the message was not sent. It is kept "
                          "here."));
    return FALSE;
  }
  g_autoptr(GError) local = NULL;
  /* T-enqueue before any signer call; the service lists the message at once. */
  g_autoptr(GhNip29Op) op = gh_nip29_service_send_with_tags(service, room, text, emoji_tags, &local);
  if (op)
    return TRUE;
  g_message("Groundhog could not queue a group message: %s", local->message);
  if (g_error_matches(local, GH_STORE_ERROR, GH_STORE_ERROR_FULL))
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                        _("Storage is full, so this message was not sent. It is kept here."));
  else if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED))
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                        _("Join this group to write in it. The message is kept here."));
  else
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        _("This message couldn't be queued for sending. It is kept here."));
  return FALSE;
}

static gboolean
delegate_retry(GhMessage *message, gpointer data, GError **error)
{
  GhNip29Service *service = current(data);
  g_autoptr(GhNip29Op) op = gh_group_find_message_op(service,
                                                     gh_message_get_rumor_id(message));
  if (!op) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                        "No queued group message to retry");
    return FALSE;
  }
  return gh_nip29_outbox_retry(gh_nip29_service_get_outbox(service), op, error);
}

static GhDeliveryReport *
delegate_report(GhMessage *message, gpointer data)
{
  g_autoptr(GhNip29Op) op = gh_group_find_message_op(current(data),
                                                     gh_message_get_rumor_id(message));
  if (!op)
    return NULL;
  GhDeliveryReport *report = gh_delivery_report_new();
  GhNip29OpResult result = gh_nip29_op_get_result(op);
  g_autofree gchar *outcome = gh_group_op_outcome(op);
  gh_delivery_report_add(report, NULL, gh_nip29_op_get_relay_url(op),
                         result == GH_NIP29_OP_ACCEPTED || result == GH_NIP29_OP_DUPLICATE,
                         outcome);
  report->next_attempt_at = gh_nip29_op_get_next_attempt_at(op);
  return report;
}

static const GhSendUiDelegate group_delegate = {
  .handles = delegate_handles,
  .reason = delegate_reason,
  .send = delegate_send,
  .retry = delegate_retry,
  .report = delegate_report,
};

/* ---- older history ----------------------------------------------------------------------- */

static gboolean
load_older(GhConversation *conversation, GError **error, gpointer data)
{
  GroupUi *ui = data;
  if (gh_conversation_get_backend(conversation) == GH_CONVERSATION_BACKEND_NIP29) {
    GhNip29Service *service = current(ui);
    if (!service) {
      g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
                          "No message storage is open");
      return FALSE;
    }
    return gh_nip29_service_load_older(service, conversation, GH_CONVERSATION_WINDOW_PAGE, NULL,
                                       error);
  }
  if (!ui->load_older) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                        "Older messages aren't stored");
    return FALSE;
  }
  return ui->load_older(conversation, error, ui->load_older_data);
}

static gboolean
load_newer(GhConversation *conversation, GError **error, gpointer data)
{
  GroupUi *ui = data;
  if (gh_conversation_get_backend(conversation) == GH_CONVERSATION_BACKEND_NIP29) {
    GhNip29Service *service = current(ui);
    if (!service) {
      g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
                          "No message storage is open");
      return FALSE;
    }
    return gh_nip29_service_load_newer(service, conversation, GH_CONVERSATION_WINDOW_PAGE,
                                       NULL, error);
  }
  return ui->load_newer && ui->load_newer(conversation, error, ui->load_older_data);
}

static gboolean
reset_latest(GhConversation *conversation, GError **error, gpointer data)
{
  GroupUi *ui = data;
  if (gh_conversation_get_backend(conversation) == GH_CONVERSATION_BACKEND_NIP29) {
    GhNip29Service *service = current(ui);
    if (!service) {
      g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
                          "No message storage is open");
      return FALSE;
    }
    return gh_nip29_service_reset_latest(service, conversation, error);
  }
  return ui->reset_latest && ui->reset_latest(conversation, error, ui->load_older_data);
}

/* ---- the New Group and Join Group panels ------------------------------------------------- */

static void
open_room(GhWindow *window, GhNip29Room *room)
{
  GroupUi *ui = ui_of(window);
  GhConversation *conversation = ui ? gh_conversation_store_lookup(
                                        ui->model, gh_nip29_room_get_room_id(room))
                                    : NULL;
  if (!conversation || !gh_window_open_item(window, conversation))
    adw_toast_overlay_add_toast(gh_window_get_toasts(window),
                                adw_toast_new(_("The group is listed once the relay has "
                                                "answered")));
}

/* A flow finished (Open Group): the sidebar returns to the list, focus to
 * the group opened. */
static void
finish_flow(GhWindow *window)
{
  gh_window_close_panels(window);
  GhContentPage *content = gh_window_get_content(window);
  if (gh_content_page_get_conversation_shown(content))
    gh_content_page_focus_conversation(content);
}

static void
on_joined_open(GhWindow *window, GhNip29Room *room)
{
  open_room(window, room);
  finish_flow(window);
}

static void
push_join_page(GroupUi *ui, GhNip29Service *service, const gchar *address)
{
  GhGroupJoinPage *page = gh_group_join_page_new(service);
  if (address)
    gh_group_join_page_set_address(page, address);
  g_signal_connect_object(page, "open-group", G_CALLBACK(on_joined_open), ui->window,
                          G_CONNECT_SWAPPED);
  gh_window_push_flow(ui->window, ADW_NAVIGATION_PAGE(page));
}

static void
on_join(GSimpleAction *action, GVariant *parameter, gpointer data)
{
  GroupUi *ui = data;
  (void)action;
  (void)parameter;
  GhNip29Service *service = current(ui);
  if (service)
    push_join_page(ui, service, NULL);
}

static gboolean
on_open_nostr_link(GhConversationView *view, const gchar *uri, GhWindow *window)
{
  (void)view;
  GroupUi *ui = ui_of(window);
  GhNip29Service *service = ui ? current(ui) : NULL;
  g_autofree gchar *relay = NULL;
  g_autofree gchar *group = NULL;
  if (!service || !gh_group_parse_reference(uri, &relay, &group, NULL, NULL))
    return FALSE;
  push_join_page(ui, service, uri);
  return TRUE;
}

static void
on_new(GSimpleAction *action, GVariant *parameter, gpointer data)
{
  GroupUi *ui = data;
  (void)action;
  (void)parameter;
  GhNip29Service *service = current(ui);
  if (!service)
    return;
  GhNewGroupPage *page = gh_new_group_page_new(service);
  g_signal_connect_object(page, "open-group", G_CALLBACK(open_room), ui->window,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(page, "finished", G_CALLBACK(finish_flow), ui->window,
                          G_CONNECT_SWAPPED);
  if (ui->extend_new)
    ui->extend_new(ui->window, page, ui->extend_new_data);
  gh_window_push_flow(ui->window, ADW_NAVIGATION_PAGE(page));
}

gboolean
gh_group_ui_show_info(GhWindow *window, GhConversation *conversation, gpointer user_data)
{
  (void)user_data;
  g_return_val_if_fail(GH_IS_WINDOW(window), FALSE);
  g_return_val_if_fail(GH_IS_CONVERSATION(conversation), FALSE);
  GroupUi *ui = ui_of(window);
  GhNip29Service *service = ui ? current(ui) : NULL;
  g_autoptr(GhNip29Room) room = service ? gh_nip29_service_lookup_room(
                                            service, gh_conversation_get_room_id(conversation))
                                        : NULL;
  if (!room)
    return FALSE;
  GhGroupInfoConfig config = {
    .service = service,
    .display_name = ui->display_name,
    .names_data = ui->names_data,
    .pictures = gh_conversation_list_get_picture_cache(window),
  };
  GhGroupInfoDialog *dialog = gh_group_info_dialog_new(room, &config);
  adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(window));
  return TRUE;
}

void
gh_group_ui_set_new_group_extension(GhWindow *window, GhGroupUiNewGroupFunc func,
                                    gpointer user_data)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  GroupUi *ui = ui_of(window);
  g_return_if_fail(ui != NULL);
  ui->extend_new = func;
  ui->extend_new_data = func ? user_data : NULL;
}

/* ---- attach -------------------------------------------------------------------------------- */

static void
group_ui_free(gpointer data)
{
  GroupUi *ui = data;
  if (ui->watched)
    g_object_weak_unref(G_OBJECT(ui->watched), on_watched_gone, ui);
  if (ui->watched_list) {
    g_signal_handlers_disconnect_by_func(ui->watched_list, on_list_changed, ui->window);
    g_object_weak_unref(G_OBJECT(ui->watched_list), on_list_gone, ui);
  }
  if (ui->restore_dialog) {
    g_signal_handlers_disconnect_by_func(ui->restore_dialog, on_restore_response, ui);
    g_object_remove_weak_pointer(G_OBJECT(ui->restore_dialog), (gpointer *)&ui->restore_dialog);
  }
  g_clear_object(&ui->join_action);
  g_clear_object(&ui->new_action);
  g_clear_object(&ui->model);
  g_free(ui);
}

void
gh_group_ui_attach(GhWindow *window, const GhGroupUiConfig *config)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  g_return_if_fail(config != NULL && config->service != NULL);
  g_return_if_fail(GH_IS_CONVERSATION_STORE(config->conversations));
  g_return_if_fail(ui_of(window) == NULL);
  GroupUi *ui = g_new0(GroupUi, 1);
  ui->window = window;
  ui->model = g_object_ref(config->conversations);
  ui->service_func = config->service;
  ui->service_data = config->service_data;
  ui->list_func = config->group_list;
  ui->display_name = config->display_name;
  ui->names_data = config->names_data;
  ui->load_older = config->load_older;
  ui->load_newer = config->load_newer;
  ui->reset_latest = config->reset_latest;
  ui->load_older_data = config->load_older_data;
  g_object_set_data_full(G_OBJECT(window), GROUP_UI_DATA, ui, group_ui_free);

  ui->join_action = g_simple_action_new("join-group", NULL);
  g_signal_connect(ui->join_action, "activate", G_CALLBACK(on_join), ui);
  g_action_map_add_action(G_ACTION_MAP(window), G_ACTION(ui->join_action));
  ui->new_action = g_simple_action_new("new-group", NULL);
  g_signal_connect(ui->new_action, "activate", G_CALLBACK(on_new), ui);
  g_action_map_add_action(G_ACTION_MAP(window), G_ACTION(ui->new_action));

  if (config->state_source)
    g_signal_connect_object(config->state_source, "changed", G_CALLBACK(on_state_changed),
                            window, G_CONNECT_SWAPPED);
  gh_conversation_list_set_history_source(window, load_older, ui, NULL);
  gh_conversation_list_set_window_source(window, load_newer, reset_latest, ui, NULL);
  gh_send_ui_set_delegate(window, &group_delegate, ui);
  GhContentPage *content = gh_window_get_content(window);
  GtkWidget *view = content ? gh_content_page_get_view(content) : NULL;
  if (GH_IS_CONVERSATION_VIEW(view)) {
    g_signal_connect_object(view, "notify::conversation", G_CALLBACK(sync_mention_members),
                            window, G_CONNECT_SWAPPED);
    g_signal_connect_object(view, "notify::conversation", G_CALLBACK(sync_group_banner),
                            window, G_CONNECT_SWAPPED);
    g_signal_connect_object(view, "can-remove-group-message", G_CALLBACK(can_remove_group_message),
                            window, 0);
    g_signal_connect_object(view, "remove-group-message", G_CALLBACK(on_remove_group_message),
                            window, 0);
    g_signal_connect_object(view, "group-retry", G_CALLBACK(on_group_retry), window, 0);
    g_signal_connect_object(view, "open-nostr-link", G_CALLBACK(on_open_nostr_link), window, 0);
  }
  sync_service(ui);
}
