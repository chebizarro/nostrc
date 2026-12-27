#include "gh-dialog-close.h"
#include "gh-announce.h"
#include "gh-preferences-dialog.h"
#if GROUNDHOG_HAVE_NET_SESSION
#include "gh-net-session.h"
#else
#include "gh-relay-guard.h"
#endif
#include "gh-hidden-page.h"
#include "gh-qr-code.h"
#include "gh-diagnostics.h"
#include "gh-agents-page.h"
#include "gh-relay-deny-policy.h"

#include <glib/gi18n.h>
#include <string.h>
#include <nostr-kinds.h>

/* Calls (nostrc-mqrgk.5): the ICE URL rules and the TURN credential store
 * exist only in the GStreamer WebRTC build (cmake/GroundhogCallMedia.cmake);
 * without them the Calls page is hidden and its rows gated. */
#ifndef GROUNDHOG_HAVE_CALLS
#define GROUNDHOG_HAVE_CALLS 0
#endif
#if GROUNDHOG_HAVE_CALLS
#include "gh-call-settings.h"
#endif

/* A relay scope takes at most 16 URLs (gh-relay-scope.h); the attachment
 * server list gets the same bound. */
#define GH_PREFERENCES_MAX_URLS 16

/* What every gated row says (charter §7.1: every disabled control says why). */
#define NOT_AVAILABLE N_("Not available in this version yet")

typedef enum {
  BINDING_CHOICE,  /* AdwComboRow <-> one of a fixed list of values */
  BINDING_LIST,    /* GtkListBox of URLs + AdwEntryRow to add one <-> as */
  BINDING_ADDRESS, /* AdwEntryRow, written on apply <-> s */
} BindingKind;

typedef struct {
  BindingKind kind;
  GhPreferencesDialog *self; /* borrowed: the dialog owns its bindings */
  const gchar *key;
  gboolean syncing;
  /* BINDING_CHOICE */
  AdwComboRow *row;
  GtkStringList *model;       /* the row's model: the choices, then any custom item */
  GPtrArray *values;          /* GVariant, one per choice */
  gboolean has_custom;        /* the key holds a value no choice has */
  gchar *(*custom_label)(GVariant *value);
  /* BINDING_LIST and BINDING_ADDRESS */
  AdwEntryRow *entry;
  GtkLabel *error;
  GtkListBox *list;           /* BINDING_LIST */
  GtkStringList *urls;        /* BINDING_LIST: the key's value, bound to list */
  gchar *(*normalize)(const gchar *text, gboolean allow_onion, GError **error);
  gboolean (*validate)(const gchar *text, GError **error); /* BINDING_ADDRESS */
  gboolean ordered;           /* BINDING_LIST: rows move up and down (attachment servers) */
  gint social_kind;           /* account-local URL document, not GSettings */
} Binding;

/* Whether a TURN credential is saved for the configured server and username
 * (Calls, nostrc-mqrgk.5): the secret store is asked whenever either changes. */
typedef enum {
  GH_PREFERENCES_CREDENTIAL_NEED_SERVER, /* no server or username yet: nothing to look up */
  GH_PREFERENCES_CREDENTIAL_CHECKING,
  GH_PREFERENCES_CREDENTIAL_SAVED,
  GH_PREFERENCES_CREDENTIAL_MISSING,     /* the store answered: none for this pair */
  GH_PREFERENCES_CREDENTIAL_UNAVAILABLE, /* no store answered (credential_error says) */
} GhPreferencesCredential;

struct _GhPreferencesDialog {
  AdwPreferencesDialog parent_instance;

  GhListsBackend social;
  guint64 social_generation;
  gboolean social_syncing;
  GhDraftsBackend drafts; /* NIP-37 drafts (nostrc-9lwl7.8); owner NULL without one */
  guint64 drafts_generation;
  AdwPreferencesGroup *drafts_group;
  AdwActionRow *drafts_row;
  GhBadgesBackend badges; /* NIP-58 badges (nostrc-9lwl7.13); owner NULL without one */
  guint64 badges_generation;
  AdwActionRow *badges_row;
  AdwPreferencesGroup *social_group;
  AdwSwitchRow *social_sync_row;
  AdwActionRow *social_lists_row;
  AdwPreferencesGroup *hidden_group;
  AdwActionRow *hidden_row;
  AdwActionRow *social_import_row;
  AdwAlertDialog *social_import_dialog;
  GtkWidget *server_publish_list;
  AdwActionRow *server_publish_row;
  GtkButton *server_publish_button;
  AdwAlertDialog *server_publish_dialog;
  GCancellable *server_publication;
  gchar *social_import_revision;
  AdwSwitchRow *notifications_row;
  AdwSwitchRow *buzz_presence_default_row, *buzz_typing_default_row;
  AdwComboRow *notification_privacy_row;
  AdwSwitchRow *sound_row;
  GtkLabel *notifications_note;
  AdwSwitchRow *remote_images_row;
  AdwSwitchRow *link_previews_row;
  AdwSwitchRow *private_agent_activity_row;
  AdwSwitchRow *profile_pictures_row;
  GtkLabel *web_note;
  AdwSwitchRow *filter_unknown_senders_row;
  AdwSwitchRow *verified_mls_groups_row;
  AdwSwitchRow *older_marmot_invites_row;
  AdwSwitchRow *message_previews_row;
  AdwSwitchRow *enter_sends_row;
  AdwComboRow *default_dm_protocol_row;
  AdwPreferencesGroup *disappearing_group;
  AdwComboRow *disappearing_row;
  AdwComboRow *retention_row;
  AdwComboRow *network_mode_row;
  AdwSwitchRow *allow_local_network_row;
  AdwEntryRow *tor_address_row;
  GtkLabel *tor_address_error;
  AdwActionRow *tor_status_row;
  GtkLabel *proxy_note;
  GtkLabel *tor_unavailable_note;
  GtkLabel *tor_note;
  GtkListBox *discovery_list;
  AdwEntryRow *discovery_entry;
  GtkLabel *discovery_error;
  AdwPreferencesGroup *blocked_relays_group;
  GtkListBox *blocked_relays_list;
  AdwEntryRow *blocked_relays_entry;
  GtkLabel *blocked_relays_error;
  Binding *blocked_relays_binding;
  GtkWidget *key_package_group;
  AdwActionRow *key_package_row;
  GtkWidget *key_package_setup;
  GhPreferencesKeyPackage key_package;
  AdwPreferencesGroup *attachments_group;
  GtkListBox *blossom_list;
  AdwEntryRow *blossom_entry;
  GtkLabel *blossom_error;
  GtkListBox *attachment_info_list;
  AdwActionRow *attachment_limit_row;
  AdwActionRow *attachment_cache_row;
  GtkButton *attachment_clear_button;
  AdwAlertDialog *clear_attachments_dialog;
  AdwActionRow *no_account_row;
  AdwActionRow *account_row;
  AdwAvatar *account_avatar;
  AdwSwitchRow *run_in_background_row;
  AdwSwitchRow *launch_on_login_row;
  AdwSwitchRow *diagnostics_row;
  GtkButton *diagnostics_clear_button;
  AdwAlertDialog *clear_diagnostics_dialog;
  AdwPreferencesGroup *delete_group;
  AdwAlertDialog *delete_all_dialog;
  /* Calls (nostrc-mqrgk.5). */
  AdwPreferencesPage *calls_page;
  AdwSwitchRow *calls_from_unaccepted_row;
  GtkLabel *calls_tor_note;
  GtkLabel *calls_network_note;
  GtkListBox *stun_list;
  AdwEntryRow *stun_entry;
  GtkLabel *stun_error;
  AdwEntryRow *turn_url_row;
  AdwEntryRow *turn_username_row;
  AdwEntryRow *turn_password_row;
  AdwActionRow *turn_credential_row;
  AdwSwitchRow *relay_only_row;
  GtkLabel *turn_error;
  GhPreferencesCredential credential;
  gchar *credential_error;
  GCancellable *credential_lookup; /* the pending lookup, cancelled on dispose or a new one */
  GCancellable *credential_store;  /* the pending store, cancelled on dispose */

  GSettings *settings;
  GhPreferencesFeatures features;
  GhPreferencesTorStatus tor_status;
  GHashTable *key_widgets; /* key -> borrowed widget */
  GPtrArray *bindings;     /* Binding */
  gulong settings_changed;
  gchar *account_npub;
  AdwPreferencesPage *agents_page;
  GhPreferencesForgetAsyncFunc forget_async;
  GhPreferencesForgetFinishFunc forget_finish;
  GObject *forget_target;
  gboolean forgetting;
  gboolean disposed; /* template children are gone; a forget may still finish */
  gchar *last_toast;
  /* G22: the account's attachment cache and upload consents. */
  GhPreferencesAttachments attachments;
  gboolean has_attachments;
  gpointer attachments_data;
  GDestroyNotify attachments_destroy;
  Binding *blossom_binding;
  /* nostrc-mi1z: Where People Reach You. */
  AdwActionRow *storage_used_row;
  GCancellable *storage_size_cancel;
  AdwActionRow *identity_verify_row;
  AdwAlertDialog *identity_verify_dialog;
  AdwActionRow *signer_selected_row;
  AdwActionRow *signer_resolved_row;
  GtkWidget *private_relays_row;
  gboolean inbox_editor_available;
  GtkListBox *relay_status_list;
  GtkWidget *published_relays_group;
  AdwPreferencesGroup *inbox_relays_group;
  GtkListBox *inbox_relays_list;
  AdwPreferencesGroup *write_relays_group;
  GtkListBox *write_relays_list;
  GtkWidget *published_relays_change;
  GtkWidget *inbox_add_entry;       /* nostrc-mi1z: inline add */
  GtkWidget *write_add_entry;
  AdwPreferencesGroup *read_relays_group;
  GtkListBox *read_relays_list;
  GtkWidget *read_add_entry;
};

G_DEFINE_FINAL_TYPE(GhPreferencesDialog, gh_preferences_dialog, ADW_TYPE_PREFERENCES_DIALOG)

enum { PROP_0, PROP_SETTINGS, PROP_FEATURES, N_PROPS };
static GParamSpec *properties[N_PROPS];

enum { SIGNAL_RETRY_IDENTITY, SIGNAL_CHANGE_RELAYS, SIGNAL_ADD_RELAY,
       SIGNAL_REMOVE_RELAY, N_SIGNALS };
static guint signals[N_SIGNALS];

/* The one table of rows that need a feature this build may lack
 * (gh-preferences-dialog.h). Every other row is always live.
 * tests/check_privacy.py (preference-consumers) reads it with
 * src/app/gh-features.h: a key is gated while one of its features is 0
 * there, and must have a consumer outside this dialog otherwise. */
static const struct {
  const gchar *key;
  GhPreferencesFeatures needs;
} key_features[] = {
  { "notifications-enabled", GH_PREFERENCES_FEATURE_NOTIFICATIONS },
  { "notification-privacy", GH_PREFERENCES_FEATURE_NOTIFICATIONS },
  { "sound-enabled", GH_PREFERENCES_FEATURE_NOTIFICATIONS },
  { "load-remote-images", GH_PREFERENCES_FEATURE_REMOTE_IMAGES },
  { "link-previews", GH_PREFERENCES_FEATURE_LINK_PREVIEWS },
  { "load-profile-pictures", GH_PREFERENCES_FEATURE_PROFILE_PICTURES },
  { "filter-unknown-senders", GH_PREFERENCES_FEATURE_REQUEST_FILTER },
  { "enter-sends", GH_PREFERENCES_FEATURE_COMPOSER },
  { "private-agent-activity", GH_PREFERENCES_FEATURE_COMPOSER },
  { "default-disappearing-seconds",
    GH_PREFERENCES_FEATURE_COMPOSER | GH_PREFERENCES_FEATURE_EXPIRY },
  { "retention-days", GH_PREFERENCES_FEATURE_EXPIRY },
  { "blossom-servers", GH_PREFERENCES_FEATURE_ATTACHMENTS },
  { "tor-socks-address", GH_PREFERENCES_FEATURE_TOR },
  { "only-join-verified-mls-groups", GH_PREFERENCES_FEATURE_ENCRYPTED_GROUPS },
  { "mls-legacy-key-packages",
    GH_PREFERENCES_FEATURE_ENCRYPTED_GROUPS | GH_PREFERENCES_FEATURE_ADOPTED_KEY_PACKAGES },
  /* The Calls page (nostrc-mqrgk.5): src/media/gh-call-media.c reads the
   * call-* keys and src/app/gh-call-service.c allow-calls-from-unaccepted. */
  { "allow-calls-from-unaccepted", GH_PREFERENCES_FEATURE_CALLS },
  { "call-stun-servers", GH_PREFERENCES_FEATURE_CALLS },
  { "call-turn-url", GH_PREFERENCES_FEATURE_CALLS },
  { "call-turn-username", GH_PREFERENCES_FEATURE_CALLS },
  { "call-relay-only", GH_PREFERENCES_FEATURE_CALLS },
};

static gboolean
key_available(GhPreferencesDialog *self, const gchar *key)
{
  for (guint i = 0; i < G_N_ELEMENTS(key_features); i++)
    if (g_str_equal(key_features[i].key, key))
      return (self->features & key_features[i].needs) == key_features[i].needs;
  return TRUE;
}

/* A row this build can't honour: unbound, insensitive, and saying why. */
static void
gate_row(AdwActionRow *row, const gchar *reason)
{
  adw_action_row_set_subtitle(row, reason);
  gtk_widget_set_sensitive(GTK_WIDGET(row), FALSE);
}

const gchar *
gh_preferences_dialog_not_available_text(void)
{
  return _(NOT_AVAILABLE);
}

/* The boolean keys and their switch rows. */
static const struct {
  const gchar *key;
  gsize offset;
} switch_rows[] = {
  { "buzz-share-presence-default", G_STRUCT_OFFSET(GhPreferencesDialog, buzz_presence_default_row) },
  { "buzz-share-typing-default", G_STRUCT_OFFSET(GhPreferencesDialog, buzz_typing_default_row) },
  { "notifications-enabled", G_STRUCT_OFFSET(GhPreferencesDialog, notifications_row) },
  { "sound-enabled", G_STRUCT_OFFSET(GhPreferencesDialog, sound_row) },
  { "load-remote-images", G_STRUCT_OFFSET(GhPreferencesDialog, remote_images_row) },
  { "link-previews", G_STRUCT_OFFSET(GhPreferencesDialog, link_previews_row) },
  { "private-agent-activity", G_STRUCT_OFFSET(GhPreferencesDialog, private_agent_activity_row) },
  { "load-profile-pictures", G_STRUCT_OFFSET(GhPreferencesDialog, profile_pictures_row) },
  { "filter-unknown-senders",
    G_STRUCT_OFFSET(GhPreferencesDialog, filter_unknown_senders_row) },
  { "only-join-verified-mls-groups",
    G_STRUCT_OFFSET(GhPreferencesDialog, verified_mls_groups_row) },
  { "mls-legacy-key-packages",
    G_STRUCT_OFFSET(GhPreferencesDialog, older_marmot_invites_row) },
  { "show-message-previews", G_STRUCT_OFFSET(GhPreferencesDialog, message_previews_row) },
  { "enter-sends", G_STRUCT_OFFSET(GhPreferencesDialog, enter_sends_row) },
  { "run-in-background", G_STRUCT_OFFSET(GhPreferencesDialog, run_in_background_row) },
  { "launch-on-login", G_STRUCT_OFFSET(GhPreferencesDialog, launch_on_login_row) },
  { "diagnostics-enabled", G_STRUCT_OFFSET(GhPreferencesDialog, diagnostics_row) },
  { "allow-local-network", G_STRUCT_OFFSET(GhPreferencesDialog, allow_local_network_row) },
  { "allow-calls-from-unaccepted",
    G_STRUCT_OFFSET(GhPreferencesDialog, calls_from_unaccepted_row) },
  { "call-relay-only", G_STRUCT_OFFSET(GhPreferencesDialog, relay_only_row) },
};

/* ---- URL rules ---------------------------------------------------------------- */

static gboolean
host_is_loopback(const gchar *host)
{
  if (g_str_equal(host, "localhost"))
    return TRUE;
  g_autoptr(GInetAddress) address = g_inet_address_new_from_string(host);
  return address && g_inet_address_get_is_loopback(address);
}

static gpointer
invalid(GError **error, const gchar *message)
{
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, message);
  return NULL;
}

/* secure is the required scheme; plain (its unencrypted twin) is allowed only
 * for loopback when plain_loopback, or for a .onion host when allow_onion. */
