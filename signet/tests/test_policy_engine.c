/* SPDX-License-Identifier: MIT
 *
 * test_policy_engine.c - Policy engine tests
 */

#include "signet/policy_engine.h"
#include "signet/policy_store.h"
#include "signet/audit_logger.h"

#include "test_check.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <glib.h>

static void test_policy_deny_by_default(void) {
  /* Create a minimal policy store with no policies */
  SignetPolicyStore *ps = signet_policy_store_file_new("/nonexistent/path");
  CHECK(ps != NULL);

  SignetAuditLoggerConfig alc = { .path = NULL, .to_stdout = false, .flush_each_write = false };
  SignetAuditLogger *audit = signet_audit_logger_new(&alc);

  SignetPolicyEngineConfig cfg = { .default_decision = SIGNET_POLICY_DECISION_DENY };
  SignetPolicyEngine *pe = signet_policy_engine_new(ps, audit, &cfg);
  CHECK(pe != NULL);

  int64_t now = (int64_t)time(NULL);
  SignetPolicyResult result;

  /* Should deny when no policy exists */
  bool ok = signet_policy_engine_eval(pe, "nonexistent_identity", "client_pubkey", "sign_event", 1, now, &result);
  CHECK(ok == true);
  CHECK(result.decision == SIGNET_POLICY_DECISION_DENY);

  signet_policy_engine_free(pe);
  signet_audit_logger_free(audit);
  signet_policy_store_free(ps);
  printf("test_policy_deny_by_default: PASS\n");
}

static void test_policy_null_safety(void) {
  SignetPolicyResult result;

  /* NULL policy engine should fail safely */
  bool ok = signet_policy_engine_eval(NULL, "identity", "client", "method", 1, 0, &result);
  CHECK(ok == false);

  printf("test_policy_null_safety: PASS\n");
}

#define CLIENT_C "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"
#define CLIENT_D "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd"

static SignetPolicyRuleDecision decide(SignetPolicyStore *ps,
                                       const char *identity,
                                       const char *client, int kind) {
  SignetPolicyKeyView key = {
    .identity = identity, .client_pubkey_hex = client,
    .method = "sign_event", .event_kind = kind,
  };
  SignetPolicyValue v;
  CHECK(signet_policy_store_get(ps, &key, 2000000000, &v) == 0);
  return v.decision;
}

/* Review (nostrc-v13e0, HIGH): an allow list whose entries cannot be read —
 * a label, a malformed npub, a hex typo, a non-string, unparseable JSON —
 * must not vanish and turn the remaining allow_methods into "anyone may
 * sign". It stays configured, matches only its readable entries, and
 * survives a write-back. */
