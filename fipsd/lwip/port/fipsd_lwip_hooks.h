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
/* LWIP_HOOK_TCP_ISN (nostrc-nkmdx): the initial sequence number of a new
 * connection (an active open's SYN, a listener's SYN-ACK), RFC 6528's
 * M + F(local, local_port, remote, remote_port, key): a 4 us clock plus a
 * keyed hash of the 4-tuple, ports in host order. lwIP's own (no hook) is a
 * process-wide counter, so anyone who saw one connection's ISN could predict
 * the next and inject into or reset it off-path. fipsd_lwip_isn is the same
 * over addresses' 16 wire bytes. fipsd_lwip_isn_rekey draws a new key from
 * libsodium's CSPRNG: fipsd_ustack_create calls it for each stack, while no
 * other stack runs. 0, or -1 when libsodium cannot initialise. */
uint32_t fipsd_lwip_tcp_isn(const struct ip6_addr *local_ip, uint16_t local_port, const struct ip6_addr *remote_ip, uint16_t remote_port);
uint32_t fipsd_lwip_isn(const uint8_t local[16], uint16_t local_port, const uint8_t remote[16], uint16_t remote_port);
int fipsd_lwip_isn_rekey(void);
/* LWIP_HOOK_TCP_OUT_ADD_TCPOPTS, for every TCP segment lwIP transmits
 * (before its checksum): adds no option (returns opts) and
 *  - counts retransmissions in fipsd_lwip_retransmits (nostrc-n64iq.12). lwIP
 *    never moves snd_nxt back (an RTO records rto_end instead), and the hook
 *    runs before a segment advances it, so a segment that carries sequence
 *    space below snd_nxt is a retransmission (RTO, fast retransmit, or a
 *    repeated zero-window probe); in SYN_SENT, where lwIP numbers the SYN
 *    below snd_nxt from the start, a SYN an RTO resent (nostrc-sluuo). fipsd_lwip_out_rexmit says whether the
 *    packet lwIP is about to hand its netif is one (the netif's output reads
 *    and clears it; nostrc-rm89s).
 *  - sends a bare ACK at the peer's right edge when snd_nxt is past it, as
 *    Linux's tcp_acceptable_seq does (nostrc-o2xea). lwIP puts snd_nxt on it,
 *    and a receiver drops a segment that starts past its window, ACK and all
 *    (RFC 9293 3.10.7.4): a peer whose window closed below data lwIP already
 *    sent then never hears lwIP's ACKs, so its own sender stalls, its reader
 *    with it, and the window never opens (the mixed TUN run at 1% loss; Linux
 *    also drops lwIP's 1-byte window probes while its receive queue holds
 *    data). The peer's window arrives in units of 1 << snd_scale, so the
 *    edge lwIP sees can be short of the real one by less than a unit: past
 *    it by less than that, snd_nxt stands, as in Linux (nostrc-0fqh4).
 * Written by lwIP's caller only: the ustack's stack fiber. */
uint32_t *fipsd_lwip_tcp_out_opts(const struct pbuf *p, struct tcp_hdr *hdr, const struct tcp_pcb *pcb, uint32_t *opts);
extern uint64_t fipsd_lwip_retransmits;
extern _Bool fipsd_lwip_out_rexmit;
/* Called by the same hook, when set, for each segment with sequence space
 * (data or FIN) a synchronized connection sends, with that space and
 * whether it is a retransmission as counted above: the userspace stack's
 * D-SACK undo counts what a recovery resent (nostrc-ywdqs), and its RTT
 * estimate, lost-retransmission detection and tail loss probe time what goes
 * (nostrc-w4ktp). A segment the netif refused (a full pipe) comes again when
 * lwIP sends it again. */