static gchar *
normalize_url(const gchar *text, const gchar *secure, const gchar *plain,
              gboolean plain_loopback, gboolean allow_onion, const gchar *scheme_message,
              const gchar *plain_message, GError **error)
{
  g_autofree gchar *trimmed = g_strstrip(g_strdup(text ? text : ""));
  if (!*trimmed)
    return invalid(error, scheme_message);
  g_autoptr(GUri) uri = g_uri_parse(trimmed, G_URI_FLAGS_NONE, NULL);
  const gchar *scheme = uri ? g_uri_get_scheme(uri) : NULL;
  if (g_strcmp0(scheme, secure) != 0 && g_strcmp0(scheme, plain) != 0)
    return invalid(error, scheme_message);
  if (g_uri_get_userinfo(uri))
    return invalid(error, _("Addresses can't contain a user name or password"));
  const gchar *raw_host = g_uri_get_host(uri);
  if (!raw_host || !*raw_host)
    return invalid(error, _("The address has no host name"));
  if (g_uri_get_query(uri) || g_uri_get_fragment(uri))
    return invalid(error, _("Addresses can't contain “?” or “#” parts"));
  g_autofree gchar *host = g_ascii_strdown(raw_host, -1);
  if (g_str_equal(scheme, plain) && !(plain_loopback && host_is_loopback(host)) &&
      !(allow_onion && g_str_has_suffix(host, ".onion")))
    return invalid(error, plain_message);
  g_autofree gchar *path = g_strdup(g_uri_get_path(uri));
  gsize len = strlen(path);
  while (len > 0 && path[len - 1] == '/')
    path[--len] = '\0';
  return g_uri_join(G_URI_FLAGS_NONE, scheme, NULL, host, g_uri_get_port(uri), path, NULL,
                    NULL);
}

gchar *
gh_preferences_normalize_relay_url(const gchar *url, gboolean allow_onion, GError **error)
{
  return normalize_url(
    url, "wss", "ws", TRUE, allow_onion, _("Relay addresses start with wss://"),
    _("Use a wss:// address: unencrypted ws:// is only allowed for this computer"), error);
}

gchar *
gh_preferences_normalize_server_url(const gchar *url, gboolean allow_onion, GError **error)
{
  return normalize_url(url, "https", "http", FALSE, allow_onion,
                       _("Server addresses start with https://"),
                       _("Use an https:// address: unencrypted http:// isn't allowed"), error);
}

gboolean
gh_preferences_validate_socks_address(const gchar *address, GError **error)
{
  g_autofree gchar *trimmed = g_strstrip(g_strdup(address ? address : ""));
  g_autoptr(GSocketConnectable) parsed =
    *trimmed && !strstr(trimmed, "://") ? g_network_address_parse(trimmed, 0, NULL) : NULL;
  if (!parsed || g_network_address_get_port(G_NETWORK_ADDRESS(parsed)) == 0 ||
      !*g_network_address_get_hostname(G_NETWORK_ADDRESS(parsed))) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        _("Enter the Tor proxy as host:port, such as 127.0.0.1:9050"));
    return FALSE;
  }
  return TRUE;
}

/* ---- helpers ---------------------------------------------------------------------- */

/* Sets an apply-button entry's text without offering to apply it. */
static void
entry_set_text_quietly(AdwEntryRow *entry, const gchar *text)
{
  adw_entry_row_set_show_apply_button(entry, FALSE);
  gtk_editable_set_text(GTK_EDITABLE(entry), text);
  adw_entry_row_set_show_apply_button(entry, TRUE);
}

/* The error of an apply-button entry, in place: the label below it and the
 * entry's error style and accessible description. */
static void
entry_show_error(AdwEntryRow *entry, GtkLabel *error, const gchar *message)
{
  gtk_label_set_text(error, message);
  gtk_widget_set_visible(GTK_WIDGET(error), TRUE);
  gtk_widget_add_css_class(GTK_WIDGET(entry), "error");
  gtk_accessible_update_property(GTK_ACCESSIBLE(entry), GTK_ACCESSIBLE_PROPERTY_DESCRIPTION,
                                 message, -1);
  gh_accessible_announce(GTK_ACCESSIBLE(entry), message,
                         GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
}

static void
entry_clear_error(AdwEntryRow *entry, GtkLabel *error)
{
  if (!gtk_widget_get_visible(GTK_WIDGET(error)))
    return;
  gtk_widget_set_visible(GTK_WIDGET(error), FALSE);
  gtk_widget_remove_css_class(GTK_WIDGET(entry), "error");
  gtk_accessible_reset_property(GTK_ACCESSIBLE(entry), GTK_ACCESSIBLE_PROPERTY_DESCRIPTION);
}

static void
show_entry_error(Binding *binding, const gchar *message)
{
  entry_show_error(binding->entry, binding->error, message);
}

static void
clear_entry_error(Binding *binding)
{
  entry_clear_error(binding->entry, binding->error);
}

static void
binding_free(gpointer data)
{
  Binding *binding = data;
  g_clear_pointer(&binding->values, g_ptr_array_unref);
  g_clear_object(&binding->urls);
  g_free(binding);
}

static Binding *
add_binding(GhPreferencesDialog *self, BindingKind kind, const gchar *key, GtkWidget *widget)
{
  Binding *binding = g_new0(Binding, 1);
  binding->kind = kind;
  binding->self = self;
  binding->key = key;
  g_ptr_array_add(self->bindings, binding);
  g_hash_table_insert(self->key_widgets, (gpointer)key, widget);
  return binding;
}

/* ---- choice rows ------------------------------------------------------------------ */

static void
choice_sync(Binding *binding)
{
  g_autoptr(GVariant) value = g_settings_get_value(binding->self->settings, binding->key);
  guint n_choices = binding->values->len;
  guint index = GTK_INVALID_LIST_POSITION;
  for (guint i = 0; i < n_choices && index == GTK_INVALID_LIST_POSITION; i++)
    if (g_variant_equal(g_ptr_array_index(binding->values, i), value))
      index = i;
  binding->syncing = TRUE;
  if (index == GTK_INVALID_LIST_POSITION) {
    g_autofree gchar *label = binding->custom_label(value);
    const gchar *const additions[] = { label, NULL };
    gtk_string_list_splice(binding->model, n_choices, binding->has_custom ? 1 : 0, additions);
    binding->has_custom = TRUE;
    index = n_choices;
  } else if (binding->has_custom) {
    gtk_string_list_remove(binding->model, n_choices);
    binding->has_custom = FALSE;
  }
  adw_combo_row_set_selected(binding->row, index);
  binding->syncing = FALSE;
}

static void
on_choice_selected(AdwComboRow *row, GParamSpec *pspec, Binding *binding)
{
  (void)pspec;
  if (binding->syncing)
    return;
  guint index = adw_combo_row_get_selected(row);
  /* The custom item only shows the key's value; choosing it changes nothing. */
  if (index >= binding->values->len)
    return;
  if (!g_settings_set_value(binding->self->settings, binding->key,
                            g_ptr_array_index(binding->values, index)))
    choice_sync(binding); /* not writable: show the value it kept */
}

/* values: floating or not, one per item of the row's GtkStringList model. A
 * row whose feature is missing shows its first choice (what the build does:
 * no notifications, no timer, keep everything) and binds nothing. */
static void
bind_choice(GhPreferencesDialog *self, AdwComboRow *row, const gchar *key,
            GVariant *const *values, guint n_values, gchar *(*custom_label)(GVariant *value))
{
  if (!key_available(self, key)) {
    for (guint i = 0; i < n_values; i++)
      g_variant_unref(g_variant_ref_sink(values[i]));
    g_hash_table_insert(self->key_widgets, (gpointer)key, row);
    adw_combo_row_set_selected(row, 0);
    gate_row(ADW_ACTION_ROW(row), _(NOT_AVAILABLE));
    return;
  }
  Binding *binding = add_binding(self, BINDING_CHOICE, key, GTK_WIDGET(row));
  binding->row = row;
  binding->model = GTK_STRING_LIST(adw_combo_row_get_model(row));
  binding->custom_label = custom_label;
  binding->values = g_ptr_array_new_with_free_func((GDestroyNotify)g_variant_unref);
  for (guint i = 0; i < n_values; i++)
    g_ptr_array_add(binding->values, g_variant_ref_sink(values[i]));
  g_return_if_fail(g_list_model_get_n_items(G_LIST_MODEL(binding->model)) == n_values);
  choice_sync(binding);
  g_signal_connect(row, "notify::selected", G_CALLBACK(on_choice_selected), binding);
}

/* A value set outside Groundhog that no choice has: shown as it is. */
static gchar *
unsupported_label(GVariant *value)
{
  if (!g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) {
    g_autofree gchar *text = g_variant_print(value, FALSE);
    return g_strdup_printf(_("Unsupported (%s)"), text);
  }
  const gchar *text = g_variant_get_string(value, NULL);
  if (g_str_equal(text, "tor")) /* network-mode without G09 */
    return g_strdup(_("Tor (not available in this version)"));
  return g_strdup_printf(_("Unsupported (“%s”)"), text);
}

static gchar *
days_label(GVariant *value)
{
  gint32 days = g_variant_get_int32(value);
  if (days < 0)
    return unsupported_label(value);
  return g_strdup_printf(ngettext("%d Day", "%d Days", days), days);
}

static gchar *
duration_label(GVariant *value)
{
  gint32 seconds = g_variant_get_int32(value);
  if (seconds <= 0)
    return unsupported_label(value);
  if (seconds % 86400 == 0)
    return g_strdup_printf(ngettext("%d Day", "%d Days", seconds / 86400), seconds / 86400);
  if (seconds % 3600 == 0)
    return g_strdup_printf(ngettext("%d Hour", "%d Hours", seconds / 3600), seconds / 3600);
  if (seconds % 60 == 0)
    return g_strdup_printf(ngettext("%d Minute", "%d Minutes", seconds / 60), seconds / 60);
  return g_strdup_printf(ngettext("%d Second", "%d Seconds", seconds), seconds);
}

/* ---- URL lists ---------------------------------------------------------------------- */

/* The list rules shared by both editors and gh_preferences_server_list_add(). */
static gchar *
normalize_blocked_relay(const gchar *text, gboolean allow_onion, GError **error)
{
  g_autofree gchar *validated = gh_preferences_normalize_relay_url(text, allow_onion, error);
  if (!validated) return NULL;
  g_autofree gchar *trimmed = g_strstrip(g_strdup(text));
  return gh_relay_deny_policy_normalize(trimmed);
}

static GStrv
url_list_add(const gchar *const *current, const gchar *text,
             gchar *(*normalize)(const gchar *, gboolean, GError **), gboolean allow_onion,
             GError **error)
{
  g_autofree gchar *url = normalize(text, allow_onion, error);
  if (!url)
    return NULL;
  guint n = 0;
  for (; current && current[n]; n++) {
    g_autofree gchar *normalized = normalize(current[n], TRUE, NULL);
    if (g_str_equal(normalized ? normalized : current[n], url)) {
      g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                          _("This address is already in the list"));
      return NULL;
    }
  }
  if (n >= GH_PREFERENCES_MAX_URLS) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                ngettext("Groundhog uses at most %d address here",
                         "Groundhog uses at most %d addresses here", GH_PREFERENCES_MAX_URLS),
                GH_PREFERENCES_MAX_URLS);
    return NULL;
  }
  g_autoptr(GStrvBuilder) builder = g_strv_builder_new();
  if (current)
    g_strv_builder_addv(builder, (const gchar **)current);
  g_strv_builder_add(builder, url);
  return g_strv_builder_end(builder);
}

GStrv
gh_preferences_server_list_add(const gchar *const *servers, const gchar *url,
                               gboolean allow_onion, GError **error)
{
  return url_list_add(servers, url, gh_preferences_normalize_server_url, allow_onion, error);
}

GStrv
gh_preferences_server_list_remove(const gchar *const *servers, const gchar *url)
{
  g_autoptr(GStrvBuilder) kept = g_strv_builder_new();
  for (guint i = 0; servers && servers[i]; i++)
    if (g_strcmp0(servers[i], url) != 0)
      g_strv_builder_add(kept, servers[i]);
  return g_strv_builder_end(kept);
}

GStrv
gh_preferences_server_list_move(const gchar *const *servers, guint index, gint delta)
{
  GStrv moved = g_strdupv((gchar **)servers);
  if (!moved)
    return g_new0(gchar *, 1);
  guint n = g_strv_length(moved);
  gint64 to = (gint64)index + delta;
  if (index < n && to >= 0 && to < n) {
    gchar *item = moved[index];
    moved[index] = moved[to];
    moved[to] = item;
  }
  return moved;
}

static void list_sync(Binding *binding);

static gboolean
binding_editable(Binding *binding)
{
  GhPreferencesDialog *self = binding->self;
  if (!binding->social_kind) return key_available(self, binding->key);
  return self->social.owner && self->social_generation == self->social.generation(self->social.owner) &&
    self->social.service(self->social.owner) &&
    (binding->social_kind != NOSTR_KIND_BLOSSOM_SERVER_LIST ||
     (self->features & GH_PREFERENCES_FEATURE_ATTACHMENTS));
}

static GStrv
list_get_urls(Binding *binding)
{
  GhPreferencesDialog *self = binding->self;
  if (!binding->social_kind) return g_settings_get_strv(self->settings, binding->key);
  g_autoptr(GStrvBuilder) builder = g_strv_builder_new();
  if (binding_editable(binding)) {
    g_autoptr(GNostrListDocument) doc = gnostr_list_service_lookup(
      self->social.service(self->social.owner), binding->social_kind, "");
    const NostrListDocument *codec = doc ? gnostr_list_document_get_codec(doc) : NULL;
    const gchar *name = binding->social_kind == NOSTR_KIND_BLOSSOM_SERVER_LIST ? "server" : "relay";
    for (guint p = 0; codec && p < 2; p++) {
      for (gsize i = 0; i < nostr_nip51_document_tag_count(codec, p); i++) {
        const NostrListTag *tag = nostr_nip51_document_tag(codec, p, i);
        const gchar *value = nostr_nip51_tag_field(tag, 1);
        if (value && !g_strcmp0(nostr_nip51_tag_field(tag, 0), name)) g_strv_builder_add(builder, value);
      }
    }
  }
  return g_strv_builder_end(builder);
}

static gboolean
list_set_urls(Binding *binding, const gchar *const *urls)
{
  GhPreferencesDialog *self = binding->self;
  g_autoptr(GError) error = NULL;
  if (!binding->social_kind) return g_settings_set_strv(self->settings, binding->key, urls);
  if (!binding_editable(binding)) {
    show_entry_error(binding, _("Open this account's message storage to edit this list"));
    return FALSE;
  }
  g_autoptr(GNostrListDocument) doc = self->social.ensure(self->social.owner, binding->social_kind, "", &error);
  g_autoptr(GPtrArray) ops = g_ptr_array_new_with_free_func((GDestroyNotify)gnostr_list_operation_unref);
  if (doc) {
    const NostrListDocument *codec = gnostr_list_document_get_codec(doc);
    const gchar *name = binding->social_kind == NOSTR_KIND_BLOSSOM_SERVER_LIST ? "server" : "relay";
    for (guint p = 0; p < 2; p++) {
      for (gsize i = 0; i < nostr_nip51_document_tag_count(codec, p); i++) {
        const NostrListTag *tag = nostr_nip51_document_tag(codec, p, i);
        if (!g_strcmp0(nostr_nip51_tag_field(tag, 0), name))
          g_ptr_array_add(ops, gnostr_list_operation_remove(p, tag, G_MAXUINT));
      }
    }
    for (guint i = 0; urls && urls[i]; i++) {
      const gchar *fields[] = { name, urls[i] };
      g_ptr_array_add(ops, gnostr_list_operation_new(GNOSTR_LIST_EDIT_APPEND,
        binding->social_kind != NOSTR_KIND_BLOSSOM_SERVER_LIST, fields, 2, 0, 0));
    }
    g_autoptr(GNostrListDocument) saved = self->social.apply(self->social.owner, binding->social_kind, "",
      gnostr_list_document_get_local_revision(doc), ops, &error);
    if (saved) { list_sync(binding); return TRUE; }
  }
  show_entry_error(binding, error ? error->message : _("This list could not be saved"));
  return FALSE;
}

static void
on_remove_url(GtkButton *button, Binding *binding)
{
  const gchar *url = g_object_get_data(G_OBJECT(button), "gh-url");
  g_auto(GStrv) current = list_get_urls(binding);
  g_auto(GStrv) urls = gh_preferences_server_list_remove((const gchar *const *)current, url);
  list_set_urls(binding, (const gchar *const *)urls);
}

/* The position of url in the key's list, or -1. */
static gint
url_index(const gchar *url, gchar **urls)
{
  for (guint i = 0; urls[i]; i++)
    if (g_str_equal(urls[i], url))
      return (gint)i;
  return -1;
}

static void
on_move_url(GtkButton *button, Binding *binding)
{
  const gchar *url = g_object_get_data(G_OBJECT(button), "gh-url");
  gint delta = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "gh-delta"));
  g_auto(GStrv) current = list_get_urls(binding);
  gint index = url_index(url, current);
  if (index < 0)
    return;
  g_auto(GStrv) urls = gh_preferences_server_list_move((const gchar *const *)current,
                                                       (guint)index, delta);
  list_set_urls(binding, (const gchar *const *)urls);
  /* The rows are made again: keyboard focus follows the moved server. */
  GtkListBoxRow *row = gtk_list_box_get_row_at_index(binding->list, index + delta);
  if (row)
    gtk_widget_grab_focus(GTK_WIDGET(row));
}

