#include "gh-about-dialog.h"
#if GROUNDHOG_HAVE_PUBLIC_NOTES
#include "gh-public-note-ui.h"
#endif
#if GROUNDHOG_HAVE_ISSUE
#include "gh-issue-adapters.h"
#endif
#if GROUNDHOG_HAVE_SOCIAL_LISTS
#include "gh-social-lists-backend.h"
#include "gh-hide-account.h"
#include "gh-report-dialog.h"
#if GROUNDHOG_HAVE_BADGES
#include "gh-badge-service.h"
#include "gh-badges-page.h"
#endif
#include "gh-relay-deny-policy.h"
#if GROUNDHOG_HAVE_DRAFT_SYNC
#include "gh-draft-sync.h"
#include "gh-draft-sync-backend.h"
#endif
#endif
#include "gh-app-services.h"
#include "gh-composer.h"
#include "gh-diagnostics.h"

#if GROUNDHOG_HAVE_ACCOUNTS
#include "gh-account-controller.h"
#include "gh-account-ui.h"
#include "gh-nip46-credentials.h"
#include "gh-nip46-auth-url.h"
#endif
#if GROUNDHOG_HAVE_RELAYS
#include "gh-account-relays.h"
#include "gh-inbox-setup.h"
#endif
#if GROUNDHOG_HAVE_INBOX
#include "gh-conversation-list.h"
#include "gh-display-name.h"
#include "gh-nip04-inbox.h"
#include "gh-picture-cache.h"
#if GROUNDHOG_HAVE_CONVERSATION_INFO
#include "gh-store-contacts.h"
#endif
#include "gh-dm-inbox.h"
#include "gh-inbox-status.h"
#endif
#if GROUNDHOG_HAVE_ACCOUNT_STORE
#include "gh-account-store.h"
#include "gh-store-key.h"
#include "gh-store-status.h"
#endif
#if GROUNDHOG_HAVE_CONVERSATION_INFO
#include "gh-blocked-conversations.h"
#include "gh-conversation-info-dialog.h"
#include "gh-conversation-menu.h"
#endif
#if GROUNDHOG_HAVE_OUTBOX
#include "gh-app-outbox.h"
#include "gh-agent-live-inbox.h"
#include "gh-contact-titles.h"
#include "gh-outbox.h"
#include "gh-reaction.h"
#include "gh-reaction-store.h"
#include "gh-send-ui.h"
#include "gh-conversation-view.h"
#endif
#include <glib/gi18n.h>
#if GROUNDHOG_HAVE_EXPIRY
#include "gh-expiry.h"
#endif
#if GROUNDHOG_HAVE_BACKGROUND
#include "gh-background.h"
#endif
#if GROUNDHOG_HAVE_ONBOARDING
#include "gh-onboarding-view.h"
#if GROUNDHOG_HAVE_MLS_UI
#include "gh-mls-copy.h"
#endif
#endif
#if GROUNDHOG_HAVE_RELAYS
#include "gh-relay-list-setup.h"
#include <nostr-event.h>
#endif
#if GROUNDHOG_HAVE_NOTIFIER
#include "gh-notifier.h"
#endif
#if GROUNDHOG_HAVE_NEW_MESSAGE
#include "gh-new-message-page.h"
#include "gh-add-contact-page.h"
#include "gh-recipient.h"
#endif

/* G20b: NIP-29 relay groups (gh-group-ui.h). */
#ifndef GROUNDHOG_HAVE_GROUP_UI
#define GROUNDHOG_HAVE_GROUP_UI 0
#endif
#if GROUNDHOG_HAVE_GROUP_UI
#include "gh-group-ui.h"
#include "gh-buzz-ui.h"
#endif
#ifndef GROUNDHOG_HAVE_MLS_UI
#define GROUNDHOG_HAVE_MLS_UI 0
#endif
#if GROUNDHOG_HAVE_MLS_UI
#include "gh-mls-ui.h"
#include "gh-poll-ui.h"
#endif

#if GROUNDHOG_HAVE_ACCOUNTS
#include "gh-features.h"
#include "gh-identity.h"
#include "gh-preferences-dialog.h"
#endif

/* G22: encrypted attachments (gh-attachments.h, gh-attachment-ui.h). */
#ifndef GROUNDHOG_HAVE_ATTACHMENTS
#define GROUNDHOG_HAVE_ATTACHMENTS 0
#endif
#if GROUNDHOG_HAVE_ATTACHMENTS
#include "gh-attachment-ui.h"
#include "gh-attachments.h"
#include "gh-net-http.h"
#endif
/* W25: files and pictures in encrypted groups (gh-mls-attachments.h,
 * gh-mls-attachment-ui.h); built with both the attachments and the MLS UI. */
#ifndef GROUNDHOG_HAVE_MLS_FILES
#define GROUNDHOG_HAVE_MLS_FILES 0
#endif
#if GROUNDHOG_HAVE_MLS_FILES
#include "gh-mls-attachment-ui.h"
#include "gh-mls-attachments.h"
#endif
#if GROUNDHOG_HAVE_ACCOUNTS && GROUNDHOG_HAVE_TOR
#include "gh-net-session.h"
#include "gh-relay-net.h"
#endif

/* A build without G09 but with the relay layer: the network-mode guard
 * (gh-relay-guard.h, nostrc-6v0i). */
#ifndef GROUNDHOG_HAVE_RELAY_GUARD
#define GROUNDHOG_HAVE_RELAY_GUARD 0
#endif
#define GH_APP_RELAY_GUARD \
  (GROUNDHOG_HAVE_ACCOUNTS && !GROUNDHOG_HAVE_TOR && GROUNDHOG_HAVE_RELAY_GUARD)
#if GH_APP_RELAY_GUARD
#include "gh-relay-guard.h"
#endif

#ifndef GROUNDHOG_HAVE_CALL_SIGNALLING
#define GROUNDHOG_HAVE_CALL_SIGNALLING 0
#endif
#define GH_APP_CALLS (GROUNDHOG_HAVE_CALL_SIGNALLING && GROUNDHOG_HAVE_RELAYS && GROUNDHOG_HAVE_INBOX)
#if GH_APP_CALLS
#include "gh-call-service.h"
#include "gh-inbox-lookup.h"
#endif
#ifndef GROUNDHOG_HAVE_CALL_UI
#define GROUNDHOG_HAVE_CALL_UI 0
#endif
#define GH_APP_CALL_UI (GH_APP_CALLS && GROUNDHOG_HAVE_CALL_UI)
#if GH_APP_CALL_UI
#include "gh-call-runtime.h"
#include "gh-call-ui.h"
#endif

#define GROUNDHOG_APP_ID "org.nostr.Groundhog"

struct _GhAppServices {
#if GH_APP_CALLS
  GhCallService *calls;
#endif
#if GH_APP_CALL_UI
  GhCallRuntime *call_runtime; /* the media factory, probe and ringer */
#endif
  GhNip04Inbox *nip04;  /* W33: older NIP-04 DMs, read-only */
  GtkApplication *app; /* borrowed: owns the process's services */
  GSettings *settings;
  GhDiagnostics *diagnostics;
#if GROUNDHOG_HAVE_ACCOUNTS && GROUNDHOG_HAVE_TOR
  GhNetSession *network; /* the network mode of every connection (G09) */
#endif
#if GROUNDHOG_HAVE_ACCOUNTS
  GhNip46CredentialStore *nip46_credentials;
  GhAccountController *accounts;
  GhNip46AuthUrl *nip46_auth_url;
  guint64 nip46_auth_generation;
  gboolean nip46_auth_pending;
#endif
#if GROUNDHOG_HAVE_RELAYS
  GhAccountRelays *relays;
#endif
#if GROUNDHOG_HAVE_OUTBOX
  GhAppOutbox *outbox;
#endif
#if GROUNDHOG_HAVE_INBOX
  GhConversationStore *conversations;
  GhDmInbox *inbox;
#endif
#if GROUNDHOG_HAVE_INBOX && GROUNDHOG_HAVE_OUTBOX
  GhContactTitles *contact_titles; /* names from the directory's cache (qp24.66) */
#endif
#if GROUNDHOG_HAVE_ACCOUNT_STORE
  GhStoreKey *store_key;
  GhAccountStore *account_store;
#if GROUNDHOG_HAVE_OUTBOX
  GhAgentLiveInbox *agent_live;
#endif
#if GROUNDHOG_HAVE_SOCIAL_LISTS
  GhSocialLists *social_lists;
#if GROUNDHOG_HAVE_DRAFT_SYNC
  GhDraftSync *draft_sync; /* NIP-37 drafts beside the lists (nostrc-9lwl7.8) */
#endif
#if GROUNDHOG_HAVE_BADGES
  GhBadgeService *badges; /* NIP-58 badges over the lists (nostrc-9lwl7.13) */
  GhBadgesBackend badges_backend;
#endif
#endif
  GSimpleAction *store_actions[4];
#endif
#if GROUNDHOG_HAVE_EXPIRY
  GhExpiry *expiry; /* the open store's, while there is one */
#endif
#if GROUNDHOG_HAVE_ATTACHMENTS
  GhNetHttp *attachments_http;  /* attachment transfers, in the network mode */
  GhAttachments *attachments;   /* the open store's files (G22) */
#endif
#if GROUNDHOG_HAVE_MLS_FILES
  GhMlsAttachments *mls_files;  /* the open store's encrypted groups' files (W25) */
#endif
#if GROUNDHOG_HAVE_NOTIFIER
  GhNotifier *notifier;
#endif
#if GROUNDHOG_HAVE_BACKGROUND
  GhBackground *background;
#endif
#if GROUNDHOG_HAVE_NEW_MESSAGE
  GhNip05 *nip05; /* New Message's address lookups (G18) */
#endif
#if GROUNDHOG_HAVE_ACCOUNTS
  GSimpleAction *preferences_action;
  GSimpleAction *about_action;
  GSimpleAction *network_settings_action;
  GSimpleAction *inbox_details_action;
  GhPreferencesDialog *preferences_dialog; /* weak: the one that is open */
#if GROUNDHOG_HAVE_NEW_MESSAGE && GROUNDHOG_HAVE_MLS_UI
  GCancellable *agent_chat_cancel; /* one agent DM creation at a time */
#endif
#endif
  guint started; /* services initialized, from the top of the table */
};

/* ---- services ---------------------------------------------------------------
 * One init/teardown pair each. Teardown is the exact reverse of init. */

static void
dispose_object(gpointer object_ptr)
{
  GObject **object = object_ptr;
  if (*object)
    g_object_run_dispose(*object);
  g_clear_object(object);
}

#if GROUNDHOG_HAVE_ACCOUNTS
#if GROUNDHOG_HAVE_SOCIAL_LISTS && (GROUNDHOG_HAVE_ATTACHMENTS || GROUNDHOG_HAVE_MLS_UI)
static GStrv
account_attachment_servers(GObject *owner)
{
  return gh_social_lists_dup_servers(GH_SOCIAL_LISTS(owner), NULL);
}
#if GROUNDHOG_HAVE_ATTACHMENTS
GObject *
gh_app_services_get_buzz_service(GhAppServices *self)
{
  return self->outbox ? gh_app_outbox_get_buzz_service(self->outbox) : NULL;
}

static gboolean
save_attachment_servers(GObject *owner, const gchar *const *servers, GError **error)
{
  return gh_social_lists_set_servers(GH_SOCIAL_LISTS(owner), servers, error);
}
#endif
#endif

static gboolean
settings_init(GhAppServices *self, GError **error)
{
  (void)error;
  self->settings = g_settings_new(GROUNDHOG_APP_ID);
#if GROUNDHOG_HAVE_SOCIAL_LISTS
  /* Account relay discovery may start before the asynchronous store opens. */
  gh_relay_deny_policy_revoke(gh_relay_deny_policy_get_default());
#endif
  return TRUE;
}

static void
settings_teardown(GhAppServices *self)
{
  g_clear_object(&self->settings);
}

static gboolean
diagnostics_init(GhAppServices *self, GError **error)
{
  (void)error;
  self->diagnostics = gh_diagnostics_new(self->settings, NULL);
  gh_diagnostics_set_default(self->diagnostics);
  return self->diagnostics != NULL;
}

static void
diagnostics_teardown(GhAppServices *self)
{
  gh_diagnostics_set_default(NULL);
  gh_diagnostics_free(self->diagnostics);
  self->diagnostics = NULL;
}

static void
on_account_auth_changed(GhAccountController *accounts, GhAppServices *self)
{
  if (self->nip46_auth_url && self->nip46_auth_pending &&
      self->nip46_auth_generation != gh_account_controller_get_generation(accounts)) {
    gh_nip46_auth_url_clear(self->nip46_auth_url);
    self->nip46_auth_pending = FALSE;
  }
}

static gboolean
on_account_auth_url(GhAccountController *accounts, const gchar *url,
                    GhAppServices *self)
{
  if (!self->nip46_auth_url) return FALSE;
  gboolean handled = gh_nip46_auth_url_handle(self->nip46_auth_url, url,
    gh_account_controller_get_cancellable(accounts));
  if (handled) {
    self->nip46_auth_generation = gh_account_controller_get_generation(accounts);
    self->nip46_auth_pending = TRUE;
  }
  return handled;
}

static void
on_account_auth_launch_failed(GhNip46AuthUrl *prompt, GError *error,
                              GhAppServices *self)
{
  (void)prompt; (void)self;
  g_warning("Could not open signer authorization page: %s", error->message);
}

/* The active account, its signer and its generation. Without a session bus
 * the signer is reported unreachable, not faked. */
static gboolean
accounts_init(GhAppServices *self, GError **error)
{
  (void)error;
#ifdef GH_MLS_TEST_HOOKS
  if (g_strcmp0(g_getenv("GH_TEST_CONTROL"), "1") == 0)
    self->nip46_credentials = gh_nip46_credential_store_new_secret_service();
  else
#endif
    self->nip46_credentials = gh_nip46_credential_store_new();
  self->accounts = gh_account_controller_new_with_credentials(self->settings,
    g_application_get_dbus_connection(G_APPLICATION(self->app)),
    self->nip46_credentials);
  self->nip46_auth_url = gh_nip46_auth_url_new(self->app, NULL);
  g_signal_connect(self->accounts, "auth-url", G_CALLBACK(on_account_auth_url), self);
  g_signal_connect(self->accounts, "changed", G_CALLBACK(on_account_auth_changed), self);
  g_signal_connect(self->nip46_auth_url, "launch-failed",
                   G_CALLBACK(on_account_auth_launch_failed), self);
  return TRUE;
}

/* Revokes the account generation even if a listing is still in flight. */
static void
accounts_teardown(GhAppServices *self)
{
  dispose_object(&self->accounts);
  dispose_object(&self->nip46_auth_url);
  dispose_object(&self->nip46_credentials);
}
#endif

#if GROUNDHOG_HAVE_ACCOUNTS && GROUNDHOG_HAVE_TOR
/* The network mode (privacy charter §4.2, G09), installed before any relay
 * scope or publish exists: from here on every one of them goes through the
 * network-mode dispatcher (gh-relay-net.h), so Tor mode never connects
 * directly, and a mode change closes every connection of the old mode. */
static gboolean
network_init(GhAppServices *self, GError **error)
{
  (void)error;
  self->network = gh_net_session_new(self->settings);
  gh_relay_net_install(self->network);
  return TRUE;
}

/* After every service that connects has stopped. */
static void
network_teardown(GhAppServices *self)
{
  gh_relay_net_install(NULL);
  dispose_object(&self->network);
}

/* "Can't reach Tor — Groundhog won't connect without it" (§7.15 #6). */
static void
sync_tor_banner(GhNetSession *network, GParamSpec *pspec, gpointer status)
{
  (void)pspec;
  gh_status_set_tor_unreachable(GH_STATUS(status),
                                gh_net_session_get_tor_state(network) == GH_NET_TOR_UNREACHABLE);
}

static void
sync_preferences_tor(GhNetSession *network, GParamSpec *pspec, gpointer dialog)
{
  (void)pspec;
  static const GhPreferencesTorStatus status[] = {
    [GH_NET_TOR_OFF] = GH_PREFERENCES_TOR_STATUS_UNKNOWN,
    [GH_NET_TOR_CHECKING] = GH_PREFERENCES_TOR_STATUS_CHECKING,
    [GH_NET_TOR_READY] = GH_PREFERENCES_TOR_STATUS_REACHABLE,
    [GH_NET_TOR_UNREACHABLE] = GH_PREFERENCES_TOR_STATUS_UNREACHABLE,
  };
  gh_preferences_dialog_set_tor_status(GH_PREFERENCES_DIALOG(dialog),
                                       status[gh_net_session_get_tor_state(network)]);
}
#endif

#if GH_APP_RELAY_GUARD
/* Without G09 (charter P5): installed before any relay scope or publish
 * exists, so network-mode tor, or a mode this build does not know, never
 * connects directly; a change to it closes every connection. */
static gboolean
guard_init(GhAppServices *self, GError **error)
{
  (void)error;
  gh_relay_guard_install(self->settings);
  return TRUE;
}

/* After every service that connects has stopped. */
static void
guard_teardown(GhAppServices *self)
{
  (void)self;
  gh_relay_guard_install(NULL);
}

/* "Tor isn't available in this build — Groundhog won't connect until you
 * choose another network setting". */
static void
sync_tor_unavailable(GSettings *settings, const gchar *key, gpointer status)
{
  (void)key;
  g_autofree gchar *mode = g_settings_get_string(settings, "network-mode");
  gh_status_set_tor_unavailable(GH_STATUS(status), !gh_relay_guard_mode_allowed(mode));
}
#endif

#if GROUNDHOG_HAVE_RELAYS
/* Follows the generation: the previous account's REQs close before the
 * next account's open. */
static gboolean
relays_init(GhAppServices *self, GError **error)
{
  (void)error;
  self->relays = gh_account_relays_new(self->accounts, self->settings, NULL, NULL);
  return TRUE;
}

static void
relays_teardown(GhAppServices *self)
{
  dispose_object(&self->relays);
}
#endif

#if GROUNDHOG_HAVE_OUTBOX
#if GROUNDHOG_HAVE_INBOX && GROUNDHOG_HAVE_OUTBOX
static void on_delete_request(const gchar *, const gchar *, const gchar *, gpointer);
#endif

/* Recipient 10050 lookup and the NIP-17 sealer/publisher each account's
 * durable outbox drives. */
