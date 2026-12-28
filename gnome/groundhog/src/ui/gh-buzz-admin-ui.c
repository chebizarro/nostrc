#include "gh-dialog-close.h"
#include "gh-buzz-admin-ui.h"
#include "gh-buzz-admin.h"
#include "gh-buzz-dm-ui.h"
#include "gh-buzz-media.h"
#include "gh-identity.h"

#include <glib/gi18n.h>
#include <nostr-kinds.h>

#define RESOURCE "/org/nostr/Groundhog/ui/gh-buzz-"
#define OBJ(builder, type, id) type(gtk_builder_get_object(builder, id))

typedef struct {
  AdwDialog *dialog;
  GhBuzzWorkspace *workspace;
  GhNip29Room *room;
  GhNip29Op *op;
  gboolean saving;
  gulong op_handler;
  gchar *id, *baseline;
  gchar *original[GH_BUZZ_ADMIN_N_FIELDS];
  GtkWidget *row[GH_BUZZ_ADMIN_N_FIELDS];
  GtkWidget *submit, *add, *archive, *delete;
  AdwComboRow *type;
  AdwActionRow *status, *name_error;
  AdwPreferencesGroup *members;
  GPtrArray *member_rows;
} Form;

typedef struct {
  GhBuzzWorkspace *workspace;
  GtkWidget *controls;
  GtkLabel *status;
  gboolean members;
} CommunityPanel;

static void show_invites(GtkButton *, GtkWidget *);

static GhWindow *
community_window(GtkWidget *widget)
{
  GtkRoot *root = gtk_widget_get_root(widget);
  return GH_IS_WINDOW(root) ? GH_WINDOW(root) : NULL;
}

static GWeakRef *
weak_widget(GtkWidget *widget)
{
  GWeakRef *ref = g_new0(GWeakRef, 1);
  g_weak_ref_init(ref, widget);
  return ref;
}

static GtkWidget *
take_widget(GWeakRef *ref)
{
  GtkWidget *widget = g_weak_ref_get(ref);
  g_weak_ref_clear(ref);
  g_free(ref);
  return widget;
}

static void
community_status(GtkLabel *label, const gchar *text)
{
  gtk_label_set_text(label, text ?: "");
  gtk_widget_set_visible(GTK_WIDGET(label), text && *text);
}

static void
community_panel_free(gpointer data)
{
  CommunityPanel *panel = data;
  g_object_unref(panel->workspace);
  g_free(panel);
}

static void
community_done(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GtkWidget) widget = take_widget(data);
  g_autoptr(GError) error = NULL;
  gboolean ok = gh_buzz_admin_community_finish(GH_BUZZ_WORKSPACE(source), result, &error);
  if (!widget)
    return;
  CommunityPanel *panel = g_object_get_data(G_OBJECT(widget), "community-panel");
  community_status(panel->status, ok ? (panel->members ?
    _("Request received. The member list updates when the relay sends a new roster.") :
    _("Workspace icon checked with the relay.")) : error->message);
}

static void
send_community(GtkWidget *widget, int kind, const gchar *key, const gchar *value)
{
  CommunityPanel *panel = g_object_get_data(G_OBJECT(widget), "community-panel");
  community_status(panel->status, _("Sending request…"));
  gh_buzz_admin_community_async(panel->workspace, kind, key, value, community_done, weak_widget(widget));
}

static AdwAlertDialog *
community_alert(const gchar *title, const gchar *body, const gchar *id,
                const gchar *action, AdwResponseAppearance appearance)
{
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(title, body));
  adw_alert_dialog_add_responses(dialog, "cancel", _("Cancel"), id, action, NULL);
  adw_alert_dialog_set_close_response(dialog, "cancel");
  adw_alert_dialog_set_default_response(dialog, "cancel");
  adw_alert_dialog_set_response_appearance(dialog, id, appearance);
  return dialog;
}

static GtkWidget *
community_entry(AdwAlertDialog *dialog, const gchar *placeholder)
{
  GtkWidget *entry = gtk_entry_new();
  gtk_entry_set_placeholder_text(GTK_ENTRY(entry), placeholder);
  gtk_accessible_update_property(GTK_ACCESSIBLE(entry), GTK_ACCESSIBLE_PROPERTY_LABEL, placeholder, -1);
  adw_alert_dialog_set_extra_child(dialog, entry);
  return entry;
}

static void
add_workspace_response(AdwAlertDialog *dialog, const gchar *response, GtkWidget *widget)
{
  if (!g_str_equal(response, "add"))
    return;
  GtkWidget *entry = adw_alert_dialog_get_extra_child(dialog);
  g_autofree gchar *key = gh_identity_pubkey_hex(gtk_editable_get_text(GTK_EDITABLE(entry)));
  if (!key) {
    CommunityPanel *panel = g_object_get_data(G_OBJECT(widget), "community-panel");
    community_status(panel->status, _("Enter a valid npub to add a Workspace member"));
    return;
  }
  send_community(widget, GH_BUZZ_KIND_RELAY_ADD, key, "member");
}

static void
add_workspace_member(GtkButton *button, GtkWidget *widget)
{
  (void)button;
  AdwAlertDialog *dialog = community_alert(_("Add Workspace Member"),
    _("Enter the public key of the person to add."), "add", _("Add to Workspace"), ADW_RESPONSE_SUGGESTED);
  community_entry(dialog, _("Public Key (npub)"));
  g_signal_connect_object(dialog, "response", G_CALLBACK(add_workspace_response), widget, 0);
  gh_buzz_ui_present_dialog(community_window(widget), ADW_DIALOG(dialog));
}

static void
workspace_member_response(AdwAlertDialog *dialog, const gchar *response, GtkWidget *widget)
{
  const gchar *key = g_object_get_data(G_OBJECT(dialog), "member-key");
  if (g_str_equal(response, "remove"))
    send_community(widget, GH_BUZZ_KIND_RELAY_REMOVE, key, NULL);
  else if (g_str_equal(response, "admin") || g_str_equal(response, "member"))
    send_community(widget, GH_BUZZ_KIND_RELAY_ROLE, key, response);
}

void
gh_buzz_admin_ui_workspace_member(GtkWidget *widget, const gchar *pubkey)
{
  CommunityPanel *panel = g_object_get_data(G_OBJECT(widget), "community-panel");
  GhWindow *window = community_window(widget);
  if (!window || !gh_buzz_admin_can_manage_workspace(panel->workspace))
    return;
  const gchar *role = gh_buzz_workspace_get_member_role(panel->workspace, pubkey);
  gboolean self = g_strcmp0(pubkey, gh_buzz_workspace_get_account(panel->workspace)) == 0;
  AdwAlertDialog *dialog = community_alert(self ? _("Leave Workspace?") : _("Manage Workspace Member"),
    self ? _("Leaving would remove your access to this workspace. The relay may refuse this request.") :
           _("Removing this member will revoke their Workspace access."),
    "remove", self ? _("Leave Workspace") : _("Remove Member"), ADW_RESPONSE_DESTRUCTIVE);
  if (g_strcmp0(gh_buzz_admin_workspace_role(panel->workspace), "owner") == 0) {
    if (g_strcmp0(role, "member") == 0)
      adw_alert_dialog_add_response(dialog, "admin", _("Make Admin"));
    else {
      adw_alert_dialog_add_response(dialog, "member", _("Make Member"));
      adw_alert_dialog_set_response_appearance(dialog, "member", ADW_RESPONSE_DESTRUCTIVE);
    }
  }
  g_object_set_data_full(G_OBJECT(dialog), "member-key", g_strdup(pubkey), g_free);
  g_signal_connect_object(dialog, "response", G_CALLBACK(workspace_member_response), widget, 0);
  gh_buzz_ui_present_dialog(window, ADW_DIALOG(dialog));
}

