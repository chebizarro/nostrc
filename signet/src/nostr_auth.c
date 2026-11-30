/* SPDX-License-Identifier: MIT
 *
 * nostr_auth.c - Shared Nostr-signed challenge validator.
 *
 * Uses libnostr NostrEvent for deserialization and signature verification.
 * Challenges are stateless; only successful redemptions are kept for replay protection.
 */

#include "signet/nostr_auth.h"
#include "nostr_auth_private.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <glib.h>
#include <sodium.h>

/* libnostr */
#include <nostr-event.h>
#include <nostr-keys.h>
#include <json.h>

/* ----------------------------- challenge store --------------------------- */

/* Lowercase hex of big-endian Unix seconds || nonce || HMAC-SHA256. */
#define CHALLENGE_NONCE_BYTES 16
#define CHALLENGE_PAYLOAD_BYTES (sizeof(uint64_t) + CHALLENGE_NONCE_BYTES)
#define CHALLENGE_BYTES (CHALLENGE_PAYLOAD_BYTES + crypto_auth_hmacsha256_BYTES)
#define CHALLENGE_HEX_LEN (2 * CHALLENGE_BYTES)
/* Only authorized redemptions count. On daemon routes this requires the
 * provisioned agent key, or the bootstrap key and token; issuance and failed
 * proofs cannot fill the set. Never evict an entry to admit a live proof. */
#define CHALLENGE_CONSUMED_MAX 4096

struct SignetChallengeStore {
  unsigned char key[crypto_auth_hmacsha256_KEYBYTES];
  GHashTable *consumed; /* canonical challenge hex -> issue time */
  int64_t retired_through; /* greatest issue time pruned, or -1 */
  GMutex mu; /* consumed and retired_through */
  GSource *cleanup_source;
  gint refs; /* caller + source callback; destruction waits for active dispatch */
};

/* Caller holds cs->mu. Keep future entries across a rollback, and never
 * make a pruned proof live again if the wall clock moves back after cleanup. */
static void signet_challenge_cleanup_locked(SignetChallengeStore *cs, int64_t now) {
  GHashTableIter it;
  gpointer value;
  g_hash_table_iter_init(&it, cs->consumed);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    int64_t issued_at = *(const int64_t *)value;
    if (now >= issued_at && now - issued_at >= SIGNET_CHALLENGE_TTL_S) {
      cs->retired_through = MAX(cs->retired_through, issued_at);
      g_hash_table_iter_remove(&it);
    }
  }
}

static void signet_challenge_store_unref(gpointer data) {
  SignetChallengeStore *cs = data;
  if (!g_atomic_int_dec_and_test(&cs->refs)) return;
  sodium_memzero(cs->key, sizeof(cs->key));
  g_hash_table_destroy(cs->consumed);
  g_mutex_clear(&cs->mu);
  g_free(cs);
}

static gboolean signet_challenge_cleanup_tick(gpointer data) {
  signet_challenge_store_cleanup(data, (int64_t)time(NULL));
  return G_SOURCE_CONTINUE;
}

SignetChallengeStore *signet_challenge_store_new(void) {
  if (sodium_init() < 0) return NULL;
  SignetChallengeStore *cs = g_new0(SignetChallengeStore, 1);
  crypto_auth_hmacsha256_keygen(cs->key);
  g_mutex_init(&cs->mu);
  cs->consumed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  cs->retired_through = -1;
  /* The daemon dispatches the default GLib context even without HTTP enabled. */
  cs->refs = 2;
  cs->cleanup_source = g_timeout_source_new_seconds(5);
  g_source_set_callback(cs->cleanup_source, signet_challenge_cleanup_tick, cs,
                        signet_challenge_store_unref);
  g_source_attach(cs->cleanup_source, NULL);
  return cs;
}

void signet_challenge_store_free(SignetChallengeStore *cs) {
  if (!cs) return;
  g_source_destroy(cs->cleanup_source);
  g_source_unref(cs->cleanup_source);
  /* GLib retains callback data during dispatch. Its destroy notifier releases
   * the source's reference only after any concurrently running tick returns. */
  signet_challenge_store_unref(cs);
}

static void signet_challenge_mac(const SignetChallengeStore *cs,
                                 const unsigned char *payload,
                                 const char *agent_id, size_t agent_len,
                                 unsigned char *mac) {
  unsigned char input[CHALLENGE_PAYLOAD_BYTES + SIGNET_AUTH_AGENT_ID_MAX];
  memcpy(input, payload, CHALLENGE_PAYLOAD_BYTES);
  memcpy(input + CHALLENGE_PAYLOAD_BYTES, agent_id, agent_len);
  crypto_auth_hmacsha256(mac, input, CHALLENGE_PAYLOAD_BYTES + agent_len, cs->key);
}

