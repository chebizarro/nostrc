/* SPDX-License-Identifier: MIT
 *
 * key_store_private.h - key_store.c internals shared with nip46_server.c.
 *
 * Not installed. NIP-46 client pairing for a CACHE-ONLY key store (no
 * persistent SignetStore). It mirrors the persistent pairing model
 * (signet_store_consume_connect_secret_and_bind /
 * signet_store_lookup_client_binding) for the lifetime of one process:
 *
 * - provision/adopt keep only the SHA-256 of the agent's pending one-time
 *   connect_secret on its hot-cache entry (never the secret itself);
 * - pairing consumes that secret and records client_pubkey -> agent_id with
 *   the secret's hash in ONE critical section under the key-store mutex;
 * - a binding is pinned to the exact hot-cache entry it was made against, so
 *   revoke, evict, rotate-key, restore or re-adopt invalidate it
 *   (no resurrection of prior authority); re-provision preserves it. The
 *   identity-replacing operations drop the
 *   agent's bindings at once;
 * - rotate-key leaves no pending secret (like the store row);
 *   signet_key_store_reissue_connect_secret mints one, as with a store;
 * - nothing survives the process: after a restart a cache-only signer holds
 *   no agents, secrets or bindings, and every client must be provisioned and
 *   paired again.
 *
 * Lock order for bound custody: ks->mu -> SQLite connection mutex/transaction.
 * Never acquire ks->mu while holding the connection mutex; revocation commits
 * and releases the database mutex before it evicts the hot key. Custody
 * callbacks must not re-enter the key store. No cache entry or binding pointer
 * may escape ks->mu.
 */

#ifndef SIGNET_KEY_STORE_PRIVATE_H
#define SIGNET_KEY_STORE_PRIVATE_H

#include "signet/key_store.h"
#include "store_connect_private.h"

/* Atomic NIP-46 admission for either backend. Resolution is non-consuming;
 * the callback must allow before any pairing state changes. Same statuses and
 * callback restrictions as signet_store_admit_connect_client. */
int signet_key_store_admit_connect_client(SignetKeyStore *ks, const char *secret,
                                          const char *client, int64_t now,
                                          SignetConnectAdmissionFn admit, void *data,
                                          char **out_agent_id);

int signet_key_store_admit_routed_connect(SignetKeyStore *ks, const char *secret,
                                          const char *client, int64_t now,
                                          SignetConnectAdmissionFn admit, void *data,
                                          const char *peer, char **out_agent_id);
int signet_key_store_ephemeral_lookup_route(SignetKeyStore *ks, const char *client,
                                             char **agent, char **hash, uint64_t *generation,
                                             char **out_peer);

/* Cache-only pairing: consumes the pending one-time @connect_secret of the
 * agent that holds it and binds @client_pubkey_hex (64 hex, any case) to
 * that agent, replacing any earlier binding of the same client key.
 * Returns 0 and sets *out_agent_id (g_free) on success, 1 when no agent in
 * this process holds that pending secret, -1 on error or when @ks has a
 * persistent store (use signet_store_consume_connect_secret_and_bind). */
int signet_key_store_ephemeral_pair_client(SignetKeyStore *ks,
                                           const char *connect_secret,
                                           const char *client_pubkey_hex,
                                           char **out_agent_id);

/* Cache-only binding lookup. Returns 0 and sets *out_agent_id (g_free) and,
 * when non-NULL, *out_bound_secret_hash (SHA-256 hex of the pairing secret,
 * g_free) while the agent still holds the identity the client paired with;
 * 1 when the client is not paired in this process or its agent was revoked,
 * rotated or replaced since (the stale binding is dropped); -1 on error or
 * when @ks has a persistent store. */
int signet_key_store_ephemeral_lookup_client(SignetKeyStore *ks,
                                             const char *client_pubkey_hex,
                                             char **out_agent_id,
                                             char **out_bound_secret_hash,
                                             uint64_t *out_generation);

/* Cache-only unbind (NIP-46 logout): drops @client_pubkey_hex's binding so
 * the client must connect again. Returns 0 when a binding was removed, 1 when
 * there was none, -1 on error or when @ks has a persistent store (use
 * signet_store_revoke_client). */
int signet_key_store_ephemeral_unbind_client(SignetKeyStore *ks,
                                             const char *client_pubkey_hex);

/* NIP-46 custody path. The pin comes from the initial binding lookup. The
 * callback runs only if that same binding still authorizes the client, while
 * ks->mu and (with a store) the SQLite writer transaction protect the key. */
int signet_key_store_with_bound_key(SignetKeyStore *ks, const char *agent_id,
                                    const char *client_pubkey,
                                    const char *bound_secret_hash,
                                    uint64_t generation,
                                    SignetKeyStoreCustodyFn fn, void *user_data);
int signet_key_store_crypt_bound(SignetKeyStore *ks, const char *agent_id,
                                 const char *client_pubkey,
                                 const char *bound_secret_hash,
                                 uint64_t generation, const char *method,
                                 const char *peer_pubkey, const char *input,
                                 char **out_result);
int signet_key_store_get_bound_pubkey(SignetKeyStore *ks, const char *agent_id,
                                      const char *client_pubkey,
                                      const char *bound_secret_hash,
                                      uint64_t generation, char out[65]);
/* For agent-id-scoped custody services which do not consume the agent nsec
 * (WebAuthn). The callback must not re-enter the key store. */
int signet_key_store_with_bound_session(SignetKeyStore *ks, const char *agent_id,
                                        const char *client_pubkey,
                                        const char *bound_secret_hash,
                                        uint64_t generation,
                                        int (*fn)(void *), void *data);

/* Number of cache-only client bindings currently held (test seam). */
unsigned int signet_key_store_ephemeral_binding_count(SignetKeyStore *ks);

#ifdef SIGNET_ENABLE_TEST_HOOKS
void signet_key_store_test_next_reissue_secret(SignetKeyStore *ks, const char *secret);
#endif

/* Install/clear the running daemon's public FIPS endpoint. */
void signet_key_store_set_fips_endpoint(SignetKeyStore *ks, const char *npub, uint16_t port);

#endif /* SIGNET_KEY_STORE_PRIVATE_H */
