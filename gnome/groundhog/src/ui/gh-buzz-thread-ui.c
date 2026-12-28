#include "gh-buzz-thread-ui.h"
#include "gh-buzz-forum-ui.h"
#include "gh-buzz-read-state-ui.h"
#include "gh-buzz-media-ui.h"
#include "gh-message-row.h"
#include "gh-store-buzz.h"

#include <glib/gi18n.h>

#define THREAD_DATA "gh-buzz-thread"

typedef struct {
  GhNip29Room *room;
  GhConversation *conversation;
  GhBuzzWorkspace *workspace;
  GWeakRef window;
  GtkLabel *read_summary;
  gchar *root, *parent, *focus_id;
  GtkListBox *messages;
  GtkWidget *viewport;
  GtkEntry *draft;
  GtkCheckButton *broadcast;
  GtkWidget *send, *attach;
  GtkButton *load;
  GtkLabel *target, *status, *send_status, *typing;
  GPtrArray *shown;
  GCancellable *read, *local_read, *pane_scope;
  guint refresh;
  gboolean closed, root_available, partial, remote_partial, focus_pending;
} ThreadPane;

static ThreadPane *
thread_pane(AdwDialog *dialog)
{
  return g_object_get_data(G_OBJECT(dialog), THREAD_DATA);
}

static void
thread_pane_free(gpointer data)
{
  ThreadPane *pane = data;
  if (pane->refresh)
    g_source_remove(pane->refresh);
  if (pane->read)
    g_cancellable_cancel(pane->read);
  g_clear_object(&pane->read);
  if (pane->local_read)
    g_cancellable_cancel(pane->local_read);
  g_clear_object(&pane->local_read);
  g_cancellable_cancel(pane->pane_scope);
  g_clear_object(&pane->pane_scope);
  g_clear_object(&pane->room);
  g_clear_object(&pane->conversation);
  g_clear_object(&pane->workspace);
  g_weak_ref_clear(&pane->window);
  g_clear_pointer(&pane->shown, g_ptr_array_unref);
  g_free(pane->root);
  g_free(pane->parent);
  g_free(pane->focus_id);
  g_free(pane);
}

static GtkLabel *
plain_label(const gchar *text)
{
  GtkLabel *label = GTK_LABEL(gtk_label_new(text));
  gtk_label_set_wrap(label, TRUE);
  gtk_label_set_wrap_mode(label, PANGO_WRAP_WORD_CHAR);
  gtk_label_set_xalign(label, 0);
  return label;
}

static void
sync_composer(ThreadPane *pane)
{
  gboolean direct = g_str_equal(pane->parent, pane->root);
  gboolean allowed = pane->root_available && gh_nip29_room_get_buzz_access(pane->room) &&
    !gh_nip29_room_get_buzz_read_only(pane->room);
  gboolean forum = gh_nip29_room_get_buzz_forum(pane->room);
  gtk_label_set_text(pane->target, direct ? (forum ? _("Comment on the post") : _("Reply to the thread"))
                                         : _("Reply to the selected message"));
  gtk_widget_set_sensitive(GTK_WIDGET(pane->draft), allowed);
  gtk_widget_set_sensitive(GTK_WIDGET(pane->broadcast), allowed && direct);
  gtk_widget_set_sensitive(pane->send, allowed && *gtk_editable_get_text(GTK_EDITABLE(pane->draft)));
  gtk_widget_set_visible(pane->attach, allowed);
  gtk_widget_set_sensitive(pane->attach, allowed);
}

static void
draft_changed(GtkEditable *draft, AdwDialog *dialog)
{
  ThreadPane *pane = thread_pane(dialog);
  sync_composer(pane);
  if (!pane->closed && gtk_widget_get_mapped(GTK_WIDGET(draft)) &&
      gtk_widget_is_sensitive(GTK_WIDGET(draft)) && *gtk_editable_get_text(draft) &&
      !gh_nip29_room_get_buzz_dm(pane->room))
    gh_buzz_workspace_thread_activity(pane->workspace, gh_nip29_room_get_group_id(pane->room),
                                     pane->root, pane->parent, pane->pane_scope);
}