static void
on_revoke_consent(GtkButton *button, Binding *binding)
{
  GhPreferencesDialog *self = binding->self;
  const gchar *url = g_object_get_data(G_OBJECT(button), "gh-url");
  g_autoptr(GError) error = NULL;
  if (!self->has_attachments || !self->attachments.revoke_consent)
    return;
  if (!self->attachments.revoke_consent(self->attachments_data, url, &error)) {
    g_message("Groundhog could not take back an upload consent: %s", error->message);
    show_entry_error(binding, _("This can't be changed while the account's message storage "
                                "isn't open"));
    return;
  }
  /* The row loses its note and button. */
  gh_preferences_dialog_refresh_attachments(self);
}

static GtkWidget *
icon_button(const gchar *icon, const gchar *tooltip, const gchar *label, const gchar *url)
{
  GtkWidget *button = gtk_button_new_from_icon_name(icon);
  gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
  gtk_widget_add_css_class(button, "flat");
  gtk_widget_set_tooltip_text(button, tooltip);
  gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, label,
                                 -1);
  g_object_set_data_full(G_OBJECT(button), "gh-url", g_strdup(url), g_free);
  return button;
}

static void
relay_skip_note(GhPreferencesDialog *self, AdwActionRow *row, const gchar *url)
{
#if GROUNDHOG_HAVE_NET_SESSION
  const gchar *reason = gh_net_relay_skip_reason(gh_net_relay_list_mode(self->settings),
    (self->features & GH_PREFERENCES_FEATURE_TOR) != 0, url);
#else
  g_autofree gchar *mode = self->settings ? g_settings_get_string(self->settings, "network-mode") : NULL;
  const gchar *reason = gh_relay_guard_url_allowed(mode ? mode : "system", url, NULL) ? NULL
    : !gh_relay_guard_mode_allowed(mode ? mode : "system")
      ? _("Relay skipped: this network mode isn't available in this version")
      : _("Relay skipped: .onion relays can only be reached through Tor");
#endif
  adw_action_row_set_subtitle(row, reason ? reason : "");
}

static GtkWidget *
create_url_row(gpointer item, gpointer data)
{
  Binding *binding = data;
  GhPreferencesDialog *self = binding->self;
  const gchar *url = gtk_string_object_get_string(GTK_STRING_OBJECT(item));
  GtkWidget *row = adw_action_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), url);
  adw_preferences_row_set_title_selectable(ADW_PREFERENCES_ROW(row), TRUE);
  if (g_str_equal(binding->key, "discovery-relays"))
    relay_skip_note(self, ADW_ACTION_ROW(row), url);
  gboolean editable = binding_editable(binding);

  if (binding->ordered && editable) {
    /* Attachment servers are tried in this order (G22). */
    guint n = g_list_model_get_n_items(G_LIST_MODEL(binding->urls));
    gint index = -1;
    for (guint i = 0; i < n && index < 0; i++)
      if (g_str_equal(gtk_string_list_get_string(binding->urls, i), url))
        index = (gint)i;
    if (self->has_attachments && self->attachments.get_consent &&
        self->attachments.get_consent(self->attachments_data, url)) {
      adw_action_row_set_subtitle(ADW_ACTION_ROW(row),
                                  _("Uploads here are signed by your account"));
      g_autofree gchar *label = g_strdup_printf(_("Stop uploading to %s as your account"), url);
      GtkWidget *revoke = gtk_button_new_with_mnemonic(_("_Revoke"));
      gtk_widget_set_valign(revoke, GTK_ALIGN_CENTER);
      gtk_widget_add_css_class(revoke, "flat");
      gtk_widget_set_tooltip_text(revoke, _("Stop uploading here as your account"));
      gtk_accessible_update_property(GTK_ACCESSIBLE(revoke), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                     label, -1);
      g_object_set_data_full(G_OBJECT(revoke), "gh-url", g_strdup(url), g_free);
      g_signal_connect(revoke, "clicked", G_CALLBACK(on_revoke_consent), binding);
      adw_action_row_add_suffix(ADW_ACTION_ROW(row), revoke);
    }
    g_autofree gchar *up_label = g_strdup_printf(_("Move %s up"), url);
    GtkWidget *up = icon_button("go-up-symbolic", _("Move Up"), up_label, url);
    g_object_set_data(G_OBJECT(up), "gh-delta", GINT_TO_POINTER(-1));
    gtk_widget_set_sensitive(up, index > 0);
    g_signal_connect(up, "clicked", G_CALLBACK(on_move_url), binding);
    adw_action_row_add_suffix(ADW_ACTION_ROW(row), up);
    g_autofree gchar *down_label = g_strdup_printf(_("Move %s down"), url);
    GtkWidget *down = icon_button("go-down-symbolic", _("Move Down"), down_label, url);
    g_object_set_data(G_OBJECT(down), "gh-delta", GINT_TO_POINTER(1));
    gtk_widget_set_sensitive(down, index >= 0 && (guint)index + 1 < n);
    g_signal_connect(down, "clicked", G_CALLBACK(on_move_url), binding);
    adw_action_row_add_suffix(ADW_ACTION_ROW(row), down);
  }

  g_autofree gchar *label = g_strdup_printf(_("Remove %s"), url);
  GtkWidget *remove = icon_button("user-trash-symbolic", _("Remove"), label, url);
  g_signal_connect(remove, "clicked", G_CALLBACK(on_remove_url), binding);
  adw_action_row_add_suffix(ADW_ACTION_ROW(row), remove);
  return row;
}

/* force: make every row again (e.g. a consent changed), keyboard focus or
 * not. */
static void
list_sync_full(Binding *binding, gboolean force)
{
  g_auto(GStrv) urls = list_get_urls(binding);
  GListModel *model = G_LIST_MODEL(binding->urls);
  guint n = g_list_model_get_n_items(model);
  gboolean same = n == g_strv_length(urls);
  for (guint i = 0; same && i < n; i++)
    same = g_str_equal(gtk_string_list_get_string(binding->urls, i), urls[i]);
  if (!same || force) /* rebuilding the rows would move keyboard focus for nothing */
    gtk_string_list_splice(binding->urls, 0, n, (const gchar *const *)urls);
}

static void
list_sync(Binding *binding)
{
  list_sync_full(binding, FALSE);
}

static void
on_list_apply(AdwEntryRow *entry, Binding *binding)
{
  g_autoptr(GError) error = NULL;
  GhPreferencesDialog *self = binding->self;
  g_auto(GStrv) current = list_get_urls(binding);
  g_auto(GStrv) urls =
    url_list_add((const gchar *const *)current, gtk_editable_get_text(GTK_EDITABLE(entry)),
                 binding->normalize, (self->features & GH_PREFERENCES_FEATURE_TOR) != 0, &error);
  if (!urls) {
    show_entry_error(binding, error->message);
    return;
  }
  if (!list_set_urls(binding, (const gchar *const *)urls)) {
    show_entry_error(binding, _("This setting can't be changed"));
    return;
  }
  clear_entry_error(binding);
  entry_set_text_quietly(entry, "");
}

static void
on_entry_changed(GtkEditable *editable, Binding *binding)
{
  (void)editable;
  clear_entry_error(binding);
}

static Binding *
bind_list(GhPreferencesDialog *self, const gchar *key, GtkListBox *list, AdwEntryRow *entry,
          GtkLabel *error, gchar *(*normalize)(const gchar *, gboolean, GError **),
          gboolean ordered)
{
  Binding *binding = add_binding(self, BINDING_LIST, key, GTK_WIDGET(list));
  binding->list = list;
  binding->entry = entry;
  binding->error = error;
  binding->normalize = normalize;
  binding->ordered = ordered;
  binding->social_kind = !strcmp(key, "blossom-servers") ? NOSTR_KIND_BLOSSOM_SERVER_LIST :
    !strcmp(key, "blocked-relays") ? NOSTR_KIND_BLOCKED_RELAY_LIST : 0;
  binding->urls = gtk_string_list_new(NULL);
  gtk_list_box_bind_model(list, G_LIST_MODEL(binding->urls), create_url_row, binding, NULL);
  list_sync(binding);
  g_signal_connect(entry, "apply", G_CALLBACK(on_list_apply), binding);
  g_signal_connect(entry, "changed", G_CALLBACK(on_entry_changed), binding);
  /* Without its feature the list shows what is stored and nothing edits it
   * (its group says why). */
  if (!binding_editable(binding)) {
    gtk_widget_set_sensitive(GTK_WIDGET(list), FALSE);
    gtk_widget_set_visible(GTK_WIDGET(entry), FALSE);
  }
  return binding;
}

/* ---- Tor address ------------------------------------------------------------------- */

static void
address_sync(Binding *binding)
{
  g_autofree gchar *address = g_settings_get_string(binding->self->settings, binding->key);
  clear_entry_error(binding);
  entry_set_text_quietly(binding->entry, address);
}

static void
on_address_apply(AdwEntryRow *entry, Binding *binding)
{
  g_autoptr(GError) error = NULL;
  g_autofree gchar *address = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(entry))));
  if (!binding->validate(address, &error)) {
    show_entry_error(binding, error->message);
    return;
  }
  if (!g_settings_set_string(binding->self->settings, binding->key, address))
    show_entry_error(binding, _("This setting can't be changed"));
}

/* validate decides what the entry may store (a translated
 * G_IO_ERROR_INVALID_ARGUMENT otherwise). A row whose feature is missing
 * shows the stored value, binds nothing and is insensitive. */
static void
bind_address(GhPreferencesDialog *self, const gchar *key, AdwEntryRow *entry, GtkLabel *error,
             gboolean (*validate)(const gchar *text, GError **error))
{
  if (!key_available(self, key)) {
    g_hash_table_insert(self->key_widgets, (gpointer)key, entry);
    g_autofree gchar *address = g_settings_get_string(self->settings, key);
    entry_set_text_quietly(entry, address);
    gtk_widget_set_sensitive(GTK_WIDGET(entry), FALSE);
    return;
  }
  Binding *binding = add_binding(self, BINDING_ADDRESS, key, GTK_WIDGET(entry));
  binding->entry = entry;
  binding->error = error;
  binding->validate = validate;
  address_sync(binding);
  g_signal_connect(entry, "apply", G_CALLBACK(on_address_apply), binding);
  g_signal_connect(entry, "changed", G_CALLBACK(on_entry_changed), binding);
}

/* ---- network, account, delete ----------------------------------------------------- */

/* Tor rows exist only with G09 (charter §7.11: no fake support). With it the
 * page says, for the chosen mode, who can see the IP address (§4.2): System mode uses
 * the desktop proxy settings for relays and web requests.
 * Without it a stored "tor", or a mode this build does not know, connects
 * to nothing (gh-relay-guard.h), and the page says so instead. */
static void
sync_network(GhPreferencesDialog *self)
{
  gboolean tor_available = (self->features & GH_PREFERENCES_FEATURE_TOR) != 0;
  g_autofree gchar *mode = g_settings_get_string(self->settings, "network-mode");
  gboolean tor = tor_available && g_str_equal(mode, "tor");
  gboolean local_applicable = !g_str_equal(mode, "tor");
  gtk_widget_set_sensitive(GTK_WIDGET(self->allow_local_network_row), local_applicable);
  adw_action_row_set_subtitle(ADW_ACTION_ROW(self->allow_local_network_row),
    local_applicable
      ? _("Lets pictures, previews and files load from addresses on your own network. "
          "Someone can make Groundhog send requests to devices on your network.")
      : _("Not applicable in Tor mode: Tor exits refuse private network addresses."));
  gboolean refused = !tor_available && !g_str_equal(mode, "system") &&
                     !g_str_equal(mode, "none");
  gtk_widget_set_visible(GTK_WIDGET(self->tor_address_row), tor);
  if (!tor)
    gtk_widget_set_visible(GTK_WIDGET(self->tor_address_error), FALSE);
  gtk_widget_set_visible(GTK_WIDGET(self->tor_note), tor);
  gtk_widget_set_visible(GTK_WIDGET(self->tor_unavailable_note), refused);
  gtk_widget_set_visible(GTK_WIDGET(self->proxy_note), !tor && !refused);
  if (tor_available && !tor)
    gtk_label_set_text(self->proxy_note,
                       g_str_equal(mode, "system")
                         ? _("Relay connections and web requests use the system's proxy "
                             "settings. Without a proxy, relays, websites and your network can "
                             "see your IP address. Choose Tor to hide it.")
                         : _("Groundhog connects directly, so relays, websites and your "
                             "network can see your IP address. Choose Tor to hide it."));
  gboolean status = tor && self->tor_status != GH_PREFERENCES_TOR_STATUS_UNKNOWN;
  gtk_widget_set_visible(GTK_WIDGET(self->tor_status_row), status);
  if (!status)
    return;
  g_autofree gchar *address = g_settings_get_string(self->settings, "tor-socks-address");
  g_autofree gchar *subtitle = NULL;
  switch (self->tor_status) {
  case GH_PREFERENCES_TOR_STATUS_CHECKING:
    subtitle = g_strdup(_("Checking…"));
    break;
  case GH_PREFERENCES_TOR_STATUS_REACHABLE:
    subtitle = g_strdup_printf(_("Tor is reachable at %s"), address);
    break;
  case GH_PREFERENCES_TOR_STATUS_UNREACHABLE:
  default:
    subtitle = g_strdup_printf(_("Can't reach Tor at %s — Groundhog won't connect without it"),
                               address);
    break;
  }
  adw_action_row_set_subtitle(self->tor_status_row, subtitle);
}

/* ---- calls (nostrc-mqrgk.5) ------------------------------------------------------ */

/* The STUN and TURN rows store only URLs without credentials, decided by
 * gh-call-media's own rule (gh_call_ice_url_validate(), no DNS, no socket);
 * the messages here say what the rule wants. Without the calls build the
 * rows are gated, so these only ever refuse. */
static gboolean
ice_url_valid(const gchar *url, gboolean turn)
{
#if GROUNDHOG_HAVE_CALLS
  return gh_call_ice_url_validate(url, turn, NULL);
#else
  (void)url;
  (void)turn;
  return FALSE;
#endif
}

static gchar *
normalize_stun_url(const gchar *text, gboolean allow_onion, GError **error)
{
  (void)allow_onion;
  g_autofree gchar *url = g_strstrip(g_strdup(text ? text : ""));
  if (!ice_url_valid(url, FALSE)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        GROUNDHOG_HAVE_CALLS
                          ? _("Enter a stun:// address with a host and port, without a "
                              "username, password, path or fragment")
                          : _(NOT_AVAILABLE));
    return NULL;
  }
  return g_steal_pointer(&url);
}

/* Empty clears the server; anything else must be a credential-free turn://
 * or turns:// URL. */
static gboolean
validate_turn_url(const gchar *text, GError **error)
{
  if (!*text || ice_url_valid(text, TRUE))
    return TRUE;
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                      GROUNDHOG_HAVE_CALLS
                        ? _("Enter a turn:// or turns:// address with a host and port, without "
                            "a username, password, path or fragment; only ?transport=udp or "
                            "?transport=tcp may follow")
                        : _(NOT_AVAILABLE));
  return FALSE;
}

/* Any username, trimmed (on_address_apply strips it); empty clears it. */
static gboolean
validate_turn_username(const gchar *text, GError **error)
{
  (void)text;
  (void)error;
  return TRUE;
}

/* Calls need the TURN server, username and a saved credential before every
 * call can be relayed: gh-call-media refuses relay-only without them rather
 * than falling back to a direct connection, so the switch says so and is
 * insensitive until then (it stays usable to turn off a stored on). The
 * page also says, for the network mode, that Tor has no calls (charter
 * §4.2: WebRTC bypasses Tor) and what Allow Local Network changes. */
static void
sync_calls(GhPreferencesDialog *self)
{
  if (self->disposed || !(self->features & GH_PREFERENCES_FEATURE_CALLS))
    return;
  g_autofree gchar *mode = g_settings_get_string(self->settings, "network-mode");
  gboolean direct = g_str_equal(mode, "system") || g_str_equal(mode, "none");
  gtk_widget_set_visible(GTK_WIDGET(self->calls_tor_note), !direct);
  gtk_widget_set_visible(GTK_WIDGET(self->calls_network_note), direct);
  gboolean local = g_settings_get_boolean(self->settings, "allow-local-network");
  gtk_label_set_text(self->calls_network_note,
    local ? _("Allow Local Network is on: a call may share your local network addresses "
              "with the other person and contact theirs. Your STUN and TURN servers, and "
              "the other person unless every call is relayed, learn your IP address.")
          : _("Allow Local Network is off: calls still work, but Groundhog never shares "
              "your local network addresses with the other person and never contacts "
              "theirs. Your STUN and TURN servers, and the other person unless every call "
              "is relayed, learn your IP address."));

  g_autofree gchar *url = g_settings_get_string(self->settings, "call-turn-url");
  g_autofree gchar *username = g_settings_get_string(self->settings, "call-turn-username");
  g_autofree gchar *status = NULL;
  switch (self->credential) {
  case GH_PREFERENCES_CREDENTIAL_NEED_SERVER:
    status = g_strdup(_("Enter the server address and username first"));
    break;
  case GH_PREFERENCES_CREDENTIAL_CHECKING:
    status = g_strdup(_("Checking…"));
    break;
  case GH_PREFERENCES_CREDENTIAL_SAVED:
    status = g_strdup_printf(_("Saved for %s at %s"), username, url);
    break;
  case GH_PREFERENCES_CREDENTIAL_MISSING:
    status = g_strdup_printf(_("None saved for %s at %s"), username, url);
    break;
  case GH_PREFERENCES_CREDENTIAL_UNAVAILABLE:
  default:
    /* Without calls (built or enabled) there is no credential store to be
     * unavailable: keep the row's plain "not in this version" wording. */
    status = (!GROUNDHOG_HAVE_CALLS || !(self->features & GH_PREFERENCES_FEATURE_CALLS))
      ? g_strdup(_(NOT_AVAILABLE))
      : g_strdup_printf(_("Credential storage unavailable: %s"),
                        self->credential_error ? self->credential_error : "");
    break;
  }
  adw_action_row_set_subtitle(self->turn_credential_row, status);

  gboolean ready = self->credential == GH_PREFERENCES_CREDENTIAL_SAVED;
  gboolean on = adw_switch_row_get_active(self->relay_only_row);
  gtk_widget_set_sensitive(GTK_WIDGET(self->relay_only_row), ready || on);
  adw_action_row_set_subtitle(ADW_ACTION_ROW(self->relay_only_row),
    ready ? _("Sends audio and video only through your TURN server, so the other person "
              "never learns your IP address")
    : on  ? _("On, but calls can't connect until a TURN server, username and credential "
              "are saved: Groundhog never falls back to a direct connection")
          : _("Needs a TURN server, username and saved credential first"));
}