static gboolean
sender_init(GhAppServices *self, GError **error)
{
  (void)error;
  GhAppOutboxConfig config = {
    .accounts = self->accounts,
    .account_relays = self->relays,
    .settings = self->settings,
    /* Encrypted groups run only once their UI ships (qp24.13 part 2). */
    .encrypted_groups = GH_FEATURE_ENCRYPTED_GROUPS,
  };
  self->outbox = gh_app_outbox_new(&config);
#if GROUNDHOG_HAVE_INBOX && GROUNDHOG_HAVE_OUTBOX
  gh_app_outbox_set_delete_func(self->outbox, on_delete_request, self);
#endif
  return TRUE;
}

static void
sender_teardown(GhAppServices *self)
{
  g_clear_pointer(&self->outbox, gh_app_outbox_free);
}
#endif

#if GROUNDHOG_HAVE_INBOX
static gboolean
conversations_init(GhAppServices *self, GError **error)
{
  (void)error;
  self->conversations = gh_conversation_store_new();
#if GROUNDHOG_HAVE_OUTBOX
  /* The contact directory refreshes the peers of accepted rooms only (G10). */
  gh_app_outbox_set_conversations(self->outbox, self->conversations);
  /* ... and their cached names title those rooms (nostrc-qp24.66). */
  GhContactDirectory *directory = gh_app_outbox_get_directory(self->outbox);
  if (directory)
    self->contact_titles = gh_contact_titles_new(self->conversations, directory);
#endif
  return TRUE;
}

static void
conversations_teardown(GhAppServices *self)
{
#if GROUNDHOG_HAVE_OUTBOX
  dispose_object(&self->contact_titles);
  gh_app_outbox_set_conversations(self->outbox, NULL);
#endif
  g_clear_object(&self->conversations);
}

/* Contacts nothing until an account is active and its own inbox list is
 * known. With the encrypted store it also waits for the account's store. */
static gboolean
inbox_init(GhAppServices *self, GError **error)
{
  (void)error;
#if GROUNDHOG_HAVE_ACCOUNT_STORE
  self->inbox = gh_dm_inbox_new_with_storage(self->accounts, self->relays, self->conversations,
                                             NULL, NULL, NULL);
#else
  /* No encrypted store in this build: messages and their seen keys stay in
   * memory (a restart fetches them again); only rejected wrap ids are kept,
   * under a pseudonymous name in $XDG_STATE_HOME/groundhog/nip17. */
  self->inbox = gh_dm_inbox_new(self->accounts, self->relays, self->conversations, NULL, NULL,
                                NULL, NULL);
#endif
#ifdef GH_DM_INBOX_NIP11
  g_autoptr(GhNetHttp) nip11_http = gh_net_http_new(self->settings);
  gh_dm_inbox_set_nip11_http(self->inbox, nip11_http);
#endif
#if GROUNDHOG_HAVE_OUTBOX
  /* Welcomes arrive in the inbox; the MLS service takes them (qp24.13). */
  gh_app_outbox_set_inbox(self->outbox, G_OBJECT(self->inbox));
#endif
  /* W33: older NIP-04 DMs, read-only, while the NIP-17 inbox runs. */
  self->nip04 = gh_nip04_inbox_new(self->accounts, self->relays, self->conversations,
                                   self->inbox, NULL, NULL);
  return TRUE;
}

/* Its REQs and pending signer unwraps are cancelled while the relay lists
 * and the account generation they belong to still exist. */
static void
inbox_teardown(GhAppServices *self)
{
  if (self->nip04)
    g_object_run_dispose(G_OBJECT(self->nip04));
  g_clear_object(&self->nip04);
#if GROUNDHOG_HAVE_OUTBOX
  gh_app_outbox_set_inbox(self->outbox, NULL);
#endif
  dispose_object(&self->inbox);
}
#endif

#if GROUNDHOG_HAVE_ACCOUNT_STORE
/* One GhStoreKey per process (per-account operations are ordered in it). */
static gboolean
store_key_init(GhAppServices *self, GError **error)
{
  (void)error;
#ifdef GH_MLS_TEST_HOOKS
  /* The acceptance harness (tests/app/test_two_instance_acceptance.c) runs
   * this process against its own Secret Service on a private bus. On macOS
   * the platform default is the login Keychain, which a test must never
   * touch (and which cannot open the harness's store). */
  if (g_strcmp0(g_getenv("GH_TEST_CONTROL"), "1") == 0) {
    self->store_key = gh_store_key_new_secret_service();
    return TRUE;
  }
#endif
  self->store_key = gh_store_key_new(NULL);
  return TRUE;
}

static void
store_key_teardown(GhAppServices *self)
{
  dispose_object(&self->store_key);
}

#if GROUNDHOG_HAVE_SOCIAL_LISTS && GROUNDHOG_HAVE_DRAFT_SYNC && GROUNDHOG_HAVE_INBOX && GROUNDHOG_HAVE_OUTBOX
/* The window side of draft synchronization (gh-send-ui.h): every window
 * with the send UI sees the same remote revisions and status. */
static gboolean
draft_sync_composer_focused(const gchar *room_key, gpointer data)
{
  GhAppServices *self = data;
  for (GList *l = gtk_application_get_windows(self->app); l; l = l->next)
    if (GH_IS_WINDOW(l->data) && gh_send_ui_composer_focused(GH_WINDOW(l->data), room_key))
      return TRUE;
  return FALSE;
}

static void
draft_sync_apply(const gchar *room_key, const gchar *text, gpointer data)
{
  GhAppServices *self = data;
  for (GList *l = gtk_application_get_windows(self->app); l; l = l->next)
    if (GH_IS_WINDOW(l->data))
      gh_send_ui_apply_remote_draft(GH_WINDOW(l->data), room_key, text);
}

static void
draft_sync_changed(GhDraftSync *sync, GhAppServices *self)
{
  for (GList *l = gtk_application_get_windows(self->app); l; l = l->next)
    if (GH_IS_WINDOW(l->data))
      gh_send_ui_set_draft_status(GH_WINDOW(l->data), gh_draft_sync_get_status(sync),
                                  gh_draft_sync_can_retry(sync));
}

static void
draft_sync_shown(const gchar *room_key, gpointer data)
{
  GhAppServices *self = data;
  gh_draft_sync_set_shown_room(self->draft_sync, room_key);
}

static void
draft_sync_retry(gpointer data)
{
  GhAppServices *self = data;
  gh_draft_sync_retry(self->draft_sync);
}
#elif GROUNDHOG_HAVE_SOCIAL_LISTS && GROUNDHOG_HAVE_DRAFT_SYNC
static gboolean draft_sync_composer_focused(const gchar *room_key, gpointer data)
{ (void) room_key; (void) data; return FALSE; }
static void draft_sync_apply(const gchar *room_key, const gchar *text, gpointer data)
{ (void) room_key; (void) text; (void) data; }
static void draft_sync_changed(GhDraftSync *sync, GhAppServices *self) { (void) sync; (void) self; }
#endif

#if GROUNDHOG_HAVE_INBOX
/* ---- profile-picture policy (owner decisions D2/D3, plan §3.6) ----------------
 * Every window's picture cache asks here whether the account follows a
 * pubkey (the follow list, read only while load-profile-pictures is on) or
 * hides it through the loaded account message policy.
 * Following never writes consent and never accepts a request. */
static gboolean
picture_policy_is_followed(gpointer data, const gchar *pubkey)
{
#if GROUNDHOG_HAVE_SOCIAL_LISTS
  GhAppServices *self = data;
  return self->social_lists && gh_social_lists_is_followed(self->social_lists, pubkey);
#else
  (void)data; (void)pubkey;
  return FALSE;
#endif
}

static gboolean
picture_policy_is_hidden(gpointer data, const gchar *pubkey)
{
#if GROUNDHOG_HAVE_SOCIAL_LISTS
  GhAppServices *self = data;
  return gh_social_lists_is_hidden(self->social_lists, pubkey);
#else
  (void)data; (void)pubkey;
  return FALSE;
#endif
}

static const GhPicturePolicy picture_policy = {
  picture_policy_is_followed, picture_policy_is_hidden
};
#endif

#if GROUNDHOG_HAVE_OUTBOX && (GROUNDHOG_HAVE_GROUP_UI || GROUNDHOG_HAVE_MLS_UI)
/* ---- group rosters surfaced for the directory (plan §3.6) ----------------------
 * Members and admins of joined NIP-29 groups and members of active MLS
 * groups are surfaced like conversation peers: a followed one may be looked
 * up (its kind 0 only). The services live beside the outbox per open
 * store; their models and each room's roster signals re-feed the directory. */
#if GROUNDHOG_HAVE_GROUP_UI
static GhNip29Service *group_ui_service(gpointer data);
#endif
#if GROUNDHOG_HAVE_MLS_UI
static GhMlsService *mls_ui_service(gpointer data);
#endif
static void rosters_sync(GhAppServices *self);

/* Connected swapped: every roster signal, whatever its arguments. */
static void
on_roster_changed(GhAppServices *self)
{
  rosters_sync(self);
}

static void
roster_watch(GhAppServices *self, gpointer object, const gchar *first, const gchar *second)
{
  if (g_signal_handler_find(object, G_SIGNAL_MATCH_FUNC | G_SIGNAL_MATCH_DATA, 0, 0, NULL,
                            on_roster_changed, self))
    return;
  g_signal_connect_swapped(object, first, G_CALLBACK(on_roster_changed), self);
  if (second)
    g_signal_connect_swapped(object, second, G_CALLBACK(on_roster_changed), self);
}

static void
rosters_sync(GhAppServices *self)
{
  GhContactDirectory *directory = gh_app_outbox_get_directory(self->outbox);
  if (!directory)
    return;
  g_autoptr(GPtrArray) roster = g_ptr_array_new_with_free_func(g_free);
#if GROUNDHOG_HAVE_GROUP_UI
  GListModel *rooms = (GListModel *)group_ui_service(self);
  if (rooms) {
    roster_watch(self, rooms, "items-changed", NULL);
    guint n = g_list_model_get_n_items(rooms);
    for (guint i = 0; i < n; i++) {
      g_autoptr(GhNip29Room) room = g_list_model_get_item(rooms, i);
      roster_watch(self, room, "group-changed", "notify::join-state");
      const GhNip29Group *group = gh_nip29_room_get_group(room);
      if (!group || gh_nip29_room_get_join_state(room) != GH_NIP29_JOIN_MEMBER)
        continue;
      g_auto(GStrv) members = NULL;
      gh_nip29_group_dup_members(group, &members);
      for (guint m = 0; members && members[m]; m++)
        g_ptr_array_add(roster, g_strdup(members[m]));
      g_autoptr(GPtrArray) admins = gh_nip29_group_dup_admins(group);
      for (guint a = 0; admins && a < admins->len; a++)
        g_ptr_array_add(roster, g_strdup(((GhNip29Admin *)g_ptr_array_index(admins, a))->pubkey));
    }
  }
#endif
#if GROUNDHOG_HAVE_MLS_UI
  GListModel *groups = (GListModel *)mls_ui_service(self);
  if (groups) {
    roster_watch(self, groups, "items-changed", NULL);
    guint n = g_list_model_get_n_items(groups);
    for (guint i = 0; i < n; i++) {
      g_autoptr(GhMlsGroup) group = g_list_model_get_item(groups, i);
      roster_watch(self, group, "members-changed", "notify::active");
      if (!gh_mls_group_get_active(group))
        continue;
      g_auto(GStrv) members = gh_mls_group_dup_members(group);
      for (guint m = 0; members && members[m]; m++)
        g_ptr_array_add(roster, g_strdup(members[m]));
    }
  }
#endif
  g_ptr_array_add(roster, NULL);
  gh_contact_directory_set_roster(directory, (const gchar *const *)roster->pdata);
}
#endif

#if GROUNDHOG_HAVE_SOCIAL_LISTS
/* Kind 3 is read only while load-profile-pictures is on, from the discovery
 * relays plus the account's write relays (PD-12: never from the send path,
 * never the whole list's kind 0). */
static void
sync_follow_reads(GSettings *settings, const gchar *key, gpointer data)
{
  (void)key;
  GhAppServices *self = data;
  g_auto(GStrv) discovery = g_settings_get_strv(settings, "discovery-relays");
  gh_social_lists_set_follow_reads(self->social_lists,
                                   g_settings_get_boolean(settings, "load-profile-pictures"),
                                   (const gchar *const *)discovery);
}

/* The follow set changed: the directory's eligibility and every window's
 * picture decision follow. */
static void
on_follows_changed(GhSocialLists *lists, gpointer data)
{
  GhAppServices *self = data;
#if GROUNDHOG_HAVE_OUTBOX
  GhContactDirectory *directory = gh_app_outbox_get_directory(self->outbox);
  if (directory)
    gh_contact_directory_set_follows(directory, gh_social_lists_get_follows(lists));
#else
  (void)lists;
#endif
#if GROUNDHOG_HAVE_INBOX
  for (GList *w = gtk_application_get_windows(GTK_APPLICATION(g_application_get_default()));
       w; w = w->next)
    if (GH_IS_WINDOW(w->data))
      gh_conversation_list_picture_policy_changed(GH_WINDOW(w->data));
#endif
}
#endif

#if GROUNDHOG_HAVE_SOCIAL_LISTS
static gboolean
report_public_room(gpointer data, const gchar *room_id)
{
#if GROUNDHOG_HAVE_OUTBOX && GROUNDHOG_HAVE_GROUP_UI
  GhAppServices *self = data;
  GObject *service = gh_app_outbox_get_nip29_service(self->outbox);
  GhNip29Room *room = GH_IS_NIP29_SERVICE(service)
      ? gh_nip29_service_lookup_room(GH_NIP29_SERVICE(service), room_id) : NULL;
  return room && gh_nip29_group_is_known_public(gh_nip29_room_get_group(room));
#else
  (void)data; (void)room_id;
  return FALSE;
#endif
}
#endif

#if GROUNDHOG_HAVE_GROUP_UI
static void
sync_workspace_window(GhAppServices *self, GhWindow *window)
{
  GObject *service = gh_app_services_get_buzz_service(self);
  gh_buzz_ui_set_service(window, service ? GH_BUZZ_SERVICE(service) : NULL,
                        self->conversations, gh_account_store_get_account(self->account_store));
}

static void
workspaces_changed(GhAppServices *self)
{
  for (GList *l = gtk_application_get_windows(self->app); l; l = l->next)
    if (GH_IS_WINDOW(l->data))
      sync_workspace_window(self, l->data);
}

static void
workspaces_closing(GhAppServices *self)
{
  for (GList *l = gtk_application_get_windows(self->app); l; l = l->next)
    if (GH_IS_WINDOW(l->data))
      gh_buzz_ui_set_service(l->data, NULL, NULL, NULL);
}

#if GROUNDHOG_HAVE_CONVERSATION_INFO
static gboolean
show_relay_room_info(GhWindow *window, GhConversation *conversation, gpointer data)
{
  if (gh_buzz_ui_is_workspace_room(window, conversation))
    return gh_buzz_ui_show_channel_info(window, conversation);
  return gh_group_ui_show_info(window, conversation, data);
}
#endif
#endif

#if GROUNDHOG_HAVE_OUTBOX
static void
apply_agent_activity_mode(GhAppServices *self, GObject *outbox, guint64 generation)
{
  if (!outbox)
    return;
  GhAgentActivityMode mode = gh_agent_live_inbox_get_mode(self->agent_live, generation,
    g_settings_get_boolean(self->settings, "private-agent-activity"));
  gh_outbox_set_agent_activity_mode(GH_OUTBOX(outbox), generation, mode);
}

static GObject *
create_account_outbox(GhStore *store, gpointer data, GError **error)
{
  GhAppServices *self = data;
  guint64 generation = gh_account_controller_get_generation(self->accounts);
  GObject *outbox = gh_app_outbox_create(store, self->outbox, error);
  if (outbox)
    gh_app_outbox_set_stored_conversations(self->outbox,
      gh_account_store_get_conversations(self->account_store));
  apply_agent_activity_mode(self, outbox, generation);
  return outbox;
}

static void
sync_agent_activity_mode(GhAppServices *self)
{
  apply_agent_activity_mode(self, gh_account_store_get_outbox(self->account_store),
                            gh_account_store_get_generation(self->account_store));
}

static void
sync_agent_live(GhAppServices *self)
{
  gh_agent_live_inbox_bind(self->agent_live,
    gh_account_store_get_outbox(self->account_store) ?
      gh_account_store_get_generation(self->account_store) : 0,
    g_settings_get_boolean(self->settings, "private-agent-activity"));
  sync_agent_activity_mode(self);
}

static void
on_agent_activity_changed(GSettings *settings, gchar *key, gpointer data)
{
  (void)settings;
  (void)key;
  sync_agent_live(data);
}

static void
agent_live_store_closing(GhAppServices *self)
{
  gh_agent_live_inbox_bind(self->agent_live, 0, FALSE);
}

#if (GROUNDHOG_HAVE_ACCOUNTS && GROUNDHOG_HAVE_TOR) || GH_APP_RELAY_GUARD
static void
agent_live_network_changed(GhAppServices *self)
{
  gh_agent_live_inbox_network_changed(self->agent_live);
}
#endif

static GListModel *
agent_live_feed(GObject *source, const gchar *room)
{
  return gh_agent_live_inbox_get_room_feed(GH_AGENT_LIVE_INBOX(source), room);
}
#endif

