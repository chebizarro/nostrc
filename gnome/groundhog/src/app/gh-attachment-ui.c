#include "../ui/gh-dialog-close.h"
#include "gh-attachment-ui.h"
#include "gh-test-async-control.h"

#include "gh-attachment-card.h"
#include "gh-composer.h"
#include "gh-conversation-view.h"
#include "gh-nip17-envelope.h"
#if GROUNDHOG_HAVE_MLS_UI
#include "gh-mls-service.h"
#include "gh-mls-imeta.h"
#endif
#include "gh-outbox.h"
#include "gh-preferences-dialog.h"

#ifdef GROUNDHOG_HAVE_VOICE
#include "gh-voice-bubble.h"
#include "gh-voice-meta.h"
#include "gh-voice-recorder.h"
#endif

#include <glib/gi18n.h>
#include <string.h>

#define ATTACHMENT_UI_DATA "groundhog-attachment-ui"

typedef struct {
  GhAttachmentPrepared *prepared;
  gchar *name;
} OfferedFile;

static void
offered_file_free(gpointer data)
{
  OfferedFile *file = data;
  gh_attachment_prepared_free(file->prepared);
  g_free(file->name);
  g_free(file);
}

/* The selection being offered in the sheet. */
typedef struct {
  GhAttachmentSheet *sheet;       /* a reference */
  GPtrArray *files;               /* OfferedFile, in selection order */
  GStrv recipients;               /* the shown conversation's, at the offer */
  GhConversation *group;          /* or an encrypted group (W25): a reference */
  GStrv chosen_servers;           /* this sheet's first-use choice, independent of settings */
  GStrv policy_servers;           /* non-NULL: the group's read-only 0x800b endpoints */
  GCancellable *upload;           /* while uploading */
  gchar *consent_server;          /* the server that asked for a known account */
} Offer;

typedef struct {
  GtkWidget *window;          /* not owned: the struct is the window's data */
  GhComposer *composer;       /* template children of the window */
  GhConversationView *view;
  GhAccountStore *store;
  GhConversationStore *model;
  GhAttachments *attachments;
  GSettings *settings;
  GHashTable *auto_transfers; /* refs to automatic downloads still in flight */
  gboolean allow_onion;
  gboolean destroyed;         /* the window went: nothing more is shown */
  GCancellable *loading;      /* reading a chosen file */
  Offer *offer;
  GhAttachmentUiSaveTarget save_target;
  gpointer save_data;
  gchar *last_toast;
  GhAttachmentUiGroups groups;  /* groups.can_send NULL: none */
  gpointer groups_data;
  GDestroyNotify groups_destroy;
  GObject *watched;             /* groups.watch's object for the shown conversation */
  gulong watched_handler;
#ifdef GROUNDHOG_HAVE_VOICE
  GhVoiceRecorder *recorder;    /* W27: active voice recording, or NULL */
  gulong recorder_level_handler;
  gulong recorder_tick_handler;
  gulong recorder_state_handler;
#endif
} GhAttachmentUi;

static void close_offer(GhAttachmentUi *ui);
static void on_state_source(GtkWidget *window);
static void cancel_auto_downloads(GhAttachmentUi *ui, gboolean groups_only);

static GhAttachmentUi *
ui_of(GtkWidget *window)
{
  GhAttachmentUi *ui = window ? g_object_get_data(G_OBJECT(window), ATTACHMENT_UI_DATA) : NULL;
  return ui && !ui->destroyed ? ui : NULL;
}

static void
offer_free(Offer *offer)
{
  if (offer->upload)
    g_cancellable_cancel(offer->upload);
  g_clear_object(&offer->upload);
  g_clear_object(&offer->sheet);
  g_ptr_array_unref(offer->files);
  g_strfreev(offer->recipients);
  g_clear_object(&offer->group);
  g_strfreev(offer->chosen_servers);
  g_strfreev(offer->policy_servers);
  g_free(offer->consent_server);
  g_free(offer);
}

/* Follows object's "notify" (NULL: none) for the attach button, the
 * handler the window's (g_signal_connect_object(): it ends with the window
 * too). */
static void
watch(GhAttachmentUi *ui, GObject *object)
{
  if (ui->watched == object)
    return;
  /* The window going may have ended the handler already. */
  if (ui->watched && ui->watched_handler &&
      g_signal_handler_is_connected(ui->watched, ui->watched_handler))
    g_signal_handler_disconnect(ui->watched, ui->watched_handler);
  ui->watched_handler = 0;
  g_clear_object(&ui->watched);
  if (!object)
    return;
  ui->watched = g_object_ref(object);
  ui->watched_handler = g_signal_connect_object(object, "notify", G_CALLBACK(on_state_source),
                                                ui->window, G_CONNECT_SWAPPED);
}

static void
ui_free(gpointer data)
{
  GhAttachmentUi *ui = data;
  watch(ui, NULL);
  cancel_auto_downloads(ui, FALSE);
  g_clear_pointer(&ui->auto_transfers, g_hash_table_unref);
  if (ui->loading)
    g_cancellable_cancel(ui->loading);
  g_clear_object(&ui->loading);
  g_clear_pointer(&ui->offer, offer_free);
#ifdef GROUNDHOG_HAVE_VOICE
  if (ui->recorder) {
    gh_voice_recorder_cancel(ui->recorder);
    g_clear_signal_handler(&ui->recorder_level_handler, ui->recorder);
    g_clear_signal_handler(&ui->recorder_tick_handler, ui->recorder);
    g_clear_signal_handler(&ui->recorder_state_handler, ui->recorder);
    g_clear_object(&ui->recorder);
  }
#endif
  g_clear_object(&ui->store);
  g_clear_object(&ui->model);
  g_clear_object(&ui->attachments);
  g_clear_object(&ui->settings);
  g_free(ui->last_toast);
  if (ui->groups_destroy)
    ui->groups_destroy(ui->groups_data);
  g_free(ui);
}

static void
toast(GhAttachmentUi *ui, const gchar *text)
{
  g_free(ui->last_toast);
  ui->last_toast = g_strdup(text);
  adw_toast_overlay_add_toast(gh_window_get_toasts(GH_WINDOW(ui->window)), adw_toast_new(text));
}

/* ---- where a file can go ------------------------------------------------------------- */

/* The shown conversation's other participants, one or a NIP-17 room of up
 * to GH_NIP17_MAX_SEND_RECIPIENTS, or the account itself in a note to self;
 * NULL for a relay group (a file there would be public: charter §6 scope)
 * or a room too large to send to (as gh-send-ui.c). */
static GStrv
recipients_of(GhAttachmentUi *ui, GhConversation *conversation)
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

static GhOutbox *
outbox_of(GhAttachmentUi *ui)
{
  GhAccountStoreState state = gh_account_store_get_state(ui->store);
  GObject *object = state == GH_ACCOUNT_STORE_OPEN || state == GH_ACCOUNT_STORE_EPHEMERAL
                      ? gh_account_store_get_outbox(ui->store) : NULL;
  return GH_IS_OUTBOX(object) ? GH_OUTBOX(object) : NULL;
}

/* The shown conversation when it is an encrypted group files can go to now
 * (W25), else NULL. */
static GhConversation *
group_of(GhAttachmentUi *ui, GhConversation *conversation)
{
  if (!conversation || !ui->groups.can_send ||
      gh_conversation_get_backend(conversation) != GH_CONVERSATION_BACKEND_MLS ||
      !gh_attachments_get_client(ui->attachments))
    return NULL;
  return ui->groups.can_send(conversation, ui->groups_data) ? conversation : NULL;
}

/* The attach button shows only where a file can be sent right now. */
static void
update_can_attach(GhAttachmentUi *ui)
{
  GhConversation *conversation = gh_conversation_view_get_conversation(ui->view);
  watch(ui, ui->groups.watch && conversation &&
              gh_conversation_get_backend(conversation) == GH_CONVERSATION_BACKEND_MLS
              ? ui->groups.watch(conversation, ui->groups_data) : NULL);
  g_auto(GStrv) recipients = recipients_of(ui, conversation);
  gboolean can = (recipients && outbox_of(ui) && gh_attachments_get_client(ui->attachments)) ||
                 group_of(ui, conversation);
  gh_composer_set_can_attach(ui->composer, can);
#ifdef GROUNDHOG_HAVE_VOICE
  /* Gate the mic button on sendability (finding 7). */
  gh_composer_set_can_record_voice(ui->composer, can);
#endif
}

static GStrv
servers(GhAttachmentUi *ui)
{
  GhBlossomClient *client = gh_attachments_get_client(ui->attachments);
  g_auto(GStrv) list = client ? gh_blossom_client_dup_account_servers(client) : NULL;
  g_autoptr(GStrvBuilder) usable = g_strv_builder_new();
  for (guint i = 0; list && list[i]; i++) {
    g_autofree gchar *url = gh_blossom_client_normalize_server(list[i], NULL);
    if (url) g_strv_builder_add(usable, url);
  }
  return g_strv_builder_end(usable);
}

