/* SPDX-License-Identifier: MIT
 *
 * dbus_common.c - Shared authenticated D-Bus Signer/Credentials dispatch.
 */

#include "dbus_common.h"

#include "signet/key_store.h"
#include "signet/capability.h"
#include "credential_access_internal.h"
#include "session_broker_internal.h"
#include "signet/store.h"
#include "signet/store_leases.h"
#include "signet/store_secrets.h"
#include "signet/audit_logger.h"
#ifdef SIGNET_ENABLE_PASSKEYS
#include "signet/fido.h"
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <glib.h>
#include <sodium.h>

#include <nostr-event.h>
#include <nostr-keys.h>
#include <nostr/nip04.h>
#include <nostr/nip44/nip44.h>

static int64_t signet_now_unix(void) {
  return (int64_t)time(NULL);
}

static void bytes_to_hex(const uint8_t *bytes, size_t len, char *out_hex) {
  for (size_t i = 0; i < len; i++)
    sprintf(out_hex + i * 2, "%02x", bytes[i]);
  out_hex[len * 2] = '\0';
}

static const char *transport_name(const SignetDbusDispatchContext *ctx) {
  return (ctx && ctx->transport) ? ctx->transport : "dbus";
}

static void audit_key_access(const SignetDbusDispatchContext *ctx,
                             const char *agent_id,
                             const char *method,
                             const char *decision,
                             const char *reason_code) {
  if (!ctx || !ctx->audit) return;
  char detail[96];
  snprintf(detail, sizeof(detail), "{\"transport\":\"%s\"}", transport_name(ctx));
  signet_audit_log_common(ctx->audit, SIGNET_AUDIT_EVENT_KEY_ACCESS,
      &(SignetAuditCommonFields){ .identity = agent_id, .method = method,
        .decision = decision, .reason_code = reason_code }, detail);
}

static void audit_sign_request(const SignetDbusDispatchContext *ctx,
                               const char *agent_id,
                               const char *method,
                               const char *detail_json) {
  if (!ctx || !ctx->audit) return;
  char detail[128];
  if (!detail_json) {
    snprintf(detail, sizeof(detail), "{\"transport\":\"%s\"}", transport_name(ctx));
    detail_json = detail;
  }
  signet_audit_log_common(ctx->audit, SIGNET_AUDIT_EVENT_SIGN_REQUEST,
      &(SignetAuditCommonFields){ .identity = agent_id, .method = method,
        .decision = "allow", .reason_code = "ok" }, detail_json);
}

static void handle_get_public_key(const SignetDbusDispatchContext *ctx,
                                  const char *agent_id,
                                  GDBusMethodInvocation *invocation) {
  char pubkey_hex[65];
  if (!signet_key_store_get_agent_pubkey(ctx->keys, agent_id,
                                         pubkey_hex, sizeof(pubkey_hex))) {
    audit_key_access(ctx, agent_id, "GetPublicKey", "error", "key_not_found");
    g_dbus_method_invocation_return_dbus_error(
        invocation, "net.signet.Error.NotFound", "Agent key not found");
    return;
  }

  audit_key_access(ctx, agent_id, "GetPublicKey", "allow", "ok");
  g_dbus_method_invocation_return_value(invocation,
      g_variant_new("(s)", pubkey_hex));
}

typedef struct {
  NostrEvent *event;
  const char *authenticated_pubkey; /* SG-01: proven session identity, or NULL */
} DbusSignWork;

static int sign_dbus_event(const uint8_t secret_key[32], void *user_data) {
  const DbusSignWork *work = user_data;
  char sk_hex[65];
  bytes_to_hex(secret_key, 32, sk_hex);
  int rc = -1;
  if (!work->authenticated_pubkey) {
    rc = nostr_event_sign(work->event, sk_hex);
  } else {
    /* SG-01 (security review 2026-11-29): the custody callback must verify the
     * key it was handed still matches the identity this session proved at
     * authentication time — checked inside custody, not before acquiring it,
     * so a management rotation cannot re-key an old session. */
    char *current = nostr_key_get_public(sk_hex);
    if (current && g_ascii_strcasecmp(current, work->authenticated_pubkey) == 0)
      rc = nostr_event_sign(work->event, sk_hex);
    free(current);
  }
  sodium_memzero(sk_hex, sizeof(sk_hex));
  return rc;
}

