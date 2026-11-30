/* SPDX-License-Identifier: MIT
 *
 * dbus_tcp.c - D-Bus TCP transport for Signet v2 cross-host LAN access.
 *
 * Creates a GDBusServer on TCP with SASL ANONYMOUS auth mechanism.
 * After connection, client must complete Nostr-signed challenge auth
 * via nostr_auth.c before any method call is dispatched.
 *
 * Uses GDBusServer (from GLib/GIO) for the TCP listener.
 */

#include "signet/dbus_tcp.h"
#include "dbus_common.h"
#include "signet/key_store.h"
#include "signet/capability.h"
#include "signet/nostr_auth.h"
#include "signet/store.h"
#include "signet/store_leases.h"
#include "signet/store_secrets.h"
#include "signet/audit_logger.h"
#include "signet/util.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <gio/gio.h>
#include <glib.h>
#include <sodium.h>

/* libnostr event signing + NIP-04 */
#include <nostr-event.h>
#include <nostr-keys.h>
#include <nostr/nip04.h>
#include <nostr/nip44/nip44.h>
#include <json.h>

#define SIGNET_TCP_OBJECT_PATH "/net/signet/Signer"

/* Introspection XML — same interfaces as Unix transport, plus Auth. */
static const char *signet_tcp_introspection_xml =
    "<node>"
    "  <interface name='net.signet.Auth'>"
    "    <method name='GetChallenge'>"
    "      <arg type='s' direction='in' name='agent_id'/>"
    "      <arg type='s' direction='out' name='challenge'/>"
    "    </method>"
    "    <method name='Authenticate'>"
    "      <arg type='s' direction='in' name='signed_auth_event'/>"
    "      <arg type='b' direction='out' name='ok'/>"
    "      <arg type='s' direction='out' name='agent_id'/>"
    "    </method>"
    "  </interface>"
    "  <interface name='net.signet.Signer'>"
    "    <method name='GetPublicKey'>"
    "      <arg type='s' direction='out' name='pubkey_hex'/>"
    "    </method>"
    "    <method name='SignEvent'>"
    "      <arg type='s' direction='in' name='event_json'/>"
    "      <arg type='s' direction='out' name='signed_event_json'/>"
    "    </method>"
    "    <method name='Encrypt'>"
    "      <arg type='s' direction='in' name='plaintext'/>"
    "      <arg type='s' direction='in' name='peer_pubkey_hex'/>"
    "      <arg type='s' direction='in' name='algorithm'/>"
    "      <arg type='s' direction='out' name='ciphertext'/>"
    "    </method>"
    "    <method name='Decrypt'>"
    "      <arg type='s' direction='in' name='ciphertext'/>"
    "      <arg type='s' direction='in' name='peer_pubkey_hex'/>"
    "      <arg type='s' direction='in' name='algorithm'/>"
    "      <arg type='s' direction='out' name='plaintext'/>"
    "    </method>"
    "  </interface>"
    "  <interface name='net.signet.Credentials'>"
    "    <method name='GetSession'>"
    "      <arg type='s' direction='in' name='service_url'/>"
    "      <arg type='s' direction='out' name='session_token'/>"
    "      <arg type='x' direction='out' name='expires_at'/>"
    "    </method>"
    "    <method name='GetToken'>"
    "      <arg type='s' direction='in' name='credential_type'/>"
    "      <arg type='s' direction='out' name='token'/>"
    "      <arg type='x' direction='out' name='expires_at'/>"
    "    </method>"
    "    <method name='ListCredentials'>"
    "      <arg type='as' direction='out' name='credential_types'/>"
    "    </method>"
    "  </interface>"
    "  <interface name='net.signet.Passkeys'>"
    "    <method name='GetInfo'>"
    "      <arg type='s' direction='out' name='info_json'/>"
    "    </method>"
    "    <method name='MakeCredential'>"
    "      <arg type='s' direction='in' name='request_json'/>"
    "      <arg type='s' direction='out' name='response_json'/>"
    "    </method>"
    "    <method name='GetAssertion'>"
    "      <arg type='s' direction='in' name='request_json'/>"
    "      <arg type='s' direction='out' name='response_json'/>"
    "    </method>"
    "    <method name='ExportCredential'>"
    "      <arg type='s' direction='in' name='request_json'/>"
    "      <arg type='s' direction='out' name='response_json'/>"
    "    </method>"
    "    <method name='ImportCredential'>"
    "      <arg type='s' direction='in' name='request_json'/>"
    "      <arg type='s' direction='out' name='response_json'/>"
    "    </method>"
    "  </interface>"
    "</node>";

