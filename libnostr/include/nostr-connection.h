#ifndef __NOSTR_CONNECTION_H__
#define __NOSTR_CONNECTION_H__

#include "nostr-export.h"

/* Public header exposing GI-friendly names for Connection. */

#include <stdbool.h>
#include "channel.h"      /* GoChannel */
#include "go.h"           /* GoContext */
#include "error.h"        /* Error */

#ifdef __cplusplus
extern "C" {
#endif

/* Canonical typedef for GI-style naming */
typedef struct _NostrConnectionPrivate NostrConnectionPrivate;

typedef struct _NostrConnection {
    NostrConnectionPrivate *priv;
    GoChannel *send_channel;
    GoChannel *recv_channel;
} NostrConnection;

/* The resolver synchronously emits every answer from one lookup, including
 * any literal address. Return false on lookup failure, cancellation, or if
 * emit returns false. Never retain emit/emit_data. Strings are borrowed for
 * the duration of an emit call and must be unscoped numeric IPv4 or IPv6.
 * The resolver runs on the dialing caller/worker, not the WebSocket service
 * thread. Honor cancel (nullable) and impose a bounded deadline yourself. */
typedef bool (*NostrDialEmitAddress)(const char *numeric_address, void *emit_data);
typedef bool (*NostrDialResolve)(const char *hostname, unsigned port, GoContext *cancel,
                                 NostrDialEmitAddress emit, void *emit_data, void *user_data);
/* Addresses are canonical numeric strings; policy must classify both address
 * families, including IPv4-mapped IPv6. Return false to reject the whole dial. */
typedef bool (*NostrDialAllowAddress)(const char *numeric_address, void *user_data);

typedef struct {
    NostrDialResolve resolve;
    NostrDialAllowAddress allow_address;
    void *user_data;
} NostrDialPolicy;

/* Canonical API */
NOSTR_API NostrConnection *nostr_connection_new(const char *url);
/* Cancellation interrupts queued request waits. A dependency call already in
 * progress retains its inputs until the service thread acknowledges it. */
NOSTR_API NostrConnection *nostr_connection_new_with_context(const char *url, GoContext *cancel);
/* NULL policy preserves the legacy behavior. Otherwise both callbacks are
 * required. Empty, invalid or mixed allowed/denied answers fail closed.
 * Only the first approved numeric address is dialed (no fallback); the URL
 * hostname is still used for HTTP authority and TLS identity. Policy dials
 * are direct WSS without redirects and require a DNS name (at most 127
 * bytes) or IPv4 URL host. Resolved IPv6 destinations are supported when
 * libwebsockets supports IPv6. The connection retains no callbacks. */
NOSTR_API NostrConnection *nostr_connection_new_with_dial_policy(
    const char *url, GoContext *cancel, const NostrDialPolicy *policy);
/* Nonblocking: wakes handshake and channel waiters without freeing conn. */
NOSTR_API void nostr_connection_interrupt(NostrConnection *conn);
/* Initialize exit ordering without opening a socket. Terminal shutdown must
 * follow relay-owner drainage; it joins LWS before OpenSSL's atexit cleanup. */
NOSTR_API void nostr_connection_runtime_init(void);
NOSTR_API void nostr_connection_shutdown(void);
NOSTR_API void nostr_connection_close(NostrConnection *conn);
NOSTR_API void nostr_connection_write_message(NostrConnection *conn, GoContext *ctx, char *message, Error **err);
NOSTR_API void nostr_connection_read_message(NostrConnection *conn, GoContext *ctx, char *buffer, size_t buffer_size, Error **err);

/* Accessors (GLib-friendly) */
/**
 * nostr_connection_get_send_channel:
 * @conn: (nullable): connection
 *
 * Returns: (transfer none) (nullable): internal send channel owned by connection
 */
NOSTR_API GoChannel *nostr_connection_get_send_channel(const NostrConnection *conn);

/**
 * nostr_connection_get_recv_channel:
 * @conn: (nullable): connection
 *
 * Direct consumers of this queue do not participate in the low-water
 * notification used by nostr_connection_read_message(). Do not mix raw and
 * managed reads on the same socket.
 *
 * Returns: (transfer none) (nullable): internal receive channel owned by connection
 */
NOSTR_API GoChannel *nostr_connection_get_recv_channel(const NostrConnection *conn);

/**
 * nostr_connection_is_running:
 * @conn: (nullable): connection
 *
 * Returns: whether the background service thread is running (false in test mode)
 */
NOSTR_API bool nostr_connection_is_running(const NostrConnection *conn);

#ifdef __cplusplus
}
#endif

#endif /* __NOSTR_CONNECTION_H__ */