extern void (*fipsd_lwip_tcp_xmit_hook)(const struct tcp_pcb *pcb, uint32_t seqno, uint32_t len, _Bool rexmit);
/* A monotonic clock in microseconds (sys_now is lwIP's, in milliseconds). */
uint64_t fipsd_lwip_now_us(void);
/* LWIP_HOOK_TCP_INPACKET_PCB, before lwIP processes each TCP segment that
 * found a PCB (a listener's too; hdr's sequence number already in host
 * order, p holding only the segment's data). A bare ACK (no data, SYN, FIN
 * or RST) in a synchronized state that RFC 9293 3.10.7.4 finds unacceptable,
 * a sequence number outside RCV.NXT up to the window's right edge (the edge
 * included, as BSD and Linux take it, which covers a zero window), it drops
 * (non-zero) before lwIP reads its ACK field, and counts in
 * fipsd_lwip_oow_acks (nostrc-0fqh4). lwIP processes that field first and
 * counted such an ACK as a duplicate: two window-limited lwIP ends answered
 * each other's ACKs and tripped spurious fast retransmits. The reply RFC 9293
 * asks for goes at most every 500 ms per connection (Linux's
 * tcp_invalid_ratelimit; the PCB's ext arg holds the time). Any other segment
 * it lets through (0) after three things:
 *  - A data segment that starts at rcv_nxt while out-of-order data is queued
 *    fills (part of) a gap, which RFC 5681 4.2 acknowledges at once. lwIP's
 *    tcp_ack() delays that ACK unless one is already owed, so the sender's
 *    next step of loss recovery (a NewReno partial ACK) waited up to a 250 ms
 *    fast-timer tick, or past the RTO on a loaded host. The hook marks one
 *    owed first, which tcp_ack() turns into an immediate ACK.
 *  - A segment that acknowledges new data updates the send window even when
 *    its sequence number is older than the one the window last came from, as
 *    Linux's tcp_may_update_window does. lwIP takes the window only from a
 *    newer segment (RFC 793's SND.WL1 rule); a peer in loss recovery resends
 *    old data with a fresh ACK and a smaller window, so lwIP advanced lastack
 *    under the old window and its right edge slid past the peer's: it sent
 *    11 KB beyond the window in the mixed TUN run at 1% loss (nostrc-o2xea).
 *  - A data segment wholly below RCV.NXT (a retransmission of what this end
 *    already holds, or a duplicate) is reported to the peer as a D-SACK
 *    (RFC 2883) when the connection uses SACK: the hook puts its range
 *    first among the SACK blocks lwIP keeps (rcv_sacks), so the duplicate
 *    ACK lwIP sends for it at once carries it, and the transmit hook puts
 *    the blocks back as that ACK leaves (fipsd_lwip_dsacks counts them;
 *    nostrc-ywdqs). lwIP has no D-SACK. Without it a sender cannot tell a
 *    retransmission the path's reordering made needless from a repair: a
 *    kernel peer undoes such a recovery and widens its reordering window
 *    (RACK, tp->reordering) only on one.
 *  - It calls fipsd_lwip_tcp_input_hook when set, with what it read of the
 *    segment (fipsd_lwip_tcp_seg). The userspace stack sets it to note a
 *    connection entering fast recovery (NewReno, nostrc-o2xea) and for its
 *    reordering tolerance (nostrc-ywdqs).
 * fipsd_lwip_tcp_input_done, after lwIP's input returns, puts back blocks a
 * D-SACK displaced if no ACK carried it (an ACK lwIP could not send).
 * Set and called on the stack fiber only. */
typedef struct fipsd_lwip_tcp_seg {
    uint32_t seqno, ackno;
    uint32_t len;               /* data bytes */
    uint8_t flags;              /* TCP_ACK, TCP_SYN, ... */
    _Bool dupack;               /* lwIP's tcp_receive will count it as a duplicate ACK */
    _Bool sack;                 /* it carries SACK blocks (D-SACK or not) */
    uint32_t sack_high;         /* with sack: the right edge of its highest block */
    _Bool dsack;                /* its first SACK block is a D-SACK (RFC 2883 4) */
    uint32_t dsack_left, dsack_right;
} fipsd_lwip_tcp_seg;
extern void (*fipsd_lwip_tcp_input_hook)(struct tcp_pcb *pcb, const fipsd_lwip_tcp_seg *seg);
extern uint64_t fipsd_lwip_oow_acks, fipsd_lwip_dsacks;
int fipsd_lwip_tcp_inpacket(struct tcp_pcb *pcb, const struct tcp_hdr *hdr, uint16_t optlen, uint16_t opt1len,
                            const uint8_t *opt2, const struct pbuf *p);
void fipsd_lwip_tcp_input_done(void);
#endif