#if GROUNDHOG_HAVE_CALLS
typedef struct {
  GhPreferencesDialog *self; /* borrowed: unused once cancel is cancelled */
  GCancellable *cancel;
} CredentialOp;

static CredentialOp *
credential_op_new(GhPreferencesDialog *self, GCancellable **slot)
{
  if (*slot)
    g_cancellable_cancel(*slot);
  g_clear_object(slot);
  *slot = g_cancellable_new();
  CredentialOp *op = g_new0(CredentialOp, 1);
  op->self = self;
  op->cancel = g_object_ref(*slot);
  return op;
}

/* TRUE when the dialog is gone or asked again: nothing to touch. */
static gboolean
credential_op_done(CredentialOp *op)
{
  gboolean stale = g_cancellable_is_cancelled(op->cancel);
  g_object_unref(op->cancel);
  g_free(op);
  return stale;
}

static void
credential_lookup_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  CredentialOp *op = data;
  GhPreferencesDialog *self = op->self;
  if (credential_op_done(op))
    return;
  g_autoptr(GError) error = NULL;
  gchar *password = gh_call_turn_password_lookup_finish(result, &error);
  g_clear_pointer(&self->credential_error, g_free);
  if (password) {
    gh_call_turn_password_free(password); /* only whether one exists is of interest */
    self->credential = GH_PREFERENCES_CREDENTIAL_SAVED;
  } else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND)) {
    self->credential = GH_PREFERENCES_CREDENTIAL_MISSING;
  } else {
    self->credential = GH_PREFERENCES_CREDENTIAL_UNAVAILABLE;
    self->credential_error = g_strdup(error ? error->message : "");
  }
  g_clear_object(&self->credential_lookup);
  sync_calls(self);
}
#endif

/* Asks the secret store whether a credential exists for the configured
 * server and username (never with an empty one); the answer sets the status
 * row and the relay switch. */
static void
credential_refresh(GhPreferencesDialog *self)
{
  if (self->disposed || !(self->features & GH_PREFERENCES_FEATURE_CALLS))
    return;
  g_autofree gchar *url = g_settings_get_string(self->settings, "call-turn-url");
  g_autofree gchar *username = g_settings_get_string(self->settings, "call-turn-username");
  if (self->credential_lookup)
    g_cancellable_cancel(self->credential_lookup);
  g_clear_object(&self->credential_lookup);
  if (!*url || !*username) {
    self->credential = GH_PREFERENCES_CREDENTIAL_NEED_SERVER;
    sync_calls(self);
    return;
  }
#if GROUNDHOG_HAVE_CALLS
  self->credential = GH_PREFERENCES_CREDENTIAL_CHECKING;
  sync_calls(self);
  CredentialOp *op = credential_op_new(self, &self->credential_lookup);
  gh_call_turn_password_lookup_async(url, username, op->cancel, credential_lookup_done, op);
#else
  self->credential = GH_PREFERENCES_CREDENTIAL_UNAVAILABLE;
  g_clear_pointer(&self->credential_error, g_free);
  self->credential_error = g_strdup(_(NOT_AVAILABLE));
  sync_calls(self);
#endif
}

#if GROUNDHOG_HAVE_CALLS
static void
turn_password_stored(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  CredentialOp *op = data;
  GhPreferencesDialog *self = op->self;
  if (credential_op_done(op))
    return;
  g_clear_object(&self->credential_store);
  g_autoptr(GError) error = NULL;
  if (!gh_call_turn_password_store_finish(result, &error)) {
    g_autofree gchar *message =
      g_strdup_printf(_("The credential couldn't be saved: %s"), error ? error->message : "");
    entry_show_error(self->turn_password_row, self->turn_error, message);
    return;
  }
  entry_set_text_quietly(self->turn_password_row, "");
  const gchar *message = _("Credential saved");
  g_free(self->last_toast);
  self->last_toast = g_strdup(message);
  adw_preferences_dialog_add_toast(ADW_PREFERENCES_DIALOG(self), adw_toast_new(message));
  credential_refresh(self);
}
#endif

/* The credential goes to the platform secret store for the configured
 * server and username (gh-call-settings.h), never to a key; it is cleared
 * from the row once saved and never shown again. */
static void
on_turn_password_apply(AdwEntryRow *entry, GhPreferencesDialog *self)
{
  g_autofree gchar *url = g_settings_get_string(self->settings, "call-turn-url");
  g_autofree gchar *username = g_settings_get_string(self->settings, "call-turn-username");
  const gchar *password = gtk_editable_get_text(GTK_EDITABLE(entry));
  if (!(self->features & GH_PREFERENCES_FEATURE_CALLS)) {
    entry_show_error(entry, self->turn_error, _(NOT_AVAILABLE));
    return;
  }
  if (!*url || !*username) {
    entry_show_error(entry, self->turn_error,
                     _("Enter and apply the server address and username first"));
    return;
  }
  if (!*password) {
    entry_show_error(entry, self->turn_error, _("Enter the credential to save"));
    return;
  }
#if GROUNDHOG_HAVE_CALLS
  CredentialOp *op = credential_op_new(self, &self->credential_store);
  gh_call_turn_password_store_async(url, username, password, op->cancel, turn_password_stored, op);
#else
  entry_show_error(entry, self->turn_error, _(NOT_AVAILABLE));
#endif
}

static void
on_turn_password_changed(GtkEditable *editable, GhPreferencesDialog *self)
{
  entry_clear_error(ADW_ENTRY_ROW(editable), self->turn_error);
}

/* Network › Encrypted Groups (nostrc-f8a5, nostrc-0bdg): whether people can
 * invite the account, in plain words; [Set Up] when they can't because the
 * account has no relay list to be found through. */
static void
sync_key_package(GhPreferencesDialog *self)
{
  gboolean shown = (self->features & GH_PREFERENCES_FEATURE_ENCRYPTED_GROUPS) &&
                   self->key_package != GH_PREFERENCES_KEY_PACKAGE_UNKNOWN;
  gtk_widget_set_visible(self->key_package_group, shown);
  const gchar *subtitle = NULL;
  switch (self->key_package) {
  case GH_PREFERENCES_KEY_PACKAGE_NO_RELAYS:
    subtitle = _("People can't invite you to encrypted groups yet: your account has no relay "
                 "list saying where you publish, so nobody can find your invitation key. "
                 "Set up your relays to fix this.");
    break;
  case GH_PREFERENCES_KEY_PACKAGE_PUBLISHING:
    subtitle = _("Publishing your invitation key…");
    break;
  case GH_PREFERENCES_KEY_PACKAGE_PUBLISHED:
    subtitle = _("People can invite you to encrypted groups.");
    break;
  case GH_PREFERENCES_KEY_PACKAGE_HELD:
    subtitle = _("People can invite you to encrypted groups. A new invitation key waits until "
                 "you accept or decline your pending invitations, so they still work.");
    break;
  case GH_PREFERENCES_KEY_PACKAGE_NO_WRITE_RELAYS:
    subtitle = _("People can't invite you to encrypted groups: your relay list names no relay "
                 "you publish to, so nobody can find your invitation key. Add your message "
                 "relays to it as relays you publish to.");
    break;
  case GH_PREFERENCES_KEY_PACKAGE_FAILED:
    subtitle = _("Your invitation key couldn't be published right now, so people may not be "
                 "able to invite you. Groundhog tries again.");
    break;
  case GH_PREFERENCES_KEY_PACKAGE_IDENTITY_WAITING:
    subtitle = _("Waiting for your signer to prove your account. Approve the request in "
                 "your signer so people can invite you to encrypted groups.");
    break;
  case GH_PREFERENCES_KEY_PACKAGE_IDENTITY_DECLINED:
    subtitle = _("You declined the account proof. Without it, people can't invite you to "
                 "encrypted groups. Try again when you're ready.");
    break;
  case GH_PREFERENCES_KEY_PACKAGE_NONE:
    subtitle = _("Your invitation key hasn't been published yet.");
    break;
  case GH_PREFERENCES_KEY_PACKAGE_IDENTITY_EXPIRED:
    subtitle = _("Your account proof request expired. Try again to ask your signer.");
    break;
  case GH_PREFERENCES_KEY_PACKAGE_IDENTITY_FAILED:
    subtitle = _("The account proof couldn't be completed. People can't invite you to "
                 "encrypted groups until it succeeds. Try again to ask your signer.");
    break;
  case GH_PREFERENCES_KEY_PACKAGE_UNKNOWN:
  default:
    break;
  }
  if (subtitle)
    adw_action_row_set_subtitle(self->key_package_row, subtitle);
  gboolean fix = self->key_package == GH_PREFERENCES_KEY_PACKAGE_NO_RELAYS ||
                 self->key_package == GH_PREFERENCES_KEY_PACKAGE_NO_WRITE_RELAYS;
  gboolean retry = self->key_package == GH_PREFERENCES_KEY_PACKAGE_NONE ||
                   self->key_package == GH_PREFERENCES_KEY_PACKAGE_IDENTITY_EXPIRED ||
                   self->key_package == GH_PREFERENCES_KEY_PACKAGE_IDENTITY_DECLINED ||
                   self->key_package == GH_PREFERENCES_KEY_PACKAGE_IDENTITY_FAILED;
  const gchar *label;
  if (self->key_package == GH_PREFERENCES_KEY_PACKAGE_NO_WRITE_RELAYS)
    label = _("_Add Relays");
  else if (self->key_package == GH_PREFERENCES_KEY_PACKAGE_NONE)
    label = _("_Request Approval");
  else if (retry)
    label = _("_Try Again");
  else
    label = _("_Set Up");
  gtk_button_set_label(GTK_BUTTON(self->key_package_setup), label);
  gtk_actionable_set_action_name(GTK_ACTIONABLE(self->key_package_setup),
                                 retry ? "prefs.retry-identity" : "prefs.setup-relays");
  gtk_widget_set_visible(self->key_package_setup, shown && (fix || retry));
}

void
gh_preferences_dialog_set_key_package_state(GhPreferencesDialog *self,
                                            GhPreferencesKeyPackage state)
{
  g_return_if_fail(GH_IS_PREFERENCES_DIALOG(self));
  self->key_package = state;
  if (!self->disposed)
    sync_key_package(self);
}

GhPreferencesKeyPackage
gh_preferences_dialog_get_key_package_state(GhPreferencesDialog *self)
{
  g_return_val_if_fail(GH_IS_PREFERENCES_DIALOG(self), GH_PREFERENCES_KEY_PACKAGE_UNKNOWN);
  return self->key_package;
}

/* [Try Again]: asks the MLS service to retry the account-proof enrollment
 * (nostrc-q74l). The app layer connects "retry-identity" to
 * gh_mls_service_retry_identity(). */
static void
retry_identity_activated(GtkWidget *widget, const char *name, GVariant *parameter)
{
  (void)name;
  (void)parameter;
  g_signal_emit(widget, signals[SIGNAL_RETRY_IDENTITY], 0);
}

/* ---- published relays (nostrc-mi1z) ----------------------------------------- */

static void
on_remove_relay(GtkButton *button, gpointer data)
{
  (void)data;
  GhPreferencesDialog *self = GH_PREFERENCES_DIALOG(gtk_widget_get_ancestor(
    GTK_WIDGET(button), GH_TYPE_PREFERENCES_DIALOG));
  if (!self)
    return;
  gint kind = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "relay-kind"));
  gboolean read_role = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "read-role"));
  const gchar *url = g_object_get_data(G_OBJECT(button), "relay-url");
  if (url)
    g_signal_emit(self, signals[SIGNAL_REMOVE_RELAY], 0, kind, url, read_role);
}

static GtkWidget *
relay_row_new(GhPreferencesDialog *self, const gchar *url, gint kind, gboolean read_role)
{
  AdwActionRow *row = ADW_ACTION_ROW(adw_action_row_new());
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), url);
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
  g_object_set_data_full(G_OBJECT(row), "published-relay", g_strdup(url), g_free);
  relay_skip_note(self, row, url);
  adw_action_row_set_title_lines(row, 1);
  GtkWidget *button = gtk_button_new_from_icon_name("edit-delete-symbolic");
  gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
  gtk_button_set_has_frame(GTK_BUTTON(button), FALSE);
  g_autofree gchar *label = g_strdup_printf(_("Remove %s"), url);
  gtk_widget_set_tooltip_text(button, label);
  gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
  g_object_set_data(G_OBJECT(button), "relay-kind", GINT_TO_POINTER(kind));
  g_object_set_data(G_OBJECT(button), "read-role", GINT_TO_POINTER(read_role));
  g_object_set_data_full(G_OBJECT(button), "relay-url", g_strdup(url), g_free);
  g_signal_connect(button, "clicked", G_CALLBACK(on_remove_relay), NULL);
  adw_action_row_add_suffix(row, button);
  return GTK_WIDGET(row);
}

static void
relay_entry_error(AdwEntryRow *entry, const gchar *message)
{
  if (message) gtk_widget_add_css_class(GTK_WIDGET(entry), "error");
  else gtk_widget_remove_css_class(GTK_WIDGET(entry), "error");
  gtk_widget_set_tooltip_text(GTK_WIDGET(entry), message);
  GhPreferencesDialog *self = GH_PREFERENCES_DIALOG(gtk_widget_get_ancestor(GTK_WIDGET(entry), GH_TYPE_PREFERENCES_DIALOG));
  if (message && self) adw_preferences_dialog_add_toast(ADW_PREFERENCES_DIALOG(self), adw_toast_new(message));
  gtk_accessible_update_property(GTK_ACCESSIBLE(entry), GTK_ACCESSIBLE_PROPERTY_DESCRIPTION,
                                  message ? message : "", -1);
}

static void
on_add_relay_activate(AdwEntryRow *entry, gpointer data)
{
  (void)data;
  GhPreferencesDialog *self = GH_PREFERENCES_DIALOG(gtk_widget_get_ancestor(
    GTK_WIDGET(entry), GH_TYPE_PREFERENCES_DIALOG));
  if (!self) return;
  gint kind = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(entry), "relay-kind"));
  gboolean read_role = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(entry), "read-role"));
  const gchar *text = gtk_editable_get_text(GTK_EDITABLE(entry));
  g_autoptr(GError) error = NULL;
  g_autofree gchar *mode = self->settings ? g_settings_get_string(self->settings, "network-mode") : NULL;
  g_autofree gchar *url = gh_preferences_normalize_relay_url(text, g_strcmp0(mode, "tor") == 0, &error);
  if (!url) {
    relay_entry_error(entry, error ? error->message : _("Enter a relay address"));
    return;
  }
  GtkWidget *list = gtk_widget_get_parent(GTK_WIDGET(entry));
  guint count = 0;
  for (GtkWidget *row = gtk_widget_get_first_child(list); row; row = gtk_widget_get_next_sibling(row)) {
    const gchar *existing = g_object_get_data(G_OBJECT(row), "published-relay");
    if (!existing) continue;
    count++;
    if (g_str_equal(existing, url)) {
      relay_entry_error(entry, _("This relay is already in the list"));
      return;
    }
  }
  if (count >= 16) { relay_entry_error(entry, _("At most 16 relays can be added")); return; }
  relay_entry_error(entry, NULL);
  /* A synchronous signal handler may rebuild the list. Do not touch the
   * old entry after emitting; publication still belongs to GhRelayListSetup. */
  gtk_editable_set_text(GTK_EDITABLE(entry), "");
  g_signal_emit(self, signals[SIGNAL_ADD_RELAY], 0, kind, url, read_role);
}

static void
on_relay_add_clicked(GtkButton *button, AdwEntryRow *entry)
{
  (void)button;
  on_add_relay_activate(entry, NULL);
}

static void
on_relay_entry_changed(GtkEditable *entry, gpointer data)
{
  (void)data;
  relay_entry_error(ADW_ENTRY_ROW(entry), NULL);
}