static void
icon_response(AdwAlertDialog *dialog, const gchar *response, GtkWidget *widget)
{
  if (g_str_equal(response, "clear"))
    send_community(widget, GH_BUZZ_KIND_RELAY_ICON, NULL, "");
  else if (g_str_equal(response, "set")) {
    const gchar *url = gtk_editable_get_text(GTK_EDITABLE(adw_alert_dialog_get_extra_child(dialog)));
    if (*url)
      send_community(widget, GH_BUZZ_KIND_RELAY_ICON, NULL, url);
  }
}

static void
edit_workspace_icon(GtkButton *button, GtkWidget *widget)
{
  (void)button;
  AdwAlertDialog *dialog = community_alert(_("Set Workspace Icon"),
    _("Enter the HTTPS address of an image."), "set", _("Set Icon"), ADW_RESPONSE_SUGGESTED);
  community_entry(dialog, _("Image URL"));
  adw_alert_dialog_add_response(dialog, "clear", _("Clear Icon"));
  adw_alert_dialog_set_response_appearance(dialog, "clear", ADW_RESPONSE_DESTRUCTIVE);
  g_signal_connect_object(dialog, "response", G_CALLBACK(icon_response), widget, 0);
  gh_buzz_ui_present_dialog(community_window(widget), ADW_DIALOG(dialog));
}

static void
icon_uploaded(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GtkWidget) widget = take_widget(data);
  g_autoptr(GhBuzzMediaDescriptor) descriptor = gh_buzz_media_upload_finish(GH_BUZZ_MEDIA(source), result, NULL);
  if (!widget)
    return;
  CommunityPanel *panel = g_object_get_data(G_OBJECT(widget), "community-panel");
  if (descriptor && gh_buzz_admin_can_manage_workspace(panel->workspace)) {
    community_status(panel->status, _("Sending request…"));
    gh_buzz_admin_community_uploaded_icon_async(panel->workspace, descriptor->url,
                                               community_done, weak_widget(widget));
  } else {
    community_status(panel->status, _("Could not upload the Workspace icon"));
  }
}

static void
icon_file_chosen(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GtkWidget) widget = take_widget(data);
  g_autoptr(GFile) file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, NULL);
  if (!widget || !file)
    return;
  CommunityPanel *panel = g_object_get_data(G_OBJECT(widget), "community-panel");
  if (!gh_buzz_admin_can_manage_workspace(panel->workspace))
    return;
  g_autoptr(GhBuzzMedia) media = gh_buzz_workspace_dup_media(panel->workspace);
  if (!media) {
    community_status(panel->status, _("Workspace uploads are unavailable"));
    return;
  }
  community_status(panel->status, _("Uploading icon…"));
  gh_buzz_media_upload_async(media, NULL, file, NULL, icon_uploaded, weak_widget(widget));
}

static void
icon_upload_response(AdwAlertDialog *dialog, const gchar *response, GtkWidget *widget)
{
  (void)dialog;
  GhWindow *window = community_window(widget);
  if (!window || !g_str_equal(response, "upload"))
    return;
  g_autoptr(GtkFileDialog) chooser = gtk_file_dialog_new();
  gtk_file_dialog_set_title(chooser, _("Choose Workspace Icon"));
  GtkFileFilter *images = gtk_file_filter_new();
  gtk_file_filter_set_name(images, _("Images"));
  gtk_file_filter_add_mime_type(images, "image/*");
  g_autoptr(GListStore) filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
  g_list_store_append(filters, images);
  g_object_unref(images);
  gtk_file_dialog_set_filters(chooser, G_LIST_MODEL(filters));
  gtk_file_dialog_open(chooser, GTK_WINDOW(window), NULL, icon_file_chosen, weak_widget(widget));
}

static void
upload_workspace_icon(GtkButton *button, GtkWidget *widget)
{
  (void)button;
  AdwAlertDialog *dialog = community_alert(_("Upload Workspace Icon?"),
    _("The image will be stored unencrypted on this workspace’s relay."),
    "upload", _("Choose Image"), ADW_RESPONSE_SUGGESTED);
  g_signal_connect_object(dialog, "response", G_CALLBACK(icon_upload_response), widget, 0);
  gh_buzz_ui_present_dialog(community_window(widget), ADW_DIALOG(dialog));
}

static void
panel_authority(GtkWidget *widget)
{
  CommunityPanel *panel = g_object_get_data(G_OBJECT(widget), "community-panel");
  gtk_widget_set_visible(panel->controls, gh_buzz_admin_can_manage_workspace(panel->workspace));
}

static void
icon_changed(GhBuzzWorkspace *workspace, GParamSpec *pspec, AdwActionRow *row)
{
  (void)pspec;
  const gchar *icon = gh_buzz_workspace_get_icon(workspace);
  adw_action_row_set_subtitle(row, icon && *icon ?
    (g_str_has_prefix(icon, "https://") ? icon : _("Configured on the relay")) : _("No icon configured"));
}

GtkWidget *
gh_buzz_admin_ui_workspace_controls(GhBuzzWorkspace *workspace, gboolean members)
{
  g_autoptr(GtkBuilder) builder = gtk_builder_new_from_resource(members ?
    RESOURCE "members-page.ui" : RESOURCE "workspace-info-page.ui");
  GtkWidget *widget = OBJ(builder, GTK_WIDGET, "panel");
  CommunityPanel *panel = g_new0(CommunityPanel, 1);
  panel->workspace = g_object_ref(workspace);
  panel->members = members;
  panel->status = OBJ(builder, GTK_LABEL, "notice");
  panel->controls = OBJ(builder, GTK_WIDGET, "controls");
  g_object_set_data_full(G_OBJECT(widget), "community-panel", panel, community_panel_free);
  if (members) {
    g_signal_connect(OBJ(builder, GTK_BUTTON, "add"), "clicked", G_CALLBACK(add_workspace_member), widget);
    g_signal_connect(OBJ(builder, GTK_BUTTON, "invites"), "clicked", G_CALLBACK(show_invites), widget);
  } else {
    AdwActionRow *row = OBJ(builder, ADW_ACTION_ROW, "icon");
    icon_changed(workspace, NULL, row);
    g_signal_connect_object(workspace, "notify::icon", G_CALLBACK(icon_changed), row, 0);
    g_signal_connect(OBJ(builder, GTK_BUTTON, "edit"), "clicked", G_CALLBACK(edit_workspace_icon), widget);
    g_signal_connect(OBJ(builder, GTK_BUTTON, "upload"), "clicked", G_CALLBACK(upload_workspace_icon), widget);
  }
  panel_authority(widget);
  g_signal_connect_object(workspace, "notify::state", G_CALLBACK(panel_authority), widget, G_CONNECT_SWAPPED);
  g_signal_connect_object(workspace, "notify::roster-available", G_CALLBACK(panel_authority), widget, G_CONNECT_SWAPPED);
  g_signal_connect_object(gh_buzz_workspace_get_roster(workspace), "items-changed",
                          G_CALLBACK(panel_authority), widget, G_CONNECT_SWAPPED);
  return g_object_ref(widget);
}

typedef struct {
  GhBuzzWorkspace *workspace;
  GtkWidget *actions, *next;
  AdwPreferencesGroup *rows;
  GtkLabel *status;
  GCancellable *cancel;
  gchar *cursor;
  GWeakRef secret_dialog;
  gboolean pending;
} InvitePage;

static void refresh_invites(GtkWidget *, const gchar *);

static void
invite_page_free(gpointer data)
{
  InvitePage *p = data;
  g_cancellable_cancel(p->cancel);
  g_object_unref(p->cancel);
  g_object_unref(p->workspace);
  g_weak_ref_clear(&p->secret_dialog);
  g_free(p->cursor);
  g_free(p);
}