static void test_unreadable_allow_entries_fail_closed(void) {
  char tmpl[] = "/tmp/signet-policy-lossy-XXXXXX";
  int fd = mkstemp(tmpl);
  CHECK(fd >= 0);
  close(fd);
  const char *file =
      "[identity.label]\ndefault=deny\nallow_clients=[\"bahia-prod\"]\n"
      "allow_methods=[\"sign_event\"]\n"
      "[identity.npub]\ndefault=deny\nallow_clients=[\"npub1qqqqmalformed\"]\n"
      "allow_methods=[\"sign_event\"]\n"
      "[identity.typo]\ndefault=deny\nallow_clients=[\"ccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc\"]\n"
      "allow_methods=[\"sign_event\"]\n"
      "[identity.number]\ndefault=deny\nallow_clients=[7]\n"
      "allow_methods=[\"sign_event\"]\n"
      "[identity.empty]\ndefault=deny\nallow_clients=[\"\"]\n"
      "allow_methods=[\"sign_event\"]\n"
      "[identity.broken]\ndefault=deny\nallow_clients=[\"cccc\n"
      "allow_methods=[\"sign_event\"]\n"
      "[identity.mixed]\ndefault=deny\nallow_clients=[\"" CLIENT_C "\",\"garbage\"]\n"
      "allow_methods=[\"sign_event\"]\n"
      "[identity.kinds]\ndefault=deny\nallow_clients=[\"" CLIENT_C "\"]\n"
      "allow_methods=[\"sign_event\"]\nallow_kinds=[\"one\"]\n"
      "[identity.somekinds]\ndefault=deny\nallow_clients=[\"" CLIENT_C "\"]\n"
      "allow_methods=[\"sign_event\"]\nallow_kinds=[1,\"one\"]\n"
      "[identity.method]\ndefault=deny\nallow_clients=[\"" CLIENT_C "\"]\n"
      "allow_methods=[5]\n";
  CHECK(g_file_set_contents(tmpl, file, -1, NULL));
  SignetPolicyStore *ps = signet_policy_store_file_new(tmpl);
  CHECK(ps);
  CHECK(signet_policy_store_reload(ps, 2000000000) == 0);

  const char *closed[] = { "label", "npub", "typo", "number", "empty",
                           "broken" };
  for (int round = 0; round < 2; round++) {
    for (size_t i = 0; i < G_N_ELEMENTS(closed); i++) {
      CHECK(decide(ps, closed[i], CLIENT_C, 1) == SIGNET_POLICY_RULE_DENY);
      CHECK(decide(ps, closed[i], CLIENT_D, 1) == SIGNET_POLICY_RULE_DENY);
    }
    CHECK(decide(ps, "mixed", CLIENT_C, 1) == SIGNET_POLICY_RULE_ALLOW);
    CHECK(decide(ps, "mixed", CLIENT_D, 1) == SIGNET_POLICY_RULE_DENY);
    CHECK(decide(ps, "kinds", CLIENT_C, 1) == SIGNET_POLICY_RULE_DENY);
    CHECK(decide(ps, "somekinds", CLIENT_C, 1) == SIGNET_POLICY_RULE_ALLOW);
    CHECK(decide(ps, "somekinds", CLIENT_C, 2) == SIGNET_POLICY_RULE_DENY);
    CHECK(decide(ps, "method", CLIENT_C, 1) == SIGNET_POLICY_RULE_DENY);
    if (round == 1) break;
    /* set-policy for another identity rewrites the whole file; the
     * placeholders must survive it and the reload that follows. */
    char *err = NULL;
    CHECK(signet_policy_store_set_identity_json(
        ps, "other", "{\"default\":\"deny\"}", 2000000000, &err) == 0);
    CHECK(err == NULL);
    CHECK(signet_policy_store_reload(ps, 2000000000) == 0);
  }
  g_autofree char *written = NULL;
  CHECK(g_file_get_contents(tmpl, &written, NULL, NULL));
  CHECK(strstr(written, "bahia-prod") != NULL);
  CHECK(strstr(written, "npub1qqqqmalformed") != NULL);

  /* set-policy refuses kind entries it could not store as written. */
  const char *bad_kinds[] = {
    "{\"default\":\"deny\",\"allow_kinds\":[\"one\"]}",
    "{\"default\":\"deny\",\"allow_kinds\":[1.5]}",
    "{\"default\":\"deny\",\"deny_kinds\":[-3]}",
  };
  for (size_t i = 0; i < G_N_ELEMENTS(bad_kinds); i++) {
    char *err = NULL;
    CHECK(signet_policy_store_set_identity_json(
        ps, "bad", bad_kinds[i], 2000000000, &err) == -1);
    g_free(err);
  }

  signet_policy_store_free(ps);
  unlink(tmpl);
  printf("test_unreadable_allow_entries_fail_closed: PASS\n");
}

static void test_connect_perms_parse(void) {
  SignetConnectPerms p = {0};

  CHECK(signet_connect_perms_parse(NULL, &p) && p.methods->len == 0 && p.kinds->len == 0);
  signet_connect_perms_clear(&p);
  CHECK(signet_connect_perms_parse("", &p) && p.methods->len == 0);
  signet_connect_perms_clear(&p);

  CHECK(signet_connect_perms_parse(
      "sign_event:1632,sign_event:1111,nip44_encrypt,sign_event:1632,get_public_key", &p));
  CHECK(p.methods->len == 3);
  CHECK(p.kinds->len == 2);
  CHECK(g_array_index(p.kinds, gint64, 0) == 1632);
  CHECK(g_array_index(p.kinds, gint64, 1) == 1111);
  CHECK(p.sign_any_kind == false);
  signet_connect_perms_clear(&p);
  CHECK(p.methods == NULL && p.kinds == NULL);

  CHECK(signet_connect_perms_parse("sign_event,sign_event:0,sign_event:65535", &p));
  CHECK(p.sign_any_kind == true && p.kinds->len == 2);
  signet_connect_perms_clear(&p);

  static const char *const bad[] = {
    "sign_event:", "sign_event:abc", "sign_event:-1", "sign_event:65536",
    "sign_event:1:2", "sign_event: 1", " sign_event:1", "sign_event:1,",
    ",sign_event:1", "nip44_encrypt:1", "*", "sign_event:*", "credential.deliver",
    "SIGN_EVENT:1", "sign_event:1;nip44_encrypt", "sign event",
    "sign_event:0x10", "sign_event:123456",
  };
  for (gsize i = 0; i < G_N_ELEMENTS(bad); i++) {
    if (signet_connect_perms_parse(bad[i], &p)) {
      fprintf(stderr, "accepted malformed connect perms: %s\n", bad[i]);
      CHECK(false);
    }
    CHECK(p.methods == NULL && p.kinds == NULL);
  }

  /* More entries than the cap is refused, not truncated. */
  GString *many = g_string_new(NULL);
  for (int i = 0; i <= SIGNET_CONNECT_PERMS_MAX; i++) {
    g_string_append_printf(many, "%ssign_event:%d", i ? "," : "", i);
  }
  CHECK(!signet_connect_perms_parse(many->str, &p));
  g_string_free(many, TRUE);
  printf("test_connect_perms_parse: PASS\n");
}