static void handle_sign_event(const SignetDbusDispatchContext *ctx,
                              const char *agent_id,
                              GVariant *parameters,
                              GDBusMethodInvocation *invocation) {
  const char *event_json = NULL;
  g_variant_get(parameters, "(&s)", &event_json);

  NostrEvent *ev = nostr_event_new();
  if (!ev || !nostr_event_deserialize_compact(ev, event_json, NULL)) {
    if (ev) nostr_event_free(ev);
    g_dbus_method_invocation_return_dbus_error(
        invocation, "net.signet.Error.BadRequest", "Invalid event JSON");
    return;
  }

  DbusSignWork work = {
    .event = ev,
    .authenticated_pubkey = ctx->authenticated_pubkey,
  };
  int sign_rc = signet_key_store_with_signing_key(ctx->keys, agent_id,
                                                  NULL, sign_dbus_event, &work);

  if (sign_rc != 0) {
    nostr_event_free(ev);
    if (ctx->authenticated_pubkey) {
      g_dbus_method_invocation_return_dbus_error(
          invocation, "net.signet.Error.Unauthenticated",
          "Identity key rotated; re-authenticate");
    } else {
      g_dbus_method_invocation_return_dbus_error(
          invocation, "net.signet.Error.Internal", "Signing failed");
    }
    return;
  }

  char *signed_json = nostr_event_serialize_compact(ev);
  nostr_event_free(ev);
  if (!signed_json) {
    g_dbus_method_invocation_return_dbus_error(
        invocation, "net.signet.Error.Internal", "Serialization failed");
    return;
  }

  audit_sign_request(ctx, agent_id, "SignEvent", NULL);
  g_dbus_method_invocation_return_value(invocation,
      g_variant_new("(s)", signed_json));
  free(signed_json);
}

static bool parse_algorithm(const char *algo,
                            bool *out_use_nip04,
                            bool *out_use_nip44,
                            GDBusMethodInvocation *invocation) {
  bool use_nip44 = (algo && strcmp(algo, "nip44") == 0);
  bool use_nip04 = (!algo || algo[0] == '\0' || strcmp(algo, "nip04") == 0);
  if (!use_nip04 && !use_nip44) {
    g_dbus_method_invocation_return_dbus_error(
        invocation, "net.signet.Error.BadRequest",
        "Unsupported algorithm; use 'nip04', 'nip44', or empty");
    return false;
  }
  *out_use_nip04 = use_nip04;
  *out_use_nip44 = use_nip44;
  return true;
}

static void handle_encrypt(const SignetDbusDispatchContext *ctx,
                           const char *agent_id,
                           GVariant *parameters,
                           GDBusMethodInvocation *invocation) {
  const char *plaintext = NULL, *peer_pubkey = NULL, *algo = NULL;
  g_variant_get(parameters, "(&s&s&s)", &plaintext, &peer_pubkey, &algo);

  bool use_nip04 = false, use_nip44 = false;
  if (!parse_algorithm(algo, &use_nip04, &use_nip44, invocation)) return;

  char *result_ct = NULL;
  if (signet_key_store_crypt_legacy(ctx->keys, agent_id,
          use_nip44 ? "nip44_encrypt" : "nip04_encrypt",
          peer_pubkey, plaintext, &result_ct) != 0) {
    g_dbus_method_invocation_return_dbus_error(
        invocation, "net.signet.Error.Internal", "Encryption denied or failed");
    return;
  }

  char audit_detail[128];
  snprintf(audit_detail, sizeof(audit_detail),
           "{\"transport\":\"%s\",\"algo\":\"%s\"}",
           transport_name(ctx), use_nip44 ? "nip44" : "nip04");
  audit_sign_request(ctx, agent_id, "Encrypt", audit_detail);
  g_dbus_method_invocation_return_value(invocation,
      g_variant_new("(s)", result_ct));
  free(result_ct);
}

