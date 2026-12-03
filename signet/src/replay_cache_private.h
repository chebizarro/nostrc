/* SPDX-License-Identifier: MIT */
#ifndef SIGNET_REPLAY_CACHE_PRIVATE_H
#define SIGNET_REPLAY_CACHE_PRIVATE_H

#include "signet/replay_cache.h"
#include "signet/store.h"

#define SIGNET_REPLAY_MAX_SKEW_SECONDS (24 * 60 * 60)

/* Stable persisted lane IDs. Lanes isolate capacity, not identity: changing
 * sender class cannot make an already-executed event fresh again. */
typedef enum {
  SIGNET_REPLAY_NIP46_BOUND = 1,
  SIGNET_REPLAY_NIP46_UNPAIRED = 2,
  SIGNET_REPLAY_MGMT_PROVISIONER = 3,
  SIGNET_REPLAY_MGMT_SELF = 4,
  SIGNET_REPLAY_MGMT_GRANT = 5,
} SignetReplayLane;

/* Bind before publishing the cache to handlers. Store is borrowed. */
void signet_replay_cache_attach(SignetReplayCache *cache, SignetStore *store,
                                SignetReplayLane lane);
bool signet_replay_is_durable(const SignetReplayCache *cache);

/* Durable cache only: early read-only check, before decryption. The write
 * path repeats validation; a successful check alone never admits execution. */
SignetReplayResult signet_replay_check(SignetReplayCache *cache, const char *id,
                                       int64_t created_at, int64_t now);

/* Only from the persistent connect admission callback, which owns the same
 * store's mutex and write transaction. Binding and marker commit together. */
SignetReplayResult signet_replay_mark_in_connect_tx(SignetReplayCache *cache,
    const char *sender, const char *id, int64_t created_at, int64_t now);

#endif