static GtkWidget *
relay_add_entry_new(gint kind, gboolean read_role)
{
  AdwEntryRow *row = ADW_ENTRY_ROW(adw_entry_row_new());
  const gchar *label = kind == 10050 ? _("Add Message Relay") :
    read_role ? _("Add Read Relay") : _("Add Publish Relay");
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), label);
  adw_entry_row_set_input_purpose(row, GTK_INPUT_PURPOSE_URL);
  g_object_set_data(G_OBJECT(row), "relay-kind", GINT_TO_POINTER(kind));
  g_object_set_data(G_OBJECT(row), "read-role", GINT_TO_POINTER(read_role));
  g_signal_connect(row, "entry-activated", G_CALLBACK(on_add_relay_activate), NULL);
  GtkWidget *button = gtk_button_new_from_icon_name("list-add-symbolic");
  gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
  gtk_button_set_has_frame(GTK_BUTTON(button), FALSE);
  gtk_widget_set_tooltip_text(button, label);
  gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
  g_signal_connect(button, "clicked", G_CALLBACK(on_relay_add_clicked), row);
  adw_entry_row_add_suffix(row, button);
  return GTK_WIDGET(row);
}

static void
append_relay_entry(GtkListBox *list, gint kind, gboolean read_role, GtkWidget **out)
{
  *out = relay_add_entry_new(kind, read_role);
  gtk_list_box_append(list, *out);
  g_signal_connect(*out, "changed", G_CALLBACK(on_relay_entry_changed), NULL);
}

static void
fill_relay_list(GhPreferencesDialog *self, AdwPreferencesGroup *group,
                GtkListBox *list, const gchar *const *relays,
                gint kind, gboolean read_role, GtkWidget **add_entry_out)
{
  if (add_entry_out) *add_entry_out = NULL;
  /* Clear the existing rows (leave the placeholder). */
  for (GtkWidget *child = gtk_widget_get_first_child(GTK_WIDGET(list));
       child; ) {
    GtkWidget *next = gtk_widget_get_next_sibling(child);
    if (GTK_IS_LIST_BOX_ROW(child))
      gtk_list_box_remove(list, child);
    child = next;
  }
  /* Each list lives in its own HIG preferences group: a missing list hides
   * the group, while an empty published list still offers an add entry. */
  gtk_widget_set_visible(GTK_WIDGET(group), relays != NULL);
  if (!relays) return;
  for (guint i = 0; relays[i]; i++)
    gtk_list_box_append(list, relay_row_new(self, relays[i], kind, read_role));
  if (add_entry_out)
    append_relay_entry(list, kind, read_role, add_entry_out);
}

static void
change_relays_activated(GtkWidget *widget, const gchar *action, GVariant *parameter)
{
  (void)action;
  (void)parameter;
  g_signal_emit(widget, signals[SIGNAL_CHANGE_RELAYS], 0);
}

void
gh_preferences_dialog_set_inbox_editor_available(GhPreferencesDialog *self, gboolean available)
{
  g_return_if_fail(GH_IS_PREFERENCES_DIALOG(self));
  self->inbox_editor_available = available;
  gtk_widget_set_visible(self->private_relays_row, available && self->account_npub);
}

void
gh_preferences_dialog_set_relay_status(GhPreferencesDialog *self,
                                       const gchar *const *urls,
                                       const gchar *const *states,
                                       const gboolean *signed_in)
{
  g_return_if_fail(GH_IS_PREFERENCES_DIALOG(self));
  guint i = 0;
  for (; urls && urls[i]; i++) {
    GtkListBoxRow *existing = gtk_list_box_get_row_at_index(self->relay_status_list, i);
    AdwActionRow *row = existing ? ADW_ACTION_ROW(existing) :
                                  ADW_ACTION_ROW(adw_action_row_new());
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), urls[i]);
    /* TRANSLATORS: relay connection state and confirmed account sign-in. */
    g_autofree gchar *subtitle = signed_in && signed_in[i] ?
      g_strdup_printf(_("%s · Signed in as you"), states[i]) : NULL;
    adw_action_row_set_subtitle(row, subtitle ? subtitle : states[i]);
    if (!existing)
      gtk_list_box_append(self->relay_status_list, GTK_WIDGET(row));
  }
  GtkListBoxRow *extra;
  while ((extra = gtk_list_box_get_row_at_index(self->relay_status_list, i)))
    gtk_list_box_remove(self->relay_status_list, GTK_WIDGET(extra));
}

void
gh_preferences_dialog_set_published_relays(GhPreferencesDialog *self,
                                           const gchar *const *inbox_relays,
                                           const gchar *const *write_relays,
                                           const gchar *const *read_relays)
{
  g_return_if_fail(GH_IS_PREFERENCES_DIALOG(self));
  if (self->disposed)
    return;
  gboolean has_any = inbox_relays != NULL || write_relays != NULL || read_relays != NULL;
  gtk_widget_set_visible(self->published_relays_group, has_any);
  fill_relay_list(self, self->inbox_relays_group, self->inbox_relays_list, inbox_relays,
                  10050, FALSE, &self->inbox_add_entry);
  fill_relay_list(self, self->write_relays_group, self->write_relays_list, write_relays,
                  10002, FALSE, &self->write_add_entry);
  fill_relay_list(self, self->read_relays_group, self->read_relays_list, read_relays,
                  10002, TRUE, &self->read_add_entry);
}

/* [Set Up]: the onboarding relay step (GH_STATUS_ACTION_SETUP_INBOX on the
 * window), which offers the relay list; the dialog closes first. */
static void
setup_relays_activated(GtkWidget *widget, const char *name, GVariant *parameter)
{
  (void)name;
  (void)parameter;
  GtkRoot *root = gtk_widget_get_root(widget);
  if (root && gtk_widget_activate_action(GTK_WIDGET(root), "win.setup-inbox", NULL))
    adw_dialog_close(ADW_DIALOG(widget));
}

void
gh_preferences_dialog_set_tor_status(GhPreferencesDialog *self, GhPreferencesTorStatus status)
{
  g_return_if_fail(GH_IS_PREFERENCES_DIALOG(self));
  self->tor_status = status;
  if (!self->disposed)
    sync_network(self);
}

/* Content and sound exist only with notifications, and only matter while
 * they are on. */
static void
sync_notifications(GhPreferencesDialog *self)
{
  gboolean available = key_available(self, "notifications-enabled");
  gboolean on = available && adw_switch_row_get_active(self->notifications_row);
  gtk_widget_set_visible(GTK_WIDGET(self->notification_privacy_row), available);
  gtk_widget_set_visible(GTK_WIDGET(self->sound_row), available);
  gtk_widget_set_visible(GTK_WIDGET(self->notifications_note), available);
  if (available) {
    gtk_widget_set_sensitive(GTK_WIDGET(self->notification_privacy_row), on);
    gtk_widget_set_sensitive(GTK_WIDGET(self->sound_row), on);
  }
}

/* The copy says only what this build does. */
static void
sync_copy(GhPreferencesDialog *self)
{
  gboolean web = key_available(self, "load-remote-images") ||
                 key_available(self, "link-previews") ||
                 key_available(self, "load-profile-pictures");
  gtk_widget_set_visible(GTK_WIDGET(self->web_note), web);
  gtk_label_set_text(self->web_note,
                     self->features & GH_PREFERENCES_FEATURE_TOR
                       ? _("Loading anything from the web shows your IP address to that "
                           "website unless you use Tor.")
                       : _("Loading anything from the web shows your IP address to that "
                           "website."));
  /* G07: expired messages leave the store and the model; a sent message's
   * seal and wrap carry expirations up to a day later (NIP-40, PT-7). */
  const gchar *disappearing = NULL;
  if (self->features & GH_PREFERENCES_FEATURE_EXPIRY)
    disappearing = self->features & GH_PREFERENCES_FEATURE_COMPOSER
      ? _("Messages that carry a timer are deleted from this device when they expire. "
          "Messages you send also ask relays to delete them within about a day after that; "
          "relays and other people's apps may not honour this.")
      : _("Messages that carry a timer are deleted from this device when they expire.");
  adw_preferences_group_set_description(self->disappearing_group, disappearing);
  /* G22: what an attachment server learns, as this build does it. */
  const gchar *attachments;
  if (!key_available(self, "blossom-servers"))
    attachments = _("Encrypted attachments are stored on these servers. None are set by "
                    "default, and sending attachments isn't available in this version yet. A "
                    "server can see your IP address, when you upload or download, and the size "
                    "of each file.");
  else if (self->features & GH_PREFERENCES_FEATURE_TOR)
    attachments = _("Files are encrypted on this device, then uploaded to the first server in "
                    "this list that accepts them. None is set by default: Groundhog asks when "
                    "you first send a file. A server can see when you upload or download and "
                    "the size of each file, and your IP address unless you use Tor.");
  else
    attachments = _("Files are encrypted on this device, then uploaded to the first server in "
                    "this list that accepts them. None is set by default: Groundhog asks when "
                    "you first send a file. A server can see your IP address, when you upload "
                    "or download, and the size of each file.");
  adw_preferences_group_set_description(self->attachments_group, attachments);
}

/* ---- attachments (G22) -------------------------------------------------------------- */

static void
sync_attachment_rows(GhPreferencesDialog *self)
{
  gboolean shown = self->has_attachments && key_available(self, "blossom-servers");
  gtk_widget_set_visible(GTK_WIDGET(self->attachment_info_list), shown);
  if (!shown) {
    gtk_widget_action_set_enabled(GTK_WIDGET(self), "prefs.clear-attachments", FALSE);
    return;
  }
  guint64 max = self->attachments.max_file_size;
  gtk_widget_set_visible(GTK_WIDGET(self->attachment_limit_row), max > 0);
  if (max > 0) {
    g_autofree gchar *size = g_format_size(max);
    adw_action_row_set_subtitle(self->attachment_limit_row, size);
  }
  gint64 bytes = 0;
  g_autoptr(GError) error = NULL;
  gboolean known = self->attachments.get_cache_size &&
                   self->attachments.get_cache_size(self->attachments_data, &bytes, &error);
  g_autofree gchar *subtitle = NULL;
  if (!known)
    subtitle = g_strdup(_("Shown while an account's message storage is open"));
  else if (bytes == 0)
    subtitle = g_strdup(_("None on this device"));
  else {
    g_autofree gchar *size = g_format_size((guint64)bytes);
    /* TRANSLATORS: e.g. "12.3 MB, encrypted on this device". */
    subtitle = g_strdup_printf(_("%s, encrypted on this device"), size);
  }
  adw_action_row_set_subtitle(self->attachment_cache_row, subtitle);
  gtk_widget_action_set_enabled(GTK_WIDGET(self), "prefs.clear-attachments",
                                known && bytes > 0 && self->attachments.clear_cache);
}

static void
on_clear_attachments_response(AdwAlertDialog *dialog, const gchar *response,
                              GhPreferencesDialog *self)
{
  (void)dialog;
  if (g_strcmp0(response, "clear") != 0 || !self->has_attachments ||
      !self->attachments.clear_cache)
    return;
  g_autoptr(GError) error = NULL;
  g_autofree gchar *message = NULL;
  if (self->attachments.clear_cache(self->attachments_data, &error))
    message = g_strdup(_("Downloaded files were deleted from this device"));
  else
    message = g_strdup_printf(_("Couldn't delete the downloaded files: %s"), error->message);
  g_free(self->last_toast);
  self->last_toast = g_strdup(message);
  adw_preferences_dialog_add_toast(ADW_PREFERENCES_DIALOG(self), adw_toast_new(message));
  sync_attachment_rows(self);
}

static void
clear_attachments_activated(GtkWidget *widget, const gchar *action, GVariant *parameter)
{
  GhPreferencesDialog *self = GH_PREFERENCES_DIALOG(widget);
  (void)action;
  (void)parameter;
  if (self->has_attachments && self->attachments.clear_cache)
    adw_dialog_present(ADW_DIALOG(self->clear_attachments_dialog), widget);
}

void
gh_preferences_dialog_set_attachments(GhPreferencesDialog *self,
                                      const GhPreferencesAttachments *attachments,
                                      gpointer data, GDestroyNotify destroy)
{
  g_return_if_fail(GH_IS_PREFERENCES_DIALOG(self));
  if (self->attachments_destroy)
    self->attachments_destroy(self->attachments_data);
  self->attachments_destroy = NULL;
  self->attachments_data = NULL;
  memset(&self->attachments, 0, sizeof self->attachments);
  self->has_attachments = attachments != NULL;
  if (attachments) {
    self->attachments = *attachments;
    self->attachments_data = data;
    self->attachments_destroy = destroy;
  }
  if (self->disposed) {
    if (self->attachments_destroy)
      self->attachments_destroy(self->attachments_data);
    self->attachments_destroy = NULL;
    self->has_attachments = FALSE;
    return;
  }
  gh_preferences_dialog_refresh_attachments(self);
}

void
gh_preferences_dialog_refresh_attachments(GhPreferencesDialog *self)
{
  g_return_if_fail(GH_IS_PREFERENCES_DIALOG(self));
  if (self->disposed)
    return;
  sync_attachment_rows(self);
  if (self->blossom_binding)
    list_sync_full(self->blossom_binding, TRUE);
}

static void
on_settings_changed(GSettings *settings, const gchar *key, GhPreferencesDialog *self)
{
  (void)settings;
  for (guint i = 0; i < self->bindings->len; i++) {
    Binding *binding = g_ptr_array_index(self->bindings, i);
    if (!g_str_equal(binding->key, key))
      continue;
    switch (binding->kind) {
    case BINDING_CHOICE:
      choice_sync(binding);
      break;
    case BINDING_LIST:
      list_sync(binding);
      break;
    case BINDING_ADDRESS:
      address_sync(binding);
      break;
    default:
      g_assert_not_reached();
    }
  }
  if (g_str_equal(key, "network-mode") || g_str_equal(key, "tor-socks-address"))
    sync_network(self);
  if (g_str_equal(key, "network-mode")) {
    GtkListBox *lists[] = { self->discovery_list, self->inbox_relays_list,
                           self->write_relays_list, self->read_relays_list };
    for (guint i = 0; i < G_N_ELEMENTS(lists); i++)
      for (GtkWidget *row = gtk_widget_get_first_child(GTK_WIDGET(lists[i])); row;
           row = gtk_widget_get_next_sibling(row))
        if (ADW_IS_ACTION_ROW(row)) {
          const gchar *url = i == 0 ? adw_preferences_row_get_title(ADW_PREFERENCES_ROW(row))
            : g_object_get_data(G_OBJECT(row), "published-relay");
          if (url)
            relay_skip_note(self, ADW_ACTION_ROW(row), url);
        }
  }
  if (g_str_equal(key, "call-turn-url") || g_str_equal(key, "call-turn-username"))
    credential_refresh(self);
  else if (g_str_equal(key, "network-mode") || g_str_equal(key, "allow-local-network") ||
           g_str_equal(key, "call-relay-only"))
    sync_calls(self);
}

static void
diagnostics_status_changed(GhDiagnostics *diagnostics, gpointer data)
{
  GhPreferencesDialog *self = data;
  if (self->disposed) return;
  const gchar *message = NULL;
  if (gh_diagnostics_get_delete_error(diagnostics))
    message = _("Diagnostics could not be deleted");
  else if (gh_diagnostics_get_save_error(diagnostics))
    message = _("Diagnostics could not be saved; counts remain in memory for this session");
  if (message) {
    g_free(self->last_toast);
    self->last_toast = g_strdup(message);
    adw_preferences_dialog_add_toast(ADW_PREFERENCES_DIALOG(self), adw_toast_new(message));
    gh_accessible_announce(GTK_ACCESSIBLE(self), message, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_HIGH);
  }
}

static void
on_clear_diagnostics_response(AdwAlertDialog *dialog, const gchar *response,
                              GhPreferencesDialog *self)
{
  (void)dialog;
  if (!g_str_equal(response, "clear-diagnostics")) return;
  GhDiagnostics *diagnostics = gh_diagnostics_get_default();
  g_autoptr(GError) error = NULL;
  gboolean cleared = diagnostics && gh_diagnostics_clear(diagnostics, &error);
  const gchar *message = cleared ? _("Local diagnostics cleared") :
                                   _("Diagnostics could not be deleted");
  g_free(self->last_toast);
  self->last_toast = g_strdup(message);
  adw_preferences_dialog_add_toast(ADW_PREFERENCES_DIALOG(self), adw_toast_new(message));
  gh_accessible_announce(GTK_ACCESSIBLE(self), message,
      cleared ? GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM :
                GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_HIGH);
}

static void
clear_diagnostics_activated(GtkWidget *widget, const gchar *action, GVariant *parameter)
{
  GhPreferencesDialog *self = GH_PREFERENCES_DIALOG(widget);
  (void)action;
  (void)parameter;
  adw_dialog_present(ADW_DIALOG(self->clear_diagnostics_dialog), widget);
}

static gboolean
can_delete(GhPreferencesDialog *self)
{
  return self->account_npub && self->forget_async && !self->forgetting;
}

static void
sync_delete(GhPreferencesDialog *self)
{
  gtk_widget_set_visible(GTK_WIDGET(self->delete_group),
                         self->account_npub && self->forget_async);
  gtk_widget_action_set_enabled(GTK_WIDGET(self), "prefs.delete-all", can_delete(self));
}