static void handle_decrypt(const SignetDbusDispatchContext *ctx,
                           const char *agent_id,
                           GVariant *parameters,
                           GDBusMethodInvocation *invocation) {
  const char *ciphertext = NULL, *peer_pubkey = NULL, *algo = NULL;
  g_variant_get(parameters, "(&s&s&s)", &ciphertext, &peer_pubkey, &algo);

  bool use_nip04 = false, use_nip44 = false;
  if (!parse_algorithm(algo, &use_nip04, &use_nip44, invocation)) return;

  char *result_pt = NULL;
  if (signet_key_store_crypt_legacy(ctx->keys, agent_id,
          use_nip44 ? "nip44_decrypt" : "nip04_decrypt",
          peer_pubkey, ciphertext, &result_pt) != 0) {
    g_dbus_method_invocation_return_dbus_error(
        invocation, "net.signet.Error.Internal", "Decryption denied or failed");
    return;
  }

  char audit_detail[128];
  snprintf(audit_detail, sizeof(audit_detail),
           "{\"transport\":\"%s\",\"algo\":\"%s\"}",
           transport_name(ctx), use_nip44 ? "nip44" : "nip04");
  audit_sign_request(ctx, agent_id, "Decrypt", audit_detail);
  g_dbus_method_invocation_return_value(invocation,
      g_variant_new("(s)", result_pt));
  free(result_pt);
}

static SignetCredentialAccessContext credential_access_context(
    const SignetDbusDispatchContext *ctx) {
  return (SignetCredentialAccessContext){
    .store = ctx->store,
    .policy = ctx->policy,
    .identity_policy = ctx->identity_policy,
    .deny = ctx->deny,
    .logger = ctx->audit,
  };
}

static void reply_session(const SignetDbusDispatchContext *ctx, const char *agent_id,
                          GDBusMethodInvocation *invocation, SignetSessionStatus status,
                          SignetCredAccessStatus access, const SignetSessionResult *result) {
  if (status != SIGNET_SESSION_OK) {
    const char *code = "net.signet.Error.Internal";
    const char *message = "Session brokering failed";
    const char *decision = "error";
    const char *reason = "lease_or_audit_failed";
    if (status == SIGNET_SESSION_EXCHANGE_FAILED) {
      code = "net.signet.Error.SessionExchangeFailed";
      message = "Service session exchange failed";
      reason = "exchange_failed";
    } else if (status == SIGNET_SESSION_ACCESS_FAILED) {
      reason = signet_cred_access_reason(access);
      if (access != SIGNET_CRED_ACCESS_ERROR) {
        decision = "deny";
        if (access == SIGNET_CRED_ACCESS_NOT_FOUND) {
          code = "net.signet.Error.SessionEndpointNotBound";
          message = "No unique credential is bound to this service endpoint";
        } else {
          code = "net.signet.Error.CapabilityDenied";
          message = "Operation not permitted by policy";
        }
      }
    }
    audit_key_access(ctx, agent_id, "GetSession", decision, reason);
    g_dbus_method_invocation_return_dbus_error(invocation, code, message);
    return;
  }

  audit_key_access(ctx, agent_id, "GetSession", "allow", "ok");
  g_dbus_method_invocation_return_value(invocation,
      g_variant_new("(sx)", result->session_token, (gint64)result->expires_at));
}

/* Bound memory and threads per transport. No pending queue holds credentials. */
#define SIGNET_DBUS_MAX_SESSION_JOBS 2

typedef struct {
  GSList **jobs;
  SignetStore *store;
  SignetAuditLogger *audit;
  const char *transport;
  char *agent_id;
  GDBusMethodInvocation *invocation; /* method handler's owned reference */
  GCancellable *cancel;
  GMainContext *context;
  GSource *completion;
  GThread *thread;
  SignetCredentialAccessGrant grant;
  SignetSessionStatus status;
  SignetSessionResult result;
} SessionJob;