static GStrv
offer_servers(GhAttachmentUi *ui, Offer *offer)
{
  if (offer->policy_servers)
    return g_strdupv(offer->policy_servers);
  return offer->chosen_servers ? g_strdupv(offer->chosen_servers) : servers(ui);
}

/* ---- the sheet's copy -------------------------------------------------------------- */

static gchar *
host_of(const gchar *url)
{
  g_autofree gchar *host = NULL;
  g_autofree gchar *normalized = gh_blossom_client_normalize_server(url, &host);
  return normalized ? g_steal_pointer(&host) : NULL;
}

#define HOUR_S (G_GINT64_CONSTANT(3600))
#define DAY_S  (24 * HOUR_S)
#define WEEK_S (7 * DAY_S)

static gchar *
describe_timer(gint64 seconds)
{
  if (seconds % WEEK_S == 0) {
    gulong weeks = (gulong)(seconds / WEEK_S);
    return g_strdup_printf(g_dngettext(NULL, "%lu week", "%lu weeks", weeks), weeks);
  }
  if (seconds % DAY_S == 0) {
    gulong days = (gulong)(seconds / DAY_S);
    return g_strdup_printf(g_dngettext(NULL, "%lu day", "%lu days", days), days);
  }
  gulong hours = (gulong)((seconds + HOUR_S - 1) / HOUR_S);
  return g_strdup_printf(g_dngettext(NULL, "%lu hour", "%lu hours", hours), hours);
}

/* What the first server learns in the current network mode, and what
 * outlives a disappearing message (charter §2.2 "Attachment server"). */
static void
update_notes(GhAttachmentUi *ui)
{
  if (!ui->offer)
    return;
  g_auto(GStrv) list = offer_servers(ui, ui->offer);
  g_autofree gchar *host = list[0] ? host_of(list[0]) : NULL;
  g_autofree gchar *destinations = g_strjoinv(", ", list);
  gboolean tor = gh_attachments_get_tor(ui->attachments);
  g_autofree gchar *server_note = NULL;
  gboolean batch = ui->offer->files->len > 1;
  if (ui->offer->policy_servers && !list[0])
    server_note = g_strdup(_("This group's media policy names no verified Blossom server. "
                             "Ask an admin to update it in Group Info."));
  else if (ui->offer->policy_servers) {
    g_autofree gchar *named = g_strjoinv(", ", list);
    server_note = g_strdup_printf(
      tor ? _("This group's media policy selects these attachment servers: %s. The accepting "
              "server keeps the encrypted file and can see its size and upload time, but not "
              "your IP address or what the file contains. Only an admin can change the "
              "servers in Group Info.")
          : _("This group's media policy selects these attachment servers: %s. The accepting "
              "server keeps the encrypted file and can see its size, upload time and your IP "
              "address, but not what the file contains. Only an admin can change the servers "
              "in Group Info."), named);
  } else if (!host)
    server_note = g_strdup("");
  else if (tor)
    server_note = g_strdup_printf(
      _("The file is encrypted on this device, then tried on these servers in order through Tor: %s. The accepting server keeps "
        "the encrypted file and can see its size and when it's uploaded, but not your IP address "
        "or what the file contains."), destinations);
  else
    server_note = g_strdup_printf(
      _("The file is encrypted on this device, then tried on these servers in order: %s. The accepting server keeps the "
        "encrypted file and can see its size, when it's uploaded and your IP address, but not "
        "what the file contains."), destinations);
  if (batch && host) {
    g_free(server_note);
    if (ui->offer->policy_servers)
      server_note = g_strdup_printf(
        tor ? _("This group's media policy selects these attachment servers: %s. Each accepting "
                "server keeps the encrypted files and sees their sizes and upload times, but not "
                "your IP address or what the files contain. Only an admin can change the servers "
                "in Group Info.")
            : _("This group's media policy selects these attachment servers: %s. Each accepting "
                "server keeps the encrypted files and sees their sizes, upload times and your IP "
                "address, but not what the files contain. Only an admin can change the servers "
                "in Group Info."), destinations);
    else
      server_note = g_strdup_printf(
        tor ? _("Files are encrypted on this device, then tried on these servers in order through "
                "Tor: %s. Each accepting server keeps the encrypted files and sees their sizes "
                "and upload times, but not your IP address or what the files contain.")
            : _("Files are encrypted on this device, then tried on these servers in order: %s. "
                "Each accepting server keeps the encrypted files and sees their sizes, upload times "
                "and your IP address, but not what the files contain."), destinations);
  }
  for (guint i = 0; list[i]; i++) {
    if (gh_attachments_get_consent(ui->attachments, list[i])) {
      gchar *with_signing = g_strconcat(server_note, "\n\n",
        _("Uploads to servers you have approved are signed by your account, so those servers learn which files are yours."), NULL);
      g_free(server_note);
      server_note = with_signing;
      break;
    }
  }
  gint64 timer = gh_composer_get_disappearing_timer(ui->composer);
  g_autofree gchar *duration = timer > 0 ? describe_timer(timer) : NULL;
  g_autofree gchar *timer_note =
    duration ? g_strdup_printf(batch ? _("The message disappears after %s, but attachment servers "
                                         "keep the encrypted files until they delete them.")
                                    : _("The message disappears after %s, but the server keeps the "
                                        "encrypted file until it deletes it."), duration)
             : NULL;
  gh_attachment_sheet_set_notes(ui->offer->sheet, server_note, timer_note);
}

/* The policy the sheet disclosed is a consent snapshot. A Commit can replace
 * it while the sheet is open; never send to a host the user has not seen. */
static gboolean
refresh_changed_policy(GhAttachmentUi *ui, Offer *offer, gboolean force_notice)
{
  if (!offer->group || !ui->groups.dup_policy_servers)
    return FALSE;
  g_auto(GStrv) live = ui->groups.dup_policy_servers(offer->group, ui->groups_data);
  gboolean changed = (offer->policy_servers == NULL) != (live == NULL) ||
    (offer->policy_servers && live &&
     !g_strv_equal((const gchar *const *)offer->policy_servers,
                   (const gchar *const *)live));
  if (!changed && !force_notice)
    return FALSE;
  if (changed) {
    g_strfreev(offer->policy_servers);
    offer->policy_servers = g_steal_pointer(&live);
  }
  update_notes(ui);
  const gchar *notice = _("The group's file servers changed; review and send again.");
  g_auto(GStrv) list = offer_servers(ui, offer);
  if (list[0] || offer->policy_servers)
    gh_attachment_sheet_show_preview(offer->sheet, notice);
  else
    gh_attachment_sheet_show_servers(offer->sheet, notice);
  return TRUE;
}

/* ---- sending ------------------------------------------------------------------------ */

static void start_upload(GhAttachmentUi *ui);

typedef struct {
  GtkWidget *window;       /* a reference */
  GCancellable *upload;    /* which upload: the offer's, if it is still that */
} UploadOp;

/* The upload of the offer finished: consent, a server, an error, or the
 * message queued. */
