#ifndef FIPSD_USTACK_H
#define FIPSD_USTACK_H
/* The userspace TCP stack (nostrc-n64iq.3; design
 * docs/designs/fips-embedded-ipv6-spike-2026-12-11.md): lwIP as the host IPv6
 * stack behind the IPv6 shim's packet pipe (ipv6/pipe.h), so an embedded node
 * offers TCP over its fd00::/8 address with no TUN device and no privilege.
 * The bytes on the mesh are the ones a TUN-mode fipsd's kernel puts there.
 *
 * Shape:
 *   - One stack fiber owns every lwIP call (NO_SYS=1). It selects on its
 *     message channel, its stop channel and each pipe's inbound channel, with
 *     lwIP's next timer deadline as the select timeout: it wakes for a packet,
 *     an application request or a protocol timer, and never polls.
 *   - Output is fipsd_ipv6_pipe_send() from the stack fiber: never blocks; a
 *     full pipe is back-pressure (nostrc-rm89s): lwIP keeps the segment and
 *     the stack fiber sends it again on the pipe's writable wake.
 *   - Each TCP connection reaches the application as an ordinary connected
 *     SOCK_STREAM descriptor, one end of a local stream pair. Two pump fibers
 *     per connection move bytes between the other end and the PCB: up with
 *     credit-bounded chunks, down with tcp_recved() only once the bytes are
 *     written into the descriptor, so TCP flow control reaches the
 *     application. The application uses blocking or polled read/write (or
 *     SSL_set_fd) from any thread; it needs no fibers and no lwIP knowledge.
 *   - lwIP's "refused data" is never used: the receive callback always takes
 *     the segment (queued in order toward the application, bounded by the
 *     receive window). Refusing strands the bytes and the FIN behind them once
 *     the PCB reaches TIME_WAIT, where lwIP no longer offers them again.
 *
 * lwIP is process-wide, so a process holds one ustack. It serves up to
 * FIPSD_USTACK_MAX_PIPES packet pipes, one per in-process node, each with its
 * own lwIP netif carrying that node's address; packets leave through the
 * netif that holds their source address (fipsd/lwip/port/fipsd_lwip_hooks.h).
 *
 * Lifecycle: create -> attach pipes -> register the subsystem after each
 * pipe's shim subsystem -> runtime start (each pipe whose shim started gets
 * its address and comes up) -> streams -> stop -> runtime destroyed ->
 * destroy. One start per ustack.
 *
 * Stop (nostrc-n64iq.5). A graceful runtime drain (fipsd_runtime_drain) runs
 * the drain hooks in reverse registration order, so with the registration
 * above it goes:
 *   1. stream quiesce: the stack's drain hook waits, bounded by
 *      fipsd_ustack_config.quiesce_ms, until nothing the applications wrote is
 *      still on its way and every acknowledged byte is in its descriptor
 *      (fipsd_ustack_quiesce);
 *   2. stack stop: it then stops the stack fiber and waits for its teardown,
 *      which resets whatever is still open (streams still busy at the bound,
 *      idle and half-open ones), closes each stream's stack end once its
 *      pumps have exited (the application sees end of stream and EPIPE now),
 *      answers pending connects and accepts with ECANCELED, and leaves those
 *      segments in the pipe;
 *   3. shim drain: the shim's drain hook stops the shim, carrying what the
 *      pipe holds into the node;
 *   4. node drain: the node's Disconnect, then the runtime stops everything.
 * So a stop never truncates data the stack accepted or acknowledged unless
 * the bound expires first (counted in quiesce_expired), and never waits
 * longer than that bound plus the teardown. An immediate shutdown
 * (fipsd_runtime_shutdown) skips 1: the stop resets everything at once.
 *
 * Descriptors are gof_socket_t: an int on POSIX (a socketpair end), a SOCKET
 * on Windows (a loopback TCP pair: Windows' AF_UNIX streams lose end-of-stream
 * wakeups, nostrc-r3nqp); a loopback TCP pair wherever the local pair is
 * unavailable. The stack writes no file. They are not inherited by child
 * processes. The stack raises no SIGPIPE whatever the application does; the
 * application's own writes on Linux need MSG_NOSIGNAL or its own SIGPIPE
 * disposition (SO_NOSIGPIPE covers them where it exists). A reset reaches the application as end of
 * stream (reads return 0, writes fail with EPIPE), as a local stream pair
 * cannot carry ECONNRESET. Closing a descriptor while the peer has not
 * finished makes the connection an orphan, as closing a kernel socket does
 * (nostrc-n64iq.14): it is freed at once and lwIP finishes the PCB, resetting
 * the peer if it sends more and dropping it in FIN_WAIT_2 once
 * TCP_FIN_WAIT_TIMEOUT has passed since the close. Only a POSIX local pair shows the close (shutdown(SHUT_WR)
 * looks the same on a TCP pair and on Windows): there, a closed connection
 * whose peer stays open and silent lasts until the peer sends or the stop. A
 * close after a shutdown(SHUT_WR) is seen on lwIP's next slow timer tick.
 * On macOS do not block in recv() under SO_RCVTIMEO
 * on a descriptor: the kernel can miss an end of stream signalled while the
 * call goes to sleep and keep it asleep for the whole timeout (reproduced on
 * macOS 27 with a bare socketpair); wait in poll()/kqueue, or block without a
 * timeout. */