static void session_job_free(SessionJob *job) {
  g_source_destroy(job->completion);
  g_source_unref(job->completion);
  g_main_context_unref(job->context);
  g_object_unref(job->cancel);
  signet_credential_access_grant_clear(&job->grant);
  signet_session_result_clear(&job->result);
  g_free(job->agent_id);
  g_free(job);
}

static gboolean session_job_complete(gpointer data) {
  SessionJob *job = data;
  g_thread_join(job->thread);
  *job->jobs = g_slist_remove(*job->jobs, job);
  SignetDbusDispatchContext ctx = { .audit = job->audit, .transport = job->transport };
  reply_session(&ctx, job->agent_id, job->invocation, job->status,
                SIGNET_CRED_ACCESS_OK, &job->result);
  session_job_free(job);
  return G_SOURCE_REMOVE;
}

static gpointer session_job_run(gpointer data) {
  SessionJob *job = data;
  job->status = signet_session_broker_exchange(job->store, job->agent_id, job->transport,
      &job->grant, job->cancel, &job->result);
  g_source_attach(job->completion, job->context);
  return NULL;
}

void signet_dbus_session_jobs_stop(GSList **jobs) {
  for (GSList *it = *jobs; it; it = it->next) {
    SessionJob *job = it->data;
    g_cancellable_cancel(job->cancel);
  }
  for (GSList *it = *jobs; it; it = it->next) {
    SessionJob *job = it->data;
    g_thread_join(job->thread);
    /* The main loop may already have quit. Discard an undelivered result
     * rather than dispatching callbacks as the transport is torn down. */
    if (job->result.lease_id)
      (void)signet_store_revoke_lease(job->store, job->result.lease_id, signet_now_unix());
    SignetDbusDispatchContext ctx = { .audit = job->audit, .transport = job->transport };
    audit_key_access(&ctx, job->agent_id, "GetSession", "error", "transport_stopping");
    g_dbus_method_invocation_return_dbus_error(job->invocation,
        "net.signet.Error.SessionExchangeFailed", "Session transport is stopping");
    session_job_free(job);
  }
  g_clear_pointer(jobs, g_slist_free);
}

static void handle_get_session(const SignetDbusDispatchContext *ctx,
                               const char *agent_id,
                               GVariant *parameters,
                               GDBusMethodInvocation *invocation) {
  const char *service_url = NULL;
  g_variant_get(parameters, "(&s)", &service_url);
  if (!ctx->store || !ctx->session_jobs) {
    audit_key_access(ctx, agent_id, "GetSession", "error", "store_unavailable");
    g_dbus_method_invocation_return_dbus_error(invocation,
        "net.signet.Error.NotConfigured", "Session brokering is not configured");
    return;
  }

  SignetCredentialAccessContext acc = credential_access_context(ctx);
  SignetSessionRequest req = { .agent_id = agent_id, .service_url = service_url };
  SignetCredentialAccessGrant grant;
  SignetCredAccessStatus access = signet_session_broker_prepare(
      &acc, &req, transport_name(ctx), &grant);
  if (access != SIGNET_CRED_ACCESS_OK) {
    reply_session(ctx, agent_id, invocation, SIGNET_SESSION_ACCESS_FAILED, access, NULL);
    return;
  }
  if (g_slist_length(*ctx->session_jobs) >= SIGNET_DBUS_MAX_SESSION_JOBS) {
    signet_credential_access_grant_clear(&grant);
    audit_key_access(ctx, agent_id, "GetSession", "error", "session_exchange_busy");
    g_dbus_method_invocation_return_dbus_error(invocation,
        "net.signet.Error.SessionExchangeBusy", "Too many active session exchanges");
    return;
  }

  SessionJob *job = g_new0(SessionJob, 1);
  job->jobs = ctx->session_jobs;
  job->store = ctx->store;
  job->audit = ctx->audit;
  job->transport = transport_name(ctx);
  job->agent_id = g_strdup(agent_id);
  job->invocation = invocation;
  job->grant = grant;
  job->cancel = g_cancellable_new();
  GSource *dispatch = g_main_current_source();
  job->context = dispatch ? g_main_context_ref(g_source_get_context(dispatch))
                          : g_main_context_ref_thread_default();
  job->completion = g_idle_source_new();
  g_source_set_priority(job->completion, G_PRIORITY_DEFAULT);
  g_source_set_callback(job->completion, session_job_complete, job, NULL);
  job->thread = g_thread_try_new("signet-session", session_job_run, job, NULL);
  if (!job->thread) {
    audit_key_access(ctx, agent_id, "GetSession", "error", "session_worker_unavailable");
    g_dbus_method_invocation_return_dbus_error(invocation,
        "net.signet.Error.Internal", "Session exchange worker unavailable");
    session_job_free(job);
    return;
  }
  *job->jobs = g_slist_prepend(*job->jobs, job);
}