static void
clear_invite_rows(InvitePage *p)
{
  /* Rows are tracked by the page; the group's children include internal boxes. */
  GPtrArray *rows = g_object_get_data(G_OBJECT(p->rows), "invite-rows");
  for (guint i = 0; i < rows->len; i++)
    adw_preferences_group_remove(p->rows, g_ptr_array_index(rows, i));
  g_ptr_array_set_size(rows, 0);
  g_clear_pointer(&p->cursor, g_free);
  gtk_widget_set_visible(p->next, FALSE);
}

static gboolean
invite_busy(GtkWidget *page, const gchar *status)
{
  InvitePage *p = g_object_get_data(G_OBJECT(page), "invite-page");
  if (p->pending || !gh_buzz_admin_can_manage_workspace(p->workspace))
    return FALSE;
  p->pending = TRUE;
  gtk_widget_set_sensitive(p->actions, FALSE);
  gtk_widget_set_sensitive(GTK_WIDGET(p->rows), FALSE);
  community_status(p->status, status);
  return TRUE;
}

static void
revoke_response(AdwAlertDialog *dialog, const gchar *id, GtkWidget *page);

static void
revoke_clicked(GtkButton *button, GtkWidget *page)
{
  AdwAlertDialog *dialog = community_alert(_("Revoke Invite?"),
    _("This link will no longer let anyone join the workspace."), "revoke", _("Revoke Invite"),
    ADW_RESPONSE_DESTRUCTIVE);
  g_object_set_data_full(G_OBJECT(dialog), "invite-id",
    g_strdup(g_object_get_data(G_OBJECT(button), "invite-id")), g_free);
  g_signal_connect_object(dialog, "response", G_CALLBACK(revoke_response), page, 0);
  gh_buzz_ui_present_dialog(community_window(page), ADW_DIALOG(dialog));
}

static void
show_invite_rows(GtkWidget *page, GhBuzzInvites *invites)
{
  InvitePage *p = g_object_get_data(G_OBJECT(page), "invite-page");
  clear_invite_rows(p);
  GPtrArray *rows = g_object_get_data(G_OBJECT(p->rows), "invite-rows");
  for (guint i = 0; i < invites->rows->len; i++) {
    GhBuzzInviteRow *invite = g_ptr_array_index(invites->rows, i);
    g_autoptr(GDateTime) created = g_date_time_new_from_unix_local(invite->created_at);
    g_autoptr(GDateTime) expires = invite->expires_at ? g_date_time_new_from_unix_local(invite->expires_at) : NULL;
    g_autofree gchar *date = created ? g_date_time_format(created, "%x %X") : g_strdup(_("Unknown date"));
    g_autofree gchar *expiry = expires ? g_date_time_format(expires, "%x %X") : NULL;
    g_autofree gchar *title = g_strdup_printf(_("Created %s"), date);
    g_autofree gchar *status = invite->revoked ? g_strdup(_("Revoked")) :
      expiry ? g_strdup_printf(_("Expires %s"), expiry) : g_strdup(_("Never expires"));
    g_autofree gchar *uses = invite->max_uses ?
      g_strdup_printf(_("%lld of %lld uses"), (long long)invite->use_count, (long long)invite->max_uses) :
      g_strdup_printf(_("Uses: %lld (unlimited)"), (long long)invite->use_count);
    g_autofree gchar *subtitle = g_strdup_printf("%s\n%s", status, uses);
    AdwActionRow *row = ADW_ACTION_ROW(adw_action_row_new());
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
    adw_action_row_set_subtitle(row, subtitle);
    if (!invite->revoked) {
      GtkWidget *button = gtk_button_new_with_label(_("Revoke…"));
      gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
      g_object_set_data_full(G_OBJECT(button), "invite-id", g_strdup(invite->id), g_free);
      g_signal_connect_object(button, "clicked", G_CALLBACK(revoke_clicked), page, 0);
      adw_action_row_add_suffix(row, button);
    }
    adw_preferences_group_add(p->rows, GTK_WIDGET(row));
    g_ptr_array_add(rows, row);
  }
  p->cursor = g_strdup(invites->next_before);
  gtk_widget_set_visible(p->next, p->cursor != NULL);
  community_status(p->status, invites->rows->len ? NULL : _("No invites on this page"));
}

static void
copy_invite(AdwAlertDialog *dialog, const gchar *response, GtkWidget *page)
{
  InvitePage *p = g_object_get_data(G_OBJECT(page), "invite-page");
  if (g_str_equal(response, "copy") && gh_buzz_admin_can_manage_workspace(p->workspace))
    gdk_clipboard_set_text(gtk_widget_get_clipboard(page), adw_alert_dialog_get_body(dialog));
  adw_alert_dialog_set_body(dialog, "");
}

static void
invites_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autoptr(GtkWidget) page = take_widget(data);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhBuzzInvites) invites = gh_buzz_http_invites_finish(result, &error);
  if (!page)
    return;
  InvitePage *p = g_object_get_data(G_OBJECT(page), "invite-page");
  p->pending = FALSE;
  gtk_widget_set_sensitive(p->actions, TRUE);
  gtk_widget_set_sensitive(GTK_WIDGET(p->rows), TRUE);
  if (!gtk_widget_get_mapped(page) || !gh_buzz_admin_can_manage_workspace(p->workspace))
    return;
  if (!invites) {
    community_status(p->status, error->message);
    return;
  }
  if (invites->rows) {
    show_invite_rows(page, invites);
    return;
  }
  GhWindow *window = community_window(page);
  if (invites->link && window) {
    AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(_("Invite Link"), invites->link));
    adw_alert_dialog_add_responses(dialog, "close", _("Close"), "copy", _("Copy Link"), NULL);
    adw_alert_dialog_set_close_response(dialog, "close");
    adw_alert_dialog_set_response_appearance(dialog, "copy", ADW_RESPONSE_SUGGESTED);
    g_weak_ref_set(&p->secret_dialog, dialog);
    g_signal_connect_object(dialog, "response", G_CALLBACK(copy_invite), page, 0);
    gh_buzz_ui_present_dialog(window, ADW_DIALOG(dialog));
  }
  refresh_invites(page, NULL);
}

static void
refresh_invites(GtkWidget *page, const gchar *before)
{
  InvitePage *p = g_object_get_data(G_OBJECT(page), "invite-page");
  if (invite_busy(page, _("Loading invites…")))
    gh_buzz_http_invite_list_async(p->workspace, before, p->cancel, invites_done, weak_widget(page));
}

static void
revoke_response(AdwAlertDialog *dialog, const gchar *id, GtkWidget *page)
{
  InvitePage *p = g_object_get_data(G_OBJECT(page), "invite-page");
  if (g_str_equal(id, "revoke") && invite_busy(page, _("Revoking invite…")))
    gh_buzz_http_invite_revoke_async(p->workspace, g_object_get_data(G_OBJECT(dialog), "invite-id"),
      p->cancel, invites_done, weak_widget(page));
}

static void
mint_invite(GtkWidget *page, guint days, guint uses, gboolean confirmed)
{
  InvitePage *p = g_object_get_data(G_OBJECT(page), "invite-page");
  if (invite_busy(page, _("Creating invite…")))
    gh_buzz_http_invite_mint_async(p->workspace, days * 86400, uses, !days, confirmed,
                                 p->cancel, invites_done, weak_widget(page));
}

static void
mint_confirmed(AdwAlertDialog *dialog, const gchar *response, GtkWidget *page)
{
  if (g_str_equal(response, "mint"))
    mint_invite(page, 0, GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(dialog), "uses")), TRUE);
}

