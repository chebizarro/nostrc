/* SPDX-License-Identifier: MIT
 *
 * test_client_bindings.c - Proves persistent NIP-46 client bindings
 * (nostrc-xhb: pair once, reconnect without a fresh connect_secret):
 *
 * Store layer:
 *   1. bind/lookup/revoke/re-bind lifecycle, case canonicalization,
 *      malformed pubkeys, list with revoked rows, revoke-all-for-agent;
 *
 * NIP-46 flow (signet_nip46_server_handle_event):
 *   2. first connect with a valid one-time secret pairs the client:
 *      secret consumed AND binding persisted;
 *   3. daemon restart (new server instance, same store): a bound client's
 *      request resolves via the persistent binding with NO connect;
 *   4. reconnect with the STALE consumed secret succeeds via the binding
 *      (exactly what a restarted plugin sends) — no plugin changes needed;
 *   5. reconnect with NO secret succeeds via the binding;
 *   6. an unbound client with no/stale secret is rejected;
 *   7. a revoked binding rejects both requests and secretless reconnects,
 *      and a fresh secret (reissue) re-pairs, clearing the revocation;
 *   8. full agent revocation revokes its client bindings.
 *
 * Cache-only mode (no persistent store, nostrc-xjznk) pairs the same way for
 * the life of the process:
 *   9. pairing, then reconnect with the client's own spent secret or none;
 *  10. a secret spent by (or pending for) another client never authorizes
 *      this one, bound or not; an unknown client is refused (both modes);
 *  11. revoke, rotate-key and revoke + re-adopt invalidate the binding;
 *  12. a restarted cache-only signer holds no bindings, so the client must
 *      pair again with a fresh secret;
 *  13. after rotate-key or restore, reissue-connect mints a fresh secret
 *      that re-pairs (the earlier one dies), and revoke/evict/rotate/restore
 *      drop the agent's bindings at once.
 */

#include "signet/key_store.h"
#include "key_store_private.h"
#include "nip46_server_test_hooks.h"
#include "nip46_server_private.h"
#include "replay_cache_private.h"
#include "signet/nip46_server.h"
#include "signet/policy_engine.h"
#include "signet/policy_store.h"
#include "signet/revocation.h"
#include "signet/store.h"
#include "signet/audit_logger.h"
#include "signet/replay_cache.h"
#include "signet/health_server.h" /* g_signet_metrics */

#ifdef SIGNET_ENABLE_TEST_HOOKS
#include "signet/cascadia.h"
#include "signet/relay_pool.h"
#include <json-glib/json-glib.h>
#endif
#include <nostr-keys.h>
#include <nostr-event.h>
#include <nostr-tag.h>
#include <nostr/nip46/nip46_envelope.h>
#include <nostr/nip44/nip44.h>

#include "test_connect_admission.h"
#include "test_deny_list_fixture.h"
#include "test_check.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#include <glib.h>
#include <sodium.h>
#include <sqlite3.h>

#define MASTER_KEY "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"

static char *make_temp_path(const char *tmpl_in) {
  char tmpl[128];
  g_strlcpy(tmpl, tmpl_in, sizeof(tmpl));
  int fd = mkstemps(tmpl, (int)strlen(strrchr(tmpl_in, '.')));
  CHECK(fd >= 0);
  close(fd);
  unlink(tmpl);
  return g_strdup(tmpl);
}

static int hex_to_bytes(const char *hex, uint8_t *out, size_t n) {
  for (size_t i = 0; i < n; i++) {
    unsigned int b;
    if (sscanf(hex + i * 2, "%2x", &b) != 1) return -1;
    out[i] = (uint8_t)b;
  }
  return 0;
}

static void gen_keypair_hex(char sk_hex[65], char pk_hex[65]) {
  char *sk = nostr_key_generate_private();
  CHECK(sk && strlen(sk) == 64);
  char *pk = nostr_key_get_public(sk);
  CHECK(pk && strlen(pk) == 64);
  memcpy(sk_hex, sk, 65);
  memcpy(pk_hex, pk, 65);
  sodium_memzero(sk, strlen(sk));
  free(sk);
  free(pk);
}

/* ------------------------- store-level lifecycle ------------------------- */

static void test_store_binding_lifecycle(void) {
  char *db_path = make_temp_path("/tmp/signet-test-bindings-XXXXXX.db");
  SignetStoreConfig scfg = { .db_path = db_path, .master_key = MASTER_KEY };
  SignetStore *st = signet_store_open(&scfg);
  CHECK(st != NULL);

  /* Secret reuse checks must stay indexed even as spent tombstones grow. */
  const char *secret_queries[] = {
      "EXPLAIN QUERY PLAN SELECT 1 FROM agents WHERE connect_secret = ? LIMIT 1;",
      "EXPLAIN QUERY PLAN SELECT 1 FROM agent_clients WHERE bound_secret_hash = ? LIMIT 1;",
      "EXPLAIN QUERY PLAN SELECT 1 FROM spent_connect_secrets WHERE secret_hash = ? LIMIT 1;"};
  for (size_t i = 0; i < G_N_ELEMENTS(secret_queries); i++) {
    sqlite3_stmt *plan = NULL;
    CHECK(sqlite3_prepare_v2(signet_store_get_db(st), secret_queries[i],
                             -1, &plan, NULL) == SQLITE_OK);
    CHECK(sqlite3_bind_text(plan, 1, "digest", -1, SQLITE_STATIC) == SQLITE_OK);
    CHECK(sqlite3_step(plan) == SQLITE_ROW);
    const char *detail = (const char *)sqlite3_column_text(plan, 3);
    CHECK(detail && strstr(detail, "USING") && strstr(detail, "INDEX"));
    sqlite3_finalize(plan);
  }

  /* Bindings resolve only against a live agent whose CURRENT identity
   * matches the pinned pubkey — create the agent row first. */
  char a_sk[65], a_pk[65];
  gen_keypair_hex(a_sk, a_pk);
  uint8_t a_raw[32];
  CHECK(hex_to_bytes(a_sk, a_raw, 32) == 0);
  CHECK(signet_store_put_agent_ex(st, "stew", a_raw, 32, "s1", a_pk,
                                   "adopted", 900) == 0);

  char c1_sk[65], c1_pk[65], c2_sk[65], c2_pk[65];
  gen_keypair_hex(c1_sk, c1_pk);
  gen_keypair_hex(c2_sk, c2_pk);

  /* Bind + lookup; the pairing-secret hash is retrievable. */
  test_pair_store_client(st, "stew", "s1", c1_pk, 1000);
  char *agent = NULL;
  char *hash = NULL;
  CHECK(signet_store_lookup_client_binding(st, c1_pk, 1001, &agent, &hash) == 0);
  CHECK(agent && strcmp(agent, "stew") == 0);
  {
    char *expect = g_compute_checksum_for_string(G_CHECKSUM_SHA256, "s1", -1);
    CHECK(hash && strcmp(hash, expect) == 0);
    g_free(expect);
  }
  g_free(agent);
  g_free(hash);
  agent = NULL;
  hash = NULL;

  /* Reconstruct the previous schema and reopen with a live legacy row. */
  CHECK(sqlite3_exec(signet_store_get_db(st),
      "ALTER TABLE agent_clients RENAME TO newer_clients;"
      "CREATE TABLE agent_clients (client_pubkey TEXT PRIMARY KEY NOT NULL,"
      "agent_id TEXT NOT NULL,agent_pubkey TEXT,bound_secret_hash TEXT,"
      "bound_at INTEGER NOT NULL,last_used INTEGER NOT NULL DEFAULT 0,revoked_at INTEGER);"
      "INSERT INTO agent_clients SELECT client_pubkey,agent_id,agent_pubkey,bound_secret_hash,"
      "bound_at,last_used,revoked_at FROM newer_clients; DROP TABLE newer_clients;",
      NULL, NULL, NULL) == SQLITE_OK);
  signet_store_close(st);
  st = signet_store_open(&scfg);
  CHECK(st != NULL);
  char *peer = NULL;
  CHECK(signet_store_lookup_routed_binding(st, c1_pk, 1001, &agent, &hash, &peer) == 0);
  CHECK(g_strcmp0(agent, "stew") == 0 && hash && !peer);
  g_clear_pointer(&agent, g_free);
  g_clear_pointer(&hash, g_free);

  /* Uppercase input canonicalizes: bind uppercase, lookup lowercase. */
  char upper[65];
  for (int i = 0; i < 65; i++) upper[i] = (char)g_ascii_toupper(c2_pk[i]);
  CHECK(signet_store_reissue_connect_secret(st, "stew", "s2", 1002) == 0);
  test_pair_store_client(st, "stew", "s2", upper, 1002);
  CHECK(signet_store_lookup_client_binding(st, c2_pk, 1003, &agent, NULL) == 0);
  CHECK(agent && strcmp(agent, "stew") == 0);
  g_free(agent);
  agent = NULL;

  /* Unknown / malformed pubkeys. */
  CHECK(signet_store_lookup_client_binding(st,
      "1111111111111111111111111111111111111111111111111111111111111111",
      1004, &agent, NULL) == 1);
  CHECK(signet_store_lookup_client_binding(st, "nope", 1005, &agent, NULL) == 1);
  CHECK(signet_store_reissue_connect_secret(st, "stew", "s3", 1006) == 0);
  CHECK(test_admit_store_client(st, "s3", "nope", 1006, &agent) == -1);
  CHECK(agent == NULL);

  /* Revoke: lookup misses; second revoke reports already-revoked. */
  CHECK(signet_store_revoke_client(st, c1_pk, 2000) == 0);
  CHECK(signet_store_lookup_client_binding(st, c1_pk, 2001, &agent, NULL) == 1);
  CHECK(signet_store_revoke_client(st, c1_pk, 2002) == 1);

  /* List shows both rows, revoked one flagged. */
  SignetClientBinding *list = NULL;
  size_t count = 0;
  CHECK(signet_store_list_clients(st, "stew", &list, &count) == 0);
  CHECK(count == 2);
  size_t revoked_seen = 0, active_seen = 0;
  for (size_t i = 0; i < count; i++) {
    if (list[i].revoked_at != 0) revoked_seen++;
    else active_seen++;
  }
  CHECK(revoked_seen == 1 && active_seen == 1);
  signet_client_binding_list_free(list, count);

  /* Re-bind clears revocation. */
  test_pair_store_client(st, "stew", "s3", c1_pk, 3000);
  CHECK(signet_store_lookup_client_binding(st, c1_pk, 3001, &agent, NULL) == 0);
  CHECK(agent && strcmp(agent, "stew") == 0);
  g_free(agent);
  agent = NULL;

  /* Identity pin: replace the agent's key (rotate/reprovision) — the pinned
   * binding no longer resolves toward the NEW identity. */
  char b_sk[65], b_pk[65];
  gen_keypair_hex(b_sk, b_pk);
  uint8_t b_raw[32];
  CHECK(hex_to_bytes(b_sk, b_raw, 32) == 0);
  CHECK(signet_store_put_agent_ex(st, "stew", b_raw, 32, NULL, b_pk,
                                   "rotated", 3500) == 0);
  CHECK(signet_store_lookup_client_binding(st, c1_pk, 3501, &agent, NULL) == 1);
  /* Restore identity A for the remaining assertions. */
  CHECK(signet_store_put_agent_ex(st, "stew", a_raw, 32, NULL, a_pk,
                                   "adopted", 3600) == 0);
  CHECK(signet_store_lookup_client_binding(st, c1_pk, 3601, &agent, NULL) == 0);
  g_free(agent);
  agent = NULL;

  /* Revoke-all for the agent. */
  CHECK(signet_store_revoke_agent_clients(st, "stew", 4000) == 2);
  CHECK(signet_store_lookup_client_binding(st, c1_pk, 4001, &agent, NULL) == 1);
  CHECK(signet_store_lookup_client_binding(st, c2_pk, 4002, &agent, NULL) == 1);
  CHECK(signet_store_revoke_agent_clients(st, "stew", 4003) == 0);

  sodium_memzero(a_raw, sizeof(a_raw));
  sodium_memzero(b_raw, sizeof(b_raw));
  signet_store_close(st);
  unlink(db_path);
  g_free(db_path);
  printf("test_store_binding_lifecycle: PASS\n");
}

