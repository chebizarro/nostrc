#include "gh-buzz-media-ui.h"
#include "gh-buzz-media.h"
#include "gh-attachment-path.h"
#include "gh-composer.h"
#include "gh-window.h"

#include <glib/gi18n.h>

#define UPLOAD_PENDING "gh-buzz-upload-pending"

typedef struct {
  GWeakRef anchor, window, progress;
  GhBuzzMedia *media;
  GhBuzzWorkspace *workspace;
  GhNip29Room *room;
  GCancellable *scope, *cancel;
  GObject *draft;
  gulong scope_id, draft_id, access_id, ready_id, read_only_id, projection_id;
  gchar *text, *root, *parent, *id;
  gboolean broadcast;
  guint index;
  GFile *file;
} Job;

static void cancel_forward(GCancellable *source, GCancellable *cancel)
{
  (void)source;
  g_cancellable_cancel(cancel);
}

static void cancel_changed(GObject *object, GParamSpec *property, GCancellable *cancel)
{
  (void)object;
  (void)property;
  g_cancellable_cancel(cancel);
}

static Job *
job_new(GtkWidget *anchor, GhBuzzWorkspace *workspace, GhNip29Room *room, GCancellable *scope)
{
  GtkRoot *window = gtk_widget_get_root(anchor);
  if (!GH_IS_WINDOW(window) || !scope || g_cancellable_is_cancelled(scope))
    return NULL;
  GhBuzzMedia *media = gh_buzz_workspace_dup_media(workspace);
  if (!media || !gh_nip29_room_get_buzz_access(room)) {
    g_clear_object(&media);
    return NULL;
  }
  Job *job = g_new0(Job, 1);
  job->media = media;
  job->workspace = g_object_ref(workspace);
  job->room = g_object_ref(room);
  job->scope = g_object_ref(scope);
  job->cancel = g_cancellable_new();
  job->scope_id = g_cancellable_connect(scope, G_CALLBACK(cancel_forward), job->cancel, NULL);
  job->access_id = g_signal_connect_swapped(room, "notify::buzz-access", G_CALLBACK(g_cancellable_cancel), job->cancel);
  job->ready_id = g_signal_connect_swapped(workspace, "notify::state", G_CALLBACK(g_cancellable_cancel), job->cancel);
  g_weak_ref_init(&job->anchor, anchor);
  g_weak_ref_init(&job->window, window);
  g_weak_ref_init(&job->progress, NULL);
  return job;
}

static void
job_free(Job *job)
{
  g_autoptr(GtkWidget) anchor = g_weak_ref_get(&job->anchor);
  if (anchor && g_object_get_data(G_OBJECT(anchor), UPLOAD_PENDING) == job)
    g_object_set_data(G_OBJECT(anchor), UPLOAD_PENDING, NULL);
  if (job->scope_id)
    g_cancellable_disconnect(job->scope, job->scope_id);
  if (job->draft_id)
    g_signal_handler_disconnect(job->draft, job->draft_id);
  if (job->read_only_id)
    g_signal_handler_disconnect(job->room, job->read_only_id);
  if (job->projection_id)
    g_signal_handler_disconnect(job->room, job->projection_id);
  g_signal_handler_disconnect(job->room, job->access_id);
  g_signal_handler_disconnect(job->workspace, job->ready_id);
  g_weak_ref_clear(&job->anchor);
  g_weak_ref_clear(&job->window);
  g_weak_ref_clear(&job->progress);
  g_clear_object(&job->draft);
  g_clear_object(&job->file);
  g_object_unref(job->scope);
  g_object_unref(job->cancel);
  g_object_unref(job->media);
  g_object_unref(job->room);
  g_object_unref(job->workspace);
  g_free(job->text);
  g_free(job->root);
  g_free(job->parent);
  g_free(job->id);
  g_free(job);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Job, job_free)

static void
notify(Job *job, const gchar *text)
{
  g_autoptr(GhWindow) window = g_weak_ref_get(&job->window);
  if (window && !g_cancellable_is_cancelled(job->scope))
    adw_toast_overlay_add_toast(gh_window_get_toasts(window), adw_toast_new(text));
}

