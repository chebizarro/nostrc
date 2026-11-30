/* SPDX-License-Identifier: MIT
 *
 * test_nostr_auth.c - Tests for SignetChallengeStore: issuance, TTL, cleanup.
 */

#include "../src/nostr_auth_private.h"

#include <nostr-event.h>
#include <nostr-keys.h>

#include "test_check.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <glib.h>

/* ----------------------- signed-challenge verification -------------------- */

#define BOGUS_PUBKEY "0000000000000000000000000000000000000000000000000000000000000000"

typedef struct {
  const char *pubkey;   /* real signer pubkey */
  bool in_fleet;
  bool denied;
  bool wrong_pubkey;    /* if true, get_agent_pubkey returns BOGUS_PUBKEY */
} FleetCtx;

static bool tf_in_fleet(const char *pk, void *ud) { (void)pk; return ((FleetCtx *)ud)->in_fleet; }
static bool tf_denied(const char *pk, void *ud)   { (void)pk; return ((FleetCtx *)ud)->denied; }
static char *tf_get_pubkey(const char *agent, void *ud) {
  (void)agent;
  FleetCtx *c = (FleetCtx *)ud;
  if (!c->pubkey) return NULL;
  return g_strdup(c->wrong_pubkey ? BOGUS_PUBKEY : c->pubkey);
}

/* Build and sign a kind-28100 auth event with the given tags. */
static char *build_auth_event_with_token(const char *sk_hex, int kind,
    const char *challenge, const char *agent_id, const char *purpose,
    const char *token, int64_t created_at) {
  NostrEvent *evt = nostr_event_new();
  if (!evt) return NULL;
  nostr_event_set_kind(evt, kind);
  nostr_event_set_created_at(evt, created_at);
  nostr_event_set_content(evt, "");
  NostrTags *tags = nostr_tags_new(0);
  if (challenge) nostr_tags_append(tags, nostr_tag_new("challenge", challenge, NULL));
  if (agent_id)  nostr_tags_append(tags, nostr_tag_new("agent", agent_id, NULL));
  if (purpose)   nostr_tags_append(tags, nostr_tag_new("purpose", purpose, NULL));
  if (token)     nostr_tags_append(tags, nostr_tag_new("token", token, NULL));
  nostr_event_set_tags(evt, tags);
  char *json = (nostr_event_sign(evt, sk_hex) == 0) ? nostr_event_serialize_compact(evt) : NULL;
  nostr_event_free(evt);
  return json;
}

static char *build_auth_event(const char *sk_hex, int kind, const char *challenge,
                              const char *agent_id, const char *purpose,
                              int64_t created_at) {
  return build_auth_event_with_token(sk_hex, kind, challenge, agent_id, purpose,
                                     NULL, created_at);
}

/* Corrupt one hex char of the "sig" field to invalidate the signature. */
static char *tamper_sig(const char *json) {
  char *copy = g_strdup(json);
  char *p = strstr(copy, "\"sig\":\"");
  if (p) { p += 7; if (*p) *p = (*p == 'a') ? 'b' : 'a'; }
  return copy;
}

static void test_verify_valid_and_replay(void) {
  SignetChallengeStore *cs = signet_challenge_store_new();
  int64_t now = 1700000000;

  char *sk = nostr_key_generate_private();
  char *pk = nostr_key_get_public(sk);
  CHECK(sk && pk);

  char *challenge = signet_challenge_issue(cs, "agent-auth", now);
  CHECK(challenge);

  FleetCtx fc = { .pubkey = pk, .in_fleet = true, .denied = false, .wrong_pubkey = false };
  SignetFleetRegistry fleet = { .is_in_fleet = tf_in_fleet, .is_denied = tf_denied,
                                .get_agent_pubkey = tf_get_pubkey, .user_data = &fc };

  char *ev = build_auth_event(sk, SIGNET_AUTH_KIND, challenge, "agent-auth", "signet-auth", now);
  CHECK(ev);

  /* A correctly signed event for an issued challenge verifies OK and returns
   * the agent_id + pubkey. This is the positive path the old test never had. */
  char *out_agent = NULL, *out_pk = NULL;
  SignetAuthResult r = signet_auth_verify(cs, &fleet, ev, now, &out_agent, &out_pk);
  CHECK(r == SIGNET_AUTH_OK);
  CHECK(out_agent && strcmp(out_agent, "agent-auth") == 0);
  CHECK(out_pk && g_ascii_strcasecmp(out_pk, pk) == 0);
  g_free(out_agent); g_free(out_pk);

  /* Single-use: replaying the same event is rejected. */
  r = signet_auth_verify(cs, &fleet, ev, now, NULL, NULL);
  CHECK(r == SIGNET_AUTH_ERR_CHALLENGE_REPLAYED);

  g_free(ev); g_free(challenge); free(pk); free(sk);
  signet_challenge_store_free(cs);
  printf("test_verify_valid_and_replay: PASS\n");
}