static void
mint_response(AdwAlertDialog *dialog, const gchar *response, GtkWidget *page)
{
  if (!g_str_equal(response, "mint"))
    return;
  GtkSpinButton *days = g_object_get_data(G_OBJECT(dialog), "days");
  GtkSpinButton *uses = g_object_get_data(G_OBJECT(dialog), "uses");
  gtk_spin_button_update(days);
  gtk_spin_button_update(uses);
  guint ttl = gtk_spin_button_get_value_as_int(days);
  guint limit = gtk_spin_button_get_value_as_int(uses);
  if (ttl) {
    mint_invite(page, ttl, limit, FALSE);
    return;
  }
  AdwAlertDialog *confirm = community_alert(_("Create an Invite That Never Expires?"),
    _("Anyone with the link can use it until it is revoked or reaches its use limit."),
    "mint", _("Create Invite"), ADW_RESPONSE_SUGGESTED);
  g_object_set_data(G_OBJECT(confirm), "uses", GUINT_TO_POINTER(limit));
  g_signal_connect_object(confirm, "response", G_CALLBACK(mint_confirmed), page, 0);
  gh_buzz_ui_present_dialog(community_window(page), ADW_DIALOG(confirm));
}

static void
invite_spin(AdwAlertDialog *dialog, GtkBox *box, const gchar *id, const gchar *title, guint max, guint value)
{
  GtkWidget *spin = gtk_spin_button_new_with_range(0, max, 1);
  gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), value);
  GtkWidget *label = gtk_label_new_with_mnemonic(title);
  gtk_label_set_wrap(GTK_LABEL(label), TRUE);
  gtk_label_set_mnemonic_widget(GTK_LABEL(label), spin);
  gtk_box_append(box, label);
  gtk_box_append(box, spin);
  g_object_set_data(G_OBJECT(dialog), id, spin);
}

static void
mint_clicked(GtkButton *button, GtkWidget *page)
{
  (void)button;
  AdwAlertDialog *dialog = community_alert(_("Create Workspace Invite"),
    _("Anyone with the link can join this workspace. Share it only with people you trust."),
    "mint", _("Create Invite"), ADW_RESPONSE_SUGGESTED);
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  invite_spin(dialog, GTK_BOX(box), "days", _("_Expires After Days (0 for no expiry)"), 30, 7);
  invite_spin(dialog, GTK_BOX(box), "uses", _("_Use Limit (0 for unlimited)"), 10000, 0);
  adw_alert_dialog_set_extra_child(dialog, box);
  g_signal_connect_object(dialog, "response", G_CALLBACK(mint_response), page, 0);
  gh_buzz_ui_present_dialog(community_window(page), ADW_DIALOG(dialog));
}

static void
refresh_clicked(GtkButton *button, GtkWidget *page)
{
  (void)button;
  refresh_invites(page, NULL);
}

static void
next_clicked(GtkButton *button, GtkWidget *page)
{
  (void)button;
  InvitePage *p = g_object_get_data(G_OBJECT(page), "invite-page");
  if (p->cursor)
    refresh_invites(page, p->cursor);
}

static void
invite_authority(GtkWidget *page)
{
  InvitePage *p = g_object_get_data(G_OBJECT(page), "invite-page");
  gboolean allowed = gh_buzz_admin_can_manage_workspace(p->workspace);
  gtk_widget_set_visible(p->actions, allowed);
  gtk_widget_set_visible(GTK_WIDGET(p->rows), allowed);
  if (allowed)
    return;
  g_autoptr(AdwAlertDialog) dialog = g_weak_ref_get(&p->secret_dialog);
  if (dialog) {
    adw_alert_dialog_set_body(dialog, "");
    gh_dialog_force_close(ADW_DIALOG(dialog));
  }
  g_cancellable_cancel(p->cancel);
  g_clear_object(&p->cancel);
  p->cancel = g_cancellable_new();
  clear_invite_rows(p);
  community_status(p->status, _("You can’t manage invites in this workspace"));
}

static void
show_invites(GtkButton *button, GtkWidget *widget)
{
  (void)button;
  GtkWidget *nav = gtk_widget_get_ancestor(widget, ADW_TYPE_NAVIGATION_VIEW);
  CommunityPanel *panel = g_object_get_data(G_OBJECT(widget), "community-panel");
  if (!nav || !gh_buzz_admin_can_manage_workspace(panel->workspace))
    return;
  g_autoptr(GtkBuilder) builder = gtk_builder_new_from_resource(RESOURCE "invites-page.ui");
  GtkWidget *page = OBJ(builder, GTK_WIDGET, "page");
  InvitePage *p = g_new0(InvitePage, 1);
  p->workspace = g_object_ref(panel->workspace);
  p->cancel = g_cancellable_new();
  p->status = OBJ(builder, GTK_LABEL, "notice");
  p->rows = OBJ(builder, ADW_PREFERENCES_GROUP, "rows");
  p->actions = OBJ(builder, GTK_WIDGET, "actions");
  p->next = OBJ(builder, GTK_WIDGET, "next");
  g_weak_ref_init(&p->secret_dialog, NULL);
  g_object_set_data_full(G_OBJECT(p->rows), "invite-rows", g_ptr_array_new(), (GDestroyNotify)g_ptr_array_unref);
  g_object_set_data_full(G_OBJECT(page), "invite-page", p, invite_page_free);
  g_signal_connect(OBJ(builder, GTK_BUTTON, "mint"), "clicked", G_CALLBACK(mint_clicked), page);
  g_signal_connect(OBJ(builder, GTK_BUTTON, "refresh"), "clicked", G_CALLBACK(refresh_clicked), page);
  g_signal_connect(p->next, "clicked", G_CALLBACK(next_clicked), page);
  g_signal_connect_object(p->workspace, "notify::state", G_CALLBACK(invite_authority), page, G_CONNECT_SWAPPED);
  g_signal_connect_object(p->workspace, "notify::roster-available", G_CALLBACK(invite_authority), page, G_CONNECT_SWAPPED);
  g_signal_connect_object(gh_buzz_workspace_get_roster(p->workspace), "items-changed",
                          G_CALLBACK(invite_authority), page, G_CONNECT_SWAPPED);
  adw_navigation_view_push(ADW_NAVIGATION_VIEW(nav), ADW_NAVIGATION_PAGE(page));
  refresh_invites(page, NULL);
}

GhBuzzWorkspace *
gh_buzz_admin_ui_invite_workspace(AdwNavigationPage *page)
{
  InvitePage *p = page ? g_object_get_data(G_OBJECT(page), "invite-page") : NULL;
  return p ? p->workspace : NULL;
}

static void refresh(Form *form);
static void rebuild_members(Form *form);
static void load_fields(Form *form, gboolean preserve_draft);

static void
clear_op(Form *form)
{
  if (form->op_handler)
    g_clear_signal_handler(&form->op_handler, form->op);
  g_clear_object(&form->op);
  g_clear_pointer(&form->baseline, g_free);
}

static void
form_free(gpointer data)
{
  Form *form = data;
  clear_op(form);
  g_clear_object(&form->workspace);
  g_clear_object(&form->room);
  g_clear_pointer(&form->member_rows, g_ptr_array_unref);
  for (guint i = 0; i < GH_BUZZ_ADMIN_N_FIELDS; i++)
    g_free(form->original[i]);
  g_free(form->id);
  g_free(form);
}

static Form *
new_form(GtkBuilder *builder, GhBuzzWorkspace *workspace)
{
  Form *form = g_new0(Form, 1);
  form->dialog = OBJ(builder, ADW_DIALOG, "dialog");
  form->workspace = g_object_ref(workspace);
  form->submit = OBJ(builder, GTK_WIDGET, "submit");
  form->status = OBJ(builder, ADW_ACTION_ROW, "status");
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(form->status), FALSE);
  adw_action_row_set_title_lines(form->status, 0);
  g_object_set_data_full(G_OBJECT(form->dialog), "buzz-channel-form", form, form_free);
  return form;
}

static void
status_text(Form *form, const gchar *text)
{
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(form->status), text ? text : "");
  gtk_widget_set_visible(GTK_WIDGET(form->status), text != NULL);
}

static const gchar *
choice(GtkWidget *row, const gchar *first, const gchar *second)
{
  return adw_combo_row_get_selected(ADW_COMBO_ROW(row)) == 0 ? first : second;
}