static void
sync_typing(AdwDialog *dialog)
{
  ThreadPane *pane = thread_pane(dialog);
  guint count = !pane->closed && gh_nip29_room_get_buzz_access(pane->room) &&
    !gh_nip29_room_get_buzz_dm(pane->room)
    ? gh_buzz_workspace_thread_typing_count(pane->workspace,
                                            gh_nip29_room_get_group_id(pane->room), pane->root)
    : 0;
  g_autofree gchar *text = count == 1 ? g_strdup(_("Someone is typing…")) :
    count > 1 ? g_strdup_printf(ngettext("%u person is typing…", "%u people are typing…",
                                         count), count) : NULL;
  gtk_label_set_text(pane->typing, text ? text : "");
  gtk_widget_set_visible(GTK_WIDGET(pane->typing), count > 0);
}

static void
select_parent(GtkButton *button, AdwDialog *dialog)
{
  ThreadPane *pane = thread_pane(dialog);
  g_free(pane->parent);
  pane->parent = g_strdup(g_object_get_data(G_OBJECT(button), "event-id"));
  gtk_check_button_set_active(pane->broadcast, FALSE);
  sync_composer(pane);
  gtk_widget_grab_focus(GTK_WIDGET(pane->draft));
}

static void
append_message(ThreadPane *pane, GhMessage *message, AdwDialog *dialog)
{
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
  gtk_widget_set_margin_start(box, 12);
  gtk_widget_set_margin_end(box, 12);
  gtk_widget_set_margin_top(box, 6);
  gtk_widget_set_margin_bottom(box, 6);
  g_autofree gchar *author = g_strdup_printf("%.12s…", gh_message_get_sender(message));
  GtkLabel *sender = plain_label(author);
  gtk_widget_add_css_class(GTK_WIDGET(sender), "caption-heading");
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(sender));
  const gchar *reply = gh_message_get_thread_reply_label_id(message, pane->root);
  if (reply) {
    g_autofree gchar *context = g_strdup_printf(_("Replying to %.12s…"), reply);
    GtkLabel *label = plain_label(context);
    gtk_widget_add_css_class(GTK_WIDGET(label), "dim-label");
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(label));
  }
  GtkLabel *body = plain_label(gh_message_get_content(message));
  gtk_label_set_selectable(body, TRUE);
  g_object_bind_property(message, "body", body, "label", G_BINDING_SYNC_CREATE);
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(body));
  gtk_box_append(GTK_BOX(box), gh_message_row_new_buzz_attachments(message, "buzz-thread.save-attachment"));
  if (gh_nip29_room_get_buzz_forum(pane->room))
    gtk_box_append(GTK_BOX(box), gh_buzz_forum_ui_message_controls(pane->room, message, TRUE));
  else if (gh_message_is_self(message)) {
    GtkLabel *delivery = plain_label(gh_message_status_get_label(gh_message_get_status(message)));
    gtk_widget_add_css_class(GTK_WIDGET(delivery), "dim-label");
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(delivery));
  }
  if (pane->root_available && gh_message_is_signed(message) && !gh_nip29_room_get_buzz_read_only(pane->room)) {
    GtkWidget *reply_button = gtk_button_new_with_mnemonic(_("_Reply"));
    gtk_widget_set_halign(reply_button, GTK_ALIGN_START);
    gtk_widget_add_css_class(reply_button, "flat");
    g_object_set_data_full(G_OBJECT(reply_button), "event-id",
                           g_strdup(gh_message_get_rumor_id(message)), g_free);
    g_signal_connect_object(reply_button, "clicked", G_CALLBACK(select_parent), dialog, 0);
    gtk_box_append(GTK_BOX(box), reply_button);
  }
  gtk_list_box_append(pane->messages, box);
  g_object_set_data_full(G_OBJECT(gtk_widget_get_parent(box)), "event-id",
                         g_strdup(gh_message_get_rumor_id(message)), g_free);
}

