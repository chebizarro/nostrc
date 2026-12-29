/* SPDX-License-Identifier: MIT
 *
 * nip46_server.c - NIP-46 request handling using libnostr/nips library calls.
 *
 * This module is an orchestration layer:
 * - Replay protection via SignetReplayCache
 * - NIP-44 v2 encrypt/decrypt for outer transport layer
 * - Policy gating via SignetPolicyEngine
 * - Event signing via libnostr NostrEvent + nostr_event_sign()
 * - NIP-46 message parse/build via nips/nip46 library
 * - Audit logging (JSONL) without secret material
 *
 * All crypto primitives delegate to monorepo libraries — no hand-rolled
 * BIP340, ECDH, AES, or event serialization in this file.
 */

#include "signet/nip46_server.h"
#include "signet/cascadia.h"
#include "signet/health_server.h"  /* g_signet_metrics */

#include "signet/relay_pool.h"
#include "signet/policy_engine.h"
#include "signet/policy_store.h"
#include "signet/key_store.h"
#include "key_store_private.h" /* cache-only NIP-46 client bindings */
#include "signet/store.h"      /* persistent NIP-46 client bindings */
#include "signet/revocation.h" /* live deny list (suspension precedence) */
#include "replay_cache_private.h"
#include "signet/audit_logger.h"
#include "signet/util.h"
#ifdef SIGNET_ENABLE_PASSKEYS
#include "signet/fido.h"
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <glib.h>
#include <json-glib/json-glib.h>
#include <sodium.h>

/* libnostr */
#include <nostr-event.h>
#include "relay_pool_private.h"
#include <nostr-keys.h>
#include <secure_buf.h>
#include "secret_json.h"
#include "nip46_server_test_hooks.h"

/* NIP modules */
#include <nostr/nip04.h>
#include <nostr/nip44/nip44.h>
#include <nostr/nip46/nip46_msg.h>
#include <nostr/nip46/nip46_types.h>

#define SIGNET_NIP46_KIND_CIPHERTEXT NOSTR_EVENT_KIND_NIP46

/* ------------------------------ small helpers ----------------------------- */

static void signet_memzero(void *p, size_t n) {
  if (p && n) secure_wipe(p, n);
}

static char *signet_json_quote_string(const char *s) {
  if (!s) return NULL;

  JsonBuilder *b = json_builder_new();
  if (!b) return NULL;

  json_builder_begin_array(b);
  json_builder_add_string_value(b, s);
  json_builder_end_array(b);

  JsonGenerator *g = json_generator_new();
  if (!g) {
    signet_secret_json_builder_unref(b);
    return NULL;
  }

  JsonNode *root = json_builder_get_root(b);
  json_generator_set_root(g, root);
  json_generator_set_pretty(g, FALSE);
  char *array_json = json_generator_to_data(g, NULL);

  signet_secret_json_node_unref(root);
  signet_secret_json_generator_unref(g);
  signet_secret_json_builder_unref(b);

  if (!array_json) return NULL;

  size_t len = strlen(array_json);
  if (len < 4) {
    signet_secret_gfree(array_json);
    return NULL;
  }

  char *quoted = g_strndup(array_json + 1, len - 2);
  signet_secret_gfree(array_json);
  return quoted;
}

static void signet_bytes32_to_hex(const uint8_t in[32], char out_hex[65]) {
  for (int i = 0; i < 32; i++) {
    sprintf(out_hex + (i * 2), "%02x", in[i]);
  }
  out_hex[64] = '\0';
}

/* ------------------------------ audit helper ------------------------------ */

static void signet_audit_nip46(SignetAuditLogger *audit,
                               int64_t now,
                               const char *identity,
                               const char *client_pubkey_hex,
                               const char *outer_event_id_hex,
                               const char *request_id,
                               const char *method,
                               int event_kind,
                               const char *decision,
                               const char *reason_code,
                               const char *status,
                               const char *code) {
  if (!audit) return;

  JsonBuilder *b = json_builder_new();
  if (!b) return;

  json_builder_begin_object(b);

  json_builder_set_member_name(b, "ts");
  json_builder_add_int_value(b, (gint64)now);

  json_builder_set_member_name(b, "component");
  json_builder_add_string_value(b, "nip46");

  if (identity) {
    json_builder_set_member_name(b, "identity");
    json_builder_add_string_value(b, identity);
  }
  if (client_pubkey_hex && client_pubkey_hex[0]) {
    json_builder_set_member_name(b, "client_pubkey");
    json_builder_add_string_value(b, client_pubkey_hex);
  }
  if (outer_event_id_hex && outer_event_id_hex[0]) {
    json_builder_set_member_name(b, "outer_event_id");
    json_builder_add_string_value(b, outer_event_id_hex);
  }
  if (request_id && request_id[0]) {
    json_builder_set_member_name(b, "request_id");
    json_builder_add_string_value(b, request_id);
  }
  if (method) {
    json_builder_set_member_name(b, "method");
    json_builder_add_string_value(b, method);
  }
  if (event_kind >= 0) {
    json_builder_set_member_name(b, "event_kind");
    json_builder_add_int_value(b, (gint64)event_kind);
  }
  if (decision) {
    json_builder_set_member_name(b, "decision");
    json_builder_add_string_value(b, decision);
  }
  if (reason_code) {
    json_builder_set_member_name(b, "reason_code");
    json_builder_add_string_value(b, reason_code);
  }
  if (status) {
    json_builder_set_member_name(b, "status");
    json_builder_add_string_value(b, status);
  }
  if (code) {
    json_builder_set_member_name(b, "code");
    json_builder_add_string_value(b, code);
  }

  json_builder_end_object(b);

  JsonGenerator *g = json_generator_new();
  if (!g) { signet_secret_json_builder_unref(b); return; }

  JsonNode *root = json_builder_get_root(b);
  json_generator_set_root(g, root);
  json_generator_set_pretty(g, FALSE);
  char *json = json_generator_to_data(g, NULL);

  signet_secret_json_node_unref(root);
  signet_secret_json_generator_unref(g);
  signet_secret_json_builder_unref(b);

  if (json) {
    (void)signet_audit_log_json(audit, SIGNET_AUDIT_EVENT_SIGN_REQUEST, json);
    g_free(json);
  }
}

/* -------------------- extract event kind from JSON ----------------------- */