static void test_connect_perms_grant_rules(void) {
  char tmpl[] = "/tmp/signet-test-connect-perms-XXXXXX";
  int fd = mkstemp(tmpl);
  CHECK(fd >= 0);
  close(fd);
  SignetPolicyStore *ps = signet_policy_store_file_new(tmpl);
  CHECK(ps != NULL);
  const int64_t now = 2000000000;
  char *err = NULL;

  CHECK(signet_policy_store_set_identity_json(ps, "worker",
      "{\"default\":\"deny\",\"allow_clients\":[\"*\"],"
      "\"allow_methods\":[\"connect\",\"get_public_key\"],"
      "\"deny_kinds\":[4],\"deny_methods\":[\"nip04_decrypt\"],"
      "\"connect_perms\":\"pairing\"}", now, &err) == 0);
  CHECK(err == NULL);
  CHECK(signet_policy_store_set_identity_json(ps, "closed",
      "{\"default\":\"deny\",\"allow_clients\":[\"*\"],"
      "\"allow_methods\":[\"connect\"]}", now, &err) == 0);
  CHECK(err == NULL);
  CHECK(signet_policy_store_set_identity_json(ps, "bad",
      "{\"default\":\"deny\",\"connect_perms\":\"always\"}", now, &err) == -1);
  CHECK(err != NULL);
  g_clear_pointer(&err, g_free);
  CHECK(signet_policy_store_set_identity_json(ps, "bad",
      "{\"default\":\"deny\",\"connect_perms\":true}", now, &err) == -1);
  g_clear_pointer(&err, g_free);

  SignetConnectPerms p = {0};
  CHECK(signet_connect_perms_parse(
      "sign_event:1632,sign_event:4,nip44_encrypt,nip04_decrypt,sign_event", &p));

  /* Before any grant, everything asked for is reported at once. */
  char *missing = signet_policy_store_connect_perms_missing(ps, "worker", CLIENT_C, &p, now);
  CHECK(missing != NULL);
  CHECK(strstr(missing, "sign_event:1632") && strstr(missing, "sign_event:4") &&
        strstr(missing, "nip44_encrypt") && strstr(missing, "nip04_decrypt"));
  g_free(missing);

  /* No connect_perms setting: nothing is granted. */
  CHECK(signet_policy_store_grant_connect_perms(ps, "closed", &p, &err) == 0);
  CHECK(signet_policy_store_grant_connect_perms(ps, "no-such-identity", &p, &err) == 0);
  CHECK(decide(ps, "closed", CLIENT_C, 1632) == SIGNET_POLICY_RULE_DENY);

  /* connect_perms = pairing: sign_event, kind 1632 and nip44_encrypt are
   * added; the denied kind and method are not; a bare sign_event does not
   * become a kind wildcard. */
  CHECK(signet_policy_store_grant_connect_perms(ps, "worker", &p, &err) == 3);
  CHECK(err == NULL);
  CHECK(decide(ps, "worker", CLIENT_C, 1632) == SIGNET_POLICY_RULE_ALLOW);
  CHECK(decide(ps, "worker", CLIENT_C, 4) == SIGNET_POLICY_RULE_DENY);
  CHECK(decide(ps, "worker", CLIENT_C, 1) == SIGNET_POLICY_RULE_DENY);
  missing = signet_policy_store_connect_perms_missing(ps, "worker", CLIENT_C, &p, now);
  CHECK(missing != NULL);
  CHECK(strcmp(missing, "nip04_decrypt,sign_event,sign_event:4") == 0);
  g_free(missing);

  /* Asking again adds nothing. */
  CHECK(signet_policy_store_grant_connect_perms(ps, "worker", &p, &err) == 0);

  /* The grant and the setting survive a reload from the file. */
  CHECK(signet_policy_store_reload(ps, now) == 0);
  CHECK(decide(ps, "worker", CLIENT_C, 1632) == SIGNET_POLICY_RULE_ALLOW);
  CHECK(decide(ps, "worker", CLIENT_C, 1) == SIGNET_POLICY_RULE_DENY);
  gchar *written = NULL;
  CHECK(g_file_get_contents(tmpl, &written, NULL, NULL));
  CHECK(strstr(written, "connect_perms=pairing") != NULL);
  g_free(written);
  SignetConnectPerms more = {0};
  CHECK(signet_connect_perms_parse("sign_event:7", &more));
  CHECK(signet_policy_store_grant_connect_perms(ps, "worker", &more, &err) == 1);
  CHECK(decide(ps, "worker", CLIENT_C, 7) == SIGNET_POLICY_RULE_ALLOW);
  signet_connect_perms_clear(&more);

  /* A default-allow policy without allow lists already admits everything:
   * a grant must not create a list and narrow it. */
  CHECK(signet_policy_store_set_identity_json(ps, "open",
      "{\"default\":\"allow\",\"connect_perms\":\"pairing\"}", now, &err) == 0);
  CHECK(signet_connect_perms_parse("sign_event:7,nip44_encrypt", &more));
  CHECK(decide(ps, "open", CLIENT_C, 9) == SIGNET_POLICY_RULE_ALLOW);
  CHECK(signet_policy_store_grant_connect_perms(ps, "open", &more, &err) == 0);
  CHECK(decide(ps, "open", CLIENT_C, 9) == SIGNET_POLICY_RULE_ALLOW);
  CHECK(signet_policy_store_connect_perms_missing(ps, "open", CLIENT_C, &more, now) == NULL);
  signet_connect_perms_clear(&more);

  /* Default deny with a client list and no method list: every method, and
   * so every kind, is allowed already. A grant must add nothing: a first
   * method or kind entry would narrow the policy. */
  CHECK(signet_policy_store_set_identity_json(ps, "wide",
      "{\"default\":\"deny\",\"allow_clients\":[\"*\"],"
      "\"connect_perms\":\"pairing\"}", now, &err) == 0);
  CHECK(signet_connect_perms_parse("sign_event:1632,nip44_encrypt", &more));
  CHECK(decide(ps, "wide", CLIENT_C, 5) == SIGNET_POLICY_RULE_ALLOW);
  CHECK(signet_policy_store_grant_connect_perms(ps, "wide", &more, &err) == 0);
  CHECK(decide(ps, "wide", CLIENT_C, 5) == SIGNET_POLICY_RULE_ALLOW);
  CHECK(signet_policy_store_connect_perms_missing(ps, "wide", CLIENT_C, &more, now) == NULL);
  /* Signing allowed with no kind list (every kind): kinds are not added. */
  CHECK(signet_policy_store_set_identity_json(ps, "signall",
      "{\"default\":\"deny\",\"allow_methods\":[\"connect\",\"sign_event\"],"
      "\"connect_perms\":\"pairing\"}", now, &err) == 0);
  CHECK(decide(ps, "signall", CLIENT_C, 5) == SIGNET_POLICY_RULE_ALLOW);
  CHECK(signet_policy_store_grant_connect_perms(ps, "signall", &more, &err) == 1); /* nip44_encrypt */
  CHECK(decide(ps, "signall", CLIENT_C, 5) == SIGNET_POLICY_RULE_ALLOW);
  /* A kind list that already holds kinds the client did not name. */
  CHECK(signet_policy_store_set_identity_json(ps, "listed",
      "{\"default\":\"deny\",\"allow_methods\":[\"connect\"],\"allow_kinds\":[1,2],"
      "\"connect_perms\":\"pairing\"}", now, &err) == 0);
  /* nip44_encrypt is granted; signing is not, so no kind is either. */
  CHECK(signet_policy_store_grant_connect_perms(ps, "listed", &more, &err) == 1);
  CHECK(decide(ps, "listed", CLIENT_C, 1632) == SIGNET_POLICY_RULE_DENY);
  CHECK(decide(ps, "listed", CLIENT_C, 1) == SIGNET_POLICY_RULE_DENY);
  signet_connect_perms_clear(&more);
  /* Naming those kinds too makes the request cover the whole list. */
  CHECK(signet_connect_perms_parse("sign_event:1,sign_event:2,sign_event:9", &more));
  CHECK(signet_policy_store_grant_connect_perms(ps, "listed", &more, &err) == 2);
  CHECK(decide(ps, "listed", CLIENT_C, 9) == SIGNET_POLICY_RULE_ALLOW);
  CHECK(decide(ps, "listed", CLIENT_C, 1) == SIGNET_POLICY_RULE_ALLOW);
  CHECK(decide(ps, "listed", CLIENT_C, 3) == SIGNET_POLICY_RULE_DENY);
  signet_connect_perms_clear(&more);
  /* A kind wildcard, or a bare sign_event alone, never yields the method. */
  CHECK(signet_policy_store_set_identity_json(ps, "anykind",
      "{\"default\":\"deny\",\"allow_methods\":[\"connect\"],\"allow_kinds\":[\"*\"],"
      "\"connect_perms\":\"pairing\"}", now, &err) == 0);
  CHECK(signet_connect_perms_parse("sign_event:7", &more));
  CHECK(signet_policy_store_grant_connect_perms(ps, "anykind", &more, &err) == 0);
  CHECK(decide(ps, "anykind", CLIENT_C, 7) == SIGNET_POLICY_RULE_DENY);
  signet_connect_perms_clear(&more);
  CHECK(signet_policy_store_set_identity_json(ps, "bare",
      "{\"default\":\"deny\",\"allow_methods\":[\"connect\"],"
      "\"connect_perms\":\"pairing\"}", now, &err) == 0);
  CHECK(signet_connect_perms_parse("sign_event", &more));
  CHECK(signet_policy_store_grant_connect_perms(ps, "bare", &more, &err) == 0);
  CHECK(decide(ps, "bare", CLIENT_C, 1) == SIGNET_POLICY_RULE_DENY);
  signet_connect_perms_clear(&more);

  /* Well-formed names that are not signing, encryption or relay methods
   * parse, are never granted, and are reported. */
  CHECK(signet_connect_perms_parse("webauthn_export,some_future_method,connect", &more));
  CHECK(signet_policy_store_grant_connect_perms(ps, "worker", &more, &err) == 0);
  missing = signet_policy_store_connect_perms_missing(ps, "worker", CLIENT_C, &more, now);
  CHECK(missing && strcmp(missing, "webauthn_export,some_future_method") == 0);
  g_free(missing);
  signet_connect_perms_clear(&more);

  /* A grant that cannot be written to the policy file is taken back. */
  {
    SignetPolicyStore *ro = signet_policy_store_file_new("/nonexistent-signet-dir/policies");
    CHECK(ro != NULL);
    char *werr = NULL;
    CHECK(signet_policy_store_set_identity_json(ro, "worker",
        "{\"default\":\"deny\",\"allow_methods\":[\"connect\"],"
        "\"connect_perms\":\"pairing\"}", now, &werr) == 0);
    g_clear_pointer(&werr, g_free); /* set-policy keeps its in-memory result */
    CHECK(signet_policy_store_grants_connect_perms(ro, "worker"));
    CHECK(signet_connect_perms_parse("sign_event:1632,nip44_encrypt", &more));
    CHECK(signet_policy_store_grant_connect_perms(ro, "worker", &more, &werr) == 0);
    CHECK(werr != NULL);
    g_clear_pointer(&werr, g_free);
    CHECK(decide(ro, "worker", CLIENT_C, 1632) == SIGNET_POLICY_RULE_DENY);
    missing = signet_policy_store_connect_perms_missing(ro, "worker", CLIENT_C, &more, now);
    CHECK(missing && strcmp(missing, "nip44_encrypt,sign_event:1632") == 0);
    g_free(missing);
    signet_connect_perms_clear(&more);
    signet_policy_store_free(ro);
  }

  signet_connect_perms_clear(&p);
  signet_policy_store_free(ps);
  unlink(tmpl);
  printf("test_connect_perms_grant_rules: PASS\n");
}

int main(void) {
  test_policy_deny_by_default();
  test_policy_null_safety();
  test_unreadable_allow_entries_fail_closed();
  test_connect_perms_parse();
  test_connect_perms_grant_rules();
  printf("All policy engine tests passed!\n");
  return 0;
}