static gboolean
account_store_init(GhAppServices *self, GError **error)
{
  (void)error;
  GhAccountStoreConfig config = {
    .accounts = self->accounts,
    .store_key = self->store_key,
    .conversations = self->conversations,
    .inbox = self->inbox,
    .settings = self->settings,
#if GROUNDHOG_HAVE_OUTBOX
    .create_outbox = create_account_outbox,
    .outbox_data = self,
#endif
  };
#if GROUNDHOG_HAVE_SOCIAL_LISTS
  self->social_lists = gh_social_lists_new_with_settings(NULL, self->settings);
  GhListAdapterNetwork list_network = { .accounts = self->accounts };
  gh_social_lists_set_network(self->social_lists, &list_network, self->relays);
  g_signal_connect(self->social_lists, "follows-changed", G_CALLBACK(on_follows_changed), self);
  g_signal_connect(self->social_lists, "hide-policy-changed", G_CALLBACK(on_follows_changed), self);
  g_signal_connect(self->settings, "changed::load-profile-pictures",
                   G_CALLBACK(sync_follow_reads), self);
  g_signal_connect(self->settings, "changed::discovery-relays",
                   G_CALLBACK(sync_follow_reads), self);
  sync_follow_reads(self->settings, NULL, self);
#if GROUNDHOG_HAVE_OUTBOX
  gh_app_outbox_set_social_lists(self->outbox, self->social_lists);
#endif
#if GROUNDHOG_HAVE_DRAFT_SYNC
  self->draft_sync = gh_draft_sync_new(self->social_lists);
  gh_draft_sync_set_network(self->draft_sync, &list_network);
  GhDraftSyncApplier applier = { draft_sync_composer_focused, draft_sync_apply };
  gh_draft_sync_set_applier(self->draft_sync, &applier, self);
  g_signal_connect(self->draft_sync, "changed", G_CALLBACK(draft_sync_changed), self);
#endif
#endif
  self->account_store = gh_account_store_new(&config);
#if GROUNDHOG_HAVE_OUTBOX
  self->agent_live = gh_agent_live_inbox_new(self->accounts, self->relays, NULL);
  g_signal_connect_swapped(self->agent_live, "notify::healthy",
                           G_CALLBACK(sync_agent_activity_mode), self);
  g_signal_connect_swapped(self->account_store, "changed", G_CALLBACK(sync_agent_live), self);
  g_signal_connect_swapped(self->account_store, "store-closing",
                           G_CALLBACK(agent_live_store_closing), self);
  g_signal_connect(self->settings, "changed::private-agent-activity",
                   G_CALLBACK(on_agent_activity_changed), self);
#if GROUNDHOG_HAVE_ACCOUNTS && GROUNDHOG_HAVE_TOR
  g_signal_connect_swapped(self->network, "changed", G_CALLBACK(agent_live_network_changed), self);
  g_signal_connect_swapped(self->network, "local-network-changed",
                           G_CALLBACK(agent_live_network_changed), self);
#elif GH_APP_RELAY_GUARD
  g_signal_connect_swapped(self->settings, "changed::network-mode",
                           G_CALLBACK(agent_live_network_changed), self);
#endif
  sync_agent_live(self);
#endif
#if GROUNDHOG_HAVE_GROUP_UI
  g_signal_connect_swapped(self->account_store, "changed", G_CALLBACK(workspaces_changed), self);
  g_signal_connect_swapped(self->account_store, "store-closing", G_CALLBACK(workspaces_closing), self);
#endif
#if GROUNDHOG_HAVE_SOCIAL_LISTS
  gh_social_lists_attach_store(self->social_lists, self->account_store);
#if GROUNDHOG_HAVE_DRAFT_SYNC
  gh_draft_sync_attach_store(self->draft_sync, self->account_store);
#endif
  gh_hide_account_install(self->app, self->social_lists);
  g_autoptr(GhReportService) reports = gh_report_service_new(self->social_lists,
      self->account_store, &list_network, NULL);
  gh_report_dialog_install(self->app, reports, self->social_lists, report_public_room, self);
#if GROUNDHOG_HAVE_BADGES
  self->badges = gh_badge_service_new(self->social_lists, self->account_store, &list_network,
                                      self->settings);
  self->badges_backend = gh_badge_service_backend(self->badges);
  gh_badges_ui_install(self->app, &self->badges_backend);
#endif
#endif
#if GROUNDHOG_HAVE_OUTBOX && (GROUNDHOG_HAVE_GROUP_UI || GROUNDHOG_HAVE_MLS_UI)
  /* The group services come and go with the open store. */
  g_signal_connect_swapped(self->account_store, "changed", G_CALLBACK(on_roster_changed), self);
#endif
  return TRUE;
}

/* Stops the inbox and the outbox, detaches the model and closes the store,
 * in that order. */
static void
account_store_teardown(GhAppServices *self)
{
#if GROUNDHOG_HAVE_OUTBOX
  g_signal_handlers_disconnect_by_func(self->settings, on_agent_activity_changed, self);
#if GROUNDHOG_HAVE_ACCOUNTS && GROUNDHOG_HAVE_TOR
  g_signal_handlers_disconnect_by_func(self->network, agent_live_network_changed, self);
#elif GH_APP_RELAY_GUARD
  g_signal_handlers_disconnect_by_func(self->settings, agent_live_network_changed, self);
#endif
  g_signal_handlers_disconnect_by_func(self->account_store, sync_agent_live, self);
  g_signal_handlers_disconnect_by_func(self->account_store, agent_live_store_closing, self);
  agent_live_store_closing(self);
  g_signal_handlers_disconnect_by_data(self->agent_live, self);
  g_clear_object(&self->agent_live);
#endif
#if GROUNDHOG_HAVE_GROUP_UI
  workspaces_closing(self);
  g_signal_handlers_disconnect_by_func(self->account_store, workspaces_changed, self);
  g_signal_handlers_disconnect_by_func(self->account_store, workspaces_closing, self);
#endif
#if GROUNDHOG_HAVE_OUTBOX && (GROUNDHOG_HAVE_GROUP_UI || GROUNDHOG_HAVE_MLS_UI)
  g_signal_handlers_disconnect_by_func(self->account_store, on_roster_changed, self);
#endif
#if GROUNDHOG_HAVE_SOCIAL_LISTS
#if GROUNDHOG_HAVE_BADGES
  gh_badges_ui_uninstall(self->app);
  gh_badge_service_close(self->badges);
#endif
  gh_report_dialog_uninstall(self->app);
  gh_hide_account_uninstall(self->app);
  g_signal_handlers_disconnect_by_func(self->settings, sync_follow_reads, self);
  g_signal_handlers_disconnect_by_func(self->social_lists, on_follows_changed, self);
#if GROUNDHOG_HAVE_OUTBOX
  gh_app_outbox_set_social_lists(self->outbox, NULL);
#endif
#if GROUNDHOG_HAVE_DRAFT_SYNC
  /* Drafts stop before the lists they read relays from, and both before
   * the store closes (P7). */
  gh_draft_sync_close(self->draft_sync);
#endif
  gh_social_lists_close(self->social_lists);
#endif
  dispose_object(&self->account_store);
#if GROUNDHOG_HAVE_SOCIAL_LISTS
#if GROUNDHOG_HAVE_DRAFT_SYNC
  dispose_object(&self->draft_sync);
#endif
#if GROUNDHOG_HAVE_BADGES
  dispose_object(&self->badges);
  self->badges_backend = (GhBadgesBackend){ 0 };
#endif
  dispose_object(&self->social_lists);
#endif
}

/* The store banners' buttons (GH_STATUS_ACTION_STORE_*). */
enum { ACTION_UNLOCK, ACTION_RETRY, ACTION_EPHEMERAL, ACTION_START_FRESH };
static const gchar *const store_action_names[] = {
  [ACTION_UNLOCK] = "store-unlock",
  [ACTION_RETRY] = "store-retry",
  [ACTION_EPHEMERAL] = "store-continue-without-saving",
  [ACTION_START_FRESH] = "store-start-fresh",
};

static void
sync_store_actions(GhAppServices *self)
{
  GhAccountStoreState state = gh_account_store_get_state(self->account_store);
  g_simple_action_set_enabled(self->store_actions[ACTION_UNLOCK],
                              state == GH_ACCOUNT_STORE_LOCKED);
  g_simple_action_set_enabled(self->store_actions[ACTION_RETRY],
                              state == GH_ACCOUNT_STORE_LOCKED ||
                              state == GH_ACCOUNT_STORE_UNAVAILABLE ||
                              state == GH_ACCOUNT_STORE_KEY_MISSING ||
                              state == GH_ACCOUNT_STORE_ERROR);
  g_simple_action_set_enabled(self->store_actions[ACTION_EPHEMERAL],
                              state == GH_ACCOUNT_STORE_UNAVAILABLE &&
                              gh_account_controller_get_active_backend(self->accounts) !=
                                GH_SIGNER_BACKEND_NIP46);
  g_simple_action_set_enabled(self->store_actions[ACTION_START_FRESH],
                              state == GH_ACCOUNT_STORE_KEY_MISSING ||
                              state == GH_ACCOUNT_STORE_CORRUPT);
}

static void
on_store_action(GSimpleAction *action, GVariant *parameter, gpointer data)
{
  GhAppServices *self = data;
  const gchar *name = g_action_get_name(G_ACTION(action));
  g_autoptr(GError) error = NULL;
  (void)parameter;
  if (g_str_equal(name, store_action_names[ACTION_UNLOCK]))
    gh_account_store_unlock(self->account_store);
  else if (g_str_equal(name, store_action_names[ACTION_RETRY]))
    gh_account_store_retry(self->account_store);
  else if (g_str_equal(name, store_action_names[ACTION_START_FRESH])) {
    /* Deletes messages: only after the dialog's confirmation. */
    GtkWindow *window = gtk_application_get_active_window(self->app);
    if (window)
      gh_store_status_confirm_start_fresh(GTK_WIDGET(window), self->account_store);
  } else if (!gh_account_store_continue_without_saving(self->account_store, &error))
    g_message("Groundhog could not keep messages in memory: %s", error->message);
}

static gboolean
store_actions_init(GhAppServices *self, GError **error)
{
  (void)error;
  for (guint i = 0; i < G_N_ELEMENTS(store_action_names); i++) {
    self->store_actions[i] = g_simple_action_new(store_action_names[i], NULL);
    g_signal_connect(self->store_actions[i], "activate", G_CALLBACK(on_store_action), self);
    g_action_map_add_action(G_ACTION_MAP(self->app), G_ACTION(self->store_actions[i]));
  }
  g_signal_connect_swapped(self->account_store, "changed", G_CALLBACK(sync_store_actions), self);
  sync_store_actions(self);
  return TRUE;
}

static void
store_actions_teardown(GhAppServices *self)
{
  g_signal_handlers_disconnect_by_func(self->account_store, sync_store_actions, self);
  for (guint i = 0; i < G_N_ELEMENTS(store_action_names); i++) {
    g_action_map_remove_action(G_ACTION_MAP(self->app), store_action_names[i]);
    g_clear_object(&self->store_actions[i]);
  }
}
#endif

#if GROUNDHOG_HAVE_EXPIRY
/* Disappearing messages and retention (G07): a GhExpiry for each open store
 * (saved, in memory or damaged), purging at open, on time and daily, and gone
 * as soon as that store closes. It is the one expiry timer: the conversation
 * view shows what the model holds. */
static gint64
expiry_default_timer(GhAppServices *self)
{
  return g_settings_get_int(self->settings, "default-disappearing-seconds");
}

/* The outbox lets go of entries the purge deleted with their messages. */
static void
expiry_purged(GhExpiry *expiry, const gchar *const *rumor_ids, guint n_outbox, gpointer data)
{
  GhAppServices *self = data;
  (void)expiry;
#if GROUNDHOG_HAVE_OUTBOX
  if (n_outbox > 0)
    gh_app_outbox_drop_deleted(gh_account_store_get_outbox(self->account_store), rumor_ids);
#else
  (void)rumor_ids;
  (void)self;
  (void)n_outbox;
#endif
}

/* Every window's composer shows the shown conversation's timer before
 * sending (W14 review B1): each gets the current GhExpiry, or NULL before
 * it is disposed. */
static void
expiry_share(GhAppServices *self)
{
#if GROUNDHOG_HAVE_INBOX && GROUNDHOG_HAVE_OUTBOX
  for (GList *l = gtk_application_get_windows(self->app); l; l = l->next)
    if (GH_IS_WINDOW(l->data))
      gh_send_ui_set_expiry(GH_WINDOW(l->data), self->expiry);
#else
  (void)self;
#endif
}

static void
expiry_stop(GhAppServices *self)
{
  if (!self->expiry)
    return;
  GhExpiry *expiry = g_steal_pointer(&self->expiry);
  expiry_share(self); /* the windows let go of it first */
  g_object_run_dispose(G_OBJECT(expiry));
  g_object_unref(expiry);
}

static void
expiry_sync(GhAppServices *self)
{
  GhAccountStoreState state = gh_account_store_get_state(self->account_store);
  GhStore *store = gh_account_store_get_store(self->account_store);
  /* A damaged (read-only) store still gets one: expired messages must leave
   * the conversation view even when nothing can be deleted. */
  if (!store || (state != GH_ACCOUNT_STORE_OPEN && state != GH_ACCOUNT_STORE_EPHEMERAL &&
                 state != GH_ACCOUNT_STORE_CORRUPT)) {
    expiry_stop(self);
    return;
  }
  if (self->expiry)
    return;
  GhExpiryConfig config = {
    .store = store,
    .conversations = gh_account_store_get_conversations(self->account_store),
    .retention_days = g_settings_get_int(self->settings, "retention-days"),
    .default_timer = expiry_default_timer(self),
  };
  self->expiry = gh_expiry_new(&config);
  g_signal_connect(self->expiry, "purged", G_CALLBACK(expiry_purged), self);
  g_autoptr(GError) error = NULL;
  if (!gh_expiry_purge(self->expiry, &error))
    g_warning("Groundhog could not delete expired messages: %s", error->message);
  expiry_share(self);
}

static void
expiry_settings_changed(GSettings *settings, const gchar *key, gpointer data)
{
  GhAppServices *self = data;
  if (!self->expiry)
    return;
  if (g_str_equal(key, "retention-days"))
    gh_expiry_set_retention_days(self->expiry, g_settings_get_int(settings, key));
  else if (g_str_equal(key, "default-disappearing-seconds")) {
    gh_expiry_set_default_timer(self->expiry, expiry_default_timer(self));
    expiry_share(self); /* a conversation not stored yet shows the default */
  }
}

static gboolean
expiry_init(GhAppServices *self, GError **error)
{
  (void)error;
  g_signal_connect_swapped(self->account_store, "changed", G_CALLBACK(expiry_sync), self);
  /* Right after the close, before any other store can open. */
  g_signal_connect_swapped(self->account_store, "store-closed", G_CALLBACK(expiry_stop), self);
  g_signal_connect(self->settings, "changed::retention-days",
                   G_CALLBACK(expiry_settings_changed), self);
  g_signal_connect(self->settings, "changed::default-disappearing-seconds",
                   G_CALLBACK(expiry_settings_changed), self);
  expiry_sync(self);
  return TRUE;
}

static void
expiry_teardown(GhAppServices *self)
{
  g_signal_handlers_disconnect_by_func(self->account_store, expiry_sync, self);
  g_signal_handlers_disconnect_by_func(self->account_store, expiry_stop, self);
  g_signal_handlers_disconnect_by_func(self->settings, expiry_settings_changed, self);
  expiry_stop(self);
}
#endif

/* W26 slice B (nostrc-191r): reaction chips on message bubbles. Push the
 * current reaction store from the outbox to every window's conversation
 * view. The store follows the account store lifecycle (created on open,
 * freed on close). */
#if GROUNDHOG_HAVE_INBOX && GROUNDHOG_HAVE_OUTBOX
static void on_react(GhConversation *, GhMessage *, const gchar *, gboolean, GPtrArray *, gpointer);
static gboolean on_delete_message(GhConversation *, GhMessage *, gboolean, gpointer, GError **);

static void
reactions_share(GhAppServices *self)
{
  GhReactionStore *reactions = gh_app_outbox_get_reactions(self->outbox);
  if (reactions)
    gh_reaction_store_set_policy(reactions, gh_conversation_store_get_policy(self->conversations));
  for (GList *l = gtk_application_get_windows(self->app); l; l = l->next) {
    if (!GH_IS_WINDOW(l->data))
      continue;
    GhContentPage *content = gh_window_get_content(GH_WINDOW(l->data));
    GtkWidget *view = gh_content_page_get_view(content);
    if (GH_IS_CONVERSATION_VIEW(view)) {
      gh_conversation_view_set_reaction_store(GH_CONVERSATION_VIEW(view), reactions);
      gh_conversation_view_set_reaction_func(GH_CONVERSATION_VIEW(view),
                                             on_react, self, NULL);
      gh_conversation_view_set_delete_func(GH_CONVERSATION_VIEW(view),
                                           on_delete_message, self, NULL);
    }
  }
}

static gboolean
reactions_init(GhAppServices *self, GError **error)
{
  (void)error;
  g_signal_connect_swapped(self->account_store, "changed",
                           G_CALLBACK(reactions_share), self);
  reactions_share(self);
  return TRUE;
}

static void
reactions_teardown(GhAppServices *self)
{
  g_signal_handlers_disconnect_by_func(self->account_store, reactions_share, self);
  /* Clear every window's store so nothing references the freed outbox. */
  for (GList *l = gtk_application_get_windows(self->app); l; l = l->next) {
    if (!GH_IS_WINDOW(l->data))
      continue;
    GhContentPage *content = gh_window_get_content(GH_WINDOW(l->data));
    GtkWidget *view = gh_content_page_get_view(content);
    if (GH_IS_CONVERSATION_VIEW(view)) {
      gh_conversation_view_set_reaction_store(GH_CONVERSATION_VIEW(view), NULL);
      gh_conversation_view_set_reaction_func(GH_CONVERSATION_VIEW(view),
                                             NULL, NULL, NULL);
      gh_conversation_view_set_delete_func(GH_CONVERSATION_VIEW(view), NULL, NULL, NULL);
    }
  }
}
#endif

/* W26 slice B (nostrc-191r): the user toggled a reaction. Dispatch to the
 * appropriate backend based on the conversation type. */
#if GROUNDHOG_HAVE_INBOX && GROUNDHOG_HAVE_OUTBOX
/* Delete for Me / Delete for Everyone from a bubble's menu (groundhog/
 * bubble-menu): gh_app_outbox_delete_message() on the open store, or for
 * a group's message its service's (groundhog/deletion). */
static gboolean
on_delete_message(GhConversation *conversation, GhMessage *message, gboolean for_everyone,
                  gpointer user_data, GError **error)
{
  GhAppServices *self = user_data;
  if (gh_conversation_get_backend(conversation) != GH_CONVERSATION_BACKEND_NIP17)
    return gh_app_outbox_delete_group_message(self->outbox, conversation, message, for_everyone,
                                              error);
  return gh_app_outbox_delete_message(gh_account_store_get_conversations(self->account_store),
                                      gh_account_store_get_outbox(self->account_store),
                                      conversation, message, for_everyone, error);
}

/* A NIP-09 request received in a NIP-17 room (from another member, or the
 * self-copy of one sent from another device): its author's own message
 * there is deleted as with Delete for Me; anyone else's is left alone. */