static bool signet_json_event_extract_kind(const char *event_json, int *out_kind) {
  if (out_kind) *out_kind = -1;
  if (!event_json || !out_kind) return false;
  NostrEvent *evt = nostr_event_new();
  if (!evt) return false;
  bool ok = nostr_event_deserialize_compact(evt, event_json, NULL);
  if (ok) *out_kind = nostr_event_get_kind(evt);
  nostr_event_free(evt);
  return ok;
}

/* -------------------- sign event using libnostr NostrEvent --------------- */

static char *signet_sign_event_json_with_seckey(const char *seckey_hex,
                                                const char *event_json,
                                                char **out_err) {
  if (out_err) *out_err = NULL;
  if (!seckey_hex || !event_json) {
    if (out_err) *out_err = g_strdup("internal error");
    return NULL;
  }

  /* Parse the unsigned event JSON */
  NostrEvent *evt = nostr_event_new();
  if (!evt) {
    if (out_err) *out_err = g_strdup("OOM");
    return NULL;
  }

  /* Deserialize from the JSON provided by the client */
  if (!nostr_event_deserialize_compact(evt, event_json, NULL)) {
    if (out_err) *out_err = g_strdup("invalid event JSON");
    nostr_event_free(evt);
    return NULL;
  }

  /* Sign the event — this computes id, sets pubkey from sk, and produces sig */
  int sign_rc = nostr_event_sign(evt, seckey_hex);
  if (sign_rc != 0) {
    if (out_err) *out_err = g_strdup("event signing failed");
    nostr_event_free(evt);
    return NULL;
  }

  /* Serialize the signed event back to JSON */
  char *signed_json = nostr_event_serialize_compact(evt);
  nostr_event_free(evt);

  if (!signed_json) {
    if (out_err) *out_err = g_strdup("failed to serialize signed event");
    return NULL;
  }

  return signed_json; /* caller frees with free() */
}

typedef struct {
  const char *event_json;
  char *signed_json;
} SignetCustodyEvent;

static int signet_custody_sign_event(const uint8_t secret_key[32], void *user_data) {
  SignetCustodyEvent *work = user_data;
  char sk_hex[65];
  signet_bytes32_to_hex(secret_key, sk_hex);
  work->signed_json = signet_sign_event_json_with_seckey(sk_hex,
                                                         work->event_json, NULL);
  signet_memzero(sk_hex, sizeof(sk_hex));
  return work->signed_json ? 0 : -1;
}

/* ------------- build + sign outer response event using NostrEvent --------- */

static char *signet_build_outer_response_event_json(const char *remote_signer_seckey_hex,
                                                    const char *client_pubkey_hex,
                                                    const char *request_outer_event_id_hex,
                                                    int64_t now,
                                                    const char *encrypted_content,
                                                    char **out_err) {
  if (out_err) *out_err = NULL;
  if (!remote_signer_seckey_hex || !client_pubkey_hex || !encrypted_content) {
    if (out_err) *out_err = g_strdup("internal error");
    return NULL;
  }

  NostrEvent *evt = nostr_event_new();
  if (!evt) {
    if (out_err) *out_err = g_strdup("OOM");
    return NULL;
  }

  nostr_event_set_kind(evt, SIGNET_NIP46_KIND_CIPHERTEXT);
  nostr_event_set_created_at(evt, now);
  nostr_event_set_content(evt, encrypted_content);

  /* Add tags: ["p", client_pubkey] and optionally ["e", request_event_id] */
  NostrTags *tags = nostr_tags_new(0);
  if (tags) {
    NostrTag *p_tag = nostr_tag_new("p", client_pubkey_hex, NULL);
    if (p_tag) {
      nostr_tags_append(tags, p_tag);
    }

    if (request_outer_event_id_hex && request_outer_event_id_hex[0]) {
      NostrTag *e_tag = nostr_tag_new("e", request_outer_event_id_hex, NULL);
      if (e_tag) {
        nostr_tags_append(tags, e_tag);
      }
    }
    nostr_event_set_tags(evt, tags);
  }

  /* Sign — this computes id, derives pubkey, and produces sig */
  int rc = nostr_event_sign(evt, remote_signer_seckey_hex);
  if (rc != 0) {
    if (out_err) *out_err = g_strdup("failed to sign response event");
    nostr_event_free(evt);
    return NULL;
  }

  char *json = nostr_event_serialize_compact(evt);
  nostr_event_free(evt);

  if (!json) {
    if (out_err) *out_err = g_strdup("failed to serialize response event");
    return NULL;
  }

  return json; /* caller frees with free() */
}

/* ------------------------- NIP-46 client bindings ------------------------ */

/* Resolve @client_pubkey_hex to the agent it is paired with: the persistent
 * binding table when a store is open, otherwise the key store's in-process
 * (cache-only) bindings. Same contract as signet_store_lookup_client_binding:
 * 0 = bound (*out_agent_id set), 1 = not bound, -1 = error. */
static int signet_nip46_lookup_binding(SignetKeyStore *keys,
                                       const char *client_pubkey_hex,
                                       int64_t now,
                                       char **out_agent_id,
                                       char **out_bound_secret_hash,
                                       uint64_t *out_generation) {
  if (out_generation) *out_generation = 0;
  SignetStore *st = signet_key_store_get_store(keys);
  if (st)
    return signet_store_lookup_client_binding(st, client_pubkey_hex, now,
                                              out_agent_id, out_bound_secret_hash);
  return signet_key_store_ephemeral_lookup_client(keys, client_pubkey_hex,
                                                  out_agent_id, out_bound_secret_hash,
                                                  out_generation);
}

/* NIP-46 logout: end @client_pubkey_hex's session on whichever backend
 * holds it. 0 removed, 1 nothing to remove, -1 error. */
static int signet_nip46_unbind_client(SignetKeyStore *keys,
                                      const char *client_pubkey_hex,
                                      int64_t now) {
  SignetStore *st = signet_key_store_get_store(keys);
  if (st) return signet_store_revoke_client(st, client_pubkey_hex, now);
  return signet_key_store_ephemeral_unbind_client(keys, client_pubkey_hex);
}

/* switch_relays result: the relays this signer listens on, as a JSON array. */
static char *signet_nip46_relay_list_json(SignetRelayPool *relays) {
  JsonBuilder *b = json_builder_new();
  json_builder_begin_array(b);
  size_t n_urls = 0;
  const char *const *urls = relays ? signet_relay_pool_get_urls(relays, &n_urls) : NULL;
  for (size_t i = 0; urls && i < n_urls; i++)
    if (urls[i] && urls[i][0]) json_builder_add_string_value(b, urls[i]);
  json_builder_end_array(b);
  JsonNode *root = json_builder_get_root(b);
  JsonGenerator *g = json_generator_new();
  json_generator_set_root(g, root);
  char *json = json_generator_to_data(g, NULL);
  json_node_unref(root);
  g_object_unref(g);
  g_object_unref(b);
  return json;
}