static void
upload_done(GhAttachmentUi *ui, Offer *offer, const GhNip17File *file, gboolean group_sent,
            const gchar *server, const GError *upload_error)
{
  g_autofree gchar *host = server ? host_of(server) : NULL;
  if (!file && !group_sent) {
    if (g_error_matches(upload_error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
      gh_attachment_sheet_show_preview(offer->sheet, NULL);
#if GROUNDHOG_HAVE_MLS_UI
    } else if (g_error_matches(upload_error, GH_MLS_SERVICE_ERROR,
                               GH_MLS_SERVICE_ERROR_SERVERS_CHANGED) &&
               refresh_changed_policy(ui, offer, TRUE)) {
      /* An epoch retry found a new policy: the refreshed sheet needs Send. */
#endif
    } else if (g_error_matches(upload_error, GH_BLOSSOM_ERROR, GH_BLOSSOM_ERROR_AUTH_REQUIRED) &&
               server && !gh_attachments_get_consent(ui->attachments, server)) {
      /* Charter §6 step 4: the account signs only with this server's consent. */
      g_free(offer->consent_server);
      offer->consent_server = g_strdup(server);
      gh_attachment_sheet_show_consent(offer->sheet, host ? host : server);
    } else if (g_error_matches(upload_error, GH_BLOSSOM_ERROR, GH_BLOSSOM_ERROR_NO_SERVER)) {
      if (offer->policy_servers)
        gh_attachment_sheet_show_preview(offer->sheet,
          _("This group's media policy names no usable Blossom server. Ask an admin to update it "
            "in Group Info."));
      else
        gh_attachment_sheet_show_servers(offer->sheet, NULL);
    } else {
      /* The error names the server and may quote it: debug only (PD-10). */
      g_debug("Attachment: an upload failed: %s", upload_error->message);
      g_autofree gchar *text =
        offer->group ? ui->groups.describe(upload_error, host, ui->groups_data)
                     : gh_attachments_describe(ui->attachments, upload_error,
                                               GH_ATTACHMENTS_UPLOAD, host, NULL);
      gh_attachment_sheet_show_preview(offer->sheet, text);
    }
    return;
  }
  if (group_sent) {
    /* Stored and listed by the group's service; its card shows the file
     * from the encrypted cache. */
    close_offer(ui);
    return;
  }
  g_autoptr(GError) error = NULL;
  GhOutbox *outbox = outbox_of(ui);
  g_autoptr(GhOutboxItem) item =
    outbox ? gh_outbox_send_file_room(outbox, (const gchar *const *)offer->recipients, file,
                                      &error)
           : NULL;
  if (!item) {
    if (error)
      g_message("Groundhog could not queue a file: %s", error->message);
    gh_attachment_sheet_show_preview(
      offer->sheet,
      g_error_matches(error, GH_STORE_ERROR, GH_STORE_ERROR_FULL)
        ? _("Storage is full, so the file was uploaded but not sent.")
        : _("The file was uploaded, but it couldn't be queued for sending."));
    return;
  }
  /* T-enqueue committed: the send UI shows the message; its card shows the
   * file from the encrypted cache. */
  OfferedFile *chosen = g_ptr_array_index(offer->files, 0);
  gh_attachments_remember_sent(ui->attachments, gh_outbox_item_get_rumor_id(item), file,
                               chosen->prepared->plaintext);
  close_offer(ui);
}

static void
on_uploaded(GObject *source, GAsyncResult *result, gpointer data)
{
  if (gh_test_async_defer_result("media-attachment", "on_uploaded", source, result,
                                  on_uploaded, data))
    return;
  UploadOp *op = data;
  GhAttachmentUi *ui = ui_of(op->window);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *server = NULL;
  g_autoptr(GhNip17File) file =
    gh_attachments_upload_finish(GH_ATTACHMENTS(source), result, &server, &error);
  Offer *offer = ui ? ui->offer : NULL;
  /* Not when cancelled, closed or offered again meanwhile. */
  if (offer && offer->upload == op->upload) {
    if (file)
      gh_attachment_sheet_set_progress(offer->sheet, 1.0);
    g_clear_object(&offer->upload);
    upload_done(ui, offer, file, FALSE, server, error);
  }
  g_object_unref(op->upload);
  g_object_unref(op->window);
  g_free(op);
}

static void
on_group_sent(GObject *source, GAsyncResult *result, gpointer data)
{
  if (gh_test_async_defer_result("media-attachment", "on_group_sent", source, result,
                                  on_group_sent, data))
    return;
  UploadOp *op = data;
  (void)source;
  GhAttachmentUi *ui = ui_of(op->window);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *server = NULL;
  Offer *offer = ui ? ui->offer : NULL;
  if (offer && offer->upload == op->upload && ui->groups.send_finish) {
    gboolean sent = ui->groups.send_finish(result, &server, &error, ui->groups_data);
    if (sent)
      gh_attachment_sheet_set_progress(offer->sheet, 1.0);
    g_clear_object(&offer->upload);
    upload_done(ui, offer, NULL, sent, server, error);
  }
  g_object_unref(op->upload);
  g_object_unref(op->window);
  g_free(op);
}

static void
on_upload_progress(GObject *target, gdouble fraction)
{
  gh_attachment_sheet_set_progress(GH_ATTACHMENT_SHEET(target), fraction);
}

static void
start_upload(GhAttachmentUi *ui)
{
  Offer *offer = ui->offer;
  if (!offer || offer->upload)
    return;
  if (refresh_changed_policy(ui, offer, FALSE))
    return;
  g_auto(GStrv) list = offer_servers(ui, offer);
  if (!list[0]) {
    if (offer->policy_servers)
      gh_attachment_sheet_show_preview(offer->sheet,
        _("This group's media policy names no usable Blossom server. Ask an admin to update it "
          "in Group Info."));
    else
      gh_attachment_sheet_show_servers(offer->sheet, NULL);
    return;
  }
  g_autofree gchar *host = host_of(list[0]);
  g_autofree gchar *text = g_strdup_printf(_("Encrypting and uploading to %s…"),
                                           host ? host : list[0]);
  gh_attachment_sheet_show_sending(offer->sheet, text);
  offer->upload = g_cancellable_new();
  gh_blossom_client_observe_progress(offer->upload, G_OBJECT(offer->sheet), on_upload_progress);
  UploadOp *op = g_new0(UploadOp, 1);
  op->window = g_object_ref(ui->window);
  op->upload = g_object_ref(offer->upload);
  if (offer->group) {
    if (!ui->groups.send_async) {
      g_clear_object(&offer->upload);
      g_object_unref(op->upload);
      g_object_unref(op->window);
      g_free(op);
      gh_attachment_sheet_show_preview(offer->sheet,
                                       _("Files can't be sent in this conversation"));
      return;
    }
    g_autofree GhAttachmentInput *inputs = g_new(GhAttachmentInput, offer->files->len);
    for (guint i = 0; i < offer->files->len; i++) {
      OfferedFile *chosen = g_ptr_array_index(offer->files, i);
      inputs[i] = (GhAttachmentInput){ chosen->prepared->plaintext, chosen->name,
                                       chosen->prepared->mime };
    }
    const gchar *caption = gtk_editable_get_text(
      GTK_EDITABLE(gh_attachment_sheet_get_caption_entry(offer->sheet)));
    ui->groups.send_async(offer->group, inputs, offer->files->len, caption,
                          (const gchar *const *)list, offer->upload, on_group_sent, op,
                          ui->groups_data);
    return;
  }
  /* Bind the choice displayed by this sheet to this send, rather than
   * mutating the shared client while another transfer might be in flight. */
  OfferedFile *chosen = g_ptr_array_index(offer->files, 0);
  gh_attachments_upload_on_servers_async(ui->attachments, (const gchar *const *)list,
                                          chosen->prepared->plaintext, chosen->prepared->mime,
                                          offer->upload, on_uploaded, op);
}

/* ---- the sheet's signals ------------------------------------------------------------ */

static void
on_sheet_send(GhAttachmentSheet *sheet, GtkWidget *window)
{
  GhAttachmentUi *ui = ui_of(window);
  if (ui && ui->offer && ui->offer->sheet == sheet)
    start_upload(ui);
}

static void
on_sheet_server(GhAttachmentSheet *sheet, const gchar *text, GtkWidget *window)
{
  GhAttachmentUi *ui = ui_of(window);
  if (!ui || !ui->offer || ui->offer->sheet != sheet)
    return;
  if (ui->offer->policy_servers)
    return; /* A group's 0x800b endpoints cannot be replaced in this sheet. */
  g_autoptr(GError) error = NULL;
  g_autofree gchar *chosen = gh_preferences_normalize_server_url(text, ui->allow_onion, &error);
  if (!chosen) {
    gh_attachment_sheet_show_servers(sheet, error->message);
    return;
  }
  g_auto(GStrv) current = servers(ui);
  g_auto(GStrv) list = gh_preferences_server_list_add((const gchar *const *)current, chosen,
                                                      ui->allow_onion, &error);
  if (!list && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_EXISTS)) {
    gh_attachment_sheet_show_servers(sheet, error->message);
    return;
  }
  if (list && !gh_blossom_client_save_servers(gh_attachments_get_client(ui->attachments),
                                              (const gchar *const *)list, &error)) {
    gh_attachment_sheet_show_servers(sheet, error ? error->message : _("This setting can't be changed"));
    return;
  }
  /* The user selected this host for this offer. Persistence is for future
   * offers; a delayed settings write or an older client's list cannot undo
   * the current choice. Keep the remaining configured servers as fallbacks. */
  g_autoptr(GStrvBuilder) ordered = g_strv_builder_new();
  g_strv_builder_add(ordered, chosen);
  const gchar *const *configured = (const gchar *const *)(list ? list : current);
  for (guint i = 0; configured[i]; i++)
    if (g_strcmp0(configured[i], chosen) != 0)
      g_strv_builder_add(ordered, configured[i]);
  g_strfreev(ui->offer->chosen_servers);
  ui->offer->chosen_servers = g_strv_builder_end(ordered);
  update_notes(ui);
  gh_attachment_sheet_show_preview(sheet, NULL);
}

