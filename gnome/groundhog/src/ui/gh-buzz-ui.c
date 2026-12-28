#include "gh-dialog-close.h"
#include "gh-buzz-ui.h"
#include "gh-buzz-presence-ui.h"
#include "gh-buzz-dm-ui.h"
#include "gh-buzz-admin-ui.h"
#include "gh-buzz-admin.h"
#include "gh-buzz-thread-ui.h"
#include "gh-buzz-forum-ui.h"
#include "gh-buzz-edit-ui.h"
#include "gh-buzz-media-ui.h"
#include "gh-buzz-read-state-ui.h"
#include "gh-store-buzz.h"
#include "gh-buzz-search-ui.h"

#include "gh-conversation-list.h"
#include "gh-timeline-row.h"
#include "gh-link-policy.h"
#include "gh-recipient.h"

#include <glib/gi18n.h>

#define UI_RESOURCE "/org/nostr/Groundhog/ui/gh-buzz-"
#define UI_DATA "gh-buzz-ui"
#define PAGE_DATA "gh-buzz-page"
#define WIDGET(b, id) GTK_WIDGET(gtk_builder_get_object((b), (id)))

typedef struct {
  GhBuzzService *service;
  GhConversationStore *conversations;
  gchar *account;
  GWeakRef dialog, edit_dialog;
  GhNip29Room *room;
  GhBuzzWorkspace *room_workspace, *ephemeral;
  GCancellable *media_scope;
  gboolean read_focused;
  GtkWidget *forum; /* owned by the content page */
} Ui;

typedef struct {
  GhBuzzWorkspace *workspace;
  GWeakRef window;
  gboolean browser;
  GtkListView *list;
  GtkWidget *new_channel;
  GtkFilter *filter;
  GtkStack *stack;
  AdwStatusPage *empty;
  AdwBanner *status, *activity;
  GSimpleActionGroup *actions;
  GCancellable *read;
  GhNip29Op *join;
  gulong join_handler;
  gchar *invite;
  const gchar *notice;
} Page;

typedef struct {
  GWeakRef owner;
  GCancellable *cancel;
} Request;

static Request *
request_new(GObject *owner, GCancellable *cancel)
{
  Request *r = g_new0(Request, 1);
  g_weak_ref_init(&r->owner, owner);
  r->cancel = g_object_ref(cancel);
  return r;
}

static void
request_free(Request *r)
{
  g_weak_ref_clear(&r->owner);
  g_object_unref(r->cancel);
  g_free(r);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Request, request_free)

static Ui *ui_of(GhWindow *window) { return g_object_get_data(G_OBJECT(window), UI_DATA); }
static Page *page_of(AdwNavigationPage *page) { return g_object_get_data(G_OBJECT(page), PAGE_DATA); }

static void
stop_read(Page *p)
{
  if (p->read) {
    g_cancellable_cancel(p->read);
    g_clear_object(&p->read);
  }
}

static void
page_free(gpointer data)
{
  Page *p = data;
  stop_read(p);
  g_clear_signal_handler(&p->join_handler, p->join);
  g_clear_object(&p->join);
  g_clear_object(&p->filter);
  g_clear_object(&p->actions);
  g_clear_object(&p->workspace);
  g_weak_ref_clear(&p->window);
  g_free(p->invite);
  g_free(p);
}

static void
ui_free(gpointer data)
{
  Ui *ui = data;
  g_weak_ref_clear(&ui->dialog);
  g_weak_ref_clear(&ui->edit_dialog);
  if (ui->media_scope)
    g_cancellable_cancel(ui->media_scope);
  g_clear_object(&ui->media_scope);
  if (ui->ephemeral)
    gh_buzz_workspace_select_ephemeral(ui->ephemeral, FALSE, FALSE, NULL, FALSE);
  g_clear_object(&ui->ephemeral);
  g_clear_object(&ui->room_workspace);
  g_clear_object(&ui->room);
  g_object_unref(ui->conversations);
  g_object_unref(ui->service);
  g_free(ui->account);
  g_free(ui);
}

static GhBuzzWorkspace *
room_workspace(GhBuzzService *service, GhConversation *conversation)
{
  g_autofree gchar *url = NULL;
  if (gh_conversation_get_backend(conversation) != GH_CONVERSATION_BACKEND_NIP29 ||
      !gh_message_nip29_room_split(gh_conversation_get_room_id(conversation), &url, NULL))
    return NULL;
  return gh_buzz_service_lookup_workspace(service, url);
}

gboolean
gh_buzz_ui_is_workspace_room(GhWindow *window, GhConversation *conversation)
{
  Ui *ui = ui_of(window);
  g_autoptr(GhBuzzWorkspace) workspace = ui ? room_workspace(ui->service, conversation) : NULL;
  return workspace != NULL;
}

static void present_dialog(GhWindow *window, AdwDialog *dialog);

static void
channel_info_response(AdwAlertDialog *dialog, const gchar *response, GhWindow *window)
{
  if (g_str_equal(response, "settings"))
    gh_buzz_admin_ui_settings(window,
      g_object_get_data(G_OBJECT(dialog), "workspace"),
      g_object_get_data(G_OBJECT(dialog), "room"));
}

gboolean
gh_buzz_ui_show_channel_info(GhWindow *window, GhConversation *conversation)
{
  Ui *ui = ui_of(window);
  if (!ui || !ui->room || !gh_nip29_room_get_buzz_access(ui->room) ||
      g_strcmp0(gh_conversation_get_room_id(conversation), gh_nip29_room_get_room_id(ui->room)))
    return FALSE;
  if (gh_nip29_room_get_buzz_dm(ui->room)) {
    g_autoptr(GhBuzzChannelItem) item = gh_buzz_workspace_dup_dm(ui->room_workspace,
      gh_nip29_room_get_group_id(ui->room));
    if (item)
      gh_buzz_dm_info(window, ui->room_workspace, item, gh_conversation_get_title(conversation));
    return item != NULL;
  }
  g_autofree gchar *body = g_strdup_printf(_("Not end-to-end encrypted. This workspace’s relay can read these messages.\n\n%s"),
                                           gh_buzz_workspace_get_relay_url(ui->room_workspace));
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(gh_conversation_get_title(conversation), body));
  adw_alert_dialog_add_response(dialog, "close", _("_Close"));
  adw_alert_dialog_set_close_response(dialog, "close");
  if (gh_buzz_admin_ui_has_settings(ui->room_workspace, ui->room)) {
    adw_alert_dialog_add_response(dialog, "settings", _("_Channel Settings"));
    g_object_set_data_full(G_OBJECT(dialog), "workspace", g_object_ref(ui->room_workspace), g_object_unref);
    g_object_set_data_full(G_OBJECT(dialog), "room", g_object_ref(ui->room), g_object_unref);
    g_signal_connect_object(dialog, "response", G_CALLBACK(channel_info_response), window, 0);
  }
  present_dialog(window, ADW_DIALOG(dialog));
  return TRUE;
}

static gboolean
flat_conversation(gpointer item, gpointer data)
{
  g_autoptr(GhBuzzWorkspace) workspace = room_workspace(data, item);
  return workspace == NULL;
}

static void
invalidate_flat_filter(GtkFilter *filter)
{
  gtk_filter_changed(filter, GTK_FILTER_CHANGE_DIFFERENT);
}

static void
close_edit_dialog(Ui *ui)
{
  g_autoptr(AdwDialog) edit = ui ? g_weak_ref_get(&ui->edit_dialog) : NULL;
  if (edit) {
    g_weak_ref_set(&ui->edit_dialog, NULL);
    gh_buzz_edit_ui_cancel(edit);
    gh_dialog_force_close(edit);
  }
}

static void
close_dialog(GhWindow *window)
{
  Ui *ui = ui_of(window);
  close_edit_dialog(ui);
  g_autoptr(AdwDialog) dialog = ui ? g_weak_ref_get(&ui->dialog) : NULL;
  if (dialog) {
    g_weak_ref_set(&ui->dialog, NULL);
    gh_buzz_thread_ui_cancel(dialog);
    gh_buzz_search_ui_cancel(dialog);
    gh_dialog_force_close(dialog);
  }
}

static void
present_dialog(GhWindow *window, AdwDialog *dialog)
{
  close_dialog(window);
  g_weak_ref_set(&ui_of(window)->dialog, dialog);
  adw_dialog_present(dialog, GTK_WIDGET(window));
}

void
gh_buzz_ui_present_dialog(GhWindow *window, AdwDialog *dialog)
{
  present_dialog(window, dialog);
}

static void
toast(GhWindow *window, const gchar *text)
{
  adw_toast_overlay_add_toast(gh_window_get_toasts(window), adw_toast_new(text));
}

static gboolean
is_dm(GhBuzzChannelItem *item)
{
  return g_strcmp0(gh_buzz_channel_item_get_metadata(item)->type, "dm") == 0;
}

static gboolean
can_join(GhBuzzChannelItem *item)
{
  const GhBuzzChannel *m = gh_buzz_channel_item_get_metadata(item);
  return !is_dm(item) && m->is_public && !m->is_private && !m->admin_adds && !m->closed && !m->archived;
}

static void
set_banner(AdwBanner *banner, const gchar *text, const gchar *label, const gchar *action)
{
  adw_banner_set_title(banner, text ? text : "");
  adw_banner_set_button_label(banner, label);
  gtk_actionable_set_action_name(GTK_ACTIONABLE(banner), action);
  adw_banner_set_revealed(banner, text != NULL);
}