/* ------------------------------ server object ----------------------------- */

struct SignetNip46Server {
  SignetRelayPool *relays;
  SignetPolicyEngine *policy;
  SignetKeyStore *keys;
  SignetReplayCache *replay;
  SignetReplayCache *replay_unpaired; /* SG-02: hard-capped budget for senders
                                         with no active binding (may be NULL) */
  SignetAuditLogger *audit;
  struct SignetFidoService *fido;

  char *identity;
#ifdef SIGNET_ENABLE_TEST_HOOKS
  void (*after_binding_hook)(void *);
  void *after_binding_data;
  SignetNip46OutgoingEventHook outgoing_event_hook;
  void *outgoing_event_data;
#endif
  SignetDenyList *deny; /* live deny list (owned by daemon) */
};

#ifdef SIGNET_ENABLE_TEST_HOOKS
void signet_nip46_server_set_after_binding_hook(SignetNip46Server *s,
                                                 void (*hook)(void *), void *data) {
  if (!s) return;
  s->after_binding_hook = hook;
  s->after_binding_data = data;
}

void signet_nip46_server_set_outgoing_event_hook(SignetNip46Server *s,
    SignetNip46OutgoingEventHook hook, void *data) {
  if (!s) return;
  s->outgoing_event_hook = hook;
  s->outgoing_event_data = data;
}
#endif

static void signet_nip46_publish_cas_audit(SignetNip46Server *s,
                                          const char *signer_sk_hex,
                                          const char *agent_id,
                                          int64_t now) {
  if (!s->relays || !signer_sk_hex) return;
  NostrEvent *evt = nostr_event_new();
  if (!evt) return;
  nostr_event_set_kind(evt, CAS_AUDIT);
  nostr_event_set_created_at(evt, now);
  g_autoptr(JsonBuilder) b = json_builder_new();
  json_builder_begin_object(b);
  json_builder_set_member_name(b, "domain");
  json_builder_add_string_value(b, "signet");
  json_builder_set_member_name(b, "type");
  json_builder_add_string_value(b, "sign");
  json_builder_set_member_name(b, "agent");
  json_builder_add_string_value(b, agent_id ? agent_id : "");
  json_builder_set_member_name(b, "status");
  json_builder_add_string_value(b, "ok");
  json_builder_end_object(b);
  g_autoptr(JsonNode) root = json_builder_get_root(b);
  g_autofree char *content = json_to_string(root, FALSE);
  nostr_event_set_content(evt, content ? content : "{}");
  NostrTags *tags = nostr_tags_new(0);
  if (tags) {
    NostrTag *domain = nostr_tag_new("domain", "signet", NULL);
    NostrTag *type = nostr_tag_new("type", "sign", NULL);
    if (domain) nostr_tags_append(tags, domain);
    if (type) nostr_tags_append(tags, type);
    if (agent_id) { NostrTag *agent = nostr_tag_new("agent", agent_id, NULL); if (agent) nostr_tags_append(tags, agent); }
    nostr_event_set_tags(evt, tags);
  }
  if (nostr_event_sign(evt, signer_sk_hex) == 0) {
    char *json = nostr_event_serialize_compact(evt);
    if (json) {
#ifdef SIGNET_ENABLE_TEST_HOOKS
      if (s->outgoing_event_hook) s->outgoing_event_hook(s->outgoing_event_data, json);
#endif
      (void)signet_relay_pool_publish_tracked(s->relays, json,
                                              SIGNET_PUBLISH_CAS_AUDIT, false);
      free(json);
    }
  }
  nostr_event_free(evt);
}

void signet_nip46_server_set_deny_list(SignetNip46Server *s,
                                       struct SignetDenyList *deny) {
  if (!s) return;
  s->deny = deny;
}

/* SG-02 (security review 2026-11-29): install a separate hard-capped replay
 * budget for senders without an active binding, so junk envelopes cannot
 * exhaust the bound-client cache. The cache is owned by the caller. */
void signet_nip46_server_set_unpaired_replay_cache(SignetNip46Server *s,
                                                   SignetReplayCache *cache) {
  if (!s) return;
  s->replay_unpaired = cache;
}

SignetNip46Server *signet_nip46_server_new(SignetRelayPool *relays,
                                           SignetPolicyEngine *policy,
                                           SignetKeyStore *keys,
                                           SignetReplayCache *replay,
                                           SignetAuditLogger *audit,
                                           const SignetNip46ServerConfig *cfg) {
  if (!cfg || !cfg->identity) return NULL;

  SignetNip46Server *s = (SignetNip46Server *)calloc(1, sizeof(*s));
  if (!s) return NULL;

  s->relays = relays;
  s->policy = policy;
  s->keys = keys;
  s->replay = replay;
  s->audit = audit;
  s->fido = cfg->fido;

  s->identity = g_strdup(cfg->identity);
  if (!s->identity) {
    free(s);
    return NULL;
  }

  return s;
}

void signet_nip46_server_free(SignetNip46Server *s) {
  if (!s) return;
  g_free(s->identity);
  free(s);
}

#ifdef SIGNET_ENABLE_PASSKEYS
typedef struct {
  SignetNip46Server *server;
  const char *agent_id;
  const char *method;
  const char *payload;
  char *json;
  SignetFidoError error;
  SignetFidoStatus status;
} SignetFidoBoundWork;

static int signet_nip46_fido_bound_call(void *data) {
  SignetFidoBoundWork *w = data;
  if (strcmp(w->method, "webauthn_get_info") == 0)
    w->status = signet_fido_get_info_json(w->server->fido, w->agent_id, &w->json, &w->error);
  else if (strcmp(w->method, "webauthn_make_credential") == 0)
    w->status = signet_fido_make_credential_json(w->server->fido, w->agent_id,
                                                  w->payload, &w->json, &w->error);
  else if (strcmp(w->method, "webauthn_get_assertion") == 0)
    w->status = signet_fido_get_assertion_json(w->server->fido, w->agent_id,
                                                w->payload, &w->json, &w->error);
  else if (strcmp(w->method, "webauthn_export") == 0)
    w->status = signet_fido_export_credential_json(w->server->fido, w->agent_id,
                                                    w->payload, &w->json, &w->error);
  else
    w->status = signet_fido_import_credential_json(w->server->fido, w->agent_id,
                                                    w->payload, &w->json, &w->error);
  return 0;
}
#endif

