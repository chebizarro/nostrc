/* What lwIP asks its host for (nostrc-n64iq.2): a millisecond clock for its
 * timers and a random source for its ports; and the hooks (fipsd_lwip_hooks.h):
 * the source-address route, RFC 6528 initial sequence numbers, the
 * retransmission count, D-SACK and the TCP input seam. */
#include <sodium.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif
#include "lwip/opt.h"
#include "lwip/sys.h"
#include "lwip/netif.h"
#include "lwip/ip6_addr.h"
#include "lwip/tcp.h"
#include "lwip/priv/tcp_priv.h"
#include "fipsd_lwip_hooks.h"

/* tcp_init's seed for tcp_new_port() (fipsd_lwipopts.h, nostrc-4zmkn): in range, never its end. */
_Static_assert(TCP_ENSURE_LOCAL_PORT_RANGE(0xffffffffu) < TCP_LOCAL_PORT_RANGE_END &&
               TCP_ENSURE_LOCAL_PORT_RANGE(0x3fffu) < TCP_LOCAL_PORT_RANGE_END &&
               TCP_ENSURE_LOCAL_PORT_RANGE(0x3ffeu) == TCP_LOCAL_PORT_RANGE_END - 1 &&
               TCP_ENSURE_LOCAL_PORT_RANGE(0u) == TCP_LOCAL_PORT_RANGE_START,
               "the ephemeral port seed must stay below TCP_LOCAL_PORT_RANGE_END");

u32_t sys_now(void)
{
#ifdef _WIN32
    return (u32_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
#endif
}

uint64_t fipsd_lwip_now_us(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    uint64_t hz = (uint64_t)f.QuadPart, t = (uint64_t)c.QuadPart;
    return t / hz * 1000000u + t % hz * 1000000u / hz;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
#endif
}

uint32_t fipsd_lwip_port_rand(void)
{
    return randombytes_random();
}

struct netif *fipsd_lwip_route_by_source(const struct ip6_addr *src, const struct ip6_addr *dest)
{
    (void)dest;
    struct netif *netif;
    if (!src || ip6_addr_isany(src)) return NULL;
    NETIF_FOREACH(netif) {
        if (!netif_is_up(netif) || !netif_is_link_up(netif)) continue;
        for (int i = 0; i < LWIP_IPV6_NUM_ADDRESSES; ++i)
            if (ip6_addr_isvalid(netif_ip6_addr_state(netif, i)) && ip6_addr_eq(src, netif_ip6_addr(netif, i))) return netif;
    }
    return NULL;
}

/* RFC 6528 (nostrc-nkmdx): ISN = M + F(4-tuple, key). F is SipHash-2-4
 * (libsodium's crypto_shorthash), a keyed PRF, under a key fipsd_ustack_create
 * draws from the CSPRNG for each stack; M counts 4 us on the monotonic clock,
 * so one 4-tuple's ISNs advance with time (RFC 9293 3.4.1) while another
 * tuple's, or another stack's, are offset by a value an off-path host cannot
 * compute. Written while no stack exists, read on the stack fiber. */
static uint8_t isn_key[crypto_shorthash_KEYBYTES];
int fipsd_lwip_isn_rekey(void)
{
    if (sodium_init() < 0) return -1;
    randombytes_buf(isn_key, sizeof isn_key);
    return 0;
}
static uint32_t isn_clock(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    uint64_t hz = (uint64_t)f.QuadPart, t = (uint64_t)c.QuadPart;
    return (uint32_t)(t / hz * 250000u + t % hz * 250000u / hz);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 250000u + (uint64_t)ts.tv_nsec / 4000u);
#endif
}
uint32_t fipsd_lwip_isn(const uint8_t local[16], uint16_t local_port, const uint8_t remote[16], uint16_t remote_port)
{
    uint8_t in[36], h[crypto_shorthash_BYTES];
    memcpy(in, local, 16);
    in[16] = (uint8_t)(local_port >> 8); in[17] = (uint8_t)local_port;
    memcpy(in + 18, remote, 16);
    in[34] = (uint8_t)(remote_port >> 8); in[35] = (uint8_t)remote_port;
    crypto_shorthash(h, in, sizeof in, isn_key);
    return isn_clock() + ((uint32_t)h[0] | (uint32_t)h[1] << 8 | (uint32_t)h[2] << 16 | (uint32_t)h[3] << 24);
}
uint32_t fipsd_lwip_tcp_isn(const struct ip6_addr *local_ip, u16_t local_port, const struct ip6_addr *remote_ip, u16_t remote_port)
{
    /* addr[] holds the address in network order: its bytes are the wire's. */
    return fipsd_lwip_isn((const uint8_t *)local_ip->addr, local_port, (const uint8_t *)remote_ip->addr, remote_port);
}