/* Per-connection state: tracks whether client has authenticated. */
typedef struct {
  char *agent_id;      /* set after successful auth */
  char *pubkey_hex;    /* set after successful auth */
  bool authenticated;
  gint64 pending_since_us; /* SG-03: admission time for pre-auth expiry */
} TcpConnState;

/* SG-03 (security review 2026-11-29): admission bounds for the TCP transport.
 * GDBus allows anonymous authentication, so without a Signet-level cap and a
 * pre-authentication deadline, idle peers can exhaust descriptors/memory. */
#define SIGNET_TCP_MAX_CONNECTIONS 64
#define SIGNET_TCP_PENDING_TIMEOUT_US (30 * G_TIME_SPAN_SECOND)
#define SIGNET_TCP_SWEEP_INTERVAL_SEC 5

static void tcp_conn_state_free(gpointer p) {
  TcpConnState *s = (TcpConnState *)p;
  if (!s) return;
  g_free(s->agent_id);
  g_free(s->pubkey_hex);
  g_free(s);
}

struct SignetDbusTcpServer {
  char *listen_address;
  bool allow_credentials;
  SignetKeyStore *keys;
  SignetPolicyRegistry *policy;
  struct SignetPolicyStore *identity_policy;
  SignetStore *store;
  SignetChallengeStore *challenges;
  SignetAuditLogger *audit;
  struct SignetFidoService *fido;
  struct SignetDenyList *deny;
  const SignetFleetRegistry *fleet;

  GSList *session_jobs;
  GDBusServer *server;
  GDBusNodeInfo *node_info;
  GHashTable *conn_states;  /* GDBusConnection* → TcpConnState* */
  GMutex mu;
  guint sweep_source_id;    /* SG-03: pending-peer expiry sweep (0 = none) */
};

/* ----------------------------- Auth interface ----------------------------- */

static void signet_tcp_handle_auth(GDBusConnection *connection,
                                    const gchar *sender,
                                    const gchar *object_path,
                                    const gchar *interface_name,
                                    const gchar *method_name,
                                    GVariant *parameters,
                                    GDBusMethodInvocation *invocation,
                                    gpointer user_data) {
  (void)sender;
  (void)object_path;
  (void)interface_name;
  SignetDbusTcpServer *ds = (SignetDbusTcpServer *)user_data;

  if (strcmp(method_name, "GetChallenge") == 0) {
    const char *agent_id = NULL;
    g_variant_get(parameters, "(&s)", &agent_id);

    if (!agent_id || !agent_id[0]) {
      g_dbus_method_invocation_return_dbus_error(
          invocation, "net.signet.Error.BadRequest", "agent_id required");
      return;
    }

    char agent_pubkey[65];
    if (!signet_key_store_get_agent_pubkey(ds->keys, agent_id, agent_pubkey, sizeof(agent_pubkey))) {
      g_dbus_method_invocation_return_dbus_error(
          invocation, "net.signet.Error.NotProvisioned", "agent not provisioned");
      return;
    }

    int64_t now = signet_now_unix();
    char *challenge = signet_challenge_issue(ds->challenges, agent_id, now);
    if (!challenge) {
      g_dbus_method_invocation_return_dbus_error(
          invocation, "net.signet.Error.Internal", "Failed to issue challenge");
      return;
    }

    g_dbus_method_invocation_return_value(invocation,
        g_variant_new("(s)", challenge));
    g_free(challenge);

  } else if (strcmp(method_name, "Authenticate") == 0) {
    const char *auth_event = NULL;
    g_variant_get(parameters, "(&s)", &auth_event);

    int64_t now = signet_now_unix();
    char *agent_id = NULL;
    char *pubkey_hex = NULL;
    SignetAuthResult ar = signet_auth_verify(
        ds->challenges, ds->fleet, auth_event, now, &agent_id, &pubkey_hex);

    if (ar != SIGNET_AUTH_OK) {
      g_dbus_method_invocation_return_value(invocation,
          g_variant_new("(bs)", FALSE, signet_auth_result_string(ar)));
      g_free(agent_id);
      g_free(pubkey_hex);
      return;
    }

    /* Store auth state for this connection. */
    TcpConnState *state = g_new0(TcpConnState, 1);
    state->agent_id = agent_id;
    state->pubkey_hex = pubkey_hex;
    state->authenticated = true;

    g_mutex_lock(&ds->mu);
    g_hash_table_replace(ds->conn_states, g_object_ref(connection), state);
    g_mutex_unlock(&ds->mu);

    g_dbus_method_invocation_return_value(invocation,
        g_variant_new("(bs)", TRUE, agent_id));

  } else {
    g_dbus_method_invocation_return_dbus_error(
        invocation, "net.signet.Error.UnknownMethod", "Unknown auth method");
  }
}

