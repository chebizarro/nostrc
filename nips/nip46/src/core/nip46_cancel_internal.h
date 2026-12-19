#ifndef NIP46_CANCEL_INTERNAL_H
#define NIP46_CANCEL_INTERNAL_H

#include "nostr/nip46/nip46_client.h"

typedef struct Nip46CancelWatch Nip46CancelWatch;

/* A completion handle may be shared across deliveries. Watch owns data on
 * success, and runs cancelled(data) outside the handle mutex. Unwatch does
 * not wait for a detached callback; destroy runs after both sides let go. */
Nip46CancelWatch *nip46_cancel_watch(NostrNip46CancelHandle *,
    void (*cancelled)(void *), void (*destroy)(void *), void *data);
void nip46_cancel_unwatch(NostrNip46CancelHandle *, Nip46CancelWatch *);

#endif
