#include "gh-dialog-close.h"
#include "gh-buzz-edit-ui.h"

#include <glib/gi18n.h>

#define EDIT_PANE "gh-buzz-edit-pane"

typedef struct {
  GhBuzzWorkspace *workspace;
  GhNip29Room *room;
  GhNip29Op *op;
  GtkTextView *draft;
  GtkLabel *status;
  GtkCheckButton *clear_media;
  GtkWidget *save;
  GCancellable *cancel;
  gchar *target, *expected;
  gboolean closed;
} EditPane;

static void
edit_pane_free(gpointer data)
{
  EditPane *pane = data;
  g_cancellable_cancel(pane->cancel);
  g_object_unref(pane->cancel);
  g_clear_object(&pane->op);
  g_object_unref(pane->workspace);
  g_object_unref(pane->room);
  g_free(pane->target);
  g_free(pane->expected);
  g_free(pane);
}

void
gh_buzz_edit_ui_cancel(AdwDialog *dialog)
{
  EditPane *pane = g_object_get_data(G_OBJECT(dialog), EDIT_PANE);
  if (pane && !pane->closed) {
    pane->closed = TRUE;
    g_cancellable_cancel(pane->cancel);
  }
}

static void
status(EditPane *pane, const gchar *text, gboolean busy)
{
  gtk_label_set_text(pane->status, text);
  gtk_widget_set_visible(GTK_WIDGET(pane->status), *text != '\0');
  gtk_widget_set_sensitive(pane->save, !busy);
  gtk_text_view_set_editable(pane->draft, !busy);
  gtk_widget_set_sensitive(GTK_WIDGET(pane->clear_media), !busy);
}

static void
op_changed(GhNip29Op *op, GParamSpec *pspec, AdwDialog *dialog)
{
  (void)pspec;
  EditPane *pane = g_object_get_data(G_OBJECT(dialog), EDIT_PANE);
  if (pane->closed || pane->op != op)
    return;
  switch (gh_nip29_op_get_result(op)) {
  case GH_NIP29_OP_ACCEPTED:
  case GH_NIP29_OP_DUPLICATE:
    adw_dialog_close(dialog);
    break;
  case GH_NIP29_OP_REJECTED:
    status(pane, _("The relay refused the edit. Your draft is unchanged."), FALSE);
    break;
  case GH_NIP29_OP_CANCELLED:
  case GH_NIP29_OP_NOT_SENT:
  case GH_NIP29_OP_PENDING_APPROVAL:
    status(pane, _("The edit could not be confirmed. Saving again checks the relay first."), FALSE);
    break;
  default:
    status(pane, _("Waiting for the relay…"), TRUE);
    break;
  }
}

static void
save_ready(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autoptr(AdwDialog) dialog = data;
  EditPane *pane = g_object_get_data(G_OBJECT(dialog), EDIT_PANE);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *review_id = NULL, *review_body = NULL, *review_media = NULL;
  guint attachments = 0;
  g_autoptr(GhNip29Op) op = gh_buzz_workspace_save_edit_finish(result, &review_id, &review_body,
                                                              &attachments, &review_media, &error);
  if (pane->closed)
    return;
  if (op) {
    g_set_object(&pane->op, op);
    g_signal_connect_object(op, "notify::result", G_CALLBACK(op_changed), dialog, 0);
    op_changed(op, NULL, dialog);
  } else if (review_body && !error) {
    g_free(pane->expected);
    pane->expected = g_steal_pointer(&review_id);
    gtk_check_button_set_active(pane->clear_media, FALSE);
    g_autofree gchar *review = g_strdup_printf(
      ngettext("The message changed on the relay. Review the current text and %u attachment before saving again.\n\n%s",
               "The message changed on the relay. Review the current text and %u attachments before saving again.\n\n%s",
               attachments), attachments, review_body);
    g_autofree gchar *with_media = g_strconcat(review, review_media, NULL);
    status(pane, with_media, FALSE);
    gtk_widget_grab_focus(GTK_WIDGET(pane->draft));
  } else {
    status(pane, _("Could not verify or save the edit. Your draft is unchanged."), FALSE);
  }
}

static void
save_clicked(GtkButton *button, AdwDialog *dialog)
{
  (void)button;
  EditPane *pane = g_object_get_data(G_OBJECT(dialog), EDIT_PANE);
  if (pane->closed || !gtk_widget_is_sensitive(pane->save))
    return;
  GtkTextBuffer *buffer = gtk_text_view_get_buffer(pane->draft);
  GtkTextIter start, end;
  gtk_text_buffer_get_bounds(buffer, &start, &end);
  g_autofree gchar *body = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
  if (strlen(body) > 64 * 1024) {
    status(pane, _("The replacement is too long."), FALSE);
    return;
  }
  g_clear_object(&pane->op);
  status(pane, _("Checking the latest version…"), TRUE);
  gh_buzz_workspace_save_edit_async(pane->workspace, pane->room, pane->target, pane->expected,
    body, gtk_check_button_get_active(pane->clear_media), pane->cancel, save_ready, g_object_ref(dialog));
}