/* --------------------------- NIP-46 flow tests ---------------------------- */

typedef struct {
  SignetKeyStore *ks;
  SignetPolicyStore *ps;
  SignetPolicyEngine *pe;
  SignetAuditLogger *audit;
  SignetNip46Server *srv;
  SignetReplayCache *replay;
  char *db_path;
  char *policy_path;
  char *audit_path;
  char bunker_sk_hex[65];
  char bunker_pk_hex[65];
  char stew_sk_hex[65];
  char stew_pk_hex[65];
  char client_sk_hex[65];
  char client_pk_hex[65];
  bool cache_only;
  int64_t request_created_at; /* 0 = use now */
} N46Fixture;

static void n46_new_server(N46Fixture *f) {
  SignetNip46ServerConfig ncfg = { .identity = "bunker", .fido = NULL };
  /* No relay pool: audit/metrics observe the actual request entrypoint. */
  f->srv = signet_nip46_server_new(NULL, f->pe, f->ks, f->replay, f->audit, &ncfg);
  CHECK(f->srv != NULL);
}

/* Adopt `agent_id` under `sk_hex` with a known one-time connect secret. */
static void n46_adopt(N46Fixture *f, const char *agent_id, const char *sk_hex,
                      const char *pk_hex, const char *secret) {
  uint8_t sk_raw[32];
  CHECK(hex_to_bytes(sk_hex, sk_raw, 32) == 0);
  char out_pk[65] = {0};
  CHECK(signet_key_store_adopt_agent(f->ks, agent_id, sk_raw, pk_hex, secret,
                                      f->bunker_pk_hex, NULL, 0, out_pk,
                                      NULL) == SIGNET_ADOPT_OK);
  sodium_memzero(sk_raw, sizeof(sk_raw));
}

/* Opens the key store: SQLCipher-backed, or cache-only (no db_path). */
static void n46_open_key_store(N46Fixture *f) {
  SignetKeyStoreConfig kcfg = { .db_path = f->db_path, .master_key = MASTER_KEY };
  f->ks = signet_key_store_new(f->audit, f->cache_only ? NULL : &kcfg);
  CHECK(f->ks != NULL);
  CHECK((signet_key_store_get_store(f->ks) == NULL) == f->cache_only);
}

static void n46_setup_mode(N46Fixture *f, bool cache_only) {
  memset(f, 0, sizeof(*f));
  f->cache_only = cache_only;

  gen_keypair_hex(f->bunker_sk_hex, f->bunker_pk_hex);
  gen_keypair_hex(f->stew_sk_hex, f->stew_pk_hex);
  gen_keypair_hex(f->client_sk_hex, f->client_pk_hex);

  if (!cache_only) f->db_path = make_temp_path("/tmp/signet-test-n46bind-XXXXXX.db");

  /* Permissive policy for the test agent. */
  f->policy_path = make_temp_path("/tmp/signet-test-n46pol-XXXXXX.toml");
  {
    const char *policy =
        "[identity.stew]\n"
        "allow_clients = \"*\"\n"
        "allow_methods = \"*\"\n"
        "allow_kinds = \"*\"\n"
        "default = \"allow\"\n"
        "[identity.ops]\n"
        "allow_clients = \"*\"\n"
        "allow_methods = \"*\"\n"
        "allow_kinds = \"*\"\n"
        "default = \"allow\"\n";
    CHECK(g_file_set_contents(f->policy_path, policy, -1, NULL));
  }

  f->audit_path = make_temp_path("/tmp/signet-test-n46audit-XXXXXX.log");
  SignetAuditLoggerConfig alc = { .path = f->audit_path, .to_stdout = false, .flush_each_write = true };
  f->audit = signet_audit_logger_new(&alc);
  CHECK(f->audit != NULL);

  n46_open_key_store(f);

  f->ps = signet_policy_store_file_new(f->policy_path);
  CHECK(f->ps != NULL);
  SignetPolicyEngineConfig pcfg = { .default_decision = SIGNET_POLICY_DECISION_DENY };
  f->pe = signet_policy_engine_new(f->ps, f->audit, &pcfg);
  CHECK(f->pe != NULL);

  /* Adopt the agent with a known one-time connect secret. */
  n46_adopt(f, "stew", f->stew_sk_hex, f->stew_pk_hex, "one-time-secret");

  n46_new_server(f);
}

static void n46_setup(N46Fixture *f) {
  n46_setup_mode(f, false);
}

static void n46_teardown(N46Fixture *f) {
  signet_nip46_server_free(f->srv);
  signet_replay_cache_free(f->replay);
  signet_policy_engine_free(f->pe);
  signet_policy_store_free(f->ps);
  signet_key_store_free(f->ks);
  signet_audit_logger_free(f->audit);
  if (f->db_path) unlink(f->db_path);
  g_free(f->db_path);
  unlink(f->policy_path);
  g_free(f->policy_path);
  unlink(f->audit_path);
  g_free(f->audit_path);
  sodium_memzero(f->bunker_sk_hex, sizeof(f->bunker_sk_hex));
  sodium_memzero(f->stew_sk_hex, sizeof(f->stew_sk_hex));
  sodium_memzero(f->client_sk_hex, sizeof(f->client_sk_hex));
}

/* Send one NIP-46 request from `client_sk/pk` and report whether it was
 * ALLOWED, judged by the auth_ok metrics counter delta (the server publishes
 * responses via relays, which are absent here). */
static bool n46_send_bytes(N46Fixture *f, const char *client_sk, const char *client_pk,
                           const uint8_t *request, size_t request_len,
                           const char *event_id, int64_t now) {
  uint8_t sk[32], pk[32];
  CHECK(hex_to_bytes(client_sk, sk, 32) == 0);
  CHECK(hex_to_bytes(f->bunker_pk_hex, pk, 32) == 0);
  char *cipher = NULL;
  CHECK(nostr_nip44_encrypt_v2(sk, pk, request,
                                request_len, &cipher) == 0 && cipher);
  sodium_memzero(sk, sizeof(sk));

  gint ok_before = g_atomic_int_get(&g_signet_metrics.auth_ok);
  (void)signet_nip46_server_handle_event(f->srv, f->bunker_pk_hex, f->bunker_sk_hex,
                                         client_pk, cipher, f->request_created_at ? f->request_created_at : now, event_id, now);
  free(cipher);
  return g_atomic_int_get(&g_signet_metrics.auth_ok) > ok_before;
}

static bool n46_send(N46Fixture *f, const char *client_sk, const char *client_pk,
                     const char *request_json, const char *event_id, int64_t now) {
  return n46_send_bytes(f, client_sk, client_pk,
      (const uint8_t *)request_json, strlen(request_json), event_id, now);
}

static bool n46_connect(N46Fixture *f, const char *client_sk, const char *client_pk,
                        const char *secret_or_null, const char *event_id, int64_t now) {
  char *req;
  if (secret_or_null && secret_or_null[0]) {
    req = g_strdup_printf("{\"id\":\"c\",\"method\":\"connect\",\"params\":[\"%s\",\"%s\"]}",
                          f->bunker_pk_hex, secret_or_null);
  } else {
    req = g_strdup_printf("{\"id\":\"c\",\"method\":\"connect\",\"params\":[\"%s\"]}",
                          f->bunker_pk_hex);
  }
  bool allowed = n46_send(f, client_sk, client_pk, req, event_id, now);
  g_free(req);
  return allowed;
}

static bool n46_get_public_key(N46Fixture *f, const char *client_sk,
                               const char *client_pk, const char *event_id,
                               int64_t now) {
  const char *req = "{\"id\":\"g\",\"method\":\"get_public_key\",\"params\":[]}";
  return n46_send(f, client_sk, client_pk, req, event_id, now);
}

/* The agent `client_pk` is bound to, in either mode, or NULL. */
static char *n46_read_binding(N46Fixture *f, const char *client_pk, int64_t now) {
  SignetStore *st = signet_key_store_get_store(f->ks);
  CHECK((st == NULL) == f->cache_only);
  char *agent = NULL;
  int rc = st ? signet_store_lookup_client_binding(st, client_pk, now, &agent, NULL)
              : signet_key_store_ephemeral_lookup_client(f->ks, client_pk, &agent, NULL, NULL);
  CHECK(rc == 0 || rc == 1);
  if (rc != 0) {
    g_free(agent);
    return NULL;
  }
  return agent;
}

static void n46_expect_binding(N46Fixture *f, const char *client_pk,
                               const char *agent_id, int64_t now) {
  char *bound = n46_read_binding(f, client_pk, now);
  if (agent_id) {
    CHECK(bound && strcmp(bound, agent_id) == 0);
  } else {
    CHECK(bound == NULL);
  }
  g_free(bound);
}

static int capture_fips_reply(void *data, NostrNip46ReplySink *sink, char *json,
                              size_t len, NostrNip46CancelHandle *cancel) {
  (void)sink; (void)len; (void)cancel;
  char **reply = data;
  CHECK(!*reply);
  *reply = json;
  return 0;
}

static void end_capture(void *data) { (void)data; }

static void check_route_request(N46Fixture *f, const char *peer, const char *request,
                                int64_t now, bool admitted, bool follow_over_relay) {
  uint8_t sk[32], pk[32];
  CHECK(hex_to_bytes(f->client_sk_hex, sk, 32) == 0);
  CHECK(hex_to_bytes(f->bunker_pk_hex, pk, 32) == 0);
  char *cipher = NULL;
  CHECK(nostr_nip44_encrypt_v2(sk, pk, (const uint8_t *)request, strlen(request), &cipher) == 0);
  sodium_memzero(sk, sizeof sk);
  NostrEvent *ev = nostr_event_new();
  CHECK(ev);
  nostr_event_set_content(ev, cipher);
  nostr_event_set_kind(ev, 24133);
  nostr_event_set_created_at(ev, now);
  nostr_event_set_tags(ev, nostr_tags_new(1, nostr_tag_new("p", f->bunker_pk_hex, NULL)));
  CHECK(nostr_event_sign(ev, f->client_sk_hex) == 0);
  char *json = nostr_event_serialize_compact(ev);
  CHECK(json);
  char *reply = NULL;
  const NostrNip46ReplySinkOps ops = {
      .enqueue = capture_fips_reply, .cancel = end_capture, .destroy = end_capture,
  };
  NostrNip46ReplySink *sink = nostr_nip46_reply_sink_new(&ops, &reply);
  CHECK(sink);
  CHECK(signet_nip46_server_ingest_event(f->srv, f->bunker_pk_hex, f->bunker_sk_hex,
      json, strlen(json), peer, sink, now) == (admitted ? SIGNET_NIP46_PAIRED : SIGNET_NIP46_REJECTED));
  CHECK((reply != NULL) == admitted);
  if (reply) nostr_nip46_reply_sink_finish(sink, 1);
  nostr_nip46_reply_sink_unref(sink);
  if (follow_over_relay) {
    char *id = nostr_event_get_id(ev);
    gint before = g_atomic_int_get(&g_signet_metrics.auth_ok);
    for (int i = 0; i < 2; ++i) {
      (void)signet_nip46_server_handle_event(f->srv, f->bunker_pk_hex, f->bunker_sk_hex,
          f->client_pk_hex, cipher, now, id, now);
      CHECK(g_atomic_int_get(&g_signet_metrics.auth_ok) == before + 1);
    }
    free(id);
  }
  free(reply);
  free(json);
  free(cipher);
  nostr_event_free(ev);
}