typedef struct {
  SignetNip46Server *server;
  const char *client;
  int64_t now;
  SignetPolicyResult *policy;
  bool *policy_ok;
  const char **code;
  char **error;
  SignetReplayCache *durable_budget;
  const char *event_id;
  int64_t created_at;
  SignetReplayResult *replay_result;
  bool *grant_perms;  /* out (may be NULL): connect_perms = pairing at admission */
} SignetConnectAdmission;

/* The backend supplies the resolved identity, without spending its secret.
 * Never re-enter the key store here: its pairing lock is held. */
/* A client may name the permissions it needs in its connect (NIP-46
 * params[2]). On the connect that consumed a pairing secret they are granted
 * where the identity's policy says connect_perms = "pairing"; whatever the
 * policy still does not allow is recorded once, so an operator can add all of
 * it in one step instead of meeting one refusal at a time. */
static void signet_nip46_apply_connect_perms(SignetNip46Server *s,
                                             const char *agent_id,
                                             const char *client_pubkey_hex,
                                             const SignetConnectPerms *perms,
                                             bool paired_now, int64_t now) {
  struct SignetPolicyStore *store = s->policy ? signet_policy_engine_get_store(s->policy) : NULL;
  if (!store || !agent_id || !client_pubkey_hex || !perms) return;

  int granted = 0;
  g_autofree char *persist_error = NULL;
  if (paired_now) {
    granted = signet_policy_store_grant_connect_perms(store, agent_id, perms, &persist_error);
  }
  g_autofree char *missing = signet_policy_store_connect_perms_missing(
      store, agent_id, client_pubkey_hex, perms, now);
  if (granted <= 0 && !missing && !persist_error) return;

  if (missing) {
    g_warning("[signetd] nip46 connect: %s asked for permissions its policy does not allow: %s",
              agent_id, missing);
  }
  if (persist_error) {
    g_warning("[signetd] nip46 connect: %s: %s", agent_id, persist_error);
  }
  if (!s->audit) return;

  JsonBuilder *b = json_builder_new();
  if (!b) return;
  json_builder_begin_object(b);
  json_builder_set_member_name(b, "event");
  json_builder_add_string_value(b, "connect_perms");
  json_builder_set_member_name(b, "identity");
  json_builder_add_string_value(b, agent_id);
  if (client_pubkey_hex) {
    json_builder_set_member_name(b, "client_pubkey");
    json_builder_add_string_value(b, client_pubkey_hex);
  }
  json_builder_set_member_name(b, "granted");
  json_builder_add_int_value(b, granted > 0 ? granted : 0);
  if (missing) {
    json_builder_set_member_name(b, "not_allowed");
    json_builder_add_string_value(b, missing);
  }
  json_builder_end_object(b);
  JsonGenerator *g = json_generator_new();
  JsonNode *root = json_builder_get_root(b);
  if (g && root) {
    json_generator_set_root(g, root);
    g_autofree char *json = json_generator_to_data(g, NULL);
    if (json) (void)signet_audit_log_json(s->audit, SIGNET_AUDIT_EVENT_POLICY_DECISION, json);
  }
  if (root) json_node_unref(root);
  if (g) g_object_unref(g);
  g_object_unref(b);
}

static bool signet_nip46_admit_connect(const char *agent_id,
                                       const char *agent_pubkey, void *data) {
  SignetConnectAdmission *w = data;
  if (!agent_pubkey || strlen(agent_pubkey) != 64) {
    *w->code = "auth_failed";
    *w->error = g_strdup("agent identity unavailable");
    return false;
  }
  if (w->server->deny && signet_deny_list_contains(w->server->deny, agent_pubkey)) {
    *w->code = "deny_listed";
    *w->error = g_strdup("agent identity is deny-listed");
    return false;
  }
  *w->policy_ok = w->server->policy && signet_policy_engine_eval(
      w->server->policy, agent_id, w->client, "connect", -1, w->now, w->policy);
  if (!*w->policy_ok || w->policy->decision != SIGNET_POLICY_DECISION_ALLOW) {
    *w->code = !*w->policy_ok ? "policy_error" : "policy_denied";
    *w->error = g_strdup(w->policy->reason_code ? w->policy->reason_code : "denied");
    return false;
  }
  /* The opt-in that authorizes a grant is the one in force when the pairing
   * was admitted, not one set between admission and the grant. */
  if (w->grant_perms) {
    *w->grant_perms = signet_policy_store_grants_connect_perms(
        signet_policy_engine_get_store(w->server->policy), agent_id);
  }
  if (w->durable_budget) {
    *w->replay_result = signet_replay_mark_in_connect_tx(w->durable_budget,
        w->client, w->event_id, w->created_at, w->now);
    if (*w->replay_result != SIGNET_REPLAY_OK) return false;
  }
  return true;
}

/* Minimum shape for the execution paths below. Rejected methods and missing
 * parameters must not spend persistent replay quota. Backend-dependent
 * validation still belongs to the operation, after the durable commit. */
static const char *nip46_admission_error(const char *method, size_t n_params) {
  static const struct { const char *method; size_t min_params; } methods[] = {
    {"connect", 1}, {"ping", 0}, {"get_public_key", 0}, {"sign_event", 1},
    {"nip04_encrypt", 2}, {"nip04_decrypt", 2}, {"nip44_encrypt", 2},
    {"nip44_decrypt", 2}, {"nip44_encrypt_b64", 2}, {"nip44_decrypt_b64", 2},
    {"switch_relays", 0}, {"logout", 0}, {"get_relays", 0},
    {"webauthn_get_info", 0}, {"webauthn_make_credential", 1},
    {"webauthn_get_assertion", 1}, {"webauthn_export", 1}, {"webauthn_import", 1},
  };
  for (size_t i = 0; i < G_N_ELEMENTS(methods); ++i) {
    if (strcmp(method, methods[i].method) != 0) continue;
#ifndef SIGNET_ENABLE_PASSKEYS
    if (g_str_has_prefix(method, "webauthn_")) return "not_configured";
#endif
    return n_params < methods[i].min_params ? "invalid_params" : NULL;
  }
  return "unsupported_method";
}

/* ----------------------------- handle_event ------------------------------- */