static void
cancel_clicked(GtkButton *button, AdwDialog *dialog)
{
  (void)button;
  adw_dialog_close(dialog);
}

static void
access_changed(GObject *source, GParamSpec *pspec, AdwDialog *dialog)
{
  (void)source;
  (void)pspec;
  EditPane *pane = g_object_get_data(G_OBJECT(dialog), EDIT_PANE);
  if (!gh_nip29_room_get_buzz_access(pane->room) || gh_nip29_room_get_buzz_read_only(pane->room)) {
    gh_buzz_edit_ui_cancel(dialog);
    gh_dialog_force_close(dialog);
  }
}

AdwDialog *
gh_buzz_edit_ui_new(GhBuzzWorkspace *workspace, GhNip29Room *room, GhMessage *message)
{
  AdwDialog *dialog = adw_dialog_new();
  adw_dialog_set_title(dialog, _("Edit Message"));
  adw_dialog_set_content_width(dialog, 420);
  adw_dialog_set_content_height(dialog, 340);
  EditPane *pane = g_new0(EditPane, 1);
  pane->workspace = g_object_ref(workspace);
  pane->room = g_object_ref(room);
  pane->target = g_strdup(gh_message_get_rumor_id(message));
  pane->expected = g_strdup(gh_message_get_buzz_edit_id(message));
  pane->cancel = g_cancellable_new();
  g_object_set_data_full(G_OBJECT(dialog), EDIT_PANE, pane, edit_pane_free);
  AdwToolbarView *toolbar = ADW_TOOLBAR_VIEW(adw_toolbar_view_new());
  AdwHeaderBar *header = ADW_HEADER_BAR(adw_header_bar_new());
  adw_header_bar_set_show_start_title_buttons(header, FALSE);
  adw_header_bar_set_show_end_title_buttons(header, FALSE);
  adw_header_bar_set_title_widget(header, gtk_label_new(NULL));
  GtkWidget *cancel = gtk_button_new_with_mnemonic(_("_Cancel"));
  pane->save = gtk_button_new_with_mnemonic(_("_Save Changes"));
  gtk_widget_add_css_class(pane->save, "suggested-action");
  adw_header_bar_pack_start(header, cancel);
  adw_header_bar_pack_end(header, pane->save);
  adw_toolbar_view_add_top_bar(toolbar, GTK_WIDGET(header));
  GtkWidget *scroll = gtk_scrolled_window_new();
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_margin_start(box, 12);
  gtk_widget_set_margin_end(box, 12);
  gtk_widget_set_margin_top(box, 12);
  gtk_widget_set_margin_bottom(box, 12);
  GtkWidget *title = gtk_label_new(_("Edit Message"));
  gtk_widget_add_css_class(title, "title-3");
  gtk_box_append(GTK_BOX(box), title);
  pane->draft = GTK_TEXT_VIEW(gtk_text_view_new());
  gtk_widget_set_name(GTK_WIDGET(pane->draft), "edit_draft");
  gtk_text_view_set_wrap_mode(pane->draft, GTK_WRAP_WORD_CHAR);
  gtk_widget_set_vexpand(GTK_WIDGET(pane->draft), TRUE);
  gtk_widget_set_size_request(GTK_WIDGET(pane->draft), -1, 64);
  gtk_accessible_update_property(GTK_ACCESSIBLE(pane->draft), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                 _("Replacement text"), -1);
  gtk_text_buffer_set_text(gtk_text_view_get_buffer(pane->draft), gh_message_get_content(message), -1);
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(pane->draft));
  pane->clear_media = GTK_CHECK_BUTTON(gtk_check_button_new_with_mnemonic(_("_Remove Attachments")));
  gtk_widget_set_name(GTK_WIDGET(pane->clear_media), "edit_remove_attachments");
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(pane->clear_media));
  pane->status = GTK_LABEL(gtk_label_new(NULL));
  gtk_widget_set_name(GTK_WIDGET(pane->status), "edit_status");
  gtk_label_set_wrap(pane->status, TRUE);
  gtk_label_set_wrap_mode(pane->status, PANGO_WRAP_WORD_CHAR);
  gtk_label_set_xalign(pane->status, 0);
  gtk_label_set_selectable(pane->status, TRUE);
  gtk_widget_set_visible(GTK_WIDGET(pane->status), FALSE);
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(pane->status));
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), box);
  adw_toolbar_view_set_content(toolbar, scroll);
  adw_dialog_set_child(dialog, GTK_WIDGET(toolbar));
  g_signal_connect(cancel, "clicked", G_CALLBACK(cancel_clicked), dialog);
  g_signal_connect(pane->save, "clicked", G_CALLBACK(save_clicked), dialog);
  g_signal_connect(dialog, "closed", G_CALLBACK(gh_buzz_edit_ui_cancel), NULL);
  g_signal_connect_object(room, "notify::buzz-access", G_CALLBACK(access_changed), dialog, 0);
  g_signal_connect_object(room, "notify::buzz-read-only", G_CALLBACK(access_changed), dialog, 0);
  adw_dialog_set_focus(dialog, GTK_WIDGET(pane->draft));
  return dialog;
}