static void test_fips_binding_route(void) {
  N46Fixture f;
  n46_setup(&f);
  SignetStore *store = signet_key_store_get_store(f.ks);
  signet_nip46_server_free(f.srv);
  SignetReplayCacheConfig cfg = {.max_entries = 128, .ttl_seconds = 600, .skew_seconds = 120};
  f.replay = signet_replay_cache_new(&cfg);
  CHECK(f.replay);
  signet_replay_cache_attach(f.replay, store, SIGNET_REPLAY_NIP46_BOUND);
  n46_new_server(&f);
  int64_t now = time(NULL);
  const char *a = "npub1fixture-peer-a", *b = "npub1fixture-peer-b";
  const char *ping = "{\"id\":\"p\",\"method\":\"ping\",\"params\":[]}";
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "relay-pair", now));
  check_route_request(&f, a, ping, now, false, true);
  CHECK(signet_store_reissue_connect_secret(store, "stew", "fresh-a", now) == 0);
  g_autofree char *pair_a = g_strdup_printf("{\"id\":\"pair-a\",\"method\":\"connect\",\"params\":[\"%s\",\"fresh-a\"]}", f.bunker_pk_hex);
  check_route_request(&f, a, pair_a, now, true, false);
  g_autofree char *reconnect = g_strdup_printf("{\"id\":\"reconnect\",\"method\":\"connect\",\"params\":[\"%s\"]}", f.bunker_pk_hex);
  check_route_request(&f, b, reconnect, now, false, false);
  check_route_request(&f, b, pair_a, now, false, false); /* Spent secret: no move. */
  check_route_request(&f, b, ping, now, false, true);
  check_route_request(&f, a, ping, now, true, false);
  CHECK(signet_store_reissue_connect_secret(store, "stew", "fresh-b", now) == 0);
  g_autofree char *pair_b = g_strdup_printf("{\"id\":\"pair-b\",\"method\":\"connect\",\"params\":[\"%s\",\"fresh-b\"]}", f.bunker_pk_hex);
  check_route_request(&f, b, pair_b, now, true, false);
  check_route_request(&f, a, ping, now, false, false);
  check_route_request(&f, b, ping, now, true, false);
  n46_teardown(&f);
}

static void n46_expect_last_audit(N46Fixture *f, const char *method,
                                  const char *status, const char *code) {
  char *content = NULL;
  CHECK(g_file_get_contents(f->audit_path, &content, NULL, NULL));
  char **lines = g_strsplit(content, "\n", -1);
  const char *last = NULL;
  for (size_t i = 0; lines[i]; i++)
    if (lines[i][0]) last = lines[i];
  CHECK(last != NULL);
  char *m = g_strdup_printf("\"method\":\"%s\"", method);
  char *st = g_strdup_printf("\"status\":\"%s\"", status);
  char *cd = g_strdup_printf("\"code\":\"%s\"", code);
  CHECK(strstr(last, m) != NULL);
  CHECK(strstr(last, st) != NULL);
  CHECK(strstr(last, cd) != NULL);
  g_free(m);
  g_free(st);
  g_free(cd);
  g_strfreev(lines);
  g_free(content);
}

/* Sends method [peer, input] (standard NIP-46 shape) from a client. */
static void n46_crypto(N46Fixture *f, const char *client_sk, const char *client_pk,
                       const char *method, const char *input,
                       const char *event_id, int64_t now) {
  char *req = g_strdup_printf(
      "{\"id\":\"%s\",\"method\":\"%s\",\"params\":[\"%s\",\"%s\"]}",
      event_id, method, f->stew_pk_hex, input);
  (void)n46_send(f, client_sk, client_pk, req, event_id, now);
  g_free(req);
}

static void test_fenced_nip46_nip44_contract(void) {
  N46Fixture f;
  n46_setup(&f);
  int64_t now = (int64_t)time(NULL);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex,
                    "one-time-secret", "crypto-connect", now));
  char other_sk[65], other_pk[65];
  gen_keypair_hex(other_sk, other_pk);
  SignetStore *store = signet_key_store_get_store(f.ks);
  CHECK(signet_store_reissue_connect_secret(store, "stew", "other-secret", now) == 0);
  CHECK(n46_connect(&f, other_sk, other_pk, "other-secret", "other-connect", now));
  /* Never fenced: every bound client keeps working. */
  n46_crypto(&f, other_sk, other_pk, "nip44_encrypt", "secret", "crypto-unfenced", now);
  n46_expect_last_audit(&f, "nip44_encrypt", "ok", "ok");

  int64_t epoch = 0;
  CHECK(signet_key_store_writer_acquire(f.ks, "stew", f.client_pk_hex, &epoch) == 0);
  CHECK(epoch == 1);
  n46_crypto(&f, f.client_sk_hex, f.client_pk_hex, "nip44_encrypt", "secret",
             "crypto-owner", now);
  n46_expect_last_audit(&f, "nip44_encrypt", "ok", "ok");
  n46_crypto(&f, other_sk, other_pk, "nip44_encrypt", "secret",
             "crypto-non-owner", now);
  n46_expect_last_audit(&f, "nip44_encrypt", "error", "crypto_failed");
  /* NIP-04 stays unavailable once an identity is fenced. */
  n46_crypto(&f, f.client_sk_hex, f.client_pk_hex, "nip04_encrypt", "secret",
             "crypto-nip04", now);
  n46_expect_last_audit(&f, "nip04_encrypt", "error", "crypto_failed");

  char *req = g_strdup_printf(
      "{\"id\":\"escaped-nul\",\"method\":\"nip44_encrypt\",\"params\":[\"%s\",\"secret\\u0000hidden\"]}",
      f.stew_pk_hex);
  (void)n46_send(&f, f.client_sk_hex, f.client_pk_hex, req,
                 "crypto-escaped-nul", now);
  n46_expect_last_audit(&f, "unknown", "error", "invalid_request");
  g_free(req);
  req = g_strdup_printf(
      "{\"id\":\"literal-nul\",\"method\":\"nip44_encrypt\",\"params\":[\"%s\",\"secret\"]}",
      f.stew_pk_hex);
  const char hidden[] = "\0hidden";
  GByteArray *literal_nul = g_byte_array_new();
  g_byte_array_append(literal_nul, (const uint8_t *)req, strlen(req));
  g_byte_array_append(literal_nul, (const uint8_t *)hidden, sizeof(hidden) - 1);
  (void)n46_send_bytes(&f, f.client_sk_hex, f.client_pk_hex,
                       literal_nul->data, literal_nul->len,
                       "crypto-literal-nul", now);
  n46_expect_last_audit(&f, "unknown", "error", "decrypt_failed");
  g_byte_array_unref(literal_nul);
  g_free(req);

  char *ciphertext = NULL;
  CHECK(test_crypt_bound_client(f.ks, "stew", f.client_pk_hex,
      "nip44_encrypt", f.stew_pk_hex, "unseal", &ciphertext) == 0);
  n46_crypto(&f, f.client_sk_hex, f.client_pk_hex, "nip44_decrypt", ciphertext,
             "crypto-decrypt", now);
  n46_expect_last_audit(&f, "nip44_decrypt", "ok", "ok");
  n46_crypto(&f, other_sk, other_pk, "nip44_decrypt", ciphertext,
             "crypto-decrypt-non-owner", now);
  n46_expect_last_audit(&f, "nip44_decrypt", "error", "crypto_failed");
  g_free(ciphertext);

  /* Binary-safe pair: [peer, base64(plaintext)] / [peer, ciphertext]. */
  char *binary = g_base64_encode((const guchar *)"\0\xff\x80", 3);
  n46_crypto(&f, f.client_sk_hex, f.client_pk_hex, "nip44_encrypt_b64", binary,
             "crypto-binary", now);
  n46_expect_last_audit(&f, "nip44_encrypt_b64", "ok", "ok");
  n46_crypto(&f, other_sk, other_pk, "nip44_encrypt_b64", binary,
             "crypto-binary-non-owner", now);
  n46_expect_last_audit(&f, "nip44_encrypt_b64", "error", "crypto_failed");
  CHECK(test_crypt_bound_client(f.ks, "stew", f.client_pk_hex,
      "nip44_encrypt_b64", f.stew_pk_hex, binary, &ciphertext) == 0);
  n46_crypto(&f, f.client_sk_hex, f.client_pk_hex, "nip44_decrypt", ciphertext,
             "crypto-binary-text", now);
  n46_expect_last_audit(&f, "nip44_decrypt", "error", "invalid_plaintext");
  n46_crypto(&f, f.client_sk_hex, f.client_pk_hex, "nip44_decrypt_b64", ciphertext,
             "crypto-binary-decrypt", now);
  n46_expect_last_audit(&f, "nip44_decrypt_b64", "ok", "ok");
  n46_crypto(&f, other_sk, other_pk, "nip44_decrypt_b64", ciphertext,
             "crypto-binary-decrypt-non-owner", now);
  n46_expect_last_audit(&f, "nip44_decrypt_b64", "error", "crypto_failed");
  g_free(ciphertext);
  g_free(binary);
  const uint8_t invalid_utf8[] = {0xff, 0xfe, 0x80};
  binary = g_base64_encode(invalid_utf8, sizeof(invalid_utf8));
  CHECK(test_crypt_bound_client(f.ks, "stew", f.client_pk_hex,
      "nip44_encrypt_b64", f.stew_pk_hex, binary, &ciphertext) == 0);
  n46_crypto(&f, f.client_sk_hex, f.client_pk_hex, "nip44_decrypt", ciphertext,
             "crypto-invalid-utf8", now);
  n46_expect_last_audit(&f, "nip44_decrypt", "error", "invalid_plaintext");
  n46_crypto(&f, f.client_sk_hex, f.client_pk_hex, "nip44_decrypt_b64", ciphertext,
             "crypto-invalid-utf8-b64", now);
  n46_expect_last_audit(&f, "nip44_decrypt_b64", "ok", "ok");
  g_free(ciphertext);
  g_free(binary);

  signet_nip46_server_free(f.srv);
  n46_new_server(&f);
  n46_crypto(&f, f.client_sk_hex, f.client_pk_hex, "nip44_encrypt", "after restart",
             "crypto-restart", now);
  n46_expect_last_audit(&f, "nip44_encrypt", "ok", "ok");

  /* Transfer: the former owner is rejected, the new owner works. */
  CHECK(signet_key_store_writer_acquire(f.ks, "stew", other_pk, &epoch) == 0);
  n46_crypto(&f, f.client_sk_hex, f.client_pk_hex, "nip44_encrypt", "stale",
             "crypto-former-owner", now);
  n46_expect_last_audit(&f, "nip44_encrypt", "error", "crypto_failed");
  n46_crypto(&f, other_sk, other_pk, "nip44_encrypt", "current",
             "crypto-new-owner", now);
  n46_expect_last_audit(&f, "nip44_encrypt", "ok", "ok");
  int64_t revoked = 0;
  CHECK(signet_key_store_writer_revoke(f.ks, "stew", &revoked) == 0);
  n46_crypto(&f, other_sk, other_pk, "nip44_encrypt", "secret",
             "crypto-revoked", now);
  n46_expect_last_audit(&f, "nip44_encrypt", "error", "crypto_failed");
  sodium_memzero(other_sk, sizeof(other_sk));
  n46_teardown(&f);
  printf("test_fenced_nip46_nip44_contract: PASS\n");
}