static void handle_get_token(const SignetDbusDispatchContext *ctx,
                             const char *agent_id,
                             GVariant *parameters,
                             GDBusMethodInvocation *invocation) {
  const char *cred_id = NULL;
  g_variant_get(parameters, "(&s)", &cred_id);

  if (!ctx->store) {
    g_dbus_method_invocation_return_dbus_error(
        invocation, "net.signet.Error.NotConfigured", "Store not available");
    return;
  }

  /* All token retrieval flows through the unified credential-access path:
   * deny-list precedence, explicit capability, owner-before-decrypt, type
   * deny rules, expiry/revocation, tracking lease, and a hash-chained audit
   * entry on every outcome. */
  SignetCredentialAccessContext acc = credential_access_context(ctx);
  SignetCredentialAccessRequest areq = {
    .agent_id = agent_id,
    .credential_id = cred_id,
    .capability = SIGNET_CAP_CREDENTIAL_GET_TOKEN,
    .transport = transport_name(ctx),
    .issue_lease = true,
    .lease_ttl_seconds = 3600,
  };
  SignetCredentialAccessGrant grant;
  SignetCredAccessStatus st = signet_credential_access_acquire(
      &acc, &areq, signet_now_unix(), &grant);

  if (st != SIGNET_CRED_ACCESS_OK) {
    /* Authorization errors are independent of the credential ID. Keep
     * credential-specific denials indistinguishable from a missing ID. */
    if (st == SIGNET_CRED_ACCESS_NO_CAPABILITY || st == SIGNET_CRED_ACCESS_RATE_LIMITED) {
      g_dbus_method_invocation_return_dbus_error(
          invocation, "net.signet.Error.CapabilityDenied", "Operation not permitted by policy");
    } else if (st == SIGNET_CRED_ACCESS_ERROR) {
      g_dbus_method_invocation_return_dbus_error(
          invocation, "net.signet.Error.Internal", "Credential access failed");
    } else {
      g_dbus_method_invocation_return_dbus_error(
          invocation, "net.signet.Error.NotFound", "Credential not found");
    }
    return;
  }

  int64_t expires_at = grant.lease_expires_at;
  char *token_hex = NULL;
  if (grant.record.payload && grant.record.payload_len > 0) {
    token_hex = g_malloc(grant.record.payload_len * 2 + 1);
    bytes_to_hex(grant.record.payload, grant.record.payload_len, token_hex);
  }

  g_dbus_method_invocation_return_value(invocation,
      g_variant_new("(sx)", token_hex ? token_hex : "", (gint64)expires_at));
  if (token_hex) {
    sodium_memzero(token_hex, strlen(token_hex));
    g_free(token_hex);
  }
  signet_credential_access_grant_clear(&grant);
}