/* ----------------------------- Signer/Credentials dispatch ---------------- */

static void signet_tcp_handle_method(GDBusConnection *connection,
                                      const gchar *sender,
                                      const gchar *object_path,
                                      const gchar *interface_name,
                                      const gchar *method_name,
                                      GVariant *parameters,
                                      GDBusMethodInvocation *invocation,
                                      gpointer user_data) {
  (void)sender;
  (void)object_path;
  SignetDbusTcpServer *ds = (SignetDbusTcpServer *)user_data;

  /* Transport-local auth: copy the authenticated agent id while holding the
   * connection-state mutex, then delegate shared Signer/Credentials dispatch. */
  char *agent_id = NULL;
  char *authenticated_pubkey = NULL;
  g_mutex_lock(&ds->mu);
  TcpConnState *state = (TcpConnState *)g_hash_table_lookup(
      ds->conn_states, connection);
  if (state && state->authenticated && state->agent_id) {
    agent_id = g_strdup(state->agent_id);
    if (state->pubkey_hex)
      authenticated_pubkey = g_strdup(state->pubkey_hex);
  }
  g_mutex_unlock(&ds->mu);

  if (!agent_id) {
    g_dbus_method_invocation_return_dbus_error(
        invocation, "net.signet.Error.Unauthenticated",
        "Must authenticate via net.signet.Auth.Authenticate first");
    g_free(authenticated_pubkey);
    return;
  }

  /* The TCP opt-in only removes this transport gate; shared dispatch still
   * applies the same capability and credential checks as the Unix transport. */
  if (!ds->allow_credentials && strcmp(interface_name, "net.signet.Credentials") == 0 &&
      (strcmp(method_name, "GetToken") == 0 || strcmp(method_name, "GetSession") == 0)) {
    g_dbus_method_invocation_return_dbus_error(invocation,
        "net.signet.Error.CredentialsOverTcpDisabled",
        "Credential secrets are disabled over plaintext D-Bus TCP");
    g_free(agent_id);
    return;
  }

  SignetDbusDispatchContext ctx = {
    .keys = ds->keys,
    .policy = ds->policy,
    .identity_policy = ds->identity_policy,
    .store = ds->store,
    .audit = ds->audit,
    .fido = ds->fido,
    .deny = ds->deny,
    .transport = "dbus_tcp",
    .session_jobs = &ds->session_jobs,
    .authenticated_pubkey = authenticated_pubkey,
  };
  signet_dbus_dispatch_authenticated(&ctx, agent_id, interface_name,
                                      method_name, parameters, invocation);
  g_free(authenticated_pubkey);
  g_free(agent_id);
}

/* ----------------------------- connection handling ------------------------ */

static const GDBusInterfaceVTable auth_vtable = {
  .method_call = signet_tcp_handle_auth,
};

static const GDBusInterfaceVTable signer_vtable = {
  .method_call = signet_tcp_handle_method,
};

static const GDBusInterfaceVTable credentials_vtable = {
  .method_call = signet_tcp_handle_method,
};

static const GDBusInterfaceVTable passkeys_vtable = {
  .method_call = signet_tcp_handle_method,
};