typedef struct {
  GhPreferencesDialog *self;
  GObject *target;
  GhPreferencesForgetFinishFunc finish;
} ForgetOp;

static void
forget_done(GObject *source, GAsyncResult *result, gpointer data)
{
  ForgetOp *op = data;
  GhPreferencesDialog *self = op->self;
  g_autoptr(GError) error = NULL;
  g_autofree gchar *message = NULL;
  (void)source;
  GhPreferencesForgetResult done = op->finish(op->target, result, &error);
  self->forgetting = FALSE;
  if (done != GH_PREFERENCES_FORGET_DELETED)
    g_message("Groundhog could not delete all messages and their key: %s",
              error ? error->message : "unknown error");
  if (self->disposed) /* e.g. the window was destroyed at quit */
    goto out;
  adw_dialog_set_can_close(ADW_DIALOG(self), TRUE);
  sync_delete(self);
  switch (done) {
  case GH_PREFERENCES_FORGET_DELETED:
    message = g_strdup(_("All messages of the account were deleted from this device"));
    break;
  case GH_PREFERENCES_FORGET_KEY_KEPT:
    /* The files are gone; only the (now useless) key item stayed. */
    message = g_strdup(_("Messages deleted; the storage key couldn't be removed from the "
                         "keyring"));
    break;
  case GH_PREFERENCES_FORGET_FAILED:
  default:
    message = g_strdup_printf(_("Couldn't delete all messages: %s"),
                              error ? error->message : "");
    break;
  }
  g_free(self->last_toast);
  self->last_toast = g_strdup(message);
  adw_preferences_dialog_add_toast(ADW_PREFERENCES_DIALOG(self), adw_toast_new(message));
  gh_accessible_announce(GTK_ACCESSIBLE(self), message,
                         done == GH_PREFERENCES_FORGET_FAILED
                            ? GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_HIGH
                            : GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
out:
  g_object_unref(op->target);
  g_object_unref(op->self);
  g_free(op);
}

static void
on_delete_all_response(AdwAlertDialog *dialog, const gchar *response, GhPreferencesDialog *self)
{
  (void)dialog;
  if (g_strcmp0(response, "delete") != 0 || !can_delete(self))
    return;
  ForgetOp *op = g_new0(ForgetOp, 1);
  op->self = g_object_ref(self);
  op->target = g_object_ref(self->forget_target);
  op->finish = self->forget_finish;
  self->forgetting = TRUE;
  /* The user confirmed: the deletion runs to its end, so the dialog stays
   * open to report it. */
  adw_dialog_set_can_close(ADW_DIALOG(self), FALSE);
  sync_delete(self);
  self->forget_async(op->target, self->account_npub, NULL, forget_done, op);
}

static void
delete_all_activated(GtkWidget *widget, const gchar *action, GVariant *parameter)
{
  GhPreferencesDialog *self = GH_PREFERENCES_DIALOG(widget);
  (void)action;
  (void)parameter;
  if (can_delete(self))
    adw_dialog_present(ADW_DIALOG(self->delete_all_dialog), widget);
}

static void
copy_npub_activated(GtkWidget *widget, const gchar *action, GVariant *parameter)
{
  (void)action;
  (void)parameter;
  GhPreferencesDialog *self = GH_PREFERENCES_DIALOG(widget);
  if (!self->account_npub)
    return;
  gdk_clipboard_set_text(gtk_widget_get_clipboard(widget), self->account_npub);
  adw_preferences_dialog_add_toast(ADW_PREFERENCES_DIALOG(self), adw_toast_new(_("Copied")));
}

static void
show_npub_qr_activated(GtkWidget *widget, const gchar *action, GVariant *parameter)
{
  (void)action;
  (void)parameter;
  GhPreferencesDialog *self = GH_PREFERENCES_DIALOG(widget);
  if (self->account_npub)
    gh_npub_qr_dialog_present(widget, self->account_npub);
}

static gchar *
short_npub(const gchar *npub)
{
  gsize len = strlen(npub);
  return len > 16 ? g_strdup_printf("%.10s…%s", npub, npub + len - 6) : g_strdup(npub);
}

static void
verify_key_activated(GtkWidget *widget, const gchar *action, GVariant *parameter)
{
  (void)action;
  (void)parameter;
  GhPreferencesDialog *self = GH_PREFERENCES_DIALOG(widget);
  if (!self->account_npub || self->identity_verify_dialog)
    return;

  AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(
    _("Verify Public Key"),
    _("Compare this entire public key with the one on your other device, "
      "or read it aloud to someone you trust. Groundhog doesn’t send it anywhere.")));
  GtkWidget *key = gtk_label_new(self->account_npub);
  gtk_label_set_selectable(GTK_LABEL(key), TRUE);
  gtk_label_set_wrap(GTK_LABEL(key), TRUE);
  gtk_label_set_wrap_mode(GTK_LABEL(key), PANGO_WRAP_WORD_CHAR);
  adw_alert_dialog_set_extra_child(dialog, key);
  adw_alert_dialog_add_response(dialog, "close", _("_Close"));
  adw_alert_dialog_set_default_response(dialog, "close");
  g_set_weak_pointer(&self->identity_verify_dialog, dialog);
  adw_dialog_present(ADW_DIALOG(dialog), widget);
}

static void
message_store_size_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
  (void)source;
  const gchar *path = data;
  const gchar *suffixes[] = { "", "-wal", "-shm" };
  guint64 total = 0;
  for (guint i = 0; i < G_N_ELEMENTS(suffixes); i++) {
    g_autofree gchar *name = g_strconcat(path, suffixes[i], NULL);
    g_autoptr(GFile) file = g_file_new_for_path(name);
    g_autoptr(GError) error = NULL;
    g_autoptr(GFileInfo) info = g_file_query_info(file,
      G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_SIZE,
      G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancel, &error);
    if (!info) {
      if (i > 0 && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
        continue;  /* Sidecars may not exist. */
      g_task_return_error(task, g_steal_pointer(&error));
      return;
    }
    goffset size = g_file_info_get_size(info);
    if (g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR ||
        size < 0 || G_MAXUINT64 - total < (guint64)size) {
      g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "Invalid store file");
      return;
    }
    total += (guint64)size;
  }
  guint64 *result = g_new(guint64, 1);
  *result = total;
  g_task_return_pointer(task, result, g_free);
}

static void
message_store_size_done(GObject *row, GAsyncResult *result, gpointer data)
{
  (void)data;
  g_autoptr(GError) error = NULL;
  g_autofree guint64 *size = g_task_propagate_pointer(G_TASK(result), &error);
  if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;  /* The dialog closed or now shows a different store. */
  g_autofree gchar *formatted = size ? g_format_size(*size) : NULL;
  /* TRANSLATORS: disk usage of the local encrypted message database. */
  g_autofree gchar *subtitle = size ? g_strdup_printf(_("%s · Message database"), formatted) : NULL;
  adw_action_row_set_subtitle(ADW_ACTION_ROW(row),
                             subtitle ? subtitle : _("Message database size is unavailable"));
}

void
gh_preferences_dialog_set_message_store(GhPreferencesDialog *self, const gchar *path,
                                         gboolean memory_only)
{
  g_return_if_fail(GH_IS_PREFERENCES_DIALOG(self));
  if (self->disposed)
    return;
  if (self->storage_size_cancel)
    g_cancellable_cancel(self->storage_size_cancel);
  g_clear_object(&self->storage_size_cancel);

  adw_action_row_set_subtitle(self->storage_used_row,
    path ? _("Checking message database size…") :
    memory_only ? _("Messages are not stored on disk") :
                  _("Message database size is unavailable"));
  if (!path)
    return;
  self->storage_size_cancel = g_cancellable_new();
  g_autoptr(GTask) task = g_task_new(self->storage_used_row, self->storage_size_cancel,
                                     message_store_size_done, NULL);
  g_task_set_task_data(task, g_strdup(path), g_free);
  g_task_run_in_thread(task, message_store_size_worker);
}

void
gh_preferences_dialog_set_signer(GhPreferencesDialog *self, const gchar *selected,
                                  const gchar *resolved)
{
  g_return_if_fail(GH_IS_PREFERENCES_DIALOG(self));
  adw_action_row_set_subtitle(self->signer_selected_row, selected);
  gtk_widget_set_visible(GTK_WIDGET(self->signer_selected_row), selected != NULL);
  adw_action_row_set_subtitle(self->signer_resolved_row, resolved);
  gtk_widget_set_visible(GTK_WIDGET(self->signer_resolved_row), selected != NULL);
}

/* ---- public ----------------------------------------------------------------------- */

void
gh_preferences_dialog_set_account(GhPreferencesDialog *self, const gchar *npub,
                                  const gchar *label)
{
  g_return_if_fail(GH_IS_PREFERENCES_DIALOG(self));
  if (self->disposed)
    return;
  if (self->identity_verify_dialog && g_strcmp0(self->account_npub, npub) != 0) {
    gh_dialog_force_close(ADW_DIALOG(self->identity_verify_dialog));
    g_clear_weak_pointer(&self->identity_verify_dialog);
  }
  g_free(self->account_npub);
  self->account_npub = npub && *npub ? g_strdup(npub) : NULL;
  gboolean active = self->account_npub != NULL;
  gtk_widget_set_visible(GTK_WIDGET(self->no_account_row), !active);
  gtk_widget_set_visible(GTK_WIDGET(self->account_row), active);
  gtk_widget_set_visible(GTK_WIDGET(self->identity_verify_row), active);
  gtk_widget_set_visible(self->private_relays_row, active && self->inbox_editor_available);
  if (active) {
    g_autofree gchar *title = label && *label ? g_strdup(label) : short_npub(npub);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(self->account_row), title);
    adw_action_row_set_subtitle(self->account_row, npub);
    adw_avatar_set_text(self->account_avatar, title);
  }
  if (!active)
    adw_avatar_set_custom_image(self->account_avatar, NULL);
  if (self->agents_page)
    gh_agents_page_set_account(self->agents_page, self->account_npub);
  sync_delete(self);
}

void
gh_preferences_dialog_set_agent_start_func(GhPreferencesDialog *self,
                                                GhAgentsStartFunc start, gpointer user_data)
{
  g_return_if_fail(GH_IS_PREFERENCES_DIALOG(self));
  if (!self->disposed)
    gh_agents_page_set_start_func(self->agents_page, start, user_data);
}

void
gh_preferences_dialog_set_account_picture(GhPreferencesDialog *self, GdkPaintable *picture)
{
  g_return_if_fail(GH_IS_PREFERENCES_DIALOG(self));
  if (!self->disposed)
    adw_avatar_set_custom_image(self->account_avatar, picture);
}

void
gh_preferences_dialog_set_forget_func(GhPreferencesDialog *self,
                                      GhPreferencesForgetAsyncFunc forget_async,
                                      GhPreferencesForgetFinishFunc forget_finish,
                                      GObject *target)
{
  g_return_if_fail(GH_IS_PREFERENCES_DIALOG(self));
  g_return_if_fail((forget_async == NULL) == (forget_finish == NULL));
  g_return_if_fail(!forget_async || G_IS_OBJECT(target));
  if (self->disposed)
    return;
  self->forget_async = forget_async;
  self->forget_finish = forget_finish;
  g_set_object(&self->forget_target, forget_async ? target : NULL);
  sync_delete(self);
}

GtkWidget *
gh_preferences_dialog_get_key_widget(GhPreferencesDialog *self, const gchar *key)
{
  g_return_val_if_fail(GH_IS_PREFERENCES_DIALOG(self), NULL);
  return key && !self->disposed ? g_hash_table_lookup(self->key_widgets, key) : NULL;
}

const gchar *
gh_preferences_dialog_get_last_toast(GhPreferencesDialog *self)
{
  g_return_val_if_fail(GH_IS_PREFERENCES_DIALOG(self), NULL);
  return self->last_toast;
}

gboolean
gh_preferences_dialog_get_key_available(GhPreferencesDialog *self, const gchar *key)
{
  g_return_val_if_fail(GH_IS_PREFERENCES_DIALOG(self), FALSE);
  return key && g_hash_table_contains(self->key_widgets, key) && key_available(self, key);
}

GhPreferencesDialog *
gh_preferences_dialog_new(GSettings *settings, GhPreferencesFeatures features)
{
  g_return_val_if_fail(G_IS_SETTINGS(settings), NULL);
  return g_object_new(GH_TYPE_PREFERENCES_DIALOG, "settings", settings, "features",
                      (guint)features, NULL);
}

/* ---- GObject ---------------------------------------------------------------------- */

static void
on_launch_error(GObject *background, const gchar *message, GhPreferencesDialog *self)
{
  (void)background;
  adw_action_row_set_subtitle(ADW_ACTION_ROW(self->launch_on_login_row), message);
}

static void
gh_preferences_dialog_constructed(GObject *object)
{
  GhPreferencesDialog *self = GH_PREFERENCES_DIALOG(object);
  G_OBJECT_CLASS(gh_preferences_dialog_parent_class)->constructed(object);
  g_return_if_fail(G_IS_SETTINGS(self->settings));

  /* Writability is not reflected in sensitivity: availability and the
   * Notifications switch decide it. */
  for (guint i = 0; i < G_N_ELEMENTS(switch_rows); i++) {
    const gchar *key = switch_rows[i].key;
    GtkWidget *row = G_STRUCT_MEMBER(GtkWidget *, self, switch_rows[i].offset);
    g_hash_table_insert(self->key_widgets, (gpointer)key, row);
    if (key_available(self, key)) {
      g_settings_bind(self->settings, key, row, "active",
                      G_SETTINGS_BIND_DEFAULT | G_SETTINGS_BIND_NO_SENSITIVITY);
      continue;
    }
    /* Unbound: the row shows what this build does. Message requests are
     * always kept apart (charter §7.9), so that filter is simply on. */
    gboolean always_on = g_str_equal(key, "filter-unknown-senders");
    adw_switch_row_set_active(ADW_SWITCH_ROW(row), always_on);
    /* Without the adopted producer the older invitation key is the only
     * one, never a choice: no switch at all (review N4). */
    if (g_str_equal(key, "mls-legacy-key-packages") &&
        !(self->features & GH_PREFERENCES_FEATURE_ADOPTED_KEY_PACKAGES))
      gtk_widget_set_visible(row, FALSE);
    gate_row(ADW_ACTION_ROW(row),
             always_on ? _("Always on in this version: messages from people you haven't "
                           "accepted go to Message Requests, without profile lookups")
                       : _(NOT_AVAILABLE));
  }
  if (g_getenv("GROUNDHOG_INSTANCE") && *g_getenv("GROUNDHOG_INSTANCE")) {
    gtk_widget_set_sensitive(GTK_WIDGET(self->launch_on_login_row), FALSE);
    adw_action_row_set_subtitle(ADW_ACTION_ROW(self->launch_on_login_row),
                                _("Unavailable for named Groundhog instances"));
  }
  GApplication *app = g_application_get_default();
  GObject *background = app ? g_object_get_data(G_OBJECT(app), "gh-background") : NULL;
  if (background) {
    gboolean disabled = FALSE;
    g_object_get(background, "launch-disabled", &disabled, NULL);
    if (disabled) {
      gtk_widget_set_sensitive(GTK_WIDGET(self->launch_on_login_row), FALSE);
      adw_action_row_set_subtitle(ADW_ACTION_ROW(self->launch_on_login_row),
                                  _("Off: disabled in system startup settings"));
    }
    g_signal_connect_object(background, "launch-error", G_CALLBACK(on_launch_error), self, 0);
  }
  /* Scoped to the dialog: a row may outlive it (its settings binding still
   * following the key) and must never call back into it. */
  g_signal_connect_object(self->notifications_row, "notify::active",
                          G_CALLBACK(sync_notifications), self, G_CONNECT_SWAPPED);

  GVariant *levels[] = { g_variant_new_string("hidden"), g_variant_new_string("sender"),
                         g_variant_new_string("preview") };
  bind_choice(self, self->notification_privacy_row, "notification-privacy", levels,
              G_N_ELEMENTS(levels), unsupported_label);
  /* Charter §3.7: off, 1 day, 1 week, 4 weeks. */
  GVariant *timers[] = { g_variant_new_int32(0), g_variant_new_int32(86400),
                         g_variant_new_int32(604800), g_variant_new_int32(2419200) };
  bind_choice(self, self->disappearing_row, "default-disappearing-seconds", timers,
              G_N_ELEMENTS(timers), duration_label);
  /* D10: forever, 1 year, 30 days. */
  GVariant *retention[] = { g_variant_new_int32(0), g_variant_new_int32(365),
                            g_variant_new_int32(30) };
  bind_choice(self, self->retention_row, "retention-days", retention, G_N_ELEMENTS(retention),
              days_label);
  GVariant *modes[] = { g_variant_new_string("system"), g_variant_new_string("none"),
                        g_variant_new_string("tor") };
  guint n_modes = G_N_ELEMENTS(modes);
  if (!(self->features & GH_PREFERENCES_FEATURE_TOR)) {
    GtkStringList *model = GTK_STRING_LIST(adw_combo_row_get_model(self->network_mode_row));
    gtk_string_list_remove(model, --n_modes);
    g_variant_unref(g_variant_ref_sink(modes[n_modes]));
  }
  bind_choice(self, self->network_mode_row, "network-mode", modes, n_modes, unsupported_label);
  GVariant *dm_protocols[] = { g_variant_new_string("marmot"), g_variant_new_string("nip17") };
  bind_choice(self, self->default_dm_protocol_row, "default-dm-protocol", dm_protocols,
              G_N_ELEMENTS(dm_protocols), unsupported_label);

  bind_address(self, "tor-socks-address", self->tor_address_row, self->tor_address_error,
               gh_preferences_validate_socks_address);
  /* Calls (nostrc-mqrgk.5). The STUN list keeps the order the backend uses
   * (the first entry); the TURN rows store the server and username, the
   * credential goes to the secret store on apply (on_turn_password_apply). */
  bind_list(self, "call-stun-servers", self->stun_list, self->stun_entry, self->stun_error,
            normalize_stun_url, TRUE);
  bind_address(self, "call-turn-url", self->turn_url_row, self->turn_error, validate_turn_url);
  bind_address(self, "call-turn-username", self->turn_username_row, self->turn_error,
               validate_turn_username);
  if (!(self->features & GH_PREFERENCES_FEATURE_CALLS)) {
    /* No fake support: the page goes (its rows stay gated for the key
     * table), from the view switcher too. */
    gtk_widget_set_sensitive(GTK_WIDGET(self->turn_password_row), FALSE);
    gtk_widget_set_sensitive(GTK_WIDGET(self->turn_credential_row), FALSE);
    adw_action_row_set_subtitle(self->turn_credential_row, _(NOT_AVAILABLE));
    gtk_widget_set_visible(GTK_WIDGET(self->calls_page), FALSE);
    GtkWidget *stack = gtk_widget_get_ancestor(GTK_WIDGET(self->calls_page), ADW_TYPE_VIEW_STACK);
    AdwViewStackPage *page =
      stack ? adw_view_stack_get_page(ADW_VIEW_STACK(stack), GTK_WIDGET(self->calls_page)) : NULL;
    if (page)
      adw_view_stack_page_set_visible(page, FALSE);
  }
  bind_list(self, "discovery-relays", self->discovery_list, self->discovery_entry,
            self->discovery_error, gh_preferences_normalize_relay_url, FALSE);
  self->blocked_relays_binding = bind_list(self, "blocked-relays", self->blocked_relays_list,
    self->blocked_relays_entry, self->blocked_relays_error, normalize_blocked_relay, FALSE);
  self->blossom_binding = bind_list(self, "blossom-servers", self->blossom_list,
                                    self->blossom_entry, self->blossom_error,
                                    gh_preferences_normalize_server_url, TRUE);

  self->settings_changed = g_signal_connect(self->settings, "changed",
                                            G_CALLBACK(on_settings_changed), self);
  GhDiagnostics *diagnostics = gh_diagnostics_get_default();
  if (diagnostics) {
    gh_diagnostics_set_status_callback(diagnostics, diagnostics_status_changed, self);
    if (gh_diagnostics_get_save_error(diagnostics) ||
        gh_diagnostics_get_delete_error(diagnostics))
      diagnostics_status_changed(diagnostics, self);
  }
  sync_network(self);
  sync_key_package(self);
  sync_notifications(self);
  sync_copy(self);
  sync_delete(self);
  sync_attachment_rows(self);
  credential_refresh(self); /* also sync_calls() */
}