static void test_fenced_nip46_signing_contract(void) {
  N46Fixture f;
  n46_setup(&f);
  int64_t now = (int64_t)time(NULL);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex,
                    "one-time-secret", "lease-connect", now));
  char other_sk[65], other_pk[65];
  gen_keypair_hex(other_sk, other_pk);
  SignetStore *store = signet_key_store_get_store(f.ks);
  CHECK(signet_store_reissue_connect_secret(store, "stew", "other-secret", now) == 0);
  CHECK(n46_connect(&f, other_sk, other_pk, "other-secret", "other-connect", now));
  char *event = g_strdup_printf(
      "{\\\"kind\\\":1,\\\"created_at\\\":%lld,\\\"tags\\\":[],\\\"content\\\":\\\"lease test\\\"}",
      (long long)now);
  /* Standard NIP-46 shape: params = [event_json]. */
  char *sign = g_strdup_printf(
      "{\"id\":\"sign\",\"method\":\"sign_event\",\"params\":[\"%s\"]}", event);
  gint signed_before = g_atomic_int_get(&g_signet_metrics.sign_total);
  /* Never fenced: any bound client signs. */
  (void)n46_send(&f, other_sk, other_pk, sign, "unfenced-other", now);
  (void)n46_send(&f, f.client_sk_hex, f.client_pk_hex, sign, "unfenced-client", now);
  CHECK(g_atomic_int_get(&g_signet_metrics.sign_total) == signed_before + 2);

  int64_t epoch = 0;
  CHECK(signet_key_store_writer_acquire(f.ks, "stew", f.client_pk_hex, &epoch) == 0);
  CHECK(epoch == 1);
  (void)n46_send(&f, other_sk, other_pk, sign, "fenced-non-owner", now);
  n46_expect_last_audit(&f, "sign_event", "error", "sign_failed");
  CHECK(g_atomic_int_get(&g_signet_metrics.sign_total) == signed_before + 2);
  (void)n46_send(&f, f.client_sk_hex, f.client_pk_hex, sign, "fenced-owner", now);
  n46_expect_last_audit(&f, "sign_event", "ok", "ok");
  CHECK(g_atomic_int_get(&g_signet_metrics.sign_total) == signed_before + 3);
  const char *bad_kind =
      "{\"id\":\"bad-kind\",\"method\":\"sign_event\",\"params\":[\"{\\\"kind\\\":1.5,\\\"created_at\\\":1,\\\"tags\\\":[],\\\"content\\\":\\\"x\\\"}\"]}";
  (void)n46_send(&f, f.client_sk_hex, f.client_pk_hex, bad_kind,
                 "lease-bad-kind", now);
  CHECK(g_atomic_int_get(&g_signet_metrics.sign_total) == signed_before + 3);
  /* There is no lease-renewal NIP-46 method. */
  (void)n46_send(&f, f.client_sk_hex, f.client_pk_hex,
      "{\"id\":\"renew\",\"method\":\"writer_renew\",\"params\":[\"1\"]}",
      "lease-renew", now);
  n46_expect_last_audit(&f, "writer_renew", "error", "unsupported_method");

  /* Transfer to the other client; the former owner is rejected. */
  CHECK(signet_key_store_writer_acquire(f.ks, "stew", other_pk, &epoch) == 0);
  CHECK(epoch == 2);
  (void)n46_send(&f, f.client_sk_hex, f.client_pk_hex, sign, "former-owner", now);
  n46_expect_last_audit(&f, "sign_event", "error", "sign_failed");
  (void)n46_send(&f, other_sk, other_pk, sign, "new-owner", now);
  n46_expect_last_audit(&f, "sign_event", "ok", "ok");
  CHECK(g_atomic_int_get(&g_signet_metrics.sign_total) == signed_before + 4);
  /* The former owner can never be reassigned, so its stale requests can
   * never pass the owner check again. */
  CHECK(signet_key_store_writer_acquire(f.ks, "stew", f.client_pk_hex, &epoch) != 0);
  int64_t next_epoch = 0;
  CHECK(signet_key_store_writer_revoke(f.ks, "stew", &next_epoch) == 0);
  (void)n46_send(&f, other_sk, other_pk, sign, "revoked", now);
  n46_expect_last_audit(&f, "sign_event", "error", "sign_failed");
  CHECK(g_atomic_int_get(&g_signet_metrics.sign_total) == signed_before + 4);
  sodium_memzero(other_sk, sizeof(other_sk));
  g_free(event);
  g_free(sign);
  n46_teardown(&f);
  printf("test_fenced_nip46_signing_contract: PASS\n");
}

/* 2 + 3 + 4 + 5: pairing persists; restarts and stale secrets reconnect. */
static void test_pair_once_reconnect_freely(void) {
  N46Fixture f;
  n46_setup(&f);
  int64_t now = 1752380000;

  /* First connect: valid secret → allowed, secret consumed, binding stored. */
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e1", now) == true);
  char *bound = n46_read_binding(&f, f.client_pk_hex, now);
  CHECK(bound && strcmp(bound, "stew") == 0);
  g_free(bound);
  {
    char *agent = NULL;
    CHECK(test_admit_client(f.ks, "one-time-secret", f.client_pk_hex, now, &agent) == 1);
    CHECK(agent == NULL);
  }

  /* Daemon restart: fresh server object, empty RAM sessions, same store.
   * A request (no connect first!) resolves via the persistent binding. */
  signet_nip46_server_free(f.srv);
  n46_new_server(&f);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e2", now) == true);

  /* Restarted plugin behavior: connect with the STALE consumed secret —
   * accepted because it hashes to the client's OWN recorded pairing secret. */
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e3", now) == true);

  /* Secretless reconnect also works. */
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e4", now) == true);

  /* An ARBITRARY wrong secret from the bound client is rejected — stale
   * fallback only honors the client's own former secret, so probing and
   * misconfiguration surface as auth_failed instead of being masked. */
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "totally-wrong", "e5", now) == false);

  n46_teardown(&f);
  printf("test_pair_once_reconnect_freely: PASS\n");
}

/* 6: unbound clients cannot connect without a valid secret or do requests. */
static void test_unbound_client_rejected(void) {
  N46Fixture f;
  n46_setup(&f);
  int64_t now = 1752380000;

  char rando_sk[65], rando_pk[65];
  gen_keypair_hex(rando_sk, rando_pk);

  CHECK(n46_connect(&f, rando_sk, rando_pk, NULL, "e1", now) == false);
  CHECK(n46_connect(&f, rando_sk, rando_pk, "wrong-secret", "e2", now) == false);
  CHECK(n46_get_public_key(&f, rando_sk, rando_pk, "e3", now) == false);
  CHECK(n46_read_binding(&f, rando_pk, now) == NULL);

  sodium_memzero(rando_sk, sizeof(rando_sk));
  n46_teardown(&f);
  printf("test_unbound_client_rejected: PASS\n");
}

/* 7: revoked binding is dead immediately; a fresh secret re-pairs. */
static void test_revoked_binding_and_repair(void) {
  N46Fixture f;
  n46_setup(&f);
  int64_t now = 1752380000;

  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e1", now) == true);

  /* Revoke the binding (as agent/revoke-client would). */
  SignetStore *st = signet_key_store_get_store(f.ks);
  CHECK(signet_store_revoke_client(st, f.client_pk_hex, now) == 0);

  /* Requests and secretless/stale reconnects are rejected at once — the
   * persistent table is authoritative, RAM session notwithstanding. */
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e2", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e3", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e4", now) == false);

  /* Re-pair with a freshly reissued one-time secret. */
  char re_pk[65] = {0};
  char *fresh = NULL;
  CHECK(signet_key_store_reissue_connect_secret(f.ks, "stew", NULL, NULL, NULL, 0,
                                                 re_pk, &fresh, NULL) == 0);
  CHECK(fresh != NULL);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, fresh, "e5", now) == true);
  char *bound = n46_read_binding(&f, f.client_pk_hex, now);
  CHECK(bound && strcmp(bound, "stew") == 0);
  g_free(bound);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e6", now) == true);

  sodium_memzero(fresh, strlen(fresh));
  g_free(fresh);
  n46_teardown(&f);
  printf("test_revoked_binding_and_repair: PASS\n");
}

/* 8: full agent revocation revokes its client bindings. */
static void test_agent_revocation_revokes_bindings(void) {
  N46Fixture f;
  n46_setup(&f);
  int64_t now = 1752380000;

  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e1", now) == true);

  SignetStore *st = signet_key_store_get_store(f.ks);
  CHECK(signet_revoke_agent(st, f.ks, NULL, NULL, "stew", f.stew_pk_hex,
                             "test revoke", now) == 0);

  CHECK(n46_read_binding(&f, f.client_pk_hex, now) == NULL);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e2", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e3", now) == false);

  n46_teardown(&f);
  printf("test_agent_revocation_revokes_bindings: PASS\n");
}

/* Suspension precedence: a deny-listed (not revoked) agent's bound client is
 * refused on requests AND reconnects; lifting the entry restores service. */
static void test_suspended_agent_binding_refused(void) {
  N46Fixture f;
  n46_setup(&f);
  int64_t now = 1752380000;

  SignetStore *st = signet_key_store_get_store(f.ks);
  SignetDenyList *deny = signet_deny_list_new(st);
  CHECK(deny != NULL);
  signet_nip46_server_set_deny_list(f.srv, deny);

  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e1", now) == true);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e2", now) == true);

  /* Suspend. */
  deny = test_set_denied(st, deny, f.stew_pk_hex, "stew", now, true);
  signet_nip46_server_set_deny_list(f.srv, deny);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e3", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e4", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e5", now) == false);

  /* Lift. */
  deny = test_set_denied(st, deny, f.stew_pk_hex, NULL, now, false);
  signet_nip46_server_set_deny_list(f.srv, deny);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e6", now) == true);

  signet_nip46_server_set_deny_list(f.srv, NULL);
  signet_deny_list_free(deny);
  n46_teardown(&f);
  printf("test_suspended_agent_binding_refused: PASS\n");
}

/* Identity pin: rotating the agent's key invalidates existing bindings — a
 * client bound to the OLD identity gets nothing toward the new one. */
static void test_rotation_invalidates_binding(void) {
  N46Fixture f;
  n46_setup(&f);
  int64_t now = 1752380000;

  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e1", now) == true);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e2", now) == true);

  char new_pk[65] = {0};
  CHECK(signet_key_store_rotate_agent(f.ks, "stew", new_pk, sizeof(new_pk)) == 0);

  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e3", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e4", now) == false);

  n46_teardown(&f);
  printf("test_rotation_invalidates_binding: PASS\n");
}

/* Resurrection guard: revoke the agent, then reprovision the SAME agent_id
 * under a new key — the old client's binding must convey nothing. */