static void signet_tcp_on_closed(GDBusConnection *connection, gboolean remote,
                                  GError *error, gpointer data) {
  (void)remote; (void)error;
  SignetDbusTcpServer *ds = data;
  g_mutex_lock(&ds->mu);
  g_hash_table_remove(ds->conn_states, connection);
  g_mutex_unlock(&ds->mu);
}

/* SG-03: close peers that never complete Signet authentication. Runs on the
 * global default context; ds owns the source and removes it in server_stop. */
static gboolean
signet_tcp_pending_sweep(gpointer data) {
  SignetDbusTcpServer *ds = (SignetDbusTcpServer *)data;
  gint64 now = g_get_monotonic_time();
  GPtrArray *expired = NULL;

  g_mutex_lock(&ds->mu);
  GHashTableIter iter;
  gpointer key, value;
  g_hash_table_iter_init(&iter, ds->conn_states);
  while (g_hash_table_iter_next(&iter, &key, &value)) {
    TcpConnState *state = (TcpConnState *)value;
    if (!state->authenticated &&
        state->pending_since_us > 0 &&
        now - state->pending_since_us >= SIGNET_TCP_PENDING_TIMEOUT_US) {
      if (!expired) expired = g_ptr_array_new_with_free_func(g_object_unref);
      g_ptr_array_add(expired, g_object_ref(key));
    }
  }
  g_mutex_unlock(&ds->mu);

  if (expired) {
    for (guint i = 0; i < expired->len; i++)
      g_dbus_connection_close(expired->pdata[i], NULL, NULL, NULL);
    g_ptr_array_free(expired, TRUE);
  }
  return G_SOURCE_CONTINUE;
}

static gboolean
signet_tcp_on_new_connection(GDBusServer *server,
                              GDBusConnection *connection,
                              gpointer user_data) {
  (void)server;
  SignetDbusTcpServer *ds = (SignetDbusTcpServer *)user_data;
  GError *err = NULL;

  /* SG-03: reserve an admission slot BEFORE registering any object; refuse
   * past the cap instead of retaining the peer. Claiming a GDBusServer
   * connection does not retain it, so we keep the reference until closed. */
  g_mutex_lock(&ds->mu);
  if (g_hash_table_size(ds->conn_states) >= SIGNET_TCP_MAX_CONNECTIONS) {
    g_mutex_unlock(&ds->mu);
    return FALSE;
  }
  TcpConnState *state = g_new0(TcpConnState, 1);
  state->pending_since_us = g_get_monotonic_time();
  g_hash_table_insert(ds->conn_states, g_object_ref(connection), state);
  g_signal_connect(connection, "closed", G_CALLBACK(signet_tcp_on_closed), ds);
  g_mutex_unlock(&ds->mu);

  /* Register Auth interface. */
  GDBusInterfaceInfo *auth_iface = ds->node_info->interfaces[0];
  guint auth_id = g_dbus_connection_register_object(
      connection, SIGNET_TCP_OBJECT_PATH, auth_iface,
      &auth_vtable, ds, NULL, &err);
  if (auth_id == 0 && err) {
    g_warning("signet-tcp: failed to register Auth: %s", err->message);
    g_error_free(err);
    err = NULL;
  }

  /* Register Signer interface. */
  GDBusInterfaceInfo *signer_iface = ds->node_info->interfaces[1];
  g_dbus_connection_register_object(
      connection, SIGNET_TCP_OBJECT_PATH, signer_iface,
      &signer_vtable, ds, NULL, &err);
  if (err) { g_error_free(err); err = NULL; }

  /* Register Credentials interface. */
  GDBusInterfaceInfo *creds_iface = ds->node_info->interfaces[2];
  g_dbus_connection_register_object(
      connection, SIGNET_TCP_OBJECT_PATH, creds_iface,
      &credentials_vtable, ds, NULL, &err);
  if (err) { g_error_free(err); err = NULL; }

  /* Register Passkeys interface. */
  GDBusInterfaceInfo *passkeys_iface = ds->node_info->interfaces[3];
  g_dbus_connection_register_object(
      connection, SIGNET_TCP_OBJECT_PATH, passkeys_iface,
      &passkeys_vtable, ds, NULL, &err);
  if (err) { g_error_free(err); err = NULL; }

  return TRUE;
}