static void test_verify_negatives(void) {
  int64_t now = 1700000000;
  char *sk = nostr_key_generate_private();
  char *pk = nostr_key_get_public(sk);
  CHECK(sk && pk);

  /* Bad signature. */
  {
    SignetChallengeStore *cs = signet_challenge_store_new();
    char *ch = signet_challenge_issue(cs, "a", now);
    FleetCtx fc = { pk, true, false, false };
    SignetFleetRegistry fl = { tf_in_fleet, tf_denied, tf_get_pubkey, &fc };
    char *ev = build_auth_event(sk, SIGNET_AUTH_KIND, ch, "a", "signet-auth", now);
    char *bad = tamper_sig(ev);
    CHECK(signet_auth_verify(cs, &fl, bad, now, NULL, NULL) == SIGNET_AUTH_ERR_BAD_SIGNATURE);
    CHECK(signet_auth_verify(cs, &fl, ev, now, NULL, NULL) == SIGNET_AUTH_OK);
    g_free(bad); g_free(ev); g_free(ch); signet_challenge_store_free(cs);
  }

  /* Wrong kind. */
  {
    SignetChallengeStore *cs = signet_challenge_store_new();
    char *ch = signet_challenge_issue(cs, "a", now);
    FleetCtx fc = { pk, true, false, false };
    SignetFleetRegistry fl = { tf_in_fleet, tf_denied, tf_get_pubkey, &fc };
    char *ev = build_auth_event(sk, 1, ch, "a", "signet-auth", now);
    CHECK(signet_auth_verify(cs, &fl, ev, now, NULL, NULL) == SIGNET_AUTH_ERR_WRONG_KIND);
    g_free(ev); g_free(ch); signet_challenge_store_free(cs);
  }

  /* Wrong purpose. */
  {
    SignetChallengeStore *cs = signet_challenge_store_new();
    char *ch = signet_challenge_issue(cs, "a", now);
    FleetCtx fc = { pk, true, false, false };
    SignetFleetRegistry fl = { tf_in_fleet, tf_denied, tf_get_pubkey, &fc };
    char *ev = build_auth_event(sk, SIGNET_AUTH_KIND, ch, "a", "not-signet", now);
    CHECK(signet_auth_verify(cs, &fl, ev, now, NULL, NULL) == SIGNET_AUTH_ERR_WRONG_PURPOSE);
    g_free(ev); g_free(ch); signet_challenge_store_free(cs);
  }

  /* Unknown challenge (never issued). */
  {
    SignetChallengeStore *cs = signet_challenge_store_new();
    FleetCtx fc = { pk, true, false, false };
    SignetFleetRegistry fl = { tf_in_fleet, tf_denied, tf_get_pubkey, &fc };
    char *ev = build_auth_event(sk, SIGNET_AUTH_KIND,
                                "deadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeef00",
                                "a", "signet-auth", now);
    CHECK(signet_auth_verify(cs, &fl, ev, now, NULL, NULL) == SIGNET_AUTH_ERR_CHALLENGE_MISMATCH);
    g_free(ev); signet_challenge_store_free(cs);
  }

  /* Expired challenge. */
  {
    SignetChallengeStore *cs = signet_challenge_store_new();
    char *ch = signet_challenge_issue(cs, "a", now);
    FleetCtx fc = { pk, true, false, false };
    SignetFleetRegistry fl = { tf_in_fleet, tf_denied, tf_get_pubkey, &fc };
    char *ev = build_auth_event(sk, SIGNET_AUTH_KIND, ch, "a", "signet-auth", now);
    int64_t later = now + SIGNET_CHALLENGE_TTL_S + 1;
    CHECK(signet_auth_verify(cs, &fl, ev, later, NULL, NULL) == SIGNET_AUTH_ERR_CHALLENGE_EXPIRED);
    g_free(ev); g_free(ch); signet_challenge_store_free(cs);
  }

  /* Deny list takes precedence. */
  {
    SignetChallengeStore *cs = signet_challenge_store_new();
    char *ch = signet_challenge_issue(cs, "a", now);
    FleetCtx fc = { pk, true, true /*denied*/, false };
    SignetFleetRegistry fl = { tf_in_fleet, tf_denied, tf_get_pubkey, &fc };
    char *ev = build_auth_event(sk, SIGNET_AUTH_KIND, ch, "a", "signet-auth", now);
    CHECK(signet_auth_verify(cs, &fl, ev, now, NULL, NULL) == SIGNET_AUTH_ERR_DENIED);
    fc.denied = false;
    CHECK(signet_auth_verify(cs, &fl, ev, now, NULL, NULL) == SIGNET_AUTH_OK);
    g_free(ev); g_free(ch); signet_challenge_store_free(cs);
  }

  /* Pubkey does not match agent_id. */
  {
    SignetChallengeStore *cs = signet_challenge_store_new();
    char *ch = signet_challenge_issue(cs, "a", now);
    FleetCtx fc = { pk, true, false, true /*wrong_pubkey*/ };
    SignetFleetRegistry fl = { tf_in_fleet, tf_denied, tf_get_pubkey, &fc };
    char *ev = build_auth_event(sk, SIGNET_AUTH_KIND, ch, "a", "signet-auth", now);
    CHECK(signet_auth_verify(cs, &fl, ev, now, NULL, NULL) == SIGNET_AUTH_ERR_PUBKEY_MISMATCH);
    fc.wrong_pubkey = false;
    CHECK(signet_auth_verify(cs, &fl, ev, now, NULL, NULL) == SIGNET_AUTH_OK);
    g_free(ev); g_free(ch); signet_challenge_store_free(cs);
  }

  {
    SignetChallengeStore *cs = signet_challenge_store_new();
    char *ch = signet_challenge_issue(cs, "unknown", now);
    FleetCtx fc = { NULL, true, false, false };
    SignetFleetRegistry fl = { tf_in_fleet, tf_denied, tf_get_pubkey, &fc };
    char *ev = build_auth_event(sk, SIGNET_AUTH_KIND, ch, "unknown", "signet-auth", now);
    CHECK(signet_auth_verify(cs, &fl, ev, now, NULL, NULL) == SIGNET_AUTH_ERR_NOT_IN_FLEET);
    fc.pubkey = pk;
    CHECK(signet_auth_verify(cs, &fl, ev, now, NULL, NULL) == SIGNET_AUTH_OK);
    g_free(ev); g_free(ch); signet_challenge_store_free(cs);
  }
  free(pk); free(sk);
  printf("test_verify_negatives: PASS\n");
}