static const gchar *
transfer_error(const GError *error)
{
  if (g_error_matches(error, GH_NET_HTTP_ERROR, 503))
    return _("The workspace is temporarily unavailable. Try again.");
  if (g_error_matches(error, GH_NET_HTTP_ERROR, 413) ||
      g_error_matches(error, G_IO_ERROR, G_IO_ERROR_MESSAGE_TOO_LARGE))
    return _("File is too large for this workspace");
  if (g_error_matches(error, GH_NET_HTTP_ERROR, 401) ||
      g_error_matches(error, GH_NET_HTTP_ERROR, 403) ||
      g_error_matches(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED))
    return _("Attachment transfer is not allowed");
  return _("Attachment unavailable");
}

static void
cancel_transfer(AdwAlertDialog *dialog, const gchar *response, GCancellable *cancel)
{
  (void)dialog;
  (void)response;
  g_cancellable_cancel(cancel);
}

static void
show_progress(Job *job, GtkWidget *anchor, const gchar *title)
{
  AdwAlertDialog *progress = ADW_ALERT_DIALOG(adw_alert_dialog_new(title, NULL));
  adw_alert_dialog_add_response(progress, "cancel", _("_Cancel"));
  adw_alert_dialog_set_close_response(progress, "cancel");
  g_signal_connect_object(progress, "response", G_CALLBACK(cancel_transfer), job->cancel, 0);
  g_weak_ref_set(&job->progress, progress);
  adw_dialog_present(ADW_DIALOG(progress), anchor);
}

static gboolean
close_mapped_progress(gpointer data)
{
  AdwDialog *dialog = data;
  if (gtk_widget_get_root(GTK_WIDGET(dialog)))
    adw_dialog_force_close(dialog);
  return G_SOURCE_REMOVE;
}

static void
progress_mapped(GtkWidget *content, AdwDialog *dialog)
{
  /* Leave the sheet's opening call stack before closing it. */
  g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, close_mapped_progress,
                  g_object_ref(dialog), g_object_unref);
  g_signal_handlers_disconnect_by_func(content, progress_mapped, dialog);
}

static void
close_progress(Job *job)
{
  g_autoptr(AdwAlertDialog) progress = g_weak_ref_get(&job->progress);
  if (!progress)
    return;

  g_signal_handlers_disconnect_by_func(progress, cancel_transfer, job->cancel);
  GtkWidget *content = adw_dialog_get_child(ADW_DIALOG(progress));
  /* A fast transfer can finish before libadwaita 1.5 opens its sheet.
   * Closing an unopened sheet does nothing; dismiss it once it maps. */
  if (gtk_widget_get_mapped(content))
    adw_dialog_force_close(ADW_DIALOG(progress));
  else if (gtk_widget_get_root(GTK_WIDGET(progress)))
    g_signal_connect_object(content, "map", G_CALLBACK(progress_mapped), progress, 0);
}

typedef struct { GWeakRef window; GCancellable *scope; } SendNotice;

static void
send_notice_free(gpointer data, GClosure *closure)
{
  (void)closure;
  SendNotice *notice = data;
  g_weak_ref_clear(&notice->window);
  g_object_unref(notice->scope);
  g_free(notice);
}

static void
send_result(GhNip29Op *op, GParamSpec *property, SendNotice *notice)
{
  (void)property;
  GhNip29OpResult result = gh_nip29_op_get_result(op);
  if (!gh_nip29_op_result_is_final(result))
    return;
  g_autoptr(GhWindow) window = g_weak_ref_get(&notice->window);
  if (window && !g_cancellable_is_cancelled(notice->scope) &&
      result != GH_NIP29_OP_ACCEPTED && result != GH_NIP29_OP_DUPLICATE)
    adw_toast_overlay_add_toast(gh_window_get_toasts(window), adw_toast_new(
      _("Message not confirmed. The file may still be on the workspace relay.")));
  g_signal_handlers_disconnect_by_func(op, send_result, notice);
}

