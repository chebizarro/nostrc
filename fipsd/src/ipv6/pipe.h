#ifndef FIPSD_IPV6_PIPE_H
#define FIPSD_IPV6_PIPE_H
/* A packet pipe: the IPv6 shim's host interface without a TUN device
 * (nostrc-n64iq.1; design docs/designs/fips-embedded-ipv6-spike-2026-12-11.md).
 * An embedded host stack (the userspace TCP of nostrc-n64iq.3) exchanges whole
 * IPv6 packets with the shim through two bounded channels: no descriptor, no
 * syscall, no privilege. It stands in for the six things the shim takes from a
 * TUN: frame read (host -> mesh), frame write (mesh -> host), readiness and
 * cancellation (the shim's stop channel instead of a descriptor), the node's
 * address, the device name ("pipe") and the host-drop counter.
 *
 * Toward the host the shim behaves as it does with a TUN: its writer clamps
 * inbound SYNs and parks while the pipe is full, so a host that stops reading
 * fills the shim's host queue and further packets are dropped and counted
 * there (host_drops), as with a kernel queue that is not drained.
 *
 * Toward the mesh the pipe is the burst buffer and its fullness is the
 * back-pressure point (nostrc-c65a5, nostrc-rm89s): the shim's reader parks
 * on the node's command mailbox instead of dropping, as upstream's reader
 * blocks on its channel, so the pipe fills only while the node is behind. A
 * send refused with EAGAIN is not lost: the host keeps the packet and sends
 * it again once fipsd_ipv6_pipe_writable() wakes it.
 *
 * One shim at a time uses a pipe (fipsd_ipv6_shim_config.pipe). The pipe takes
 * packets from the host only while that shim runs; the shim's stop refuses
 * further sends and carries what the host already queued into the node before
 * returning, so a host's last segments (a final ACK, a FIN) are not lost. */
#include "ipv6/queue.h"
#include "channel.h"
#include <fips/identity/address.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FIPSD_IPV6_PIPE_MTU_DEFAULT 1280u

typedef struct fipsd_ipv6_pipe fipsd_ipv6_pipe;
typedef struct fipsd_ipv6_pipe_config {
    uint16_t mtu;   /* IPv6 MTU presented to the host stack; 0: 1280 */
    size_t depth;   /* packets per direction; 0: FIPSD_IPV6_HOST_QUEUE_DEFAULT */
} fipsd_ipv6_pipe_config;
typedef struct fipsd_ipv6_pipe_counters {
    uint64_t sent;          /* host packets queued toward the mesh */
    uint64_t send_full;     /* host packets refused: the queue toward the mesh was full (EAGAIN) */
    uint64_t send_closed;   /* host packets refused: no shim running */
    uint64_t drained;       /* host packets the shim's stop carried into the node */
    uint64_t received;      /* packets handed to the host */
    uint64_t host_drops;    /* packets toward the host dropped because it was not reading */
} fipsd_ipv6_pipe_counters;

/* NULL with errno EINVAL (mtu below the IPv6 minimum of 1280) or ENOMEM. */
fipsd_ipv6_pipe *fipsd_ipv6_pipe_create(const fipsd_ipv6_pipe_config *config);
/* After the shim that used it is destroyed. Frees packets still queued. */
void fipsd_ipv6_pipe_destroy(fipsd_ipv6_pipe *pipe);

/* ---- host side: any thread or fiber; never blocks ---- */
/* Queues one IPv6 packet toward the mesh (copied). 0, or -1 with errno
 * EINVAL (empty or NULL), EMSGSIZE (longer than the MTU), EPIPE (no shim
 * running) or EAGAIN (the queue is full: not queued, counted in send_full;
 * the node is behind, so hold the packet and send it again on
 * fipsd_ipv6_pipe_writable). */
int fipsd_ipv6_pipe_send(fipsd_ipv6_pipe *pipe, const uint8_t *packet, size_t len);
/* The wake for room toward the mesh: after a send refused with EAGAIN, one
 * token arrives once the shim's reader has taken a packet, or the pipe opened
 * or closed (a later send then answers EPIPE). Capacity one, never closed;
 * a wake may be spurious, so send again and wait again on EAGAIN. Usable as a
 * select case. */
GoChannel *fipsd_ipv6_pipe_writable(fipsd_ipv6_pipe *pipe);
/* Packets toward the host: each value is a fipsd_ipv6_packet * the receiver
 * owns (fipsd_ipv6_packet_free); usable as a select case. */
GoChannel *fipsd_ipv6_pipe_inbound(fipsd_ipv6_pipe *pipe);
/* NULL when nothing is waiting. */
fipsd_ipv6_packet *fipsd_ipv6_pipe_try_receive(fipsd_ipv6_pipe *pipe);
void fipsd_ipv6_packet_free(fipsd_ipv6_packet *packet);
uint16_t fipsd_ipv6_pipe_mtu(const fipsd_ipv6_pipe *pipe);
/* The node's fd00::/8 address, known once the shim has started (the node's
 * identity is loaded by then); false before. A host stack registered after
 * the shim reads it from its own start. */
bool fipsd_ipv6_pipe_address(const fipsd_ipv6_pipe *pipe, fips_ipv6_address *out);
fipsd_ipv6_pipe_counters fipsd_ipv6_pipe_counters_read(const fipsd_ipv6_pipe *pipe);

/* ---- shim side (ipv6/shim.c only) ---- */
/* At shim create: claims the pipe (-1 EBUSY when another shim holds it) and
 * attaches the shim's host-drop counter, the pipe's view of host_drops. */
int fipsd_ipv6_pipe_attach(fipsd_ipv6_pipe *pipe, const _Atomic uint64_t *host_drops);
void fipsd_ipv6_pipe_detach(fipsd_ipv6_pipe *pipe);
/* At shim start: frees what an earlier run left in either direction, records
 * the address and takes host packets again. */
void fipsd_ipv6_pipe_open(fipsd_ipv6_pipe *pipe, const uint8_t address[16]);
/* At shim stop, before its drain: host packets are refused from here on. */
void fipsd_ipv6_pipe_close(fipsd_ipv6_pipe *pipe);
/* Host packets for the shim's reader (a select case); values are
 * fipsd_ipv6_packet *. */
GoChannel *fipsd_ipv6_pipe_outbound(fipsd_ipv6_pipe *pipe);
/* The shim's reader, after each packet it took off fipsd_ipv6_pipe_outbound:
 * wakes a host waiting on fipsd_ipv6_pipe_writable. */
void fipsd_ipv6_pipe_took(fipsd_ipv6_pipe *pipe);
/* The stop's drain: the next queued host packet, or NULL. Counted as drained
 * (and wakes a waiting host, as fipsd_ipv6_pipe_took does). */
fipsd_ipv6_packet *fipsd_ipv6_pipe_take_drain(fipsd_ipv6_pipe *pipe);
/* The shim's writer: hands packet (ownership moves) to the host, parking while
 * the pipe is full until there is room or `stop` closes; once stop is closed
 * it only takes the room there is. 0, or -1 with errno EMSGSIZE (longer than
 * the MTU) or ECANCELED, the packet freed. */
int fipsd_ipv6_pipe_write(fipsd_ipv6_pipe *pipe, fipsd_ipv6_packet *packet, GoChannel *stop);
#endif
