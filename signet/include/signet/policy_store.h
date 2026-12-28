/* SPDX-License-Identifier: MIT
 *
 * policy_store.h - Policy storage backend interface for Signet.
 *
 * Policies are evaluated by (identity, client_pubkey, method, event_kind) and
 * return allow/deny with optional expiry (TTL).
 *
 * Phase 4:
 * - File-backed policy store is implemented (read-only; put/delete not supported yet)
 * - Stores return a stable reason_code describing which rule/default produced the decision
 */

#ifndef SIGNET_POLICY_STORE_H
#define SIGNET_POLICY_STORE_H

#ifdef __cplusplus
extern "C" {
#endif

#include <glib.h>
#include <stdbool.h>
#include <stdint.h>

/**
 * SignetPolicyStore:
 * Opaque policy storage backend.
 *
 * Since: 1.0
 */
typedef struct SignetPolicyStore SignetPolicyStore;

/**
 * SignetPolicyRuleDecision:
 * @SIGNET_POLICY_RULE_DENY: signet policy rule deny
 * @SIGNET_POLICY_RULE_ALLOW: signet policy rule allow
 *
 * Stored policy rule decision values.
 *
 * Since: 1.0
 */
typedef enum {
  SIGNET_POLICY_RULE_DENY = 0,
  SIGNET_POLICY_RULE_ALLOW = 1
} SignetPolicyRuleDecision;

/**
 * SignetPolicyKeyView:
 * @identity: borrowed.
 * @client_pubkey_hex: borrowed (may be hex or npub; implementation may normalize).
 * @method: borrowed.
 * @event_kind: -1 means wildcard/not-applicable.
 *
 * Borrowed lookup key for policy evaluation.
 *
 * Since: 1.0
 */
typedef struct {
  const char *identity;          /* borrowed */
  const char *client_pubkey_hex; /* borrowed (may be hex or npub; implementation may normalize) */
  const char *method;            /* borrowed */
  int event_kind;                /* -1 means wildcard/not-applicable */
} SignetPolicyKeyView;

/**
 * SignetPolicyValue:
 * @decision: allow/deny decision.
 * @expires_at: unix seconds; 0 means never/unknown.
 * @reason_code: stable non-secret reason code.
 *
 * Policy value returned by a policy backend.
 *
 * Since: 1.0
 */
typedef struct {
  SignetPolicyRuleDecision decision;
  int64_t expires_at;      /* unix seconds; 0 means never/unknown */

  /* Stable reason code describing how the decision was reached.
   * This pointer is owned by the policy store backend and must not be freed.
   * For the file backend this is a static string constant.
   *
   * Examples:
   * - "policy.deny.client"
   * - "policy.deny.method"
   * - "policy.deny.kind"
   * - "policy.allow.match"
   * - "policy.default_allow"
   * - "policy.default_deny"
   */
  const char *reason_code;
} SignetPolicyValue;

/* Get an existing policy value (including computed default for an identity policy).
 * Returns:
 *  - 0 if an identity policy was found and a decision was computed
 *  - 1 if no policy exists for the requested identity (treat as "not found")
 *  - -1 on error
 */
/**
 * signet_policy_store_get:
 * @ps: (not nullable): a #SignetPolicyStore
 * @key: (not nullable): key
 * @now: current Unix time in seconds
 * @out_val: (out) (not nullable): return location for val
 *
 * Get an existing policy value (including computed default for an identity policy). Returns:  - 0 if an identity policy was found and a decision was computed  - 1 if no policy exists for the requested identity (treat as "not found")  - -1 on error.
 *
 * Returns: operation-specific status or value as documented by the function
 *
 * Since: 1.0
 */
int signet_policy_store_get(SignetPolicyStore *ps,
                            const SignetPolicyKeyView *key,
                            int64_t now,
                            SignetPolicyValue *out_val);

/* Check the dedicated credential-delivery grant for an identity.
 *
 * Delivery is intentionally stricter than ordinary NIP-46 policy matching:
 * the identity policy must contain exactly one allow_clients entry matching
 * requester_pubkey_hex and exactly one allow_methods entry equal to
 * "credential.deliver", and no other rule: any kind list or deny list, or
 * any entry that could not be parsed, voids it.  Missing dimensions,
 * wildcards, default-allow, and mixed signing/delivery policies all fail
 * closed.
 */
bool signet_policy_store_has_exact_delivery_grant(
    SignetPolicyStore *ps, const char *identity,
    const char *requester_pubkey_hex, int64_t now);

/* Require a literal allow_methods entry for this identity and method.
 * Default-allow and wildcard identities/methods are not grants. Client
 * restrictions and explicit denies still apply to the authenticated pubkey.
 * This is not the delegated credential.deliver grant check above. */
bool signet_policy_store_has_exact_method_grant(
    SignetPolicyStore *ps, const char *identity, const char *client_pubkey_hex,
    const char *method, int64_t now);

/* Permissions a NIP-46 client names in its connect request
 * (connect params[2]: "sign_event:1,nip44_encrypt,..."). */
#define SIGNET_CONNECT_PERMS_MAX 128

typedef struct {
  GPtrArray *methods;  /* gchar*; each distinct method named */
  GArray *kinds;       /* gint64; each distinct sign_event:<kind> */
  bool sign_any_kind;  /* a bare "sign_event": every kind */
} SignetConnectPerms;

/* Parse a connect permission string. NULL or "" is an empty request. Returns
 * false, with @out cleared, for anything else that is not a comma-separated
 * list of method names ([a-z0-9_], at most 64 bytes), where only sign_event
 * may carry ":<kind>" (0..65535), at most SIGNET_CONNECT_PERMS_MAX entries.
 * A well-formed name parses whether or not it can be granted. On success
 * release with signet_connect_perms_clear(). */
bool signet_connect_perms_parse(const char *raw, SignetConnectPerms *out);
void signet_connect_perms_clear(SignetConnectPerms *perms);

/* Whether @identity's policy has connect_perms = "pairing" (and was read
 * without loss) right now. */
bool signet_policy_store_grants_connect_perms(SignetPolicyStore *ps, const char *identity);

/* Add the requested methods and kinds to @identity's allow lists and persist.
 * Does nothing unless that policy has connect_perms = "pairing", was read
 * without loss, and is default-deny with a method allow list (the shape in
 * which appending can only add; see the implementation note). Only signing, encryption and relay methods are granted;
 * management, credential, WebAuthn and unknown methods are skipped, as are
 * entries on a deny list, and a bare "sign_event" never becomes a kind
 * wildcard. The caller invokes this only for a connect
 * that consumed a pairing secret. sign_event itself is added only when signing
 * then reaches the requested kinds and no others; otherwise neither it nor the
 * kinds are added. The allow lists belong to the identity, so a grant applies
 * to every client bound to it. Returns the number of entries added, 0 when
 * nothing was granted, -1 on bad arguments. If the policy file cannot be
 * written the grant is undone, 0 is returned and @out_error (g_free) says why. */
int signet_policy_store_grant_connect_perms(SignetPolicyStore *ps,
                                            const char *identity,
                                            const SignetConnectPerms *perms,
                                            char **out_error);

/* The part of @perms that @client_pubkey_hex would be refused on @identity
 * today, as a permission string (g_free), or NULL when all of it is allowed.
 * Each entry is evaluated exactly as a request would be, so an operator can
 * add everything a client needs in one step. */
char *signet_policy_store_connect_perms_missing(SignetPolicyStore *ps,
                                                const char *identity,
                                                const char *client_pubkey_hex,
                                                const SignetConnectPerms *perms,
                                                int64_t now);

/* Free the policy store. Safe on NULL. */
/**
 * signet_policy_store_free:
 * @ps: (nullable): a #SignetPolicyStore
 *
 * Free the policy store. Safe on NULL.
 *
 * Since: 1.0
 */
void signet_policy_store_free(SignetPolicyStore *ps);

/* Set the full identity policy from a JSON object string.
 * Parses the JSON, updates the in-memory table, and persists to the backing
 * file (if file-backed).
 *
 * Expected JSON shape:
 *   {
 *     "default": "allow"|"deny",
 *     "allow_clients": ["*"|"<hex>"|"npub1..."],
 *     "deny_clients":  [...],
 *     "allow_methods": ["sign_event","nip04_encrypt",...],
 *     "deny_methods":  [...],
 *     "allow_kinds":   [1, 4, ...] or ["*"],
 *     "deny_kinds":    [...],
 *     "ttl_seconds":   3600,
 *     "connect_perms": "pairing"|"ignore"
 *   }
 *
 * Returns 0 on success, -1 on error.  out_error receives a heap string on
 * error (caller frees with g_free; may be NULL). */
/**
 * signet_policy_store_set_identity_json:
 * @ps: (not nullable): a #SignetPolicyStore
 * @identity: (not nullable): policy identity name
 * @policy_json: (nullable): policy json
 * @now: current Unix time in seconds
 * @out_error: (out) (transfer full) (nullable): return location for a newly allocated error string
 *
 * Set the full identity policy from a JSON object string. Parses the JSON, updates the in-memory table, and persists to the backing file (if file-backed).
 *
 * Returns: operation-specific status or value as documented by the function
 *
 * Since: 1.0
 */
int signet_policy_store_set_identity_json(SignetPolicyStore *ps,
                                          const char *identity,
                                          const char *policy_json,
                                          int64_t now,
                                          char **out_error);

/* File-backed policy store. */
/**
 * signet_policy_store_file_new:
 * @path: (nullable): policy file path
 *
 * File-backed policy store.
 *
 * Returns: (transfer full) (nullable): a newly allocated object, or %NULL on failure
 *
 * Since: 1.0
 */
SignetPolicyStore *signet_policy_store_file_new(const char *path);

/**
 * signet_policy_store_reload:
 * @ps: (not nullable): a #SignetPolicyStore
 * @now: current unix time in seconds
 *
 * Reload the backing policy file immediately.
 *
 * The store also reloads lazily (on SIGHUP flag or TTL expiry) from inside
 * signet_policy_store_get(). That deferral means a SIGHUP has no effect until
 * the next policy lookup, which on an idle daemon can be arbitrarily far away.
 * This entry point lets a signal-driven main-loop source apply the new policy
 * at the moment the operator asked for it, and it consumes the pending lazy
 * flag so the work is not repeated.
 *
 * Thread safety: safe to call concurrently with policy lookups.
 *
 * Returns: 0 on success, -1 if @ps is NULL or is not file-backed
 *
 * Since: 1.2
 */
int signet_policy_store_reload(SignetPolicyStore *ps, int64_t now);

/* SQLCipher-backed policy store (future implementation). */

#ifdef __cplusplus
}
#endif

#endif /* SIGNET_POLICY_STORE_H */