static void
on_delete_request(const gchar *room_id, const gchar *rumor_id, const gchar *author_pubkey,
                  gpointer user_data)
{
  GhAppServices *self = user_data;
  GhStoreConversations *stored = gh_account_store_get_conversations(self->account_store);
  g_autoptr(GError) error = NULL;
  if (stored && author_pubkey &&
      !gh_app_outbox_honour_deletion(stored, gh_account_store_get_outbox(self->account_store),
                                     room_id, rumor_id, author_pubkey, NULL, &error))
    g_message("Groundhog could not honour a deletion request: %s", error->message);
}

static void
on_react(GhConversation *conversation, GhMessage *target, const gchar *emoji,
         gboolean add, GPtrArray *emoji_tags, gpointer user_data)
{
  GhAppServices *self = user_data;
  GhReactionStore *reactions = gh_app_outbox_get_reactions(self->outbox);
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  const gchar *target_id = gh_message_get_rumor_id(target);
  const gchar *target_pubkey = gh_message_get_sender(target);
  gint target_kind = gh_message_get_kind(target);
  g_autofree gchar *target_kind_str = g_strdup_printf("%d", target_kind);

  if (!add) {
    g_autoptr(GError) error = NULL;
    if (!gh_app_outbox_remove_reaction(self->outbox, conversation, target_id, emoji, &error) &&
        error)
      g_message("Groundhog could not queue a reaction deletion: %s", error->message);
    return;
  }

  /* W26 slice B review fix (F4): if the user already reacted with this emoji,
   * toggle (remove) instead of double-adding. The picker always sends
   * add=TRUE, so without this guard the same emoji can be added twice. */
  if (reactions) {
    GhReactionSummary *summary = gh_reaction_store_lookup(reactions, target_id);
    if (summary && gh_reaction_summary_own_reaction_id(summary, emoji)) {
      /* Recurse with add=FALSE to trigger the removal path. */
      on_react(conversation, target, emoji, FALSE, NULL, user_data);
      return;
    }
  }

  /* Add a reaction. */
  switch (gh_conversation_get_backend(conversation)) {
  case GH_CONVERSATION_BACKEND_NIP17: {
    const gchar *const *recipients = gh_conversation_get_peers(conversation);
    GObject *outbox_obj2 = gh_account_store_get_outbox(self->account_store);
    GhOutbox *outbox = outbox_obj2 ? GH_OUTBOX(outbox_obj2) : NULL;
    if (outbox && recipients) {
      g_autofree gchar *rumor_id =
        gh_outbox_send_reaction_room_with_tags(outbox, recipients, emoji, target_id,
                                     target_kind_str, emoji_tags, NULL);
      if (rumor_id && reactions) {
        const gchar *account = gh_conversation_store_get_account(self->conversations);
        g_autoptr(GhReaction) reaction =
          gh_reaction_new(target_id, rumor_id, account, emoji,
                          g_get_real_time() / G_USEC_PER_SEC, room_id);
        if (reaction)
          gh_reaction_store_admit(reactions, reaction, NULL);
      }
    }
    break;
  }
  case GH_CONVERSATION_BACKEND_NIP29: {
    GObject *service_obj = gh_app_outbox_get_nip29_service(self->outbox);
    if (GH_IS_NIP29_SERVICE(service_obj)) {
      GhNip29Room *room = gh_nip29_service_lookup_room(GH_NIP29_SERVICE(service_obj), room_id);
      if (room)
        gh_nip29_service_send_reaction_with_tags(GH_NIP29_SERVICE(service_obj), room,
                                       target_id, target_pubkey, target_kind_str,
                                       emoji, reactions, emoji_tags, NULL);
    }
    break;
  }
  case GH_CONVERSATION_BACKEND_MLS: {
#if GROUNDHOG_HAVE_MLS_UI
    GObject *service_obj = gh_app_outbox_get_mls_service(self->outbox);
    if (GH_IS_MLS_SERVICE(service_obj)) {
      GhMlsGroup *group = gh_mls_service_lookup(GH_MLS_SERVICE(service_obj), room_id);
      if (group)
        gh_mls_service_send_reaction_with_tags(GH_MLS_SERVICE(service_obj), group,
                                     target_id, target_pubkey, target_kind_str,
                                     emoji, emoji_tags, NULL);
    }
#endif
    break;
  }
  default:
    break;
  }
}
#endif

#if GROUNDHOG_HAVE_ATTACHMENTS
/* Encrypted attachments (charter §6, G22): one GhAttachments following the
 * open store (saved, in memory or damaged), whose downloads and uploads are
 * cancelled when the store goes, over its own GhNetHttp in the network mode.
 * The account signs an upload only for a server it consented to. Nothing
 * is fetched or uploaded but on the user's action. */
static void
attachments_sign_async(gpointer data, const gchar *unsigned_event_json,
                       GCancellable *cancellable, GAsyncReadyCallback callback,
                       gpointer callback_data)
{
  gh_account_controller_sign_with_cancellable_async(GH_ACCOUNT_CONTROLLER(data),
                                                    unsigned_event_json, cancellable, callback,
                                                    callback_data);
}

#if GROUNDHOG_HAVE_MLS_FILES
static GhMlsService *mls_ui_service(gpointer data);
#endif

static void picture_consent_sync(GhStore *store);

static void
attachments_sync(GhAppServices *self)
{
  GhAccountStoreState state = gh_account_store_get_state(self->account_store);
  GhStore *store = state == GH_ACCOUNT_STORE_OPEN || state == GH_ACCOUNT_STORE_EPHEMERAL ||
                       state == GH_ACCOUNT_STORE_CORRUPT
                     ? gh_account_store_get_store(self->account_store)
                     : NULL;
  picture_consent_sync(store);
  if (store == gh_attachments_get_store(self->attachments))
    return;
  gh_attachments_set_store(self->attachments, store);
  if (self->preferences_dialog)
    gh_preferences_dialog_refresh_attachments(self->preferences_dialog);
}

/* Right after a close, before any other store can open (the downloads
 * borrowed it). */
/* Profile-picture consent lives in the open store's contacts table (W32,
 * schema v9); the cache in each window reads and writes it through this. */
#if GROUNDHOG_HAVE_CONVERSATION_INFO
static GStrv
picture_consent_list(gpointer data, GError **error)
{ return gh_store_contacts_list_picture_allowed(data, error); }
static gboolean
picture_consent_set(gpointer data, const gchar *pubkey, gint64 allowed_at, GError **error)
{ return gh_store_contacts_set_picture_allowed(data, pubkey, allowed_at, error); }
static gboolean
picture_consent_clear(gpointer data, GError **error)
{ return gh_store_contacts_clear_picture_allowed(data, error); }
static const GhPictureConsentBackend picture_consent_backend = {
  picture_consent_list, picture_consent_set, picture_consent_clear
};
#endif

static void
picture_consent_sync(GhStore *store)
{
  for (GList *w = gtk_application_get_windows(GTK_APPLICATION(g_application_get_default()));
       w; w = w->next) {
    if (!GH_IS_WINDOW(w->data)) continue;
#if GROUNDHOG_HAVE_CONVERSATION_INFO
    gh_conversation_list_set_picture_consent(GH_WINDOW(w->data),
                                             store ? &picture_consent_backend : NULL, store);
#else
    (void)store;
    gh_conversation_list_set_picture_consent(GH_WINDOW(w->data), NULL, NULL);
#endif
  }
}

static void
attachments_store_closed(GhAppServices *self)
{
  gh_attachments_set_store(self->attachments, NULL);
  picture_consent_sync(NULL);
}

static gboolean
attachments_init(GhAppServices *self, GError **error)
{
  (void)error;
  self->attachments_http = gh_net_http_new(self->settings);
  GhAttachmentsConfig config = {
    .settings = self->settings,
    .http = self->attachments_http,
    .sign_async = attachments_sign_async,
    .sign_finish = gh_account_controller_sign_finish,
    .sign_data = self->accounts,
#if GROUNDHOG_HAVE_SOCIAL_LISTS
    .server_source = G_OBJECT(self->social_lists),
    .dup_account_servers = account_attachment_servers,
    .save_account_servers = save_attachment_servers,
#endif
  };
  self->attachments = gh_attachments_new(&config);
#if GROUNDHOG_HAVE_MLS_FILES
  /* The same client, store and consents; the store's own MLS service. */
  self->mls_files = gh_mls_attachments_new(self->attachments);
  gh_mls_attachments_set_service_func(self->mls_files, mls_ui_service, self);
#endif
  g_signal_connect_swapped(self->account_store, "changed", G_CALLBACK(attachments_sync), self);
  g_signal_connect_swapped(self->account_store, "store-closed",
                           G_CALLBACK(attachments_store_closed), self);
  attachments_sync(self);
  return TRUE;
}

static void
attachments_teardown(GhAppServices *self)
{
  g_signal_handlers_disconnect_by_func(self->account_store, attachments_sync, self);
  g_signal_handlers_disconnect_by_func(self->account_store, attachments_store_closed, self);
  gh_attachments_set_store(self->attachments, NULL);
#if GROUNDHOG_HAVE_MLS_FILES
  dispose_object(&self->mls_files);
#endif
  dispose_object(&self->attachments);
  dispose_object(&self->attachments_http);
}

/* Preferences › Attachments: the cache and the consents of the open store. */
static gboolean
preferences_cache_size(gpointer data, gint64 *out_bytes, GError **error)
{
  return gh_attachments_get_cache_size(GH_ATTACHMENTS(data), out_bytes, error);
}

static gboolean
preferences_clear_cache(gpointer data, GError **error)
{
  return gh_attachments_clear_cache(GH_ATTACHMENTS(data), error);
}

static gboolean
preferences_get_consent(gpointer data, const gchar *server)
{
  return gh_attachments_get_consent(GH_ATTACHMENTS(data), server);
}

static gboolean
preferences_revoke_consent(gpointer data, const gchar *server, GError **error)
{
  return gh_attachments_set_consent(GH_ATTACHMENTS(data), server, FALSE, error);
}
#endif

#if GROUNDHOG_HAVE_NOTIFIER
/* Private notifications (charter §5, G16): mutes and blocks are read from
 * the account's encrypted store; with none open nothing is notified anyway
 * (the model is empty), and an unreadable state is never notified. */
static gboolean
notifier_room_state(gpointer data, const gchar *room_id, GhNotifierRoomState *state)
{
  GhStoreConversations *store = gh_account_store_get_conversations(GH_ACCOUNT_STORE(data));
  GhStoreNotifyState stored = { 0 };
  if (store && !gh_store_conversations_get_notify_state(store, room_id, &stored, NULL))
    return FALSE;
  state->muted_until = stored.muted_until;
  state->blocked = stored.blocked;
  return TRUE;
}

/* NO-11: a locked store gets one hidden notice while no window shows it. */
static void
sync_notifier_locked(GhAppServices *self)
{
  gh_notifier_set_store_locked(self->notifier, gh_account_store_get_state(self->account_store) ==
                                                 GH_ACCOUNT_STORE_LOCKED);
#if GROUNDHOG_HAVE_MLS_UI
  GObject *service = gh_app_outbox_get_mls_service(self->outbox);
  if (GH_IS_MLS_SERVICE(service))
    gh_mls_ui_bind_notifications(GH_MLS_SERVICE(service), self->notifier);
#endif
}

#if GH_APP_CALL_UI
/* GNOME's Do Not Disturb: org.gnome.desktop.notifications show-banners off.
 * Unknown elsewhere (another desktop, a sandbox without host settings): the
 * ringer then rings. */
static gboolean
notifier_do_not_disturb(gpointer data)
{
  (void)data;
  GSettingsSchemaSource *source = g_settings_schema_source_get_default();
  g_autoptr(GSettingsSchema) schema = source
    ? g_settings_schema_source_lookup(source, "org.gnome.desktop.notifications", TRUE) : NULL;
  if (!schema || !g_settings_schema_has_key(schema, "show-banners"))
    return FALSE;
  g_autoptr(GSettings) desktop = g_settings_new_full(schema, NULL, NULL);
  return !g_settings_get_boolean(desktop, "show-banners");
}
#endif

static gboolean
notifier_init(GhAppServices *self, GError **error)
{
  (void)error;
  GhNotifierConfig config = {
    .coordinate_delivery = TRUE,
    .settings = self->settings,
    .conversations = self->conversations,
    .room_state = notifier_room_state,
    .room_state_data = self->account_store,
    .last_seen = gh_account_store_notifier_last_seen,
    .last_seen_data = self->account_store,
  };
#if GH_APP_CALL_UI
  config.do_not_disturb = notifier_do_not_disturb;
  config.do_not_disturb_data = self;
#endif
  self->notifier = gh_notifier_new(G_APPLICATION(self->app), &config);
#if GH_APP_CALL_UI
  if (self->calls) {
    gh_notifier_set_call_service(self->notifier, G_OBJECT(self->calls));
    g_signal_connect_swapped(self->notifier, "ringer", G_CALLBACK(gh_call_runtime_set_ringing),
                             self->call_runtime);
  }
#endif
  g_signal_connect_swapped(self->account_store, "changed", G_CALLBACK(sync_notifier_locked),
                           self);
  sync_notifier_locked(self);
  return TRUE;
}

/* Withdraws what it shows and removes app.open-conversation. */
static void
notifier_teardown(GhAppServices *self)
{
  g_signal_handlers_disconnect_by_func(self->account_store, sync_notifier_locked, self);
  dispose_object(&self->notifier);
}
#endif

#if GROUNDHOG_HAVE_CONVERSATION_INFO
/* ---- Conversation Info (G19) ---------------------------------------------------
 * The dialog acts on the active account's open store; names come from the
 * contact directory's cache (display only, nothing is fetched). */

static void
conversation_info_profile(const gchar *pubkey, GhConversationInfoProfile *profile,
                          gpointer data)
{
  GhAppServices *self = data;
  GhContactDirectory *directory = gh_app_outbox_get_directory(self->outbox);
  if (!directory)
    return;
  profile->name = gh_contact_directory_get_display_name(directory, pubkey);
  profile->nip05 = gh_contact_directory_get_nip05(directory, pubkey);
  /* The consented picture, if the window's cache has it (W32). */
  GtkWindow *window = gtk_application_get_active_window(self->app);
  if (GH_IS_WINDOW(window)) {
    GdkTexture *picture = gh_conversation_list_get_picture(GH_WINDOW(window), pubkey);
    profile->picture = picture ? GDK_PAINTABLE(picture) : NULL;
  }
}

static gboolean
conversation_info_services(GhConversationInfoServices *services, gpointer data)
{
  GhAppServices *self = data;
  GhStoreConversations *conversations = gh_account_store_get_conversations(self->account_store);
  GhStore *store = gh_account_store_get_store(self->account_store);
  services->model = self->conversations;
  services->conversations = store ? conversations : NULL;
  services->store = conversations ? store : NULL;
  services->expiry = self->expiry;
  services->notifier = self->notifier;
  services->profile = conversation_info_profile;
  services->profile_data = self;
#if GROUNDHOG_HAVE_BADGES
  services->badges = self->badges ? &self->badges_backend : NULL;
#endif
  return TRUE;
}
#endif

#if GROUNDHOG_HAVE_BACKGROUND
/* Background delivery (charter §5.3, G15): holds the application while
 * run-in-background is on, so the services above outlive the window, and
 * keeps autostart in line with the user's choice. Last in the table, so its
 * hold is released and its portal requests cancelled before anything it
 * watches stops. Onboarding and Preferences reach it with
 * gh_background_get_for_application(). */
static gboolean
background_init(GhAppServices *self, GError **error)
{
  (void)error;
#if GROUNDHOG_HAVE_ONBOARDING
  /* Do not start holding a first-run process in the background before
   * Privacy gets a chance to ask. Preserve earlier explicit choices. */
  g_autofree gchar *account = g_settings_get_string(self->settings, "current-npub");
  g_autoptr(GVariant) choice = g_settings_get_user_value(self->settings, "run-in-background");
  if (!*account && !choice)
    g_settings_set_boolean(self->settings, "run-in-background", FALSE);
#endif
  GhBackgroundConfig config = {
    .settings = self->settings,
#if GROUNDHOG_HAVE_ACCOUNT_STORE
    .account_store = G_OBJECT(self->account_store),
#endif
  };
  self->background = gh_background_new(G_APPLICATION(self->app), &config);
  return TRUE;
}

static void
background_teardown(GhAppServices *self)
{
  dispose_object(&self->background);
}
#endif

#if GROUNDHOG_HAVE_ACCOUNTS
/* app.preferences (Ctrl+, and the primary menu; charter §7.11, G17): the
 * dialog binds the settings itself; the active account and, with the
 * encrypted store, its forget (§3.8, ST-8) come from here. */
#if GROUNDHOG_HAVE_ACCOUNT_STORE
static void
preferences_forget_async(GObject *target, const gchar *npub, GCancellable *cancellable,
                         GAsyncReadyCallback callback, gpointer user_data)
{
  /* An npub that does not decode fails as "Not an account public key". */
  g_autofree gchar *hex = gh_identity_pubkey_hex(npub);
  gh_account_store_forget_async(GH_ACCOUNT_STORE(target), hex, cancellable, callback,
                                user_data);
}

static GhPreferencesForgetResult
preferences_forget_finish(GObject *target, GAsyncResult *result, GError **error)
{
  g_autoptr(GError) local = NULL;
  if (gh_account_store_forget_finish(GH_ACCOUNT_STORE(target), result, &local))
    return GH_PREFERENCES_FORGET_DELETED;
  gboolean key_kept = g_error_matches(local, GH_ACCOUNT_STORE_SHRED_ERROR,
                                      GH_ACCOUNT_STORE_SHRED_ERROR_KEY_KEPT);
  g_propagate_error(error, g_steal_pointer(&local));
  return key_kept ? GH_PREFERENCES_FORGET_KEY_KEPT : GH_PREFERENCES_FORGET_FAILED;
}
#endif

#if GROUNDHOG_HAVE_CONVERSATION_INFO
/* Privacy › Blocked Conversations (nostrc-qp24.72): the open store's blocks,
 * data being the GhAccountStore. */
static GhStoreConversations *
blocked_store(gpointer data, const gchar **account, GError **error)
{
  GhStore *store = gh_account_store_get_store(GH_ACCOUNT_STORE(data));
  GhStoreConversations *conversations = gh_account_store_get_conversations(GH_ACCOUNT_STORE(data));
  if (!store || !conversations) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
                        _("Blocks are kept in the account's encrypted message storage, which "
                          "is not open."));
    return NULL;
  }
  if (account)
    *account = gh_store_get_account_pubkey(store);
  return conversations;
}

static GPtrArray *
preferences_blocked_list(gpointer data, GError **error)
{
  const gchar *account = NULL;
  GhStoreConversations *conversations = blocked_store(data, &account, error);
  return conversations ? gh_blocked_conversations_list(conversations, account, error) : NULL;
}