static void
sync_thread_read(AdwDialog *dialog)
{
  ThreadPane *pane = thread_pane(dialog);
  if (pane->closed)
    return;
  const gchar *channel = gh_nip29_room_get_group_id(pane->room);
  g_autoptr(GPtrArray) rows = gh_buzz_workspace_read_rows(pane->workspace, channel);
  const GhStoreBuzzReadRow *position = NULL;
  for (guint i = 0; rows && i < rows->len; i++) {
    const GhStoreBuzzReadRow *row = g_ptr_array_index(rows, i);
    if (g_str_equal(row->root_id, pane->root)) {
      position = row;
      break;
    }
  }
  g_autofree gchar *summary = position
    ? gh_buzz_read_state_ui_summary(position->unread != 0, position->mentions, FALSE) : NULL;
  gtk_label_set_text(pane->read_summary, summary ? summary : "");
  gtk_widget_set_visible(GTK_WIDGET(pane->read_summary), summary != NULL);
  g_autoptr(GtkWindow) window = g_weak_ref_get(&pane->window);
  /* Search positions this pane at a hit, not at the thread frontier. The
   * normal thread-open action is the reading path, not history lookup. */
  if (pane->focus_id || !position || !position->latest_id || !window || !gtk_window_is_active(window) ||
      !gtk_widget_get_mapped(GTK_WIDGET(dialog)))
    return;
  for (guint i = 0; pane->shown && i < pane->shown->len; i++) {
    GhMessage *message = g_ptr_array_index(pane->shown, i);
    if (gh_message_is_signed(message) && g_str_equal(gh_message_get_rumor_id(message), position->latest_id)) {
      for (GtkWidget *row = gtk_widget_get_first_child(GTK_WIDGET(pane->messages)); row;
           row = gtk_widget_get_next_sibling(row)) {
        if (!g_strcmp0(g_object_get_data(G_OBJECT(row), "event-id"), position->latest_id) &&
            gh_buzz_read_state_ui_is_displayed(row, pane->viewport)) {
          gh_buzz_workspace_mark_through(pane->workspace, channel, pane->root, position->latest_id);
          break;
        }
      }
      break;
    }
  }
}

static void focus_thread(AdwDialog *dialog);

static void
local_thread_ready(GObject *source, GAsyncResult *result, gpointer data)
{
  GWeakRef *weak = data;
  g_autoptr(AdwDialog) dialog = g_weak_ref_get(weak);
  g_weak_ref_clear(weak);
  g_free(weak);
  g_autoptr(GError) error = NULL;
  gboolean partial = FALSE;
  g_autoptr(GPtrArray) rows =
    gh_nip29_room_read_stored_thread_finish(GH_NIP29_ROOM(source), result, &partial, &error);
  if (!dialog)
    return;
  ThreadPane *pane = thread_pane(dialog);
  if (pane->closed || pane->local_read != g_task_get_cancellable(G_TASK(result)))
    return;
  g_clear_object(&pane->local_read);
  pane->partial = partial;
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child(GTK_WIDGET(pane->messages))))
    gtk_list_box_remove(pane->messages, child);
  pane->root_available = rows && rows->len > 0 &&
    g_str_equal(pane->root, gh_message_get_rumor_id(g_ptr_array_index(rows, 0))) &&
    gh_message_is_signed(g_ptr_array_index(rows, 0));
  if (!rows || !rows->len || !g_str_equal(pane->root, gh_message_get_rumor_id(g_ptr_array_index(rows, 0)))) {
    GtkLabel *placeholder = plain_label(_("Original message unavailable"));
    gtk_widget_add_css_class(GTK_WIDGET(placeholder), "dim-label");
    gtk_widget_set_margin_start(GTK_WIDGET(placeholder), 12);
    gtk_widget_set_margin_top(GTK_WIDGET(placeholder), 12);
    gtk_list_box_append(pane->messages, GTK_WIDGET(placeholder));
  }
  for (guint i = 0; rows && i < rows->len; i++)
    append_message(pane, g_ptr_array_index(rows, i), dialog);
  g_clear_pointer(&pane->shown, g_ptr_array_unref);
  pane->shown = g_steal_pointer(&rows);
  if (pane->focus_pending && gtk_widget_get_mapped(GTK_WIDGET(dialog)) &&
      adw_dialog_get_focus(dialog) == GTK_WIDGET(pane->load))
    focus_thread(dialog);
  sync_thread_read(dialog);
  sync_composer(pane);
  sync_typing(dialog);
  gtk_label_set_text(pane->status, pane->read ? _("Loading thread history…") :
    error ? _("Could not read this thread") :
    pane->partial || pane->remote_partial ? _("Some thread history is unavailable") : "");
}