static gboolean
ready(Page *p)
{
  return gh_buzz_workspace_get_state(p->workspace) == GH_BUZZ_READY;
}

static void
sync_typing(GhWindow *window)
{
  Ui *ui = ui_of(window);
  guint n = ui && ui->ephemeral && ui->room && ui->room_workspace == ui->ephemeral
    ? gh_buzz_workspace_typing_count(ui->ephemeral, NULL) : 0;
  g_autofree gchar *text = n == 1 ? g_strdup(_("Someone is typing…")) :
    n > 1 ? g_strdup_printf(ngettext("%u person is typing…", "%u people are typing…", n), n) : NULL;
  gh_content_page_set_workspace_typing(gh_window_get_content(window), text);
}

static GtkScrolledWindow *
channel_scroller(GhWindow *window)
{
  GhConversationView *view = GH_CONVERSATION_VIEW(gh_content_page_get_view(gh_window_get_content(window)));
  GtkWidget *list = GTK_WIDGET(gh_conversation_view_get_message_list(view));
  return GTK_SCROLLED_WINDOW(gtk_widget_get_ancestor(list, GTK_TYPE_SCROLLED_WINDOW));
}

static gboolean
channel_anchor_displayed(GhWindow *window, GhMessage *anchor)
{
  GhConversationView *view = GH_CONVERSATION_VIEW(gh_content_page_get_view(gh_window_get_content(window)));
  GtkWidget *list = GTK_WIDGET(gh_conversation_view_get_message_list(view));
  GtkWidget *viewport = GTK_WIDGET(channel_scroller(window));
  for (GtkWidget *item = gtk_widget_get_first_child(list); viewport && item;
       item = gtk_widget_get_next_sibling(item)) {
    GtkWidget *child = gtk_widget_get_first_child(item);
    GhMessageRow *row = GH_IS_TIMELINE_ROW(child)
      ? gh_timeline_row_get_message_row(GH_TIMELINE_ROW(child)) : NULL;
    if (row && gh_message_row_get_message(row) == anchor &&
        gh_buzz_read_state_ui_is_displayed(GTK_WIDGET(row), viewport))
      return TRUE;
  }
  return FALSE;
}

static void
sync_channel_read(GhWindow *window)
{
  Ui *ui = ui_of(window);
  if (!ui || !ui->room || ui->room_workspace != ui->ephemeral ||
      !gtk_window_is_active(GTK_WINDOW(window)) || !gh_window_get_content_visible(window) ||
      !gh_content_page_get_conversation_shown(gh_window_get_content(window)))
    return;
  g_autoptr(AdwDialog) dialog = g_weak_ref_get(&ui->dialog);
  if (dialog && gtk_widget_get_mapped(GTK_WIDGET(dialog)))
    return;
  GhConversation *conversation = gh_sidebar_page_get_selected(gh_window_get_sidebar(window));
  if (!conversation || gh_conversation_get_has_newer(conversation) ||
      g_strcmp0(gh_conversation_get_room_id(conversation), gh_nip29_room_get_room_id(ui->room)))
    return;
  const gchar *channel = gh_nip29_room_get_group_id(ui->room);
  g_autoptr(GPtrArray) rows = gh_buzz_workspace_read_rows(ui->room_workspace, channel);
  const GhStoreBuzzReadRow *row = rows && rows->len ? g_ptr_array_index(rows, 0) : NULL;
  if (!row || *row->root_id || !row->latest_id)
    return;
  GhMessage *anchor = gh_conversation_lookup_message(conversation, row->latest_id);
  if (anchor && gh_message_is_signed(anchor) && !gh_message_get_buzz_root(anchor) &&
      (ui->forum ? gh_buzz_forum_ui_anchor_displayed(ui->forum, row->latest_id)
                 : channel_anchor_displayed(window, anchor)))
    gh_buzz_workspace_mark_through(ui->room_workspace, channel, NULL, row->latest_id);
}

static void
channel_read_after_paint(GdkFrameClock *clock, GhWindow *window)
{
  g_signal_handlers_disconnect_by_func(clock, channel_read_after_paint, window);
  if (gtk_widget_get_mapped(GTK_WIDGET(window)))
    sync_channel_read(window);
}

static void
queue_channel_read(GhWindow *window)
{
  GdkFrameClock *clock = gtk_widget_get_frame_clock(GTK_WIDGET(window));
  if (!clock || !gtk_widget_get_mapped(GTK_WIDGET(window)))
    return;
  /* Scroll/state signals can precede the list row's allocation. Check its
   * bounds once the frame containing that update has been laid out. */
  if (!g_signal_handler_find(clock, G_SIGNAL_MATCH_FUNC | G_SIGNAL_MATCH_DATA,
                             0, 0, NULL, channel_read_after_paint, window))
    g_signal_connect_object(clock, "after-paint", G_CALLBACK(channel_read_after_paint), window, 0);
  gdk_frame_clock_request_phase(clock, GDK_FRAME_CLOCK_PHASE_PAINT);
}

static void
sync_ephemeral_ui(GhWindow *window)
{
  Ui *ui = ui_of(window);
  if (!ui)
    return;
  GhSidebarPage *sidebar = gh_window_get_sidebar(window);
  AdwNavigationPage *visible = adw_navigation_view_get_visible_page(
    gh_sidebar_page_get_navigation(sidebar));
  Page *page = visible ? page_of(visible) : NULL;
  GhBuzzWorkspace *workspace = page ? page->workspace : gh_buzz_presence_ui_page_workspace(visible);
  if (!workspace)
    workspace = gh_buzz_admin_ui_invite_workspace(visible);
  GhContentPage *content = gh_window_get_content(window);
  gboolean channel = ui->room && ui->room_workspace == workspace &&
    gh_nip29_room_get_buzz_access(ui->room) && gh_content_page_get_conversation_shown(content);
  if (!gtk_widget_get_mapped(GTK_WIDGET(window)))
    workspace = NULL;
  if (ui->ephemeral != workspace) {
    if (ui->ephemeral) {
      g_signal_handlers_disconnect_by_func(ui->ephemeral, sync_typing, window);
      g_signal_handlers_disconnect_by_func(ui->ephemeral, queue_channel_read, window);
      gh_buzz_workspace_select_ephemeral(ui->ephemeral, FALSE, FALSE, NULL, FALSE);
    }
    ui->read_focused = FALSE;
    g_set_object(&ui->ephemeral, workspace);
    if (workspace) {
      g_signal_connect_object(workspace, "ephemeral-changed", G_CALLBACK(sync_typing),
                              window, G_CONNECT_SWAPPED);
      g_signal_connect_object(workspace, "read-state-changed", G_CALLBACK(queue_channel_read),
                              window, G_CONNECT_SWAPPED);
    }
  }
  if (workspace)
    gh_buzz_workspace_select_ephemeral(workspace, TRUE, gtk_window_is_active(GTK_WINDOW(window)),
      channel ? gh_nip29_room_get_group_id(ui->room) : NULL,
      channel && !gh_nip29_room_get_buzz_read_only(ui->room));
  gboolean focused = workspace && gtk_window_is_active(GTK_WINDOW(window));
  if (focused && !ui->read_focused)
    gh_buzz_workspace_refresh_read_state(workspace);
  ui->read_focused = focused;
  queue_channel_read(window);
  sync_typing(window);
}

static void
composer_activity(GhWindow *window)
{
  Ui *ui = ui_of(window);
  if (ui && ui->room && ui->ephemeral && ui->room_workspace == ui->ephemeral &&
      gh_nip29_room_get_buzz_access(ui->room) && !gh_nip29_room_get_buzz_read_only(ui->room))
    gh_buzz_workspace_user_activity(ui->ephemeral);
}

static void
set_edit_available(GhWindow *window, gboolean available)
{
  GAction *action = g_action_map_lookup_action(G_ACTION_MAP(window), "buzz-edit");
  if (action)
    g_simple_action_set_enabled(G_SIMPLE_ACTION(action), available);
}

static void
sync_room(GhWindow *window)
{
  Ui *ui = ui_of(window);
  if (!ui || !ui->room)
    return;
  GhSidebarPage *sidebar = gh_window_get_sidebar(window);
  GhConversation *selected = gh_sidebar_page_get_selected(sidebar);
  if (!selected || g_strcmp0(gh_conversation_get_room_id(selected),
                              gh_nip29_room_get_room_id(ui->room)) != 0)
    return;
  /* Never leave a cached channel on screen after the access fence closes. */
  if (!gh_nip29_room_get_buzz_access(ui->room) ||
      gh_buzz_workspace_get_state(ui->room_workspace) != GH_BUZZ_READY ||
      gh_conversation_store_lookup(ui->conversations, gh_nip29_room_get_room_id(ui->room)) != selected) {
    gh_sidebar_page_set_panel_selection(sidebar, NULL);
    return;
  }
  gboolean read_only = gh_nip29_room_get_buzz_read_only(ui->room);
  set_edit_available(window, !read_only);
  gh_conversation_view_set_read_only(GH_CONVERSATION_VIEW(gh_content_page_get_view(
    gh_window_get_content(window))), read_only);
  gh_composer_set_workspace_attach(gh_content_page_get_composer(gh_window_get_content(window)),
                                    !gh_nip29_room_get_buzz_read_only(ui->room) &&
                                    !gh_nip29_room_get_buzz_forum(ui->room));
  gh_content_page_set_buzz_search_available(gh_window_get_content(window),
    gh_buzz_workspace_can_search(ui->room_workspace, ui->room));
  gh_content_page_set_workspace_dm_privacy(gh_window_get_content(window),
    gh_nip29_room_get_buzz_dm(ui->room) ? gh_buzz_dm_disclosure() : NULL);
  set_banner(gh_content_page_get_workspace_banner(gh_window_get_content(window)),
             gh_nip29_room_get_buzz_read_only(ui->room) ? _("This channel is read-only") : NULL,
             NULL, NULL);
  sync_ephemeral_ui(window);
}

