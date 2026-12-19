/* SPDX-License-Identifier: MIT */
#ifndef SIGNET_NIP46_SERVER_PRIVATE_H
#define SIGNET_NIP46_SERVER_PRIVATE_H

#include "signet/nip46_server.h"
#include <nostr/nip46/nip46_envelope.h>

typedef enum {
  SIGNET_NIP46_REJECTED,
  SIGNET_NIP46_PAIRED,
  SIGNET_NIP46_REPLY_ONLY,
} SignetNip46Admission;

SignetNip46Admission signet_nip46_server_ingest_event(
    SignetNip46Server *server, const char *signer_pubkey, const char *signer_secret,
    const char *json, size_t len, const char *peer_npub,
    NostrNip46ReplySink *sink, int64_t now);

#endif