bool signet_nip46_server_handle_event(SignetNip46Server *s,
                                      const char *remote_signer_pubkey_hex,
                                      const char *remote_signer_secret_key_hex,
                                      const char *client_pubkey_hex,
                                      const char *ciphertext,
                                      int64_t created_at,
                                      const char *event_id_hex,
                                      int64_t now) {
  if (!s) return false;
  if (!remote_signer_pubkey_hex || !remote_signer_secret_key_hex ||
      !client_pubkey_hex || !ciphertext) return false;

  /* Classify by active binding (a cheap store/cache read, no crypto);
   * senders without one charge the separate unpaired budget, never the
   * bound-client cache. Lookup errors charge the smaller unpaired budget. */
  /* The store lookup reports an error when it has nowhere to put the agent
   * id, so it must be given one: passing NULL here charged every sender,
   * bound or not, to the unpaired budget and its 64-per-sender cap. */
  char *bound_agent_id = NULL;
  int bound = s->keys
    ? signet_nip46_lookup_binding(s->keys, client_pubkey_hex, now, &bound_agent_id, NULL, NULL)
    : 1;
  g_free(bound_agent_id);
  SignetReplayCache *budget = (bound == 0)
    ? s->replay
    : (s->replay_unpaired ? s->replay_unpaired : s->replay);
  /* Preserve the RAM-only early anti-amplification guard. The durable check
   * here is read-only: junk must not consume persistent capacity. */
  bool durable = signet_replay_is_durable(budget);
  SignetReplayResult rr = durable
    ? signet_replay_check(budget, event_id_hex, created_at, now)
    : signet_replay_check_and_mark_scoped(budget, client_pubkey_hex,
                                          event_id_hex, created_at, now);

  /* 2) Decrypt request content (NIP-44 v2) */
  char *plain = NULL;
  size_t plain_len = 0;
  char *dec_err = NULL;
  bool dec_ok = false;
  if (rr == SIGNET_REPLAY_OK) {
    uint8_t sk[32], pk[32];
    if (signet_hex_to_bytes32(remote_signer_secret_key_hex, sk) &&
        signet_hex_to_bytes32(client_pubkey_hex, pk)) {
      uint8_t *pt = NULL;
      size_t pt_len = 0;
      int rc = nostr_nip44_decrypt_v2(sk, pk, ciphertext, &pt, &pt_len);
      signet_memzero(sk, 32);
      if (rc == 0 && pt && pt_len > 0 && pt_len <= 64u * 1024u &&
          memchr(pt, '\0', pt_len) == NULL) {
        /* Verify the complete decrypted byte span before C-string parsing. */
        plain = (char *)malloc(pt_len + 1);
        if (plain) {
          memcpy(plain, pt, pt_len);
          plain[pt_len] = '\0';
          plain_len = pt_len;
          dec_ok = true;
        }
      }
      if (pt) { signet_memzero(pt, pt_len); free(pt); }
    } else {
      dec_err = g_strdup("invalid key hex");
    }
  }

  /* 3) Parse NIP-46 request using library */
  NostrNip46Request req;
  memset(&req, 0, sizeof(req));
  bool parse_ok = false;
  if (dec_ok) {
    parse_ok = (nostr_nip46_request_parse(plain, &req) == 0);
  }

  const char *method = parse_ok ? req.method : NULL;
  const char *req_id = parse_ok ? req.id : NULL;

  /* Determine event_kind for policy checks (only meaningful for sign_event) */
  int event_kind = -1;
  bool event_kind_ok = true;
  if (parse_ok && method && strcmp(method, "sign_event") == 0 &&
      req.params && req.n_params >= 1) {
    event_kind_ok = signet_json_event_extract_kind(req.params[0], &event_kind);
  }

  SignetPolicyResult pres = {.decision = SIGNET_POLICY_DECISION_DENY,
                              .reason_code = "policy_engine_missing"};
  bool policy_ok = false;
  bool pairing_admitted = false;

  char *session_agent_id = NULL;
  char *binding_secret_hash = NULL;
  uint64_t binding_generation = 0;
  const char *policy_identity = s->identity;
  const char *pre_code = NULL;
  char *pre_err = NULL;

  if (parse_ok && method && rr == SIGNET_REPLAY_OK) {
    if (strcmp(method, "connect") == 0) {
      const char *requested_signer = (req.params && req.n_params >= 1) ? req.params[0] : NULL;
      const char *provided_secret = (req.params && req.n_params >= 2) ? req.params[1] : NULL;
      const char *requested_perms = (req.params && req.n_params >= 3) ? req.params[2] : NULL;
      SignetConnectPerms connect_perms = {0};
      bool grant_perms_at_admission = false;

      if (!requested_signer || !requested_signer[0]) {
        pre_code = "invalid_params";
        pre_err = g_strdup("connect requires [remote_signer_pubkey, connect_secret?]");
      } else if (g_ascii_strcasecmp(requested_signer, remote_signer_pubkey_hex) != 0) {
        pre_code = "wrong_signer";
        pre_err = g_strdup("connect target does not match bunker pubkey");
      } else if (!signet_connect_perms_parse(requested_perms, &connect_perms)) {
        /* Refused before the pairing secret is looked at, so a client with a
         * malformed request keeps its one-time secret. */
        pre_code = "invalid_params";
        pre_err = g_strdup("connect permissions must be a comma-separated list of "
                           "methods; only sign_event takes :<kind>");
      } else {
        /* Resolve, admit, then consume-and-bind under one backend lock.
         * A deny/policy/storage refusal leaves all pairing authority intact. */
        bool secret_provided = (provided_secret && provided_secret[0]);
        SignetStore *st = signet_key_store_get_store(s->keys);
        if (secret_provided) {
          SignetConnectAdmission admission = {
            .server = s, .client = client_pubkey_hex, .now = now,
            .policy = &pres, .policy_ok = &policy_ok, .code = &pre_code, .error = &pre_err,
            .durable_budget = durable ? budget : NULL, .event_id = event_id_hex,
            .created_at = created_at, .replay_result = &rr,
            .grant_perms = &grant_perms_at_admission,
          };
          int rc = signet_key_store_admit_connect_client(s->keys, provided_secret,
              client_pubkey_hex, now, signet_nip46_admit_connect, &admission,
              &session_agent_id);
          pairing_admitted = rc == 0;
          if (rc < 0) {
            pre_code = "auth_failed";
            pre_err = g_strdup("pairing transaction failed");
          }
        }

        /* RECONNECT path: falls back to the binding created at pairing time
         * (persistent, or in-process in cache-only mode). The sender proved
         * possession of the bound client key by NIP-44-encrypting this
         * request, so no new trust is granted.
         * A non-empty secret that failed above is accepted ONLY when it is
         * the client's OWN former pairing secret (hash-pinned at pairing) —
         * the stale value a restarted client re-sends. An arbitrary wrong
         * secret stays auth_failed so misconfiguration/probing is surfaced
         * rather than silently ignored. */
        if (!session_agent_id && !pre_err && rr == SIGNET_REPLAY_OK) {
          char *bound = NULL;
          char *bound_hash = NULL;
          if (signet_nip46_lookup_binding(s->keys, client_pubkey_hex, now,
                                          &bound, &bound_hash, NULL) == 0 && bound) {
            bool stale_ok = true;
            if (secret_provided) {
              char *provided_hash =
                  g_compute_checksum_for_string(G_CHECKSUM_SHA256, provided_secret, -1);
              stale_ok = (bound_hash && provided_hash &&
                          strlen(bound_hash) == 64 && strlen(provided_hash) == 64 &&
                          sodium_memcmp(bound_hash, provided_hash, 64) == 0);
              if (provided_hash) signet_memzero(provided_hash, strlen(provided_hash));
              g_free(provided_hash);
            }
            if (stale_ok) {
              session_agent_id = bound;
              bound = NULL;
            }
          }
          g_free(bound);
          if (bound_hash) signet_memzero(bound_hash, strlen(bound_hash));
          g_free(bound_hash);

          if (!session_agent_id) {
            /* Cache-only bindings live only as long as this process; say so,
             * since a client paired before a restart lands here. */
            const char *scope = st ? "" : " (cache-only signer: pairings do not outlive the process)";
            pre_code = "auth_failed";
            pre_err = secret_provided
                          ? g_strdup_printf("connect_secret mismatch%s", scope)
                          : g_strdup_printf("connect requires a connect_secret or an existing "
                                            "client binding%s", scope);
          }
        }

        if (session_agent_id) policy_identity = session_agent_id;
        if (session_agent_id && !pre_err && connect_perms.methods &&
            connect_perms.methods->len > 0) {
          signet_nip46_apply_connect_perms(s, session_agent_id, client_pubkey_hex,
                                           &connect_perms,
                                           pairing_admitted && grant_perms_at_admission, now);
        }
        signet_connect_perms_clear(&connect_perms);
      }
    } else {
      /* Resolve the requesting client to its agent through the same binding
       * a connect would use: the persistent table when a store is present
       * (it survives daemon restarts and honors revocation immediately),
       * otherwise the key store's in-process cache-only bindings. */
      char *bound = NULL;
      if (signet_nip46_lookup_binding(s->keys, client_pubkey_hex, now,
              &bound, &binding_secret_hash, &binding_generation) == 0 &&
          bound) {
        session_agent_id = bound;
      } else {
        g_free(bound);
        pre_code = "not_connected";
        pre_err = g_strdup("client has no active NIP-46 session");
      }

      if (session_agent_id) policy_identity = session_agent_id;
    }

#ifdef SIGNET_ENABLE_TEST_HOOKS
    if (!pre_err && session_agent_id && strcmp(method, "connect") != 0 &&
        s->after_binding_hook)
      s->after_binding_hook(s->after_binding_data);
#endif

    if (!pre_err && !event_kind_ok) {
      pre_code = "invalid_event_kind";
      pre_err = g_strdup("sign_event has invalid or missing kind");
    }

    /* Suspension precedence: a deny-listed agent identity is refused BEFORE
     * policy evaluation, on every path (pairing, reconnect, requests). The
     * policy engine does not consult the deny list, so without this check a
     * suspended-but-not-revoked agent with a persistent binding could keep
     * using its custody key. */
    if (!pre_err && !pairing_admitted && session_agent_id && s->deny) {
      char agent_pk[65] = {0};
      if (signet_key_store_get_agent_pubkey(s->keys, session_agent_id,
                                            agent_pk, sizeof(agent_pk)) &&
          signet_deny_list_contains(s->deny, agent_pk)) {
        pre_code = "deny_listed";
        pre_err = g_strdup("agent identity is deny-listed");
      }
    }
  }

  /* 4) Policy check. NIP-46 session housekeeping needs a bound session (the
   * lookup above) but not a method grant: logout only gives authority up,
   * and switch_relays reports the relays a paired client already reached us
   * on. Compliant clients send switch_relays right after connecting, so a
   * policy pinning allow_methods would otherwise fail every new session. */
  const bool session_method = parse_ok && method &&
      (strcmp(method, "logout") == 0 || strcmp(method, "switch_relays") == 0);
  if (session_method && !pre_err) {
    policy_ok = true;
    pres.decision = SIGNET_POLICY_DECISION_ALLOW;
    pres.reason_code = "nip46.session_method";
  } else if (!pairing_admitted && !pre_err && s->policy && parse_ok && method) {
    policy_ok = signet_policy_engine_eval(s->policy,
                                          policy_identity,
                                          client_pubkey_hex,
                                          method,
                                          event_kind,
                                          now,
                                          &pres);
    if (!policy_ok) {
      pres.decision = SIGNET_POLICY_DECISION_DENY;
      pres.reason_code = "policy_eval_error";
    }
  } else if (!pairing_admitted && !pre_err && parse_ok && method) {
    policy_ok = true;
    pres.decision = SIGNET_POLICY_DECISION_DENY;
    pres.reason_code = "policy_engine_missing";
  }

  /* Pairing committed its marker atomically with consumption/binding. For
   * other operations, commit before dispatch (including logout). */
  if (durable && rr == SIGNET_REPLAY_OK && !pairing_admitted && !pre_err &&
      parse_ok && method && policy_ok && pres.decision == SIGNET_POLICY_DECISION_ALLOW) {
    pre_code = nip46_admission_error(method, req.n_params);
    if (pre_code) {
      const char *message = "unsupported method";
      if (strcmp(pre_code, "not_configured") == 0) message = "passkeys support not built";
      else if (strcmp(pre_code, "invalid_params") == 0) {
        if (strcmp(method, "sign_event") == 0) message = "sign_event requires event JSON param";
        else if (g_str_has_prefix(method, "webauthn_")) message = "webauthn method requires JSON payload param";
        else message = "crypto method requires [pubkey, input]";
      }
      pre_err = g_strdup(message);
    } else {
      rr = signet_replay_check_and_mark_scoped(budget, client_pubkey_hex,
                                               event_id_hex, created_at, now);
    }
  }

  /* 5) Decide early errors (replay, decrypt, parse, session, deny) */
  const char *decision = "deny";
  const char *status = "error";
  const char *code = "internal_error";

  char *result = NULL;
  bool result_is_json = false;
  char *err_str = NULL;
  bool allow = false;
  bool logout_requested = false;

  if (rr == SIGNET_REPLAY_DUPLICATE) {
    code = "replay_duplicate";
    err_str = g_strdup("replay rejected (duplicate)");
  } else if (rr == SIGNET_REPLAY_TOO_OLD) {
    code = "replay_too_old";
    err_str = g_strdup("replay rejected (too old)");
  } else if (rr == SIGNET_REPLAY_TOO_FAR_IN_FUTURE) {
    code = "replay_in_future";
    err_str = g_strdup("replay rejected (in future)");
  } else if (rr == SIGNET_REPLAY_FULL) {
    code = "replay_full";
    err_str = g_strdup("replay protection capacity exhausted");
  } else if (rr == SIGNET_REPLAY_INVALID) {
    code = "replay_invalid";
    err_str = g_strdup("replay protection could not validate the event");
  } else if (!dec_ok) {
    code = "decrypt_failed";
    err_str = g_strdup("decrypt failed");
  } else if (!parse_ok) {
    code = "invalid_request";
    err_str = g_strdup("invalid request");
  } else if (pre_err) {
    code = pre_code ? pre_code : "session_error";
    err_str = pre_err;
    pre_err = NULL;
  } else if (!policy_ok) {
    code = "policy_error";
    err_str = g_strdup("policy evaluation error");
  } else if (pres.decision != SIGNET_POLICY_DECISION_ALLOW) {
    code = "policy_denied";
    err_str = g_strdup(pres.reason_code ? pres.reason_code : "denied");
  } else {
    allow = true;
  }

  if (allow) {
    decision = "allow";

    /* 6) Execute method */
    if (strcmp(method, "connect") == 0) {
      /* Admission preceded atomic consumption/binding, or this is a
       * reconnect through an existing binding. */
      result = g_strdup("ack");
      result_is_json = false;
      status = "ok";
      code = "ok";

    } else if (strcmp(method, "ping") == 0) {
      result = g_strdup("pong");
      result_is_json = false;
      status = "ok";
      code = "ok";

    } else if (strcmp(method, "get_public_key") == 0) {
      char agent_pubkey_hex[65];
      int key_rc = signet_key_store_get_bound_pubkey(s->keys, session_agent_id,
          client_pubkey_hex, binding_secret_hash, binding_generation, agent_pubkey_hex);
      if (key_rc != 0) {
        err_str = g_strdup("failed to load agent pubkey");
        status = "error";
        code = key_rc == -3 ? "not_connected" : "invalid_key";
      } else {
        result = g_strdup(agent_pubkey_hex);
        result_is_json = false;
        status = "ok";
        code = "ok";
      }

    } else if (strcmp(method, "sign_event") == 0) {
      if (!req.params || req.n_params < 1) {
        err_str = g_strdup("sign_event requires event JSON param");
        status = "error";
        code = "invalid_params";
      } else {
        /* A fenced identity signs only for its current owner client; the
         * owner is the authenticated envelope pubkey, never a parameter. */
        SignetCustodyEvent work = {.event_json = req.params[0]};
        int sign_rc = signet_key_store_with_bound_key(s->keys, session_agent_id,
            client_pubkey_hex, binding_secret_hash, binding_generation,
            signet_custody_sign_event, &work);
        if (sign_rc != 0) {
          free(work.signed_json);
          err_str = g_strdup("signing denied or failed");
          status = "error";
          code = sign_rc == -3 ? "not_connected" : "sign_failed";
        } else {
          result = work.signed_json;
          result_is_json = false;
          status = "ok";
          code = "ok";
          signet_nip46_publish_cas_audit(s,
              remote_signer_secret_key_hex, session_agent_id, now);
        }
      }
    } else if (strcmp(method, "nip04_encrypt") == 0 ||
               strcmp(method, "nip04_decrypt") == 0 ||
               strcmp(method, "nip44_encrypt") == 0 ||
               strcmp(method, "nip44_decrypt") == 0 ||
               strcmp(method, "nip44_encrypt_b64") == 0 ||
               strcmp(method, "nip44_decrypt_b64") == 0) {
      if (!req.params || req.n_params < 2) {
        err_str = g_strdup("crypto method requires [pubkey, input]");
        status = "error";
        code = "invalid_params";
      } else {
        /* NIP-44 runs as the authenticated client (owner-gated for fenced
         * identities). NIP-04 stays legacy-only: denied once fenced. */
        int crypto_rc = signet_key_store_crypt_bound(s->keys, session_agent_id,
            client_pubkey_hex, binding_secret_hash, binding_generation,
            method, req.params[0], req.params[1], &result);
        if (crypto_rc == -2) {
          err_str = g_strdup("NIP-44 plaintext is not NUL-free UTF-8; use nip44_decrypt_b64 for binary data");
          status = "error";
          code = "invalid_plaintext";
        } else if (crypto_rc != 0) {
          err_str = g_strdup("crypto operation denied or failed");
          status = "error";
          code = crypto_rc == -3 ? "not_connected" : "crypto_failed";
        } else {
          result_is_json = false;
          status = "ok";
          code = "ok";
        }
      }

    } else if (strcmp(method, "webauthn_get_info") == 0 ||
               strcmp(method, "webauthn_make_credential") == 0 ||
               strcmp(method, "webauthn_get_assertion") == 0 ||
               strcmp(method, "webauthn_export") == 0 ||
               strcmp(method, "webauthn_import") == 0) {
#ifdef SIGNET_ENABLE_PASSKEYS
      SignetFidoBoundWork fido = {.server = s, .agent_id = session_agent_id,
                                  .method = method, .status = SIGNET_FIDO_ERR_INTERNAL};
      if (strcmp(method, "webauthn_get_info") != 0 &&
          (!req.params || req.n_params < 1)) {
        err_str = g_strdup("webauthn method requires JSON payload param");
        status = "error";
        code = "invalid_params";
      } else {
        fido.payload = strcmp(method, "webauthn_get_info") == 0 ? NULL : req.params[0];
        int bound_rc = signet_key_store_with_bound_session(s->keys, session_agent_id,
            client_pubkey_hex, binding_secret_hash, binding_generation,
            signet_nip46_fido_bound_call, &fido);
        if (bound_rc != 0) {
          err_str = g_strdup("client has no active NIP-46 session");
          status = "error";
          code = bound_rc == -3 ? "not_connected" : "internal_error";
        }
      }
      if (!err_str) {
        if (fido.status == SIGNET_FIDO_OK) {
          result = fido.json;
          fido.json = NULL;
          result_is_json = true;
          status = "ok";
          code = "ok";
        } else {
          err_str = g_strdup(fido.error.reason ? fido.error.reason : signet_fido_status_string(fido.status));
          status = "error";
          code = signet_fido_status_string(fido.status);
        }
      }
      g_free(fido.json);
#else
      err_str = g_strdup("passkeys support not built");
      status = "error";
      code = "not_configured";
#endif

    } else if (strcmp(method, "switch_relays") == 0) {
      /* Signet's relay set is operator configuration, so the reply is always
       * the current list; a client already on it changes nothing. */
      result = signet_nip46_relay_list_json(s->relays);
      result_is_json = true;
      status = result ? "ok" : "error";
      code = result ? "ok" : "internal_error";
      if (!result) err_str = g_strdup("failed to build relay list");

    } else if (strcmp(method, "logout") == 0) {
      /* Reply "ack" first; the binding is removed after the reply is queued. */
      result = g_strdup("ack");
      result_is_json = false;
      status = "ok";
      code = "ok";
      logout_requested = true;

    } else if (strcmp(method, "get_relays") == 0) {
      /* Relay URLs are JSON member names, not pre-escaped strings. */
      size_t n_urls = 0;
      const char *const *urls = signet_relay_pool_get_urls(s->relays, &n_urls);
      g_autoptr(JsonBuilder) b = json_builder_new();
      json_builder_begin_object(b);
      for (size_t i = 0; i < n_urls; i++) {
        json_builder_set_member_name(b, urls[i] ? urls[i] : "");
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "read");
        json_builder_add_boolean_value(b, TRUE);
        json_builder_set_member_name(b, "write");
        json_builder_add_boolean_value(b, TRUE);
        json_builder_end_object(b);
      }
      json_builder_end_object(b);
      g_autoptr(JsonNode) root = json_builder_get_root(b);
      result = json_to_string(root, FALSE);
      result_is_json = true;
      status = "ok";
      code = "ok";

    } else {
      err_str = g_strdup("unsupported method");
      status = "error";
      code = "unsupported_method";
    }
  }

  /* Increment metrics counters based on outcome. */
  if (allow) {
    g_atomic_int_inc(&g_signet_metrics.auth_ok);
    if (method && strcmp(method, "sign_event") == 0 && result)
      g_atomic_int_inc(&g_signet_metrics.sign_total);
  } else if (rr != SIGNET_REPLAY_OK) {
    g_atomic_int_inc(&g_signet_metrics.auth_error);
  } else {
    g_atomic_int_inc(&g_signet_metrics.auth_denied);
  }

  /* 7) Audit (never include plaintext/keys) */
  signet_audit_nip46(s->audit, now, policy_identity, client_pubkey_hex,
                     event_id_hex, req_id, method ? method : "unknown",
                     event_kind, decision,
                     pres.reason_code ? pres.reason_code : "n/a",
                     status, code);

  /* 8) Build NIP-46 response JSON using library */
  char *resp_json = NULL;
  if (err_str) {
    resp_json = nostr_nip46_response_build_err(req_id ? req_id : "", err_str);
  } else {
    char *result_json = NULL;
    if (result_is_json) {
      result_json = g_strdup(result ? result : "\"\"");
    } else {
      result_json = signet_json_quote_string(result ? result : "");
    }
    resp_json = nostr_nip46_response_build_ok(req_id ? req_id : "",
                                               result_json ? result_json : "\"\"");
    signet_secret_gfree(result_json);
  }

  /* 9) Encrypt response (NIP-44 v2) */
  char *enc_resp = NULL;
  char *enc_err = NULL;
  bool enc_ok = false;

  if (resp_json && rr == SIGNET_REPLAY_OK) {
    uint8_t sk[32], pk[32];
    if (signet_hex_to_bytes32(remote_signer_secret_key_hex, sk) &&
        signet_hex_to_bytes32(client_pubkey_hex, pk)) {
      int rc = nostr_nip44_encrypt_v2(sk, pk,
                                      (const uint8_t *)resp_json, strlen(resp_json),
                                      &enc_resp);
      signet_memzero(sk, 32);
      enc_ok = (rc == 0 && enc_resp != NULL);
    }
  }

  /* 10) Build outer response event (signed) and publish */
  bool handled = false;
  if (enc_ok && enc_resp) {
    char *outer_err = NULL;
    char *outer_evt = signet_build_outer_response_event_json(
        remote_signer_secret_key_hex, client_pubkey_hex,
        event_id_hex, now, enc_resp, &outer_err);
    if (outer_evt) {
#ifdef SIGNET_ENABLE_TEST_HOOKS
      if (s->outgoing_event_hook) s->outgoing_event_hook(s->outgoing_event_data, outer_evt);
#endif
      handled = true;
      if (s->relays) {
        /* The handler return reports handling, not relay acceptance. The
         * tracked reply records terminal failure after exhausting failover. */
        (void)signet_relay_pool_publish_reply(s->relays, outer_evt);
      }
      free(outer_evt);
    }
    g_free(outer_err);
  }

  /* NIP-46 logout: the "ack" above is queued; now end the session so any
   * further request from this client needs a new connect. Done even when the
   * reply could not be queued: the client asked to leave. */
  if (logout_requested) {
    int urc = signet_nip46_unbind_client(s->keys, client_pubkey_hex, now);
    if (urc < 0)
      g_warning("[signetd] nip46 logout: failed to remove client binding");
  }

  /* Cleanup — wipe sensitive material */
  if (plain) { signet_memzero(plain, plain_len); free(plain); }
  if (resp_json) { signet_memzero(resp_json, strlen(resp_json)); free(resp_json); }
  if (enc_resp) { free(enc_resp); }
  free(enc_err);
  if (result) { signet_memzero(result, strlen(result)); g_free(result); }
  g_free(err_str);
  g_free(pre_err);
  if (binding_secret_hash) {
    signet_memzero(binding_secret_hash, strlen(binding_secret_hash));
    g_free(binding_secret_hash);
  }
  g_free(session_agent_id);
  free(dec_err);

  nostr_nip46_request_free(&req);

  return handled;
}