static void
on_sheet_consent(GhAttachmentSheet *sheet, GtkWidget *window)
{
  GhAttachmentUi *ui = ui_of(window);
  if (!ui || !ui->offer || ui->offer->sheet != sheet || !ui->offer->consent_server)
    return;
  g_autoptr(GError) error = NULL;
  if (!gh_attachments_set_consent(ui->attachments, ui->offer->consent_server, TRUE, &error)) {
    g_message("Groundhog could not keep an upload consent: %s", error->message);
    gh_attachment_sheet_show_preview(sheet, _("Your choice couldn't be saved, so nothing was "
                                              "uploaded."));
    return;
  }
  start_upload(ui);
}

/* Cancel while sending returns to the preview; "Don't Upload" closes. */
static void
on_sheet_cancel(GhAttachmentSheet *sheet, GtkWidget *window)
{
  GhAttachmentUi *ui = ui_of(window);
  if (!ui || !ui->offer || ui->offer->sheet != sheet)
    return;
  if (ui->offer->upload) {
    g_cancellable_cancel(ui->offer->upload);
    g_clear_object(&ui->offer->upload);
    gh_attachment_sheet_show_preview(sheet, NULL);
    return;
  }
  close_offer(ui);
}

static void
on_sheet_closed(GhAttachmentSheet *sheet, GtkWidget *window)
{
  GhAttachmentUi *ui = g_object_get_data(G_OBJECT(window), ATTACHMENT_UI_DATA);
  if (ui && ui->offer && ui->offer->sheet == sheet)
    g_clear_pointer(&ui->offer, offer_free); /* cancels an upload */
}

static void
close_offer(GhAttachmentUi *ui)
{
  if (!ui->offer)
    return;
  g_autoptr(GhAttachmentSheet) sheet = g_object_ref(ui->offer->sheet);
  gh_dialog_force_close(ADW_DIALOG(sheet)); /* "closed" frees the offer */
  g_clear_pointer(&ui->offer, offer_free);
}

/* ---- offering a file ---------------------------------------------------------------- */

static void
offer_prepared(GhAttachmentUi *ui, GPtrArray *files, GStrv recipients, GhConversation *group)
{
  close_offer(ui);
  Offer *offer = g_new0(Offer, 1);
  offer->files = files;
  offer->recipients = recipients;
  offer->group = group ? g_object_ref(group) : NULL;
  if (group && ui->groups.dup_policy_servers)
    offer->policy_servers = ui->groups.dup_policy_servers(group, ui->groups_data);
  offer->sheet = g_object_ref_sink(gh_attachment_sheet_new());
  ui->offer = offer;

  gboolean removed = TRUE;
  for (guint i = 0; i < files->len; i++) {
    OfferedFile *chosen = g_ptr_array_index(files, i);
    GhAttachmentPrepared *prepared = chosen->prepared;
    /* Keep the single-file photo preview. A batch uses a compact list. */
    g_autoptr(GdkTexture) thumbnail = NULL;
    if (files->len == 1 && gh_attachment_check_preview(prepared->plaintext, NULL, NULL, NULL, NULL))
      thumbnail = gdk_texture_new_from_bytes(prepared->plaintext, NULL);
    g_autofree gchar *kind = gh_attachment_card_describe_type(prepared->mime);
    gh_attachment_sheet_add_file(offer->sheet, chosen->name, g_bytes_get_size(prepared->plaintext),
                                  kind, thumbnail ? GDK_PAINTABLE(thumbnail) : NULL);
    removed &= !prepared->may_have_metadata;
  }
  if (group)
    gh_attachment_sheet_enable_caption(offer->sheet);
  gh_attachment_sheet_set_metadata_removed(offer->sheet, removed);
  update_notes(ui);
  g_signal_connect_object(offer->sheet, "send", G_CALLBACK(on_sheet_send), ui->window, 0);
  g_signal_connect_object(offer->sheet, "server-chosen", G_CALLBACK(on_sheet_server), ui->window,
                          0);
  g_signal_connect_object(offer->sheet, "consent", G_CALLBACK(on_sheet_consent), ui->window, 0);
  g_signal_connect_object(offer->sheet, "cancel", G_CALLBACK(on_sheet_cancel), ui->window, 0);
  g_signal_connect_object(offer->sheet, "closed", G_CALLBACK(on_sheet_closed), ui->window, 0);
  g_auto(GStrv) list = offer_servers(ui, offer);
  /* D6: no server is chosen for a DM; an MLS policy, when present, is read-only. */
  if (offer->policy_servers && !list[0])
    gh_attachment_sheet_show_preview(offer->sheet,
      _("This group's media policy names no usable Blossom server. Ask an admin to update it "
        "in Group Info."));
  else if (list[0])
    gh_attachment_sheet_show_preview(offer->sheet, NULL);
  else
    gh_attachment_sheet_show_servers(offer->sheet, NULL);
  adw_dialog_present(ADW_DIALOG(offer->sheet), ui->window);
}

void
gh_attachment_ui_offer_bytes(GhWindow *window, GBytes *bytes, const gchar *name,
                             const gchar *mime)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  g_return_if_fail(bytes != NULL);
  GhAttachmentUi *ui = ui_of(GTK_WIDGET(window));
  if (!ui)
    return;
  GhConversation *conversation = gh_conversation_view_get_conversation(ui->view);
  watch(ui, ui->groups.watch && conversation &&
              gh_conversation_get_backend(conversation) == GH_CONVERSATION_BACKEND_MLS
              ? ui->groups.watch(conversation, ui->groups_data) : NULL);
  g_auto(GStrv) recipients = recipients_of(ui, conversation);
  GhConversation *group = recipients ? NULL : group_of(ui, conversation);
  if (!group && (!recipients || !outbox_of(ui))) {
    toast(ui, _("Files can't be sent in this conversation"));
    return;
  }
  g_autoptr(GError) error = NULL;
  GhAttachmentPrepared *prepared =
    gh_attachment_prepare(bytes, mime, GH_BLOSSOM_MAX_FILE_SIZE, &error);
  if (!prepared) {
    g_autofree gchar *text = gh_attachments_describe(ui->attachments, error,
                                                     GH_ATTACHMENTS_UPLOAD, NULL, NULL);
    toast(ui, text);
    return;
  }
  if (ui->loading)
    g_cancellable_cancel(ui->loading);
  OfferedFile *chosen = g_new0(OfferedFile, 1);
  chosen->prepared = prepared;
  chosen->name = g_strdup(name);
  GPtrArray *files = g_ptr_array_new_with_free_func(offered_file_free);
  g_ptr_array_add(files, chosen);
  offer_prepared(ui, files, g_steal_pointer(&recipients), group);
}

typedef struct {
  GtkWidget *window;         /* a reference */
  GCancellable *cancellable; /* this load's (a newer offer cancels it) */
  GhConversation *group;      /* pinned when the group picker opens */
  GPtrArray *selection;       /* GFiles */
  GPtrArray *files;           /* prepared OfferedFiles */
  gsize bytes_read;
  gchar *name;
  gchar *mime;
} LoadOp;

static LoadOp *
load_op_new(GhAttachmentUi *ui, GhConversation *group)
{
  if (ui->loading)
    g_cancellable_cancel(ui->loading);
  g_clear_object(&ui->loading);
  ui->loading = g_cancellable_new();
  LoadOp *op = g_new0(LoadOp, 1);
  op->window = g_object_ref(ui->window);
  op->cancellable = g_object_ref(ui->loading);
  op->group = group ? g_object_ref(group) : NULL;
  op->selection = g_ptr_array_new_with_free_func(g_object_unref);
  op->files = g_ptr_array_new_with_free_func(offered_file_free);
  return op;
}

static GhAttachmentUi *
load_ui(LoadOp *op)
{
  GhAttachmentUi *ui = ui_of(op->window);
  if (!ui || g_cancellable_is_cancelled(op->cancellable))
    return NULL;
  if (op->group && group_of(ui, gh_conversation_view_get_conversation(ui->view)) != op->group)
    return NULL;
  return ui;
}

static void load_next(LoadOp *op);

static void
toast_size(GhAttachmentUi *ui, gboolean batch)
{
  g_autofree gchar *text =
    g_strdup_printf(batch ? _("Choose files totaling at most %lu MB")
                          : _("This file is too large: files can be at most %lu MB"),
                    (gulong)(GH_BLOSSOM_MAX_FILE_SIZE / (1024 * 1024)));
  toast(ui, text);
}

static void
load_op_free(LoadOp *op)
{
  g_object_unref(op->window);
  g_object_unref(op->cancellable);
  g_clear_object(&op->group);
  g_ptr_array_unref(op->selection);
  g_clear_pointer(&op->files, g_ptr_array_unref);
  g_free(op->name);
  g_free(op->mime);
  g_free(op);
}

