#ifndef NIP46_FIPS_WS_CODEC_H
#define NIP46_FIPS_WS_CODEC_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define NIP46_WS_HTTP_MAX 8192u
#define NIP46_WS_CLIENT_SEND_MAX 65536u
#define NIP46_WS_SERVER_SEND_MAX 131072u

typedef struct Nip46Ws Nip46Ws;
typedef enum { NIP46_WS_SERVER, NIP46_WS_CLIENT } Nip46WsRole;
typedef enum { NIP46_WS_TEXT = 1, NIP46_WS_CLOSE = 8, NIP46_WS_PING = 9, NIP46_WS_PONG = 10 } Nip46WsEvent;

/* Private, single-owner codec. No concurrent or reentrant calls on one object.
 * Borrow an already-connected O_NONBLOCK SOCK_STREAM and an optional pollable
 * wake fd (-1 disables it). The codec never closes either fd, drains the wake
 * fd, or changes descriptor flags. On macOS it sets SO_NOSIGPIPE on the socket.
 * To interrupt I/O from another thread, signal the wake fd, not the stream.
 * Keep the wake readable until the owner observes it. The owner closes the
 * stream after all codec calls are done. Free only releases codec storage.
 * Sends wait for writable readiness and do not pump reads. If both peers make
 * overlapping backpressured sends, the write deadline bounds the stall; this
 * API does not provide a full-duplex nonblocking pump.
 * The inbound message buffer is allocated once, at exactly message_cap bytes.
 *
 * Calls return 0 or a positive errno value (never inspect errno). I/O takes an
 * absolute CLOCK_MONOTONIC deadline, also checked under continuous traffic.
 * Cancellation takes priority over stream readiness when both are observed.
 * ETIMEDOUT, ECANCELED and ECONNRESET (including bare EOF) are distinct from
 * a received WebSocket CLOSE. A successful write means fully sent to the local
 * stream, not read by the peer. After a failed upgrade or frame write, discard
 * the connection; it may contain a partial write. Invalid local arguments and
 * send-size/UTF-8 validation failures do not put bytes on the wire.
 */
int nip46_ws_new(Nip46Ws **out, int fd, int wake_fd, Nip46WsRole role,
                 size_t message_cap);
void nip46_ws_free(Nip46Ws *ws);

/* Call once. Client host is the authority (including port if needed); pass
 * NULL for server. Both directions cap the HTTP header including its final
 * CRLF at NIP46_WS_HTTP_MAX. No extensions or subprotocols are negotiated. */
int nip46_ws_upgrade(Nip46Ws *ws, const char *host, struct timespec deadline);

/* Payload limits exclude WebSocket framing. Text is UTF-8; no trailing NUL
 * is required. The send limit is enforced here and by send_text. */
int nip46_ws_check_send_size(Nip46WsRole role, size_t len);
int nip46_ws_send_text(Nip46Ws *ws, const void *data, size_t len, struct timespec deadline);
int nip46_ws_send_ping(Nip46Ws *ws, const void *data, size_t len, struct timespec deadline);
/* Sends CLOSE once; code 0 with no reason sends an empty payload. Receive can
 * still be used to await the peer's CLOSE. Close the fd after that or timeout. */
int nip46_ws_send_close(Nip46Ws *ws, uint16_t code, const void *reason, size_t len,
                        struct timespec deadline);

/* TEXT (also for UTF-8 binary), PONG, or CLOSE. Ping is answered automatically;
 * peer close is echoed unless we already sent one. Control payloads are raw
 * bytes (CLOSE includes the optional two-byte big-endian status). The view is
 * borrowed until the next receive or free; it is not NUL terminated, and may
 * be NULL for an empty message. Outputs are set only on success.
 * A read deadline/cancel preserves partial receive state for the next call.
 * If an automatic control write fails, the connection is instead unusable:
 * nip46_ws_recv then returns ENOTCONN on subsequent calls, as do writes.
 * EPROTO/EILSEQ attempts a protocol close, then makes the codec unusable.
 * EMSGSIZE stops reading without draining the rejected frame. The owner may
 * send a final bounded notice and CLOSE (e.g. 1009) before closing the fd. */
int nip46_ws_recv(Nip46Ws *ws, Nip46WsEvent *event, const uint8_t **data,
                  size_t *len, struct timespec deadline);

/* Readiness-driven alternative for full-duplex owners. EAGAIN preserves
 * receive state and write offset. The owner handles PING/CLOSE and deadlines.
 * Encode allocates a complete frame, freed by the caller. Do not mix modes. */
int nip46_ws_try_recv(Nip46Ws *, Nip46WsEvent *, const uint8_t **, size_t *);
int nip46_ws_encode(Nip46Ws *, Nip46WsEvent, const void *, size_t, uint8_t **, size_t *);
int nip46_ws_try_send(Nip46Ws *, const uint8_t *, size_t, size_t *offset);

#endif