static const gchar *
value_of(Form *form, GhBuzzAdminField field)
{
  GtkWidget *row = form->row[field];
  if (!row)
    return NULL;
  if (ADW_IS_ENTRY_ROW(row))
    return gtk_editable_get_text(GTK_EDITABLE(row));
  if (ADW_IS_SWITCH_ROW(row))
    return adw_switch_row_get_active(ADW_SWITCH_ROW(row)) ? "true" : "false";
  return field == GH_BUZZ_ADMIN_VISIBILITY ? choice(row, "open", "private") :
    choice(row, "member", "guest");
}

static void
person_result(const gchar *key, GhBuzzPersonOutcome outcome, const gchar *reason, gpointer data)
{
  GString *text = data;
  if (text->len)
    g_string_append_c(text, '\n');
  switch (outcome) {
  case GH_BUZZ_PERSON_ADDED: g_string_append_printf(text, _("Added: %s"), key); break;
  case GH_BUZZ_PERSON_UPDATED: g_string_append_printf(text, _("Role changed: %s"), key); break;
  case GH_BUZZ_PERSON_ALREADY: g_string_append_printf(text, _("Already a member: %s"), key); break;
  case GH_BUZZ_PERSON_REJECTED: g_string_append_printf(text, _("Not added: %s (%s)"), key, reason); break;
  }
}

static const gchar *
snapshot_id(Form *form, gint kind)
{
  const GhNip29Group *group = gh_nip29_room_get_group(form->room);
  return group ? gh_nip29_group_get_snapshot_id(group, kind, NULL) : NULL;
}

static void
operation_changed(GhNip29Op *op, GParamSpec *pspec, Form *form)
{
  (void)pspec;
  if (gh_buzz_workspace_get_state(form->workspace) != GH_BUZZ_READY)
    return;
  if (!form->room) {
    g_autoptr(GhNip29Room) created = gh_buzz_workspace_dup_channel_room(form->workspace, form->id);
    if (created) {
      adw_dialog_close(form->dialog);
      return;
    }
  }
  GhNip29OpResult result = gh_nip29_op_get_result(op);
  const gchar *message = gh_nip29_op_get_relay_message(op);
  gint kind = gh_nip29_op_get_kind(op);
  g_autoptr(GString) people = g_string_new(NULL);
  gboolean report = kind == NOSTR_KIND_SIMPLE_GROUP_ADD_USER &&
    gh_nip29_op_result_is_final(result) && gh_buzz_admin_member_results(message, person_result, people);
  status_text(form, _("Sending to the workspace…"));
  if (result == GH_NIP29_OP_ACCEPTED || result == GH_NIP29_OP_DUPLICATE) {
    status_text(form, report ? people->str : _("Relay receipt received. Waiting for channel state…"));
    if (!form->room) {
      refresh(form);
      return;
    }
    if (!gh_nip29_room_get_buzz_access(form->room)) {
      status_text(form, _("This channel is no longer available."));
      clear_op(form);
    } else if ((kind == NOSTR_KIND_SIMPLE_GROUP_EDIT_METADATA &&
                gh_buzz_admin_patch_matches(form->room, op)) || report ||
               ((kind == NOSTR_KIND_SIMPLE_GROUP_ADD_USER || kind == NOSTR_KIND_SIMPLE_GROUP_REMOVE_USER) &&
                g_strcmp0(form->baseline, snapshot_id(form, NOSTR_KIND_SIMPLE_GROUP_MEMBERS)))) {
      if (!report)
        status_text(form, _("Channel state refreshed from the relay."));
      clear_op(form);
      if (kind == NOSTR_KIND_SIMPLE_GROUP_EDIT_METADATA)
        load_fields(form, FALSE);
    }
  } else if (gh_nip29_op_result_is_final(result)) {
    if (form->name_error && gh_buzz_admin_duplicate_name(message)) {
      gtk_widget_set_visible(GTK_WIDGET(form->name_error), TRUE);
      gtk_widget_add_css_class(form->row[GH_BUZZ_ADMIN_NAME], "error");
      gtk_widget_grab_focus(form->row[GH_BUZZ_ADMIN_NAME]);
      status_text(form, NULL);
    } else if (report) {
      status_text(form, people->str);
    } else if (message && g_str_has_prefix(message, "invalid: a private channel with other members")) {
      status_text(form, _("A private channel with other members cannot be made open."));
    } else {
      g_autofree gchar *reason = message && *message ?
        g_strdup_printf(_("Channel change not confirmed: %s"), message) : NULL;
      status_text(form, reason ? reason : _("The workspace did not confirm the channel change."));
    }
    clear_op(form);
  }
  refresh(form);
  if (form->room)
    rebuild_members(form);
}

static void
watch(Form *form, GhNip29Op *op, const GError *error)
{
  if (!op) {
    status_text(form, g_error_matches(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED) ?
      _("Your channel permissions have changed.") : _("Could not send the channel change."));
    return;
  }
  form->op = op;
  if (form->room) {
    gint kind = gh_nip29_op_get_kind(op) == NOSTR_KIND_SIMPLE_GROUP_EDIT_METADATA ?
      NOSTR_KIND_SIMPLE_GROUP_METADATA : NOSTR_KIND_SIMPLE_GROUP_MEMBERS;
    form->baseline = g_strdup(snapshot_id(form, kind));
  }
  form->op_handler = g_signal_connect(op, "notify::result", G_CALLBACK(operation_changed), form);
  operation_changed(op, NULL, form);
}

static void
admin_operation_ready(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GtkWidget) dialog = take_widget(data);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNip29Op) op = gh_buzz_admin_operation_finish(GH_BUZZ_WORKSPACE(source), result, &error);
  if (!dialog)
    return;
  Form *form = g_object_get_data(G_OBJECT(dialog), "buzz-channel-form");
  form->saving = FALSE;
  if (op && !form->room)
    form->id = g_strdup(gh_nip29_op_get_group_id(op));
  watch(form, g_steal_pointer(&op), error);
  refresh(form);
}

static void
begin_save(Form *form)
{
  form->saving = TRUE;
  status_text(form, _("Sending to the workspace…"));
  refresh(form);
}

static void
create_clicked(GtkButton *button, Form *form)
{
  (void)button;
  if (form->op || form->saving)
    return;
  gtk_widget_set_visible(GTK_WIDGET(form->name_error), FALSE);
  gtk_widget_remove_css_class(form->row[GH_BUZZ_ADMIN_NAME], "error");
  g_clear_pointer(&form->id, g_free);
  g_autofree gchar *name = g_strdup(value_of(form, GH_BUZZ_ADMIN_NAME));
  g_strstrip(name);
  begin_save(form);
  gh_buzz_admin_create_async(form->workspace, name, value_of(form, GH_BUZZ_ADMIN_ABOUT),
    choice(GTK_WIDGET(form->type), "stream", "forum"),
    g_str_equal(value_of(form, GH_BUZZ_ADMIN_VISIBILITY), "private"),
    gtk_widget_get_visible(form->row[GH_BUZZ_ADMIN_UNLISTED]) &&
      g_str_equal(value_of(form, GH_BUZZ_ADMIN_UNLISTED), "true"),
    gtk_widget_get_visible(form->row[GH_BUZZ_ADMIN_ADMIN_ADDS]) &&
      g_str_equal(value_of(form, GH_BUZZ_ADMIN_ADMIN_ADDS), "true"),
    admin_operation_ready, weak_widget(GTK_WIDGET(form->dialog)));
}

static void
model_changed(GListModel *model, guint pos, guint removed, guint added, AdwDialog *dialog)
{
  (void)model; (void)pos; (void)removed; (void)added;
  Form *form = g_object_get_data(G_OBJECT(dialog), "buzz-channel-form");
  if (form->op)
    operation_changed(form->op, NULL, form);
  else
    refresh(form);
}