static void
gh_preferences_dialog_set_property(GObject *object, guint prop_id, const GValue *value,
                                   GParamSpec *pspec)
{
  GhPreferencesDialog *self = GH_PREFERENCES_DIALOG(object);
  switch (prop_id) {
  case PROP_SETTINGS:
    self->settings = g_value_dup_object(value);
    break;
  case PROP_FEATURES:
    self->features = g_value_get_uint(value) & GH_PREFERENCES_FEATURES_ALL;
    break;
  default:
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
  }
}

static void
gh_preferences_dialog_get_property(GObject *object, guint prop_id, GValue *value,
                                   GParamSpec *pspec)
{
  GhPreferencesDialog *self = GH_PREFERENCES_DIALOG(object);
  switch (prop_id) {
  case PROP_SETTINGS:
    g_value_set_object(value, self->settings);
    break;
  case PROP_FEATURES:
    g_value_set_uint(value, self->features);
    break;
  default:
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
  }
}

static void
social_changed(GObject *owner, GhPreferencesDialog *self)
{
  (void)owner;
  if (self->disposed || !self->social.owner)
    return;
  guint64 generation = self->social.generation(self->social.owner);
  if (generation != self->social_generation) {
    if (self->social_import_dialog) gh_dialog_force_close(ADW_DIALOG(self->social_import_dialog));
    if (self->server_publish_dialog) gh_dialog_force_close(ADW_DIALOG(self->server_publish_dialog));
    if (self->server_publication) g_cancellable_cancel(self->server_publication);
    gh_dialog_force_close(ADW_DIALOG(self));
    gtk_widget_set_sensitive(GTK_WIDGET(self->social_lists_row), FALSE);
    gtk_widget_set_sensitive(GTK_WIDGET(self->hidden_row), FALSE);
    return;
  }
  self->social_syncing = TRUE;
  adw_switch_row_set_active(self->social_sync_row, self->social.get_sync(self->social.owner));
  gtk_widget_set_sensitive(GTK_WIDGET(self->social_sync_row), self->social.sync_available);
  gtk_widget_set_sensitive(GTK_WIDGET(self->social_lists_row), self->social.service(self->social.owner) != NULL);
  gtk_widget_set_sensitive(GTK_WIDGET(self->hidden_row), self->social.service(self->social.owner) != NULL);
  self->social_syncing = FALSE;
  g_auto(GStrv) targets = self->social.dup_public_targets ? self->social.dup_public_targets(self->social.owner) : NULL;
  gtk_widget_set_visible(self->server_publish_list, self->social.dup_public_targets != NULL);
  gtk_widget_set_sensitive(GTK_WIDGET(self->server_publish_button), targets && targets[0] && !self->server_publication);
  if (!targets || !targets[0])
    adw_action_row_set_subtitle(self->server_publish_row, _("Needs a writable account and a relay list — no fallback relays are used"));
  Binding *account_lists[] = { self->blossom_binding, self->blocked_relays_binding };
  for (guint i = 0; i < G_N_ELEMENTS(account_lists); i++) {
    Binding *binding = account_lists[i];
    if (!binding) continue;
    gboolean editable = binding_editable(binding);
    gtk_widget_set_sensitive(GTK_WIDGET(binding->list), editable);
    gtk_widget_set_visible(GTK_WIDGET(binding->entry), editable);
    list_sync(binding);
  }
  guint accounts = 0, items = 0;
  gboolean pending = self->social.pending_import && self->social.pending_import(self->social.owner, &accounts, &items);
  gtk_widget_set_visible(GTK_WIDGET(self->social_import_row), pending);
  if (pending) {
    g_autofree gchar *summary = g_strdup_printf(_("%u accounts and %u content rules — not applied yet"), accounts, items);
    adw_action_row_set_subtitle(self->social_import_row, summary);
  }
  const gchar *error = self->social.sync_error ? self->social.sync_error(self->social.owner) : NULL;
  adw_action_row_set_subtitle(ADW_ACTION_ROW(self->social_sync_row), error ? error :
    _("Synchronize encrypted drafts and private list entries. Relays see your account, event kind and time. Public publication needs separate approval; accepted events cannot be recalled."));
}

typedef struct {
  GNostrListDocument *snapshot;
  GStrv targets;
} ServerApproval;

static void
server_approval_free(gpointer data)
{
  ServerApproval *approval = data;
  g_object_unref(approval->snapshot);
  g_strfreev(approval->targets);
  g_free(approval);
}

static void
server_publish_done(GObject *source, GAsyncResult *result, gpointer data)
{
  GhPreferencesDialog *self = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) outcomes = gnostr_list_service_publish_finish(GNOSTR_LIST_SERVICE(source), result, &error);
  g_clear_object(&self->server_publication);
  if (!self->disposed && self->social.owner && self->social_generation == self->social.generation(self->social.owner)) {
    guint accepted = 0, total = 0;
    GVariantIter iter;
    const gchar *url;
    gint outcome;
    if (outcomes) {
      g_variant_iter_init(&iter, outcomes);
      while (g_variant_iter_next(&iter, "{&si}", &url, &outcome)) {
        total++;
        if (outcome == GNOSTR_LIST_ACCEPTED || outcome == GNOSTR_LIST_DUPLICATE) accepted++;
      }
    }
    social_changed(self->social.owner, self);
    adw_action_row_set_subtitle(self->server_publish_row,
      accepted && accepted == total ? _("Published — the server URLs are public") :
      accepted ? _("Partly Published — some relays did not accept the list") :
      _("Not Published — check the list, signer and relays"));
  }
  g_object_unref(self);
}

static void
server_publish_response(AdwAlertDialog *dialog, const gchar *response, GhPreferencesDialog *self)
{
  g_clear_weak_pointer(&self->server_publish_dialog);
  if (g_strcmp0(response, "publish") || self->disposed || !self->social.owner ||
      self->social_generation != self->social.generation(self->social.owner)) return;
  ServerApproval *approval = g_object_get_data(G_OBJECT(dialog), "server-approval");
  GNostrListService *service = self->social.service(self->social.owner);
  g_autoptr(GNostrListDocument) current = service ? gnostr_list_service_lookup(service, NOSTR_KIND_BLOSSOM_SERVER_LIST, "") : NULL;
  g_auto(GStrv) targets = self->social.dup_public_targets(self->social.owner);
  if (!current || !targets || !targets[0] || !g_strv_equal((const gchar *const *)targets, (const gchar *const *)approval->targets) ||
      gnostr_list_document_get_local_revision(current) != gnostr_list_document_get_local_revision(approval->snapshot) ||
      g_strcmp0(gnostr_list_document_get_event_id(current), gnostr_list_document_get_event_id(approval->snapshot))) {
    adw_action_row_set_subtitle(self->server_publish_row, _("List or relays changed — review them again before publishing"));
    return;
  }
  self->server_publication = g_cancellable_new();
  gtk_widget_set_sensitive(GTK_WIDGET(self->server_publish_button), FALSE);
  gnostr_list_service_publish_async(service, NOSTR_KIND_BLOSSOM_SERVER_LIST, "",
    GNOSTR_LIST_APPROVE_PUBLIC | GNOSTR_LIST_APPROVE_PARTIAL, self->server_publication, server_publish_done, g_object_ref(self));
}

static void
server_publish_open(GtkButton *button, GhPreferencesDialog *self)
{
  (void)button;
  if (self->disposed || self->server_publish_dialog || self->server_publication || !self->social.owner ||
      !self->social.dup_public_targets || self->social_generation != self->social.generation(self->social.owner)) return;
  g_auto(GStrv) targets = self->social.dup_public_targets(self->social.owner);
  if (!targets || !targets[0]) return;
  g_autoptr(GError) error = NULL;
  g_autoptr(GNostrListDocument) snapshot = self->social.ensure(self->social.owner, NOSTR_KIND_BLOSSOM_SERVER_LIST, "", &error);
  if (!snapshot) return;
  g_autoptr(GString) body = g_string_new(_("These attachment server URLs will be public, linked to this account. Publishing may replace relay changes not checked on this device. Accepted publications cannot be recalled.\n\nServer URLs:\n"));
  const NostrListDocument *codec = gnostr_list_document_get_codec(snapshot);
  guint count = 0;
  for (gsize i = 0; i < nostr_nip51_document_tag_count(codec, FALSE); i++) {
    const NostrListTag *tag = nostr_nip51_document_tag(codec, FALSE, i);
    if (g_strcmp0(nostr_nip51_tag_field(tag, 0), "server")) continue;
    const gchar *url = nostr_nip51_tag_field(tag, 1);
    g_autofree gchar *normalized = gh_preferences_normalize_server_url(url, TRUE, &error);
    if (!normalized) {
      adw_action_row_set_subtitle(self->server_publish_row, _("Not Published — check the attachment server addresses"));
      return;
    }
    g_string_append_printf(body, "%s\n", url);
    count++;
  }
  if (!count) g_string_append(body, _("No attachment servers\n"));
  g_string_append(body, _("\nPublish to these NIP-65 write relays:\n"));
  for (guint i = 0; targets[i]; i++) g_string_append_printf(body, "%s\n", targets[i]);
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(_("Publish Server List?"), body->str));
  ServerApproval *approval = g_new0(ServerApproval, 1);
  approval->snapshot = g_object_ref(snapshot);
  approval->targets = g_steal_pointer(&targets);
  g_object_set_data_full(G_OBJECT(dialog), "server-approval", approval, server_approval_free);
  adw_alert_dialog_add_responses(dialog, "cancel", _("Cancel"), "publish", _("Publish Server List"), NULL);
  adw_alert_dialog_set_default_response(dialog, "cancel");
  adw_alert_dialog_set_close_response(dialog, "cancel");
  adw_alert_dialog_set_response_appearance(dialog, "publish", ADW_RESPONSE_DESTRUCTIVE);
  g_set_weak_pointer(&self->server_publish_dialog, dialog);
  g_signal_connect_object(dialog, "response", G_CALLBACK(server_publish_response), self, 0);
  adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(self));
}

static void
social_import_response(AdwAlertDialog *dialog, const gchar *response, GhPreferencesDialog *self)
{
  (void)dialog;
  g_clear_weak_pointer(&self->social_import_dialog);
  if (!self->disposed && self->social.owner && self->social_import_revision &&
      self->social_generation == self->social.generation(self->social.owner) &&
      !g_strcmp0(self->social_import_revision, self->social.import_revision(self->social.owner))) {
    g_autoptr(GError) error = NULL;
    if (!self->social.confirm_import(self->social.owner, !g_strcmp0(response, "apply"), &error))
      adw_action_row_set_subtitle(self->social_import_row, _("Not changed — check account storage"));
    social_changed(self->social.owner, self);
  }
  g_clear_pointer(&self->social_import_revision, g_free);
}
static void
social_import_open(AdwActionRow *row, GhPreferencesDialog *self)
{
  (void)row;
  guint accounts = 0, items = 0;
  if (self->social_import_dialog || !self->social.owner || !self->social.pending_import ||
      self->social_generation != self->social.generation(self->social.owner) ||
      !self->social.pending_import(self->social.owner, &accounts, &items)) return;
  g_autofree gchar *body = g_strdup_printf(_("This list hides %u accounts and %u content rules. New messages from hidden accounts will be discarded and cannot be recovered. Declining keeps this list unsynced; other lists still sync."), accounts, items);
  self->social_import_revision = g_strdup(self->social.import_revision(self->social.owner));
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(_("Apply Hidden Items?"), body));
  g_set_weak_pointer(&self->social_import_dialog, dialog);
  adw_alert_dialog_add_responses(self->social_import_dialog, "cancel", _("Keep Unsynced"), "apply", _("Apply"), NULL);
  adw_alert_dialog_set_response_appearance(self->social_import_dialog, "apply", ADW_RESPONSE_DESTRUCTIVE);
  adw_alert_dialog_set_close_response(self->social_import_dialog, "cancel");
  g_signal_connect_object(self->social_import_dialog, "response", G_CALLBACK(social_import_response), self, 0);
  adw_dialog_present(ADW_DIALOG(self->social_import_dialog), GTK_WIDGET(self));
}

static void
social_sync_changed(GObject *row, GParamSpec *pspec, GhPreferencesDialog *self)
{
  (void)row; (void)pspec;
  if (self->social_syncing || !self->social.owner)
    return;
  g_autoptr(GError) error = NULL;
  if (!self->social.set_sync(self->social.owner, adw_switch_row_get_active(self->social_sync_row), &error))
    adw_action_row_set_subtitle(ADW_ACTION_ROW(self->social_sync_row), _("Not changed — check account storage or synchronization availability"));
  social_changed(self->social.owner, self);
}

static void
social_lists_open(AdwActionRow *row, GhPreferencesDialog *self)
{
  (void)row;
  if (self->social.owner && self->social_generation == self->social.generation(self->social.owner) &&
      self->social.service(self->social.owner))
    adw_preferences_dialog_push_subpage(ADW_PREFERENCES_DIALOG(self),
      ADW_NAVIGATION_PAGE(gh_lists_page_new(&self->social)));
}

static void
drafts_changed(GObject *owner, GhPreferencesDialog *self)
{
  (void)owner;
  if (self->disposed || !self->drafts.owner) return;
  g_autofree gchar *subtitle = gh_drafts_page_describe(&self->drafts);
  adw_action_row_set_subtitle(self->drafts_row, subtitle);
  gtk_widget_set_sensitive(GTK_WIDGET(self->drafts_row),
                           self->drafts.generation(self->drafts.owner) != 0);
}

static void
drafts_open(AdwActionRow *row, GhPreferencesDialog *self)
{
  (void)row;
  if (self->drafts.owner && self->drafts_generation == self->drafts.generation(self->drafts.owner) &&
      self->drafts_generation != 0)
    adw_preferences_dialog_push_subpage(ADW_PREFERENCES_DIALOG(self),
      ADW_NAVIGATION_PAGE(gh_drafts_page_new(&self->drafts)));
}