static gboolean
preferences_unblock(gpointer data, const gchar *room_id, GError **error)
{
  GhStoreConversations *conversations = blocked_store(data, NULL, error);
  return conversations && gh_blocked_conversations_unblock(conversations, room_id, error);
}
#endif

static void
sync_preferences_account(GhAccountController *accounts, gpointer dialog)
{
  GhAppServices *self = g_object_get_data(G_OBJECT(dialog), "gh-app-services");
  const gchar *npub = gh_account_controller_get_active_npub(accounts);
#if GROUNDHOG_HAVE_INBOX
  g_autofree gchar *pubkey = npub ? gh_identity_pubkey_hex(npub) : NULL;
#endif
  GPtrArray *identities = gh_account_controller_get_identities(accounts);
  const gchar *label = NULL;
  for (guint i = 0; npub && identities && i < identities->len; i++) {
    GhIdentityInfo *info = g_ptr_array_index(identities, i);
    if (g_strcmp0(info->npub, npub) == 0 &&
        info->backend == gh_account_controller_get_active_backend(accounts))
      label = info->label;
  }
#if GROUNDHOG_HAVE_INBOX && GROUNDHOG_HAVE_OUTBOX
  const gchar *name = pubkey ? gh_display_name_lookup(pubkey) : NULL;
  if (name && *name)
    label = name;
#endif
  gh_preferences_dialog_set_account(GH_PREFERENCES_DIALOG(dialog), npub, label);

  /* signer-method is migration/rollback state, not the account’s request. */
  g_autofree gchar *requested_npub = g_settings_get_string(self->settings, "current-npub");
  g_autofree gchar *requested_backend = g_settings_get_string(self->settings, "current-backend");
  const gchar *selected = !*requested_npub ? NULL :
    g_str_equal(requested_backend, "nip46") ? _("Remote Signer (NIP-46)") : _("Grotto");
  const gchar *resolved = _("Unavailable");
  if (npub && gh_account_controller_get_active_backend(accounts) == GH_SIGNER_BACKEND_NIP46) {
    switch (gh_account_controller_get_remote_state(accounts)) {
    case GH_REMOTE_SIGNER_READY:
      if (gh_account_controller_can_call_signer(accounts))
        resolved = _("Remote Signer (NIP-46)");
      break;
    case GH_REMOTE_SIGNER_CONNECTING:
    case GH_REMOTE_SIGNER_LOADING_CREDENTIAL: resolved = _("Connecting to remote signer…"); break;
    case GH_REMOTE_SIGNER_OFFLINE: resolved = _("Remote signer is offline"); break;
    case GH_REMOTE_SIGNER_LOCKED: resolved = _("Remote signer is locked"); break;
    default: break;
    }
  } else if (npub) {
    switch (gh_account_controller_get_signer_availability(accounts)) {
    case GH_SIGNER_AVAILABILITY_RUNNING: resolved = _("Grotto"); break;
    case GH_SIGNER_AVAILABILITY_ACTIVATABLE: resolved = _("Grotto starts when needed"); break;
    case GH_SIGNER_AVAILABILITY_UNKNOWN: resolved = _("Checking for Grotto…"); break;
    default: break;
    }
  }
  gh_preferences_dialog_set_signer(GH_PREFERENCES_DIALOG(dialog), selected, resolved);
#if GROUNDHOG_HAVE_INBOX
  /* The account's own picture is eligible by the cache's policy (the
   * switcher feeds it the identities), never by a consent written here. */
  GtkWindow *window = self ? gtk_application_get_active_window(self->app) : NULL;
  GdkTexture *picture = pubkey && GH_IS_WINDOW(window)
    ? gh_conversation_list_get_picture(GH_WINDOW(window), pubkey) : NULL;
  gh_preferences_dialog_set_account_picture(GH_PREFERENCES_DIALOG(dialog),
                                            picture ? GDK_PAINTABLE(picture) : NULL);
#endif
}

#if GROUNDHOG_HAVE_INBOX && GROUNDHOG_HAVE_OUTBOX
static void
on_preferences_profile_changed(GhContactDirectory *directory, const gchar *pubkey,
                               gpointer dialog)
{
  (void)directory;
  g_autofree gchar *own = gh_identity_pubkey_hex(
    gh_account_controller_get_active_npub(g_object_get_data(G_OBJECT(dialog), "gh-accounts")));
  if (g_strcmp0(pubkey, own) == 0)
    sync_preferences_account(g_object_get_data(G_OBJECT(dialog), "gh-accounts"), dialog);
}

static void
on_preferences_picture_changed(GhPictureCache *cache, const gchar *pubkey,
                               gpointer dialog)
{
  (void)cache;
  on_preferences_profile_changed(NULL, pubkey, dialog);
}
#endif

#if GROUNDHOG_HAVE_GROUP_UI && GROUNDHOG_HAVE_MLS_UI
static GhMlsService *mls_ui_service(gpointer data);

/* Network › Encrypted Groups (nostrc-f8a5): the open store's KeyPackage
 * state, live while the dialog is shown. */
static GhPreferencesKeyPackage
preferences_key_package(GhMlsService *service, GhAccountRelays *relays)
{
  GhPreferencesKeyPackage state = GH_PREFERENCES_KEY_PACKAGE_UNKNOWN;
  switch (service ? gh_mls_service_get_key_package_state(service) : GH_MLS_KEY_PACKAGE_NONE) {
  case GH_MLS_KEY_PACKAGE_NO_RELAYS:
    /* A list without a relay the account publishes to is not "no list"
     * (re-review R3): the fix is adding relays to it. */
    state = relays && gh_account_relays_has_relay_list(relays)
              ? GH_PREFERENCES_KEY_PACKAGE_NO_WRITE_RELAYS
              : GH_PREFERENCES_KEY_PACKAGE_NO_RELAYS;
    break;
  case GH_MLS_KEY_PACKAGE_PUBLISHING: state = GH_PREFERENCES_KEY_PACKAGE_PUBLISHING; break;
  case GH_MLS_KEY_PACKAGE_PUBLISHED:
    state = gh_mls_service_get_key_package_held(service) ? GH_PREFERENCES_KEY_PACKAGE_HELD
                                                         : GH_PREFERENCES_KEY_PACKAGE_PUBLISHED;
    break;
  case GH_MLS_KEY_PACKAGE_FAILED: state = GH_PREFERENCES_KEY_PACKAGE_FAILED; break;
  case GH_MLS_KEY_PACKAGE_NONE:
    /* When the key package is NONE, the identity state says why: waiting
     * for the account proof, declined or failed (nostrc-q74l). */
    if (service) {
      state = GH_PREFERENCES_KEY_PACKAGE_NONE;
      switch (gh_mls_service_get_identity_state(service)) {
      case GH_MLS_IDENTITY_WAITING:
        state = GH_PREFERENCES_KEY_PACKAGE_IDENTITY_WAITING;
        break;
      case GH_MLS_IDENTITY_DECLINED:
        state = GH_PREFERENCES_KEY_PACKAGE_IDENTITY_DECLINED;
        break;
      case GH_MLS_IDENTITY_EXPIRED:
        state = GH_PREFERENCES_KEY_PACKAGE_IDENTITY_EXPIRED;
        break;
      case GH_MLS_IDENTITY_FAILED:
        state = GH_PREFERENCES_KEY_PACKAGE_IDENTITY_FAILED;
        break;
      default: break;
      }
    }
    break;
  default: break;
  }
  return state;
}

/* Live while the dialog exists: the service's state and hold, and whether
 * the account has a relay list (handlers go with the dialog). */
static void
sync_preferences_key_package(GObject *source, GParamSpec *pspec, gpointer dialog)
{
  (void)source;
  (void)pspec;
  GhAppServices *self = g_object_get_data(G_OBJECT(dialog), "gh-app-services");
  if (!self)
    return;
  gh_preferences_dialog_set_key_package_state(GH_PREFERENCES_DIALOG(dialog),
                                              preferences_key_package(mls_ui_service(self),
                                                                      self->relays));
}

static void
sync_preferences_relays(GhAccountRelays *relays, gpointer dialog)
{
  sync_preferences_key_package(G_OBJECT(relays), NULL, dialog);
  /* nostrc-mi1z: update the "Where people reach you" section. */
  if (relays)
    gh_preferences_dialog_set_published_relays(
      GH_PREFERENCES_DIALOG(dialog),
      gh_account_relays_get_inbox_relays(relays),
      gh_account_relays_get_write_relays(relays),
      gh_account_relays_get_read_relays(relays));
}

/* nostrc-q74l: the preferences dialog asked to retry the account-proof
 * enrollment. */
static void
on_retry_identity(GhMlsService *mls)
{
  g_autoptr(GError) error = NULL;
  if (!gh_mls_service_retry_identity(mls, &error))
    g_info("retry-identity: %s", error->message);
}

/* nostrc-mi1z: "Change Relays…" from Preferences opens the onboarding
 * relay step after closing the dialog. */
static void
on_change_relays(GhAppServices *self, GhPreferencesDialog *dialog)
{
  GtkWindow *window = gtk_application_get_active_window(self->app);
  if (window)
    gtk_widget_activate_action(GTK_WIDGET(window), "win.setup-inbox", NULL);
  adw_dialog_close(ADW_DIALOG(dialog));
}

/* nostrc-mi1z phase 2: inline add/remove relay in Preferences.
 * Builds the modified event, then runs a GhRelayListSetup in EDIT mode. */
static void
on_relay_edit_changed(GhRelayListSetup *setup, gpointer dialog)
{
  GhRelayListSetupState state = gh_relay_list_setup_get_state(setup);
  switch (state) {
  case GH_RELAY_LIST_SETUP_DONE: {
    guint n = gh_relay_list_setup_get_n_accepted(setup);
    gchar *msg = g_strdup_printf(ngettext("Published to %u relay",
                                          "Published to %u relays", n), n);
    adw_preferences_dialog_add_toast(ADW_PREFERENCES_DIALOG(dialog),
                                     adw_toast_new(msg));
    g_free(msg);
    break;
  }
  case GH_RELAY_LIST_SETUP_SKIPPED:
    adw_preferences_dialog_add_toast(ADW_PREFERENCES_DIALOG(dialog),
      adw_toast_new(_("Another app published a newer relay list — not overwritten")));
    break;
  case GH_RELAY_LIST_SETUP_FAILED: {
    const GError *error = gh_relay_list_setup_get_error(setup);
    adw_preferences_dialog_add_toast(ADW_PREFERENCES_DIALOG(dialog),
      adw_toast_new(error ? error->message : _("Publishing failed")));
    break;
  }
  default:
    break;
  }
}

/* Build a modified 10050 event: current relays ± url. */
static gchar *
build_modified_inbox(GhAccountRelays *relays, GhAccountController *accounts,
                     const gchar *url, gboolean add, gint64 created_at)
{
  const gchar *const *current = gh_account_relays_get_inbox_relays(relays);
  g_autoptr(GPtrArray) urls = g_ptr_array_new();
  for (guint i = 0; current && current[i]; i++) {
    if (!add && g_str_equal(current[i], url))
      continue;
    g_ptr_array_add(urls, (gchar *)current[i]);
  }
  if (add)
    g_ptr_array_add(urls, (gchar *)url);
  g_ptr_array_add(urls, NULL);
  g_autofree gchar *pubkey = gh_identity_pubkey_hex(
    gh_account_controller_get_active_npub(accounts));
  return pubkey ? gh_inbox_setup_build_unsigned(pubkey,
    (const gchar *const *)urls->pdata, created_at) : NULL;
}

/* Publish to the updated list and the discovery relays where it is found.
 * A relay removed from a publishing role is not added as a target for that role. */
static GStrv
relay_edit_targets(GhAppServices *self, gint kind, const gchar *url, gboolean read_role,
                   gboolean add)
{
  g_autoptr(GPtrArray) targets = g_ptr_array_new_with_free_func(g_free);
  if (self->relays) {
    const gchar *const *write = gh_account_relays_get_write_relays(self->relays);
    for (guint i = 0; write && write[i]; i++)
      if (add || read_role || kind != 10002 || !g_str_equal(write[i], url))
        g_ptr_array_add(targets, g_strdup(write[i]));
    const gchar *const *inbox = gh_account_relays_get_inbox_relays(self->relays);
    for (guint i = 0; inbox && inbox[i]; i++) {
      if (!add && kind == 10050 && g_str_equal(inbox[i], url))
        continue;
      gboolean dup = FALSE;
      for (guint j = 0; !dup && j < targets->len; j++)
        dup = g_str_equal(g_ptr_array_index(targets, j), inbox[i]);
      if (!dup)
        g_ptr_array_add(targets, g_strdup(inbox[i]));
    }
  }
  if (add && !read_role) {
    gboolean dup = FALSE;
    for (guint j = 0; !dup && j < targets->len; j++)
      dup = g_str_equal(g_ptr_array_index(targets, j), url);
    if (!dup)
      g_ptr_array_add(targets, g_strdup(url));
  }
  if (self->settings) {
    g_auto(GStrv) discovery = g_settings_get_strv(self->settings, "discovery-relays");
    for (guint i = 0; discovery[i]; i++) {
      gboolean dup = FALSE;
      for (guint j = 0; !dup && j < targets->len; j++)
        dup = g_str_equal(g_ptr_array_index(targets, j), discovery[i]);
      if (!dup)
        g_ptr_array_add(targets, g_strdup(discovery[i]));
    }
  }
  g_ptr_array_add(targets, NULL);
  return (GStrv)g_ptr_array_free(g_steal_pointer(&targets), FALSE);
}

/* The base event's id and created_at from the raw JSON (GhAccountRelays). */
static void
base_event_info(const gchar *json, gchar **out_id, gint64 *out_created_at)
{
  *out_id = NULL;
  *out_created_at = 0;
  if (!json)
    return;
  NostrEvent *event = nostr_event_new();
  if (event && nostr_event_deserialize_compact(event, json, NULL) == 1) {
    char *id = nostr_event_get_id(event);
    *out_id = id ? g_strdup(id) : NULL;
    free(id);
    *out_created_at = nostr_event_get_created_at(event);
  }
  if (event)
    nostr_event_free(event);
}

static void
on_edit_relay(GhPreferencesDialog *dialog, gint kind, const gchar *url, gboolean read_role,
              gboolean add,
              GhAppServices *self)
{
  if (!self->relays || !self->accounts)
    return;
  g_autofree gchar *base_id = NULL;
  gint64 base_created_at = 0;
  if (kind == 10050) {
    const gchar *inbox_id = gh_account_relays_get_inbox_event_id(self->relays);
    base_id = inbox_id ? g_strdup(inbox_id) : NULL;
    base_created_at = gh_account_relays_get_inbox_created_at(self->relays);
  } else if (kind == 10002) {
    base_event_info(gh_account_relays_get_relay_list_json(self->relays),
                    &base_id, &base_created_at);
  } else
    return;
  gint64 created_at = MAX(g_get_real_time() / G_USEC_PER_SEC, base_created_at + 1);
  g_autofree gchar *pubkey = gh_identity_pubkey_hex(
    gh_account_controller_get_active_npub(self->accounts));
  g_autofree gchar *unsigned_json = kind == 10050
    ? build_modified_inbox(self->relays, self->accounts, url, add, created_at)
    : pubkey ? gh_inbox_setup_build_relay_list_edit_unsigned(
        gh_account_relays_get_relay_list_json(self->relays), pubkey, url, read_role, add,
        created_at) : NULL;
  if (!unsigned_json) {
    adw_preferences_dialog_add_toast(ADW_PREFERENCES_DIALOG(dialog),
      adw_toast_new(_("Could not build the relay list")));
    return;
  }
  g_auto(GStrv) targets = relay_edit_targets(self, kind, url, read_role, add);
  GhInboxSetupConfig config = {
    .accounts = self->accounts,
    .account_relays = self->relays,
    .settings = self->settings,
    .offer_relay_list = TRUE,
  };
  g_autoptr(GhRelayListSetup) setup = gh_relay_list_setup_new(&config);
  g_signal_connect_object(setup, "changed", G_CALLBACK(on_relay_edit_changed), dialog, 0);
  g_autoptr(GError) error = NULL;
  if (!gh_relay_list_setup_start_edit(setup, unsigned_json, base_id, base_created_at,
                                       kind, (const gchar *const *)targets, &error)) {
    adw_preferences_dialog_add_toast(ADW_PREFERENCES_DIALOG(dialog),
      adw_toast_new(error->message));
    return;
  }
  /* Keep it alive until it settles: the ref passes to the dialog's qdata,
   * cleared when the dialog closes or the setup reaches a terminal state. */
  g_object_set_data_full(G_OBJECT(dialog), "relay-edit-setup",
                         g_object_ref(setup), g_object_unref);
}

static void
on_add_relay(GhPreferencesDialog *dialog, gint kind, const gchar *url, gboolean read_role,
             GhAppServices *self)
{
  on_edit_relay(dialog, kind, url, read_role, TRUE, self);
}

static void
on_remove_relay(GhPreferencesDialog *dialog, gint kind, const gchar *url, gboolean read_role,
                GhAppServices *self)
{
  on_edit_relay(dialog, kind, url, read_role, FALSE, self);
}

static void
key_package_sync_attach(GhAppServices *self, GhPreferencesDialog *dialog)
{
  g_object_set_data(G_OBJECT(dialog), "gh-app-services", self);
  sync_preferences_key_package(NULL, NULL, dialog);
  GhMlsService *mls = mls_ui_service(self);
  /* "retry-identity" (nostrc-q74l): retry the account-proof enrollment. */
  if (mls)
    g_signal_connect_object(dialog, "retry-identity",
                            G_CALLBACK(on_retry_identity), mls, G_CONNECT_SWAPPED);
  if (mls) {
    g_signal_connect_object(mls, "notify::key-package-state",
                            G_CALLBACK(sync_preferences_key_package), dialog, 0);
    g_signal_connect_object(mls, "notify::key-package-held",
                            G_CALLBACK(sync_preferences_key_package), dialog, 0);
    /* The identity state (account proof) affects the key package section
     * when the key package is NONE (nostrc-q74l). */
    g_signal_connect_object(mls, "notify::identity-state",
                            G_CALLBACK(sync_preferences_key_package), dialog, 0);
  }
  if (self->relays) {
    g_signal_connect_object(self->relays, "changed", G_CALLBACK(sync_preferences_relays), dialog,
                            0);
    /* nostrc-mi1z: initial sync. */
    sync_preferences_relays(self->relays, dialog);
  }
  /* nostrc-mi1z: "Change Relays…" closes the dialog and opens the relay
   * setup step, the same as the key-package [Set Up] button. */
  g_signal_connect_swapped(dialog, "change-relays",
                           G_CALLBACK(on_change_relays), self);
  /* nostrc-mi1z phase 2: inline add/remove relays in Preferences. */
  g_signal_connect(dialog, "add-relay", G_CALLBACK(on_add_relay), self);
  g_signal_connect(dialog, "remove-relay", G_CALLBACK(on_remove_relay), self);
}
#endif