static void
on_loaded(GObject *source, GAsyncResult *result, gpointer data)
{
  if (gh_test_async_defer_result("media-attachment", "on_loaded", source, result,
                                  on_loaded, data))
    return;
  LoadOp *op = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) bytes = g_file_load_bytes_finish(G_FILE(source), result, NULL, &error);
  GhAttachmentUi *ui = load_ui(op);
  if (!ui || !bytes) {
    if (ui && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      toast(ui, _("The file couldn't be read"));
    load_op_free(op);
    return;
  }
  if (!op->group) {
    gh_attachment_ui_offer_bytes(GH_WINDOW(op->window), bytes, op->name, op->mime);
    load_op_free(op);
    return;
  }
  gsize size = g_bytes_get_size(bytes);
  if (size > GH_BLOSSOM_MAX_FILE_SIZE - op->bytes_read) {
    toast_size(ui, op->selection->len > 1);
    load_op_free(op);
    return;
  }
  op->bytes_read += size;
  GhAttachmentPrepared *prepared =
    gh_attachment_prepare(bytes, op->mime, GH_BLOSSOM_MAX_FILE_SIZE, &error);
  if (!prepared) {
    g_autofree gchar *text = gh_attachments_describe(ui->attachments, error,
                                                     GH_ATTACHMENTS_UPLOAD, NULL, NULL);
    toast(ui, text);
    load_op_free(op);
    return;
  }
  OfferedFile *chosen = g_new0(OfferedFile, 1);
  chosen->prepared = prepared;
  chosen->name = g_steal_pointer(&op->name);
  g_clear_pointer(&op->mime, g_free);
  g_ptr_array_add(op->files, chosen);
  load_next(op);
}

/* A gvfs filesystem is a remote location under a native path: refused
 * before a byte is read. This query fails open (no answer: the file is
 * read): the path check in gh_attachment_ui_offer_file() is the guard, this
 * is a second look for mounts outside the known roots (W25 review N7). */
static void
on_filesystem_info(GObject *source, GAsyncResult *result, gpointer data)
{
  if (gh_test_async_defer_result("media-attachment", "on_filesystem_info", source, result,
                                  on_filesystem_info, data))
    return;
  LoadOp *op = data;
  g_autoptr(GFileInfo) fs = g_file_query_filesystem_info_finish(G_FILE(source), result, NULL);
  const gchar *type = fs ? g_file_info_get_attribute_string(fs, G_FILE_ATTRIBUTE_FILESYSTEM_TYPE)
                         : NULL;
  GhAttachmentUi *ui = load_ui(op);
  if (!ui) {
    load_op_free(op);
    return;
  }
  if (type && strstr(type, "gvfs")) {
    toast(ui, _("Only files on this device can be sent"));
    load_op_free(op);
    return;
  }
  g_file_load_bytes_async(G_FILE(source), op->cancellable, on_loaded, op);
}

static void
on_file_info(GObject *source, GAsyncResult *result, gpointer data)
{
  if (gh_test_async_defer_result("media-attachment", "on_file_info", source, result,
                                  on_file_info, data))
    return;
  LoadOp *op = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GFileInfo) info = g_file_query_info_finish(G_FILE(source), result, &error);
  GhAttachmentUi *ui = load_ui(op);
  if (!ui || !info) {
    if (ui && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      toast(ui, _("The file couldn't be read"));
    load_op_free(op);
    return;
  }
  /* D6: nothing larger than the limit is even read. */
  if (g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR) {
    toast(ui, _("Only files can be sent, not folders"));
    load_op_free(op);
    return;
  }
  if (g_file_info_get_size(info) > (goffset)(GH_BLOSSOM_MAX_FILE_SIZE - op->bytes_read)) {
    toast_size(ui, op->selection->len > 1);
    load_op_free(op);
    return;
  }
  op->name = g_strdup(g_file_info_get_display_name(info));
  const gchar *type = g_file_info_get_content_type(info);
  op->mime = type ? g_content_type_get_mime_type(type) : NULL;
  g_file_query_filesystem_info_async(G_FILE(source), G_FILE_ATTRIBUTE_FILESYSTEM_TYPE,
                                     G_PRIORITY_DEFAULT, op->cancellable, on_filesystem_info,
                                     op);
}

static void
load_next(LoadOp *op)
{
  GhAttachmentUi *ui = load_ui(op);
  if (!ui) {
    load_op_free(op);
    return;
  }
  if (op->files->len == op->selection->len) {
    offer_prepared(ui, g_steal_pointer(&op->files), NULL, op->group);
    load_op_free(op);
    return;
  }
  GFile *file = g_ptr_array_index(op->selection, op->files->len);
  g_file_query_info_async(file,
                          G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_SIZE ","
                          G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME ","
                          G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE,
                          G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, op->cancellable,
                          on_file_info, op);
}

/* Refuse remote paths, including GVfs FUSE, before querying any of them. */
static gboolean
file_is_local(GFile *file)
{
  g_autofree gchar *path = g_file_is_native(file) ? g_file_get_path(file) : NULL;
  return path && !gh_attachment_path_on_remote_mount(path);
}

void
gh_attachment_ui_offer_file(GhWindow *window, GFile *file)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  g_return_if_fail(G_IS_FILE(file));
  GhAttachmentUi *ui = ui_of(GTK_WIDGET(window));
  if (!ui)
    return;
  if (!file_is_local(file)) {
    toast(ui, _("Only files on this device can be sent"));
    return;
  }
  GhConversation *group = group_of(ui, gh_conversation_view_get_conversation(ui->view));
  LoadOp *op = load_op_new(ui, group);
  g_ptr_array_add(op->selection, g_object_ref(file));
  load_next(op);
}

#if GROUNDHOG_HAVE_MLS_UI
static void
load_group_selection(LoadOp *op, GListModel *files)
{
  GhAttachmentUi *ui = load_ui(op);
  guint count = files ? g_list_model_get_n_items(files) : 0;
  if (!ui || !count) {
    load_op_free(op);
    return;
  }
  if (count > GH_MLS_IMETA_MAX_ATTACHMENTS) {
    g_autofree gchar *text =
      g_strdup_printf(_("Choose up to %u files"), GH_MLS_IMETA_MAX_ATTACHMENTS);
    toast(ui, text);
    load_op_free(op);
    return;
  }
  for (guint i = 0; i < count; i++) {
    g_autoptr(GFile) file = g_list_model_get_item(files, i);
    if (!file_is_local(file)) {
      toast(ui, _("Only files on this device can be sent"));
      load_op_free(op);
      return;
    }
    g_ptr_array_add(op->selection, g_steal_pointer(&file));
  }
  load_next(op);
}

void
gh_attachment_ui_offer_group_files(GhWindow *window, GListModel *files)
{
  GhAttachmentUi *ui = ui_of(GTK_WIDGET(window));
  GhConversation *group = ui
    ? group_of(ui, gh_conversation_view_get_conversation(ui->view)) : NULL;
  if (group)
    load_group_selection(load_op_new(ui, group), files);
}

static void
on_group_files_chosen(GObject *source, GAsyncResult *result, gpointer data)
{
  LoadOp *op = data;
  g_autoptr(GListModel) files =
    gtk_file_dialog_open_multiple_finish(GTK_FILE_DIALOG(source), result, NULL);
  load_group_selection(op, files);
}
#endif

static void
on_file_chosen(GObject *source, GAsyncResult *result, gpointer data)
{
  if (gh_test_async_defer_result("media-attachment", "on_file_chosen", source, result,
                                  on_file_chosen, data))
    return;
  GtkWidget *window = data; /* a reference */
  g_autoptr(GError) error = NULL;
  g_autoptr(GFile) file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, &error);
  if (file && ui_of(window))
    gh_attachment_ui_offer_file(GH_WINDOW(window), file);
  g_object_unref(window);
}

#ifdef GROUNDHOG_HAVE_VOICE
/* ---- voice recording (W27, nostrc-cxh4) ------------------------------------------- */

static void
cancel_recorder(GhAttachmentUi *ui)
{
  if (!ui->recorder)
    return;
  gh_voice_recorder_cancel(ui->recorder);
  g_clear_signal_handler(&ui->recorder_level_handler, ui->recorder);
  g_clear_signal_handler(&ui->recorder_tick_handler, ui->recorder);
  g_clear_signal_handler(&ui->recorder_state_handler, ui->recorder);
  g_clear_object(&ui->recorder);
  gh_composer_hide_recording(ui->composer);
}

static void
on_recorder_level(GhVoiceRecorder *recorder G_GNUC_UNUSED, gdouble level, gpointer data)
{
  GhAttachmentUi *ui = data;
  if (ui->destroyed)
    return;
  gh_composer_set_recording_level(ui->composer, level);
}

