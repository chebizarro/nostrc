#ifndef NOSTR_NIP46_ENVELOPE_H
#define NOSTR_NIP46_ENVELOPE_H

#include <nostr/nip46/export.h>

#include "nostr-event.h"
#include "nostr/nip46/nip46_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NOSTR_NIP46_EVENT_VERIFIED = 0,
    NOSTR_NIP46_EVENT_INVALID = -1,
    NOSTR_NIP46_EVENT_WRONG_KIND = -2
} NostrNip46EventStatus;

/* Strict signed kind-24133 event parsing and ID/signature verification.
 * Only VERIFIED transfers an owned event (nostr_event_free). WRONG_KIND
 * means structurally parsed but not signature-verified. Recipient, freshness
 * and replay are separate checks. Bytes need not be NUL-terminated. */
NOSTR_NIP46_API NostrNip46EventStatus nostr_nip46_event_verify(
    const char *bytes, size_t len, NostrEvent **out_event);
NOSTR_NIP46_API int nostr_nip46_event_matches_recipient(const NostrEvent *event,
                                                       const char *recipient_hex);

typedef void (*NostrNip46PublishNotify)(int accepted, void *data);
typedef struct NostrNip46CancelHandle NostrNip46CancelHandle;
typedef struct NostrNip46ReplySink NostrNip46ReplySink;

typedef struct {
    /* Nonblocking enqueue: 0 takes event_json, -1 leaves it with the caller.
     * The adapter retains a sink ref for async work and calls finish when
     * written or failed. May finish inline. Borrowed cancel may be retained
     * with a ref; check it and sink cancellation before writing. */
    int (*enqueue)(void *ctx, NostrNip46ReplySink *sink, char *event_json,
                   size_t len, NostrNip46CancelHandle *cancel);
    /* Idempotent fence/wake, may race enqueue; release transport work without
     * waiting on its caller or invoking callbacks while holding a lock. */
    void (*cancel)(void *ctx);
    void (*destroy)(void *ctx);
    /* Optional serialized-event cap, excluding outer transport framing. */
    size_t max_event_bytes;
} NostrNip46ReplySinkOps;

/* Copies ops; takes ctx only on success. Every call requires a live ref.
 * Single-use: deliver always consumes event_json (malloc-compatible), but
 * transfers notify data only on enqueue success (0). Then exactly one
 * terminal notify runs, possibly inline or on an adapter/cancelling thread.
 * Never hold adapter locks across cancel, finish, or last unref. */
NOSTR_NIP46_API NostrNip46ReplySink *nostr_nip46_reply_sink_new(const NostrNip46ReplySinkOps *, void *ctx);
NOSTR_NIP46_API NostrNip46ReplySink *nostr_nip46_reply_sink_ref(NostrNip46ReplySink *);
NOSTR_NIP46_API void nostr_nip46_reply_sink_unref(NostrNip46ReplySink *);
NOSTR_NIP46_API void nostr_nip46_reply_sink_cancel(NostrNip46ReplySink *);
NOSTR_NIP46_API int nostr_nip46_reply_sink_is_cancelled(NostrNip46ReplySink *);
NOSTR_NIP46_API size_t nostr_nip46_reply_sink_max_event_bytes(const NostrNip46ReplySink *);
NOSTR_NIP46_API void nostr_nip46_reply_sink_finish(NostrNip46ReplySink *, int accepted);
NOSTR_NIP46_API int nostr_nip46_reply_sink_deliver(NostrNip46ReplySink *, char *event_json,
    NostrNip46CancelHandle *, NostrNip46PublishNotify, void *data);

/* Build plain (unencrypted) NIP-46 request/response events. These
 * compatibility helpers do not apply transport crypto. Prefer the encrypted
 * builders below for kind-24133 network traffic. */
NOSTR_NIP46_API int nostr_nip46_build_request_event(const char *sender_pubkey_hex,
                                    const char *receiver_pubkey_hex,
                                    const char *request_json,
                                    NostrEvent **out_event);

NOSTR_NIP46_API int nostr_nip46_build_response_event(const char *sender_pubkey_hex,
                                     const char *receiver_pubkey_hex,
                                     const char *response_json,
                                     NostrEvent **out_event);

/* Encrypt content with the session-owned negotiated mode and build a kind
 * 24133 event. The response builder uses exactly the same mode as requests. */
NOSTR_NIP46_API int nostr_nip46_build_encrypted_request_event(
    NostrNip46Session *session,
    const char *sender_pubkey_hex,
    const char *receiver_pubkey_hex,
    const char *request_json,
    NostrEvent **out_event);
NOSTR_NIP46_API int nostr_nip46_build_encrypted_response_event(
    NostrNip46Session *session,
    const char *sender_pubkey_hex,
    const char *receiver_pubkey_hex,
    const char *response_json,
    NostrEvent **out_event);

#ifdef __cplusplus
}
#endif

#endif /* NOSTR_NIP46_ENVELOPE_H */