#ifdef SIGNET_ENABLE_PASSKEYS
static bool authorize_passkey(const SignetDbusDispatchContext *ctx,
                              const char *agent_id, const char *method,
                              GDBusMethodInvocation *invocation) {
  if (!ctx->store) {
    g_dbus_method_invocation_return_dbus_error(invocation,
        "net.signet.Error.NotConfigured", "Passkeys require a configured store");
    return false;
  }
  SignetCredentialAccessContext acc = credential_access_context(ctx);
  SignetCredentialAccessRequest req = {
    .agent_id = agent_id,
    .capability = signet_method_to_capability(method),
  };
  if (!req.capability) {
    g_dbus_method_invocation_return_dbus_error(invocation,
        "net.signet.Error.UnknownMethod", "Unknown passkeys method");
    return false;
  }
  SignetCredAccessStatus st = signet_credential_access_authorize(&acc, &req, signet_now_unix());
  if (st == SIGNET_CRED_ACCESS_OK) return true;

  bool error = st == SIGNET_CRED_ACCESS_ERROR;
  audit_key_access(ctx, agent_id, method, error ? "error" : "deny",
                   signet_cred_access_reason(st));
  g_dbus_method_invocation_return_dbus_error(invocation,
      error ? "net.signet.Error.Internal" : "net.signet.Error.CapabilityDenied",
      error ? "Passkey authorization failed" : "Operation not permitted by policy");
  return false;
}

static void handle_passkey_error(GDBusMethodInvocation *invocation,
                                 SignetFidoStatus status,
                                 const SignetFidoError *err) {
  const char *name = "net.signet.Error.Internal";
  if (status == SIGNET_FIDO_ERR_NOT_CONFIGURED) name = "net.signet.Error.NotConfigured";
  else if (status == SIGNET_FIDO_ERR_BAD_REQUEST) name = "net.signet.Error.BadRequest";
  else if (status == SIGNET_FIDO_ERR_UNSUPPORTED_ALGORITHM) name = "net.signet.Error.UnsupportedAlgorithm";
  else if (status == SIGNET_FIDO_ERR_EXCLUDED) name = "net.signet.Error.ExcludedCredential";
  else if (status == SIGNET_FIDO_ERR_NOT_FOUND) name = "net.signet.Error.NotFound";
  else if (status == SIGNET_FIDO_ERR_UV_REQUIRED) name = "net.signet.Error.UserVerificationRequired";
  g_dbus_method_invocation_return_dbus_error(invocation, name,
      (err && err->reason) ? err->reason : signet_fido_status_string(status));
}

static void handle_passkey_get_info(const SignetDbusDispatchContext *ctx,
                                    const char *agent_id,
                                    GDBusMethodInvocation *invocation) {
  char *json = NULL;
  SignetFidoError ferr;
  SignetFidoStatus st = signet_fido_get_info_json(ctx ? ctx->fido : NULL,
                                                   agent_id, &json, &ferr);
  if (st != SIGNET_FIDO_OK) {
    handle_passkey_error(invocation, st, &ferr);
    return;
  }
  g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", json));
  g_free(json);
}

static void handle_passkey_make_credential(const SignetDbusDispatchContext *ctx,
                                           const char *agent_id,
                                           GVariant *parameters,
                                           GDBusMethodInvocation *invocation) {
  const char *request_json = NULL;
  g_variant_get(parameters, "(&s)", &request_json);
  char *json = NULL;
  SignetFidoError ferr;
  SignetFidoStatus st = signet_fido_make_credential_json(ctx ? ctx->fido : NULL,
                                                          agent_id, request_json,
                                                          &json, &ferr);
  if (st != SIGNET_FIDO_OK) {
    handle_passkey_error(invocation, st, &ferr);
    return;
  }
  g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", json));
  g_free(json);
}

static void handle_passkey_get_assertion(const SignetDbusDispatchContext *ctx,
                                         const char *agent_id,
                                         GVariant *parameters,
                                         GDBusMethodInvocation *invocation) {
  const char *request_json = NULL;
  g_variant_get(parameters, "(&s)", &request_json);
  char *json = NULL;
  SignetFidoError ferr;
  SignetFidoStatus st = signet_fido_get_assertion_json(ctx ? ctx->fido : NULL,
                                                        agent_id, request_json,
                                                        &json, &ferr);
  if (st != SIGNET_FIDO_OK) {
    handle_passkey_error(invocation, st, &ferr);
    return;
  }
  g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", json));
  g_free(json);
}