static void test_reprovision_does_not_resurrect_binding(void) {
  N46Fixture f;
  n46_setup(&f);
  int64_t now = 1752380000;

  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e1", now) == true);

  SignetStore *st = signet_key_store_get_store(f.ks);
  CHECK(signet_revoke_agent(st, f.ks, NULL, NULL, "stew", f.stew_pk_hex,
                             "test revoke", now) == 0);

  /* Reprovision the same agent_id with a brand-new identity. */
  char sk2[65], pk2[65];
  gen_keypair_hex(sk2, pk2);
  uint8_t sk2_raw[32];
  CHECK(hex_to_bytes(sk2, sk2_raw, 32) == 0);
  char out_pk[65] = {0};
  CHECK(signet_key_store_adopt_agent(f.ks, "stew", sk2_raw, pk2,
                                      "new-secret", f.bunker_pk_hex,
                                      NULL, 0, out_pk, NULL) == SIGNET_ADOPT_OK);
  sodium_memzero(sk2_raw, sizeof(sk2_raw));
  sodium_memzero(sk2, sizeof(sk2));

  /* The old client's binding is both revoked AND pinned to the dead
   * identity — requests and secretless reconnects fail. */
  CHECK(n46_read_binding(&f, f.client_pk_hex, now) == NULL);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e2", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e3", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e4", now) == false);

  /* The client CAN re-pair with the new identity's fresh secret. */
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "new-secret", "e5", now) == true);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e6", now) == true);

  n46_teardown(&f);
  printf("test_reprovision_does_not_resurrect_binding: PASS\n");
}

/* ------------- reconnect, both modes (cache-only: nostrc-xjznk) ------------ */

static const char *n46_mode_name(bool cache_only) {
  return cache_only ? "cache-only" : "persistent";
}

/* 9: a paired client reconnects with no secret or its own spent secret —
 * across a fresh NIP-46 server object too — and is served throughout; an
 * arbitrary wrong secret is refused. */
static void test_reconnect_own_or_no_secret(bool cache_only) {
  N46Fixture f;
  n46_setup_mode(&f, cache_only);
  int64_t now = 1752380000;

  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e0", now) == false);
  n46_expect_binding(&f, f.client_pk_hex, NULL, now);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e1", now) == true);
  n46_expect_binding(&f, f.client_pk_hex, "stew", now);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e2", now) == true);

  /* The secret is single-use: no other client can pair with it now. */
  {
    char other_sk[65], other_pk[65];
    gen_keypair_hex(other_sk, other_pk);
    CHECK(n46_connect(&f, other_sk, other_pk, "one-time-secret", "e3", now) == false);
    n46_expect_binding(&f, other_pk, NULL, now);
    sodium_memzero(other_sk, sizeof(other_sk));
  }

  /* Reload/restart of the client (same key): re-sends its spent secret... */
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e4", now) == true);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e5", now) == true);
  /* ...or omits it. */
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e6", now) == true);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e7", now) == true);

  /* The binding belongs to the signer, not the NIP-46 server object. */
  signet_nip46_server_free(f.srv);
  n46_new_server(&f);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e8", now) == true);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e9", now) == true);

  /* A wrong secret is surfaced, not masked by the binding. */
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "totally-wrong", "e10", now) == false);
  n46_expect_last_audit(&f, "connect", "error", "auth_failed");
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e11", now) == true);

  n46_teardown(&f);
  printf("test_reconnect_own_or_no_secret (%s): PASS\n", n46_mode_name(cache_only));
}

/* 10a: another client's secret — spent or pending — never authorizes this
 * client: neither a fresh client nor one bound to a different agent can use
 * it to reconnect or to reach that secret's agent. */
static void test_reconnect_foreign_secret_refused(bool cache_only) {
  N46Fixture f;
  n46_setup_mode(&f, cache_only);
  int64_t now = 1752380000;

  char ops_sk[65], ops_pk[65], other_sk[65], other_pk[65];
  gen_keypair_hex(ops_sk, ops_pk);
  gen_keypair_hex(other_sk, other_pk);
  n46_adopt(&f, "ops", ops_sk, ops_pk, "ops-secret");

  /* client pairs with stew; other pairs with ops. */
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e1", now) == true);
  CHECK(n46_connect(&f, other_sk, other_pk, "ops-secret", "e2", now) == true);

  /* Each re-sending the OTHER client's spent secret is refused... */
  CHECK(n46_connect(&f, other_sk, other_pk, "one-time-secret", "e3", now) == false);
  n46_expect_last_audit(&f, "connect", "error", "auth_failed");
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "ops-secret", "e4", now) == false);
  n46_expect_last_audit(&f, "connect", "error", "auth_failed");

  /* ...and moves neither binding: each still resolves to its own agent. */
  n46_expect_binding(&f, f.client_pk_hex, "stew", now);
  n46_expect_binding(&f, other_pk, "ops", now);
  CHECK(n46_connect(&f, other_sk, other_pk, NULL, "e5", now) == true);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e6", now) == true);
  CHECK(n46_get_public_key(&f, other_sk, other_pk, "e7", now) == true);

  /* A third, unpaired client gets nothing from either spent secret. */
  char third_sk[65], third_pk[65];
  gen_keypair_hex(third_sk, third_pk);
  CHECK(n46_connect(&f, third_sk, third_pk, "one-time-secret", "e8", now) == false);
  CHECK(n46_connect(&f, third_sk, third_pk, "ops-secret", "e9", now) == false);
  CHECK(n46_get_public_key(&f, third_sk, third_pk, "e10", now) == false);
  n46_expect_last_audit(&f, "get_public_key", "error", "not_connected");
  n46_expect_binding(&f, third_pk, NULL, now);

  sodium_memzero(ops_sk, sizeof(ops_sk));
  sodium_memzero(other_sk, sizeof(other_sk));
  sodium_memzero(third_sk, sizeof(third_sk));
  n46_teardown(&f);
  printf("test_reconnect_foreign_secret_refused (%s): PASS\n", n46_mode_name(cache_only));
}

/* 10b: an unknown client is refused with no secret, a wrong secret, or a
 * request, and does not consume the pending secret by trying. */
static void test_reconnect_unknown_client_refused(bool cache_only) {
  N46Fixture f;
  n46_setup_mode(&f, cache_only);
  int64_t now = 1752380000;

  char rando_sk[65], rando_pk[65];
  gen_keypair_hex(rando_sk, rando_pk);

  CHECK(n46_connect(&f, rando_sk, rando_pk, NULL, "e1", now) == false);
  n46_expect_last_audit(&f, "connect", "error", "auth_failed");
  CHECK(n46_connect(&f, rando_sk, rando_pk, "wrong-secret", "e2", now) == false);
  n46_expect_last_audit(&f, "connect", "error", "auth_failed");
  CHECK(n46_get_public_key(&f, rando_sk, rando_pk, "e3", now) == false);
  n46_expect_last_audit(&f, "get_public_key", "error", "not_connected");
  n46_expect_binding(&f, rando_pk, NULL, now);

  /* The real client can still pair with the untouched secret. */
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e4", now) == true);

  sodium_memzero(rando_sk, sizeof(rando_sk));
  n46_teardown(&f);
  printf("test_reconnect_unknown_client_refused (%s): PASS\n", n46_mode_name(cache_only));
}

/* 11: cache-only bindings are pinned to the identity they were made against:
 * rotate-key, and revoke followed by re-adopting the SAME agent_id, both
 * leave the old client with nothing until it pairs with a fresh secret. */
static void test_cache_only_identity_change_invalidates(void) {
  N46Fixture f;
  n46_setup_mode(&f, true);
  int64_t now = 1752380000;

  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e1", now) == true);

  char new_pk[65] = {0};
  CHECK(signet_key_store_rotate_agent(f.ks, "stew", new_pk, sizeof(new_pk)) == 0);
  n46_expect_binding(&f, f.client_pk_hex, NULL, now);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e2", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e3", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e4", now) == false);

  /* Revoke, then re-adopt the ORIGINAL key under the same agent_id: the old
   * binding must not come back even though the identity pubkey matches. */
  CHECK(signet_key_store_revoke_agent(f.ks, "stew") == 0);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e5", now) == false);
  n46_adopt(&f, "stew", f.stew_sk_hex, f.stew_pk_hex, "fresh-secret");
  n46_expect_binding(&f, f.client_pk_hex, NULL, now);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e6", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e7", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e8", now) == false);

  /* The fresh secret re-pairs; then the usual reconnects work again. */
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "fresh-secret", "e9", now) == true);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "fresh-secret", "e10", now) == true);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e11", now) == true);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e12", now) == true);

  /* A second agent cannot be adopted with a secret already pending. */
  char ops_sk[65], ops_pk[65];
  gen_keypair_hex(ops_sk, ops_pk);
  uint8_t ops_raw[32];
  CHECK(hex_to_bytes(ops_sk, ops_raw, 32) == 0);
  char out_pk[65] = {0};
  n46_adopt(&f, "ops", ops_sk, ops_pk, "ops-secret");
  CHECK(signet_key_store_adopt_agent(f.ks, "ops2", ops_raw, NULL, "ops-secret",
                                      f.bunker_pk_hex, NULL, 0, out_pk,
                                      NULL) != SIGNET_ADOPT_OK);
  sodium_memzero(ops_raw, sizeof(ops_raw));
  sodium_memzero(ops_sk, sizeof(ops_sk));

  n46_teardown(&f);
  printf("test_cache_only_identity_change_invalidates: PASS\n");
}

/* 12: a cache-only signer keeps nothing across a restart. The client is
 * refused until the operator re-adopts the agent (same key) with a fresh
 * secret; the old, spent secret stays refused and the fresh one pairs. */
static void test_cache_only_restart_requires_pairing(void) {
  N46Fixture f;
  n46_setup_mode(&f, true);
  int64_t now = 1752380000;

  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e1", now) == true);

  /* Restart: new key store and server, nothing persisted. */
  signet_nip46_server_free(f.srv);
  signet_key_store_free(f.ks);
  n46_open_key_store(&f);
  n46_new_server(&f);
  n46_expect_binding(&f, f.client_pk_hex, NULL, now);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e2", now) == false);
  n46_expect_last_audit(&f, "connect", "error", "auth_failed");
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e3", now) == false);

  /* Operator re-provisions the agent with a fresh secret; the client pairs. */
  n46_adopt(&f, "stew", f.stew_sk_hex, f.stew_pk_hex, "after-restart");
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e4", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e5", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "after-restart", "e6", now) == true);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e7", now) == true);

  n46_teardown(&f);
  printf("test_cache_only_restart_requires_pairing: PASS\n");
}

/* Reissues a connect secret for `agent_id` (provisioner path unless
 * `expected_pk`), returning it (g_free) or NULL with *rc set. */
static char *n46_reissue(N46Fixture *f, const char *agent_id, const char *expected_pk,
                         int *rc_out) {
  char user_pk[65] = {0};
  char *secret = NULL;
  char *uri = NULL;
  const char *relays[] = { "ws://127.0.0.1:1" };
  int rc = signet_key_store_reissue_connect_secret(f->ks, agent_id, expected_pk,
                                                   f->bunker_pk_hex, relays, 1,
                                                   user_pk, &secret, &uri);
  if (rc_out) *rc_out = rc;
  if (rc == 0) {
    char pk[65] = {0};
    CHECK(secret && strlen(secret) == 64);
    CHECK(signet_key_store_get_agent_pubkey(f->ks, agent_id, pk, sizeof(pk)));
    CHECK(strcmp(user_pk, pk) == 0);
    CHECK(uri && g_str_has_prefix(uri, "bunker://") && strstr(uri, secret) != NULL);
  } else {
    CHECK(secret == NULL && uri == NULL);
  }
  if (uri) {
    sodium_memzero(uri, strlen(uri));
    g_free(uri);
  }
  return secret;
}

static void n46_free_secret(char *secret) {
  if (!secret) return;
  sodium_memzero(secret, strlen(secret));
  g_free(secret);
}

/* 13a: cache-only rotate-key leaves the agent without a pending secret (like
 * the store row); reissue-connect mints one — provisioner or self-service
 * under the CURRENT identity — and the client re-pairs. */