/* ----------------------------- Challenge store --------------------------- */

static void test_challenge_limits(void) {
  SignetChallengeStore *cs = signet_challenge_store_new();
  const int64_t now = 1700000000;
  char *honest = signet_challenge_issue(cs, "honest", now); CHECK(honest);
  for (int i = 0; i < 5000; i++) {
    char *ch = signet_challenge_issue(cs, "honest", now); CHECK(ch);
    g_free(ch);
    char id[32];
    g_snprintf(id, sizeof(id), "agent-%d", i);
    ch = signet_challenge_issue(cs, id, now); CHECK(ch);
    g_free(ch);
  }
  char *sk = nostr_key_generate_private(); CHECK(sk);
  char *ev = build_auth_event(sk, SIGNET_AUTH_KIND, honest, "honest", "signet-auth", now);
  CHECK(signet_auth_verify(cs, NULL, ev, now, NULL, NULL) == SIGNET_AUTH_OK);
  CHECK(signet_auth_verify(cs, NULL, ev, now, NULL, NULL) == SIGNET_AUTH_ERR_CHALLENGE_REPLAYED);
  g_free(honest); g_free(ev); free(sk);

  CHECK(!signet_challenge_issue(cs, "honest", -1));
  CHECK(!signet_challenge_issue(cs, "", now));
  char too_long[130]; memset(too_long, 'x', sizeof(too_long) - 1);
  too_long[sizeof(too_long) - 1] = 0;
  CHECK(!signet_challenge_issue(cs, too_long, now));

  signet_challenge_store_free(cs);
  printf("test_challenge_limits: PASS\n");
}