static void handle_passkey_export_credential(const SignetDbusDispatchContext *ctx,
                                             const char *agent_id,
                                             GVariant *parameters,
                                             GDBusMethodInvocation *invocation) {
  const char *request_json = NULL;
  g_variant_get(parameters, "(&s)", &request_json);
  char *json = NULL;
  SignetFidoError ferr;
  SignetFidoStatus st = signet_fido_export_credential_json(ctx ? ctx->fido : NULL,
                                                            agent_id, request_json,
                                                            &json, &ferr);
  if (st != SIGNET_FIDO_OK) {
    handle_passkey_error(invocation, st, &ferr);
    return;
  }
  g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", json));
  g_free(json);
}

static void handle_passkey_import_credential(const SignetDbusDispatchContext *ctx,
                                             const char *agent_id,
                                             GVariant *parameters,
                                             GDBusMethodInvocation *invocation) {
  const char *request_json = NULL;
  g_variant_get(parameters, "(&s)", &request_json);
  char *json = NULL;
  SignetFidoError ferr;
  SignetFidoStatus st = signet_fido_import_credential_json(ctx ? ctx->fido : NULL,
                                                            agent_id, request_json,
                                                            &json, &ferr);
  if (st != SIGNET_FIDO_OK) {
    handle_passkey_error(invocation, st, &ferr);
    return;
  }
  g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", json));
  g_free(json);
}

#else
static void handle_passkey_get_info(const SignetDbusDispatchContext *ctx,
                                    const char *agent_id,
                                    GDBusMethodInvocation *invocation) {
  (void)ctx;
  (void)agent_id;
  g_dbus_method_invocation_return_dbus_error(invocation,
      "net.signet.Error.NotConfigured", "Passkeys support not built");
}

static void handle_passkey_make_credential(const SignetDbusDispatchContext *ctx,
                                           const char *agent_id,
                                           GVariant *parameters,
                                           GDBusMethodInvocation *invocation) {
  (void)ctx;
  (void)agent_id;
  (void)parameters;
  g_dbus_method_invocation_return_dbus_error(invocation,
      "net.signet.Error.NotConfigured", "Passkeys support not built");
}

static void handle_passkey_get_assertion(const SignetDbusDispatchContext *ctx,
                                         const char *agent_id,
                                         GVariant *parameters,
                                         GDBusMethodInvocation *invocation) {
  (void)ctx;
  (void)agent_id;
  (void)parameters;
  g_dbus_method_invocation_return_dbus_error(invocation,
      "net.signet.Error.NotConfigured", "Passkeys support not built");
}

static void handle_passkey_export_credential(const SignetDbusDispatchContext *ctx,
                                             const char *agent_id,
                                             GVariant *parameters,
                                             GDBusMethodInvocation *invocation) {
  (void)ctx;
  (void)agent_id;
  (void)parameters;
  g_dbus_method_invocation_return_dbus_error(invocation,
      "net.signet.Error.NotConfigured", "Passkeys support not built");
}

static void handle_passkey_import_credential(const SignetDbusDispatchContext *ctx,
                                             const char *agent_id,
                                             GVariant *parameters,
                                             GDBusMethodInvocation *invocation) {
  (void)ctx;
  (void)agent_id;
  (void)parameters;
  g_dbus_method_invocation_return_dbus_error(invocation,
      "net.signet.Error.NotConfigured", "Passkeys support not built");
}
#endif

static void handle_list_credentials(const SignetDbusDispatchContext *ctx,
                                    const char *agent_id,
                                    GDBusMethodInvocation *invocation) {
  GVariantBuilder builder;
  g_variant_builder_init(&builder, G_VARIANT_TYPE("as"));

  if (ctx->store) {
    char **ids = NULL;
    char **labels = NULL;
    size_t count = 0;
    if (signet_store_list_secrets(ctx->store, agent_id, &ids, &labels, &count) == 0) {
      for (size_t i = 0; i < count; i++) {
        if (ids[i])
          g_variant_builder_add(&builder, "s", ids[i]);
      }
      signet_store_free_secret_list(ids, labels, count);
    }
  }

  g_dbus_method_invocation_return_value(invocation,
      g_variant_new("(as)", &builder));
}