static void test_cache_only_reissue_after_rotate(void) {
  N46Fixture f;
  n46_setup_mode(&f, true);
  int64_t now = 1752380000;
  int rc = 0;

  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e1", now) == true);
  CHECK(signet_key_store_ephemeral_binding_count(f.ks) == 1);

  char new_pk[65] = {0};
  CHECK(signet_key_store_rotate_agent(f.ks, "stew", new_pk, sizeof(new_pk)) == 0);
  /* Dropped by the rotate itself, not on the client's next lookup. */
  CHECK(signet_key_store_ephemeral_binding_count(f.ks) == 0);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e2", now) == false);

  /* Errors: unknown agent; self-service under the superseded identity. */
  CHECK(n46_reissue(&f, "nobody", NULL, &rc) == NULL && rc == 1);
  CHECK(n46_reissue(&f, "stew", f.stew_pk_hex, &rc) == NULL && rc == 2);

  /* Provisioner reissue, then a second one: only the latest secret pairs. */
  char *first = n46_reissue(&f, "stew", NULL, &rc);
  CHECK(first && rc == 0);
  char *second = n46_reissue(&f, "stew", new_pk, &rc); /* self-service */
  CHECK(second && rc == 0 && strcmp(first, second) != 0);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, first, "e3", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, second, "e4", now) == true);
  n46_expect_binding(&f, f.client_pk_hex, "stew", now);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e5", now) == true);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, second, "e6", now) == true);
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "e7", now) == true);

  /* A reissue keeps existing bindings; its secret pairs one more client. */
  char *third = n46_reissue(&f, "stew", NULL, &rc);
  CHECK(third && rc == 0);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e8", now) == true);
  char other_sk[65], other_pk[65];
  gen_keypair_hex(other_sk, other_pk);
  CHECK(n46_connect(&f, other_sk, other_pk, third, "e9", now) == true);
  CHECK(n46_connect(&f, other_sk, other_pk, second, "e10", now) == false);
  CHECK(signet_key_store_ephemeral_binding_count(f.ks) == 2);

  sodium_memzero(other_sk, sizeof(other_sk));
  n46_free_secret(first);
  n46_free_secret(second);
  n46_free_secret(third);
  n46_teardown(&f);
  printf("test_cache_only_reissue_after_rotate: PASS\n");
}

/* 13b: cache-only restore drops the agent's bindings and keeps a pending
 * secret (as the store row does); reissue-connect re-pairs once none is
 * pending. */
static void test_cache_only_reissue_after_restore(void) {
  N46Fixture f;
  n46_setup_mode(&f, true);
  int64_t now = 1752380000;
  int rc = 0;

  /* Restore while the adopt secret is still pending: it survives. */
  uint8_t sk_raw[32];
  CHECK(hex_to_bytes(f.stew_sk_hex, sk_raw, 32) == 0);
  char out_pk[65] = {0};
  CHECK(signet_key_store_restore_agent(f.ks, "stew", sk_raw, f.stew_pk_hex, out_pk) ==
        SIGNET_ADOPT_OK);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e1", now) == true);

  /* Restore again: binding dropped at once, no secret pending now. */
  CHECK(signet_key_store_restore_agent(f.ks, "stew", sk_raw, f.stew_pk_hex, out_pk) ==
        SIGNET_ADOPT_OK);
  sodium_memzero(sk_raw, sizeof(sk_raw));
  CHECK(signet_key_store_ephemeral_binding_count(f.ks) == 0);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e2", now) == false);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e3", now) == false);

  char *fresh = n46_reissue(&f, "stew", f.stew_pk_hex, &rc);
  CHECK(fresh && rc == 0);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, fresh, "e4", now) == true);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "e5", now) == true);

  n46_free_secret(fresh);
  n46_teardown(&f);
  printf("test_cache_only_reissue_after_restore: PASS\n");
}

/* 13c: revoke and evict drop exactly that agent's bindings at once. */
static void test_cache_only_revoke_evict_drop_bindings(void) {
  N46Fixture f;
  n46_setup_mode(&f, true);
  int64_t now = 1752380000;
  int rc = 0;

  char ops_sk[65], ops_pk[65], a_sk[65], a_pk[65], b_sk[65], b_pk[65];
  gen_keypair_hex(ops_sk, ops_pk);
  gen_keypair_hex(a_sk, a_pk);
  gen_keypair_hex(b_sk, b_pk);
  n46_adopt(&f, "ops", ops_sk, ops_pk, "ops-secret");

  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "e1", now) == true);
  char *more = n46_reissue(&f, "stew", NULL, &rc);
  CHECK(more && rc == 0);
  CHECK(n46_connect(&f, a_sk, a_pk, more, "e2", now) == true);
  CHECK(n46_connect(&f, b_sk, b_pk, "ops-secret", "e3", now) == true);
  CHECK(signet_key_store_ephemeral_binding_count(f.ks) == 3);

  CHECK(signet_key_store_revoke_agent(f.ks, "stew") == 0);
  CHECK(signet_key_store_ephemeral_binding_count(f.ks) == 1);
  n46_expect_binding(&f, b_pk, "ops", now);
  CHECK(n46_connect(&f, b_sk, b_pk, NULL, "e4", now) == true);

  CHECK(signet_key_store_evict_agent(f.ks, "ops") == 0);
  CHECK(signet_key_store_ephemeral_binding_count(f.ks) == 0);
  CHECK(n46_connect(&f, b_sk, b_pk, NULL, "e5", now) == false);

  n46_free_secret(more);
  sodium_memzero(ops_sk, sizeof(ops_sk));
  sodium_memzero(a_sk, sizeof(a_sk));
  sodium_memzero(b_sk, sizeof(b_sk));
  n46_teardown(&f);
  printf("test_cache_only_revoke_evict_drop_bindings: PASS\n");
}

#ifdef SIGNET_ENABLE_TEST_HOOKS
typedef struct {
  N46Fixture *fixture;
  char new_sk[65];
  char new_pk[65];
  unsigned int calls;
} BindingRace;

static void re_adopt_after_lookup(void *data) {
  BindingRace *race = data;
  CHECK(++race->calls == 1);
  CHECK(signet_key_store_revoke_agent(race->fixture->ks, "stew") == 0);
  n46_adopt(race->fixture, "stew", race->new_sk, race->new_pk, "new-secret");
}

static void test_re_adopt_between_lookup_and_custody(bool cache_only) {
  static const char *methods[] = {
      "get_public_key", "sign_event", "nip04_encrypt", "nip04_decrypt",
      "nip44_encrypt", "nip44_decrypt", "nip44_encrypt_b64", "nip44_decrypt_b64"
#ifdef SIGNET_ENABLE_PASSKEYS
      , "webauthn_get_info", "webauthn_make_credential", "webauthn_get_assertion",
      "webauthn_export", "webauthn_import"
#endif
  };
  for (size_t i = 0; i < G_N_ELEMENTS(methods); i++) {
    N46Fixture f;
    n46_setup_mode(&f, cache_only);
    int64_t now = 1752380000;
    CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex,
                      "one-time-secret", "race-connect", now));
    BindingRace race = {.fixture = &f};
    gen_keypair_hex(race.new_sk, race.new_pk);
    signet_nip46_server_set_after_binding_hook(f.srv, re_adopt_after_lookup, &race);
    if (strcmp(methods[i], "get_public_key") == 0) {
      (void)n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "race-key", now);
    } else if (strcmp(methods[i], "sign_event") == 0) {
      const char *req = "{\"id\":\"race-sign\",\"method\":\"sign_event\",\"params\":[\"{\\\"kind\\\":1,\\\"created_at\\\":1752380000,\\\"tags\\\":[],\\\"content\\\":\\\"x\\\"}\"]}";
      (void)n46_send(&f, f.client_sk_hex, f.client_pk_hex, req, "race-sign", now);
#ifdef SIGNET_ENABLE_PASSKEYS
    } else if (g_str_has_prefix(methods[i], "webauthn_")) {
      char *req = g_strdup_printf(
          "{\"id\":\"race-fido\",\"method\":\"%s\",\"params\":[\"{}\"]}", methods[i]);
      (void)n46_send(&f, f.client_sk_hex, f.client_pk_hex, req, "race-fido", now);
      g_free(req);
#endif
    } else {
      n46_crypto(&f, f.client_sk_hex, f.client_pk_hex, methods[i],
                 "input", "race-crypto", now);
    }
    CHECK(race.calls == 1);
    n46_expect_last_audit(&f, methods[i], "error", "not_connected");
    signet_nip46_server_set_after_binding_hook(f.srv, NULL, NULL);
    CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex,
                      "new-secret", "race-repair", now));
    sodium_memzero(race.new_sk, sizeof(race.new_sk));
    n46_teardown(&f);
  }
  printf("test_re_adopt_between_lookup_and_custody (%s): PASS\n",
         n46_mode_name(cache_only));
}
#endif

static void test_spent_secret_reuse_rejected(bool cache_only) {
  N46Fixture f;
  n46_setup_mode(&f, cache_only);
  int64_t now = 1752380000;
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex,
                    "one-time-secret", "spent-1", now));
  char other_sk[65], other_pk[65], out_pk[65] = {0};
  uint8_t other_raw[32];
  gen_keypair_hex(other_sk, other_pk);
  CHECK(hex_to_bytes(other_sk, other_raw, sizeof(other_raw)) == 0);
  CHECK(signet_key_store_adopt_agent(f.ks, "ops", other_raw, other_pk,
      "one-time-secret", f.bunker_pk_hex, NULL, 0, out_pk, NULL) != SIGNET_ADOPT_OK);
  CHECK(signet_key_store_adopt_agent(f.ks, "ops", other_raw, other_pk,
      "distinct-secret", f.bunker_pk_hex, NULL, 0, out_pk, NULL) == SIGNET_ADOPT_OK);
#ifdef SIGNET_ENABLE_TEST_HOOKS
  int rc = 0;
  signet_key_store_test_next_reissue_secret(f.ks, "one-time-secret");
  CHECK(n46_reissue(&f, "ops", NULL, &rc) == NULL && rc != 0);
  signet_key_store_test_next_reissue_secret(f.ks, "distinct-secret");
  CHECK(n46_reissue(&f, "stew", NULL, &rc) == NULL && rc != 0);
  signet_key_store_test_next_reissue_secret(f.ks, "distinct-secret");
  CHECK(n46_reissue(&f, "ops", NULL, &rc) == NULL && rc != 0);
  char *fresh = n46_reissue(&f, "stew", NULL, &rc);
  CHECK(fresh && rc == 0);
  CHECK(n46_connect(&f, other_sk, other_pk, fresh, "spent-2", now));
  n46_free_secret(fresh);
  fresh = n46_reissue(&f, "stew", NULL, &rc);
  CHECK(fresh && rc == 0);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, fresh, "spent-rebind", now));
  n46_free_secret(fresh);
#endif
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "spent-3", now));
  CHECK(signet_key_store_revoke_agent(f.ks, "stew") == 0);
  char new_sk[65], new_pk[65];
  uint8_t new_raw[32];
  gen_keypair_hex(new_sk, new_pk);
  CHECK(hex_to_bytes(new_sk, new_raw, sizeof(new_raw)) == 0);
  CHECK(signet_key_store_adopt_agent(f.ks, "stew", new_raw, new_pk,
      "one-time-secret", f.bunker_pk_hex, NULL, 0, out_pk, NULL) != SIGNET_ADOPT_OK);
  /* Different key and different secret remain usable after the refusal. */
  CHECK(signet_key_store_adopt_agent(f.ks, "stew", new_raw, new_pk,
      "revived-secret", f.bunker_pk_hex, NULL, 0, out_pk, NULL) == SIGNET_ADOPT_OK);
  sodium_memzero(new_raw, sizeof(new_raw));
  sodium_memzero(new_sk, sizeof(new_sk));
  sodium_memzero(other_raw, sizeof(other_raw));
  sodium_memzero(other_sk, sizeof(other_sk));
  n46_teardown(&f);
  printf("test_spent_secret_reuse_rejected (%s): PASS\n", n46_mode_name(cache_only));
}