#include "ipv6/pipe.h"
#include "runtime.h"
#include <fips/identity/address.h>
#include <libgo/fiber.h>
#include <stdbool.h>
#include <stdint.h>

#define FIPSD_USTACK_MAX_PIPES 4u
#define FIPSD_USTACK_QUIESCE_DEFAULT_MS 5000u

typedef struct fipsd_ustack fipsd_ustack;
typedef struct fipsd_ustack_listener fipsd_ustack_listener;

typedef struct fipsd_ustack_counters {
    uint64_t frames_in;          /* packets from the pipes into lwIP */
    uint64_t frames_out;         /* packets lwIP handed to a pipe */
    uint64_t out_full;           /* held: the pipe toward the mesh was full; lwIP keeps the segment
                                  * unsent and sends it when the pipe has room (not a loss) */
    uint64_t out_closed;         /* dropped: the pipe's shim was not running */
    uint64_t out_errors;         /* dropped: any other refusal (oversize) */
    uint64_t in_errors;          /* packets lwIP could not take (allocation) */
    uint64_t connects;           /* connect requests the stack fiber handled */
    uint64_t connected;          /* ... that completed and reached the application */
    uint64_t connect_failed;     /* ... refused, unreachable, timed out or cancelled */
    uint64_t accepted;           /* inbound connections queued for the application */
    uint64_t accept_dropped;     /* inbound connections reset: the accept queue was full */
    uint64_t resets;             /* established connections the peer reset */
    uint64_t aborts;             /* connections this stack reset (application gone, allocation, stop) */
    uint64_t streams;            /* gauge: connections whose descriptor pair is open */
    uint64_t quiesced;           /* quiesce requests answered with success */
    uint64_t quiesce_expired;    /* graceful stops whose quiesce reached its bound */
    uint64_t retransmits;        /* TCP segments lwIP sent again (RTO, fast retransmit), every connection */
    uint64_t partial_acks;       /* NewReno: a hole retransmitted on a partial ACK in fast recovery */
    uint64_t rto_reorders;       /* send queues put back in sequence order after lwIP's RTO */
    uint64_t oow_acks;           /* bare ACKs outside the receive window, dropped unread (RFC 9293), every connection */
    uint64_t dsacks;             /* D-SACKs sent: duplicate data reported to the peer (RFC 2883), every connection */
    uint64_t reorder_undos;      /* fast recoveries D-SACKs proved needless (reordering): cwnd restored (RFC 3708) */
    uint64_t partial_held;       /* NewReno partial ACKs that resent nothing: the peer SACKed nothing above the ACK */
    uint64_t rtos;               /* lwIP's retransmission timeouts after the SYN (each backoff counts), every connection */
    uint64_t fins_held;          /* FINs lwIP could not queue, held until they could go at the stream's end */
    uint64_t tlps;               /* tail loss probes: a segment resent after 2 SRTT without an ACK (RFC 8985) */
    uint64_t lost_retransmits;   /* retransmissions found lost (RACK: later data arrived) and resent before the RTO */
} fipsd_ustack_counters;

typedef struct fipsd_ustack_config {
    unsigned quiesce_ms;         /* the graceful stop's quiesce bound; 0: FIPSD_USTACK_QUIESCE_DEFAULT_MS */
} fipsd_ustack_config;

