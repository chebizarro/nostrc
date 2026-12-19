#ifndef NIP46_REPLY_SINK_INTERNAL_H
#define NIP46_REPLY_SINK_INTERNAL_H

#include "nostr/nip46/nip46_envelope.h"

typedef int (*Nip46SinkEnqueue)(void *, NostrNip46ReplySink *, char *, size_t, NostrNip46CancelHandle *);

/* Internal adapter hooks. Non-cancel settlement (including enqueue refusal)
 * invokes finish before notifying the host. Cancellation still invokes ops.cancel. */
NOSTR_NIP46_API NostrNip46ReplySink *nip46_reply_sink_new(const NostrNip46ReplySinkOps *,
    void *ctx, void (*finish)(void *, int accepted));
/* Matches a transport's immutable enqueue operation; caller owns a live ref. */
NOSTR_NIP46_API void *nip46_reply_sink_live_context(NostrNip46ReplySink *, Nip46SinkEnqueue);

#endif