static void test_nip46_replay_capacity(bool cache_only) {
  N46Fixture f; n46_setup_mode(&f, cache_only);
  signet_nip46_server_free(f.srv);
  SignetReplayCacheConfig cfg = {.max_entries = 3, .ttl_seconds = 600,
    .skew_seconds = 120, .max_entries_per_scope = 2, .refuse_when_full = true};
  f.replay = signet_replay_cache_new(&cfg); CHECK(f.replay);
  n46_new_server(&f);
  int64_t now = time(NULL);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "pair", now));
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "first", now));
  CHECK(!n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "quota", now));
  n46_expect_last_audit(&f, "unknown", "error", "replay_full");
  char second_sk[65], second_pk[65]; gen_keypair_hex(second_sk, second_pk);
  char *fresh = NULL; char agent_pk[65];
  CHECK(signet_key_store_reissue_connect_secret(f.ks, "stew", NULL, f.bunker_pk_hex,
    NULL, 0, agent_pk, &fresh, NULL) == 0 && fresh);
  CHECK(n46_connect(&f, second_sk, second_pk, fresh, "second-pair", now));
  sodium_memzero(fresh, strlen(fresh)); g_free(fresh);
  CHECK(!n46_get_public_key(&f, second_sk, second_pk, "global-full", now));
  n46_expect_last_audit(&f, "unknown", "error", "replay_full");
  CHECK(!n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "first", now));
  n46_expect_last_audit(&f, "unknown", "error", "replay_duplicate");
  CHECK(!n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, NULL, now));
  n46_expect_last_audit(&f, "unknown", "error", "replay_invalid");
  n46_expect_binding(&f, f.client_pk_hex, "stew", now);
  sodium_memzero(second_sk, sizeof(second_sk));
  n46_teardown(&f);
  puts("test_nip46_replay_capacity: PASS");
}




static void test_replay_refused_pairing(bool cache_only) {
  N46Fixture f; n46_setup_mode(&f, cache_only);
  signet_nip46_server_free(f.srv);
  SignetReplayCacheConfig cfg = {.max_entries = 1, .ttl_seconds = 600,
    .skew_seconds = 120, .max_entries_per_scope = 1, .refuse_when_full = true};
  f.replay = signet_replay_cache_new(&cfg); CHECK(f.replay); n46_new_server(&f);
  int64_t now = time(NULL);
  const char *codes[] = {"replay_too_old", "replay_in_future", "replay_invalid",
                         "replay_full", "replay_duplicate"};
  for (int i = 0; i < 5; i++) {
    f.request_created_at = i == 0 ? now - 121 : i == 1 ? now + 121 : now;
    if (i == 3) {
      /* Fill with a valid but unbound request; no pairing authority is spent. */
      CHECK(!n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "occupied", now));
    }
    CHECK(!n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret",
                       i == 2 ? NULL : i == 4 ? "occupied" : "refused", now));
    n46_expect_last_audit(&f, "unknown", "error", codes[i]);
    n46_expect_binding(&f, f.client_pk_hex, NULL, now);
  }
  /* Removing just the replay fixture permits exactly the original secret. */
  signet_nip46_server_free(f.srv);
  signet_replay_cache_free(f.replay); f.replay = NULL; n46_new_server(&f);
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "allowed", now));
  n46_teardown(&f);
  printf("test_replay_refused_pairing (%s): PASS\n", n46_mode_name(cache_only));
}

static bool admit_pairing(const char *agent_id, const char *pubkey, void *data) {
  CHECK(agent_id && pubkey && strlen(pubkey) == 64);
  return *(bool *)data;
}

typedef struct {
  N46Fixture *f;
  const char *client;
  GMutex *mu;
  GCond *ready;
  int *waiting;
  bool *go;
  int rc;
} PairRace;

static gpointer pair_racer(gpointer data) {
  PairRace *w = data;
  g_mutex_lock(w->mu);
  ++*w->waiting; g_cond_broadcast(w->ready);
  while (!*w->go) g_cond_wait(w->ready, w->mu);
  g_mutex_unlock(w->mu);
  bool allow = true;
  char *agent = NULL;
  w->rc = signet_key_store_admit_connect_client(w->f->ks, "one-time-secret",
      w->client, time(NULL), admit_pairing, &allow, &agent);
  CHECK(w->rc != 0 || g_strcmp0(agent, "stew") == 0);
  g_free(agent);
  return NULL;
}

static void test_atomic_pairing_admission(bool cache_only) {
  N46Fixture f; n46_setup_mode(&f, cache_only);
  int64_t now = time(NULL);
  bool allow = false;
  char *agent = NULL;
  CHECK(signet_key_store_admit_connect_client(f.ks, "one-time-secret",
      f.client_pk_hex, now, admit_pairing, &allow, &agent) == 2);
  CHECK(agent == NULL);
  n46_expect_binding(&f, f.client_pk_hex, NULL, now);
  if (!cache_only) {
    /* A failure after admission must roll back consumption and the binding. */
    sqlite3 *db = signet_store_get_db(signet_key_store_get_store(f.ks));
    CHECK(sqlite3_exec(db, "CREATE TEMP TRIGGER refuse_pair BEFORE INSERT ON agent_clients "
        "BEGIN SELECT RAISE(ABORT, 'injected binding failure'); END;", NULL, NULL, NULL) == SQLITE_OK);
    allow = true;
    CHECK(signet_key_store_admit_connect_client(f.ks, "one-time-secret",
        f.client_pk_hex, now, admit_pairing, &allow, &agent) == -1);
    CHECK(agent == NULL);
    n46_expect_binding(&f, f.client_pk_hex, NULL, now);
    CHECK(sqlite3_exec(db, "DROP TRIGGER refuse_pair;", NULL, NULL, NULL) == SQLITE_OK);
  }
  /* Concurrent clients cannot both claim a pending secret. No sleeps/order
   * assumptions: start both at a condition barrier and inspect final state. */
  char sk[65], pk[65]; gen_keypair_hex(sk, pk);
  GMutex mu; GCond ready; g_mutex_init(&mu); g_cond_init(&ready);
  int waiting = 0; bool go = false;
  PairRace a = {&f, f.client_pk_hex, &mu, &ready, &waiting, &go, -2};
  PairRace b = {&f, pk, &mu, &ready, &waiting, &go, -2};
  GThread *ta = g_thread_new("pair-a", pair_racer, &a);
  GThread *tb = g_thread_new("pair-b", pair_racer, &b);
  g_mutex_lock(&mu);
  while (waiting != 2) g_cond_wait(&ready, &mu);
  go = true; g_cond_broadcast(&ready); g_mutex_unlock(&mu);
  g_thread_join(ta); g_thread_join(tb);
  CHECK((a.rc == 0 && b.rc == 1) || (a.rc == 1 && b.rc == 0));
  n46_expect_binding(&f, f.client_pk_hex, a.rc == 0 ? "stew" : NULL, now);
  n46_expect_binding(&f, pk, b.rc == 0 ? "stew" : NULL, now);
  g_cond_clear(&ready); g_mutex_clear(&mu); sodium_memzero(sk, sizeof(sk));
  n46_teardown(&f);
  printf("test_atomic_pairing_admission (%s): PASS\n", n46_mode_name(cache_only));
}

/* A refusal must not spend pairing authority, including an attempted rebind. */
static void test_refused_pairing_preserves_secret(bool cache_only, bool policy_deny) {
  N46Fixture f; n46_setup_mode(&f, cache_only);
  int64_t now = time(NULL);
  SignetStore *st = signet_key_store_get_store(f.ks);
  char *deny_path = NULL;
  if (!st) {
    deny_path = make_temp_path("/tmp/signet-test-n46deny-XXXXXX.db");
    SignetStoreConfig cfg = {.db_path = deny_path, .master_key = MASTER_KEY};
    st = signet_store_open(&cfg); CHECK(st);
  }
  SignetDenyList *deny = signet_deny_list_new(st); CHECK(deny);
  signet_nip46_server_set_deny_list(f.srv, deny);
  if (policy_deny) {
    /* No identity rule: the engine's configured default is DENY. */
    char sk[65], pk[65]; gen_keypair_hex(sk, pk);
    n46_adopt(&f, "unlisted", sk, pk, "refused-secret");
    sodium_memzero(sk, sizeof(sk));
  } else {
    deny = test_set_denied(st, deny, f.stew_pk_hex, "stew", now, true);
    signet_nip46_server_set_deny_list(f.srv, deny);
  }
  const char *secret = policy_deny ? "refused-secret" : "one-time-secret";
  CHECK(!n46_connect(&f, f.client_sk_hex, f.client_pk_hex, secret, "denied-pair", now));
  n46_expect_last_audit(&f, "connect", "error", policy_deny ? "policy_denied" : "deny_listed");
  n46_expect_binding(&f, f.client_pk_hex, NULL, now);
  if (!cache_only) {
    SignetAgentRecord rec = {0};
    CHECK(signet_store_get_agent(st, policy_deny ? "unlisted" : "stew", &rec) == 0);
    CHECK(rec.connect_secret && strcmp(rec.connect_secret, secret) == 0);
    signet_agent_record_clear(&rec);
  }
  if (!policy_deny) {
    deny = test_set_denied(st, deny, f.stew_pk_hex, NULL, now, false);
    signet_nip46_server_set_deny_list(f.srv, deny);
    /* Lifting suspension must not activate a binding left by the refusal. */
    CHECK(!n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "no-binding", now));
    CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, secret, "allowed-pair", now));
  } else {
    /* The cache-only secret is also still pending: explicit lower-layer pairing
     * demonstrates preservation without changing the policy under test. */
    char *agent = NULL;
    int rc = test_admit_client(f.ks, secret, f.client_pk_hex, now, &agent);
    CHECK(rc == 0 && g_strcmp0(agent, "unlisted") == 0); g_free(agent);
  }
  signet_nip46_server_set_deny_list(f.srv, NULL);
  signet_deny_list_free(deny);
  if (deny_path) { signet_store_close(st); unlink(deny_path); g_free(deny_path); }
  n46_teardown(&f);
  printf("test_refused_pairing_preserves_secret (%s, %s): PASS\n",
         n46_mode_name(cache_only), policy_deny ? "policy" : "deny-list");
}

static void test_nip46_junk_replay(void) {
  N46Fixture f; n46_setup_mode(&f, true);
  signet_nip46_server_free(f.srv);
  SignetReplayCacheConfig cfg = {.max_entries = 4, .ttl_seconds = 600,
    .skew_seconds = 120, .max_entries_per_scope = 4, .refuse_when_full = true};
  f.replay = signet_replay_cache_new(&cfg); CHECK(f.replay); n46_new_server(&f);
  int64_t now = time(NULL);
  for (int i = 0; i < 2; i++) {
    CHECK(!signet_nip46_server_handle_event(f.srv, f.bunker_pk_hex, f.bunker_sk_hex,
      f.client_pk_hex, "not ciphertext", now, "junk-cipher", now));
    n46_expect_last_audit(&f, "unknown", "error", i ? "replay_duplicate" : "decrypt_failed");
  }
  for (int i = 0; i < 2; i++) {
    CHECK(!n46_send(&f, f.client_sk_hex, f.client_pk_hex, "not json", "junk-json", now));
    n46_expect_last_audit(&f, "unknown", "error", i ? "replay_duplicate" : "invalid_request");
  }
  CHECK(!signet_nip46_server_handle_event(f.srv, f.bunker_pk_hex, f.bunker_sk_hex,
    f.client_pk_hex, "not ciphertext", now - 121, "stale-junk", now));
  n46_expect_last_audit(&f, "unknown", "error", "replay_too_old");
  CHECK(!signet_nip46_server_handle_event(f.srv, f.bunker_pk_hex, f.bunker_sk_hex,
    f.client_pk_hex, "not ciphertext", now + 121, "future-junk", now));
  n46_expect_last_audit(&f, "unknown", "error", "replay_in_future");
  n46_teardown(&f);
  puts("test_nip46_junk_replay: PASS");
}