static void
channel_read_finished(GhBuzzWorkspace *workspace, const gchar *id, AdwDialog *dialog)
{
  (void)workspace;
  Form *form = g_object_get_data(G_OBJECT(dialog), "buzz-channel-form");
  if (!form->op || g_strcmp0(id, gh_nip29_op_get_group_id(form->op)))
    return;
  GhNip29OpResult result = gh_nip29_op_get_result(form->op);
  if (result != GH_NIP29_OP_ACCEPTED && result != GH_NIP29_OP_DUPLICATE)
    return;
  /* A successful read that doesn't show the intended state is inconclusive
   * too. Don't report rejection or encourage a second create. */
  status_text(form, _("The relay accepted the request, but the channel change is not yet confirmed."));
}

static void
workspace_changed(GhBuzzWorkspace *workspace, GParamSpec *pspec, AdwDialog *dialog)
{
  (void)pspec;
  if (gh_buzz_workspace_get_state(workspace) != GH_BUZZ_READY)
    adw_dialog_close(dialog);
}

static void
field_changed(GtkWidget *row, Form *form)
{
  (void)row;
  refresh(form);
}

static void
choice_changed(GtkWidget *row, GParamSpec *pspec, Form *form)
{
  (void)pspec;
  field_changed(row, form);
}

void
gh_buzz_admin_ui_create(GhWindow *window, GhBuzzWorkspace *workspace)
{
  if (!gh_buzz_admin_can_create(workspace))
    return;
  g_autoptr(GtkBuilder) builder = gtk_builder_new_from_resource(RESOURCE "new-channel-dialog.ui");
  Form *form = new_form(builder, workspace);
  form->row[GH_BUZZ_ADMIN_NAME] = OBJ(builder, GTK_WIDGET, "name");
  form->row[GH_BUZZ_ADMIN_ABOUT] = OBJ(builder, GTK_WIDGET, "about");
  form->row[GH_BUZZ_ADMIN_VISIBILITY] = OBJ(builder, GTK_WIDGET, "visibility");
  form->row[GH_BUZZ_ADMIN_UNLISTED] = OBJ(builder, GTK_WIDGET, "unlisted");
  form->row[GH_BUZZ_ADMIN_ADMIN_ADDS] = OBJ(builder, GTK_WIDGET, "admin_adds");
  form->type = OBJ(builder, ADW_COMBO_ROW, "type");
  form->name_error = OBJ(builder, ADW_ACTION_ROW, "name_error");
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(form->name_error),
                               _("An open channel with this name already exists."));
  gtk_widget_set_visible(form->row[GH_BUZZ_ADMIN_UNLISTED],
    gh_buzz_workspace_supports_extension(workspace, "buzz-unlisted-channels"));
  gtk_widget_set_visible(form->row[GH_BUZZ_ADMIN_ADMIN_ADDS],
    gh_buzz_workspace_supports_extension(workspace, "buzz-admin-adds"));
  g_signal_connect(form->row[GH_BUZZ_ADMIN_NAME], "changed", G_CALLBACK(field_changed), form);
  g_signal_connect(form->submit, "clicked", G_CALLBACK(create_clicked), form);
  g_signal_connect_swapped(OBJ(builder, GTK_WIDGET, "cancel"), "clicked",
                           G_CALLBACK(adw_dialog_close), form->dialog);
  g_signal_connect_object(gh_buzz_workspace_get_channels(workspace), "items-changed",
                           G_CALLBACK(model_changed), form->dialog, 0);
  g_signal_connect_object(gh_buzz_workspace_get_roster(workspace), "items-changed",
                           G_CALLBACK(model_changed), form->dialog, 0);
  g_signal_connect_object(workspace, "notify::state", G_CALLBACK(workspace_changed), form->dialog, 0);
  g_signal_connect_object(workspace, "channel-read-finished", G_CALLBACK(channel_read_finished), form->dialog, 0);
  refresh(form);
  adw_dialog_set_focus(form->dialog, form->row[GH_BUZZ_ADMIN_NAME]);
  adw_dialog_set_default_widget(form->dialog, form->submit);
  gh_buzz_ui_present_dialog(window, form->dialog);
}

typedef enum { CONFIRM_ARCHIVE, CONFIRM_DELETE, CONFIRM_REMOVE } ConfirmAction;
typedef struct { AdwDialog *parent; ConfirmAction action; gchar *key; } Confirmation;

static void
confirmation_free(gpointer data)
{
  Confirmation *confirm = data;
  g_object_unref(confirm->parent);
  g_free(confirm->key);
  g_free(confirm);
}

static void
confirmed(AdwAlertDialog *dialog, const gchar *response, Confirmation *confirm)
{
  (void)dialog;
  Form *form = g_object_get_data(G_OBJECT(confirm->parent), "buzz-channel-form");
  if (form->op || form->saving || !g_str_equal(response, "apply"))
    return;
  if (confirm->action == CONFIRM_DELETE) {
    begin_save(form);
    gh_buzz_admin_delete_async(form->workspace, form->room, admin_operation_ready,
                               weak_widget(GTK_WIDGET(form->dialog)));
    return;
  }
  g_autoptr(GError) error = NULL;
  GhNip29Op *op = NULL;
  if (confirm->action == CONFIRM_REMOVE)
    op = gh_buzz_admin_remove(form->workspace, form->room, confirm->key, &error);
  else {
    GhBuzzChannelPatch patch = { .value[GH_BUZZ_ADMIN_ARCHIVED] = "true" };
    op = gh_buzz_admin_patch(form->workspace, form->room, &patch, &error);
  }
  watch(form, op, error);
}

static void
confirm_action(Form *form, ConfirmAction action, const gchar *key, const gchar *title,
               const gchar *detail, const gchar *verb)
{
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(title, detail));
  Confirmation *confirm = g_new0(Confirmation, 1);
  confirm->parent = g_object_ref(form->dialog);
  confirm->action = action;
  confirm->key = g_strdup(key);
  g_object_set_data_full(G_OBJECT(dialog), "confirmation", confirm, confirmation_free);
  adw_alert_dialog_add_responses(dialog, "cancel", _("_Cancel"), "apply", verb, NULL);
  adw_alert_dialog_set_default_response(dialog, "cancel");
  adw_alert_dialog_set_close_response(dialog, "cancel");
  adw_alert_dialog_set_response_appearance(dialog, "apply", ADW_RESPONSE_DESTRUCTIVE);
  g_signal_connect(dialog, "response", G_CALLBACK(confirmed), confirm);
  adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(form->dialog));
}

static void
archive_clicked(GtkButton *button, Form *form)
{
  (void)button;
  g_autofree gchar *archived = gh_buzz_admin_dup_field(form->room, GH_BUZZ_ADMIN_ARCHIVED);
  if (g_strcmp0(archived, "true") == 0) {
    GhBuzzChannelPatch patch = { .value[GH_BUZZ_ADMIN_ARCHIVED] = "false" };
    g_autoptr(GError) error = NULL;
    GhNip29Op *op = gh_buzz_admin_patch(form->workspace, form->room, &patch, &error);
    watch(form, op, error);
  } else {
    confirm_action(form, CONFIRM_ARCHIVE, NULL, _("Archive Channel?"),
      _("People can still read the channel, but cannot post until it is unarchived."), _("_Archive"));
  }
}

static void
delete_clicked(GtkButton *button, Form *form)
{
  (void)button;
  confirm_action(form, CONFIRM_DELETE, NULL, _("Delete Channel?"),
    _("This deletes the channel from the workspace for everyone and cannot be undone."), _("_Delete"));
}

static void
remove_clicked(GtkButton *button, Form *form)
{
  const gchar *key = g_object_get_data(G_OBJECT(button), "member-key");
  g_autofree gchar *detail = g_strdup_printf(_("Remove %s from this channel?"), key);
  confirm_action(form, CONFIRM_REMOVE, key, _("Remove Member?"), detail, _("_Remove"));
}