static void
on_recorder_tick(GhVoiceRecorder *recorder G_GNUC_UNUSED, gdouble seconds, gpointer data)
{
  GhAttachmentUi *ui = data;
  if (ui->destroyed)
    return;
  gh_composer_set_recording_time(ui->composer, seconds);
}

static void
on_recorder_state(GhVoiceRecorder *recorder G_GNUC_UNUSED, guint state, gpointer data)
{
  GhAttachmentUi *ui = data;
  if (ui->destroyed)
    return;
  /* Auto-stop at max duration triggers DONE. */
  if (state == GH_VOICE_RECORDER_STATE_DONE && ui->recorder) {
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) bytes = gh_voice_recorder_dup_bytes(ui->recorder, &error);
    g_clear_signal_handler(&ui->recorder_level_handler, ui->recorder);
    g_clear_signal_handler(&ui->recorder_tick_handler, ui->recorder);
    g_clear_signal_handler(&ui->recorder_state_handler, ui->recorder);
    g_clear_object(&ui->recorder);
    gh_composer_hide_recording(ui->composer);
    if (bytes)
      gh_attachment_ui_offer_bytes(GH_WINDOW(ui->window), bytes,
                                   GH_VOICE_FILENAME, GH_VOICE_MIME);
    else
      toast(ui, error ? error->message : _("The recording couldn't be read"));
  } else if (state == GH_VOICE_RECORDER_STATE_ERROR) {
    cancel_recorder(ui);
    toast(ui, _("Recording failed"));
  }
}

static void
on_record_voice_requested(GhComposer *composer G_GNUC_UNUSED, GtkWidget *window)
{
  GhAttachmentUi *ui = ui_of(window);
  if (!ui || ui->recorder)
    return;
  /* The recorder unlinks its 0600 inode before starting capture. */
  g_autofree gchar *private_dir =
    g_build_filename(g_get_user_cache_dir(), "groundhog", "voice-tmp", NULL);
  ui->recorder = gh_voice_recorder_new(private_dir);
  g_autoptr(GError) error = NULL;
  if (!gh_voice_recorder_start(ui->recorder, &error)) {
    g_clear_object(&ui->recorder);
    toast(ui, error ? error->message : _("Couldn't start recording"));
    return;
  }
  ui->recorder_level_handler =
    g_signal_connect(ui->recorder, "level-updated", G_CALLBACK(on_recorder_level), ui);
  ui->recorder_tick_handler =
    g_signal_connect(ui->recorder, "duration-tick", G_CALLBACK(on_recorder_tick), ui);
  ui->recorder_state_handler =
    g_signal_connect(ui->recorder, "state-changed", G_CALLBACK(on_recorder_state), ui);
  gh_composer_show_recording(ui->composer);
}

static void
on_stop_recording(GhComposer *composer G_GNUC_UNUSED, GtkWidget *window)
{
  GhAttachmentUi *ui = ui_of(window);
  if (!ui || !ui->recorder)
    return;
  gh_voice_recorder_stop(ui->recorder);
  /* The state-changed handler picks up DONE and offers the bytes. */
}

static void
on_cancel_recording(GhComposer *composer G_GNUC_UNUSED, GtkWidget *window)
{
  GhAttachmentUi *ui = ui_of(window);
  if (!ui)
    return;
  cancel_recorder(ui);
}
#endif

static void
on_attach_requested(GhComposer *composer, GtkWidget *window)
{
  (void)composer;
  GhAttachmentUi *ui = ui_of(window);
  if (!ui)
    return;
  g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();
  gtk_file_dialog_set_accept_label(dialog, _("_Attach"));
  gtk_file_dialog_set_modal(dialog, TRUE);
#if GROUNDHOG_HAVE_MLS_UI
  GhConversation *group = group_of(ui, gh_conversation_view_get_conversation(ui->view));
  if (group) {
    LoadOp *op = load_op_new(ui, group);
    gtk_file_dialog_set_title(dialog, _("Attach Files"));
    gtk_file_dialog_open_multiple(dialog, GTK_WINDOW(window), op->cancellable,
                                  on_group_files_chosen, op);
    return;
  }
#endif
  gtk_file_dialog_set_title(dialog, _("Attach File"));
  gtk_file_dialog_open(dialog, GTK_WINDOW(window), NULL, on_file_chosen, g_object_ref(window));
}

static void
on_attach_file(GhComposer *composer, GFile *file, GtkWidget *window)
{
  (void)composer;
  g_debug("groundhog-attachment-ui: received attach-file");
  gh_attachment_ui_offer_file(GH_WINDOW(window), file);
}

/* A pasted or dropped image: a new PNG of its pixels, so nothing but the
 * picture is sent. */
static void
on_attach_texture(GhComposer *composer, GdkTexture *texture, GtkWidget *window)
{
  (void)composer;
  g_debug("groundhog-attachment-ui: received attach-texture");
  g_autoptr(GBytes) png = gdk_texture_save_to_png_bytes(texture);
  gh_attachment_ui_offer_bytes(GH_WINDOW(window), png, _("Pasted image.png"), "image/png");
}

/* ---- received files: the cards' provider -------------------------------------------------- */

static GhAttachmentTransfer *
card_lookup_at(GhMessage *message, guint index, gpointer data)
{
  GhAttachmentUi *ui = data;
  if (ui->destroyed)
    return NULL;
  /* An encrypted group's files are the delegate's (W25). */
  if (gh_message_is_mls(message))
    return ui->groups.lookup ? ui->groups.lookup(message, index, ui->groups_data) : NULL;
  return index == 0 ? gh_attachments_lookup(ui->attachments, message) : NULL;
}

static GhAttachmentTransfer *
card_lookup(GhMessage *message, gpointer data)
{
  return card_lookup_at(message, 0, data);
}

/* A kind-15 file's transfer carries its file; a group file's doesn't. */
static gboolean
is_group_transfer(GhAttachmentTransfer *transfer)
{
  return gh_attachment_transfer_get_file(transfer) == NULL;
}

static void
card_download(GhAttachmentTransfer *transfer, gpointer data)
{
  GhAttachmentUi *ui = data;
  if (!is_group_transfer(transfer))
    gh_attachments_download(ui->attachments, transfer);
  else if (ui->groups.download)
    ui->groups.download(transfer, ui->groups_data);
}

static void card_cancel(GhAttachmentTransfer *transfer, gpointer data);

static void
on_auto_transfer_state(GhAttachmentTransfer *transfer, GParamSpec *pspec, gpointer data)
{
  GhAttachmentUi *ui = data;
  (void)pspec;
  if (gh_attachment_transfer_get_state(transfer) == GH_ATTACHMENT_STATE_DOWNLOADING)
    return;
  g_signal_handlers_disconnect_by_func(transfer, G_CALLBACK(on_auto_transfer_state), ui);
  g_hash_table_remove(ui->auto_transfers, transfer);
}

static void
cancel_auto_downloads(GhAttachmentUi *ui, gboolean groups_only)
{
  if (!ui->auto_transfers)
    return;
  g_autoptr(GPtrArray) transfers = g_ptr_array_new_with_free_func(g_object_unref);
  GHashTableIter iter;
  gpointer key;
  g_hash_table_iter_init(&iter, ui->auto_transfers);
  while (g_hash_table_iter_next(&iter, &key, NULL)) {
    GhAttachmentTransfer *transfer = key;
    if (groups_only && !is_group_transfer(transfer))
      continue;
    g_signal_handlers_disconnect_by_func(transfer, G_CALLBACK(on_auto_transfer_state), ui);
    g_ptr_array_add(transfers, g_object_ref(transfer));
  }
  for (guint i = 0; i < transfers->len; i++) {
    GhAttachmentTransfer *transfer = g_ptr_array_index(transfers, i);
    g_hash_table_remove(ui->auto_transfers, transfer);
  }
  for (guint i = 0; i < transfers->len; i++) {
    GhAttachmentTransfer *transfer = g_ptr_array_index(transfers, i);
    if (gh_attachment_transfer_get_state(transfer) == GH_ATTACHMENT_STATE_DOWNLOADING)
      card_cancel(transfer, ui);
  }
}