#if GROUNDHOG_HAVE_NEW_MESSAGE && GROUNDHOG_HAVE_MLS_UI
static void app_create_marmot_dm(const gchar *pubkey, GCancellable *cancellable,
                                 GAsyncReadyCallback callback, gpointer user_data,
                                 gpointer config_data);

typedef struct {
  GtkApplication *app;
  GhAccountController *accounts;
  GCancellable *cancellable;
  GWeakRef window;
  GWeakRef page;
  gchar *account;
  gchar *npub;
  gulong changed_id;
} AgentChatStart;

static void
agent_chat_account_changed(GhAccountController *accounts, AgentChatStart *ctx)
{
  if (g_strcmp0(ctx->npub, gh_account_controller_get_active_npub(accounts)) != 0)
    g_cancellable_cancel(ctx->cancellable);
}

static void
agent_chat_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  AgentChatStart *ctx = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GhConversation) conversation = g_task_propagate_pointer(G_TASK(result), &error);
  GhAppServices *owner = g_object_get_data(G_OBJECT(ctx->app), "gh-agent-chat-owner");
  gboolean current = owner && owner->agent_chat_cancel == ctx->cancellable;
  g_autoptr(GtkWindow) window = g_weak_ref_get(&ctx->window);
  g_autoptr(AdwPreferencesPage) page = g_weak_ref_get(&ctx->page);
  if (current)
    g_clear_object(&owner->agent_chat_cancel);
  if (page)
    gh_agents_page_set_start_busy(page, FALSE);
  if (current && window && GH_IS_WINDOW(window) &&
      !g_cancellable_is_cancelled(ctx->cancellable) &&
      g_strcmp0(ctx->account, gh_conversation_store_get_account(owner->conversations)) == 0) {
    if (conversation) {
      gh_window_open_item(GH_WINDOW(window), conversation);
      if (page && owner->preferences_dialog &&
          gtk_widget_is_ancestor(GTK_WIDGET(page),
                                 GTK_WIDGET(owner->preferences_dialog)))
        adw_dialog_close(ADW_DIALOG(owner->preferences_dialog));
    } else {
      AdwDialog *notice = adw_alert_dialog_new(_("Could Not Start Agent Chat"),
        error ? error->message : _("Marmot could not create the chat."));
      adw_alert_dialog_add_response(ADW_ALERT_DIALOG(notice), "close", _("Close"));
      adw_dialog_present(notice, GTK_WIDGET(window));
    }
  }
  g_signal_handler_disconnect(ctx->accounts, ctx->changed_id);
  g_clear_object(&ctx->accounts);
  g_clear_object(&ctx->app);
  g_clear_object(&ctx->cancellable);
  g_weak_ref_clear(&ctx->window);
  g_weak_ref_clear(&ctx->page);
  g_free(ctx->account);
  g_free(ctx->npub);
  g_free(ctx);
}

static void
start_agent_chat(const gchar *raw, GtkWidget *from, gpointer data)
{
  GhAppServices *self = data;
  AdwPreferencesPage *page = ADW_PREFERENCES_PAGE(
    gtk_widget_get_ancestor(from, ADW_TYPE_PREFERENCES_PAGE));
  g_autoptr(GhRecipientInput) input = gh_recipient_input_parse(raw);
  const gchar *account = self->conversations ?
    gh_conversation_store_get_account(self->conversations) : NULL;
  const gchar *problem = NULL;
  if (!account)
    problem = _("Select an account before starting a chat.");
  else if (!input || input->kind != GH_RECIPIENT_INPUT_PUBKEY)
    problem = _("Paste a valid agent npub, nprofile, or nostr: QR text. Never paste a secret key.");
  else if (g_strcmp0(account, input->pubkey) == 0)
    problem = _("Use Note to Self for your own account.");
  else if (self->agent_chat_cancel)
    problem = _("An agent chat is already being created. Wait for it to finish.");
  if (problem) {
    AdwDialog *notice = adw_alert_dialog_new(_("Cannot Start Agent Chat"), problem);
    adw_alert_dialog_add_response(ADW_ALERT_DIALOG(notice), "close", _("Close"));
    adw_dialog_present(notice, from);
    if (page)
      gh_agents_page_set_start_busy(page, FALSE);
    return;
  }
  GtkRoot *root = gtk_widget_get_root(from);
  if (!GH_IS_WINDOW(root)) {
    if (page)
      gh_agents_page_set_start_busy(page, FALSE);
    return;
  }
  AgentChatStart *ctx = g_new0(AgentChatStart, 1);
  ctx->app = g_object_ref(self->app);
  ctx->accounts = g_object_ref(self->accounts);
  ctx->cancellable = g_cancellable_new();
  ctx->account = g_strdup(account);
  ctx->npub = g_strdup(gh_account_controller_get_active_npub(self->accounts));
  g_weak_ref_init(&ctx->window, G_OBJECT(root));
  g_weak_ref_init(&ctx->page, page ? G_OBJECT(page) : NULL);
  ctx->changed_id = g_signal_connect(ctx->accounts, "changed",
                                     G_CALLBACK(agent_chat_account_changed), ctx);
  self->agent_chat_cancel = g_object_ref(ctx->cancellable);
  g_object_set_data(G_OBJECT(self->app), "gh-agent-chat-owner", self);
  app_create_marmot_dm(input->pubkey, ctx->cancellable, agent_chat_done, ctx, self);
}
#endif

#if GROUNDHOG_HAVE_INBOX
static void
sync_preferences_inbox_status(GhDmInbox *inbox, GhPreferencesDialog *dialog)
{
  const gchar *const *urls = gh_dm_inbox_get_relays(inbox);
  g_autoptr(GPtrArray) states = g_ptr_array_new();
  g_autoptr(GArray) signed_in = g_array_new(FALSE, FALSE, sizeof(gboolean));
  for (guint i = 0; urls && urls[i]; i++) {
    const gchar *label;
    switch (gh_dm_inbox_get_relay_state(inbox, urls[i], NULL)) {
    case GH_DM_INBOX_RELAY_CONNECTING: label = _("Connecting"); break;
    case GH_DM_INBOX_RELAY_WAITING_FOR_APPROVAL: label = _("Waiting for signer approval"); break;
    case GH_DM_INBOX_RELAY_BACKFILLING: label = _("Receiving earlier messages"); break;
    case GH_DM_INBOX_RELAY_LIVE: label = _("Connected"); break;
    case GH_DM_INBOX_RELAY_INCOMPLETE: label = _("Some earlier messages are unavailable"); break;
    case GH_DM_INBOX_RELAY_AUTH_REQUIRED: label = _("Sign-in required"); break;
    case GH_DM_INBOX_RELAY_FAILED: label = _("Connection or subscription failed"); break;
    default: label = _("Not connected"); break;
    }
    /* The inbox no longer waits for a relay that refuses for good
     * (nostrc-qp24.10.18): say so, and why. */
    switch (gh_dm_inbox_get_relay_exclusion(inbox, urls[i])) {
    case GH_DM_INBOX_EXCLUSION_AUTH_DECLINED: label = _("Skipped: sign-in declined"); break;
    case GH_DM_INBOX_EXCLUSION_REFUSED: label = _("Skipped: the relay refused access"); break;
    case GH_DM_INBOX_EXCLUSION_SKIPPED: label = _("Skipped: this address can't be used"); break;
    default: break;
    }
    g_ptr_array_add(states, (gpointer)label);
    gboolean authenticated = gh_dm_inbox_relay_is_authenticated(inbox, urls[i]);
    g_array_append_val(signed_in, authenticated);
  }
  gh_preferences_dialog_set_relay_status(dialog, urls, (const gchar *const *)states->pdata,
                                         (const gboolean *)signed_in->data);
}
#endif

#if GROUNDHOG_HAVE_ACCOUNT_STORE
static void
sync_preferences_storage(GhAccountStore *account_store, GhPreferencesDialog *dialog)
{
  GhAccountStoreState state = gh_account_store_get_state(account_store);
  GhStore *store = state == GH_ACCOUNT_STORE_OPEN ?
                   gh_account_store_get_store(account_store) : NULL;
  gh_preferences_dialog_set_message_store(dialog, store ? gh_store_get_path(store) : NULL,
                                           state == GH_ACCOUNT_STORE_EPHEMERAL);
}
#endif

/* page: the page to show (NULL: the dialog's first). */
static void
present_preferences(GhAppServices *self, const gchar *page)
{
  GtkWindow *window = gtk_application_get_active_window(self->app);
  if (!ADW_IS_APPLICATION_WINDOW(window))
    return;
  /* One at a time, even under its own confirmation dialog: a second one
   * could start a second deletion. */
  if (self->preferences_dialog && gtk_widget_get_root(GTK_WIDGET(self->preferences_dialog))) {
    if (page)
      adw_preferences_dialog_set_visible_page_name(
        ADW_PREFERENCES_DIALOG(self->preferences_dialog), page);
    return;
  }
  /* Rows whose feature this build lacks say so (src/app/gh-features.h). */
  GhPreferencesDialog *dialog = gh_preferences_dialog_new(self->settings,
                                                          gh_features_for_preferences());
  g_set_weak_pointer(&self->preferences_dialog, dialog);
  g_object_set_data(G_OBJECT(dialog), "gh-app-services", self);
  g_object_set_data(G_OBJECT(dialog), "gh-accounts", self->accounts);
  gh_preferences_dialog_set_inbox_editor_available(dialog, G_IS_ACTION_GROUP(window) &&
    g_action_group_has_action(G_ACTION_GROUP(window), "setup-inbox"));
#if GROUNDHOG_HAVE_INBOX
  if (self->inbox) {
    sync_preferences_inbox_status(self->inbox, dialog);
    g_signal_connect_object(self->inbox, "changed", G_CALLBACK(sync_preferences_inbox_status),
                            dialog, 0);
  }
#endif
#if GROUNDHOG_HAVE_NEW_MESSAGE && GROUNDHOG_HAVE_MLS_UI
  gh_preferences_dialog_set_agent_start_func(dialog, start_agent_chat, self);
#endif
  sync_preferences_account(self->accounts, dialog);
  g_signal_connect_object(self->accounts, "changed", G_CALLBACK(sync_preferences_account),
                          dialog, 0);
#if GROUNDHOG_HAVE_INBOX && GROUNDHOG_HAVE_OUTBOX
  GhContactDirectory *directory = gh_app_outbox_get_directory(self->outbox);
  if (directory)
    g_signal_connect_object(directory, "profile-changed",
                            G_CALLBACK(on_preferences_profile_changed), dialog, 0);
  GhPictureCache *pictures = gh_conversation_list_get_picture_cache(GH_WINDOW(window));
  if (pictures)
    g_signal_connect_object(pictures, "picture-changed",
                            G_CALLBACK(on_preferences_picture_changed), dialog, 0);
#endif
#if GROUNDHOG_HAVE_TOR
  sync_preferences_tor(self->network, NULL, dialog);
  g_signal_connect_object(self->network, "notify::tor-state", G_CALLBACK(sync_preferences_tor),
                          dialog, 0);
#endif
#if GROUNDHOG_HAVE_ACCOUNT_STORE
#if GROUNDHOG_HAVE_SOCIAL_LISTS
  GhListsBackend social_backend = gh_social_lists_backend(self->social_lists);
  gh_preferences_dialog_set_social_backend(dialog, &social_backend);
#if GROUNDHOG_HAVE_DRAFT_SYNC
  GhDraftsBackend drafts_backend = gh_draft_sync_backend(self->draft_sync);
  gh_preferences_dialog_set_drafts_backend(dialog, &drafts_backend);
#endif
#if GROUNDHOG_HAVE_BADGES
  if (self->badges)
    gh_preferences_dialog_set_badges_backend(dialog, &self->badges_backend);
#endif
#endif
  sync_preferences_storage(self->account_store, dialog);
  g_signal_connect_object(self->account_store, "changed", G_CALLBACK(sync_preferences_storage),
                          dialog, 0);
  gh_preferences_dialog_set_forget_func(dialog, preferences_forget_async,
                                        preferences_forget_finish,
                                        G_OBJECT(self->account_store));
#endif
#if GROUNDHOG_HAVE_CONVERSATION_INFO
  static const GhBlockedBackend blocked = { preferences_blocked_list, preferences_unblock };
  gh_blocked_page_attach(dialog, &blocked, g_object_ref(self->account_store), g_object_unref);
#endif
#if GROUNDHOG_HAVE_ATTACHMENTS
  static const GhPreferencesAttachments attachments = {
    .max_file_size = GH_BLOSSOM_MAX_FILE_SIZE,
    .get_cache_size = preferences_cache_size,
    .clear_cache = preferences_clear_cache,
    .get_consent = preferences_get_consent,
    .revoke_consent = preferences_revoke_consent,
  };
  gh_preferences_dialog_set_attachments(dialog, &attachments, g_object_ref(self->attachments),
                                        g_object_unref);
#endif
#if GROUNDHOG_HAVE_GROUP_UI && GROUNDHOG_HAVE_MLS_UI
  key_package_sync_attach(self, dialog);
#endif
  if (page)
    adw_preferences_dialog_set_visible_page_name(ADW_PREFERENCES_DIALOG(dialog), page);
  adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(window));
}

static void
on_preferences(GSimpleAction *action, GVariant *parameter, gpointer data)
{
  (void)action;
  (void)parameter;
  present_preferences(data, NULL);
}

/* app.network-settings: the "Can't reach Tor" banner's [Network Settings]. */
static void
on_network_settings(GSimpleAction *action, GVariant *parameter, gpointer data)
{
  (void)action;
  (void)parameter;
  present_preferences(data, "network");
}

static void
on_inbox_details(GSimpleAction *action, GVariant *parameter, gpointer data)
{
  (void)action;
  (void)parameter;
  present_preferences(data, "network");
}

static gboolean
preferences_init(GhAppServices *self, GError **error)
{
  (void)error;
  self->preferences_action = g_simple_action_new("preferences", NULL);
  g_signal_connect(self->preferences_action, "activate", G_CALLBACK(on_preferences), self);
  g_action_map_add_action(G_ACTION_MAP(self->app), G_ACTION(self->preferences_action));
  self->network_settings_action = g_simple_action_new("network-settings", NULL);
  g_signal_connect(self->network_settings_action, "activate", G_CALLBACK(on_network_settings),
                   self);
  g_action_map_add_action(G_ACTION_MAP(self->app), G_ACTION(self->network_settings_action));
  self->inbox_details_action = g_simple_action_new("inbox-details", NULL);
  g_signal_connect(self->inbox_details_action, "activate", G_CALLBACK(on_inbox_details), self);
  g_action_map_add_action(G_ACTION_MAP(self->app), G_ACTION(self->inbox_details_action));
  return TRUE;
}

static void
preferences_teardown(GhAppServices *self)
{
  g_action_map_remove_action(G_ACTION_MAP(self->app), "network-settings");
  g_clear_object(&self->network_settings_action);
  g_action_map_remove_action(G_ACTION_MAP(self->app), "inbox-details");
  g_clear_object(&self->inbox_details_action);
  g_action_map_remove_action(G_ACTION_MAP(self->app), "preferences");
  g_clear_object(&self->preferences_action);
  g_clear_weak_pointer(&self->preferences_dialog);
}
#endif

/* app.about (the primary menu): the About dialog, over the active window.
 * It reads only build-time constants and contacts no network. */
#if GROUNDHOG_HAVE_ISSUE
#if GROUNDHOG_HAVE_ATTACHMENTS
/* "Use my account" in the issue form's upload consent: the same kept,
 * per-server consent as for message attachments (nostrc-dnsc). */
static gboolean
issue_record_consent(gpointer data, const gchar *server, GError **error)
{
  return gh_attachments_set_consent(GH_ATTACHMENTS(data), server, TRUE, error);
}
#endif

static void
on_report_issue(GSimpleAction *action, GVariant *parameter, gpointer data)
{
  (void)action;
  (void)parameter;
  GhAppServices *self = data;
  GtkWindow *window = gtk_application_get_active_window(self->app);
  if (!window)
    return;
  /* Files go only to the open store's attachment client, whose servers the
   * user chose (none: the form offers no files). */
#if GROUNDHOG_HAVE_ATTACHMENTS
  GhBlossomClient *blossom = gh_attachments_get_client(self->attachments);
  GnNip34IssueView *view = gh_issue_dialog_new(self->accounts, self->settings, blossom,
                                               issue_record_consent, self->attachments);
#else
  GnNip34IssueView *view = gh_issue_dialog_new(self->accounts, self->settings, NULL, NULL, NULL);
#endif
  gn_nip34_issue_view_present(view, GTK_WIDGET(window));
}
#endif

static void
on_about(GSimpleAction *action, GVariant *parameter, gpointer data)
{
  GhAppServices *self = data;
  (void)action;
  (void)parameter;
  GtkWindow *window = gtk_application_get_active_window(self->app);
  gh_about_dialog_present(window ? GTK_WIDGET(window) : NULL);
}

static gboolean
about_init(GhAppServices *self, GError **error)
{
  (void)error;
#if GROUNDHOG_HAVE_ISSUE
  g_autoptr(GSimpleAction) report = g_simple_action_new("report-issue", NULL);
  g_signal_connect(report, "activate", G_CALLBACK(on_report_issue), self);
  g_action_map_add_action(G_ACTION_MAP(self->app), G_ACTION(report));
#endif
  self->about_action = g_simple_action_new("about", NULL);
  g_signal_connect(self->about_action, "activate", G_CALLBACK(on_about), self);
  g_action_map_add_action(G_ACTION_MAP(self->app), G_ACTION(self->about_action));
  return TRUE;
}

static void
about_teardown(GhAppServices *self)
{
  g_action_map_remove_action(G_ACTION_MAP(self->app), "about");
  g_action_map_remove_action(G_ACTION_MAP(self->app), "report-issue");
  g_clear_object(&self->about_action);
}