static GtkWidget *
action(AdwPreferencesGroup *group, const gchar *label, GCallback callback, Form *form)
{
  AdwActionRow *row = ADW_ACTION_ROW(adw_action_row_new());
  GtkWidget *button = gtk_button_new_with_mnemonic(label);
  gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
  adw_action_row_add_suffix(row, button);
  adw_action_row_set_activatable_widget(row, button);
  adw_preferences_group_add(group, GTK_WIDGET(row));
  g_signal_connect(button, "clicked", callback, form);
  return button;
}

static void
rebuild_members(Form *form)
{
  for (guint i = 0; i < form->member_rows->len; i++)
    adw_preferences_group_remove(form->members, g_ptr_array_index(form->member_rows, i));
  g_ptr_array_set_size(form->member_rows, 0);
  const GhNip29Group *group = gh_nip29_room_get_group(form->room);
  g_auto(GStrv) keys = NULL;
  if (!gh_nip29_room_get_buzz_access(form->room) || !group ||
      gh_nip29_group_dup_members(group, &keys) == GH_NIP29_MEMBERS_UNAVAILABLE)
    return;
  for (guint i = 0; keys && keys[i]; i++) {
    AdwActionRow *row = ADW_ACTION_ROW(adw_action_row_new());
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    g_autofree gchar *short_key = g_strdup_printf("%.12s…%.6s", keys[i], keys[i] + 58);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), short_key);
    gtk_widget_set_tooltip_text(GTK_WIDGET(row), keys[i]);
    if (gh_buzz_admin_can_remove(form->workspace, form->room, keys[i])) {
      GtkWidget *button = gtk_button_new_with_mnemonic(_("_Remove…"));
      gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
      gtk_widget_set_sensitive(button, !form->op);
      adw_action_row_add_suffix(row, button);
      g_object_set_data_full(G_OBJECT(button), "member-key", g_strdup(keys[i]), g_free);
      g_signal_connect(button, "clicked", G_CALLBACK(remove_clicked), form);
    }
    adw_preferences_group_add(form->members, GTK_WIDGET(row));
    g_ptr_array_add(form->member_rows, row);
  }
}

typedef struct { AdwDialog *parent; AdwDialog *picker; GtkBox *box; AdwComboRow *roles; } Picker;

static void
picker_free(gpointer data)
{
  Picker *picker = data;
  g_object_unref(picker->parent);
  g_free(picker);
}

static void
picker_apply(GtkButton *button, Picker *picker)
{
  (void)button;
  Form *form = g_object_get_data(G_OBJECT(picker->parent), "buzz-channel-form");
  g_autoptr(GPtrArray) keys = g_ptr_array_new();
  for (GtkWidget *row = gtk_widget_get_first_child(GTK_WIDGET(picker->box)); row;
       row = gtk_widget_get_next_sibling(row))
    if (gtk_check_button_get_active(GTK_CHECK_BUTTON(row)))
      g_ptr_array_add(keys, g_object_get_data(G_OBJECT(row), "member-key"));
  if (keys->len == 0 || keys->len > 100 || form->op)
    return;
  g_ptr_array_add(keys, NULL);
  const gchar *roles[] = { NULL, "member", "guest", "admin", "owner" };
  g_autoptr(GError) error = NULL;
  GhNip29Op *op = gh_buzz_admin_add(form->workspace, form->room, (const gchar *const *)keys->pdata,
    roles[adw_combo_row_get_selected(picker->roles)], &error);
  watch(form, op, error);
  adw_dialog_close(picker->picker);
}

static void
pick_toggled(GtkCheckButton *row, gpointer data)
{
  GtkWidget *button = data;
  guint selected = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "selected"));
  selected = gtk_check_button_get_active(row) ? selected + 1 : selected - 1;
  g_object_set_data(G_OBJECT(button), "selected", GUINT_TO_POINTER(selected));
  gtk_widget_set_sensitive(button, selected > 0 && selected <= 100);
}

static void
add_clicked(GtkButton *button, Form *form)
{
  (void)button;
  Picker *picker = g_new0(Picker, 1);
  picker->parent = g_object_ref(form->dialog);
  picker->picker = ADW_DIALOG(adw_dialog_new());
  g_object_set_data_full(G_OBJECT(picker->picker), "picker", picker, picker_free);
  adw_dialog_set_title(picker->picker, _("Add to Channel"));
  adw_dialog_set_content_width(picker->picker, 380);
  adw_dialog_set_content_height(picker->picker, 420);
  AdwToolbarView *view = ADW_TOOLBAR_VIEW(adw_toolbar_view_new());
  AdwHeaderBar *bar = ADW_HEADER_BAR(adw_header_bar_new());
  GtkWidget *apply = gtk_button_new_with_mnemonic(_("_Add"));
  gtk_widget_add_css_class(apply, "suggested-action");
  gtk_widget_set_sensitive(apply, FALSE);
  adw_header_bar_pack_end(bar, apply);
  adw_toolbar_view_add_top_bar(view, GTK_WIDGET(bar));
  g_signal_connect(apply, "clicked", G_CALLBACK(picker_apply), picker);
  AdwPreferencesPage *page = ADW_PREFERENCES_PAGE(adw_preferences_page_new());
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
  adw_preferences_page_add(page, group);
  const gchar *labels[] = { _("Default"), _("Member"), _("Guest"), _("Admin"), _("Owner"), NULL };
  if (!gh_buzz_admin_can_delete(form->workspace, form->room))
    labels[4] = NULL;
  if (!gh_buzz_admin_can_edit(form->workspace, form->room, GH_BUZZ_ADMIN_NAME))
    labels[3] = NULL;
  g_autoptr(GtkStringList) list = gtk_string_list_new(labels);
  picker->roles = ADW_COMBO_ROW(adw_combo_row_new());
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(picker->roles), _("Role"));
  adw_combo_row_set_model(picker->roles, G_LIST_MODEL(list));
  adw_preferences_group_add(group, GTK_WIDGET(picker->roles));
  adw_preferences_group_set_description(group, _("Select up to 100 workspace members."));
  picker->box = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 6));
  adw_preferences_group_add(group, GTK_WIDGET(picker->box));
  GListModel *roster = gh_buzz_workspace_get_roster(form->workspace);
  for (guint i = 0; i < g_list_model_get_n_items(roster); i++) {
    g_autoptr(GhBuzzMember) member = g_list_model_get_item(roster, i);
    const gchar *key = gh_buzz_member_get_pubkey(member);
    if (g_str_equal(key, gh_buzz_workspace_get_account(form->workspace)))
      continue;
    g_autofree gchar *short_key = g_strdup_printf("%.12s…%.6s", key, key + 58);
    GtkWidget *row = gtk_check_button_new_with_label(short_key);
    gtk_widget_set_tooltip_text(row, key);
    g_object_set_data_full(G_OBJECT(row), "member-key", g_strdup(key), g_free);
    g_signal_connect_object(row, "toggled", G_CALLBACK(pick_toggled), apply, 0);
    gtk_box_append(picker->box, row);
  }
  adw_toolbar_view_set_content(view, GTK_WIDGET(page));
  adw_dialog_set_child(picker->picker, GTK_WIDGET(view));
  adw_dialog_present(picker->picker, GTK_WIDGET(form->dialog));
}

static void
save_clicked(GtkButton *button, Form *form)
{
  (void)button;
  if (form->op)
    return;
  GhBuzzChannelPatch patch = {0};
  for (guint i = 0; i < GH_BUZZ_ADMIN_ARCHIVED; i++) {
    const gchar *value = value_of(form, i);
    if (g_strcmp0(value, form->original[i]) != 0)
      patch.value[i] = value;
  }
  g_autoptr(GError) error = NULL;
  GhNip29Op *op = gh_buzz_admin_patch(form->workspace, form->room, &patch, &error);
  watch(form, op, error);
}