static void test_challenge_binding(void) {
  SignetChallengeStore *cs = signet_challenge_store_new();
  SignetChallengeStore *other = signet_challenge_store_new();
  char *sk = nostr_key_generate_private(); CHECK(sk);
  const int64_t now = 1700000000;
  char *ch = signet_challenge_issue(cs, "honest", now); CHECK(ch);
  char *ev = build_auth_event(sk, SIGNET_AUTH_KIND, ch, "honest", "signet-auth", now);
  CHECK(signet_auth_verify(other, NULL, ev, now, NULL, NULL) == SIGNET_AUTH_ERR_CHALLENGE_MISMATCH);
  CHECK(signet_auth_verify(cs, NULL, ev, now - 1, NULL, NULL) == SIGNET_AUTH_ERR_CHALLENGE_EXPIRED);
  CHECK(signet_auth_verify(cs, NULL, ev, now + SIGNET_CHALLENGE_TTL_S, NULL, NULL) ==
        SIGNET_AUTH_ERR_CHALLENGE_EXPIRED);

  char *wrong_agent = build_auth_event(sk, SIGNET_AUTH_KIND, ch, "other", "signet-auth", now);
  CHECK(signet_auth_verify(cs, NULL, wrong_agent, now, NULL, NULL) == SIGNET_AUTH_ERR_CHALLENGE_MISMATCH);
  g_free(wrong_agent);
  char *tampered = g_strdup(ch);
  size_t last = strlen(tampered) - 1;
  tampered[last] = tampered[last] == '0' ? '1' : '0'; /* final nibble of the MAC */
  char *bad = build_auth_event(sk, SIGNET_AUTH_KIND, tampered, "honest", "signet-auth", now);
  CHECK(signet_auth_verify(cs, NULL, bad, now, NULL, NULL) == SIGNET_AUTH_ERR_CHALLENGE_MISMATCH);
  g_free(bad); g_free(tampered);

  CHECK(signet_auth_verify(cs, NULL, ev, now + SIGNET_CHALLENGE_TTL_S - 1, NULL, NULL) == SIGNET_AUTH_OK);
  signet_challenge_store_cleanup(cs, now - 1);
  CHECK(signet_auth_verify(cs, NULL, ev, now, NULL, NULL) == SIGNET_AUTH_ERR_CHALLENGE_REPLAYED);
  g_free(ch); g_free(ev); free(sk);
  signet_challenge_store_free(other); signet_challenge_store_free(cs);
  puts("test_challenge_binding: PASS");
}

static void test_bootstrap_binding_before_consume(void) {
  SignetChallengeStore *cs = signet_challenge_store_new();
  char *sk = nostr_key_generate_private(); CHECK(sk);
  char *pk = nostr_key_get_public(sk); CHECK(pk);
  const int64_t now = 1700000000;
  char *ch = signet_challenge_issue(cs, "agent", now); CHECK(ch);
  char *ev = build_auth_event_with_token(sk, SIGNET_AUTH_KIND, ch, "agent",
                                         "signet-bootstrap", "token-hash", now);
  CHECK(signet_bootstrap_auth_verify(cs, ev, now, "agent", pk, "different-hash") ==
        SIGNET_AUTH_ERR_INVALID_EVENT);
  CHECK(signet_bootstrap_auth_verify(cs, ev, now, "agent", pk, "token-hash") == SIGNET_AUTH_OK);
  CHECK(signet_bootstrap_auth_verify(cs, ev, now, "agent", pk, "token-hash") ==
        SIGNET_AUTH_ERR_CHALLENGE_REPLAYED);
  g_free(ch); g_free(ev); free(pk); free(sk);
  signet_challenge_store_free(cs);
  puts("test_bootstrap_binding_before_consume: PASS");
}