/* D-SACK (RFC 2883; nostrc-ywdqs): the connection whose rcv_sacks start
 * with a D-SACK block the input hook put there, and the blocks it displaced.
 * The first segment that connection transmits (lwIP's duplicate ACK, built
 * with its SACK option before this hook runs) carries it; then they go back. */
uint64_t fipsd_lwip_dsacks;
#if LWIP_TCP_SACK_OUT
static struct tcp_pcb *dsack_pcb;
static struct tcp_sack_range dsack_saved[LWIP_TCP_MAX_SACK_NUM];
static void dsack_restore(void)
{
    memcpy(dsack_pcb->rcv_sacks, dsack_saved, sizeof dsack_saved);
    dsack_pcb = NULL;
}
static void dsack_mark(struct tcp_pcb *pcb, u32_t left, u32_t right)
{
    if (dsack_pcb) dsack_restore();   /* fipsd_lwip_tcp_input_done runs after every input */
    memcpy(dsack_saved, pcb->rcv_sacks, sizeof dsack_saved);
    memmove(&pcb->rcv_sacks[1], &pcb->rcv_sacks[0], sizeof pcb->rcv_sacks - sizeof pcb->rcv_sacks[0]);
    pcb->rcv_sacks[0].left = left;
    pcb->rcv_sacks[0].right = right;
    dsack_pcb = pcb;
}
#endif
void fipsd_lwip_tcp_input_done(void)
{
#if LWIP_TCP_SACK_OUT
    if (!dsack_pcb) return;
    for (struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next)
        if (p == dsack_pcb) { dsack_restore(); return; }
    dsack_pcb = NULL;   /* gone with its connection */
#endif
}

uint64_t fipsd_lwip_retransmits;
_Bool fipsd_lwip_out_rexmit;
void (*fipsd_lwip_tcp_xmit_hook)(const struct tcp_pcb *pcb, uint32_t seqno, uint32_t len, _Bool rexmit);
uint32_t *fipsd_lwip_tcp_out_opts(const struct pbuf *p, struct tcp_hdr *hdr, const struct tcp_pcb *pcb, uint32_t *opts)
{
    fipsd_lwip_out_rexmit = 0;
    if (!pcb) return opts;   /* a RST for no connection */
#if LWIP_TCP_SACK_OUT
    if (pcb == dsack_pcb) {
        if (TCPH_HDRLEN_BYTES(hdr) > TCP_HLEN && !(TCPH_FLAGS(hdr) & (TCP_SYN | TCP_FIN | TCP_RST))) ++fipsd_lwip_dsacks;
        dsack_restore();
    }
#endif
    u16_t hdrlen = (u16_t)TCPH_HDRLEN_BYTES(hdr);
    u32_t space = (u32_t)(p->tot_len > hdrlen ? p->tot_len - hdrlen : 0) +
                  ((TCPH_FLAGS(hdr) & (TCP_SYN | TCP_FIN)) ? 1u : 0u);
    u32_t seqno = lwip_ntohl(hdr->seqno);
    /* An active open numbers its SYN ISN - 1 with snd_nxt at the ISN (tcp_connect),
     * so every SYN is below snd_nxt: only one an RTO resends (nrtx) is a
     * retransmission (nostrc-sluuo). */
    bool rexmit = pcb->state == SYN_SENT ? pcb->nrtx > 0 : TCP_SEQ_LT(seqno, pcb->snd_nxt);
    if (space && rexmit) { ++fipsd_lwip_retransmits; fipsd_lwip_out_rexmit = 1; }
    if (space && fipsd_lwip_tcp_xmit_hook && pcb->state >= ESTABLISHED) fipsd_lwip_tcp_xmit_hook(pcb, seqno, space, rexmit);
    if (!space && !(TCPH_FLAGS(hdr) & TCP_RST) && pcb->state >= ESTABLISHED && seqno == pcb->snd_nxt) {
        u32_t edge = pcb->snd_wl2 + pcb->snd_wnd;   /* the peer's right edge, never below what it acknowledged */
        if (TCP_SEQ_LT(edge, pcb->lastack)) edge = pcb->lastack;
        /* The peer's window comes in units of 1 << snd_scale, rounded down,
         * so this view of its edge can fall short of the edge it announced,
         * and of data already sent up to it, by less than a unit: snd_nxt
         * stands then, as in Linux's tcp_acceptable_seq. Numbering at the
         * rounded edge put the ACK below the receiver's RCV.NXT (nostrc-0fqh4). */
        if (TCP_SEQ_GT(seqno, edge) && seqno - edge >= (1u << pcb->snd_scale)) hdr->seqno = lwip_htonl(edge);
    }
    return opts;
}