static void
open_thread(GSimpleAction *action, GVariant *target, gpointer data)
{
  (void)action;
  GhWindow *window = data;
  Ui *ui = ui_of(window);
  const gchar *room_id, *root;
  g_variant_get(target, "(&s&s)", &room_id, &root);
  GhConversation *selected = gh_sidebar_page_get_selected(gh_window_get_sidebar(window));
  if (!ui || !ui->room || !selected || !gh_nip29_room_get_buzz_access(ui->room) ||
      g_strcmp0(room_id, gh_nip29_room_get_room_id(ui->room)) ||
      g_strcmp0(room_id, gh_conversation_get_room_id(selected)))
    return;
  AdwDialog *dialog = gh_buzz_thread_ui_new(ui->room, selected, root, ui->room_workspace,
                                            GTK_WINDOW(window));
  g_object_set_data(G_OBJECT(dialog), "gh-workspace-thread-dialog", GINT_TO_POINTER(1));
  present_dialog(window, dialog);
}

static void
edit_message_loaded(GObject *source, GAsyncResult *result, gpointer data)
{
  GWeakRef *request = data;
  g_autoptr(GhWindow) window = g_weak_ref_get(request);
  g_weak_ref_clear(request);
  g_free(request);
  GhNip29Room *room = GH_NIP29_ROOM(source);
  g_autoptr(GPtrArray) rows = gh_nip29_room_read_stored_thread_finish(room, result, NULL, NULL);
  if (!window || g_object_get_data(G_OBJECT(window), "gh-buzz-edit-read") !=
                 g_task_get_cancellable(G_TASK(result)))
    return;
  g_object_set_data(G_OBJECT(window), "gh-buzz-edit-read", NULL);
  if (!rows || !rows->len)
    return;
  Ui *ui = ui_of(window);
  GhConversation *selected = gh_sidebar_page_get_selected(gh_window_get_sidebar(window));
  if (!ui || ui->room != room || !ui->room_workspace || !selected ||
      !gh_nip29_room_get_buzz_access(room) || gh_nip29_room_get_buzz_read_only(room) ||
      g_strcmp0(gh_nip29_room_get_room_id(room), gh_conversation_get_room_id(selected)))
    return;
  GhMessage *message = g_ptr_array_index(rows, 0);
  if (!gh_message_can_buzz_edit(message))
    return;
  close_edit_dialog(ui);
  AdwDialog *dialog = gh_buzz_edit_ui_new(ui->room_workspace, room, message);
  g_weak_ref_set(&ui->edit_dialog, dialog);
  adw_dialog_present(dialog, GTK_WIDGET(window));
}

static void
open_edit(GSimpleAction *action, GVariant *target, gpointer data)
{
  (void)action;
  GhWindow *window = data;
  Ui *ui = ui_of(window);
  const gchar *room_id, *id;
  g_variant_get(target, "(&s&s)", &room_id, &id);
  GhConversation *selected = gh_sidebar_page_get_selected(gh_window_get_sidebar(window));
  if (!ui || !ui->room || !ui->room_workspace || !selected ||
      !gh_nip29_room_get_buzz_access(ui->room) || gh_nip29_room_get_buzz_read_only(ui->room) ||
      g_strcmp0(room_id, gh_nip29_room_get_room_id(ui->room)) ||
      g_strcmp0(room_id, gh_conversation_get_room_id(selected)))
    return;
  GWeakRef *request = g_new0(GWeakRef, 1);
  g_weak_ref_init(request, window);
  GCancellable *previous = g_object_get_data(G_OBJECT(window), "gh-buzz-edit-read");
  if (previous)
    g_cancellable_cancel(previous);
  GCancellable *cancel = g_cancellable_new();
  g_object_set_data_full(G_OBJECT(window), "gh-buzz-edit-read", cancel, g_object_unref);
  gh_nip29_room_read_stored_thread_async(ui->room, id, TRUE, cancel, edit_message_loaded, request);
}

static void
open_search(GSimpleAction *action, GVariant *target, gpointer data)
{
  (void)action;
  (void)target;
  GhWindow *window = data;
  Ui *ui = ui_of(window);
  GtkWidget *view = gh_content_page_get_view(gh_window_get_content(window));
  if (!ui || !ui->room || !GH_IS_CONVERSATION_VIEW(view) ||
      !gh_buzz_workspace_can_search(ui->room_workspace, ui->room))
    return;
  GhConversation *conversation = gh_conversation_view_get_conversation(GH_CONVERSATION_VIEW(view));
  if (!conversation || g_strcmp0(gh_conversation_get_room_id(conversation), gh_nip29_room_get_room_id(ui->room)))
    return;
  AdwDialog *dialog = gh_buzz_search_ui_new(window, ui->room_workspace, ui->room, GH_CONVERSATION_VIEW(view));
  g_object_set_data(G_OBJECT(dialog), "gh-workspace-search-dialog", GINT_TO_POINTER(1));
  present_dialog(window, dialog);
}

static void
pick_workspace_attachment(GhComposer *composer, GFile *dropped, GhWindow *window)
{
  Ui *ui = ui_of(window);
  if (ui && ui->room && !gh_nip29_room_get_buzz_forum(ui->room))
    gh_buzz_media_ui_attach(GTK_WIDGET(composer), dropped, ui->room_workspace, ui->room,
                            NULL, NULL, FALSE, ui->media_scope);
}

static void
save_workspace_attachment(GSimpleAction *action, GVariant *parameter, gpointer data)
{
  (void)action;
  GhWindow *window = data;
  Ui *ui = ui_of(window);
  const gchar *room, *id;
  guint index;
  g_variant_get(parameter, "(&s&su)", &room, &id, &index);
  if (ui && ui->room && !g_strcmp0(room, gh_nip29_room_get_room_id(ui->room)))
    gh_buzz_media_ui_save(GTK_WIDGET(window), ui->room_workspace, ui->room, id, index, ui->media_scope);
}

static void
clear_room(GhWindow *window)
{
  Ui *ui = ui_of(window);
  if (ui->media_scope)
    g_cancellable_cancel(ui->media_scope);
  g_clear_object(&ui->media_scope);
  gh_composer_set_workspace_attach(gh_content_page_get_composer(gh_window_get_content(window)), FALSE);
  if (ui->room) {
    if (ui->forum) {
      GtkAdjustment *scroll = gh_buzz_forum_ui_get_adjustment(ui->forum);
      g_signal_handlers_disconnect_by_func(scroll, queue_channel_read, window);
      ui->forum = NULL;
      gh_content_page_set_forum_view(gh_window_get_content(window), NULL);
    }
    close_edit_dialog(ui);
    g_autoptr(AdwDialog) dialog = g_weak_ref_get(&ui->dialog);
    if (dialog && (g_object_get_data(G_OBJECT(dialog), "gh-workspace-thread-dialog") ||
                   g_object_get_data(G_OBJECT(dialog), "gh-workspace-search-dialog")))
      close_dialog(window);
    g_signal_handlers_disconnect_by_func(ui->room, sync_room, window);
    g_signal_handlers_disconnect_by_func(ui->room_workspace, sync_room, window);
    g_clear_object(&ui->room);
    g_clear_object(&ui->room_workspace);
  }
  set_edit_available(window, FALSE);
  gh_conversation_view_set_read_only(GH_CONVERSATION_VIEW(gh_content_page_get_view(
    gh_window_get_content(window))), FALSE);
  gh_content_page_set_buzz_search_available(gh_window_get_content(window), FALSE);
  gh_content_page_set_workspace_dm_privacy(gh_window_get_content(window), NULL);
  set_banner(gh_content_page_get_workspace_banner(gh_window_get_content(window)), NULL, NULL, NULL);
  sync_ephemeral_ui(window);
}

static void
selection_changed(GhWindow *window)
{
  Ui *ui = ui_of(window);
  if (!ui || !ui->room)
    return;
  GhConversation *conversation = gh_sidebar_page_get_selected(gh_window_get_sidebar(window));
  if (!conversation || g_strcmp0(gh_conversation_get_room_id(conversation),
                                  gh_nip29_room_get_room_id(ui->room)) != 0)
    clear_room(window);
}