static void
set_action(GtkWidget *button, gboolean visible, gboolean enabled)
{
  gtk_widget_set_visible(gtk_widget_get_ancestor(button, ADW_TYPE_ACTION_ROW), visible);
  gtk_widget_set_sensitive(button, enabled);
}

static void
refresh(Form *form)
{
  gboolean dirty = FALSE;
  gboolean ready = !form->op && !form->saving;
  for (guint i = 0; i < GH_BUZZ_ADMIN_ARCHIVED; i++) {
    if (!form->row[i])
      continue;
    gboolean allowed = !form->room || gh_buzz_admin_can_edit(form->workspace, form->room, i);
    gtk_widget_set_sensitive(form->row[i], ready && allowed);
    if (form->room) {
      gtk_widget_set_visible(form->row[i], allowed);
      if (allowed && g_strcmp0(value_of(form, i), form->original[i]))
        dirty = TRUE;
    }
  }
  const gchar *name = value_of(form, GH_BUZZ_ADMIN_NAME);
  g_autofree gchar *trim = name ? g_strstrip(g_strdup(name)) : NULL;
  if (!form->room) {
    gtk_widget_set_sensitive(GTK_WIDGET(form->type), ready);
    gtk_widget_set_sensitive(form->submit, ready && trim && *trim && gh_buzz_admin_can_create(form->workspace));
    return;
  }
  gtk_widget_set_sensitive(form->submit, ready && dirty && (!trim || *trim));
  if (!form->add)
    return;
  set_action(form->add, gh_buzz_admin_can_add(form->workspace, form->room) &&
             gh_buzz_workspace_get_roster_available(form->workspace), ready);
  set_action(form->delete, gh_buzz_admin_can_delete(form->workspace, form->room), ready);
  set_action(form->archive, gh_buzz_admin_can_edit(form->workspace, form->room, GH_BUZZ_ADMIN_ARCHIVED), ready);
  g_autofree gchar *archived = gh_buzz_admin_dup_field(form->room, GH_BUZZ_ADMIN_ARCHIVED);
  gtk_button_set_label(GTK_BUTTON(form->archive), g_strcmp0(archived, "true") == 0 ?
                       _("_Unarchive") : _("_Archive…"));
}

static void
load_fields(Form *form, gboolean preserve_draft)
{
  for (guint i = 0; i < GH_BUZZ_ADMIN_ARCHIVED; i++) {
    GtkWidget *row = form->row[i];
    if (!row || (preserve_draft && g_strcmp0(form->original[i], value_of(form, i))))
      continue;
    g_autofree gchar *current = gh_buzz_admin_dup_field(form->room, i);
    if (!current)
      continue;
    g_free(form->original[i]);
    form->original[i] = g_strdup(current);
    if (ADW_IS_ENTRY_ROW(row))
      gtk_editable_set_text(GTK_EDITABLE(row), current);
    else if (ADW_IS_SWITCH_ROW(row))
      adw_switch_row_set_active(ADW_SWITCH_ROW(row), g_str_equal(current, "true"));
    else
      adw_combo_row_set_selected(ADW_COMBO_ROW(row), g_str_equal(current, "private") || g_str_equal(current, "guest"));
  }
}

static void
room_changed(GhNip29Room *room, AdwDialog *dialog)
{
  Form *form = g_object_get_data(G_OBJECT(dialog), "buzz-channel-form");
  if (!gh_nip29_room_get_buzz_access(room)) {
    status_text(form, _("This channel is no longer available."));
  } else {
    gboolean pending = form->op != NULL;
    if (pending)
      operation_changed(form->op, NULL, form);
    load_fields(form, TRUE);
  }
  refresh(form);
  rebuild_members(form);
}

static void
access_changed(GhNip29Room *room, GParamSpec *pspec, AdwDialog *dialog)
{
  (void)pspec;
  room_changed(room, dialog);
}

gboolean
gh_buzz_admin_ui_has_settings(GhBuzzWorkspace *workspace, GhNip29Room *room)
{
  for (guint i = 0; i < GH_BUZZ_ADMIN_N_FIELDS; i++)
    if (gh_buzz_admin_can_edit(workspace, room, i))
      return TRUE;
  return gh_buzz_admin_can_add(workspace, room) || gh_buzz_admin_can_delete(workspace, room);
}

void
gh_buzz_admin_ui_settings(GhWindow *window, GhBuzzWorkspace *workspace, GhNip29Room *room)
{
  if (!gh_buzz_admin_ui_has_settings(workspace, room))
    return;
  g_autoptr(GtkBuilder) builder = gtk_builder_new_from_resource(RESOURCE "channel-settings-page.ui");
  Form *form = new_form(builder, workspace);
  form->room = g_object_ref(room);
  form->member_rows = g_ptr_array_new();
  form->members = OBJ(builder, ADW_PREFERENCES_GROUP, "members");
  AdwPreferencesGroup *group = OBJ(builder, ADW_PREFERENCES_GROUP, "fields");
  const gchar *labels[] = { _("Name"), _("Description"), _("Topic"), _("Purpose"), _("Visibility"),
    _("Unlisted"), _("Only Admins Can Add People"), _("Join Role"), _("Message Lifetime (Seconds)"), _("Join Automatically") };
  for (guint i = 0; i < GH_BUZZ_ADMIN_ARCHIVED; i++) {
    GtkWidget *row;
    if (i == GH_BUZZ_ADMIN_VISIBILITY || i == GH_BUZZ_ADMIN_JOIN_ROLE) {
      row = adw_combo_row_new();
      const gchar *options[] = { i == GH_BUZZ_ADMIN_VISIBILITY ? _("Open") : _("Member"),
        i == GH_BUZZ_ADMIN_VISIBILITY ? _("Private") : _("Guest"), NULL };
      g_autoptr(GtkStringList) list = gtk_string_list_new(options);
      adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(list));
      g_signal_connect(row, "notify::selected", G_CALLBACK(choice_changed), form);
    } else if (i == GH_BUZZ_ADMIN_UNLISTED || i == GH_BUZZ_ADMIN_ADMIN_ADDS || i == GH_BUZZ_ADMIN_AUTO_JOIN) {
      row = adw_switch_row_new();
      g_signal_connect(row, "notify::active", G_CALLBACK(choice_changed), form);
    } else {
      row = adw_entry_row_new();
      g_signal_connect(row, "changed", G_CALLBACK(field_changed), form);
    }
    form->row[i] = row;
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), labels[i]);
    adw_preferences_group_add(group, row);
  }
  group = OBJ(builder, ADW_PREFERENCES_GROUP, "actions");
  form->add = action(group, _("_Add to Channel…"), G_CALLBACK(add_clicked), form);
  form->archive = action(group, _("_Archive…"), G_CALLBACK(archive_clicked), form);
  form->delete = action(group, _("_Delete Channel…"), G_CALLBACK(delete_clicked), form);
  gtk_widget_add_css_class(form->delete, "destructive-action");
  g_signal_connect(form->submit, "clicked", G_CALLBACK(save_clicked), form);
  g_signal_connect_object(room, "group-changed", G_CALLBACK(room_changed), form->dialog, 0);
  g_signal_connect_object(room, "notify::buzz-access", G_CALLBACK(access_changed), form->dialog, 0);
  g_signal_connect_object(workspace, "notify::state", G_CALLBACK(workspace_changed), form->dialog, 0);
  g_signal_connect_object(workspace, "channel-read-finished", G_CALLBACK(channel_read_finished), form->dialog, 0);
  g_signal_connect_object(gh_buzz_workspace_get_roster(workspace), "items-changed",
                           G_CALLBACK(model_changed), form->dialog, 0);
  load_fields(form, FALSE);
  refresh(form);
  rebuild_members(form);
  gh_buzz_ui_present_dialog(window, form->dialog);
}