char *signet_challenge_issue(SignetChallengeStore *cs,
                              const char *agent_id,
                              int64_t now) {
  if (!cs || !agent_id || !agent_id[0] || now < 0) return NULL;
  size_t agent_len = strnlen(agent_id, SIGNET_AUTH_AGENT_ID_MAX + 1);
  if (agent_len > SIGNET_AUTH_AGENT_ID_MAX) return NULL;

  unsigned char raw[CHALLENGE_BYTES];
  uint64_t issued_be = GUINT64_TO_BE((uint64_t)now);
  memcpy(raw, &issued_be, sizeof(issued_be));
  randombytes_buf(raw + sizeof(issued_be), CHALLENGE_NONCE_BYTES);
  signet_challenge_mac(cs, raw, agent_id, agent_len, raw + CHALLENGE_PAYLOAD_BYTES);

  char *hex = g_malloc(CHALLENGE_HEX_LEN + 1);
  return sodium_bin2hex(hex, CHALLENGE_HEX_LEN + 1, raw, sizeof(raw));
}

static SignetAuthResult signet_challenge_validate(const SignetChallengeStore *cs,
    const char *challenge, const char *agent_id, int64_t now, int64_t *issued_at) {
  size_t agent_len = strnlen(agent_id, SIGNET_AUTH_AGENT_ID_MAX + 1);
  unsigned char raw[CHALLENGE_BYTES];
  /* Require the canonical encoding so the same MAC cannot have two replay keys. */
  if (agent_len > SIGNET_AUTH_AGENT_ID_MAX ||
      strnlen(challenge, CHALLENGE_HEX_LEN + 1) != CHALLENGE_HEX_LEN ||
      strspn(challenge, "0123456789abcdef") != CHALLENGE_HEX_LEN ||
      sodium_hex2bin(raw, sizeof(raw), challenge, CHALLENGE_HEX_LEN,
                     NULL, NULL, NULL) != 0)
    return SIGNET_AUTH_ERR_CHALLENGE_MISMATCH;

  unsigned char mac[crypto_auth_hmacsha256_BYTES];
  signet_challenge_mac(cs, raw, agent_id, agent_len, mac);
  if (sodium_memcmp(mac, raw + CHALLENGE_PAYLOAD_BYTES, sizeof(mac)) != 0)
    return SIGNET_AUTH_ERR_CHALLENGE_MISMATCH;

  uint64_t issued_be;
  memcpy(&issued_be, raw, sizeof(issued_be));
  uint64_t issued = GUINT64_FROM_BE(issued_be);
  if (now < 0 || issued > (uint64_t)now ||
      (uint64_t)now - issued >= SIGNET_CHALLENGE_TTL_S)
    return SIGNET_AUTH_ERR_CHALLENGE_EXPIRED;
  *issued_at = (int64_t)issued;
  return SIGNET_AUTH_OK;
}

/* Authorization has passed. Check and commit single use under one lock. */
static SignetAuthResult signet_challenge_consume(SignetChallengeStore *cs,
    const char *challenge, int64_t issued_at, int64_t now) {
  SignetAuthResult result;
  g_mutex_lock(&cs->mu);
  if (issued_at <= cs->retired_through) {
    result = SIGNET_AUTH_ERR_CHALLENGE_EXPIRED;
  } else if (g_hash_table_contains(cs->consumed, challenge)) {
    result = SIGNET_AUTH_ERR_CHALLENGE_REPLAYED;
  } else {
    if (g_hash_table_size(cs->consumed) >= CHALLENGE_CONSUMED_MAX)
      signet_challenge_cleanup_locked(cs, now);
    if (g_hash_table_size(cs->consumed) >= CHALLENGE_CONSUMED_MAX) {
      result = SIGNET_AUTH_ERR_INTERNAL;
    } else {
      int64_t *stamp = g_new(int64_t, 1);
      *stamp = issued_at;
      g_hash_table_insert(cs->consumed, g_strdup(challenge), stamp);
      result = SIGNET_AUTH_OK;
    }
  }
  g_mutex_unlock(&cs->mu);
  return result;
}

/* ----------------------------- tag extraction ----------------------------- */