static void
card_auto_download(GtkWidget *card, GhMessage *message, guint index,
                   GhAttachmentTransfer *transfer, gpointer data)
{
  GhAttachmentUi *ui = data;
  if (ui->destroyed || !ui->settings || !ui->auto_transfers ||
      !g_settings_get_boolean(ui->settings, "load-remote-images") ||
      gh_attachment_transfer_get_state(transfer) != GH_ATTACHMENT_STATE_IDLE)
    return;
  GtkWidget *scroller = gtk_widget_get_ancestor(card, GTK_TYPE_SCROLLED_WINDOW);
  graphene_rect_t bounds;
  if (!scroller || !gtk_widget_compute_bounds(card, scroller, &bounds))
    return;
  if (bounds.origin.x + bounds.size.width <= 0 ||
      bounds.origin.y + bounds.size.height <= 0 ||
      bounds.origin.x >= gtk_widget_get_width(scroller) ||
      bounds.origin.y >= gtk_widget_get_height(scroller))
    return;
  GhConversation *active = gh_conversation_view_get_conversation(ui->view);
  if (!active || gh_conversation_get_is_request(active) ||
      g_strcmp0(gh_conversation_get_room_id(active), gh_message_get_room_id(message)) != 0 ||
      card_lookup_at(message, index, ui) != transfer)
    return;
  const gchar *mime = gh_attachment_transfer_get_media_type(transfer);
  if (!mime || !(g_ascii_strncasecmp(mime, "image/", 6) == 0 ||
                 g_ascii_strncasecmp(mime, "audio/", 6) == 0))
    return;
  g_hash_table_add(ui->auto_transfers, g_object_ref(transfer));
  g_signal_connect(transfer, "notify::state", G_CALLBACK(on_auto_transfer_state), ui);
  card_download(transfer, ui);
  if (gh_attachment_transfer_get_state(transfer) != GH_ATTACHMENT_STATE_DOWNLOADING &&
      g_hash_table_contains(ui->auto_transfers, transfer))
    on_auto_transfer_state(transfer, NULL, ui);
}

static void
card_cancel(GhAttachmentTransfer *transfer, gpointer data)
{
  GhAttachmentUi *ui = data;
  if (!is_group_transfer(transfer))
    gh_attachments_cancel(ui->attachments, transfer);
  else if (ui->groups.cancel)
    ui->groups.cancel(transfer, ui->groups_data);
}

static gchar *
card_download_note(GhAttachmentTransfer *transfer, gpointer data)
{
  GhAttachmentUi *ui = data;
  if (is_group_transfer(transfer))
    return ui->groups.download_note ? ui->groups.download_note(transfer, ui->groups_data)
                                    : NULL;
  g_autoptr(GUri) uri = g_uri_parse(gh_attachment_transfer_get_file(transfer)->url,
                                    G_URI_FLAGS_ENCODED, NULL);
  const gchar *host = uri ? g_uri_get_host(uri) : NULL;
  if (!host)
    return NULL;
  return gh_attachments_get_tor(ui->attachments)
    ? g_strdup_printf(_("Downloads the encrypted file from %s through Tor"), host)
    : g_strdup_printf(_("Downloads the encrypted file from %s, which can see your IP address"),
                      host);
}

typedef struct {
  GtkWidget *window; /* a reference */
  GBytes *plaintext;
  GFile *file;
} SaveOp;

static void
save_op_free(SaveOp *op)
{
  g_object_unref(op->window);
  g_bytes_unref(op->plaintext);
  g_clear_object(&op->file);
  g_free(op);
}

static void
on_open_saved(AdwToast *toast_widget, GFile *file)
{
  GtkWidget *window = g_object_get_data(G_OBJECT(toast_widget), "groundhog-window");
  g_autoptr(GtkFileLauncher) launcher = gtk_file_launcher_new(file);
  gtk_file_launcher_launch(launcher, GTK_IS_WINDOW(window) ? GTK_WINDOW(window) : NULL, NULL,
                           NULL, NULL);
}

static void
on_saved(GObject *source, GAsyncResult *result, gpointer data)
{
  if (gh_test_async_defer_result("media-attachment", "on_saved", source, result,
                                  on_saved, data))
    return;
  SaveOp *op = data;
  g_autoptr(GError) error = NULL;
  gboolean ok = g_file_replace_contents_finish(G_FILE(source), result, NULL, &error);
  GhAttachmentUi *ui = ui_of(op->window);
  if (ui) {
    g_autofree gchar *name = g_file_get_basename(op->file);
    if (ok) {
      /* Charter §6 step 6: the copy is the user's now, outside the store. */
      g_autofree gchar *text =
        g_strdup_printf(_("Saved “%s”. Saved files aren't protected by Groundhog."), name);
      g_free(ui->last_toast);
      ui->last_toast = g_strdup(text);
      AdwToast *saved = adw_toast_new(text);
      adw_toast_set_button_label(saved, _("_Open"));
      g_object_set_data(G_OBJECT(saved), "groundhog-window", ui->window);
      g_signal_connect_data(saved, "button-clicked", G_CALLBACK(on_open_saved),
                            g_object_ref(op->file), (GClosureNotify)(void (*)(void))g_object_unref,
                            0);
      adw_toast_overlay_add_toast(gh_window_get_toasts(GH_WINDOW(ui->window)), saved);
    } else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
      /* The error names the chosen path: debug only (PD-10). */
      g_debug("Attachment: saving failed: %s", error->message);
      g_autofree gchar *text = g_strdup_printf(_("Couldn't save “%s”"), name);
      toast(ui, text);
    }
  }
  save_op_free(op);
}

static void
save_to(SaveOp *op, GFile *file)
{
  op->file = g_object_ref(file);
  gsize size = 0;
  gconstpointer data = g_bytes_get_data(op->plaintext, &size);
  g_file_replace_contents_async(file, data, size, NULL, FALSE, G_FILE_CREATE_REPLACE_DESTINATION,
                                NULL, on_saved, op);
}

static void
on_save_chosen(GObject *source, GAsyncResult *result, gpointer data)
{
  if (gh_test_async_defer_result("media-attachment", "on_save_chosen", source, result,
                                  on_save_chosen, data))
    return;
  SaveOp *op = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GFile) file = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(source), result, &error);
  if (!file || !ui_of(op->window)) {
    save_op_free(op);
    return;
  }
  save_to(op, file);
}

/* Save As… (charter §6 step 6): the plaintext is written only where the
 * user chose in the Save dialog (the portal), never anywhere else. */
static void
card_save(GhAttachmentTransfer *transfer, GtkWidget *card, gpointer data)
{
  GhAttachmentUi *ui = data;
  (void)card;
  GBytes *plaintext = gh_attachment_transfer_get_plaintext(transfer);
  if (ui->destroyed || !plaintext)
    return;
  /* A group file's name is the sender's, sanitized (any UTF-8 but NUL,
   * '/' included, W25), its extension from the bytes or the type, never an
   * executable's (review L4); otherwise one from the bytes and the type. */
  const gchar *sender_name = gh_attachment_transfer_get_suggested_name(transfer);
  const gchar *mime = gh_attachment_transfer_get_media_type(transfer);
  g_autofree gchar *name = sender_name
    ? gh_attachment_card_safe_save_name(sender_name, mime, plaintext)
    : gh_attachment_card_suggest_name(mime, plaintext);
  SaveOp *op = g_new0(SaveOp, 1);
  op->window = g_object_ref(ui->window);
  op->plaintext = g_bytes_ref(plaintext);
  if (ui->save_target) {
    g_autoptr(GFile) target = ui->save_target(name, ui->save_data);
    if (target)
      save_to(op, target);
    else
      save_op_free(op);
    return;
  }
  g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();
  gtk_file_dialog_set_title(dialog, _("Save File"));
  gtk_file_dialog_set_initial_name(dialog, name);
  gtk_file_dialog_set_modal(dialog, TRUE);
  gtk_file_dialog_save(dialog, GTK_WINDOW(ui->window), NULL, on_save_chosen, op);
}

static const GhAttachmentCardProvider card_provider = {
  .lookup = card_lookup,
  .download = card_download,
  .cancel = card_cancel,
  .save = card_save,
  .download_note = card_download_note,
  .lookup_at = card_lookup_at,
  .auto_download = card_auto_download,
};

/* ---- state -------------------------------------------------------------------------- */

static void
maybe_auto_download_in(GtkWidget *widget)
{
  if (GH_IS_ATTACHMENT_CARD(widget))
    gh_attachment_card_maybe_auto_download(GH_ATTACHMENT_CARD(widget));
#ifdef GROUNDHOG_HAVE_VOICE
  if (GH_IS_VOICE_BUBBLE(widget))
    gh_voice_bubble_maybe_auto_download(GH_VOICE_BUBBLE(widget));
#endif
  for (GtkWidget *child = gtk_widget_get_first_child(widget); child;
       child = gtk_widget_get_next_sibling(child))
    maybe_auto_download_in(child);
}

static GtkScrolledWindow *
find_scroller(GtkWidget *widget)
{
  if (GTK_IS_SCROLLED_WINDOW(widget))
    return GTK_SCROLLED_WINDOW(widget);
  for (GtkWidget *child = gtk_widget_get_first_child(widget); child;
       child = gtk_widget_get_next_sibling(child)) {
    GtkScrolledWindow *found = find_scroller(child);
    if (found)
      return found;
  }
  return NULL;
}