static void
upload_done(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Job) job = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GhBuzzMediaDescriptor) descriptor = gh_buzz_media_upload_finish(GH_BUZZ_MEDIA(source), result, &error);
  close_progress(job);
  if (!descriptor) {
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      notify(job, _("Message not sent. The file may still be on the workspace relay."));
    else
      notify(job, transfer_error(error));
    return;
  }
  g_autoptr(GtkWidget) editor = g_weak_ref_get(&job->anchor);
  g_autoptr(GhNip29Op) op = NULL;
  if (editor && !g_cancellable_is_cancelled(job->cancel)) {
    NostrTag *tag = gh_buzz_media_descriptor_imeta(descriptor);
    op = gh_nip29_room_send_buzz_media(job->room, job->root, job->parent, job->text, job->broadcast, tag, NULL);
    nostr_tag_free(tag);
  }
  if (!op) {
    notify(job, _("File uploaded, but the message could not be queued. The file remains on the workspace relay."));
    return;
  }
  if (GH_IS_COMPOSER(editor)) {
    gh_composer_set_text(GH_COMPOSER(editor), "");
    g_signal_emit_by_name(editor, "draft-changed", "");
  } else {
    gtk_editable_set_text(GTK_EDITABLE(editor), "");
  }
  notify(job, _("Message queued"));
  SendNotice *notice = g_new0(SendNotice, 1);
  g_autoptr(GhWindow) window = g_weak_ref_get(&job->window);
  g_weak_ref_init(&notice->window, window);
  notice->scope = g_object_ref(job->scope);
  g_signal_connect_data(op, "notify::result", G_CALLBACK(send_result), notice, send_notice_free, 0);
  send_result(op, NULL, notice);
}

static void
upload_confirmed(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Job) job = data;
  const gchar *response = adw_alert_dialog_choose_finish(ADW_ALERT_DIALOG(source), result);
  g_autoptr(GtkWidget) editor = g_weak_ref_get(&job->anchor);
  if (g_strcmp0(response, "upload") || !editor || g_cancellable_is_cancelled(job->cancel))
    return;
  show_progress(job, editor, _("Uploading Attachment"));
  Job *pending = g_steal_pointer(&job);
  gh_buzz_media_upload_async(pending->media, pending->room, pending->file, pending->cancel, upload_done, pending);
}

static void
confirm_file(Job *data)
{
  g_autoptr(Job) job = data;
  g_autoptr(GtkWidget) editor = g_weak_ref_get(&job->anchor);
  if (!job->file || !editor || g_cancellable_is_cancelled(job->cancel))
    return;
  g_autofree gchar *name = g_file_get_basename(job->file);
  g_autofree gchar *display = g_utf8_make_valid(name ? name : "", -1);
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(_("Send Workspace Attachment?"), NULL));
  adw_alert_dialog_format_body(dialog,
    _("“%s” and your account signature will be sent to %s. The relay stores the file unencrypted and may keep it even if the message isn’t sent."),
    display, gh_buzz_workspace_get_relay_url(job->workspace));
  adw_alert_dialog_add_responses(dialog, "cancel", _("_Cancel"), "upload", _("_Upload and Send"), NULL);
  adw_alert_dialog_set_close_response(dialog, "cancel");
  adw_alert_dialog_set_default_response(dialog, "cancel");
  Job *pending = g_steal_pointer(&job);
  adw_alert_dialog_choose(dialog, editor, pending->cancel, upload_confirmed, pending);
}

static void
upload_picked(GObject *source, GAsyncResult *result, gpointer data)
{
  Job *job = data;
  job->file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, NULL);
  confirm_file(job);
}

void
gh_buzz_media_ui_attach(GtkWidget *editor, GFile *dropped, GhBuzzWorkspace *workspace, GhNip29Room *room,
                        const gchar *root, const gchar *parent, gboolean broadcast, GCancellable *scope)
{
  if (g_object_get_data(G_OBJECT(editor), UPLOAD_PENDING) || gh_nip29_room_get_buzz_read_only(room) ||
      (GH_IS_COMPOSER(editor) && gh_composer_get_too_long(GH_COMPOSER(editor))))
    return;
  g_autoptr(Job) job = job_new(editor, workspace, room, scope);
  if (!job)
    return;
  if (GH_IS_COMPOSER(editor)) {
    GhComposer *composer = GH_COMPOSER(editor);
    job->text = gh_composer_dup_text(composer);
    job->draft = G_OBJECT(g_object_ref(gtk_text_view_get_buffer(gh_composer_get_text_view(composer))));
  } else {
    job->text = g_strdup(gtk_editable_get_text(GTK_EDITABLE(editor)));
    job->draft = g_object_ref(G_OBJECT(editor));
  }
  job->draft_id = g_signal_connect_swapped(job->draft, "changed", G_CALLBACK(g_cancellable_cancel), job->cancel);
  job->read_only_id = g_signal_connect(room, "notify::buzz-read-only", G_CALLBACK(cancel_changed), job->cancel);
  job->root = g_strdup(root);
  job->parent = g_strdup(parent);
  job->broadcast = broadcast;
  g_object_set_data(G_OBJECT(editor), UPLOAD_PENDING, job);
  if (dropped) {
    job->file = g_object_ref(dropped);
    confirm_file(g_steal_pointer(&job));
    return;
  }
  g_autoptr(GtkFileDialog) picker = gtk_file_dialog_new();
  gtk_file_dialog_set_title(picker, _("Choose an Attachment"));
  Job *pending = g_steal_pointer(&job);
  gtk_file_dialog_open(picker, GTK_WINDOW(gtk_widget_get_root(editor)), pending->cancel, upload_picked, pending);
}