void
gh_preferences_dialog_set_drafts_backend(GhPreferencesDialog *self, const GhDraftsBackend *backend)
{
  if (self->drafts.owner) {
    g_signal_handlers_disconnect_by_data(self->drafts.owner, self);
    gh_dialog_force_close(ADW_DIALOG(self));
  }
  g_clear_object(&self->drafts.owner);
  self->drafts = backend ? *backend : (GhDraftsBackend){0};
  if (backend) {
    self->drafts.owner = g_object_ref(backend->owner);
    self->drafts_generation = backend->generation(backend->owner);
    g_signal_connect(self->drafts.owner, "changed", G_CALLBACK(drafts_changed), self);
    drafts_changed(self->drafts.owner, self);
  }
  gtk_widget_set_visible(GTK_WIDGET(self->drafts_group), backend != NULL);
}

static void
badges_open(AdwActionRow *row, GhPreferencesDialog *self)
{
  (void)row;
  if (self->badges.owner && self->badges_generation == self->badges.generation(self->badges.owner) &&
      self->badges_generation != 0)
    adw_preferences_dialog_push_subpage(ADW_PREFERENCES_DIALOG(self),
      ADW_NAVIGATION_PAGE(gh_badges_page_new(&self->badges)));
}

static void
badges_changed(GObject *owner, GhPreferencesDialog *self)
{
  (void)owner;
  if (self->disposed || !self->badges.owner) return;
  gtk_widget_set_sensitive(GTK_WIDGET(self->badges_row),
                           self->badges.generation(self->badges.owner) != 0);
}

void
gh_preferences_dialog_set_badges_backend(GhPreferencesDialog *self, const GhBadgesBackend *backend)
{
  if (self->badges.owner) {
    g_signal_handlers_disconnect_by_data(self->badges.owner, self);
    gh_dialog_force_close(ADW_DIALOG(self));
  }
  g_clear_object(&self->badges.owner);
  self->badges = backend ? *backend : (GhBadgesBackend){0};
  if (backend) {
    self->badges.owner = g_object_ref(backend->owner);
    self->badges_generation = backend->generation(backend->owner);
    g_signal_connect(self->badges.owner, "changed", G_CALLBACK(badges_changed), self);
    badges_changed(self->badges.owner, self);
  }
  gtk_widget_set_visible(GTK_WIDGET(self->badges_row), backend != NULL);
}

static void
hidden_open(AdwActionRow *row, GhPreferencesDialog *self)
{
  (void)row;
  if (self->social.owner && self->social_generation == self->social.generation(self->social.owner) &&
      self->social.service(self->social.owner))
    adw_preferences_dialog_push_subpage(ADW_PREFERENCES_DIALOG(self),
      ADW_NAVIGATION_PAGE(gh_hidden_page_new(&self->social)));
}

void
gh_preferences_dialog_set_social_backend(GhPreferencesDialog *self, const GhListsBackend *backend)
{
  if (self->server_publish_dialog) gh_dialog_force_close(ADW_DIALOG(self->server_publish_dialog));
  if (self->server_publication) g_cancellable_cancel(self->server_publication);
  if (self->social.owner) {
    g_signal_handlers_disconnect_by_data(self->social.owner, self);
    gh_dialog_force_close(ADW_DIALOG(self));
  }
  g_clear_object(&self->social.owner);
  self->social = backend ? *backend : (GhListsBackend){0};
  if (backend) {
    self->social.owner = g_object_ref(backend->owner);
    self->social_generation = backend->generation(backend->owner);
    g_signal_connect(self->social.owner, "changed", G_CALLBACK(social_changed), self);
    if (g_signal_lookup("sync-state-changed", G_OBJECT_TYPE(self->social.owner)))
      g_signal_connect(self->social.owner, "sync-state-changed", G_CALLBACK(social_changed), self);
    social_changed(self->social.owner, self);
  }
  gtk_widget_set_visible(GTK_WIDGET(self->social_group), backend != NULL);
  gtk_widget_set_visible(GTK_WIDGET(self->hidden_group), backend != NULL);
  gtk_widget_set_visible(GTK_WIDGET(self->blocked_relays_group), backend != NULL);
  gtk_widget_set_visible(self->server_publish_list, backend && backend->dup_public_targets);
}

static void
gh_preferences_dialog_dispose(GObject *object)
{
  GhPreferencesDialog *self = GH_PREFERENCES_DIALOG(object);
  self->disposed = TRUE;
  if (self->storage_size_cancel)
    g_cancellable_cancel(self->storage_size_cancel);
  g_clear_object(&self->storage_size_cancel);
  if (self->identity_verify_dialog)
    gh_dialog_force_close(ADW_DIALOG(self->identity_verify_dialog));
  g_clear_weak_pointer(&self->identity_verify_dialog);
  if (self->server_publication) g_cancellable_cancel(self->server_publication);
  g_clear_object(&self->server_publication);
  if (self->server_publish_dialog) gh_dialog_force_close(ADW_DIALOG(self->server_publish_dialog));
  g_clear_weak_pointer(&self->server_publish_dialog);
  if (self->social_import_dialog) gh_dialog_force_close(ADW_DIALOG(self->social_import_dialog));
  g_clear_weak_pointer(&self->social_import_dialog);
  g_clear_pointer(&self->social_import_revision, g_free);
  if (self->social.owner)
    g_signal_handlers_disconnect_by_data(self->social.owner, self);
  g_clear_object(&self->social.owner);
  if (self->drafts.owner)
    g_signal_handlers_disconnect_by_data(self->drafts.owner, self);
  g_clear_object(&self->drafts.owner);
  if (self->badges.owner)
    g_signal_handlers_disconnect_by_data(self->badges.owner, self);
  g_clear_object(&self->badges.owner);
  if (self->settings_changed) {
    g_signal_handler_disconnect(self->settings, self->settings_changed);
    self->settings_changed = 0;
  }
  /* A late secret-store completion must find its cancellable cancelled and
   * never touch the dialog (credential_lookup_done, turn_password_stored). */
  if (self->credential_lookup) g_cancellable_cancel(self->credential_lookup);
  g_clear_object(&self->credential_lookup);
  if (self->credential_store) g_cancellable_cancel(self->credential_store);
  g_clear_object(&self->credential_store);
  if (self->delete_all_dialog)
    g_signal_handlers_disconnect_by_func(self->delete_all_dialog, on_delete_all_response, self);
  if (self->clear_attachments_dialog)
    g_signal_handlers_disconnect_by_func(self->clear_attachments_dialog,
                                         on_clear_attachments_response, self);
  if (self->clear_diagnostics_dialog)
    g_signal_handlers_disconnect_by_func(self->clear_diagnostics_dialog,
                                         on_clear_diagnostics_response, self);
  gh_diagnostics_set_status_callback(gh_diagnostics_get_default(), NULL, NULL);
  if (self->notifications_row)
    g_signal_handlers_disconnect_by_func(self->notifications_row, sync_notifications, self);
  /* The rows' handlers point into the bindings: drop the rows first. */
  if (self->discovery_list)
    gtk_list_box_bind_model(self->discovery_list, NULL, NULL, NULL, NULL);
  if (self->blossom_list)
    gtk_list_box_bind_model(self->blossom_list, NULL, NULL, NULL, NULL);
  if (self->stun_list)
    gtk_list_box_bind_model(self->stun_list, NULL, NULL, NULL, NULL);
  gtk_widget_dispose_template(GTK_WIDGET(self), GH_TYPE_PREFERENCES_DIALOG);
  self->blossom_binding = NULL;
  g_clear_pointer(&self->bindings, g_ptr_array_unref);
  g_clear_object(&self->forget_target);
  if (self->attachments_destroy)
    self->attachments_destroy(self->attachments_data);
  self->attachments_destroy = NULL;
  self->attachments_data = NULL;
  self->has_attachments = FALSE;
  G_OBJECT_CLASS(gh_preferences_dialog_parent_class)->dispose(object);
}

static void
gh_preferences_dialog_finalize(GObject *object)
{
  GhPreferencesDialog *self = GH_PREFERENCES_DIALOG(object);
  g_clear_pointer(&self->key_widgets, g_hash_table_unref);
  g_clear_object(&self->settings);
  g_free(self->account_npub);
  g_free(self->last_toast);
  g_free(self->credential_error);
  G_OBJECT_CLASS(gh_preferences_dialog_parent_class)->finalize(object);
}

static void
gh_preferences_dialog_class_init(GhPreferencesDialogClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

  object_class->constructed = gh_preferences_dialog_constructed;
  object_class->set_property = gh_preferences_dialog_set_property;
  object_class->get_property = gh_preferences_dialog_get_property;
  object_class->dispose = gh_preferences_dialog_dispose;
  object_class->finalize = gh_preferences_dialog_finalize;

  properties[PROP_SETTINGS] =
    g_param_spec_object("settings", NULL, NULL, G_TYPE_SETTINGS,
                        G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
  /* GhPreferencesFeatures. */
  properties[PROP_FEATURES] =
    g_param_spec_uint("features", NULL, NULL, 0, GH_PREFERENCES_FEATURES_ALL, 0,
                      G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
  g_object_class_install_properties(object_class, N_PROPS, properties);

  /* The user asked to retry the account-proof enrollment (nostrc-q74l). */
  signals[SIGNAL_RETRY_IDENTITY] =
    g_signal_new("retry-identity", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                 0, NULL, NULL, NULL, G_TYPE_NONE, 0);

  /* The user asked to change their published relay lists (nostrc-mi1z). */
  signals[SIGNAL_CHANGE_RELAYS] =
    g_signal_new("change-relays", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                 0, NULL, NULL, NULL, G_TYPE_NONE, 0);

  /* Inline add/remove: event kind, normalized URL, and whether it is a read role. */
  signals[SIGNAL_ADD_RELAY] =
    g_signal_new("add-relay", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                 0, NULL, NULL, NULL, G_TYPE_NONE, 3, G_TYPE_INT, G_TYPE_STRING, G_TYPE_BOOLEAN);
  signals[SIGNAL_REMOVE_RELAY] =
    g_signal_new("remove-relay", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                 0, NULL, NULL, NULL, G_TYPE_NONE, 3, G_TYPE_INT, G_TYPE_STRING, G_TYPE_BOOLEAN);

  gtk_widget_class_install_action(widget_class, "prefs.delete-all", NULL, delete_all_activated);
  gtk_widget_class_install_action(widget_class, "prefs.setup-relays", NULL,
                                  setup_relays_activated);
  gtk_widget_class_install_action(widget_class, "prefs.retry-identity", NULL,
                                  retry_identity_activated);
  gtk_widget_class_install_action(widget_class, "prefs.clear-attachments", NULL,
                                   clear_attachments_activated);
  gtk_widget_class_install_action(widget_class, "prefs.clear-diagnostics", NULL,
                                   clear_diagnostics_activated);
  gtk_widget_class_install_action(widget_class, "prefs.verify-key", NULL, verify_key_activated);
  gtk_widget_class_install_action(widget_class, "prefs.change-relays", NULL,
                                  change_relays_activated);
  gtk_widget_class_install_action(widget_class, "prefs.show-npub-qr", NULL,
                                  show_npub_qr_activated);
  gtk_widget_class_install_action(widget_class, "prefs.copy-npub", NULL,
                                  copy_npub_activated);

  gtk_widget_class_set_template_from_resource(widget_class,
                                              "/org/nostr/Groundhog/ui/gh-preferences-dialog.ui");
#define BIND(name) gtk_widget_class_bind_template_child(widget_class, GhPreferencesDialog, name)
  BIND(social_group);
  BIND(social_sync_row);
  BIND(server_publish_list);
  BIND(server_publish_row);
  BIND(server_publish_button);
  BIND(social_lists_row);
  BIND(drafts_group);
  BIND(drafts_row);
  BIND(badges_row);
  BIND(hidden_group);
  BIND(hidden_row);
  BIND(social_import_row);
  BIND(notifications_row);
  BIND(buzz_presence_default_row);
  BIND(buzz_typing_default_row);
  BIND(notification_privacy_row);
  BIND(sound_row);
  BIND(notifications_note);
  BIND(remote_images_row);
  BIND(link_previews_row);
  BIND(private_agent_activity_row);
  BIND(profile_pictures_row);
  BIND(web_note);
  BIND(filter_unknown_senders_row);
  BIND(verified_mls_groups_row);
  BIND(older_marmot_invites_row);
  BIND(message_previews_row);
  BIND(enter_sends_row);
  BIND(default_dm_protocol_row);
  BIND(disappearing_group);
  BIND(disappearing_row);
  BIND(retention_row);
  BIND(network_mode_row);
  BIND(allow_local_network_row);
  BIND(tor_address_row);
  BIND(tor_address_error);
  BIND(tor_status_row);
  BIND(proxy_note);
  BIND(tor_unavailable_note);
  BIND(tor_note);
  BIND(discovery_list);
  BIND(discovery_entry);
  BIND(discovery_error);
  BIND(key_package_group);
  BIND(key_package_row);
  BIND(key_package_setup);
  BIND(attachments_group);
  BIND(blocked_relays_group);
  BIND(blocked_relays_list);
  BIND(blocked_relays_entry);
  BIND(blocked_relays_error);
  BIND(blossom_list);
  BIND(blossom_entry);
  BIND(blossom_error);
  BIND(attachment_info_list);
  BIND(attachment_limit_row);
  BIND(attachment_cache_row);
  BIND(attachment_clear_button);
  BIND(clear_attachments_dialog);
  BIND(no_account_row);
  BIND(account_row);
  BIND(account_avatar);
  BIND(run_in_background_row);
  BIND(launch_on_login_row);
  BIND(diagnostics_row);
  BIND(diagnostics_clear_button);
  BIND(clear_diagnostics_dialog);
  BIND(delete_group);
  BIND(delete_all_dialog);
  BIND(calls_page);
  BIND(calls_from_unaccepted_row);
  BIND(calls_tor_note);
  BIND(calls_network_note);
  BIND(stun_list);
  BIND(stun_entry);
  BIND(stun_error);
  BIND(turn_url_row);
  BIND(turn_username_row);
  BIND(turn_password_row);
  BIND(turn_credential_row);
  BIND(relay_only_row);
  BIND(turn_error);
  BIND(agents_page);
  BIND(storage_used_row);
  BIND(identity_verify_row);
  BIND(signer_selected_row);
  BIND(signer_resolved_row);
  BIND(private_relays_row);
  BIND(relay_status_list);
  gtk_widget_class_bind_template_child_full(widget_class, "private_relays_button", FALSE, 0);
  gtk_widget_class_bind_template_child_full(widget_class, "identity_verify_button", FALSE, 0);
  BIND(published_relays_group);
  BIND(inbox_relays_group);
  BIND(inbox_relays_list);
  BIND(write_relays_group);
  BIND(write_relays_list);
  BIND(read_relays_group);
  BIND(read_relays_list);
  BIND(published_relays_change);
#undef BIND
  /* Privacy › Blocked Conversations, shown by gh_blocked_page_attach(). */
  gtk_widget_class_bind_template_child_full(widget_class, "blocked_group", FALSE, 0);
  gtk_widget_class_bind_template_child_full(widget_class, "blocked_row", FALSE, 0);
}

static void
gh_preferences_dialog_init(GhPreferencesDialog *self)
{
  gtk_widget_init_template(GTK_WIDGET(self));
  g_signal_connect(self->social_sync_row, "notify::active", G_CALLBACK(social_sync_changed), self);
  g_signal_connect(self->server_publish_button, "clicked", G_CALLBACK(server_publish_open), self);
  g_signal_connect(self->social_lists_row, "activated", G_CALLBACK(social_lists_open), self);
  g_signal_connect(self->hidden_row, "activated", G_CALLBACK(hidden_open), self);
  g_signal_connect(self->drafts_row, "activated", G_CALLBACK(drafts_open), self);
  g_signal_connect(self->badges_row, "activated", G_CALLBACK(badges_open), self);
  g_signal_connect(self->social_import_row, "activated", G_CALLBACK(social_import_open), self);
  g_signal_connect(self->turn_password_row, "apply", G_CALLBACK(on_turn_password_apply), self);
  g_signal_connect(self->turn_password_row, "changed", G_CALLBACK(on_turn_password_changed),
                   self);
  gh_agents_page_populate(self->agents_page);
  self->key_widgets = g_hash_table_new(g_str_hash, g_str_equal);
  self->bindings = g_ptr_array_new_with_free_func(binding_free);
  g_signal_connect(self->delete_all_dialog, "response", G_CALLBACK(on_delete_all_response),
                   self);
  g_signal_connect(self->clear_attachments_dialog, "response",
                   G_CALLBACK(on_clear_attachments_response), self);
  g_signal_connect(self->clear_diagnostics_dialog, "response",
                   G_CALLBACK(on_clear_diagnostics_response), self);
  gtk_widget_action_set_enabled(GTK_WIDGET(self), "prefs.delete-all", FALSE);
  gtk_widget_action_set_enabled(GTK_WIDGET(self), "prefs.clear-attachments", FALSE);
}