/* config NULL: defaults. NULL with errno EBUSY (a ustack exists in this
 * process) or ENOMEM. Initialises lwIP on first use. */
fipsd_ustack *fipsd_ustack_create(const fipsd_ustack_config *config);
/* Before start: serve `pipe` (it outlives the ustack). 0, or -1 with errno
 * EINVAL, EALREADY (started) or ENOSPC (FIPSD_USTACK_MAX_PIPES). */
int fipsd_ustack_attach(fipsd_ustack *stack, fipsd_ipv6_pipe *pipe);
/* Register after the shim subsystem of every attached pipe: start reads each
 * pipe's address (fipsd_ipv6_pipe_address; known once its shim started) and
 * brings that netif up. A pipe whose shim did not start (its node was not
 * ready) stays down, as the shim does; connecting from it fails ENETDOWN. */
fipsd_subsystem *fipsd_ustack_subsystem(fipsd_ustack *stack);
/* After the runtime is destroyed (every fiber joined). Closes what the stack
 * still holds, including accepted descriptors nobody took. NULL is a no-op. */
void fipsd_ustack_destroy(fipsd_ustack *stack);
fipsd_ustack_counters fipsd_ustack_counters_read(const fipsd_ustack *stack);

/* ---- streams: any thread or fiber except the stack fiber ---- */
/* timeout_ms 0 waits without a bound of its own (TCP's SYN retries, the stop). */

/* A connected descriptor owned by the caller, or GOF_INVALID_SOCKET with
 * errno: ECONNREFUSED (reset by the peer), ETIMEDOUT (timeout_ms, or TCP gave
 * up), EHOSTUNREACH, EADDRNOTAVAIL (`local` is no up pipe's address), ENETDOWN
 * (the stack is not running, or no pipe is up), ECANCELED (stopped meanwhile)
 * or ENOMEM. `local` NULL: the first pipe that is up. */
gof_socket_t fipsd_ustack_connect(fipsd_ustack *stack, const fips_ipv6_address *local,
                                  const fips_ipv6_address *remote, uint16_t port, unsigned timeout_ms);
/* Listens on [local]:port (`local` NULL: every pipe; port 0: an ephemeral
 * port). NULL with errno EADDRINUSE, EADDRNOTAVAIL, ENETDOWN, ECANCELED or
 * ENOMEM. */
fipsd_ustack_listener *fipsd_ustack_listen(fipsd_ustack *stack, const fips_ipv6_address *local, uint16_t port);
uint16_t fipsd_ustack_listener_port(const fipsd_ustack_listener *listener);
/* The next inbound connection's descriptor (owned by the caller) and, when
 * `remote` is not NULL, the peer's address; or GOF_INVALID_SOCKET with errno
 * ETIMEDOUT or ECANCELED (closed or stopped). One accepting caller at a time. */
gof_socket_t fipsd_ustack_accept(fipsd_ustack_listener *listener, fips_ipv6_address *remote, unsigned timeout_ms);
/* fipsd_ustack_accept that also gives up with ECANCELED once `cancel` (a
 * done channel; NULL: none) is closed, leaving the listener as it was: an
 * owner that waits in accept on a fiber can then close the listener
 * (nostrc-n64iq.7). */
gof_socket_t fipsd_ustack_accept_until(fipsd_ustack_listener *listener, fips_ipv6_address *remote,
                                       unsigned timeout_ms, GoChannel *cancel);
/* Stops listening; connections queued for accept are closed. Not concurrently
 * with an accept on the same listener; the listener is gone afterwards (after
 * a stop, destroy frees it). */
void fipsd_ustack_listener_close(fipsd_ustack_listener *listener);

/* Graceful drain before a stop: 0 once nothing the applications wrote is
 * still on its way (in a descriptor, queued, unsent or unacknowledged by the
 * peer, or behind a pending FIN), every byte the stack acknowledged has been
 * written into its descriptor, and every TIME_WAIT is FIPSD_USTACK_LINGER_MS
 * old (so the final ACK left through the shim and node); or -1 with errno
 * ETIMEDOUT, ENETDOWN or ECANCELED. Connections still opening do not hold it.
 * Evaluated by the stack fiber after each message and timer, never polled.
 * Stopping without it aborts PCBs with data still queued. */
#define FIPSD_USTACK_LINGER_MS 1000u
int fipsd_ustack_quiesce(fipsd_ustack *stack, unsigned timeout_ms);
#endif