/* RFC 9293 3.10.7.4 for a segment without data, SYN or FIN: acceptable from
 * RCV.NXT to the window's right edge, the edge included, as BSD and Linux
 * take it; at a zero window that is SEG.SEQ = RCV.NXT. tcp_receive's own test
 * for its reply is the same (the one-token lwIP change, nostrc-0fqh4). */
static bool empty_acceptable(const struct tcp_pcb *pcb, u32_t seqno)
{
    return TCP_SEQ_BETWEEN(seqno, pcb->rcv_nxt, pcb->rcv_nxt + pcb->rcv_wnd);
}
/* Linux's tcp_invalid_ratelimit: at most one reply to an unacceptable bare
 * ACK per connection every 500 ms, so two ends whose views of each other's
 * window disagree cannot answer each other for ever. The last reply's
 * sys_now() (never 0) lives in the PCB's ext arg; a new PCB's is NULL. */
#define OOW_REPLY_MS 500u
static u8_t oow_id = 0xff;
static bool oow_reply_due(struct tcp_pcb *pcb)
{
    if (oow_id == 0xff) oow_id = tcp_ext_arg_alloc_id();
    u32_t now = sys_now() | 1u, last = (u32_t)(uintptr_t)tcp_ext_arg_get(pcb, oow_id);
    if (last && now - last < OOW_REPLY_MS) return false;
    tcp_ext_arg_set(pcb, oow_id, (void *)(uintptr_t)now);
    return true;
}

/* The TCP options of a segment lwIP is reading: the first opt1len bytes
 * follow the header, the rest are at opt2 (tcp_get_next_optbyte). */
typedef struct optview { const u8_t *first, *rest; u16_t len, first_len; } optview;
static u8_t opt_byte(const optview *o, u16_t i) { return !o->rest || i < o->first_len ? o->first[i] : o->rest[i - o->first_len]; }
static u32_t opt_u32(const optview *o, u16_t i)
{
    return (u32_t)opt_byte(o, i) << 24 | (u32_t)opt_byte(o, (u16_t)(i + 1)) << 16 |
           (u32_t)opt_byte(o, (u16_t)(i + 2)) << 8 | opt_byte(o, (u16_t)(i + 3));
}
/* The SACK option (RFC 2018): its highest right edge above the cumulative
 * ACK, and whether its first block is a D-SACK (RFC 2883 4: below the ACK,
 * or inside the second block), as Linux's tcp_check_dsack reads it. */
static void read_sack(fipsd_lwip_tcp_seg *s, const optview *o)
{
    for (u16_t i = 0; i < o->len;) {
        u8_t kind = opt_byte(o, i);
        if (kind == LWIP_TCP_OPT_EOL) return;
        if (kind == LWIP_TCP_OPT_NOP) { ++i; continue; }
        if (i + 1 >= o->len) return;
        u8_t len = opt_byte(o, (u16_t)(i + 1));
        if (len < 2 || i + len > o->len) return;
        if (kind == 5 && len >= 10 && (len - 2) % 8 == 0) {
            unsigned n = (len - 2u) / 8u;
            u32_t l0 = opt_u32(o, (u16_t)(i + 2)), r0 = opt_u32(o, (u16_t)(i + 6));
            s->dsack = TCP_SEQ_LT(l0, s->ackno);
            if (!s->dsack && n > 1) {
                u32_t l1 = opt_u32(o, (u16_t)(i + 10)), r1 = opt_u32(o, (u16_t)(i + 14));
                s->dsack = TCP_SEQ_LEQ(l1, l0) && TCP_SEQ_LEQ(r0, r1);
            }
            if (s->dsack) { s->dsack_left = l0; s->dsack_right = r0; }
            for (unsigned k = s->dsack ? 1 : 0; k < n; ++k) {
                u32_t r = opt_u32(o, (u16_t)(i + 6 + 8 * k));
                if (TCP_SEQ_GT(r, s->ackno) && (!s->sack || TCP_SEQ_GT(r, s->sack_high))) { s->sack = 1; s->sack_high = r; }
            }
            return;
        }
        i = (u16_t)(i + len);
    }
}
/* tcp_receive's duplicate ACK (its clauses 1-5), read before it runs: no
 * data, SYN or FIN, the ACK at lastack with data outstanding (the RTO timer
 * running), and the right edge of the send window where it was after
 * tcp_receive's own window update. */