void
gh_buzz_ui_open_room(GhWindow *window, GhBuzzWorkspace *workspace, GhNip29Room *room)
{
  Ui *ui = ui_of(window);
  if (!ui || gh_buzz_workspace_get_state(workspace) != GH_BUZZ_READY)
    return;
  GhConversation *conversation = gh_conversation_store_lookup(ui->conversations,
                                                               gh_nip29_room_get_room_id(room));
  if (!conversation || !gh_nip29_room_get_buzz_access(room))
    return;
  clear_room(window);
  ui->room = g_object_ref(room);
  ui->room_workspace = g_object_ref(workspace);
  ui->media_scope = g_cancellable_new();
  g_signal_connect_object(room, "notify::buzz-access", G_CALLBACK(sync_room), window, G_CONNECT_SWAPPED);
  g_signal_connect_object(room, "notify::buzz-read-only", G_CALLBACK(sync_room), window, G_CONNECT_SWAPPED);
  g_signal_connect_object(workspace, "notify::state", G_CALLBACK(sync_room), window, G_CONNECT_SWAPPED);
  if (gh_nip29_room_get_buzz_forum(room)) {
    ui->forum = gh_buzz_forum_ui_new(window, workspace, room, conversation);
    GtkAdjustment *scroll = gh_buzz_forum_ui_get_adjustment(ui->forum);
    g_signal_connect_object(scroll, "changed", G_CALLBACK(queue_channel_read), window, G_CONNECT_SWAPPED);
    g_signal_connect_object(scroll, "value-changed", G_CALLBACK(queue_channel_read), window, G_CONNECT_SWAPPED);
    gh_content_page_set_forum_view(gh_window_get_content(window), ui->forum);
    g_object_unref(ui->forum);
  }
  gh_window_open_panel_item(window, G_OBJECT(conversation));
  sync_room(window);
}

static void
row_setup(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
  (void)factory;
  (void)data;
  GtkWidget *label = gtk_label_new(NULL);
  gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
  gtk_label_set_xalign(GTK_LABEL(label), 0);
  gtk_widget_set_margin_start(label, 12);
  gtk_widget_set_margin_end(label, 12);
  gtk_widget_set_margin_top(label, 9);
  gtk_widget_set_margin_bottom(label, 9);
  gtk_list_item_set_child(item, label);
}

static void
workspace_bind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
  (void)factory;
  (void)data;
  GBinding *binding = g_object_bind_property(gtk_list_item_get_item(item), "display-name",
    gtk_list_item_get_child(item), "label", G_BINDING_SYNC_CREATE);
  g_object_set_data_full(G_OBJECT(item), "name-binding", g_object_ref(binding), g_object_unref);
}

static void
row_unbind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
  (void)factory;
  (void)data;
  GBinding *binding = g_object_get_data(G_OBJECT(item), "name-binding");
  if (binding)
    g_binding_unbind(binding);
  g_object_set_data(G_OBJECT(item), "name-binding", NULL);
  gh_buzz_read_state_ui_unbind(item);
}

static void
channel_bind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
  (void)factory;
  Page *p = data;
  GhBuzzChannelItem *channel = gtk_list_item_get_item(item);
  const GhBuzzChannel *meta = gh_buzz_channel_item_get_metadata(channel);
  g_autoptr(GhNip29Room) room = gh_buzz_channel_item_dup_room(channel);
  const gchar *name = meta->name && *meta->name ? meta->name : meta->id;
  if (!p->browser && room) {
    gh_buzz_read_state_ui_bind(item, p->workspace, room, name);
    return;
  }
  g_autofree gchar *text = p->browser ? g_strdup_printf(room ? _("%s · Joined") :
    can_join(channel) ? _("%s · Open to Join") : _("%s · Restricted"), name) : g_strdup(name);
  gtk_label_set_text(GTK_LABEL(gtk_list_item_get_child(item)), text);
}

static void
set_list(GtkListView *view, GListModel *model, GCallback bind, gpointer data)
{
  g_autoptr(GtkListItemFactory) factory = gtk_signal_list_item_factory_new();
  g_signal_connect(factory, "setup", G_CALLBACK(row_setup), NULL);
  g_signal_connect(factory, "bind", bind, data);
  g_signal_connect(factory, "unbind", G_CALLBACK(row_unbind), NULL);
  gtk_list_view_set_factory(view, factory);
  g_autoptr(GtkNoSelection) selection = gtk_no_selection_new(g_object_ref(model));
  gtk_list_view_set_model(view, GTK_SELECTION_MODEL(selection));
}

static void
set_enabled(Page *p, const gchar *name, gboolean enabled)
{
  g_simple_action_set_enabled(G_SIMPLE_ACTION(g_action_map_lookup_action(G_ACTION_MAP(p->actions), name)), enabled);
}

static void
sync_page(AdwNavigationPage *page)
{
  Page *p = page_of(page);
  const gchar *title = gh_buzz_workspace_get_display_name(p->workspace);
  adw_navigation_page_set_title(page, p->browser ? _("Channels") : title);
  const gchar *message = NULL, *label = NULL, *action = NULL;
  GhBuzzWorkspaceState state = gh_buzz_workspace_get_state(p->workspace);
  switch (state) {
  case GH_BUZZ_PROBING:
  case GH_BUZZ_CONNECTING: message = _("Checking workspace access…"); break;
  case GH_BUZZ_CLAIMING: message = _("Claiming invite…"); break;
  case GH_BUZZ_INVITE_REQUIRED:
    message = _("An invite is required to join this workspace");
    label = _("Use Invite…"); action = "buzz.invite";
    break;
  case GH_BUZZ_OFFLINE: message = _("This workspace is offline"); break;
  case GH_BUZZ_AUTH_REFUSED:
    switch (gh_buzz_workspace_get_sign_in_failure(p->workspace)) {
    case GH_BUZZ_SIGN_IN_SIGNER_DECLINED: message = _("The signer declined workspace sign-in"); break;
    case GH_BUZZ_SIGN_IN_UNCONFIRMED: message = _("The workspace didn’t confirm authenticated access"); break;
    case GH_BUZZ_SIGN_IN_RELAY_REFUSED: message = _("This relay refused this account’s sign-in"); break;
    }
    break;
  case GH_BUZZ_ACCESS_REMOVED: message = _("Access to this workspace was removed"); break;
  case GH_BUZZ_UNSUPPORTED: message = _("This relay is not a supported Buzz workspace"); break;
  case GH_BUZZ_ERROR: message = _("Could not check workspace access"); break;
  case GH_BUZZ_READY: g_clear_pointer(&p->invite, g_free); break;
  }
  if (state == GH_BUZZ_OFFLINE || state == GH_BUZZ_AUTH_REFUSED ||
      state == GH_BUZZ_ACCESS_REMOVED || state == GH_BUZZ_ERROR || state == GH_BUZZ_UNSUPPORTED) {
    label = _("Retry"); action = "buzz.retry";
  }
  set_banner(p->status, message, label, action);
  set_enabled(p, "browse", ready(p));
  gboolean can_create = !p->browser && gh_buzz_admin_can_create(p->workspace);
  set_enabled(p, "new-channel", can_create);
  gtk_widget_set_visible(p->new_channel, can_create);
  set_enabled(p, "refresh", ready(p) && !p->read);
  set_enabled(p, "lookup", ready(p) && !p->read);
  const gboolean incomplete = gh_buzz_workspace_get_discovery_incomplete(p->workspace);
  const gchar *activity = p->notice;
  if (!activity && ready(p) && incomplete)
    activity = _("Channel discovery is incomplete");
  set_banner(p->activity, activity, p->read ? _("Cancel") : NULL,
             p->read ? "buzz.cancel" : NULL);
  guint n = g_list_model_get_n_items(G_LIST_MODEL(gtk_list_view_get_model(p->list)));
  gtk_stack_set_visible_child_name(p->stack, ready(p) && n ? "list" : "empty");
  adw_status_page_set_title(p->empty, !ready(p) ? _("Channels Unavailable") :
    p->read ? _("Checking Channels…") : incomplete || p->notice ? _("Channels Not Confirmed") :
    p->browser ? _("No Channels Found") : _("No Verified Channels"));
  adw_status_page_set_description(p->empty, ready(p) && !p->browser && !incomplete && !p->notice
    ? _("Browse the directory to join a channel.") : NULL);
}

static gboolean
channel_visible(gpointer item, gpointer data)
{
  GhBuzzChannelItem *channel = item;
  if (is_dm(channel))
    return FALSE;
  g_autoptr(GhNip29Room) room = gh_buzz_channel_item_dup_room(channel);
  return GPOINTER_TO_INT(data) ? !gh_buzz_channel_item_get_metadata(channel)->unlisted : room != NULL;
}

static GtkOrdering
channel_order(gconstpointer a, gconstpointer b, gpointer data)
{
  GhConversationStore *store = data;
  g_autoptr(GhNip29Room) x = gh_buzz_channel_item_dup_room((gpointer)a);
  g_autoptr(GhNip29Room) y = gh_buzz_channel_item_dup_room((gpointer)b);
  GhConversation *cx = x ? gh_conversation_store_lookup(store, gh_nip29_room_get_room_id(x)) : NULL;
  GhConversation *cy = y ? gh_conversation_store_lookup(store, gh_nip29_room_get_room_id(y)) : NULL;
  return gtk_ordering_from_cmpfunc((cy && gh_conversation_get_pinned(cy)) -
                                    (cx && gh_conversation_get_pinned(cx)));
}

static void
sort_changed(GtkSorter *sorter)
{
  gtk_sorter_changed(sorter, GTK_SORTER_CHANGE_DIFFERENT);
}

static void
workspace_changed(AdwNavigationPage *page)
{
  Page *p = page_of(page);
  gtk_filter_changed(p->filter, GTK_FILTER_CHANGE_DIFFERENT);
  sync_page(page);
}

static void show_channel(AdwNavigationPage *page, GhBuzzChannelItem *item);
static void show_workspace(GhWindow *window, GhBuzzWorkspace *workspace, gboolean browser,
                           const gchar *invite);