static const char *signet_event_get_tag_value(NostrEvent *evt, const char *tag_name) {
  if (!evt || !tag_name) return NULL;

  NostrTags *tags = nostr_event_get_tags(evt);
  if (!tags) return NULL;

  size_t n = nostr_tags_size(tags);
  for (size_t i = 0; i < n; i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    if (!tag) continue;
    size_t tn = nostr_tag_size(tag);
    if (tn < 2) continue;
    const char *name = nostr_tag_get(tag, 0);
    if (name && strcmp(name, tag_name) == 0) {
      return nostr_tag_get(tag, 1);
    }
  }
  return NULL;
}

/* ----------------------------- verification ------------------------------ */

static SignetAuthResult signet_auth_verify_bound(SignetChallengeStore *cs,
                                    const SignetFleetRegistry *fleet,
                                    const char *auth_event_json,
                                    int64_t now,
                                    const char *expected_purpose,
                                    const char *expected_agent,
                                    const char *expected_pubkey,
                                    const char *expected_token_hash,
                                    char **out_agent_id,
                                    char **out_pubkey_hex) {
  if (out_agent_id) *out_agent_id = NULL;
  if (out_pubkey_hex) *out_pubkey_hex = NULL;

  if (!cs || !auth_event_json) return SIGNET_AUTH_ERR_INVALID_EVENT;

  /* 1. Deserialize the event. */
  NostrEvent *evt = nostr_event_new();
  if (!evt) return SIGNET_AUTH_ERR_INTERNAL;

  /* Use the backend-independent compact parser (same as the NIP-46 path).
   * nostr_event_deserialize() routes through the optional json_interface
   * backend, which signet does not install — so it fails with "no backend" and
   * would make all challenge auth (D-Bus TCP, NIP-5L, bootstrap /auth) reject
   * valid events. The compact parser has no such dependency. */
  if (!nostr_event_deserialize_compact(evt, auth_event_json, NULL)) {
    nostr_event_free(evt);
    return SIGNET_AUTH_ERR_INVALID_EVENT;
  }

  /* 2. Check kind. */
  int kind = nostr_event_get_kind(evt);
  if (kind != SIGNET_AUTH_KIND) {
    nostr_event_free(evt);
    return SIGNET_AUTH_ERR_WRONG_KIND;
  }

  /* 3. Verify signature. */
  if (!nostr_event_check_signature(evt)) {
    nostr_event_free(evt);
    return SIGNET_AUTH_ERR_BAD_SIGNATURE;
  }

  /* 4. Extract tags. */
  const char *challenge = signet_event_get_tag_value(evt, "challenge");
  const char *agent_id = signet_event_get_tag_value(evt, "agent");
  const char *purpose = signet_event_get_tag_value(evt, "purpose");
  const char *pubkey = nostr_event_get_pubkey(evt);

  if (!challenge || !challenge[0]) {
    nostr_event_free(evt);
    return SIGNET_AUTH_ERR_MISSING_CHALLENGE;
  }
  if (!agent_id || !agent_id[0]) {
    nostr_event_free(evt);
    return SIGNET_AUTH_ERR_MISSING_AGENT;
  }
  if (!purpose || !purpose[0]) {
    nostr_event_free(evt);
    return SIGNET_AUTH_ERR_MISSING_PURPOSE;
  }
  if (strcmp(purpose, expected_purpose) != 0) {
    nostr_event_free(evt);
    return SIGNET_AUTH_ERR_WRONG_PURPOSE;
  }

  if (expected_agent && strcmp(agent_id, expected_agent) != 0) {
    nostr_event_free(evt);
    return SIGNET_AUTH_ERR_CHALLENGE_MISMATCH;
  }
  if (expected_pubkey && (!pubkey || g_ascii_strcasecmp(pubkey, expected_pubkey) != 0)) {
    nostr_event_free(evt);
    return SIGNET_AUTH_ERR_PUBKEY_MISMATCH;
  }
  if (expected_token_hash) {
    const char *token_hash = signet_event_get_tag_value(evt, "token");
    if (!token_hash || strcmp(token_hash, expected_token_hash) != 0) {
      nostr_event_free(evt);
      return SIGNET_AUTH_ERR_INVALID_EVENT;
    }
  }

  /* 5. Verify the stateless challenge's MAC, agent binding and TTL. */
  int64_t issued_at;
  SignetAuthResult result = signet_challenge_validate(cs, challenge, agent_id, now,
                                                      &issued_at);

  if (result != SIGNET_AUTH_OK) {
    nostr_event_free(evt);
    return result;
  }

  /* 6. Fleet registry checks. */
  if (fleet) {
    /* Check deny list first (highest precedence). */
    if (fleet->is_denied && fleet->is_denied(pubkey, fleet->user_data)) {
      nostr_event_free(evt);
      return SIGNET_AUTH_ERR_DENIED;
    }

    /* Check pubkey matches agent_id. */
    if (fleet->get_agent_pubkey) {
      char *expected = fleet->get_agent_pubkey(agent_id, fleet->user_data);
      if (!expected || !expected[0]) {
        g_free(expected);
        nostr_event_free(evt);
        return SIGNET_AUTH_ERR_NOT_IN_FLEET;
      }
      if (expected) {
        bool match = (g_ascii_strcasecmp(expected, pubkey) == 0);
        g_free(expected);
        if (!match) {
          nostr_event_free(evt);
          return SIGNET_AUTH_ERR_PUBKEY_MISMATCH;
        }
      }
    }

    /* Check fleet membership. */
    if (fleet->is_in_fleet && !fleet->is_in_fleet(pubkey, fleet->user_data)) {
      nostr_event_free(evt);
      return SIGNET_AUTH_ERR_NOT_IN_FLEET;
    }
  }

  /* 7. Commit single use only after all proof and authorization checks. */
  result = signet_challenge_consume(cs, challenge, issued_at, now);
  if (result != SIGNET_AUTH_OK) {
    nostr_event_free(evt);
    return result;
  }

  /* Success — return agent_id and pubkey. */
  if (out_agent_id) *out_agent_id = g_strdup(agent_id);
  if (out_pubkey_hex) *out_pubkey_hex = g_strdup(pubkey);

  nostr_event_free(evt);
  return SIGNET_AUTH_OK;
}