void signet_dbus_dispatch_authenticated(const SignetDbusDispatchContext *ctx,
                                        const char *agent_id,
                                        const gchar *interface_name,
                                        const gchar *method_name,
                                        GVariant *parameters,
                                        GDBusMethodInvocation *invocation) {
  if (!ctx || !ctx->keys || !agent_id || !method_name || !interface_name) {
    g_dbus_method_invocation_return_dbus_error(
        invocation, "net.signet.Error.Internal", "Invalid dispatch context");
    return;
  }

  /* GetToken/GetSession authorize in their handlers, so the deny list runs
   * first and the rate bucket is charged just once. */
  bool credential_read = strcmp(interface_name, "net.signet.Credentials") == 0 &&
      (strcmp(method_name, "GetToken") == 0 || strcmp(method_name, "GetSession") == 0);
  bool passkey = strcmp(interface_name, "net.signet.Passkeys") == 0;
  bool passkey_authorizes = false;
#ifdef SIGNET_ENABLE_PASSKEYS
  passkey_authorizes = passkey;
#endif
  if (!credential_read && !passkey_authorizes && ctx->policy &&
      !signet_policy_evaluate(ctx->policy, agent_id, method_name, -1)) {
    g_dbus_method_invocation_return_dbus_error(
        invocation, "net.signet.Error.CapabilityDenied",
        "Operation not permitted by policy");
    return;
  }

  if (strcmp(interface_name, "net.signet.Signer") == 0) {
    if (strcmp(method_name, "GetPublicKey") == 0) {
      handle_get_public_key(ctx, agent_id, invocation);
    } else if (strcmp(method_name, "SignEvent") == 0) {
      handle_sign_event(ctx, agent_id, parameters, invocation);
    } else if (strcmp(method_name, "Encrypt") == 0) {
      handle_encrypt(ctx, agent_id, parameters, invocation);
    } else if (strcmp(method_name, "Decrypt") == 0) {
      handle_decrypt(ctx, agent_id, parameters, invocation);
    } else {
      g_dbus_method_invocation_return_dbus_error(
          invocation, "net.signet.Error.UnknownMethod", "Unknown signer method");
    }
  } else if (strcmp(interface_name, "net.signet.Credentials") == 0) {
    if (strcmp(method_name, "GetSession") == 0) {
      handle_get_session(ctx, agent_id, parameters, invocation);
    } else if (strcmp(method_name, "GetToken") == 0) {
      handle_get_token(ctx, agent_id, parameters, invocation);
    } else if (strcmp(method_name, "ListCredentials") == 0) {
      handle_list_credentials(ctx, agent_id, invocation);
    } else {
      g_dbus_method_invocation_return_dbus_error(
          invocation, "net.signet.Error.UnknownMethod", "Unknown credentials method");
    }
  } else if (passkey) {
#ifdef SIGNET_ENABLE_PASSKEYS
    if (!authorize_passkey(ctx, agent_id, method_name, invocation)) return;
#endif
    if (strcmp(method_name, "GetInfo") == 0) {
      handle_passkey_get_info(ctx, agent_id, invocation);
    } else if (strcmp(method_name, "MakeCredential") == 0) {
      handle_passkey_make_credential(ctx, agent_id, parameters, invocation);
    } else if (strcmp(method_name, "GetAssertion") == 0) {
      handle_passkey_get_assertion(ctx, agent_id, parameters, invocation);
    } else if (strcmp(method_name, "ExportCredential") == 0) {
      handle_passkey_export_credential(ctx, agent_id, parameters, invocation);
    } else if (strcmp(method_name, "ImportCredential") == 0) {
      handle_passkey_import_credential(ctx, agent_id, parameters, invocation);
    } else {
      g_dbus_method_invocation_return_dbus_error(
          invocation, "net.signet.Error.UnknownMethod", "Unknown passkeys method");
    }
  } else {
    g_dbus_method_invocation_return_dbus_error(
        invocation, "net.signet.Error.UnknownInterface", "Unknown interface");
  }
}