static void
refresh_done(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data;
  g_autoptr(AdwNavigationPage) page = g_weak_ref_get(&request->owner);
  gboolean ok = gh_buzz_workspace_refresh_channels_finish(GH_BUZZ_WORKSPACE(source), result, NULL);
  if (!page || page_of(page)->read != request->cancel)
    return;
  Page *p = page_of(page);
  g_clear_object(&p->read);
  p->notice = ok ? NULL : _("Could not refresh channels");
  sync_page(page);
}

static void
refresh(AdwNavigationPage *page)
{
  Page *p = page_of(page);
  if (p->read || !ready(p))
    return;
  p->read = g_cancellable_new();
  p->notice = _("Refreshing channels…");
  sync_page(page);
  gh_buzz_workspace_refresh_channels_async(p->workspace, p->read, refresh_done,
                                           request_new(G_OBJECT(page), p->read));
}

static void
lookup_done(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data;
  g_autoptr(AdwNavigationPage) page = g_weak_ref_get(&request->owner);
  g_autoptr(GhBuzzChannelItem) item =
    gh_buzz_workspace_lookup_channel_finish(GH_BUZZ_WORKSPACE(source), result, NULL);
  if (!page || page_of(page)->read != request->cancel)
    return;
  Page *p = page_of(page);
  g_clear_object(&p->read);
  p->notice = NULL;
  if (!item || is_dm(item))
    p->notice = _("Could not find that channel");
  sync_page(page);
  if (!p->notice)
    show_channel(page, item);
}

static AdwAlertDialog *
confirm_dialog(const gchar *heading, const gchar *body, const gchar *confirm, gboolean destructive)
{
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(heading, body));
  adw_alert_dialog_add_responses(dialog, "cancel", _("_Cancel"), "confirm", confirm, NULL);
  adw_alert_dialog_set_close_response(dialog, "cancel");
  adw_alert_dialog_set_response_appearance(dialog, "confirm", destructive ?
                                          ADW_RESPONSE_DESTRUCTIVE : ADW_RESPONSE_SUGGESTED);
  return dialog;
}

static void
lookup_response(AdwAlertDialog *dialog, const gchar *response, AdwNavigationPage *page)
{
  Page *p = page_of(page);
  if (g_strcmp0(response, "confirm") || p->read || !ready(p))
    return;
  GtkEditable *entry = GTK_EDITABLE(adw_alert_dialog_get_extra_child(dialog));
  g_autofree gchar *id = g_strstrip(g_strdup(gtk_editable_get_text(entry)));
  if (!g_uuid_string_is_valid(id)) {
    p->notice = _("Enter a valid channel ID");
    sync_page(page);
    return;
  }
  p->read = g_cancellable_new();
  p->notice = _("Looking up channel…");
  sync_page(page);
  gh_buzz_workspace_lookup_channel_async(p->workspace, id, p->read, lookup_done,
                                         request_new(G_OBJECT(page), p->read));
}

static void
show_lookup(GhWindow *window, AdwNavigationPage *page)
{
  AdwAlertDialog *dialog = confirm_dialog(_("Find Channel by ID"),
    _("Enter the channel ID to find a channel that isn’t listed."), _("_Find"), FALSE);
  GtkWidget *entry = gtk_entry_new();
  gtk_entry_set_placeholder_text(GTK_ENTRY(entry), _("Channel ID"));
  gtk_entry_set_max_length(GTK_ENTRY(entry), 36);
  gtk_accessible_update_property(GTK_ACCESSIBLE(entry), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                 _("Channel ID"), -1);
  adw_alert_dialog_set_extra_child(dialog, entry);
  adw_dialog_set_focus(ADW_DIALOG(dialog), entry);
  g_signal_connect_object(dialog, "response", G_CALLBACK(lookup_response), page, 0);
  present_dialog(window, ADW_DIALOG(dialog));
}

static void
join_changed(AdwNavigationPage *page)
{
  Page *p = page_of(page);
  switch (gh_nip29_op_get_result(p->join)) {
  case GH_NIP29_OP_ACCEPTED:
  case GH_NIP29_OP_DUPLICATE:
    p->notice = _("Join acknowledged; checking channel membership…");
    break;
  case GH_NIP29_OP_PENDING_APPROVAL: p->notice = _("The relay is reviewing the join request"); break;
  case GH_NIP29_OP_REJECTED: p->notice = _("The relay refused the join request"); break;
  case GH_NIP29_OP_NOT_SENT:
  case GH_NIP29_OP_CANCELLED: p->notice = _("The join request was not sent"); break;
  default: p->notice = _("Joining channel…"); break;
  }
  sync_page(page);
}

static void
join_enqueued(GObject *source, GAsyncResult *result, gpointer data)
{
  GWeakRef *ref = data;
  g_autoptr(AdwNavigationPage) page = g_weak_ref_get(ref);
  g_weak_ref_clear(ref);
  g_free(ref);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNip29Op) op =
    gh_buzz_workspace_join_channel_finish(GH_BUZZ_WORKSPACE(source), result, &error);
  Page *p = page ? page_of(page) : NULL;
  if (!p || p->workspace != GH_BUZZ_WORKSPACE(source))
    return;
  if (!op) {
    p->notice = _("Could not request to join this channel");
    sync_page(page);
    return;
  }
  g_clear_signal_handler(&p->join_handler, p->join);
  g_set_object(&p->join, op);
  p->join_handler = g_signal_connect_object(op, "notify::result", G_CALLBACK(join_changed),
                                            page, G_CONNECT_SWAPPED);
  join_changed(page);
}

static void
join_response(AdwAlertDialog *dialog, const gchar *response, AdwNavigationPage *page)
{
  Page *p = page_of(page);
  const gchar *id = g_object_get_data(G_OBJECT(dialog), "channel-id");
  if (g_strcmp0(response, "confirm") || !ready(p))
    return;
  GWeakRef *ref = g_new0(GWeakRef, 1);
  g_weak_ref_init(ref, page);
  gh_buzz_workspace_join_channel_async(p->workspace, id, join_enqueued, ref);
}

static void
show_channel(AdwNavigationPage *page, GhBuzzChannelItem *item)
{
  Page *p = page_of(page);
  g_autoptr(GhWindow) window = g_weak_ref_get(&p->window);
  if (!window || !ui_of(window) || !ready(p) || is_dm(item))
    return;
  g_autoptr(GhNip29Room) room = gh_buzz_channel_item_dup_room(item);
  if (room) {
    gh_buzz_ui_open_room(window, p->workspace, room);
    return;
  }
  const GhBuzzChannel *m = gh_buzz_channel_item_get_metadata(item);
  if (!can_join(item)) {
    p->notice = _("This channel isn’t open to new members");
    sync_page(page);
    return;
  }
  if (p->join && !gh_nip29_op_result_is_final(gh_nip29_op_get_result(p->join))) {
    toast(window, _("A channel join is already in progress"));
    return;
  }
  AdwAlertDialog *dialog = confirm_dialog(_("Join Channel?"), m->name && *m->name ? m->name : m->id,
                                         _("_Join"), FALSE);
  g_object_set_data_full(G_OBJECT(dialog), "channel-id", g_strdup(m->id), g_free);
  g_signal_connect_object(dialog, "response", G_CALLBACK(join_response), page, 0);
  present_dialog(window, ADW_DIALOG(dialog));
}

static void
channel_activate(GtkListView *view, guint position, AdwNavigationPage *page)
{
  g_autoptr(GhBuzzChannelItem) item = g_list_model_get_item(G_LIST_MODEL(gtk_list_view_get_model(view)), position);
  if (item)
    show_channel(page, item);
}

static void
channels_changed(AdwNavigationPage *page)
{
  Page *p = page_of(page);
  if (p->join && ready(p)) {
    GListModel *channels = gh_buzz_workspace_get_channels(p->workspace);
    for (guint i = 0; i < g_list_model_get_n_items(channels); i++) {
      g_autoptr(GhBuzzChannelItem) item = g_list_model_get_item(channels, i);
      if (g_strcmp0(gh_buzz_channel_item_get_metadata(item)->id,
                    gh_nip29_op_get_group_id(p->join)) != 0 || is_dm(item))
        continue;
      g_autoptr(GhNip29Room) room = gh_buzz_channel_item_dup_room(item);
      if (room) {
        g_clear_signal_handler(&p->join_handler, p->join);
        g_clear_object(&p->join);
        p->notice = NULL;
        g_autoptr(GhWindow) window = g_weak_ref_get(&p->window);
        if (window && gh_sidebar_page_get_panel(gh_window_get_sidebar(window)) == page)
          gh_buzz_ui_open_room(window, p->workspace, room);
      }
      break;
    }
  }
  sync_page(page);
}

typedef struct {
  GWeakRef page;
  GtkEditable *entry;
  GtkCheckButton *age;
  GtkWidget *claim;
  GtkLabel *claim_label;
  AdwBanner *banner;
  GtkBox *documents;
  GCancellable *cancel;
  GhBuzzPolicy *policy;
  gboolean claiming;
  gboolean closed;
} Invite;

static void
invite_free(gpointer data)
{
  Invite *i = data;
  g_cancellable_cancel(i->cancel);
  g_object_unref(i->cancel);
  g_weak_ref_clear(&i->page);
  gh_buzz_http_policy_free(i->policy);
  g_free(i);
}