static void
on_media_scroll(GtkWidget *window)
{
  GhAttachmentUi *ui = ui_of(window);
  if (ui && ui->settings && g_settings_get_boolean(ui->settings, "load-remote-images"))
    maybe_auto_download_in(GTK_WIDGET(ui->view));
}

static void
on_media_preference_changed(GSettings *settings, gchar *key, GtkWidget *window)
{
  GhAttachmentUi *ui = ui_of(window);
  (void)key;
  if (!ui)
    return;
  if (g_settings_get_boolean(settings, "load-remote-images"))
    maybe_auto_download_in(window);
  else
    cancel_auto_downloads(ui, FALSE);
}

static void
on_state_source(GtkWidget *window)
{
  GhAttachmentUi *ui = ui_of(window);
  if (ui)
    update_can_attach(ui);
}

/* Another account's storage (or none): the file offered was the previous
 * account's to send. */
static void
on_attachments_reset(GtkWidget *window)
{
  GhAttachmentUi *ui = ui_of(window);
  if (!ui)
    return;
  if (ui->loading)
    g_cancellable_cancel(ui->loading);
  close_offer(ui);
  update_can_attach(ui);
}

static void
on_window_destroy(GtkWidget *window)
{
  GhAttachmentUi *ui = g_object_get_data(G_OBJECT(window), ATTACHMENT_UI_DATA);
  if (!ui || ui->destroyed)
    return;
  if (ui->loading)
    g_cancellable_cancel(ui->loading);
  close_offer(ui);
#ifdef GROUNDHOG_HAVE_VOICE
  cancel_recorder(ui);
#endif
  watch(ui, NULL);
  cancel_auto_downloads(ui, FALSE);
  ui->destroyed = TRUE;
  gh_attachment_card_set_provider(window, NULL, NULL, NULL);
#ifdef GROUNDHOG_HAVE_VOICE
  gh_voice_bubble_set_provider(window, NULL, NULL, NULL);
#endif
}

/* ---- public ----------------------------------------------------------------------------- */

void
gh_attachment_ui_attach(GhWindow *window, const GhAttachmentUiConfig *config)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  g_return_if_fail(config != NULL);
  g_return_if_fail(GH_IS_ACCOUNT_STORE(config->account_store));
  g_return_if_fail(GH_IS_CONVERSATION_STORE(config->conversations));
  g_return_if_fail(GH_IS_ATTACHMENTS(config->attachments));
  g_return_if_fail(!config->settings || G_IS_SETTINGS(config->settings));
  g_return_if_fail(g_object_get_data(G_OBJECT(window), ATTACHMENT_UI_DATA) == NULL);
  GhContentPage *content = gh_window_get_content(window);
  GtkWidget *view = gh_content_page_get_view(content);
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(view));

  GhAttachmentUi *ui = g_new0(GhAttachmentUi, 1);
  ui->window = GTK_WIDGET(window);
  ui->composer = gh_content_page_get_composer(content);
  ui->view = GH_CONVERSATION_VIEW(view);
  ui->store = g_object_ref(config->account_store);
  ui->model = g_object_ref(config->conversations);
  ui->attachments = g_object_ref(config->attachments);
  ui->settings = config->settings ? g_object_ref(config->settings) : NULL;
  ui->auto_transfers = g_hash_table_new_full(g_direct_hash, g_direct_equal, g_object_unref,
                                              NULL);
  ui->allow_onion = config->allow_onion;
  g_object_set_data_full(G_OBJECT(window), ATTACHMENT_UI_DATA, ui, ui_free);

  /* Handlers on objects that outlive the window stop with it. */
  g_signal_connect_object(ui->composer, "attach-requested", G_CALLBACK(on_attach_requested),
                          window, 0);
  g_signal_connect_object(ui->composer, "attach-file", G_CALLBACK(on_attach_file), window, 0);
  g_signal_connect_object(ui->composer, "attach-texture", G_CALLBACK(on_attach_texture), window,
                          0);
  g_signal_connect_object(ui->view, "notify::conversation", G_CALLBACK(on_state_source), window,
                          G_CONNECT_SWAPPED);
  GtkScrolledWindow *scroller = find_scroller(GTK_WIDGET(ui->view));
  if (scroller) {
    GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment(scroller);
    g_signal_connect_object(adjustment, "value-changed", G_CALLBACK(on_media_scroll), window,
                            G_CONNECT_SWAPPED);
    g_signal_connect_object(adjustment, "notify::page-size", G_CALLBACK(on_media_scroll), window,
                            G_CONNECT_SWAPPED);
  }
  g_signal_connect_object(ui->store, "changed", G_CALLBACK(on_state_source), window,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(ui->attachments, "reset", G_CALLBACK(on_attachments_reset), window,
                          G_CONNECT_SWAPPED);
  g_signal_connect(window, "destroy", G_CALLBACK(on_window_destroy), NULL);
  if (ui->settings)
    g_signal_connect_object(ui->settings, "changed::load-remote-images",
                            G_CALLBACK(on_media_preference_changed), window, 0);
  gh_attachment_card_set_provider(GTK_WIDGET(window), &card_provider, ui, NULL);
#ifdef GROUNDHOG_HAVE_VOICE
  /* Scrub named plaintext left by older builds or a create/unlink crash.
   * This runs when the attachment UI starts, before the mic is available. */
  g_autofree gchar *voice_dir =
    g_build_filename(g_get_user_cache_dir(), "groundhog", "voice-tmp", NULL);
  g_autoptr(GError) sweep_error = NULL;
  if (!gh_voice_recorder_sweep_stale(voice_dir, &sweep_error))
    g_warning("Cannot clean stale voice recordings: %s", sweep_error->message);
  /* W27 voice (nostrc-h4mk): the voice bubble uses the same lookup/download
   * callbacks as the attachment card. */
  static const GhVoiceBubbleProvider voice_provider = {
    .lookup = card_lookup,
    .download = card_download,
    .cancel = card_cancel,
    .save = card_save,
    .download_note = card_download_note,
    .lookup_at = card_lookup_at,
    .auto_download = card_auto_download,
  };
  gh_voice_bubble_set_provider(GTK_WIDGET(window), &voice_provider, ui, NULL);
  /* W27 voice recording (nostrc-cxh4): the mic button starts recording. */
  g_signal_connect_object(ui->composer, "record-voice-requested",
                          G_CALLBACK(on_record_voice_requested), window, 0);
  g_signal_connect_object(ui->composer, "stop-recording",
                          G_CALLBACK(on_stop_recording), window, 0);
  g_signal_connect_object(ui->composer, "cancel-recording",
                          G_CALLBACK(on_cancel_recording), window, 0);
  /* Recording is enabled only when the current conversation can send files. */
#endif
  update_can_attach(ui);
}

void
gh_attachment_ui_set_groups(GhWindow *window, const GhAttachmentUiGroups *groups, gpointer data,
                            GDestroyNotify destroy)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  g_return_if_fail(!groups || (groups->can_send && groups->send_async && groups->send_finish &&
                               groups->describe && groups->lookup && groups->download &&
                               groups->cancel));
  GhAttachmentUi *ui = ui_of(GTK_WIDGET(window));
  if (!ui) {
    if (destroy)
      destroy(data);
    return;
  }
  cancel_auto_downloads(ui, TRUE);
  if (ui->groups_destroy)
    ui->groups_destroy(ui->groups_data);
  memset(&ui->groups, 0, sizeof ui->groups);
  if (groups)
    ui->groups = *groups;
  ui->groups_data = groups ? data : NULL;
  ui->groups_destroy = groups ? destroy : NULL;
  update_can_attach(ui);
}

void
gh_attachment_ui_groups_changed(GhWindow *window)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  GhAttachmentUi *ui = ui_of(GTK_WIDGET(window));
  if (ui)
    update_can_attach(ui);
}

GhAttachmentSheet *
gh_attachment_ui_get_sheet(GhWindow *window)
{
  g_return_val_if_fail(GH_IS_WINDOW(window), NULL);
  GhAttachmentUi *ui = ui_of(GTK_WIDGET(window));
  return ui && ui->offer ? ui->offer->sheet : NULL;
}

void
gh_attachment_ui_set_save_target(GhWindow *window, GhAttachmentUiSaveTarget func, gpointer data)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  GhAttachmentUi *ui = ui_of(GTK_WIDGET(window));
  if (!ui)
    return;
  ui->save_target = func;
  ui->save_data = data;
}

const gchar *
gh_attachment_ui_get_last_toast(GhWindow *window)
{
  g_return_val_if_fail(GH_IS_WINDOW(window), NULL);
  GhAttachmentUi *ui = g_object_get_data(G_OBJECT(window), ATTACHMENT_UI_DATA);
  return ui ? ui->last_toast : NULL;
}
