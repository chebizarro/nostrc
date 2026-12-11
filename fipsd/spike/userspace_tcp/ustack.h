#ifndef FIPSD_SPIKE_USTACK_H
#define FIPSD_SPIKE_USTACK_H
/* Spike (nostrc-28k61): lwIP driven by libgo fibers, as the host IPv6 stack
 * behind fipsd's IPv6 shim instead of a kernel TUN. Not production code.
 *
 * Shape:
 *   - One stack fiber owns every lwIP call (NO_SYS=1). It selects on a single
 *     event channel and the stop channel, with lwIP's next timer deadline as
 *     the select timeout: no polling loop; it wakes for a frame, an
 *     application request or a protocol timer (TCP 250 ms only while PCBs are
 *     active, ND6/reassembly at 1 s).
 *   - One reader fiber per interface parks in gof_read() on the host end of a
 *     packet pipe (here: a datagram socketpair whose other end the shim treats
 *     as its TUN device) and forwards frames to the stack fiber. Output is a
 *     nonblocking write from the stack fiber; a full pipe drops the segment
 *     and TCP retransmits, as a full TUN queue would.
 *   - Each TCP connection is handed to the application as an ordinary
 *     SOCK_STREAM descriptor (one end of a socketpair). Two pump fibers per
 *     connection move bytes between the stack end of that pair and the PCB,
 *     with credit-based backpressure up and tcp_recved() after the bytes have
 *     been written down, so TCP flow control reaches the application. The
 *     application uses blocking read/write/SSL_set_fd on that descriptor
 *     from any thread: it needs no fibers and no lwIP knowledge.
 *
 * lwIP is a process-wide singleton; a process holds one ustack. Several
 * interfaces (nodes) may share it: an IPv6 route hook picks the outgoing
 * interface by source address. */
#include "runtime.h"
#include <stdint.h>

typedef struct ustack ustack;
typedef struct ustack_if ustack_if;
typedef struct ustack_listener ustack_listener;

typedef struct ustack_counters {
    uint64_t frames_in, frames_out, out_drops, in_errors, accepted, connected;
} ustack_counters;

/* Initialises lwIP (once per process). */
ustack *ustack_create(void);
/* Before the runtime starts. host_fd: the host end of a datagram packet pipe
 * (whole IPv6 packets, no framing); mtu: the IPv6 MTU the shim presents
 * (1280). address(ctx, out) yields the node's fd00::/8 address; it is called
 * from the subsystem's start, after the node has loaded its identity and the
 * pipe is up (the shim reads its own address at the same point). The ustack
 * owns host_fd's fiber registration but not its lifetime. */
typedef int (*ustack_address_fn)(void *ctx, uint8_t out[16]);
ustack_if *ustack_if_add(ustack *st, int host_fd, uint16_t mtu, ustack_address_fn address, void *ctx);
/* The interface's address once the runtime has started. */
void ustack_if_address(const ustack_if *u, uint8_t out[16]);
/* Register after the TUN services so it stops before the shims do. */
fipsd_subsystem *ustack_subsystem(ustack *st);
/* After the runtime has stopped and been joined. Closes stream descriptors
 * still held by the stack (not those handed to the application). */
void ustack_destroy(ustack *st);
ustack_counters ustack_counters_read(const ustack *st);

/* From any thread (not the stack fiber): a connected SOCK_STREAM descriptor,
 * owned by the caller, or -1 with errno set (ETIMEDOUT, ECONNREFUSED, ...). */
int ustack_connect(ustack *st, ustack_if *from, const uint8_t dst[16], uint16_t port, unsigned timeout_ms);
ustack_listener *ustack_listen(ustack *st, ustack_if *on, uint16_t port, unsigned timeout_ms);
/* A descriptor for the next accepted connection, or -1 (ETIMEDOUT). */
int ustack_accept(ustack_listener *l, unsigned timeout_ms);
/* Graceful drain before stopping: returns 0 once every connection the
 * application closed has had its bytes and FIN acknowledged, and every
 * TIME_WAIT has lingered ~1 s so the final ACK leaves through the shim and
 * node; or -1 with ETIMEDOUT. Evaluated by
 * the stack fiber after each event, no polling. Stopping without it aborts
 * PCBs with data still queued. */
int ustack_quiesce(ustack *st, unsigned timeout_ms);
/* Spike diagnostics: every connection's and PCB's state, to stderr. */
void ustack_debug_dump(ustack *st);
#endif