/* NIP-46 logout and switch_relays (nostrc-10knm), both backends. Neither
 * needs a method grant, only a bound session; logout acks and then ends the
 * session, so the client must pair again. */
static void test_logout_and_switch_relays(bool cache_only) {
  N46Fixture f;
  n46_setup_mode(&f, cache_only);
  int64_t now = 1752380000;

  /* A logout from a client with no session is refused like any request. */
  char rando_sk[65], rando_pk[65];
  gen_keypair_hex(rando_sk, rando_pk);
  CHECK(n46_send(&f, rando_sk, rando_pk,
                 "{\"id\":\"l0\",\"method\":\"logout\",\"params\":[]}", "l0", now) == false);
  n46_expect_last_audit(&f, "logout", "error", "not_connected");
  sodium_memzero(rando_sk, sizeof(rando_sk));

  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, "one-time-secret", "l1", now));
  n46_expect_binding(&f, f.client_pk_hex, "stew", now);

  /* A policy that pins allow_methods without either method. */
  char *err = NULL;
  CHECK(signet_policy_store_set_identity_json(f.ps, "stew",
      "{\"default\":\"deny\",\"allow_clients\":[\"*\"],"
      "\"allow_methods\":[\"get_public_key\"]}", now, &err) == 0);
  g_free(err);
  CHECK(n46_send(&f, f.client_sk_hex, f.client_pk_hex,
                 "{\"id\":\"n\",\"method\":\"nip44_encrypt\",\"params\":[\"00\",\"x\"]}",
                 "l2", now) == false);
  n46_expect_last_audit(&f, "nip44_encrypt", "error", "policy_denied");

  CHECK(n46_send(&f, f.client_sk_hex, f.client_pk_hex,
                 "{\"id\":\"s\",\"method\":\"switch_relays\",\"params\":[]}", "l3", now));
  n46_expect_last_audit(&f, "switch_relays", "ok", "ok");
  n46_expect_binding(&f, f.client_pk_hex, "stew", now);

  CHECK(n46_send(&f, f.client_sk_hex, f.client_pk_hex,
                 "{\"id\":\"l\",\"method\":\"logout\",\"params\":[]}", "l4", now));
  n46_expect_last_audit(&f, "logout", "ok", "ok");
  n46_expect_binding(&f, f.client_pk_hex, NULL, now);

  /* The session is gone: requests and a secretless reconnect are refused. */
  CHECK(n46_get_public_key(&f, f.client_sk_hex, f.client_pk_hex, "l5", now) == false);
  n46_expect_last_audit(&f, "get_public_key", "error", "not_connected");
  CHECK(n46_connect(&f, f.client_sk_hex, f.client_pk_hex, NULL, "l6", now) == false);

  n46_teardown(&f);
  printf("test_logout_and_switch_relays(%s): PASS\n", n46_mode_name(cache_only));
}

#ifdef SIGNET_ENABLE_TEST_HOOKS
typedef struct {
  char *reply;
  char *audit_content;
} Nip46JsonCapture;

static void capture_nip46_event(void *data, const char *wire) {
  Nip46JsonCapture *out = data;
  NostrEvent *evt = nostr_event_new();
  CHECK(evt && nostr_event_deserialize_compact(evt, wire, NULL));
  CHECK(nostr_event_check_signature(evt));
  char **target = nostr_event_get_kind(evt) == CAS_AUDIT ? &out->audit_content : &out->reply;
  CHECK(!*target);
  *target = g_strdup(nostr_event_get_content(evt));
  nostr_event_free(evt);
}

static void test_nip46_result_json(void) {
  N46Fixture f;
  n46_setup(&f);
  const int64_t now = time(NULL);
  const char *legacy_id = "old\"\\\001agent";
  char agent_sk[65], agent_pk[65];
  uint8_t raw[32];
  gen_keypair_hex(agent_sk, agent_pk);
  CHECK(hex_to_bytes(agent_sk, raw, sizeof(raw)) == 0);
  sodium_memzero(agent_sk, sizeof(agent_sk));
  CHECK(signet_store_put_agent_ex(signet_key_store_get_store(f.ks), legacy_id,
                                    raw, sizeof(raw), NULL, agent_pk, "adopted", now) == 0);
  sodium_memzero(raw, sizeof(raw));
  signet_nip46_server_free(f.srv);
  signet_key_store_free(f.ks);
  n46_open_key_store(&f);
  /* Pair through the production admission path; legacy IDs predate the
   * creation alphabet but stay pairable. */
  SignetStore *legacy_store = signet_key_store_get_store(f.ks);
  CHECK(signet_store_reissue_connect_secret(legacy_store, legacy_id, "legacy-secret", now) == 0);
  test_pair_store_client(legacy_store, legacy_id, "legacy-secret", f.client_pk_hex, now);
  g_autofree char *err = NULL;
  CHECK(signet_policy_store_set_identity_json(f.ps, legacy_id,
      "{\"default\":\"allow\",\"allow_clients\":[\"*\"],\"allow_methods\":[\"*\"],\"allow_kinds\":[\"*\"]}",
      now, &err) == 0);

  /* A disconnected pool supplies the exact configured URL; the observer
   * inspects the signed events that the real handler offers for publication. */
  const char *url = "wss://relay.example/quote\"backslash\\";
  SignetRelayPoolConfig rcfg = { .relays = &url, .n_relays = 1 };
  SignetRelayPool *pool = signet_relay_pool_new(&rcfg);
  CHECK(pool);
  SignetNip46ServerConfig cfg = { .identity = "bunker" };
  f.srv = signet_nip46_server_new(pool, f.pe, f.ks, f.replay, f.audit, &cfg);
  CHECK(f.srv);
  Nip46JsonCapture capture = {0};
  signet_nip46_server_set_outgoing_event_hook(f.srv, capture_nip46_event, &capture);

  CHECK(n46_send(&f, f.client_sk_hex, f.client_pk_hex,
      "{\"id\":\"relay-list\",\"method\":\"get_relays\",\"params\":[]}", "relay-list", now));
  CHECK(capture.reply && !capture.audit_content);
  uint8_t pk[32];
  CHECK(hex_to_bytes(f.client_sk_hex, raw, sizeof(raw)) == 0);
  CHECK(hex_to_bytes(f.bunker_pk_hex, pk, sizeof(pk)) == 0);
  uint8_t *plain = NULL;
  size_t plain_len = 0;
  CHECK(nostr_nip44_decrypt_v2(raw, pk, capture.reply, &plain, &plain_len) == 0);
  sodium_memzero(raw, sizeof(raw));
  g_clear_pointer(&capture.reply, g_free);
  g_autoptr(JsonParser) parser = json_parser_new();
  CHECK(json_parser_load_from_data(parser, (const char *)plain, plain_len, NULL));
  free(plain);
  JsonObject *reply = json_node_get_object(json_parser_get_root(parser));
  CHECK(reply && g_strcmp0(json_object_get_string_member(reply, "id"), "relay-list") == 0);
  JsonObject *result = json_object_get_object_member(reply, "result");
  CHECK(result && json_object_get_size(result) == 1);
  JsonObject *hints = json_object_get_object_member(result, url);
  CHECK(hints && json_object_get_boolean_member(hints, "read") &&
        json_object_get_boolean_member(hints, "write"));

  g_autofree char *sign = g_strdup_printf(
      "{\"id\":\"sign\",\"method\":\"sign_event\",\"params\":[\"{"
      "\\\"kind\\\":1,\\\"created_at\\\":%" G_GINT64_FORMAT
      ",\\\"tags\\\":[],\\\"content\\\":\\\"serialization check\\\"}\"]}", (gint64)now);
  CHECK(n46_send(&f, f.client_sk_hex, f.client_pk_hex, sign, "sign-json", now));
  CHECK(capture.reply && capture.audit_content);
  CHECK(json_parser_load_from_data(parser, capture.audit_content, -1, NULL));
  JsonObject *audit = json_node_get_object(json_parser_get_root(parser));
  CHECK(audit && json_object_get_size(audit) == 4);
  CHECK(g_strcmp0(json_object_get_string_member(audit, "agent"), legacy_id) == 0);
  CHECK(g_strcmp0(json_object_get_string_member(audit, "domain"), "signet") == 0);
  CHECK(g_strcmp0(json_object_get_string_member(audit, "type"), "sign") == 0);
  CHECK(g_strcmp0(json_object_get_string_member(audit, "status"), "ok") == 0);
  g_free(capture.reply);
  g_free(capture.audit_content);
  n46_teardown(&f);
  signet_relay_pool_free(pool);
}
#endif

int main(int argc, char **argv) {
#ifdef SIGNET_ENABLE_TEST_HOOKS
  if (argc == 2 && strcmp(argv[1], "--result-json") == 0) {
    CHECK(sodium_init() >= 0);
    test_nip46_result_json();
    return 0;
  }
#else
  (void)argc;
  (void)argv;
#endif
  test_nip46_junk_replay();
  for (int mode = 0; mode <= 1; mode++) {
    test_refused_pairing_preserves_secret(mode != 0, false);
    test_refused_pairing_preserves_secret(mode != 0, true);
    test_atomic_pairing_admission(mode != 0);
    test_replay_refused_pairing(mode != 0);
  }
  test_nip46_replay_capacity(false);
  test_nip46_replay_capacity(true);
  if (sodium_init() < 0) {
    fprintf(stderr, "sodium_init failed\n");
    return 1;
  }

  test_store_binding_lifecycle();
  test_fips_binding_route();
  for (int cache_only = 0; cache_only <= 1; cache_only++)
    test_spent_secret_reuse_rejected(cache_only != 0);
  test_pair_once_reconnect_freely();
  test_unbound_client_rejected();
  test_revoked_binding_and_repair();
  test_agent_revocation_revokes_bindings();
  test_suspended_agent_binding_refused();
  test_rotation_invalidates_binding();
  test_reprovision_does_not_resurrect_binding();
  test_fenced_nip46_signing_contract();
  test_fenced_nip46_nip44_contract();

  for (int cache_only = 0; cache_only <= 1; cache_only++) {
    test_reconnect_own_or_no_secret(cache_only);
    test_reconnect_foreign_secret_refused(cache_only);
    test_reconnect_unknown_client_refused(cache_only);
    test_logout_and_switch_relays(cache_only);
#ifdef SIGNET_ENABLE_TEST_HOOKS
    test_re_adopt_between_lookup_and_custody(cache_only);
#endif
  }
  test_cache_only_identity_change_invalidates();
  test_cache_only_restart_requires_pairing();
  test_cache_only_reissue_after_rotate();
  test_cache_only_reissue_after_restore();
  test_cache_only_revoke_evict_drop_bindings();

  printf("All client binding tests passed.\n");
  return 0;
}