static void
invite_closed(AdwDialog *dialog, Invite *i)
{
  (void)dialog;
  i->closed = TRUE;
  g_cancellable_cancel(i->cancel);
  gtk_editable_set_text(i->entry, "");
  if (i->claiming) {
    g_autoptr(AdwNavigationPage) page = g_weak_ref_get(&i->page);
    if (page) {
      page_of(page)->notice = _("The invite use may already have been consumed");
      sync_page(page);
    }
  }
}

static void
invite_update(Invite *i)
{
  gtk_widget_set_sensitive(i->claim, !i->closed && !i->claiming && i->policy &&
    *gtk_editable_get_text(i->entry) &&
    (!i->policy->age_required || gtk_check_button_get_active(i->age)));
}

static gboolean
ignore_policy_link(GtkLabel *label, const gchar *uri, gpointer data)
{
  (void)label;
  (void)uri;
  (void)data;
  /* Reading policy never opens external content. */
  return TRUE;
}

static void
append_policy(Invite *i, const gchar *title, const gchar *markdown)
{
  if (!markdown || !*markdown)
    return;
  GtkWidget *heading = gtk_label_new(title);
  gtk_widget_add_css_class(heading, "heading");
  gtk_label_set_xalign(GTK_LABEL(heading), 0);
  gtk_box_append(i->documents, heading);
  GtkWidget *body = gtk_label_new(markdown);
  g_autoptr(GnMarkdownDocument) doc = gn_markdown_parse(markdown, -1);
  if (doc) {
    g_autofree gchar *markup = gh_link_policy_format_markdown(doc, NULL);
    gtk_label_set_markup(GTK_LABEL(body), markup);
  }
  g_signal_connect(body, "activate-link", G_CALLBACK(ignore_policy_link), NULL);
  gtk_label_set_xalign(GTK_LABEL(body), 0);
  gtk_label_set_wrap(GTK_LABEL(body), TRUE);
  gtk_label_set_wrap_mode(GTK_LABEL(body), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_selectable(GTK_LABEL(body), TRUE);
  gtk_box_append(i->documents, body);
}

static void
policy_done(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data;
  g_autoptr(AdwDialog) dialog = g_weak_ref_get(&request->owner);
  g_autoptr(GhBuzzPolicy) policy = gh_buzz_workspace_policy_finish(GH_BUZZ_WORKSPACE(source), result, NULL);
  if (!dialog || g_cancellable_is_cancelled(request->cancel))
    return;
  Invite *i = g_object_get_data(G_OBJECT(dialog), "invite");
  i->policy = g_steal_pointer(&policy);
  if (!i->policy) {
    set_banner(i->banner, _("This workspace’s policy could not be loaded or accepted here"), NULL, NULL);
    return;
  }
  if (i->policy->version) {
    set_banner(i->banner, _("Review the terms and privacy policy before joining"), NULL, NULL);
    append_policy(i, _("Terms of Service"), i->policy->terms);
    append_policy(i, _("Privacy Policy"), i->policy->privacy);
    gtk_label_set_text_with_mnemonic(i->claim_label, _("_Accept and Claim Invite"));
  } else {
    set_banner(i->banner, NULL, NULL, NULL);
  }
  gtk_widget_set_visible(GTK_WIDGET(i->age), i->policy->age_required);
  invite_update(i);
}

static const gchar *
claim_error(const GError *error)
{
  if (error && error->domain == GH_BUZZ_HTTP_ERROR) {
    switch ((GhBuzzHttpError)error->code) {
    case GH_BUZZ_HTTP_ERROR_REFUSED: return _("The workspace didn’t accept this invite");
    case GH_BUZZ_HTTP_ERROR_RATE_LIMITED: return _("Too many invite requests; try again later");
    case GH_BUZZ_HTTP_ERROR_POLICY_CHANGED: return _("Review the updated workspace policy before trying again");
    case GH_BUZZ_HTTP_ERROR_INVITE_EXPIRED: return _("This invite has expired");
    case GH_BUZZ_HTTP_ERROR_INVITE_EXHAUSTED: return _("This invite has no uses left");
    case GH_BUZZ_HTTP_ERROR_INVITE_RESTRICTED: return _("This invite isn’t available to this account");
    }
  }
  return _("Could not confirm the invite claim");
}

static void
claim_done(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data;
  g_autoptr(AdwDialog) dialog = g_weak_ref_get(&request->owner);
  g_autoptr(GError) error = NULL;
  gboolean ok = gh_buzz_workspace_claim_finish(GH_BUZZ_WORKSPACE(source), result, &error);
  if (!dialog || g_cancellable_is_cancelled(request->cancel))
    return;
  Invite *i = g_object_get_data(G_OBJECT(dialog), "invite");
  i->claiming = FALSE;
  g_autoptr(AdwNavigationPage) page = g_weak_ref_get(&i->page);
  if (page && !ok) {
    page_of(page)->notice = claim_error(error);
    sync_page(page);
  }
  adw_dialog_close(dialog);
}

static void
claim_invite(GtkButton *button, AdwDialog *dialog)
{
  (void)button;
  Invite *i = g_object_get_data(G_OBJECT(dialog), "invite");
  g_autoptr(AdwNavigationPage) page = g_weak_ref_get(&i->page);
  if (!page || !i->policy || i->closed || i->claiming ||
      (i->policy->age_required && !gtk_check_button_get_active(i->age)))
    return;
  Page *p = page_of(page);
  g_autofree gchar *code = gh_buzz_http_invite_code(gh_buzz_workspace_get_relay_url(p->workspace),
    gtk_editable_get_text(i->entry), NULL);
  if (!code) {
    set_banner(i->banner, _("Enter a valid invite for this workspace"), NULL, NULL);
    return;
  }
  i->claiming = TRUE;
  gtk_editable_set_text(i->entry, "");
  gtk_widget_set_sensitive(GTK_WIDGET(i->entry), FALSE);
  gtk_widget_set_sensitive(GTK_WIDGET(i->age), FALSE);
  set_banner(i->banner, _("Claiming invite…"), NULL, NULL);
  invite_update(i);
  gh_buzz_workspace_claim_async(p->workspace, code, i->policy->version,
    gtk_check_button_get_active(i->age), i->cancel, claim_done, request_new(G_OBJECT(dialog), i->cancel));
}

static void
cancel_invite(GtkButton *button, AdwDialog *dialog)
{
  (void)button;
  adw_dialog_close(dialog);
}

static void
show_invite(GhWindow *window, AdwNavigationPage *page)
{
  Page *p = page_of(page);
  if (gh_buzz_workspace_get_state(p->workspace) != GH_BUZZ_INVITE_REQUIRED)
    return;
  p->notice = NULL;
  sync_page(page);
  g_autoptr(GtkBuilder) builder = gtk_builder_new_from_resource(UI_RESOURCE "invite-dialog.ui");
  AdwDialog *dialog = ADW_DIALOG(WIDGET(builder, "invite_dialog"));
  Invite *i = g_new0(Invite, 1);
  g_weak_ref_init(&i->page, page);
  i->entry = GTK_EDITABLE(WIDGET(builder, "invite_code"));
  i->age = GTK_CHECK_BUTTON(WIDGET(builder, "age_confirmed"));
  i->claim = WIDGET(builder, "claim");
  i->claim_label = GTK_LABEL(WIDGET(builder, "claim_label"));
  i->banner = ADW_BANNER(WIDGET(builder, "policy_banner"));
  i->documents = GTK_BOX(WIDGET(builder, "policy_documents"));
  i->cancel = g_cancellable_new();
  g_object_set_data_full(G_OBJECT(dialog), "invite", i, invite_free);
  if (p->invite) {
    gtk_editable_set_text(i->entry, p->invite);
    g_clear_pointer(&p->invite, g_free);
  }
  g_signal_connect(dialog, "closed", G_CALLBACK(invite_closed), i);
  g_signal_connect_swapped(i->entry, "changed", G_CALLBACK(invite_update), i);
  g_signal_connect_swapped(i->age, "toggled", G_CALLBACK(invite_update), i);
  g_signal_connect_object(i->claim, "clicked", G_CALLBACK(claim_invite), dialog, 0);
  g_signal_connect_object(WIDGET(builder, "cancel"), "clicked", G_CALLBACK(cancel_invite), dialog, 0);
  adw_dialog_set_focus(dialog, GTK_WIDGET(i->entry));
  present_dialog(window, dialog);
  gh_buzz_workspace_policy_async(p->workspace, i->cancel, policy_done,
                                 request_new(G_OBJECT(dialog), i->cancel));
}

static void
remove_response(AdwAlertDialog *dialog, const gchar *response, AdwNavigationPage *page)
{
  (void)dialog;
  Page *p = page_of(page);
  g_autoptr(GhWindow) window = g_weak_ref_get(&p->window);
  if (g_strcmp0(response, "confirm") || !window || !ui_of(window))
    return;
  if (!gh_buzz_service_remove_workspace(ui_of(window)->service, p->workspace, NULL)) {
    p->notice = _("Could not remove this workspace");
    sync_page(page);
    return;
  }
  adw_navigation_view_pop_to_tag(gh_sidebar_page_get_navigation(gh_window_get_sidebar(window)),
                                 "workspaces");
}

static void
page_action(GSimpleAction *action, GVariant *parameter, gpointer data)
{
  (void)parameter;
  AdwNavigationPage *page = data;
  Page *p = page_of(page);
  g_autoptr(GhWindow) window = g_weak_ref_get(&p->window);
  if (!window || !ui_of(window))
    return;
  const gchar *name = g_action_get_name(G_ACTION(action));
  if (g_str_equal(name, "browse"))
    show_workspace(window, p->workspace, TRUE, NULL);
  else if (g_str_equal(name, "new-channel"))
    gh_buzz_admin_ui_create(window, p->workspace);
  else if (g_str_equal(name, "members") || g_str_equal(name, "info"))
    adw_navigation_view_push(gh_sidebar_page_get_navigation(gh_window_get_sidebar(window)),
                             gh_buzz_presence_ui_page(p->workspace, g_str_equal(name, "members")));
  else if (g_str_equal(name, "refresh"))
    refresh(page);
  else if (g_str_equal(name, "lookup"))
    show_lookup(window, page);
  else if (g_str_equal(name, "cancel")) {
    stop_read(p);
    p->notice = _("Channel discovery was canceled");
    sync_page(page);
  } else if (g_str_equal(name, "retry")) {
    p->notice = NULL;
    gh_buzz_workspace_retry(p->workspace);
    sync_page(page);
  } else if (g_str_equal(name, "invite"))
    show_invite(window, page);
  else if (g_str_equal(name, "remove")) {
    AdwAlertDialog *dialog = confirm_dialog(_("Remove Workspace?"),
      _("This removes its messages and pending operations from this device. It doesn’t leave the relay. Sent requests can’t be recalled, and an invite use may already have been consumed."),
      _("_Remove"), TRUE);
    g_signal_connect_object(dialog, "response", G_CALLBACK(remove_response), page, 0);
    present_dialog(window, ADW_DIALOG(dialog));
  }
}

static void
show_workspace(GhWindow *window, GhBuzzWorkspace *workspace, gboolean browser, const gchar *invite)
{
  g_autoptr(GtkBuilder) builder = gtk_builder_new_from_resource(UI_RESOURCE "workspace-page.ui");
  AdwNavigationPage *page = ADW_NAVIGATION_PAGE(WIDGET(builder, "workspace_page"));
  Page *p = g_new0(Page, 1);
  g_object_set_data_full(G_OBJECT(page), PAGE_DATA, p, page_free);
  g_weak_ref_init(&p->window, window);
  p->workspace = g_object_ref(workspace);
  p->browser = browser;
  p->invite = g_strdup(invite);
  p->list = GTK_LIST_VIEW(WIDGET(builder, "channel_list"));
  p->status = ADW_BANNER(WIDGET(builder, "workspace_status"));
  p->activity = ADW_BANNER(WIDGET(builder, "channel_status"));
  p->stack = GTK_STACK(WIDGET(builder, "channel_stack"));
  p->empty = ADW_STATUS_PAGE(WIDGET(builder, "channels_empty"));
  p->actions = g_simple_action_group_new();
  const GActionEntry actions[] = {
    { .name = "browse", .activate = page_action }, { .name = "refresh", .activate = page_action },
    { .name = "new-channel", .activate = page_action },
    { .name = "lookup", .activate = page_action }, { .name = "cancel", .activate = page_action },
    { .name = "retry", .activate = page_action }, { .name = "invite", .activate = page_action },
    { .name = "remove", .activate = page_action },
    { .name = "members", .activate = page_action }, { .name = "info", .activate = page_action },
  };
  g_action_map_add_action_entries(G_ACTION_MAP(p->actions), actions, G_N_ELEMENTS(actions), page);
  gtk_widget_insert_action_group(GTK_WIDGET(page), "buzz", G_ACTION_GROUP(p->actions));
  adw_navigation_page_set_tag(page, browser ? "workspace-channels" : "workspace");
  gtk_widget_set_visible(WIDGET(builder, "browse_channels"), !browser);
  p->new_channel = WIDGET(builder, "new_channel");
  gtk_widget_set_visible(WIDGET(builder, "channel_tools"), browser);
  gtk_widget_set_visible(WIDGET(builder, "workspace_menu"), !browser);
  if (!browser)
    gtk_box_append(GTK_BOX(WIDGET(builder, "dm_section")), gh_buzz_dm_section(window, workspace));
  GListModel *source = gh_buzz_workspace_get_channels(workspace);
  p->filter = GTK_FILTER(gtk_custom_filter_new(channel_visible, GINT_TO_POINTER(browser), NULL));
  g_autoptr(GListModel) filtered = G_LIST_MODEL(gtk_filter_list_model_new(g_object_ref(source),
                                                                       g_object_ref(p->filter)));
  if (browser) {
    set_list(p->list, filtered, G_CALLBACK(channel_bind), p);
  } else {
    GhConversationStore *store = ui_of(window)->conversations;
    GtkCustomSorter *sorter = gtk_custom_sorter_new(channel_order, g_object_ref(store), g_object_unref);
    g_signal_connect_object(store, "items-changed", G_CALLBACK(sort_changed), sorter, G_CONNECT_SWAPPED);
    g_autoptr(GtkSortListModel) sorted = gtk_sort_list_model_new(g_object_ref(filtered), GTK_SORTER(sorter));
    set_list(p->list, G_LIST_MODEL(sorted), G_CALLBACK(channel_bind), p);
  }
  /* Observe the unfiltered model too: a joined unlisted channel is excluded
   * from the directory view but present in the Workspace channel model. */
  g_signal_connect_object(source, "items-changed", G_CALLBACK(channels_changed),
                          page, G_CONNECT_SWAPPED);
  g_signal_connect_object(gh_buzz_workspace_get_roster(workspace), "items-changed",
                          G_CALLBACK(channels_changed), page, G_CONNECT_SWAPPED);
  g_signal_connect_object(p->list, "activate", G_CALLBACK(channel_activate), page, 0);
  g_signal_connect_object(workspace, "notify", G_CALLBACK(workspace_changed), page, G_CONNECT_SWAPPED);
  sync_page(page);
  adw_navigation_view_push(gh_sidebar_page_get_navigation(gh_window_get_sidebar(window)), page);
  if (browser)
    refresh(page);
}

static void
workspace_activate(GtkListView *view, guint position, GhWindow *window)
{
  g_autoptr(GhBuzzWorkspace) workspace = g_list_model_get_item(
    G_LIST_MODEL(gtk_list_view_get_model(view)), position);
  if (workspace && ui_of(window))
    show_workspace(window, workspace, FALSE, NULL);
}

static void
sync_workspaces(GtkStack *stack)
{
  GListModel *model = g_object_get_data(G_OBJECT(stack), "workspaces");
  gtk_stack_set_visible_child_name(stack, g_list_model_get_n_items(model) ? "list" : "empty");
}

static void
show_workspaces(GhWindow *window)
{
  Ui *ui = ui_of(window);
  AdwNavigationView *nav = gh_sidebar_page_get_navigation(gh_window_get_sidebar(window));
  AdwNavigationPage *existing = adw_navigation_view_find_page(nav, "workspaces");
  if (existing) {
    if (adw_navigation_view_get_visible_page(nav) != existing)
      adw_navigation_view_pop_to_page(nav, existing);
    return;
  }
  g_autoptr(GtkBuilder) builder = gtk_builder_new_from_resource(UI_RESOURCE "workspaces-page.ui");
  GtkStack *stack = GTK_STACK(WIDGET(builder, "workspace_list_stack"));
  GtkListView *list = GTK_LIST_VIEW(WIDGET(builder, "workspace_list"));
  GListModel *model = G_LIST_MODEL(ui->service);
  g_object_set_data_full(G_OBJECT(stack), "workspaces", g_object_ref(model), g_object_unref);
  set_list(list, model, G_CALLBACK(workspace_bind), NULL);
  g_signal_connect_object(model, "items-changed", G_CALLBACK(sync_workspaces), stack, G_CONNECT_SWAPPED);
  g_signal_connect_object(list, "activate", G_CALLBACK(workspace_activate), window, 0);
  sync_workspaces(stack);
  gh_window_push_panel(window, ADW_NAVIGATION_PAGE(WIDGET(builder, "workspaces_page")));
}

static void
add_confirmed(AdwAlertDialog *dialog, const gchar *response, GhWindow *window)
{
  Ui *ui = ui_of(window);
  if (g_strcmp0(response, "confirm") || !ui)
    return;
  const gchar *url = g_object_get_data(G_OBJECT(dialog), "relay-url");
  const gchar *invite = g_object_get_data(G_OBJECT(dialog), "invite-code");
  g_autoptr(GhBuzzWorkspace) workspace = gh_buzz_service_add_workspace(ui->service, url, NULL);
  if (!workspace) {
    toast(window, _("Could not add this workspace"));
    return;
  }
  show_workspace(window, workspace, FALSE, invite);
}

static void
add_address_entered(AdwAlertDialog *dialog, const gchar *response, GhWindow *window)
{
  Ui *ui = ui_of(window);
  if (g_strcmp0(response, "continue") || !ui)
    return;
  GtkEditable *entry = g_object_get_data(G_OBJECT(dialog), "relay-address");
  g_autofree gchar *input = g_strdup(gtk_editable_get_text(entry));
  gtk_editable_set_text(entry, "");
  g_autofree gchar *url = gh_buzz_http_relay_url(input, NULL);
  if (!url)
    return;
  g_autofree gchar *invite = gh_buzz_http_invite_code(url, input, NULL);
  g_autofree gchar *npub = gh_recipient_npub(ui->account);
  /* Translators: %1$s is the relay origin, %2$s is the public account ID. */
  g_autofree gchar *body = g_strdup_printf(_("Connect to %1$s and sign in with this account?\n\n%2$s"),
                                           url, npub ? npub : ui->account);
  AdwAlertDialog *confirm = confirm_dialog(_("Confirm Workspace"), body, _("_Add Workspace"), FALSE);
  g_object_set_data_full(G_OBJECT(confirm), "relay-url", g_steal_pointer(&url), g_free);
  g_object_set_data_full(G_OBJECT(confirm), "invite-code", g_steal_pointer(&invite), g_free);
  g_signal_connect_object(confirm, "response", G_CALLBACK(add_confirmed), window, 0);
  present_dialog(window, ADW_DIALOG(confirm));
}

static void
add_address_changed(GtkEditable *entry, AdwAlertDialog *dialog)
{
  const gchar *input = gtk_editable_get_text(entry);
  g_autofree gchar *url = strlen(input) <= 4608 ? gh_buzz_http_relay_url(input, NULL) : NULL;
  adw_alert_dialog_set_response_enabled(dialog, "continue", url != NULL);
  adw_alert_dialog_set_body(dialog, gtk_editable_get_text(entry)[0] && !url ?
    _("Use a relay address without a path, or a valid HTTPS workspace invite link.") :
    _("Enter a Buzz relay address or a workspace invite link."));
}

static void
window_action(GSimpleAction *action, GVariant *parameter, gpointer data)
{
  (void)parameter;
  GhWindow *window = data;
  if (!ui_of(window))
    return;
  GhSidebarPage *sidebar = gh_window_get_sidebar(window);
  if (g_str_equal(g_action_get_name(G_ACTION(action)), "workspaces")) {
    if (!gh_sidebar_page_get_panel(sidebar) ||
        g_strcmp0(adw_navigation_page_get_tag(gh_sidebar_page_get_panel(sidebar)), "workspaces"))
      show_workspaces(window);
    return;
  }
  if (!gh_sidebar_page_get_panel(sidebar) ||
      g_strcmp0(adw_navigation_page_get_tag(gh_sidebar_page_get_panel(sidebar)), "workspaces"))
    show_workspaces(window);
  g_autoptr(GtkBuilder) builder = gtk_builder_new_from_resource(UI_RESOURCE "add-dialog.ui");
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG(WIDGET(builder, "add_dialog"));
  GtkWidget *entry = WIDGET(builder, "relay_address");
  g_object_set_data(G_OBJECT(dialog), "relay-address", entry);
  g_signal_connect_object(entry, "changed", G_CALLBACK(add_address_changed), dialog, 0);
  g_signal_connect_object(dialog, "response", G_CALLBACK(add_address_entered), window, 0);
  add_address_changed(GTK_EDITABLE(entry), dialog);
  adw_dialog_set_focus(ADW_DIALOG(dialog), entry);
  present_dialog(window, ADW_DIALOG(dialog));
}

static void
navigation_changed(GhWindow *window)
{
  GhSidebarPage *sidebar = gh_window_get_sidebar(window);
  if (ui_of(window)->room)
    gh_sidebar_page_set_panel_selection(sidebar, NULL);
  close_dialog(window);
  sync_ephemeral_ui(window);
}

static void
page_popped(AdwNavigationView *navigation, AdwNavigationPage *page, GhWindow *window)
{
  (void)navigation;
  (void)window;
  Page *p = page_of(page);
  if (p) {
    stop_read(p);
    g_clear_pointer(&p->invite, g_free);
  }
}

static void
window_unmapped(GhWindow *window)
{
  sync_ephemeral_ui(window);
  close_dialog(window);
  GhSidebarPage *sidebar = gh_window_get_sidebar(window);
  if (adw_navigation_view_find_page(gh_sidebar_page_get_navigation(sidebar), "workspaces"))
    gh_window_close_panels(window);
}

void
gh_buzz_ui_set_service(GhWindow *window, GhBuzzService *service,
                      GhConversationStore *conversations, const gchar *account)
{
  Ui *ui = ui_of(window);
  if ((!ui && !service) || (ui && ui->service == service))
    return;
  GhSidebarPage *sidebar = gh_window_get_sidebar(window);
  AdwNavigationView *navigation = gh_sidebar_page_get_navigation(sidebar);
  GhContentPage *content = gh_window_get_content(window);
  GhComposer *composer = gh_content_page_get_composer(content);
  if (ui) {
    g_signal_handlers_disconnect_by_func(window, sync_ephemeral_ui, window);
    g_signal_handlers_disconnect_by_func(gtk_scrolled_window_get_vadjustment(channel_scroller(window)),
                                          queue_channel_read, window);
    g_signal_handlers_disconnect_by_func(gh_content_page_get_stack(content), sync_ephemeral_ui, window);
    g_signal_handlers_disconnect_by_func(composer, composer_activity, window);
    g_signal_handlers_disconnect_by_func(composer, pick_workspace_attachment, window);
    close_dialog(window);
    gh_sidebar_page_set_panel_selection(sidebar, NULL);
    clear_room(window);
    if (adw_navigation_view_find_page(navigation, "workspaces"))
      gh_window_close_panels(window);
    g_signal_handlers_disconnect_by_func(window, window_unmapped, NULL);
    g_signal_handlers_disconnect_by_func(navigation, navigation_changed, window);
    g_signal_handlers_disconnect_by_func(navigation, page_popped, window);
    g_signal_handlers_disconnect_by_func(sidebar, selection_changed, window);
    g_signal_handlers_disconnect_by_func(ui->conversations, sync_room, window);
    gh_sidebar_page_set_workspaces_available(sidebar, FALSE);
    gh_conversation_list_set_visibility_filter(window, NULL);
    g_action_map_remove_action(G_ACTION_MAP(window), "workspaces");
    g_action_map_remove_action(G_ACTION_MAP(window), "add-workspace");
    g_action_map_remove_action(G_ACTION_MAP(window), "buzz-thread");
    g_action_map_remove_action(G_ACTION_MAP(window), "buzz-edit");
    g_action_map_remove_action(G_ACTION_MAP(window), "buzz-search");
    g_action_map_remove_action(G_ACTION_MAP(window), "buzz-save-attachment");
    if (ui->ephemeral) {
      g_signal_handlers_disconnect_by_func(ui->ephemeral, sync_typing, window);
      g_signal_handlers_disconnect_by_func(ui->ephemeral, queue_channel_read, window);
    }
    gh_content_page_set_workspace_typing(content, NULL);
    g_object_set_data(G_OBJECT(window), UI_DATA, NULL);
  }
  if (!service || !conversations || !account)
    return;
  ui = g_new0(Ui, 1);
  ui->service = g_object_ref(service);
  ui->conversations = g_object_ref(conversations);
  ui->account = g_strdup(account);
  g_weak_ref_init(&ui->dialog, NULL);
  g_object_set_data_full(G_OBJECT(window), UI_DATA, ui, ui_free);
  const GActionEntry actions[] = {
    { .name = "workspaces", .activate = window_action },
    { .name = "add-workspace", .activate = window_action },
    { .name = "buzz-thread", .activate = open_thread, .parameter_type = "(ss)" },
    { .name = "buzz-edit", .activate = open_edit, .parameter_type = "(ss)" },
    { .name = "buzz-search", .activate = open_search },
    { .name = "buzz-save-attachment", .activate = save_workspace_attachment, .parameter_type = "(ssu)" },
  };
  g_action_map_add_action_entries(G_ACTION_MAP(window), actions, G_N_ELEMENTS(actions), window);
  g_autoptr(GtkCustomFilter) filter = gtk_custom_filter_new(flat_conversation,
                                                           g_object_ref(service), g_object_unref);
  g_signal_connect_object(service, "items-changed", G_CALLBACK(invalidate_flat_filter),
                          filter, G_CONNECT_SWAPPED);
  gh_conversation_list_set_visibility_filter(window, GTK_FILTER(filter));
  g_signal_connect_object(sidebar, "notify::selected", G_CALLBACK(selection_changed), window, G_CONNECT_SWAPPED);
  g_signal_connect_object(conversations, "items-changed", G_CALLBACK(sync_room), window, G_CONNECT_SWAPPED);
  g_signal_connect_object(navigation, "notify::visible-page", G_CALLBACK(navigation_changed), window,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(navigation, "popped", G_CALLBACK(page_popped), window, 0);
  g_signal_connect(window, "unmap", G_CALLBACK(window_unmapped), NULL);
  GtkAdjustment *channel_scroll = gtk_scrolled_window_get_vadjustment(channel_scroller(window));
  g_signal_connect_object(channel_scroll, "changed", G_CALLBACK(queue_channel_read), window, G_CONNECT_SWAPPED);
  g_signal_connect_object(channel_scroll, "value-changed", G_CALLBACK(queue_channel_read), window, G_CONNECT_SWAPPED);
  g_signal_connect_swapped(window, "notify::is-active", G_CALLBACK(sync_ephemeral_ui), window);
  g_signal_connect_swapped(window, "map", G_CALLBACK(sync_ephemeral_ui), window);
  g_signal_connect_object(gh_content_page_get_stack(content), "notify::visible-child", G_CALLBACK(sync_ephemeral_ui),
                          window, G_CONNECT_SWAPPED);
  g_signal_connect_object(composer, "user-activity", G_CALLBACK(composer_activity),
                          window, G_CONNECT_SWAPPED);
  g_signal_connect_object(composer, "workspace-attach-requested", G_CALLBACK(pick_workspace_attachment), window, 0);
  gh_sidebar_page_set_workspaces_available(sidebar, TRUE);
}
