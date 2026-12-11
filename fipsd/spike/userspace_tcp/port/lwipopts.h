#ifndef FIPSD_SPIKE_LWIPOPTS_H
#define FIPSD_SPIKE_LWIPOPTS_H
/* lwIP configuration for the userspace-TCP spike (nostrc-28k61): IPv6 + TCP
 * only, raw API, no OS layer. One fiber (ustack's stack fiber) owns every lwIP
 * call, so NO_SYS=1 with no locking is sound even on a multi-worker scheduler:
 * the fiber may migrate between threads but never runs twice at once. */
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
/* Heap from libc so ASan sees every allocation and sizing is not a spike concern. */
#define MEM_LIBC_MALLOC             1
#define MEMP_MEM_MALLOC             1
#define MEM_ALIGNMENT               8
#define PBUF_POOL_SIZE              64
/* 1280 (the TUN/IPv6 minimum the shim presents) - 40 (IPv6) - 20 (TCP). */
#define TCP_MSS                     1220
#define TCP_WND                     (32 * TCP_MSS)
#define TCP_SND_BUF                 (32 * TCP_MSS)
#define TCP_SND_QUEUELEN            (4 * TCP_SND_BUF / TCP_MSS)
#define TCP_LISTEN_BACKLOG          1
#define MEMP_NUM_TCP_SEG            256
#define LWIP_WND_SCALE              1
#define TCP_RCV_SCALE               2
#define LWIP_TCP_SACK_OUT           0
#define LWIP_CALLBACK_API           1
#define LWIP_STATS                  0
#define LWIP_DEBUG                  0
#define LWIP_HOOK_FILENAME          "ustack_hooks.h"
#define LWIP_HOOK_IP6_ROUTE(src, dest) ustack_route_hook((src), (dest))
#endif