static void test_challenge_periodic_cleanup(void) {
  SignetChallengeStore *cs = signet_challenge_store_new();
  char *sk = nostr_key_generate_private(); CHECK(sk);
  int64_t now = time(NULL);
  char *ch = signet_challenge_issue(cs, "idle", now - SIGNET_CHALLENGE_TTL_S);
  CHECK(ch);
  char *ev = build_auth_event(sk, SIGNET_AUTH_KIND, ch, "idle", "signet-auth", now);
  CHECK(ev);
  int64_t issued_at = now - SIGNET_CHALLENGE_TTL_S;
  CHECK(signet_auth_verify(cs, NULL, ev, issued_at, NULL, NULL) == SIGNET_AUTH_OK);
  CHECK(signet_auth_verify(cs, NULL, ev, issued_at, NULL, NULL) == SIGNET_AUTH_ERR_CHALLENGE_REPLAYED);
  /* Dispatch the store's actual periodic source, without waiting 5 seconds. */
  GSource *source = g_main_context_find_source_by_user_data(NULL, cs);
  CHECK(source);
  g_source_set_ready_time(source, 0);
  CHECK(g_main_context_iteration(NULL, FALSE));
  /* Pretend the clock rolled back after pruning: the proof must stay retired. */
  CHECK(signet_auth_verify(cs, NULL, ev, issued_at, NULL, NULL) == SIGNET_AUTH_ERR_CHALLENGE_EXPIRED);
  g_free(ev); g_free(ch); free(sk);
  signet_challenge_store_free(cs);
  printf("test_challenge_periodic_cleanup: PASS\n");
}

static void test_challenge_issue(void) {
  SignetChallengeStore *cs = signet_challenge_store_new();
  CHECK(cs != NULL);

  int64_t now = (int64_t)time(NULL);
  char *c1 = signet_challenge_issue(cs, "agent-1", now);
  CHECK(c1 != NULL);
  CHECK(*c1 && strspn(c1, "0123456789abcdef") == strlen(c1));

  /* A second challenge for same agent should be different. */
  char *c2 = signet_challenge_issue(cs, "agent-1", now);
  CHECK(c2 != NULL);
  CHECK(strcmp(c1, c2) != 0);

  g_free(c1);
  g_free(c2);
  signet_challenge_store_free(cs);
  printf("test_challenge_issue: PASS\n");
}

static void test_challenge_different_agents(void) {
  SignetChallengeStore *cs = signet_challenge_store_new();
  int64_t now = (int64_t)time(NULL);

  char *c1 = signet_challenge_issue(cs, "agent-a", now);
  char *c2 = signet_challenge_issue(cs, "agent-b", now);
  CHECK(c1 != NULL && c2 != NULL);
  CHECK(strcmp(c1, c2) != 0); /* unique per agent */

  g_free(c1);
  g_free(c2);
  signet_challenge_store_free(cs);
  printf("test_challenge_different_agents: PASS\n");
}

static void test_challenge_consumed_capacity(void) {
  SignetChallengeStore *cs = signet_challenge_store_new();
  char *sk = nostr_key_generate_private(); CHECK(sk);
  char *pk = nostr_key_get_public(sk); CHECK(pk);
  FleetCtx fc = { pk, true, false, false };
  SignetFleetRegistry fl = { tf_in_fleet, tf_denied, tf_get_pubkey, &fc };
  const int64_t issued_at = 1700000000;
  const int64_t now = issued_at + SIGNET_CHALLENGE_TTL_S - 1;
  char *first = NULL;
  /* Fill the defensive replay bound using successful, authorized proofs. */
  for (int i = 0; i < 4096; i++) {
    char *ch = signet_challenge_issue(cs, "agent", issued_at); CHECK(ch);
    char *ev = build_auth_event(sk, SIGNET_AUTH_KIND, ch, "agent", "signet-auth", now);
    CHECK(signet_auth_verify(cs, &fl, ev, now, NULL, NULL) == SIGNET_AUTH_OK);
    if (i == 0) first = ev;
    else g_free(ev);
    g_free(ch);
  }
  char *ch = signet_challenge_issue(cs, "agent", now); CHECK(ch);
  char *ev = build_auth_event(sk, SIGNET_AUTH_KIND, ch, "agent", "signet-auth", now);
  CHECK(signet_auth_verify(cs, &fl, ev, now, NULL, NULL) == SIGNET_AUTH_ERR_INTERNAL);
  CHECK(signet_auth_verify(cs, &fl, first, now, NULL, NULL) == SIGNET_AUTH_ERR_CHALLENGE_REPLAYED);
  /* Once old challenges hit their issuance TTL, the refused proof can pass. */
  CHECK(signet_auth_verify(cs, &fl, ev, now + 1, NULL, NULL) == SIGNET_AUTH_OK);
  CHECK(signet_auth_verify(cs, &fl, first, now, NULL, NULL) == SIGNET_AUTH_ERR_CHALLENGE_EXPIRED);
  g_free(ch); g_free(ev); g_free(first); free(pk); free(sk);
  signet_challenge_store_free(cs);
  puts("test_challenge_consumed_capacity: PASS");
}