static void
open_saved(AdwToast *toast, GhWindow *window)
{
  GFile *file = g_object_get_data(G_OBJECT(toast), "saved-attachment");
  g_autoptr(GtkFileLauncher) launcher = gtk_file_launcher_new(file);
  gtk_file_launcher_launch(launcher, GTK_WINDOW(window), NULL, NULL, NULL);
}

static void
saved(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Job) job = data;
  g_autoptr(GError) error = NULL;
  if (!g_file_replace_contents_finish(G_FILE(source), result, NULL, &error)) {
    if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      notify(job, _("Could not save attachment"));
    return;
  }
  g_autoptr(GhWindow) window = g_weak_ref_get(&job->window);
  if (!window || g_cancellable_is_cancelled(job->cancel))
    return;
  AdwToast *toast = adw_toast_new(_("Attachment saved"));
  adw_toast_set_button_label(toast, _("Open"));
  g_object_set_data_full(G_OBJECT(toast), "saved-attachment", g_object_ref(source), g_object_unref);
  g_signal_connect_object(toast, "button-clicked", G_CALLBACK(open_saved), window, 0);
  adw_toast_overlay_add_toast(gh_window_get_toasts(window), toast);
}

static void
downloaded(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Job) job = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) bytes = gh_buzz_media_download_finish(GH_BUZZ_MEDIA(source), result, &error);
  close_progress(job);
  if (!bytes) {
    if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      notify(job, transfer_error(error));
    return;
  }
  Job *pending = g_steal_pointer(&job);
  g_file_replace_contents_bytes_async(pending->file, bytes, NULL, FALSE,
    G_FILE_CREATE_PRIVATE | G_FILE_CREATE_REPLACE_DESTINATION, pending->cancel, saved, pending);
}

static void
save_picked(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Job) job = data;
  job->file = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(source), result, NULL);
  g_autoptr(GtkWidget) anchor = g_weak_ref_get(&job->anchor);
  if (!job->file || !anchor || g_cancellable_is_cancelled(job->cancel))
    return;
  g_autofree gchar *path = g_file_is_native(job->file) ? g_file_get_path(job->file) : NULL;
  g_autofree gchar *parent = path ? g_path_get_dirname(path) : NULL;
  if (!path || gh_attachment_path_on_remote_mount(path) || gh_attachment_path_on_remote_mount(parent)) {
    notify(job, _("Choose a save location on this device"));
    return;
  }
  show_progress(job, anchor, _("Downloading Attachment"));
  Job *pending = g_steal_pointer(&job);
  gh_buzz_media_download_async(pending->media, pending->room, pending->id, pending->index, pending->cancel,
                              downloaded, pending);
}

void
gh_buzz_media_ui_save(GtkWidget *anchor, GhBuzzWorkspace *workspace, GhNip29Room *room,
                     const gchar *id, guint index, GCancellable *scope)
{
  g_autoptr(Job) job = job_new(anchor, workspace, room, scope);
  if (!job)
    return;
  job->id = g_strdup(id);
  job->index = index;
  job->projection_id = g_signal_connect_swapped(room, "buzz-projection-changed", G_CALLBACK(g_cancellable_cancel), job->cancel);
  g_autoptr(GtkFileDialog) picker = gtk_file_dialog_new();
  gtk_file_dialog_set_title(picker, _("Save Attachment"));
  gtk_file_dialog_set_initial_name(picker, _("Attachment"));
  Job *pending = g_steal_pointer(&job);
  gtk_file_dialog_save(picker, GTK_WINDOW(gtk_widget_get_root(anchor)), pending->cancel, save_picked, pending);
}