static void
refresh(AdwDialog *dialog)
{
  ThreadPane *pane = thread_pane(dialog);
  if (pane->closed)
    return;
  /* Access/archival changes take effect before the SQL read returns. */
  sync_composer(pane);
  sync_typing(dialog);
  if (pane->local_read)
    g_cancellable_cancel(pane->local_read);
  g_clear_object(&pane->local_read);
  pane->local_read = g_cancellable_new();
  GWeakRef *weak = g_new0(GWeakRef, 1);
  g_weak_ref_init(weak, dialog);
  gh_nip29_room_read_stored_thread_async(pane->room, pane->root, FALSE, pane->local_read,
                                        local_thread_ready, weak);
}

static gboolean
refresh_idle(gpointer data)
{
  AdwDialog *dialog = data;
  thread_pane(dialog)->refresh = 0;
  refresh(dialog);
  return G_SOURCE_REMOVE;
}

static void
messages_changed(GListModel *model, guint at, guint removed, guint added, AdwDialog *dialog)
{
  ThreadPane *pane = thread_pane(dialog);
  gboolean relevant = removed > 0;
  for (guint i = at; !relevant && i < at + added; i++) {
    g_autoptr(GhMessage) m = g_list_model_get_item(model, i);
    relevant = g_str_equal(gh_message_get_rumor_id(m), pane->root) ||
      g_strcmp0(gh_message_get_buzz_root(m), pane->root) == 0;
    const gchar *parent = gh_message_get_buzz_parent(m);
    for (guint j = 0; parent && !relevant && pane->shown && j < pane->shown->len; j++)
      relevant = g_str_equal(parent, gh_message_get_rumor_id(g_ptr_array_index(pane->shown, j)));
  }
  if (removed && !pane->closed) {
    pane->root_available = FALSE;
    sync_composer(pane);
    if (pane->local_read)
      g_cancellable_cancel(pane->local_read);
  }
  if (relevant && !pane->closed && !pane->refresh)
    pane->refresh = g_idle_add(refresh_idle, dialog);
}

static void
history_done(GObject *source, GAsyncResult *result, gpointer data)
{
  GWeakRef *weak = data;
  g_autoptr(AdwDialog) dialog = g_weak_ref_get(weak);
  g_weak_ref_clear(weak);
  g_free(weak);
  g_autoptr(GError) error = NULL;
  gboolean ok = gh_nip29_room_load_thread_finish(GH_NIP29_ROOM(source), result, &error);
  if (!dialog || thread_pane(dialog)->closed)
    return;
  ThreadPane *pane = thread_pane(dialog);
  g_clear_object(&pane->read);
  pane->remote_partial = !ok;
  gtk_button_set_label(pane->load, _("Load _Older Replies"));
  refresh(dialog);
}

static void
load_clicked(GtkButton *button, AdwDialog *dialog)
{
  ThreadPane *pane = thread_pane(dialog);
  if (pane->read) {
    g_cancellable_cancel(pane->read);
    return;
  }
  pane->read = g_cancellable_new();
  gtk_button_set_label(button, _("_Cancel Loading"));
  gtk_label_set_text(pane->status, _("Loading thread history…"));
  GWeakRef *weak = g_new0(GWeakRef, 1);
  g_weak_ref_init(weak, dialog);
  gh_nip29_room_load_thread_async(pane->room, pane->root, pane->read, history_done, weak);
}

static void
send_feedback(ThreadPane *pane, const gchar *text)
{
  gtk_label_set_text(pane->send_status, text);
  gtk_widget_set_visible(GTK_WIDGET(pane->send_status), TRUE);
}