#if GROUNDHOG_HAVE_NEW_MESSAGE
/* NIP-05 lookups for New Message (charter §7.9, G18): one HTTPS GET per
 * lookup the user chose, in the configured network mode. Nothing is
 * contacted until then. */
static gboolean
new_message_init(GhAppServices *self, GError **error)
{
  (void)error;
  self->nip05 = gh_nip05_new(self->settings, NULL, NULL);
  return TRUE;
}

static void
new_message_teardown(GhAppServices *self)
{
  dispose_object(&self->nip05);
}
#endif

#if GROUNDHOG_HAVE_NEW_MESSAGE && GROUNDHOG_HAVE_OUTBOX
/* What the contact directory has cached; never a lookup. */
static gchar *
directory_picture_uri(const gchar *pubkey, gpointer data)
{
  return gh_contact_directory_dup_picture_uri(GH_CONTACT_DIRECTORY(data), pubkey);
}

static void
directory_search_relays(GhInboxResolver *inboxes, const gchar *query,
                        const gchar *const *destinations, GCancellable *cancel,
                        GAsyncReadyCallback callback, gpointer data)
{
  gh_contact_directory_search_async(GH_CONTACT_DIRECTORY(inboxes), query, destinations, cancel,
                                    callback, data);
}

static const gchar *
directory_display_name(gpointer data, const gchar *pubkey)
{
  return gh_contact_directory_get_display_name(GH_CONTACT_DIRECTORY(data), pubkey);
}

static void
relay_display_name_changed(GObject *directory, const gchar *pubkey, gpointer data)
{
  (void)directory; (void)data;
  gh_display_name_changed(pubkey);
}

static const gchar *
display_name_resolver(const gchar *pubkey, gpointer data)
{
  return gh_contact_directory_get_display_name(GH_CONTACT_DIRECTORY(data), pubkey);
}

static const gchar *
directory_claimed_nip05(gpointer data, const gchar *pubkey)
{
  return gh_contact_directory_get_nip05(GH_CONTACT_DIRECTORY(data), pubkey);
}
#endif

#if GROUNDHOG_HAVE_NEW_MESSAGE && GROUNDHOG_HAVE_MLS_UI
/* ---- Marmot DM creation (nostrc-fmbt) -----------------------------------------
 * New Message creates a 2-member MLS group with empty name (WN's DM shape)
 * when the default-dm-protocol is "marmot". The callback gets the MLS
 * service from the outbox, uses the account's write relays, and returns a
 * GhConversation for the new DM. On failure, the dialog falls back to
 * NIP-17 (gh-new-message-page.c marmot_dm_done()). */

typedef struct {
  GhConversationStore *conversations; /* held across account switches/shutdown */
  GTask *task;
  gchar *account;
} MarmotDmCreate;

static void
marmot_dm_create_done(GObject *source, GAsyncResult *result, gpointer data)
{
  MarmotDmCreate *ctx = data;
  GhMlsService *mls = GH_MLS_SERVICE(source);
  g_autoptr(GError) error = NULL;
  GhMlsGroup *group = gh_mls_service_create_group_finish(mls, result, &error);
  if (!group) {
    g_task_return_error(ctx->task, g_steal_pointer(&error));
  } else if (g_strcmp0(ctx->account,
                        gh_conversation_store_get_account(ctx->conversations)) != 0) {
    g_task_return_new_error(ctx->task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "The account changed while creating a Marmot DM");
  } else {
    /* The group_list_room() call inside create_group already ensured a
     * GhConversation with is_direct=TRUE in the store. Look it up. */
    const gchar *room_id = gh_mls_group_get_room_id(group);
    GhConversation *conv = room_id
      ? gh_conversation_store_lookup(ctx->conversations, room_id)
      : NULL;
    if (conv)
      g_task_return_pointer(ctx->task, g_object_ref(conv), g_object_unref);
    else
      g_task_return_new_error(ctx->task, G_IO_ERROR, G_IO_ERROR_FAILED,
                              "Marmot DM group created but no conversation found");
  }
  g_object_unref(ctx->task);
  g_clear_object(&ctx->conversations);
  g_free(ctx->account);
  g_free(ctx);
}

static void
app_create_marmot_dm(const gchar *pubkey, GCancellable *cancellable,
                     GAsyncReadyCallback callback, gpointer user_data,
                     gpointer config_data)
{
  GhAppServices *self = config_data;
  GTask *task = g_task_new(NULL, cancellable, callback, user_data);
  g_task_set_source_tag(task, app_create_marmot_dm);

  GhMlsService *mls = mls_ui_service(self);
  if (!mls) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
                            "Encrypted messaging is not available");
    g_object_unref(task);
    return;
  }

  const gchar *const *write_relays =
    gh_account_relays_get_write_relays(self->relays);
  if (!write_relays || !write_relays[0]) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
                            "No write relays configured");
    g_object_unref(task);
    return;
  }

  MarmotDmCreate *ctx = g_new0(MarmotDmCreate, 1);
  ctx->conversations = g_object_ref(self->conversations);
  ctx->task = task;
  ctx->account = g_strdup(gh_conversation_store_get_account(self->conversations));

  const gchar *invitees[] = { pubkey, NULL };
  /* WN DM shape: empty name, no description, the account's write relays,
   * one invitee (the peer). The resulting group has 2 members, empty name,
   * so group_is_dm() returns TRUE and group_list_room() sets is_direct. */
  gh_mls_service_create_group_async(mls, "", NULL,
                                     write_relays, invitees,
                                     cancellable,
                                     marmot_dm_create_done, ctx);
}
#endif

#if GROUNDHOG_HAVE_ACCOUNT_STORE
/* Message Requests' Delete and Block (charter §7.9, G18) on the open store:
 * local only, nothing is published. */
static GhStoreConversations *
requests_store(gpointer data, GError **error)
{
  GhStoreConversations *store = gh_account_store_get_conversations(GH_ACCOUNT_STORE(data));
  if (!store)
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
                        "The account's message storage is not open");
  return store;
}

static gboolean
requests_forget(gpointer data, GhConversation *request, GError **error)
{
  GhStoreConversations *store = requests_store(data, error);
  return store && gh_store_conversations_forget(store, gh_conversation_get_room_id(request),
                                                error);
}

static gboolean
requests_block(gpointer data, GhConversation *request, GError **error)
{
  GhStoreConversations *store = requests_store(data, error);
  return store && gh_store_conversations_block_and_forget(store, gh_conversation_get_room_id(request),
                                               error);
}
#endif

#if GROUNDHOG_HAVE_GROUP_UI
/* ---- NIP-29 relay groups (G20b) ---------------------------------------------------
 * The open store's GhNip29Service (made beside its outbox, gh-app-outbox.c);
 * Group Info names people with the contact directory's cache only. */
static GhNip29Service *
group_ui_service(gpointer data)
{
  GhAppServices *self = data;
  GObject *service = gh_app_outbox_get_nip29_service(self->outbox);
  return GH_IS_NIP29_SERVICE(service) ? GH_NIP29_SERVICE(service) : NULL;
}

/* nostrc-90jof: the open store's group list (kind 10009), made beside its
 * NIP-29 service. */
static GhNip29GroupList *
group_ui_list(gpointer data)
{
  GhAppServices *self = data;
  GObject *list = gh_app_outbox_get_nip29_group_list(self->outbox);
  return GH_IS_NIP29_GROUP_LIST(list) ? GH_NIP29_GROUP_LIST(list) : NULL;
}

static const gchar *
group_ui_name(const gchar *pubkey, gpointer data)
{
  GhAppServices *self = data;
  GhContactDirectory *directory = gh_app_outbox_get_directory(self->outbox);
  return directory ? gh_contact_directory_get_display_name(directory, pubkey) : NULL;
}

#if GROUNDHOG_HAVE_MLS_UI
/* ---- encrypted groups (qp24.13 part 2) -------------------------------------------------
 * The open store's GhMlsService (made beside its outbox while
 * GH_FEATURE_ENCRYPTED_GROUPS is on, gh-app-outbox.c). */
static GhMlsService *
mls_ui_service(gpointer data)
{
  GhAppServices *self = data;
  GObject *service = gh_app_outbox_get_mls_service(self->outbox);
  return GH_IS_MLS_SERVICE(service) ? GH_MLS_SERVICE(service) : NULL;
}
#if GROUNDHOG_HAVE_ONBOARDING
static void
sync_onboarding_invitation_key(GhMlsService *mls, GParamSpec *pspec, GhOnboardingView *view)
{
  (void)pspec;
  gh_onboarding_view_set_invitation_key_status(view, mls ? gh_mls_device_key_copy(
    gh_mls_service_get_key_package_state(mls), gh_mls_service_get_key_package_held(mls),
    gh_mls_service_get_identity_state(mls)) : NULL);
}

static void
onboarding_store_changed(GhAccountStore *store, GhOnboardingView *view)
{
  (void)store;
  GhAppServices *self = g_object_get_data(G_OBJECT(view), "gh-app-services");
  GhMlsService *mls = mls_ui_service(self);
  if (mls) {
    g_signal_handlers_disconnect_by_func(mls, sync_onboarding_invitation_key, view);
    g_signal_connect_object(mls, "notify::identity-state",
                            G_CALLBACK(sync_onboarding_invitation_key), view, 0);
    g_signal_connect_object(mls, "notify::key-package-state",
                            G_CALLBACK(sync_onboarding_invitation_key), view, 0);
    g_signal_connect_object(mls, "notify::key-package-held",
                            G_CALLBACK(sync_onboarding_invitation_key), view, 0);
  }
  sync_onboarding_invitation_key(mls, NULL, view);
}
#endif
#endif

static gboolean
group_ui_try_older_worker(GhConversation *conversation, GCancellable *cancel,
                         GAsyncReadyCallback callback, gpointer callback_data, gpointer data)
{
  GhAppServices *self = data;
  if (gh_conversation_get_backend(conversation) == GH_CONVERSATION_BACKEND_NIP29) {
    GhNip29Service *service = group_ui_service(self);
    return service && gh_nip29_service_try_page_worker(service, conversation,
      GH_STORE_NIP29_PAGE_OLDER, cancel, callback, callback_data);
  }
#if GROUNDHOG_HAVE_MLS_UI
  if (gh_conversation_get_backend(conversation) == GH_CONVERSATION_BACKEND_MLS) {
    GhMlsService *service = mls_ui_service(self);
    return service && gh_mls_service_try_page_worker(service, conversation, GH_STORE_MLS_PAGE_OLDER,
      GH_CONVERSATION_WINDOW_PAGE, cancel, callback, callback_data);
  }
#endif
  GhStoreConversations *rooms = gh_account_store_get_conversations(self->account_store);
  return rooms && gh_store_conversations_try_load_older_worker(rooms, conversation,
    GH_CONVERSATION_WINDOW_PAGE, cancel, callback, callback_data);
}

static gboolean
group_ui_try_navigation_worker(GhConversation *conversation, gboolean latest, GCancellable *cancel,
                              GAsyncReadyCallback callback, gpointer callback_data, gpointer data)
{
  GhAppServices *self = data;
  if (gh_conversation_get_backend(conversation) == GH_CONVERSATION_BACKEND_NIP29) {
    GhNip29Service *service = group_ui_service(self);
    return service && gh_nip29_service_try_page_worker(service, conversation,
      latest ? GH_STORE_NIP29_PAGE_LATEST : GH_STORE_NIP29_PAGE_NEWER,
      cancel, callback, callback_data);
  }
#if GROUNDHOG_HAVE_MLS_UI
  if (gh_conversation_get_backend(conversation) == GH_CONVERSATION_BACKEND_MLS) {
    GhMlsService *service = mls_ui_service(self);
    return service && gh_mls_service_try_page_worker(service, conversation,
      latest ? GH_STORE_MLS_PAGE_LATEST : GH_STORE_MLS_PAGE_NEWER,
      GH_CONVERSATION_WINDOW_PAGE, cancel, callback, callback_data);
  }
#endif
  GhStoreConversations *rooms = gh_account_store_get_conversations(self->account_store);
  return rooms && gh_store_conversations_try_navigate_worker(rooms, conversation, latest,
    GH_CONVERSATION_WINDOW_PAGE, cancel, callback, callback_data);
}

/* Store-backed pages for private and encrypted-group rooms. Relay groups
 * are dispatched by gh-group-ui.c. */
static gboolean
group_ui_load_older(GhConversation *conversation, GError **error, gpointer data)
{
  GhAppServices *self = data;
#if GROUNDHOG_HAVE_MLS_UI
  if (gh_conversation_get_backend(conversation) == GH_CONVERSATION_BACKEND_MLS) {
    GhMlsService *service = mls_ui_service(self);
    return service && gh_mls_service_load_older(service, conversation,
                                                 GH_CONVERSATION_WINDOW_PAGE, NULL, error);
  }
#endif
  return gh_account_store_load_older(self->account_store, conversation,
                                     GH_CONVERSATION_WINDOW_PAGE, NULL, error);
}

static gboolean
group_ui_load_newer(GhConversation *conversation, GError **error, gpointer data)
{
  GhAppServices *self = data;
#if GROUNDHOG_HAVE_MLS_UI
  if (gh_conversation_get_backend(conversation) == GH_CONVERSATION_BACKEND_MLS) {
    GhMlsService *service = mls_ui_service(self);
    return service && gh_mls_service_load_newer(service, conversation,
                                                 GH_CONVERSATION_WINDOW_PAGE, NULL, error);
  }
#endif
  return gh_account_store_load_newer(self->account_store, conversation,
                                     GH_CONVERSATION_WINDOW_PAGE, NULL, error);
}

static gboolean
group_ui_reset_latest(GhConversation *conversation, GError **error, gpointer data)
{
  GhAppServices *self = data;
#if GROUNDHOG_HAVE_MLS_UI
  if (gh_conversation_get_backend(conversation) == GH_CONVERSATION_BACKEND_MLS) {
    GhMlsService *service = mls_ui_service(self);
    return service && gh_mls_service_reset_latest(service, conversation, error);
  }
#endif
  return gh_account_store_reset_latest(self->account_store, conversation, error);
}
#endif

#if GH_APP_CALLS
static gboolean calls_init(GhAppServices *self, GError **error)
{
  (void)error;
  g_autoptr(GhInboxLookup) resolver = gh_inbox_lookup_new(self->accounts, self->settings, NULL, NULL);
  gh_inbox_lookup_set_deadline(resolver, 8);
  g_autoptr(GhCallSignalling) signalling = gh_call_signalling_new(self->accounts, self->relays,
    GH_INBOX_RESOLVER(resolver), self->settings);
  g_autoptr(GhNetSession) network = gh_net_session_dup_default();
  if (!network) network = gh_net_session_new(self->settings);
  self->calls = gh_call_service_new(signalling, self->conversations, self->settings, network);
#if GH_APP_CALL_UI
  /* Without this factory calls are always unavailable (nostrc-mqrgk.8). */
  self->call_runtime = gh_call_runtime_new(self->settings);
  gh_call_runtime_install(self->call_runtime, self->calls);
#endif
  return TRUE;
}
static void calls_teardown(GhAppServices *self)
{
  if (self->calls) gh_call_service_stop(self->calls);
  g_clear_object(&self->calls);
#if GH_APP_CALL_UI
  if (self->call_runtime) g_object_run_dispose(G_OBJECT(self->call_runtime));
  g_clear_object(&self->call_runtime);
#endif
}

#if GH_APP_CALL_UI
static GhCallUiMedia call_ui_probe(gpointer data, gchar **reason)
{ return gh_call_runtime_probe(((GhAppServices *)data)->call_runtime, reason); }
static GListModel *call_ui_outputs(gpointer data)
{ return gh_call_runtime_get_outputs(((GhAppServices *)data)->call_runtime); }
static gboolean call_ui_choose_headset(gpointer data, GObject *output, GError **error)
{ return gh_call_runtime_choose_headset(((GhAppServices *)data)->call_runtime, output, error); }
static void call_ui_next_camera(gpointer data, gboolean enabled)
{ gh_call_runtime_set_next_camera(((GhAppServices *)data)->call_runtime, enabled); }
/* run-in-background: closing the window then keeps the call (gh-background.h). */
static gboolean call_ui_keeps_running(gpointer data)
{
#if GROUNDHOG_HAVE_BACKGROUND
  GhBackground *background = gh_background_get_for_application(G_APPLICATION(((GhAppServices *)data)->app));
  return background && gh_background_get_enabled(background);
#else
  (void)data; return FALSE;
#endif
}
#endif
#endif

typedef struct {
  const gchar *name;
  gboolean (*init)(GhAppServices *self, GError **error);
  void (*teardown)(GhAppServices *self);
} GhAppService;

static const GhAppService services[] = {
  { "application", NULL, NULL },
#if GROUNDHOG_HAVE_ACCOUNTS
  { "settings", settings_init, settings_teardown },
  { "diagnostics", diagnostics_init, diagnostics_teardown },
#if GROUNDHOG_HAVE_TOR
  { "network", network_init, network_teardown },
#elif GH_APP_RELAY_GUARD
  { "network", guard_init, guard_teardown },
#endif
  { "accounts", accounts_init, accounts_teardown },
#endif
#if GROUNDHOG_HAVE_RELAYS
  { "relays", relays_init, relays_teardown },
#endif
#if GROUNDHOG_HAVE_OUTBOX
  { "sender", sender_init, sender_teardown },
#endif
#if GROUNDHOG_HAVE_INBOX
  { "conversations", conversations_init, conversations_teardown },
  { "inbox", inbox_init, inbox_teardown },
#endif
#if GROUNDHOG_HAVE_ACCOUNT_STORE
  { "store-key", store_key_init, store_key_teardown },
  { "account-store", account_store_init, account_store_teardown },
  { "store-actions", store_actions_init, store_actions_teardown },
#endif
#if GROUNDHOG_HAVE_EXPIRY
  { "expiry", expiry_init, expiry_teardown },
#endif
#if GROUNDHOG_HAVE_INBOX && GROUNDHOG_HAVE_OUTBOX
  { "reactions", reactions_init, reactions_teardown },
#endif
#if GROUNDHOG_HAVE_ATTACHMENTS
  { "attachments", attachments_init, attachments_teardown },
#endif
#if GH_APP_CALLS
  { "calls", calls_init, calls_teardown },
#endif
  { "about", about_init, about_teardown },
#if GROUNDHOG_HAVE_ACCOUNTS
  { "preferences", preferences_init, preferences_teardown },
#endif
#if GROUNDHOG_HAVE_NOTIFIER
  { "notifier", notifier_init, notifier_teardown },
#endif
#if GROUNDHOG_HAVE_BACKGROUND
  { "background", background_init, background_teardown },
#endif
#if GROUNDHOG_HAVE_NEW_MESSAGE
  { "new-message", new_message_init, new_message_teardown },
#endif
};