/* ------------------------------ public API -------------------------------- */

SignetDbusTcpServer *signet_dbus_tcp_server_new(const SignetDbusTcpServerConfig *cfg) {
  if (!cfg || !cfg->keys || !cfg->challenges)
    return NULL;  /* policy may be NULL (skips capability check) */

  SignetDbusTcpServer *ds = g_new0(SignetDbusTcpServer, 1);
  if (!ds) return NULL;

  ds->listen_address = g_strdup(cfg->listen_address
      ? cfg->listen_address : "tcp:host=127.0.0.1,port=47472");
  ds->allow_credentials = cfg->allow_credentials;
  ds->keys = cfg->keys;
  ds->policy = cfg->policy;
  ds->identity_policy = cfg->identity_policy;
  ds->store = cfg->store;
  ds->challenges = cfg->challenges;
  ds->audit = cfg->audit;
  ds->fido = cfg->fido;
  ds->deny = cfg->deny;
  ds->fleet = cfg->fleet;

  g_mutex_init(&ds->mu);
  ds->conn_states = g_hash_table_new_full(
      g_direct_hash, g_direct_equal, g_object_unref, tcp_conn_state_free);

  ds->node_info = g_dbus_node_info_new_for_xml(signet_tcp_introspection_xml, NULL);
  if (!ds->node_info) {
    g_hash_table_destroy(ds->conn_states);
    g_mutex_clear(&ds->mu);
    g_free(ds->listen_address);
    g_free(ds);
    return NULL;
  }

  return ds;
}

void signet_dbus_tcp_server_free(SignetDbusTcpServer *ds) {
  if (!ds) return;
  signet_dbus_tcp_server_stop(ds);
  if (ds->node_info) g_dbus_node_info_unref(ds->node_info);
  g_mutex_lock(&ds->mu);
  g_hash_table_destroy(ds->conn_states);
  g_mutex_unlock(&ds->mu);
  g_mutex_clear(&ds->mu);
  g_free(ds->listen_address);
  g_free(ds);
}

int signet_dbus_tcp_server_start(SignetDbusTcpServer *ds) {
  if (!ds) return -1;
  if (ds->server) return 0;

  /* Generate a random GUID for the server. */
  char *guid = g_dbus_generate_guid();
  GError *err = NULL;

  ds->server = g_dbus_server_new_sync(
      ds->listen_address,
      G_DBUS_SERVER_FLAGS_AUTHENTICATION_ALLOW_ANONYMOUS,
      guid,
      NULL, /* GDBusAuthObserver */
      NULL, /* GCancellable */
      &err);

  g_free(guid);

  if (!ds->server) {
    if (err) {
      g_warning("signet-tcp: failed to create server: %s", err->message);
      g_error_free(err);
    }
    return -1;
  }

  g_signal_connect(ds->server, "new-connection",
                   G_CALLBACK(signet_tcp_on_new_connection), ds);

  g_dbus_server_start(ds->server);

  /* SG-03: expire peers that never authenticate. */
  ds->sweep_source_id = g_timeout_add_seconds(SIGNET_TCP_SWEEP_INTERVAL_SEC,
                                              signet_tcp_pending_sweep, ds);
  return 0;
}

void signet_dbus_tcp_server_stop(SignetDbusTcpServer *ds) {
  if (!ds || !ds->server) return;
  if (ds->sweep_source_id) {
    g_source_remove(ds->sweep_source_id);
    ds->sweep_source_id = 0;
  }
  g_dbus_server_stop(ds->server);
  g_object_unref(ds->server);
  ds->server = NULL;
  signet_dbus_session_jobs_stop(&ds->session_jobs);
  g_mutex_lock(&ds->mu);
  GList *connections = g_hash_table_get_keys(ds->conn_states);
  for (GList *it = connections; it; it = it->next) g_object_ref(it->data);
  g_hash_table_remove_all(ds->conn_states);
  g_mutex_unlock(&ds->mu);
  for (GList *it = connections; it; it = it->next) {
    GDBusConnection *connection = it->data;
    g_signal_handlers_disconnect_by_data(connection, ds);
    g_dbus_connection_close_sync(connection, NULL, NULL);
    g_object_unref(connection);
  }
  g_list_free(connections);
}