static void
show_send_result(GhNip29Op *op, GParamSpec *pspec, AdwDialog *dialog)
{
  (void)pspec;
  ThreadPane *pane = thread_pane(dialog);
  if (pane->closed)
    return;
  GhNip29OpResult result = gh_nip29_op_get_result(op);
  if (result == GH_NIP29_OP_REJECTED || result == GH_NIP29_OP_NOT_SENT || result == GH_NIP29_OP_CANCELLED)
    send_feedback(pane, _("Reply was not sent"));
  else if (result == GH_NIP29_OP_ACCEPTED || result == GH_NIP29_OP_DUPLICATE)
    send_feedback(pane, _("Reply sent"));
}

static void
send_clicked(GtkButton *button, AdwDialog *dialog)
{
  (void)button;
  ThreadPane *pane = thread_pane(dialog);
  if (!gtk_widget_get_sensitive(pane->send))
    return;
  g_autoptr(GhNip29Op) op = gh_nip29_room_send_thread_reply(pane->room, pane->root, pane->parent,
    gtk_editable_get_text(GTK_EDITABLE(pane->draft)),
    g_str_equal(pane->root, pane->parent) && gtk_check_button_get_active(pane->broadcast), NULL);
  if (!op) {
    send_feedback(pane, _("Could not send this reply"));
    return;
  }
  gtk_editable_set_text(GTK_EDITABLE(pane->draft), "");
  gtk_check_button_set_active(pane->broadcast, FALSE);
  send_feedback(pane, _("Reply queued"));
  g_signal_connect_object(op, "notify::result", G_CALLBACK(show_send_result), dialog, 0);
  show_send_result(op, NULL, dialog);
}

static void
attach_clicked(GtkButton *button, AdwDialog *dialog)
{
  ThreadPane *pane = thread_pane(dialog);
  if (!pane->closed && gtk_widget_get_sensitive(GTK_WIDGET(button)))
    gh_buzz_media_ui_attach(GTK_WIDGET(pane->draft), NULL, pane->workspace, pane->room, pane->root, pane->parent,
      !gh_nip29_room_get_buzz_forum(pane->room) && g_str_equal(pane->root, pane->parent) &&
      gtk_check_button_get_active(pane->broadcast), pane->pane_scope);
}

static void
save_attachment(GSimpleAction *action, GVariant *parameter, gpointer data)
{
  (void)action;
  AdwDialog *dialog = data;
  ThreadPane *pane = thread_pane(dialog);
  const gchar *room, *id;
  guint index;
  g_variant_get(parameter, "(&s&su)", &room, &id, &index);
  if (!pane->closed && !g_strcmp0(room, gh_nip29_room_get_room_id(pane->room)))
    gh_buzz_media_ui_save(GTK_WIDGET(dialog), pane->workspace, pane->room, id, index, pane->pane_scope);
}

static void
focus_thread(AdwDialog *dialog)
{
  ThreadPane *pane = thread_pane(dialog);
  for (GtkWidget *row = gtk_widget_get_first_child(GTK_WIDGET(pane->messages)); row;
       row = gtk_widget_get_next_sibling(row)) {
    if (pane->focus_id && g_strcmp0(pane->focus_id, g_object_get_data(G_OBJECT(row), "event-id")) == 0 &&
        gtk_widget_grab_focus(row)) {
      pane->focus_pending = FALSE;
      return;
    }
  }
  gtk_widget_grab_focus(GTK_WIDGET(pane->load));
}

void
gh_buzz_thread_ui_focus_message(AdwDialog *dialog, const gchar *id)
{
  ThreadPane *pane = thread_pane(dialog);
  g_free(pane->focus_id);
  pane->focus_id = g_strdup(id);
  pane->focus_pending = id != NULL;
}

void
gh_buzz_thread_ui_cancel(AdwDialog *dialog)
{
  ThreadPane *pane = thread_pane(dialog);
  if (!pane)
    return;
  pane->closed = TRUE;
  if (pane->local_read)
    g_cancellable_cancel(pane->local_read);
  g_cancellable_cancel(pane->pane_scope);
  if (pane->read)
    g_cancellable_cancel(pane->read);
}