static bool will_dupack(const struct tcp_pcb *pcb, const struct tcp_hdr *hdr, const struct pbuf *p)
{
    if ((TCPH_FLAGS(hdr) & (TCP_ACK | TCP_SYN | TCP_FIN | TCP_RST)) != TCP_ACK || p->tot_len) return false;
    if (pcb->state < ESTABLISHED || pcb->state == TIME_WAIT || hdr->ackno != pcb->lastack || pcb->rtime < 0) return false;
    u32_t wnd = SND_WND_SCALE(pcb, hdr->wnd), edge = pcb->snd_wl2 + pcb->snd_wnd, after = edge;
    if (TCP_SEQ_LT(pcb->snd_wl1, hdr->seqno) || (pcb->snd_wl1 == hdr->seqno && TCP_SEQ_LT(pcb->snd_wl2, hdr->ackno)) ||
        (pcb->snd_wl2 == hdr->ackno && wnd > pcb->snd_wnd))
        after = hdr->ackno + wnd;
    return after == edge;
}

uint64_t fipsd_lwip_oow_acks;
void (*fipsd_lwip_tcp_input_hook)(struct tcp_pcb *pcb, const fipsd_lwip_tcp_seg *seg);
int fipsd_lwip_tcp_inpacket(struct tcp_pcb *pcb, const struct tcp_hdr *hdr, u16_t optlen, u16_t opt1len,
                            const u8_t *opt2, const struct pbuf *p)
{
    /* An unacceptable bare ACK is dropped before lwIP reads its ACK field,
     * which it would otherwise count as a duplicate ACK (nostrc-0fqh4). */
    if (pcb->state >= ESTABLISHED && pcb->state != TIME_WAIT && !p->tot_len &&
        (TCPH_FLAGS(hdr) & (TCP_SYN | TCP_FIN | TCP_RST | TCP_ACK)) == TCP_ACK && !empty_acceptable(pcb, hdr->seqno)) {
        ++fipsd_lwip_oow_acks;
        if (oow_reply_due(pcb)) (void)tcp_send_empty_ack(pcb);
        return ERR_ABRT;
    }
    /* A listener's PCB is a tcp_pcb_listen, without ooseq or SACK state: test the state first. */
    bool synced = pcb->state >= ESTABLISHED && pcb->state != TIME_WAIT;
    fipsd_lwip_tcp_seg seg = {.seqno = hdr->seqno, .ackno = hdr->ackno, .len = p->tot_len, .flags = (u8_t)TCPH_FLAGS(hdr)};
    if (synced) {
        seg.dupack = will_dupack(pcb, hdr, p);
        optview o = {(const u8_t *)hdr + TCP_HLEN, opt2, optlen, opt1len};
        if (optlen) read_sack(&seg, &o);
    }
#if LWIP_TCP_SACK_OUT
    /* lwIP reads segment text up to FIN_WAIT_2 and answers one wholly below
     * rcv_nxt with an ACK at once (tcp_receive), touching no SACK block. */
    if (synced && pcb->state < CLOSE_WAIT && (pcb->flags & TF_SACK) && p->tot_len &&
        !(TCPH_FLAGS(hdr) & (TCP_SYN | TCP_FIN | TCP_RST)) && TCP_SEQ_LEQ(hdr->seqno + p->tot_len, pcb->rcv_nxt))
        dsack_mark(pcb, hdr->seqno, hdr->seqno + p->tot_len);
#endif
    if (synced && pcb->ooseq && p->tot_len && hdr->seqno == pcb->rcv_nxt)
        tcp_set_flags(pcb, TF_ACK_DELAY);
    if (pcb->state >= ESTABLISHED && pcb->state != TIME_WAIT && (TCPH_FLAGS(hdr) & TCP_ACK) &&
        TCP_SEQ_LT(hdr->seqno, pcb->snd_wl1) && TCP_SEQ_BETWEEN(hdr->ackno, pcb->lastack + 1, pcb->snd_nxt)) {
        pcb->snd_wnd = SND_WND_SCALE(pcb, hdr->wnd);
        if (pcb->snd_wnd_max < pcb->snd_wnd) pcb->snd_wnd_max = pcb->snd_wnd;
        pcb->snd_wl2 = hdr->ackno;
    }
    if (fipsd_lwip_tcp_input_hook) fipsd_lwip_tcp_input_hook(pcb, &seg);
    return ERR_OK;
}