/* ----------------------------- Auth verify error paths ------------------- */

static void test_verify_null_inputs(void) {
  SignetChallengeStore *cs = signet_challenge_store_new();
  int64_t now = (int64_t)time(NULL);

  char *agent_id = NULL, *pubkey_hex = NULL;

  /* NULL event JSON should return an error. */
  SignetAuthResult r = signet_auth_verify(cs, NULL, NULL, now, &agent_id, &pubkey_hex);
  CHECK(r != SIGNET_AUTH_OK);

  /* Empty JSON string. */
  r = signet_auth_verify(cs, NULL, "", now, &agent_id, &pubkey_hex);
  CHECK(r != SIGNET_AUTH_OK);

  /* Garbage JSON. */
  r = signet_auth_verify(cs, NULL, "{not valid json at all", now, &agent_id, &pubkey_hex);
  CHECK(r != SIGNET_AUTH_OK);

  signet_challenge_store_free(cs);
  printf("test_verify_null_inputs: PASS\n");
}

/* ----------------------------- Auth result strings ----------------------- */

static void test_auth_result_strings(void) {
  /* Every enum value should have a non-NULL string. */
  CHECK(signet_auth_result_string(SIGNET_AUTH_OK) != NULL);
  CHECK(signet_auth_result_string(SIGNET_AUTH_ERR_INVALID_EVENT) != NULL);
  CHECK(signet_auth_result_string(SIGNET_AUTH_ERR_WRONG_KIND) != NULL);
  CHECK(signet_auth_result_string(SIGNET_AUTH_ERR_BAD_SIGNATURE) != NULL);
  CHECK(signet_auth_result_string(SIGNET_AUTH_ERR_MISSING_CHALLENGE) != NULL);
  CHECK(signet_auth_result_string(SIGNET_AUTH_ERR_CHALLENGE_MISMATCH) != NULL);
  CHECK(signet_auth_result_string(SIGNET_AUTH_ERR_CHALLENGE_EXPIRED) != NULL);
  CHECK(signet_auth_result_string(SIGNET_AUTH_ERR_CHALLENGE_REPLAYED) != NULL);
  CHECK(signet_auth_result_string(SIGNET_AUTH_ERR_MISSING_AGENT) != NULL);
  CHECK(signet_auth_result_string(SIGNET_AUTH_ERR_MISSING_PURPOSE) != NULL);
  CHECK(signet_auth_result_string(SIGNET_AUTH_ERR_WRONG_PURPOSE) != NULL);
  CHECK(signet_auth_result_string(SIGNET_AUTH_ERR_PUBKEY_MISMATCH) != NULL);
  CHECK(signet_auth_result_string(SIGNET_AUTH_ERR_NOT_IN_FLEET) != NULL);
  CHECK(signet_auth_result_string(SIGNET_AUTH_ERR_DENIED) != NULL);
  CHECK(signet_auth_result_string(SIGNET_AUTH_ERR_INTERNAL) != NULL);

  /* OK string should be human-readable. */
  const char *ok_str = signet_auth_result_string(SIGNET_AUTH_OK);
  CHECK(strlen(ok_str) > 0);

  printf("test_auth_result_strings: PASS\n");
}

/* ----------------------------- Null safety -------------------------------- */

static void test_null_safety(void) {
  signet_challenge_store_free(NULL); /* should not crash */

  /* Cleanup on NULL should not crash. */
  signet_challenge_store_cleanup(NULL, 0);

  printf("test_null_safety: PASS\n");
}

int main(void) {
  test_null_safety();
  test_challenge_limits();
  test_challenge_binding();
  test_bootstrap_binding_before_consume();
  test_challenge_periodic_cleanup();
  test_challenge_issue();
  test_challenge_different_agents();
  test_challenge_consumed_capacity();
  test_verify_null_inputs();
  test_verify_valid_and_replay();
  test_verify_negatives();
  test_auth_result_strings();

  printf("All nostr auth tests passed!\n");
  return 0;
}