AdwDialog *
gh_buzz_thread_ui_new(GhNip29Room *room, GhConversation *conversation, const gchar *root,
                      GhBuzzWorkspace *workspace, GtkWindow *window)
{
  AdwDialog *dialog = ADW_DIALOG(adw_dialog_new());
  gboolean forum = gh_nip29_room_get_buzz_forum(room);
  adw_dialog_set_title(dialog, forum ? _("Post") : _("Thread"));
  adw_dialog_set_content_width(dialog, 440);
  adw_dialog_set_content_height(dialog, 500);
  ThreadPane *pane = g_new0(ThreadPane, 1);
  pane->room = g_object_ref(room);
  pane->conversation = g_object_ref(conversation);
  pane->workspace = g_object_ref(workspace);
  pane->pane_scope = g_cancellable_new();
  g_weak_ref_init(&pane->window, window);
  pane->root = g_strdup(root);
  pane->parent = g_strdup(root);
  g_object_set_data_full(G_OBJECT(dialog), THREAD_DATA, pane, thread_pane_free);
  AdwToolbarView *toolbar = ADW_TOOLBAR_VIEW(adw_toolbar_view_new());
  adw_toolbar_view_add_top_bar(toolbar, adw_header_bar_new());
  GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
  g_autoptr(GSimpleActionGroup) actions = g_simple_action_group_new();
  const GActionEntry entries[] = {
    { .name = "save-attachment", .activate = save_attachment, .parameter_type = "(ssu)" },
  };
  g_action_map_add_action_entries(G_ACTION_MAP(actions), entries, G_N_ELEMENTS(entries), dialog);
  gtk_widget_insert_action_group(content, "buzz-thread", G_ACTION_GROUP(actions));
  adw_toolbar_view_set_content(toolbar, content);
  adw_dialog_set_child(dialog, GTK_WIDGET(toolbar));
  pane->read_summary = plain_label(NULL);
  gtk_widget_set_margin_start(GTK_WIDGET(pane->read_summary), 12);
  gtk_widget_set_margin_end(GTK_WIDGET(pane->read_summary), 12);
  gtk_box_append(GTK_BOX(content), GTK_WIDGET(pane->read_summary));
  g_signal_connect_object(workspace, "read-state-changed", G_CALLBACK(sync_thread_read),
                          dialog, G_CONNECT_SWAPPED);
  g_signal_connect_object(window, "notify::is-active", G_CALLBACK(sync_thread_read),
                          dialog, G_CONNECT_SWAPPED);
  g_signal_connect(dialog, "map", G_CALLBACK(sync_thread_read), NULL);
  pane->load = GTK_BUTTON(gtk_button_new_with_mnemonic(_("Load _Older Replies")));
  gtk_widget_set_name(GTK_WIDGET(pane->load), "thread_load");
  gtk_widget_set_halign(GTK_WIDGET(pane->load), GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(content), GTK_WIDGET(pane->load));
  pane->status = plain_label("");
  gtk_widget_set_margin_start(GTK_WIDGET(pane->status), 12);
  gtk_widget_set_margin_end(GTK_WIDGET(pane->status), 12);
  gtk_box_append(GTK_BOX(content), GTK_WIDGET(pane->status));
  GtkWidget *scroll = gtk_scrolled_window_new();
  gtk_widget_set_vexpand(scroll, TRUE);
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  pane->viewport = scroll;
  pane->messages = GTK_LIST_BOX(gtk_list_box_new());
  gtk_list_box_set_selection_mode(pane->messages, GTK_SELECTION_NONE);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), GTK_WIDGET(pane->messages));
  gtk_box_append(GTK_BOX(content), scroll);
  GtkAdjustment *thread_scroll = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
  g_signal_connect_object(thread_scroll, "changed", G_CALLBACK(sync_thread_read), dialog, G_CONNECT_SWAPPED);
  g_signal_connect_object(thread_scroll, "value-changed", G_CALLBACK(sync_thread_read), dialog, G_CONNECT_SWAPPED);
  GtkWidget *composer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
  gtk_widget_set_margin_start(composer, 12);
  gtk_widget_set_margin_end(composer, 12);
  gtk_widget_set_margin_bottom(composer, 8);
  pane->typing = plain_label(NULL);
  gtk_widget_set_name(GTK_WIDGET(pane->typing), "thread_typing");
  gtk_widget_add_css_class(GTK_WIDGET(pane->typing), "dim-label");
  gtk_box_append(GTK_BOX(composer), GTK_WIDGET(pane->typing));
  g_signal_connect_object(workspace, "ephemeral-changed", G_CALLBACK(sync_typing),
                          dialog, G_CONNECT_SWAPPED);
  pane->target = plain_label("");
  gtk_box_append(GTK_BOX(composer), GTK_WIDGET(pane->target));
  GtkWidget *input = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
  pane->draft = GTK_ENTRY(gtk_entry_new());
  gtk_widget_set_name(GTK_WIDGET(pane->draft), "thread_draft");
  gtk_accessible_update_property(GTK_ACCESSIBLE(pane->draft), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Thread reply"), -1);
  gtk_widget_set_hexpand(GTK_WIDGET(pane->draft), TRUE);
  gtk_box_append(GTK_BOX(input), GTK_WIDGET(pane->draft));
  pane->attach = gtk_button_new_from_icon_name("mail-attachment-symbolic");
  gtk_widget_set_name(pane->attach, "thread_attach");
  gtk_widget_set_tooltip_text(pane->attach, _("Attach File…"));
  gtk_accessible_update_property(GTK_ACCESSIBLE(pane->attach), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Attach File…"), -1);
  g_signal_connect_object(pane->attach, "clicked", G_CALLBACK(attach_clicked), dialog, 0);
  gtk_box_append(GTK_BOX(input), pane->attach);
  pane->send = gtk_button_new_with_mnemonic(forum ? _("_Send Comment") : _("_Send Reply"));
  gtk_widget_set_name(pane->send, "thread_send");
  gtk_widget_add_css_class(pane->send, "suggested-action");
  gtk_box_append(GTK_BOX(input), pane->send);
  gtk_box_append(GTK_BOX(composer), input);
  pane->broadcast = GTK_CHECK_BUTTON(gtk_check_button_new_with_mnemonic(_("Also Send to _Channel")));
  gtk_widget_set_visible(GTK_WIDGET(pane->broadcast), !forum);
  gtk_box_append(GTK_BOX(composer), GTK_WIDGET(pane->broadcast));
  pane->send_status = plain_label("");
  gtk_widget_set_visible(GTK_WIDGET(pane->send_status), FALSE);
  gtk_box_append(GTK_BOX(composer), GTK_WIDGET(pane->send_status));
  gtk_box_append(GTK_BOX(content), composer);
  g_signal_connect_after(dialog, "map", G_CALLBACK(focus_thread), NULL);
  g_signal_connect_object(pane->load, "clicked", G_CALLBACK(load_clicked), dialog, 0);
  g_signal_connect_object(pane->send, "clicked", G_CALLBACK(send_clicked), dialog, 0);
  g_signal_connect_object(pane->draft, "activate", G_CALLBACK(send_clicked), dialog, 0);
  g_signal_connect_object(pane->draft, "changed", G_CALLBACK(draft_changed), dialog, 0);
  g_signal_connect_object(conversation, "items-changed", G_CALLBACK(messages_changed), dialog, 0);
  g_signal_connect_object(room, "notify::buzz-read-only", G_CALLBACK(refresh), dialog, G_CONNECT_SWAPPED);
  g_signal_connect_object(room, "buzz-projection-changed", G_CALLBACK(refresh), dialog, G_CONNECT_SWAPPED);
  g_signal_connect(dialog, "closed", G_CALLBACK(gh_buzz_thread_ui_cancel), NULL);
  refresh(dialog);
  if (forum)
    load_clicked(pane->load, dialog);
  return dialog;
}
