#ifndef FIPSD_LWIP_HOOKS_H
#define FIPSD_LWIP_HOOKS_H
/* lwIP hooks (LWIP_HOOK_FILENAME in fipsd_lwipopts.h). */
#include <stdint.h>
struct netif;
struct ip6_addr;
struct pbuf;
struct tcp_hdr;
struct tcp_pcb;
/* LWIP_HOOK_IP6_ROUTE: the netif that holds the source address, or NULL.
 * The userspace stack (fipsd/src/ustack) gives each packet pipe, one per node,
 * its own netif carrying that node's fd00::/8 address. lwIP's own routing
 * treats every configured address as on-link (an implied /64) before it looks
 * at the source, so with two nodes in one process a SYN from A to B's address
 * would leave through B's pipe instead of A's and never cross the mesh. With
 * one netif lwIP returns before consulting the hook. */
struct netif *fipsd_lwip_route_by_source(const struct ip6_addr *src, const struct ip6_addr *dest);
/* LWIP_HOOK_TCP_OUT_ADD_TCPOPTS, for every TCP segment lwIP transmits: adds
 * no option (returns opts) and counts retransmissions in
 * fipsd_lwip_retransmits (nostrc-n64iq.12). lwIP never moves snd_nxt back (an
 * RTO records rto_end instead), and the hook runs before a segment advances
 * it, so a segment that carries sequence space below snd_nxt is a
 * retransmission (RTO, fast retransmit, or a repeated zero-window probe).
 * fipsd_lwip_out_rexmit says whether the packet lwIP is about to hand its
 * netif is one (the netif's output reads and clears it; nostrc-rm89s).
 * Written by lwIP's caller only: the ustack's stack fiber. */
uint32_t *fipsd_lwip_tcp_out_opts(const struct pbuf *p, const struct tcp_hdr *hdr, const struct tcp_pcb *pcb,
                                  uint32_t *opts);
extern uint64_t fipsd_lwip_retransmits;
extern _Bool fipsd_lwip_out_rexmit;
/* LWIP_HOOK_TCP_INPACKET_PCB, before lwIP processes each TCP segment that
 * found a PCB (a listener's too; hdr's sequence number already in host
 * order, p holding only the segment's data). It lets the segment through (0)
 * after two things:
 *  - A data segment that starts at rcv_nxt while out-of-order data is queued
 *    fills (part of) a gap, which RFC 5681 4.2 acknowledges at once. lwIP's
 *    tcp_ack() delays that ACK unless one is already owed, so the sender's
 *    next step of loss recovery (a NewReno partial ACK) waited up to a 250 ms
 *    fast-timer tick, or past the RTO on a loaded host. The hook marks one
 *    owed first, which tcp_ack() turns into an immediate ACK.
 *  - It calls fipsd_lwip_tcp_input_hook when set. The userspace stack sets it
 *    to note a connection entering fast recovery (NewReno, nostrc-o2xea).
 * Set and called on the stack fiber only. */
extern void (*fipsd_lwip_tcp_input_hook)(struct tcp_pcb *pcb);
int fipsd_lwip_tcp_inpacket(struct tcp_pcb *pcb, const struct tcp_hdr *hdr, const struct pbuf *p);
#endif
