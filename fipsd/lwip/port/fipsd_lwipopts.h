#ifndef FIPSD_LWIPOPTS_H
#define FIPSD_LWIPOPTS_H
/* lwIP configuration for fipsd's embedded node (nostrc-n64iq.2): IPv6 + TCP
 * only, raw API, no OS layer. One fiber owns every lwIP call, so NO_SYS=1 with
 * no locking is sound even on a multi-worker scheduler: the fiber may migrate
 * between threads but never runs twice at once (fipsd/src/ustack, nostrc-n64iq.3;
 * validated by the spike nostrc-28k61). */
#include "fipsd_lwip_prefix.h"

#define NO_SYS                      1
#define LWIP_TIMERS                 1
#define SYS_LIGHTWEIGHT_PROT        0
#define LWIP_NETCONN                0
#define LWIP_SOCKET                 0
#define LWIP_IPV4                   0
#define LWIP_IPV6                   1
#define LWIP_ARP                    0
#define LWIP_ETHERNET               0
#define LWIP_UDP                    0
#define LWIP_RAW                    0
#define LWIP_TCP                    1
#define LWIP_ICMP6                  1
#define LWIP_IPV6_MLD               0
#define LWIP_IPV6_AUTOCONFIG        0
#define LWIP_IPV6_DHCP6             0
#define LWIP_IPV6_DUP_DETECT_ATTEMPTS 0
#define LWIP_IPV6_SEND_ROUTER_SOLICIT 0
#define LWIP_IPV6_FRAG              1   /* the mesh may hand us fragments below 1280 */
#define LWIP_IPV6_REASS             1
#define IPV6_FRAG_COPYHEADER        1   /* 64-bit hosts: the reassembly helper holds a pointer */
#define LWIP_IPV6_NUM_ADDRESSES     1
#define LWIP_IPV6_SCOPES            0
#define LWIP_SINGLE_NETIF           0
#define LWIP_NETIF_LOOPBACK         0
#define LWIP_HAVE_LOOPIF            0
/* Heap from libc, so ASan sees every allocation. Pool sizing is n64iq.3's. */
#define MEM_LIBC_MALLOC             1
#define MEMP_MEM_MALLOC             1
#define MEM_ALIGNMENT               8
#define PBUF_POOL_SIZE              128
/* 1280 (the IPv6 minimum MTU the shim presents) - 40 (IPv6) - 20 (TCP). */
#define TCP_MSS                     1220
/* 64 x MSS (76 KiB) each way, up from 32 now that a full pipe is back-pressure
 * rather than loss (nostrc-ncqu2, measured in docs/designs/
 * fips-embedded-ipv6-spike-2026-12-11.md): +31-35 % in process, +44-86 % at a
 * 50 ms round trip, even at 1 % loss and without delay; +76 KiB per
 * connection. The queue and pools scale with it. */
#define TCP_WND                     (64 * TCP_MSS)
#define TCP_SND_BUF                 (64 * TCP_MSS)
#define TCP_SND_QUEUELEN            (4 * TCP_SND_BUF / TCP_MSS)
#define TCP_LISTEN_BACKLOG          1
#define SO_REUSE                    1   /* opted in only by userspace TCP listeners */
/* lwIP's ephemeral ports (49152-65535), seeded from LWIP_RAND, but never at
 * the range's end: tcp_new_port() increments before it compares with the end,
 * so a seed of 0xffff wrapped to port 0, which tcp_bind refused (ERR_BUF: an
 * EADDRINUSE listen or a failed connect in 1 process of 16384; nostrc-4zmkn).
 * fipsd_lwip_port.c checks it at compile time. */
#define TCP_LOCAL_PORT_RANGE_START  0xc000
#define TCP_LOCAL_PORT_RANGE_END    0xffff
#define TCP_ENSURE_LOCAL_PORT_RANGE(port) \
    ((u16_t)(TCP_LOCAL_PORT_RANGE_START + (u32_t)(port) % (u32_t)(TCP_LOCAL_PORT_RANGE_END - TCP_LOCAL_PORT_RANGE_START)))
#define MEMP_NUM_TCP_SEG            512
#define LWIP_WND_SCALE              1
#define TCP_RCV_SCALE               2   /* windows up to 256 KiB */
/* SACK toward the peer, and the peer's SACK toward us (nostrc-ywdqs): a
 * Linux peer's RACK, reordering detection and D-SACK undo need it (the
 * input hook adds D-SACK, fipsd_lwip_hooks.h), and so does the stack's own
 * reordering tolerance (ustack stack.c). It was off because with it a Linux
 * receiver compresses duplicate ACKs or carries them on its data, which
 * lwIP's Reno does not count, and every loss waited for the RTO (several
 * times slower at 1 % loss, nostrc-ncqu2); the stack now counts them as
 * RFC 6675 does. */
#define LWIP_TCP_SACK_OUT           1
/* RFC 6298 (2.1, 2.4): a 1 s initial RTO, instead of lwIP's 3 s. lwIP seeds
 * the RTT variance with it, which is also the floor its estimator decays to
 * at in-process round trips (2 slow ticks), so a segment lost before any RTT
 * sample, or after a retransmission (Karn), costs 1 s, not 3 s and its
 * doublings (nostrc-o2xea). */
#define LWIP_TCP_RTO_TIME           1000
#define LWIP_CALLBACK_API           1
/* Two per-PCB slots: when the input hook last answered an unacceptable bare
 * ACK (its 500 ms rate limit, fipsd_lwip_hooks.h; nostrc-0fqh4), and the
 * userspace stack's loss recovery state, which lives as long as the PCB, so
 * a connection released to lwIP at close keeps it (ustack stack.c,
 * nostrc-gvvki). */
#define LWIP_TCP_PCB_NUM_EXT_ARGS   2
#define LWIP_STATS                  0
/* One netif per packet pipe; route by source address (fipsd_lwip_hooks.h). */
#define LWIP_HOOK_FILENAME          "fipsd_lwip_hooks.h"
#define LWIP_HOOK_IP6_ROUTE(src, dest) fipsd_lwip_route_by_source((src), (dest))
/* RFC 6528 initial sequence numbers, keyed per stack (fipsd_lwip_hooks.h). */
#define LWIP_HOOK_TCP_ISN(local_ip, local_port, remote_ip, remote_port) \
    fipsd_lwip_tcp_isn((local_ip), (local_port), (remote_ip), (remote_port))
/* Retransmission count (fipsd_lwip_hooks.h); adds no TCP option. */
#define LWIP_HOOK_TCP_OUT_ADD_TCPOPTS(p, hdr, pcb, opts) fipsd_lwip_tcp_out_opts((p), (hdr), (pcb), (opts))
/* The immediate ACK for a segment that fills a gap, and NewReno's entry into
 * fast recovery (fipsd_lwip_hooks.h, ustack stack.c). */
#define LWIP_HOOK_TCP_INPACKET_PCB(pcb, hdr, optlen, opt1len, opt2, p) \
    fipsd_lwip_tcp_inpacket((pcb), (hdr), (optlen), (opt1len), (opt2), (p))
#define LWIP_DEBUG                  0
#endif