/* ---- public ------------------------------------------------------------------ */

GhAppServices *
gh_app_services_new(GtkApplication *app, GError **error)
{
  g_return_val_if_fail(GTK_IS_APPLICATION(app), NULL);
  g_autoptr(GhAppServices) self = g_new0(GhAppServices, 1);
  self->app = app;
  for (; self->started < G_N_ELEMENTS(services); self->started++) {
    const GhAppService *service = &services[self->started];
    g_autoptr(GError) local = NULL;
    if (service->init && !service->init(self, &local)) {
      g_propagate_prefixed_error(error, g_steal_pointer(&local),
                                 "Groundhog could not start its %s service: ", service->name);
      return NULL; /* the autoptr tears down what started */
    }
  }
  return g_steal_pointer(&self);
}

void
gh_app_services_free(GhAppServices *self)
{
  if (!self)
    return;
#if GROUNDHOG_HAVE_NEW_MESSAGE && GROUNDHOG_HAVE_MLS_UI
  if (self->agent_chat_cancel)
    g_cancellable_cancel(self->agent_chat_cancel);
  g_object_set_data(G_OBJECT(self->app), "gh-agent-chat-owner", NULL);
  g_clear_object(&self->agent_chat_cancel);
#endif
  while (self->started > 0) {
    const GhAppService *service = &services[--self->started];
    if (service->teardown)
      service->teardown(self);
  }
  g_free(self);
}

#if GROUNDHOG_HAVE_INBOX && GROUNDHOG_HAVE_ACCOUNT_STORE
static gboolean
search_stored_messages(const gchar *query, GHashTable **out_rooms, GError **error,
                       gpointer data)
{
  GhAppServices *self = data;
  GhStore *store = gh_account_store_get_store(self->account_store);
  if (!store) {
    *out_rooms = NULL;
    return TRUE;
  }
  return gh_store_search_message_rooms(store, query, out_rooms, error);
}
#endif

void
gh_app_services_attach_window(GhAppServices *self, GhWindow *window)
{
  g_return_if_fail(self != NULL);
  g_return_if_fail(GH_IS_WINDOW(window));
#if GROUNDHOG_HAVE_ACCOUNTS
  gh_account_ui_attach(window, self->accounts, self->settings);
#else
  gh_sidebar_page_show_onboarding(gh_window_get_sidebar(window));
#endif
#if GROUNDHOG_HAVE_INBOX
  gh_conversation_list_attach(window, self->conversations, self->settings);
#if GROUNDHOG_HAVE_ACCOUNT_STORE
  gh_conversation_list_set_message_search_source(window, search_stored_messages, self, NULL);
#endif
#if GROUNDHOG_HAVE_ATTACHMENTS
  {
    GhAccountStoreState state = gh_account_store_get_state(self->account_store);
    GhStore *open = state == GH_ACCOUNT_STORE_OPEN || state == GH_ACCOUNT_STORE_EPHEMERAL
                      ? gh_account_store_get_store(self->account_store) : NULL;
    picture_consent_sync(open);
  }
#endif
#if GROUNDHOG_HAVE_ACCOUNT_STORE
  gh_conversation_list_set_picture_policy(window, &picture_policy, self);
#endif
#if GROUNDHOG_HAVE_OUTBOX && (GROUNDHOG_HAVE_GROUP_UI || GROUNDHOG_HAVE_MLS_UI)
  rosters_sync(self);
#endif
  gh_inbox_status_attach(gh_window_get_status(window), self->inbox, self->relays);
#if GROUNDHOG_HAVE_OUTBOX && GROUNDHOG_HAVE_ACCOUNT_STORE
  gh_conversation_view_set_live_feed_source(
    GH_CONVERSATION_VIEW(gh_content_page_get_view(gh_window_get_content(window))),
    G_OBJECT(self->agent_live), agent_live_feed);
#endif
#endif
#if GROUNDHOG_HAVE_ACCOUNTS && GROUNDHOG_HAVE_TOR
  GhStatus *status = gh_window_get_status(window);
  sync_tor_banner(self->network, NULL, status);
  g_signal_connect_object(self->network, "notify::tor-state", G_CALLBACK(sync_tor_banner),
                          status, 0);
#elif GH_APP_RELAY_GUARD
  GhStatus *status = gh_window_get_status(window);
  sync_tor_unavailable(self->settings, "network-mode", status);
  g_signal_connect_object(self->settings, "changed::network-mode",
                          G_CALLBACK(sync_tor_unavailable), status, 0);
#endif
#if GROUNDHOG_HAVE_ACCOUNT_STORE
  static const GhRequestsBackend requests_backend = { requests_forget, requests_block };
  gh_requests_view_set_backend(gh_conversation_list_get_requests_view(window), &requests_backend,
                               g_object_ref(self->account_store), g_object_unref);
#endif
#if GROUNDHOG_HAVE_NEW_MESSAGE
  /* New Message (G18): local suggestions from the directory's cache; the
   * directory resolves inboxes and NIP-05 looks addresses up only when the
   * user chooses the row that says so. */
  GhNewMessageConfig new_message = {
    .conversations = self->conversations,
    .nip05 = self->nip05,
    .settings = self->settings,
    .tor_available = GH_FEATURE_TOR,
    .encrypted_groups = GH_FEATURE_ENCRYPTED_GROUPS,
  };
#if GROUNDHOG_HAVE_OUTBOX
  GhContactDirectory *directory = gh_app_outbox_get_directory(self->outbox);
  if (directory) {
    gh_account_ui_set_name_source(window, directory_display_name, G_OBJECT(directory));
    /* W33: names everywhere a person is shown. */
    gh_display_name_set_resolver(display_name_resolver, directory);
    g_signal_connect(directory, "profile-changed", G_CALLBACK(relay_display_name_changed), NULL);
    gh_conversation_view_set_picture_source(GH_CONVERSATION_VIEW(gh_content_page_get_view(gh_window_get_content(window))),
                                           directory_picture_uri, G_OBJECT(directory));
    gh_picture_cache_set_uri_source(gh_conversation_list_get_picture_cache(window),
                                   directory_picture_uri, G_OBJECT(directory));
    new_message.inboxes = GH_INBOX_RESOLVER(directory);
    new_message.search_relays = directory_search_relays;
    new_message.display_name = directory_display_name;
    new_message.claimed_nip05 = directory_claimed_nip05;
    new_message.names_data = directory;
  }
#endif
#if GROUNDHOG_HAVE_MLS_UI
  new_message.create_marmot_dm = app_create_marmot_dm;
  new_message.create_dm_data = self;
#endif
  gh_new_message_attach(window, &new_message);
  /* Add Contact (nostrc-txnu): a separate dialog to add a contact by
   * npub / nostr: URI / NIP-05 without composing a message. */
  {
    GhAddContactConfig add_contact = {
      .conversations = self->conversations,
      .nip05 = self->nip05,
    };
#if GROUNDHOG_HAVE_OUTBOX
    if (directory) {
      add_contact.display_name = directory_display_name;
      add_contact.names_data = directory;
    }
#endif
    gh_add_contact_attach(window, &add_contact);
  }
#endif
#if GROUNDHOG_HAVE_ACCOUNT_STORE
  gh_store_status_attach(gh_window_get_status(window), self->account_store);
  /* Stored rooms list their newest page; older pages come from the store
   * when the view asks (W13b review B1). */
  gh_store_status_attach_history(window, self->account_store);
#elif GROUNDHOG_HAVE_INBOX
  /* Without the encrypted store every message is in memory only: say so
   * with the in-memory banner (charter §3.4, P4). */
  gh_status_set_store(gh_window_get_status(window), GH_STATUS_STORE_EPHEMERAL, NULL);
#endif
#if GROUNDHOG_HAVE_ONBOARDING
  /* First-run onboarding and the banners' [Set Up] (charter G14): it
   * contacts no relay before the user confirms one. */
  GhInboxSetupConfig onboarding = {
    .accounts = self->accounts,
    .account_relays = self->relays,
    .settings = self->settings,
    /* Encrypted groups find people through their kind 10002 (nostrc-0bdg):
     * offered, with consent, only when they run and the account has none. */
    .offer_relay_list = GH_FEATURE_ENCRYPTED_GROUPS,
    .tor_available = GH_FEATURE_TOR,
    .offer_notifications = GH_FEATURE_NOTIFICATIONS,
#if GROUNDHOG_HAVE_BACKGROUND
    .offer_background = TRUE,
#endif
  };
#if GROUNDHOG_HAVE_MLS_UI
  GhOnboardingView *onboarding_view = gh_onboarding_attach(window, &onboarding);
  if (onboarding.offer_relay_list && self->account_store) {
    g_object_set_data(G_OBJECT(onboarding_view), "gh-app-services", self);
    g_signal_connect_object(self->account_store, "changed",
                            G_CALLBACK(onboarding_store_changed), onboarding_view, 0);
    onboarding_store_changed(self->account_store, onboarding_view);
  }
#else
  gh_onboarding_attach(window, &onboarding);
#endif
#endif
#if GROUNDHOG_HAVE_NOTIFIER
  gh_notifier_attach_window(self->notifier, window);
#endif
  /* The composer (G13): sending through the account's durable outbox. */
#if GROUNDHOG_HAVE_INBOX && GROUNDHOG_HAVE_OUTBOX
  GhSendUiConfig send = {
    .accounts = self->accounts,
    .conversations = self->conversations,
    .account_store = self->account_store,
    .inbox = self->inbox,
    .settings = self->settings,
    .directory = gh_app_outbox_get_directory(self->outbox),
#if GROUNDHOG_HAVE_EXPIRY
    .expiry = self->expiry,
#endif
  };
  gh_send_ui_attach(window, &send);
#if GROUNDHOG_HAVE_SOCIAL_LISTS && GROUNDHOG_HAVE_DRAFT_SYNC
  if (self->draft_sync) {
    GhSendUiDraftHooks draft_hooks = { draft_sync_shown, draft_sync_retry };
    gh_send_ui_set_draft_hooks(window, &draft_hooks, self);
    gh_send_ui_set_draft_status(window, gh_draft_sync_get_status(self->draft_sync),
                                gh_draft_sync_can_retry(self->draft_sync));
  }
#endif
#if GROUNDHOG_HAVE_PUBLIC_NOTES
  GhPublicNoteUiConfig public_notes = {
    .accounts = self->accounts,
    .store = self->account_store,
    .relays = self->relays,
    .settings = self->settings,
  };
  gh_public_note_ui_attach(window, &public_notes);
#endif
#if GROUNDHOG_HAVE_MLS_UI && GROUNDHOG_HAVE_GROUP_UI
  /* Shared NIP-88 projection and composer for private, relay-group and
   * Marmot conversations. Attach before the legacy MLS UI so it can leave
   * the row enricher and poll button to this transport-neutral owner. */
  GhPollUiConfig polls = {
    .account_store = self->account_store,
    .mls_service = mls_ui_service,
    .nip29_service = group_ui_service,
    .service_data = self,
  };
  gh_poll_ui_attach(window, &polls);
#endif
  /* W26 slice B (nostrc-191r): reaction chips on message bubbles. Set the
   * current reaction store (may be NULL before the account store opens;
   * reactions_share() re-sets it when it does). */
  {
    GhReactionStore *reactions = gh_app_outbox_get_reactions(self->outbox);
    GhContentPage *content = gh_window_get_content(window);
    GtkWidget *view = gh_content_page_get_view(content);
    if (GH_IS_CONVERSATION_VIEW(view)) {
      gh_conversation_view_set_reaction_store(GH_CONVERSATION_VIEW(view), reactions);
      gh_conversation_view_set_reaction_func(GH_CONVERSATION_VIEW(view),
                                             on_react, self, NULL);
      gh_conversation_view_set_delete_func(GH_CONVERSATION_VIEW(view),
                                           on_delete_message, self, NULL);
      gh_conversation_view_set_emoji_source(GH_CONVERSATION_VIEW(view), self->social_lists);
      gh_composer_set_emoji_source(GH_COMPOSER(gh_content_page_get_composer(content)),
        self->social_lists, self->settings,
        gh_conversation_view_get_emoji_web(GH_CONVERSATION_VIEW(view)));
    }
  }
#if GROUNDHOG_HAVE_ATTACHMENTS
  /* G22: the attach button, the sheet and the attachment cards. */
  GhAttachmentUiConfig attachments = {
    .account_store = self->account_store,
    .conversations = self->conversations,
    .attachments = self->attachments,
    .settings = self->settings,
    .allow_onion = GH_FEATURE_TOR,
  };
  gh_attachment_ui_attach(window, &attachments);
#endif
#else
  gh_composer_set_disabled_reason(
    gh_content_page_get_composer(gh_window_get_content(window)),
    _("Sending needs the encrypted message store, which this build doesn't have."));
#endif
#if GROUNDHOG_HAVE_CONVERSATION_INFO
  gh_conversation_info_attach(window, conversation_info_services, self, NULL);
  /* The conversation rows' context menu (nostrc-qp24.74). */
  gh_conversation_menu_attach(window, conversation_info_services, self, NULL);
#endif
#if GROUNDHOG_HAVE_GROUP_UI
  /* G20b: after the send UI (its composer delegate) and the store's history
   * source (which it replaces with one that also pages relay groups). */
  GhGroupUiConfig groups = {
    .conversations = self->conversations,
    .service = group_ui_service,
    .service_data = self,
    .group_list = group_ui_list,
    .state_source = G_OBJECT(self->account_store),
    .display_name = group_ui_name,
    .names_data = self,
    .load_older = group_ui_load_older,
    .load_newer = group_ui_load_newer,
    .reset_latest = group_ui_reset_latest,
    .load_older_data = self,
  };
  gh_group_ui_attach(window, &groups);
  sync_workspace_window(self, window);
  gh_conversation_list_set_worker_history_source(window, group_ui_try_older_worker, self, NULL);
  gh_conversation_list_set_worker_window_source(window, group_ui_try_navigation_worker, self, NULL);
#if GROUNDHOG_HAVE_MLS_UI
  /* Encrypted groups (qp24.13 part 2), only while the flag is on
   * (gh-features.h; the guard is gh_mls_ui_attach_if_enabled(), tested):
   * after the group UI, whose New Group it extends. */
  {
    GhMlsUiConfig mls = {
      .conversations = self->conversations,
      .accounts = self->accounts,
      .settings = self->settings,
      .service = mls_ui_service,
      .service_data = self,
      .state_source = G_OBJECT(self->account_store),
      .display_name = group_ui_name,
      .names_data = self,
      .account_relays = self->relays,
#if GROUNDHOG_HAVE_SOCIAL_LISTS
      .server_source = G_OBJECT(self->social_lists),
      .dup_account_servers = account_attachment_servers,
#endif
#if GROUNDHOG_HAVE_MLS_FILES
      .files = self->mls_files,
#endif
    };
    gboolean mls_on = gh_mls_ui_attach_if_enabled(window, &mls);
#if GROUNDHOG_HAVE_CONVERSATION_INFO
    if (mls_on)
      gh_conversation_info_set_encrypted_group_handler(window, gh_mls_ui_show_info, NULL);
#endif
#if GROUNDHOG_HAVE_MLS_FILES
    /* Files in encrypted groups: the attach button, sheet and cards. */
    if (mls_on)
      gh_mls_attachment_ui_attach(window, self->mls_files);
#endif
  }
#endif
#if GROUNDHOG_HAVE_CONVERSATION_INFO
  gh_conversation_info_set_group_handler(window, show_relay_room_info, NULL);
#endif
#endif
#if GH_APP_CALL_UI
  /* Calls (nostrc-mqrgk.8): after the conversation list set the view. */
  if (self->calls) {
    GhCallUiConfig calls = {
      .service = self->calls,
      .conversations = self->conversations,
      .ops = gh_call_runtime_get_media_ops(),
      .probe = call_ui_probe,
      .headset_outputs = call_ui_outputs,
      .choose_headset = call_ui_choose_headset,
      .set_next_camera = call_ui_next_camera,
      .keeps_running = call_ui_keeps_running,
#if GROUNDHOG_HAVE_NOTIFIER
      .notifier = G_OBJECT(self->notifier),
#endif
      .data = self,
    };
    gh_call_ui_attach(window, &calls);
  }
#endif
}

GSettings *
gh_app_services_get_settings(GhAppServices *self)
{
  g_return_val_if_fail(self != NULL, NULL);
  return self->settings;
}

GObject *
gh_app_services_get_accounts(GhAppServices *self)
{
  g_return_val_if_fail(self != NULL, NULL);
#if GROUNDHOG_HAVE_ACCOUNTS
  return G_OBJECT(self->accounts);
#else
  return NULL;
#endif
}

GObject *
gh_app_services_get_conversations(GhAppServices *self)
{
  g_return_val_if_fail(self != NULL, NULL);
#if GROUNDHOG_HAVE_INBOX
  return G_OBJECT(self->conversations);
#else
  return NULL;
#endif
}

GObject *
gh_app_services_get_inbox(GhAppServices *self)
{
  g_return_val_if_fail(self != NULL, NULL);
#if GROUNDHOG_HAVE_INBOX
  return G_OBJECT(self->inbox);
#else
  return NULL;
#endif
}

GObject *
gh_app_services_get_account_store(GhAppServices *self)
{
  g_return_val_if_fail(self != NULL, NULL);
#if GROUNDHOG_HAVE_ACCOUNT_STORE
  return G_OBJECT(self->account_store);
#else
  return NULL;
#endif
}

GObject *
gh_app_services_get_calls(GhAppServices *self)
{
#if GH_APP_CALLS
  return G_OBJECT(self->calls);
#else
  (void)self; return NULL;
#endif
}

#ifdef GH_MLS_TEST_HOOKS
GObject *
gh_app_services_get_mls_service(GhAppServices *self)
{
  g_return_val_if_fail(self != NULL, NULL);
#if GROUNDHOG_HAVE_OUTBOX
  return gh_app_outbox_get_mls_service(self->outbox);
#else
  return NULL;
#endif
}

GObject *
gh_app_services_get_account_relays(GhAppServices *self)
{
  g_return_val_if_fail(self != NULL, NULL);
#if GROUNDHOG_HAVE_RELAYS
  return G_OBJECT(self->relays);
#else
  return NULL;
#endif
}
#endif