SignetAuthResult signet_auth_verify(SignetChallengeStore *cs,
    const SignetFleetRegistry *fleet, const char *auth_event_json, int64_t now,
    char **out_agent_id, char **out_pubkey_hex) {
  return signet_auth_verify_bound(cs, fleet, auth_event_json, now, "signet-auth",
      NULL, NULL, NULL, out_agent_id, out_pubkey_hex);
}

SignetAuthResult signet_bootstrap_auth_verify(SignetChallengeStore *cs,
    const char *auth_event_json, int64_t now, const char *agent_id,
    const char *bootstrap_pubkey, const char *token_hash) {
  if (!agent_id || !agent_id[0] || !bootstrap_pubkey || !bootstrap_pubkey[0] ||
      !token_hash || !token_hash[0]) return SIGNET_AUTH_ERR_INVALID_EVENT;
  return signet_auth_verify_bound(cs, NULL, auth_event_json, now,
      "signet-bootstrap", agent_id, bootstrap_pubkey, token_hash, NULL, NULL);
}

void signet_challenge_store_cleanup(SignetChallengeStore *cs, int64_t now) {
  if (!cs) return;

  g_mutex_lock(&cs->mu);

  signet_challenge_cleanup_locked(cs, now);

  g_mutex_unlock(&cs->mu);
}

const char *signet_auth_result_string(SignetAuthResult r) {
  switch (r) {
    case SIGNET_AUTH_OK:                   return "ok";
    case SIGNET_AUTH_ERR_INVALID_EVENT:    return "invalid event";
    case SIGNET_AUTH_ERR_WRONG_KIND:       return "wrong event kind";
    case SIGNET_AUTH_ERR_BAD_SIGNATURE:    return "bad signature";
    case SIGNET_AUTH_ERR_MISSING_CHALLENGE:return "missing challenge tag";
    case SIGNET_AUTH_ERR_CHALLENGE_MISMATCH:return "challenge mismatch";
    case SIGNET_AUTH_ERR_CHALLENGE_EXPIRED:return "challenge expired";
    case SIGNET_AUTH_ERR_CHALLENGE_REPLAYED:return "challenge replayed";
    case SIGNET_AUTH_ERR_MISSING_AGENT:   return "missing agent tag";
    case SIGNET_AUTH_ERR_MISSING_PURPOSE: return "missing purpose tag";
    case SIGNET_AUTH_ERR_WRONG_PURPOSE:   return "wrong purpose (expected signet-auth)";
    case SIGNET_AUTH_ERR_PUBKEY_MISMATCH: return "pubkey does not match agent_id";
    case SIGNET_AUTH_ERR_NOT_IN_FLEET:    return "not in fleet registry";
    case SIGNET_AUTH_ERR_DENIED:          return "agent is in deny list";
    case SIGNET_AUTH_ERR_INTERNAL:        return "internal error";
    default:                              return "unknown error";
  }
}
