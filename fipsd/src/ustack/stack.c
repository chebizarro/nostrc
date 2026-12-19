/* The stack fiber of the userspace TCP stack (ustack.h): the only code that
 * calls lwIP. lwIP headers come last: they rename lwIP's external symbols
 * with object-like macros (fipsd/lwip/port/fipsd_lwip_prefix.h). */
#define _DEFAULT_SOURCE 1
#define _DARWIN_C_SOURCE 1
#include "ustack/internal.h"
#include "log.h"
#include "select.h"
#include "fiber_errno.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "lwip/init.h"
#include "lwip/timeouts.h"
#include "lwip/sys.h"         /* sys_now: ustack_test_hold_out's bound */
#include "lwip/netif.h"
#include "lwip/ip6.h"
#include "lwip/tcp.h"
#include "lwip/pbuf.h"
#include "lwip/priv/tcp_priv.h"   /* tcp_active_pcbs, tcp_tw_pcbs: the quiesce check and the stop */
#include "fipsd_lwip_hooks.h"      /* fipsd_lwip_retransmits, fipsd_lwip_isn_rekey */

#define MOD "ustack"
#define BATCH 32
#define DUPTHRESH 3u        /* Reno's duplicate ACK threshold; see Reordering */

static _Atomic(fipsd_ustack *) g_stack;   /* lwIP is process-wide, so is the stack */
static _Atomic(GoChannel *) g_freed;      /* ustack_test_watch_frees */
void ustack_test_watch_frees(GoChannel *freed) { atomic_store(&g_freed, freed); }
typedef bool (*drop_fn)(void *, uint8_t *, size_t, bool);
static _Atomic(drop_fn) g_drop;           /* ustack_test_drop_out */
static void *_Atomic g_drop_user;
void ustack_test_drop_out(drop_fn drop, void *user) { atomic_store(&g_drop_user, user); atomic_store(&g_drop, drop); }
typedef unsigned (*hold_fn)(void *, const uint8_t *, size_t, bool);
static _Atomic(hold_fn) g_hold;           /* ustack_test_hold_out */
static void *_Atomic g_hold_user;
static _Atomic uint64_t g_hold_expired;
void ustack_test_hold_out(hold_fn hold, void *user) { atomic_store(&g_hold_user, user); atomic_store(&g_hold, hold); }
uint64_t ustack_test_hold_expired(void) { return atomic_load(&g_hold_expired); }
static _Atomic unsigned g_fail_fins;      /* ustack_test_fail_fins */
void ustack_test_fail_fins(unsigned n) { atomic_store(&g_fail_fins, n); }
unsigned ustack_test_fins_to_fail(void) { return atomic_load(&g_fail_fins); }
static _Atomic(fipsd_ipv6_pipe *) g_mute_in;   /* ustack_test_mute_in */
void ustack_test_mute_in(fipsd_ipv6_pipe *pipe) { atomic_store(&g_mute_in, pipe); }
static _Atomic(GoChannel *) g_ticks;            /* ustack_test_watch_ticks */
void ustack_test_watch_ticks(GoChannel *ticks) { atomic_store(&g_ticks, ticks); }

static void set_ip(ip_addr_t *a, const uint8_t b[16])
{
    memset(a, 0, sizeof *a);
    memcpy(ip_2_ip6(a)->addr, b, 16);
    IP_SET_TYPE_VAL(*a, IPADDR_TYPE_V6);
}
static void get_ip(fips_ipv6_address *out, const ip_addr_t *a) { memcpy(out->bytes, ip_2_ip6(a)->addr, 16); }
/* The up pipe that holds `local`, or the first up pipe; NULL with *error. */
static ustack_if *find_if(fipsd_ustack *st, const ustack_req *r, int *error)
{
    *error = r->has_local ? EADDRNOTAVAIL : ENETDOWN;
    for (size_t i = 0; i < st->npipes; ++i) {
        ustack_if *u = &st->pipes[i];
        if (u->up && (!r->has_local || !memcmp(u->addr, r->local.bytes, 16))) return u;
    }
    return NULL;
}

/* ---- connections ---- */
static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err);
static err_t on_sent(void *arg, struct tcp_pcb *pcb, u16_t len);
static err_t on_released_sent(void *arg, struct tcp_pcb *pcb, u16_t len);
static void on_err(void *arg, err_t err);

/* ---- Loss recovery state, per PCB (nostrc-gvvki) ----
 * NewReno and the reordering tolerance (below) keep their state in an
 * ustack_rec attached to the PCB as an lwIP ext arg (fipsd_lwipopts.h) when
 * the connection is made. lwIP frees it through the slot's destroy callback
 * in tcp_free, which every way a PCB goes passes through: closed, reset,
 * aborted, the FIN_WAIT_2 timeout, TIME_WAIT's end, the stack's teardown. A
 * PCB released to lwIP at close with data still queued (maybe_release: an
 * orphan, or a connection detached after the peer's FIN) so recovers as it
 * did while the application held it. The state used to be the connection's
 * and went with it. Released PCBs fell back to lwIP's Reno, which seldom
 * counts three duplicate ACKs from a Linux peer that negotiated SACK
 * (Reordering, below), so a loss in the tail waited for the RTO. */
#define RTT_RING 32u   /* segments timed at once (ustack_rec.sent) */
typedef struct ustack_rec {
    bool recovering;                /* NewReno: in fast recovery up to `recover` */
    uint32_t recover;               /* snd_nxt when lwIP entered fast recovery */
    /* Reordering tolerance (nostrc-ywdqs). */
    uint8_t dupthresh;              /* duplicate ACKs that start fast retransmit: 3, raised by a spurious one */
    uint8_t dups;                   /* duplicate ACKs since lastack last moved */
    bool sack_above;                /* the last ACK SACKed data above its cumulative ACK */
    uint32_t sack_seen;             /* the highest byte SACKed, within lastack .. snd_nxt */
    uint32_t lt;                    /* cwnd lent by extended limited transmit */
    bool undo_armed;                /* a fast recovery that D-SACKs may yet prove needless */
    bool degree_known;              /* the ACK that covered undo_low came: its dups are `degree` */
    uint8_t degree;                 /* duplicate ACKs before that ACK: how far the segment was overtaken */
    uint16_t undo_retrans;          /* retransmissions of that recovery not D-SACKed yet */
    uint16_t undo_sent;             /* retransmissions of that recovery */
    uint32_t undo_low, undo_high;   /* the sequence space it retransmitted */
    uint32_t prior_cwnd, prior_ssthresh;   /* before it */
    bool fin_held;                  /* a FIN lwIP could not queue, kept here (shutdown_tx, nostrc-46i2p) */
    /* Lost retransmissions and tail losses (RACK-TLP, lighter; nostrc-w4ktp).
     * Times are fipsd_lwip_now_us(). */
    uint32_t srtt_us, rttvar_us, min_rtt_us;   /* smoothed round trip, its variation (RFC 6298), least (0: no sample yet) */
    struct { uint32_t start, end; uint64_t at; } sent[RTT_RING];   /* the oldest segments sent once and not yet acknowledged: */
    uint8_t sent_first, sent_n;     /* their ranges and send times, for a round trip sample from each ACK */
    bool resent_on; uint32_t resent_lo, resent_hi;   /* the span resent and not yet acknowledged (Karn) */
    bool rtx_on;                    /* the hole at lastack was retransmitted and is still unacknowledged: */
    uint32_t rtx_seq, rtx_nxt;      /* its start; snd_nxt when that retransmission went */
    uint64_t rtx_at;
    bool mark_on; uint32_t mark;    /* the first new data sent reo_wnd or more after it */
    uint64_t reo_at;                /* RACK's reordering timer for it (0: off) */
    bool reo_seen;                  /* a D-SACK came: the path reorders (or repeats) */
    uint64_t pto_from;              /* the last send or ACK progress: the probe is due PTO after it (0: off) */
    bool probe_on;                  /* a probe of the last segment awaits its ACK: */
    uint32_t probe_end;
} ustack_rec;
static u8_t rec_id = 0xff;          /* the ext arg slot, taken once per process (fipsd_ustack_create) */
static void rec_destroy(u8_t id, void *data) { (void)id; free(data); }
static const struct tcp_ext_arg_callbacks rec_callbacks = {.destroy = rec_destroy};
static void rec_attach(struct tcp_pcb *pcb, ustack_rec *r)
{
    r->dupthresh = DUPTHRESH;
    tcp_ext_arg_set_callbacks(pcb, rec_id, &rec_callbacks);
    tcp_ext_arg_set(pcb, rec_id, r);
}
/* A synchronized PCB's state (a listener's slot is not ours; TIME_WAIT sends nothing). */
static ustack_rec *rec_of(const struct tcp_pcb *pcb)
{
    if (rec_id == 0xff || pcb->state < ESTABLISHED || pcb->state == TIME_WAIT) return NULL;
    return tcp_ext_arg_get(pcb, rec_id);
}
static fipsd_ustack *stack_now(void) { return atomic_load_explicit(&g_stack, memory_order_relaxed); }

static void detach(struct tcp_pcb *pcb)
{
    tcp_arg(pcb, NULL); tcp_recv(pcb, NULL); tcp_sent(pcb, NULL); tcp_err(pcb, NULL);
}
static void free_list(ustack_msg *m)
{
    while (m) { ustack_msg *next = m->next; free(m); m = next; }
}
static void conn_free(fipsd_ustack *st, ustack_conn *c)
{
    if (c->prev) c->prev->next = c->next; else if (st->conns == c) st->conns = c->next;
    if (c->next) c->next->prev = c->prev;
    free_list(c->head); free_list(c->ovf_head);
    void *v;
    if (c->down) { while (go_channel_try_receive(c->down, &v) == 0) free(v); go_channel_unref(c->down); }
    if (c->credits) go_channel_unref(c->credits);
    for (int i = 0; i < 2; ++i) if (!c->spawned[i]) free(c->done[i]);   /* a spawned pump hands its own over */
    if (c->fd != GOF_INVALID_SOCKET) {
        ustack_stream_close_stack_end(c->fd);
        atomic_fetch_sub_explicit(&st->streams, 1, memory_order_relaxed);
    }
    if (c->app_fd != GOF_INVALID_SOCKET) ustack_stream_close(c->app_fd);
    GoChannel *freed = atomic_load(&g_freed);
    if (freed) (void)go_channel_try_send(freed, st);
    free(c);
}
static ustack_conn *conn_new(fipsd_ustack *st, struct tcp_pcb *pcb)
{
    ustack_conn *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->st = st; c->fd = c->app_fd = c->app_end = GOF_INVALID_SOCKET;
    atomic_init(&c->up_pending, 0);
    c->done[0] = calloc(1, sizeof(ustack_msg)); c->done[1] = calloc(1, sizeof(ustack_msg));
    c->credits = go_channel_create(USTACK_CREDITS); c->down = go_channel_create(USTACK_DOWN_DEPTH);
    ustack_rec *r = calloc(1, sizeof *r);
    if (!c->done[0] || !c->done[1] || !c->credits || !c->down || !r) { free(r); conn_free(st, c); return NULL; }
    if (ustack_stream_pair(&c->fd, &c->app_fd, &c->probe, c->pair_ports) != 0) {
        c->fd = c->app_fd = GOF_INVALID_SOCKET; free(r); conn_free(st, c); return NULL;
    }
    if (c->pair_ports[0]) c->app_end = c->app_fd;   /* a loopback TCP pair */
    USTACK_COUNT(st, streams);
    for (unsigned i = 0; i < USTACK_CREDITS; ++i) (void)go_channel_try_send(c->credits, c);
    c->pcb = pcb;
    rec_attach(pcb, r);   /* the PCB's from now: lwIP frees it with the PCB */
    tcp_arg(pcb, c); tcp_recv(pcb, on_recv); tcp_sent(pcb, on_sent); tcp_err(pcb, on_err);
    c->next = st->conns;
    if (st->conns) st->conns->prev = c;
    st->conns = c;
    return c;
}
/* Freed once lwIP no longer calls back, no request waits on it and every
 * spawned pump has exited (they use fd and the channels). */
static bool conn_maybe_free(ustack_conn *c)
{
    if (c->pcb || c->connecting) return false;
    for (int i = 0; i < 2; ++i) if (c->spawned[i] && !c->exited[i]) return false;
    conn_free(c->st, c);
    return true;
}
/* The connection is over without a graceful close: abort the PCB (RST) when
 * lwIP still has it, drop what lwIP had not taken, and hang up the pair so
 * both pumps exit. */
static void conn_fail(ustack_conn *c, bool abort_pcb)
{
    if (c->pcb) {
        struct tcp_pcb *pcb = c->pcb;
        detach(pcb); c->pcb = NULL;
        if (abort_pcb) { tcp_abort(pcb); USTACK_COUNT(c->st, aborts); }
    }
    if (c->failed) return;
    c->failed = true;
    free_list(c->head); c->head = c->tail = NULL;
    go_channel_close(c->credits); go_channel_close(c->down);
    ustack_stream_hang_up(c->fd);
}
/* An orphan's PCB (maybe_release) has gone: data arrived after the
 * application's close (lwIP reset the peer), the peer reset, or FIN_WAIT_2
 * outlived TCP_FIN_WAIT_TIMEOUT. */
static void on_orphan_err(void *arg, err_t err)
{
    fipsd_ustack *st = arg;
    if (err == ERR_RST) USTACK_COUNT(st, resets);
    else USTACK_COUNT(st, aborts);
}
/* Our FIN is queued and the connection is done on this side, so lwIP
 * finishes the PCB on its own:
 *   - Both FINs are through (LAST_ACK, TIME_WAIT). Never tcp_close() here:
 *     with the receive window not fully reopened (the application has not
 *     drained what was acknowledged) lwIP answers that with a RST and drops
 *     unacknowledged data.
 *   - The application closed its descriptor while the peer has not finished
 *     (nostrc-n64iq.14): the connection is an orphan, as a closed kernel
 *     socket is. TF_RXCLOSED makes lwIP reset the peer if more data arrives
 *     and drop the PCB in FIN_WAIT_2 once TCP_FIN_WAIT_TIMEOUT has passed
 *     since now (lwIP stops refreshing pcb->tmr); without it a peer that
 *     never sends its FIN keeps the PCB forever, and the connection, its
 *     pair and pump down with it.
 *     Only once every acknowledged byte is in the descriptor; until then
 *     pump down writes into the closed pair, fails and the connection is
 *     reset, as a close with unread data is.
 * Either way the PCB keeps its loss recovery (ustack_rec) and NewReno's
 * partial ACKs (on_released_sent) for the data still queued. */
static void maybe_release(ustack_conn *c)
{
    if (!c->pcb || !c->shut_done) return;
    struct tcp_pcb *pcb = c->pcb;
    if (c->remote_fin) { detach(pcb); tcp_sent(pcb, on_released_sent); c->pcb = NULL; return; }
    if (!c->app_gone || c->failed || c->received != c->consumed || c->ovf_head) return;
    (void)tcp_shutdown(pcb, 1, 0);
    pcb->tmr = tcp_ticks;
    detach(pcb);
    tcp_arg(pcb, c->st); tcp_err(pcb, on_orphan_err); tcp_sent(pcb, on_released_sent);
    c->pcb = NULL;
    go_channel_close(c->down);   /* nothing is queued toward the application: pump down exits */
}

/* Toward the application, in order, never refused: lwIP holds refused data
 * and offers it again from its fast timer, which no longer visits a PCB that
 * a FIN behind that data moved to TIME_WAIT, stranding the bytes and the EOF.
 * Bounded by the receive window, as tcp_recved() follows consumption. */
static void down_flush(ustack_conn *c)
{
    while (c->ovf_head && go_channel_try_send(c->down, c->ovf_head) == 0) {
        c->ovf_head = c->ovf_head->next;
        if (!c->ovf_head) c->ovf_tail = NULL;
    }
}
static void down_push(ustack_conn *c, ustack_msg *k)
{
    k->next = NULL;
    if (!c->ovf_head && go_channel_try_send(c->down, k) == 0) return;
    if (c->ovf_tail) c->ovf_tail->next = k; else c->ovf_head = k;
    c->ovf_tail = k;
}
/* lwIP appends a write to the last unsent segment, and puts a shutdown's
 * FIN on it (tcp_write, tcp_send_fin). That is right while that segment ends
 * where the queued stream ends (snd_lbb). A retransmission tcp_rexmit moved
 * back to an empty unsent queue does not (fast retransmit, or a NewReno
 * partial ACK, whose sent callback writes next): its successors are already
 * out, so bytes appended to it take their sequence numbers while lwIP counts
 * them at the stream's end, leaving a hole the receiver waits on for ever
 * (FipsdUstackLossRecoveryTest stalled 1 run in ~40). Nothing is written or
 * shut down until that segment has gone; its ACK or the pipe's wake comes
 * back here. */
static bool unsent_tail_behind(const struct tcp_pcb *p)
{
    const struct tcp_seg *s = p->unsent;
    if (!s) return false;
    while (s->next) s = s->next;
    return TCP_SEQ_LT(lwip_ntohl(s->tcphdr->seqno) + TCP_TCPLEN(s), p->snd_lbb);
}
/* Ends the sending side: lwIP puts the FIN on the last unsent segment, or in
 * a segment of its own (tcp_send_fin). When it cannot allocate that segment
 * it marks the FIN pending (TF_CLOSEPEND) and tries again from its fast timer
 * (tcp_fasttmr; tcp_alloc's tcp_handle_closepend too), on whatever the
 * unsent queue holds then. That may be a retransmission tcp_rexmit moved
 * back to an otherwise empty queue that could not go at once (the peer's
 * window was smaller than it): the FIN then sits inside the stream, below
 * data already sent. A peer that has the data above it takes the stream as
 * ended there (lwIP bins its out-of-order queue, Linux's tcp_fin purges it),
 * and one that already had that segment never sees the FIN at all, while
 * lwIP takes it as acknowledged once the rest is (nostrc-46i2p). So the
 * stack keeps a pending FIN itself (fin_held) and asks lwIP again once the
 * unsent tail is the stream's end (send_held_fins), as flush does before its
 * own shutdown. */
static void shutdown_tx(struct tcp_pcb *pcb)
{
    unsigned fail = atomic_load_explicit(&g_fail_fins, memory_order_relaxed);
    if (fail && atomic_compare_exchange_strong(&g_fail_fins, &fail, fail - 1))
        tcp_set_flags(pcb, TF_CLOSEPEND);   /* ustack_test_fail_fins: what tcp_close_shutdown_fin does on ERR_MEM */
    else
        (void)tcp_shutdown(pcb, 0, 1);
    ustack_rec *r = rec_of(pcb);
    if (!r) return;
    bool held = (pcb->flags & TF_CLOSEPEND) != 0;
    if (held) {
        tcp_clear_flags(pcb, TF_CLOSEPEND);
        if (!r->fin_held) USTACK_COUNT(stack_now(), fins_held);
    }
    r->fin_held = held;
}
/* After lwIP's timers: every held FIN whose connection's unsent tail is the
 * stream's end again (released connections included). */
static void send_held_fins(void)
{
    for (struct tcp_pcb *p = tcp_active_pcbs, *next; p; p = next) {
        next = p->next;
        ustack_rec *r = rec_of(p);
        if (r && r->fin_held && !unsent_tail_behind(p)) shutdown_tx(p);
    }
}
static void flush(ustack_conn *c)
{
    if (!c->pcb) return;
    if (unsent_tail_behind(c->pcb)) {
        (void)tcp_output(c->pcb);   /* deferred inside tcp_input, which sends it as it returns */
        if (unsent_tail_behind(c->pcb)) { maybe_release(c); return; }
    }
    while (c->head) {
        ustack_msg *k = c->head;
        size_t left = k->len - k->off;
        u16_t room = tcp_sndbuf(c->pcb);
        if (!room) break;
        u16_t n = (u16_t)(left < room ? left : room);
        if (tcp_write(c->pcb, k->bytes + k->off, n, TCP_WRITE_FLAG_COPY) != ERR_OK) break;   /* queue full: on_sent resumes */
        k->off += n;
        if (k->off == k->len) {
            c->head = k->next;
            if (!c->head) c->tail = NULL;
            free(k);
            (void)go_channel_try_send(c->credits, c);
        }
    }
    /* A FIN lwIP cannot queue yet is held (shutdown_tx); the quiesce check counts it. */
    if (!c->head && c->shut_req && !c->shut_done) { shutdown_tx(c->pcb); c->shut_done = true; }
    (void)tcp_output(c->pcb);
    maybe_release(c);
}
static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    (void)err;
    ustack_conn *c = arg;
    if (!c) { if (p) { tcp_recved(pcb, p->tot_len); pbuf_free(p); } return ERR_OK; }
    ustack_msg *k = malloc(sizeof *k + (p ? p->tot_len : 0));
    if (!k) {   /* refusing would strand data: reset instead */
        if (p) pbuf_free(p);
        conn_fail(c, true);
        (void)conn_maybe_free(c);
        return ERR_ABRT;
    }
    memset(k, 0, sizeof *k);
    if (!p) {   /* the peer's FIN: an empty chunk ends the application's stream */
        if (c->remote_fin) { free(k); return ERR_OK; }
        c->remote_fin = true;
        down_push(c, k);
        maybe_release(c);
        (void)conn_maybe_free(c);
        return ERR_OK;
    }
    k->len = pbuf_copy_partial(p, k->bytes, p->tot_len, 0);
    pbuf_free(p);
    c->received += k->len;
    down_push(c, k);
    return ERR_OK;
}
/* ---- NewReno (RFC 6582) around lwIP's Reno (nostrc-o2xea) ----
 * lwIP leaves fast recovery on the first ACK of new data, so a window that
 * lost several segments retransmits the first and then waits out an RTO for
 * each later one (its sender ignores SACK). Here the first new ACK below the
 * recovery point (a partial ACK) retransmits the next hole at once and keeps
 * the connection in fast recovery; only an ACK at or past the point ends it.
 * lwIP calls on_sent after it has processed such an ACK (TF_INFR cleared,
 * cwnd deflated to ssthresh, acknowledged segments freed) and sends what
 * tcp_rexmit queued when its input processing returns. A connection released
 * to lwIP at close keeps it (on_released_sent, ustack_rec). */
/* ---- Reordering, and loss recovery against a SACK peer (nostrc-ywdqs) ----
 * A path that reorders by three segments or more (per-CPU delivery, several
 * transports striping one session) looks to Reno like loss: three duplicate
 * ACKs, a fast retransmit of a segment that was only overtaken, cwnd halved;
 * and NewReno then resends on every partial ACK of the recovery, since the
 * overtaken segment's arrival acknowledges only what came before the
 * segments still on their way. lwIP has a fixed threshold, no D-SACK and no
 * SACK-based recovery; Linux at the other end has RACK, D-SACK undo and an
 * adaptive tp->reordering, but only with SACK. So both ends offer SACK
 * (lwIP's SACK_OUT; the hooks add D-SACK, fipsd_lwip_hooks.h), and a
 * connection whose peer accepted it recovers here instead of in lwIP:
 *  - Loss is declared as RFC 6675 does: an ACK that SACKs new data counts as
 *    a duplicate even when it carries data or moves the window, and a hole
 *    is lost once the connection's threshold of duplicate ACKs, or of
 *    segments SACKed above it, has come. lwIP's own count (a pure ACK, the
 *    window unchanged) is kept from starting a recovery: against a Linux
 *    peer it seldom reaches three (see on_tcp_input). The stack calls lwIP's
 *    tcp_rexmit_fast itself, and in recovery inflates cwnd by what the peer
 *    SACKs, which has left the network.
 *  - Undo (RFC 3708, as Linux's tcp_try_undo_dsack): a fast recovery whose
 *    every retransmission the peer reports as a duplicate (D-SACK) was
 *    needless. cwnd and ssthresh go back to what they were before it, and the
 *    threshold rises past how far the segment was overtaken (the duplicate
 *    ACKs, or segments SACKed above it, before it arrived), up to
 *    DUPTHRESH_MAX. An RTO after three or more duplicate ACKs outside
 *    recovery says the threshold was too high: back to 3 (tcp_enter_loss).
 *  - Below the threshold each byte the peer SACKs lets as much new data go
 *    (extended limited transmit, RFC 4653 TCP-NCR, after RFC 3042), so the
 *    ACK clock runs on and a real loss still brings the threshold's SACKs;
 *    the loan is repaid when the cumulative ACK moves or recovery starts.
 *    When nothing more can go (nothing queued, or the peer's window full) and
 *    the flight is too small for the threshold, the rest of the flight
 *    SACKed declares the hole lost (never fewer than three segments).
 *  - NewReno's partial ACK resends the next segment only when the peer SACKs
 *    data above it. On a path that delivers in order, everything sent before
 *    the retransmission reached the peer before the ACK it caused; an ACK
 *    with nothing SACKed above it came from an overtaken original, and the
 *    segments after it are still on their way. Such a hole is resent when the
 *    threshold comes after all (or the RTO), as a lost one would be.
 * A peer that did not offer SACK keeps lwIP's Reno with NewReno partial ACKs,
 * as before. A connection released to lwIP at close (an orphan, or detached
 * after the peer's FIN) recovers here as before its release (ustack_rec). */
#define DUPTHRESH_MAX 32u   /* half the window (TCP_WND, 64 segments) */
#if LWIP_TCP_SACK_OUT
#define PEER_SACKS(pcb) (((pcb)->flags & TF_SACK) != 0)   /* both ends offered SACK */
#else
#define PEER_SACKS(pcb) false
#endif
/* The duplicate ACKs (segments SACKed above the hole) that declare it lost
 * now: the connection's threshold, unless nothing more can be sent (nothing
 * queued, or the peer's window full) and the flight is too small to bring it,
 * when the rest of the flight SACKed is enough (never below 3). */
static unsigned dupthresh(const ustack_rec *r, const struct tcp_pcb *pcb)
{
    unsigned t = r->dupthresh;
    if (t <= DUPTHRESH || !pcb->mss) return t;
    const struct tcp_seg *u = pcb->unsent;
    if (u && TCP_SEQ_LEQ(lwip_ntohl(u->tcphdr->seqno) + TCP_TCPLEN(u), pcb->lastack + pcb->snd_wnd)) return t;
    u32_t flight = (pcb->snd_nxt - pcb->lastack + pcb->mss - 1u) / pcb->mss;
    if (flight > t) return t;
    return flight > DUPTHRESH + 1u ? flight - 1u : DUPTHRESH;
}
/* Repays what extended limited transmit lent cwnd. */
static void limited_transmit_end(ustack_rec *r, struct tcp_pcb *pcb)
{
    if (!r->lt) return;
    pcb->cwnd = pcb->cwnd > r->lt + pcb->mss ? pcb->cwnd - r->lt : pcb->mss;
    r->lt = 0;
}
static void undo_recovery(ustack_rec *r, struct tcp_pcb *pcb)
{
    r->undo_armed = false;
    if (pcb->cwnd < r->prior_cwnd) pcb->cwnd = r->prior_cwnd;
    if (pcb->ssthresh < r->prior_ssthresh) pcb->ssthresh = r->prior_ssthresh;
    if (pcb->flags & TF_INFR) tcp_clear_flags(pcb, TF_INFR);
    r->recovering = false;
    unsigned degree = (r->degree_known ? r->degree : r->dups) + 1u;
    if (degree > r->dupthresh)
        r->dupthresh = (uint8_t)(degree < DUPTHRESH_MAX ? degree : DUPTHRESH_MAX);
    USTACK_COUNT(stack_now(), reorder_undos);
}
/* Segments sent after the first unacknowledged one and ending at or below
 * `high` (the highest byte the peer SACKed): with one hole, those the peer
 * holds above it; with more, an upper bound (RFC 6675's IsLost counts SACKed
 * segments above a hole). */
static unsigned sacked_above(const struct tcp_pcb *pcb, u32_t high)
{
    unsigned n = 0;
    for (const struct tcp_seg *s = pcb->unacked ? pcb->unacked->next : NULL; s; s = s->next) {
        if (TCP_SEQ_GT(lwip_ntohl(s->tcphdr->seqno) + TCP_TCPLEN(s), high)) break;
        ++n;
    }
    return n;
}
/* ---- Lost retransmissions and tail losses (RACK-TLP, lighter; nostrc-w4ktp) ----
 * RFC 6675 and NewReno cannot see a retransmission that is itself lost, and
 * a loss in the last one or two segments of a flight brings fewer than three
 * duplicate ACKs, or none: either waited for lwIP's RTO (about 1 s, and a
 * go-back-N resend). From RFC 8985, on the state the hooks already keep:
 *  - A round trip estimate in microseconds (lwIP's counts 500 ms ticks):
 *    each ACK that moves times the last segment it covers, from the transmit
 *    hook (up to RTT_RING segments timed at once, so a burst's queueing
 *    counts, as RACK's per-segment times do; the oldest, as those are
 *    acknowledged next). Karn by sequence, as Linux samples: an ACK that
 *    covers resent data, or that jumps over data the peer had already SACKed
 *    (its timing is the hole's repair), gives no sample; one that covers
 *    only data sent once does, whatever was resent elsewhere. SRTT and
 *    RTTVAR as RFC 6298.
 *  - RACK for the hole's retransmission. The recovery resends one hole at a
 *    time, the first unacknowledged segment, so only its latest
 *    retransmission is tracked. It is lost once data first sent after it is
 *    SACKed, sent at least reo_wnd after it: with no reordering seen, reo_wnd
 *    is 0 and the first such SACK decides, as RFC 8985 does in recovery;
 *    once D-SACKs have shown reordering, reo_wnd is a quarter of the least
 *    round trip, and a SACK of data sent within it waits on RACK's
 *    reordering timer. The hole goes again at once (lost_retransmits).
 *  - A tail loss probe after PTO = max(2 SRTT, SRTT + 4 RTTVAR, TLP_MIN_US)
 *    without a send or an ACK that moves anything, at least 1.5 SRTT +
 *    TLP_DELACK_US when one data segment is out (its ACK may be a delayed
 *    one); one probe per silence. It resends
 *    the first unacknowledged segment when that is known to be a hole (it was
 *    retransmitted, the peer SACKed above it, or it is all there is):
 *    through fast retransmit outside recovery, so D-SACK undo covers a needless
 *    one. Otherwise it resends the last segment, as RFC 8985 7.3 does, and its
 *    SACK with the first unacknowledged segment still missing declares that
 *    one lost. A probe never carries new data (lwIP's queue would have to give
 *    up cwnd). Probes wait while a pipe has packets in or is full.
 * Only against a SACK peer (RFC 8985 needs SACK); the RTO stays as the last
 * resort, and an RTO ends all of it. */
/* The PTO's floor. Linux's is 10 ms, for a kernel's timer; here a round trip
 * crosses fibers and threads, and a stalled one holds an ACK far past 2 SRTT:
 * under ctest -j2, Windows Debug made needless probes in lossless tests at
 * 25 ms and macOS TSan at 50 and 100 ms; none at 200 ms (Linux's
 * TCP_RTO_MIN), still well inside lwIP's RTO of 0.5 to 1 s. */
#define TLP_MIN_US 200000u
#define TLP_DELACK_US 300000u      /* WCDelAckT: lwIP delays an ACK up to its 250 ms fast timer, Linux up to 200 ms */
static void rtt_sample(ustack_rec *r, uint64_t now, uint64_t at)
{
    uint64_t d = now - at;
    uint32_t m = d >= UINT32_MAX ? UINT32_MAX - 1u : (uint32_t)d;
    if (!m) m = 1;
    if (!r->srtt_us) { r->srtt_us = m; r->rttvar_us = m / 2u; }
    else {
        uint32_t dev = r->srtt_us > m ? r->srtt_us - m : m - r->srtt_us;
        r->rttvar_us = (uint32_t)(((uint64_t)r->rttvar_us * 3u + dev) / 4u);
        r->srtt_us = (uint32_t)(((uint64_t)r->srtt_us * 7u + m) / 8u);
    }
    if (!r->min_rtt_us || m < r->min_rtt_us) r->min_rtt_us = m;
}
/* A segment sent for the first time: timed until an ACK covers it. The ring
 * keeps the oldest such segments, the next to be acknowledged; one sent
 * while it is full goes untimed (nostrc-99vl0: dropping the oldest instead,
 * as before, left no sample at all once more than RTT_RING segments were
 * out and their ACKs came late: each ACK let new segments in, which pushed
 * out the ones the next ACKs covered). One sent again as new, when a full
 * pipe refused it, takes the later time. */
static void rtt_sent(ustack_rec *r, uint32_t start, uint32_t end, uint64_t now)
{
    if (r->sent_n) {
        unsigned last = (r->sent_first + r->sent_n - 1u) % RTT_RING;
        if (TCP_SEQ_LT(start, r->sent[last].end)) {
            for (unsigned k = 0; k < r->sent_n; ++k) {
                unsigned i = (r->sent_first + k) % RTT_RING;
                if (TCP_SEQ_LT(r->sent[i].start, end) && TCP_SEQ_GT(r->sent[i].end, start)) r->sent[i].at = now;
            }
            return;
        }
    }
    if (r->sent_n == RTT_RING) return;
    unsigned i = (r->sent_first + r->sent_n) % RTT_RING;
    r->sent[i].start = start; r->sent[i].end = end; r->sent[i].at = now;
    ++r->sent_n;
}
/* [start, end) sent again: an ACK that covers it may answer either copy
 * (Karn), so such an ACK gives no sample, and only such an ACK
 * (nostrc-99vl0). Clearing every send time here, as before, locked the
 * estimator out once the path's delay outgrew the PTO: each needless probe
 * voided the samples of the late ACKs that would have raised it, so SRTT
 * stayed where it was and the next silence drew the next probe (under CPU
 * starvation 27 to 42 probes in one FipsdUstackTest scenario, SRTT 65 ms
 * against ACKs 0.2 to 0.8 s late). The span is the hull of what was resent:
 * the ring does not time every segment, and a resend between two timed ones
 * must still void the ACK that covers it. */
static void rtt_resent(ustack_rec *r, uint32_t start, uint32_t end)
{
    if (!r->resent_on) { r->resent_on = true; r->resent_lo = start; r->resent_hi = end; return; }
    if (TCP_SEQ_LT(start, r->resent_lo)) r->resent_lo = start;
    if (TCP_SEQ_GT(end, r->resent_hi)) r->resent_hi = end;
}
/* An ACK moving the cumulative point from `lastack` to `ackno`: one sample,
 * from the last timed segment it covers (its queueing behind the ones before
 * it included, as RACK's per-segment times do), unless what it covers was
 * resent, or `repaired`: the peer held data above the old cumulative point,
 * so the ACK's timing is the hole's. */
static void rtt_acked(ustack_rec *r, uint32_t lastack, uint32_t ackno, uint64_t now, bool repaired)
{
    bool resent = r->resent_on && TCP_SEQ_LT(r->resent_lo, ackno) && TCP_SEQ_GT(r->resent_hi, lastack);
    if (r->resent_on && TCP_SEQ_GEQ(ackno, r->resent_hi)) r->resent_on = false;
    uint64_t at = 0;
    while (r->sent_n && TCP_SEQ_LEQ(r->sent[r->sent_first].end, ackno)) {
        at = r->sent[r->sent_first].at;
        r->sent_first = (uint8_t)((r->sent_first + 1u) % RTT_RING); --r->sent_n;
    }
    if (at && !resent && !repaired) rtt_sample(r, now, at);
}
static uint32_t reo_wnd(const ustack_rec *r)
{
    if (!r->reo_seen) return 0;
    uint32_t w = r->min_rtt_us / 4u;
    return w < r->srtt_us ? w : r->srtt_us;
}
static uint64_t pto_us(const ustack_rec *r, const struct tcp_pcb *pcb)
{
    uint64_t t = 2u * (uint64_t)r->srtt_us, v = (uint64_t)r->srtt_us + 4u * (uint64_t)r->rttvar_us;
    if (t < v) t = v;
    if (t < TLP_MIN_US) t = TLP_MIN_US;
    const struct tcp_seg *u = pcb->unacked;
    uint64_t one = (uint64_t)r->srtt_us * 3u / 2u + TLP_DELACK_US;
    if (u && !u->next && u->len && !(TCPH_FLAGS(u->tcphdr) & TCP_FIN) && t < one) t = one;
    return t;
}
/* Fast retransmit of the first unacknowledged segment: a recovery D-SACKs may undo. */
static void fast_retransmit(ustack_rec *r, struct tcp_pcb *pcb)
{
    limited_transmit_end(r, pcb);
    r->undo_armed = true; r->degree_known = false; r->undo_retrans = r->undo_sent = 0;
    r->undo_low = r->undo_high = pcb->lastack;
    r->prior_cwnd = pcb->cwnd; r->prior_ssthresh = pcb->ssthresh;
    tcp_rexmit_fast(pcb);
}
/* RACK for the hole's retransmission on a SACK reaching `high`: lost now
 * (true), or RACK's reordering timer armed for it. */
static bool rtx_lost(ustack_rec *r, const struct tcp_pcb *pcb, u32_t high, uint64_t now)
{
    if (!r->rtx_on || r->rtx_seq != pcb->lastack || !TCP_SEQ_GT(high, r->rtx_nxt)) return false;
    if (r->mark_on && TCP_SEQ_GT(high, r->mark)) return true;
    if (!r->reo_at) r->reo_at = r->rtx_at + r->srtt_us + reo_wnd(r) > now ? r->rtx_at + r->srtt_us + reo_wnd(r) : now;
    return false;
}
/* The hole at lastack again, in recovery: found lost (RACK; in input
 * processing lwIP sends it as the input returns), or probed. */
static void resend_hole(ustack_rec *r, struct tcp_pcb *pcb, bool send, bool lost)
{
    r->rtx_on = false; r->reo_at = 0;
    if (tcp_rexmit(pcb) != ERR_OK) return;
    tcp_set_flags(pcb, TF_INFR);
    if (lost) USTACK_COUNT(stack_now(), lost_retransmits);
    if (send) (void)tcp_output(pcb);
}
/* The tail loss probe's other kind: the last unacknowledged segment again,
 * moved in front of unsent for tcp_output (which keeps unacked in sequence
 * order), with cwnd and Nagle out of its way for this one segment. False,
 * and the queue as it was, when the peer's window cannot take it. */
static bool rexmit_last(struct tcp_pcb *pcb)
{
    struct tcp_seg **at = &pcb->unacked;
    while ((*at)->next) at = &(*at)->next;
    struct tcp_seg *s = *at;
    if (lwip_ntohl(s->tcphdr->seqno) + s->len - pcb->lastack > pcb->snd_wnd) return false;
    *at = NULL;
    s->next = pcb->unsent;
    pcb->unsent = s;
#if TCP_OVERSIZE
    if (!s->next) pcb->unsent_oversize = 0;
#endif
    tcpwnd_size_t cwnd = pcb->cwnd;
    u32_t flight = pcb->snd_nxt - pcb->lastack;
    if (pcb->cwnd < flight) pcb->cwnd = (tcpwnd_size_t)flight;
    bool nagle = !tcp_nagle_disabled(pcb);
    tcp_nagle_disable(pcb);
    pcb->rttest = 0;   /* Karn, for lwIP's own estimator */
    (void)tcp_output(pcb);
    pcb->cwnd = cwnd;
    if (nagle) tcp_nagle_enable(pcb);
    if (pcb->unsent != s) return true;
    pcb->unsent = s->next;   /* not sent: back to the tail of unacked */
    s->next = NULL;
    for (at = &pcb->unacked; *at; at = &(*at)->next) {}
    *at = s;
    return false;
}
static void tail_loss_probe(ustack_rec *r, struct tcp_pcb *pcb)
{
    r->pto_from = 0;
    bool hole = r->rtx_on || !pcb->unacked->next ||
                (TCP_SEQ_GT(r->sack_seen, pcb->lastack) && TCP_SEQ_LEQ(r->sack_seen, pcb->snd_nxt));
    if (hole) {
        if ((pcb->flags & TF_INFR) || r->recovering) resend_hole(r, pcb, true, false);
        else { fast_retransmit(r, pcb); (void)tcp_output(pcb); }
    } else {
        r->probe_end = pcb->snd_nxt;
        r->probe_on = rexmit_last(pcb);
        if (!r->probe_on) return;
    }
    r->pto_from = 0;   /* the probe's own send armed it: one probe per silence */
    USTACK_COUNT(stack_now(), tlps);
}
/* After lwIP's timers: probes and RACK timers that are due; the earliest
 * still to come (0: none). Nothing goes while a pipe has packets waiting to
 * come in (an ACK may be among them) or toward the mesh. */
static uint64_t loss_timers(fipsd_ustack *st)
{
    bool busy = false;
    for (size_t i = 0; i < st->npipes; ++i) {
        const ustack_if *u = &st->pipes[i];
        if (u->up && (u->blocked || u->rexmit_head || go_channel_has_data(fipsd_ipv6_pipe_inbound(u->pipe)))) busy = true;
    }
    uint64_t now = fipsd_lwip_now_us(), next = 0;
    for (struct tcp_pcb *p = tcp_active_pcbs, *nx; p; p = nx) {
        nx = p->next;
        ustack_rec *r = rec_of(p);
        if (!r || !PEER_SACKS(p)) continue;
        if (!p->unacked || (p->flags & TF_RTO)) { r->pto_from = 0; r->reo_at = 0; continue; }
        uint64_t due = r->reo_at;
        if (due && now >= due && !busy) {
            r->reo_at = 0;
            if (r->rtx_on && r->rtx_seq == p->lastack) resend_hole(r, p, true, true);
            continue;
        }
        if (r->pto_from && r->srtt_us) {
            uint64_t pto = r->pto_from + pto_us(r, p);
            if (now >= pto && !busy) { tail_loss_probe(r, p); continue; }
            if (!due || pto < due) due = pto;
        }
        if (due && !busy && (!next || due < next)) next = due;
    }
    return next;
}
/* Before lwIP processes each segment of a connection, released or not (the
 * input hook). */
static void on_tcp_input(struct tcp_pcb *pcb, const fipsd_lwip_tcp_seg *seg)
{
    ustack_rec *r = rec_of(pcb);
    if (!r) return;
    /* A connection that entered fast recovery on an earlier duplicate ACK
     * records its recovery point. */
    if (!r->recovering && (pcb->flags & TF_INFR) && !(pcb->flags & TF_RTO)) { r->recovering = true; r->recover = pcb->snd_nxt; }
    if (!(seg->flags & TCP_ACK) || !PEER_SACKS(pcb)) return;   /* without SACK: lwIP's Reno */
    uint64_t now = fipsd_lwip_now_us();
    if (seg->dsack) r->reo_seen = true;
    if (TCP_SEQ_GT(seg->ackno, pcb->lastack) && TCP_SEQ_LEQ(seg->ackno, pcb->snd_nxt))
        rtt_acked(r, pcb->lastack, seg->ackno, now, TCP_SEQ_GT(r->sack_seen, pcb->lastack) && TCP_SEQ_LEQ(r->sack_seen, pcb->snd_nxt));
    r->sack_above = seg->sack;
    if (!TCP_SEQ_BETWEEN(r->sack_seen, pcb->lastack, pcb->snd_nxt)) r->sack_seen = pcb->lastack;
    if (seg->dsack && r->undo_armed && r->undo_sent &&
        TCP_SEQ_LEQ(r->undo_low, seg->dsack_left) && TCP_SEQ_LEQ(seg->dsack_right, r->undo_high) &&
        (!r->undo_retrans || !--r->undo_retrans))
        undo_recovery(r, pcb);
    if (seg->dupack) pcb->dupacks = 0;   /* lwIP's own count never starts a recovery here */
    if (TCP_SEQ_BETWEEN(seg->ackno, pcb->lastack + 1, pcb->snd_nxt)) {
        if (r->undo_armed && !r->degree_known && TCP_SEQ_GT(seg->ackno, r->undo_low)) {
            unsigned above = sacked_above(pcb, r->sack_seen);
            r->degree = (uint8_t)LWIP_MIN(LWIP_MAX(above, (unsigned)r->dups), UINT8_MAX);
            r->degree_known = true;
        }
        r->dups = 0;
        r->pto_from = now;
        if (r->rtx_on && TCP_SEQ_GT(seg->ackno, r->rtx_seq)) { r->rtx_on = false; r->reo_at = 0; }
        if (r->probe_on && TCP_SEQ_GEQ(seg->ackno, r->probe_end)) r->probe_on = false;
        if (TCP_SEQ_LT(r->sack_seen, seg->ackno)) r->sack_seen = seg->ackno;   /* blocks above the ACK stay SACKed */
        if (!(pcb->flags & TF_INFR)) limited_transmit_end(r, pcb);
        return;
    }
    if (seg->ackno != pcb->lastack || !pcb->unacked) return;
    /* RFC 6675's duplicate ACK: one that SACKs new data, even carrying data
     * or a window update. A Linux peer sends three pure duplicate ACKs for a
     * hole and then compresses them, or carries the SACK on its own data,
     * and its window moves meanwhile: lwIP's count (a pure ACK, the window
     * unchanged) never reached three, and every loss waited for the RTO (why
     * SACK_OUT made transfers several times slower in nostrc-ncqu2). */
    u32_t from = TCP_SEQ_GT(r->sack_seen, pcb->lastack) ? r->sack_seen : pcb->lastack;
    u32_t newly = seg->sack && TCP_SEQ_GT(seg->sack_high, from) ? seg->sack_high - from : 0;
    if (!newly && !seg->dupack) return;
    if (newly) {
        r->sack_seen = seg->sack_high;
        r->pto_from = now;
        /* The probe of the last segment arrived and the first unacknowledged
         * one still has not: lost (RFC 8985 7.4, RACK on the probe's ACK). */
        if (r->probe_on && TCP_SEQ_GEQ(seg->sack_high, r->probe_end)) {
            r->probe_on = false;
            if (!(pcb->flags & TF_INFR) && !r->recovering) { fast_retransmit(r, pcb); return; }
        }
        if (rtx_lost(r, pcb, seg->sack_high, now)) { resend_hole(r, pcb, false, true); return; }
    }
    if (r->dups < UINT8_MAX) ++r->dups;
    if (pcb->flags & TF_INFR) {   /* in recovery: what the peer SACKed left the network */
        if (newly) TCP_WND_INC(pcb->cwnd, newly);
        return;
    }
    unsigned t = dupthresh(r, pcb);
    if (r->dups < t && sacked_above(pcb, r->sack_seen) < t) {
        if (newly && !r->recovering) { TCP_WND_INC(pcb->cwnd, newly); r->lt += newly; }
        return;
    }
    limited_transmit_end(r, pcb);
    if (r->recovering) {   /* a partial ACK held its resend (newreno_ack): the hole is lost after all */
        if (tcp_rexmit(pcb) == ERR_OK) { tcp_set_flags(pcb, TF_INFR); USTACK_COUNT(stack_now(), partial_acks); }
        return;
    }
    fast_retransmit(r, pcb);
}
/* lwIP's timers run (stack_fiber): a retransmission from the first
 * unacknowledged byte with TF_RTO set then is a retransmission timeout
 * firing (tcp_slowtmr); later ones of the same timeout, and fast
 * retransmissions, go from input processing. */
static bool in_timers;
/* ---- The SYN's retransmission timeout (nostrc-zfm86) ----
 * lwIP resends a SYN at its initial RTO (LWIP_TCP_RTO_TIME, 1 s) without
 * backing off and gives up after TCP_SYNMAXRTX (6) resends: a connect failed
 * ETIMEDOUT after about 6.75 s. A kernel backs the SYN off as RFC 6298 5.5
 * says (Linux: 1, 2, 4 ... s, 6 resends, about 127 s), so a path that takes
 * a few seconds to come up (a mesh link or session handshake losing a
 * message under loss and waiting out its own resend) delays a kernel's
 * connect and failed ours. The stack doubles the SYN's RTO after each
 * resend, as lwIP does for every other segment: the same 6 resends, at 1, 3,
 * 7, 15, 31 and 63 s, giving up at about 63.5 s. A connect's own timeout
 * bounds it sooner. On the SYN-ACK, the RTO is lwIP's estimate again: a
 * resent SYN gives no round trip sample (Karn), and the backed-off value
 * would have stayed the data's RTO until one. */
#define SYN_BACKOFF_MAX 6u                  /* 64 s */
static void syn_backoff(void)
{
    for (struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next) {
        if (p->state != SYN_SENT || !p->nrtx) continue;
        unsigned shift = p->nrtx < SYN_BACKOFF_MAX ? p->nrtx : SYN_BACKOFF_MAX;
        s16_t rto = (s16_t)((LWIP_TCP_RTO_TIME / TCP_SLOW_INTERVAL) << shift);
        if (p->rto < rto) p->rto = rto;
    }
}
static void syn_backoff_end(struct tcp_pcb *pcb)
{
    s16_t est = (s16_t)((pcb->sa >> 3) + pcb->sv);
    if (pcb->rto > est) pcb->rto = est;
}
/* Each data or FIN segment lwIP sends (the transmit hook). */
static void on_tcp_xmit(const struct tcp_pcb *pcb, uint32_t seqno, uint32_t len, bool rexmit)
{
    if (rexmit && in_timers && (pcb->flags & TF_RTO) && TCP_SEQ_LEQ(seqno, pcb->lastack)) USTACK_COUNT(stack_now(), rtos);
    ustack_rec *r = rec_of(pcb);
    if (!r) return;
    uint64_t now = fipsd_lwip_now_us();
    if (pcb->flags & TF_RTO) {   /* no undo of an RTO (no F-RTO); lwIP's cwnd is one segment now */
        r->undo_armed = false;
        r->lt = 0;
        if (r->dups >= DUPTHRESH && r->dupthresh > DUPTHRESH && !r->recovering) r->dupthresh = DUPTHRESH;
        r->sent_n = 0; r->resent_on = r->rtx_on = r->probe_on = false; r->reo_at = r->pto_from = 0;
        return;
    }
    r->pto_from = now;
    if (!rexmit) {
        rtt_sent(r, seqno, seqno + len, now);
        if (r->rtx_on && !r->mark_on && now - r->rtx_at >= reo_wnd(r)) { r->mark_on = true; r->mark = seqno; }
        return;
    }
    rtt_resent(r, seqno, seqno + len);
    if (seqno == pcb->lastack) {
        r->rtx_on = true; r->rtx_seq = seqno; r->rtx_nxt = pcb->snd_nxt; r->rtx_at = now;
        r->mark_on = false; r->reo_at = 0;
    }
    if (!r->undo_armed) return;
    if (r->undo_sent < UINT16_MAX) { ++r->undo_sent; ++r->undo_retrans; }
    if (TCP_SEQ_LT(seqno, r->undo_low)) r->undo_low = seqno;
    if (TCP_SEQ_GT(seqno + len, r->undo_high)) r->undo_high = seqno + len;
}
static void newreno_ack(ustack_rec *r, struct tcp_pcb *pcb)
{
    if (!r || !r->recovering) return;
    /* An RTO took over, the ACK covers the recovery point, or nothing is
     * outstanding: recovery is over (lwIP has already deflated cwnd). */
    if ((pcb->flags & (TF_INFR | TF_RTO)) || !pcb->unacked || !TCP_SEQ_LT(pcb->lastack, r->recover)) {
        r->recovering = false; return;
    }
    if (PEER_SACKS(pcb) && !r->sack_above) { USTACK_COUNT(stack_now(), partial_held); return; }   /* overtaken, not lost */
    if (tcp_rexmit(pcb) != ERR_OK) { r->recovering = false; return; }
    tcp_set_flags(pcb, TF_INFR);
    USTACK_COUNT(stack_now(), partial_acks);
}
static err_t on_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
    (void)len;
    ustack_conn *c = arg;
    if (c) { newreno_ack(rec_of(pcb), pcb); flush(c); (void)conn_maybe_free(c); }
    return ERR_OK;
}
/* The same for a PCB released to lwIP (maybe_release): its arg is the stack
 * (an orphan) or NULL. lwIP calls neither on the ACK that frees the PCB. */
static err_t on_released_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
    (void)arg; (void)len;
    newreno_ack(rec_of(pcb), pcb);
    return ERR_OK;
}
static int errno_of(err_t err, bool connecting)
{
    switch (err) {
    case ERR_RST: return connecting ? ECONNREFUSED : ECONNRESET;
    case ERR_ABRT: return ETIMEDOUT;   /* lwIP gave up retransmitting */
    case ERR_CLSD: return ENOTCONN;
    default: return EIO;
    }
}
/* lwIP has freed the PCB. */
static void on_err(void *arg, err_t err)
{
    ustack_conn *c = arg;
    if (!c) return;
    c->pcb = NULL;
    if (c->connecting) {
        ustack_req *r = c->connecting;
        c->connecting = NULL;
        USTACK_COUNT(c->st, connect_failed);
        ustack_req_reply(r, errno_of(err, true), GOF_INVALID_SOCKET);
    } else if (err == ERR_RST) {
        USTACK_COUNT(c->st, resets);
    }
    conn_fail(c, false);
    (void)conn_maybe_free(c);
}
/* Spawns both pumps; false (the connection failed, a spawned pump exits on
 * its own) when one cannot be. */
static bool conn_pumps(ustack_conn *c)
{
    for (int i = 0; i < 2; ++i) {
        c->spawned[i] = ustack_pump_spawn(c, i) == 0;
        if (!c->spawned[i]) return false;
    }
    return true;
}
static err_t on_connected(void *arg, struct tcp_pcb *pcb, err_t err)
{
    (void)err;   /* lwIP calls this with ERR_OK only */
    syn_backoff_end(pcb);
    ustack_conn *c = arg;
    fipsd_ustack *st = c->st;
    ustack_req *r = c->connecting;
    c->connecting = NULL;
    int error = atomic_load(&r->abandoned) ? ECANCELED : conn_pumps(c) ? 0 : ENOMEM;
    if (error) {
        USTACK_COUNT(st, connect_failed);
        ustack_req_reply(r, error, GOF_INVALID_SOCKET);
        conn_fail(c, true);
        (void)conn_maybe_free(c);
        return ERR_ABRT;
    }
    gof_socket_t fd = c->app_fd;
    c->app_fd = GOF_INVALID_SOCKET;   /* the requester's now */
    USTACK_COUNT(st, connected);
    ustack_req_reply(r, 0, fd);
    return ERR_OK;
}
static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    fipsd_ustack_listener *l = arg;
    if (!l || err != ERR_OK || !pcb) return ERR_VAL;
    fipsd_ustack *st = l->st;
    ustack_conn *c = conn_new(st, pcb);
    if (!c) { tcp_abort(pcb); USTACK_COUNT(st, aborts); return ERR_ABRT; }
    get_ip(&c->remote, &pcb->remote_ip);
    ustack_accepted *a = malloc(sizeof *a);
    if (a) { a->fd = c->app_fd; a->remote = c->remote; }
    if (!a || go_channel_try_send(l->accepted, a) != 0) {
        free(a);
        USTACK_COUNT(st, accept_dropped);
        conn_fail(c, true);
        (void)conn_maybe_free(c);
        return ERR_ABRT;
    }
    c->app_fd = GOF_INVALID_SOCKET;   /* queued for the application */
    USTACK_COUNT(st, accepted);
    if (!conn_pumps(c)) { conn_fail(c, true); return ERR_ABRT; }   /* the application reads end of stream */
    return ERR_OK;
}

/* ---- requests ---- */
static void do_connect(fipsd_ustack *st, ustack_req *r)
{
    USTACK_COUNT(st, connects);
    int error = 0;
    ustack_if *u = find_if(st, r, &error);
    struct tcp_pcb *pcb = u ? tcp_new_ip_type(IPADDR_TYPE_V6) : NULL;
    if (u && !pcb) error = ENOMEM;
    ip_addr_t local, remote;
    if (pcb) {
        set_ip(&local, u->addr); set_ip(&remote, r->remote.bytes);
        if (tcp_bind(pcb, &local, 0) != ERR_OK) { (void)tcp_close(pcb); pcb = NULL; error = EADDRNOTAVAIL; }
    }
    ustack_conn *c = pcb ? conn_new(st, pcb) : NULL;
    if (pcb && !c) { (void)tcp_close(pcb); error = ENOMEM; }
    if (c) {
        c->remote = r->remote;
        c->connecting = r;
        err_t e = tcp_connect(pcb, &remote, r->port, on_connected);
        if (e == ERR_OK) return;
        c->connecting = NULL;
        detach(pcb); c->pcb = NULL;
        (void)tcp_close(pcb);
        (void)conn_maybe_free(c);
        error = e == ERR_RTE ? EHOSTUNREACH : e == ERR_MEM ? ENOMEM : EINVAL;
    }
    USTACK_COUNT(st, connect_failed);
    ustack_req_reply(r, error, GOF_INVALID_SOCKET);
}
static void do_listen(fipsd_ustack *st, ustack_req *r)
{
    int error = 0;
    ip_addr_t local;
    static const uint8_t any[16];
    ustack_if *u = r->has_local ? find_if(st, r, &error) : NULL;
    if (r->has_local && !u) { ustack_req_reply(r, error, GOF_INVALID_SOCKET); return; }
    set_ip(&local, u ? u->addr : any);
    /* SO_REUSEADDR permits replacement alongside accepted and TIME_WAIT PCBs.
     * lwIP only checks exact listener addresses with reuse enabled, so retain
     * exclusivity for overlapping wildcard and specific listeners here. */
    if (r->port) {
        for (fipsd_ustack_listener *l = st->listeners; l; l = l->next) {
            if (l->pcb && l->port == r->port &&
                (ip_addr_isany(&local) || ip_addr_isany(&l->pcb->local_ip) ||
                 ip_addr_eq(&local, &l->pcb->local_ip))) {
                ustack_req_reply(r, EADDRINUSE, GOF_INVALID_SOCKET);
                return;
            }
        }
    }
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V6);
    if (!pcb) { ustack_req_reply(r, ENOMEM, GOF_INVALID_SOCKET); return; }
    ip_set_option(pcb, SOF_REUSEADDR);
    if (tcp_bind(pcb, &local, r->port) != ERR_OK) { (void)tcp_close(pcb); ustack_req_reply(r, EADDRINUSE, GOF_INVALID_SOCKET); return; }
    struct tcp_pcb *lpcb = tcp_listen(pcb);
    fipsd_ustack_listener *l = lpcb ? calloc(1, sizeof *l) : NULL;
    if (l && !(l->accepted = go_channel_create(USTACK_ACCEPT_DEPTH))) { free(l); l = NULL; }
    if (!l) { (void)tcp_close(lpcb ? lpcb : pcb); ustack_req_reply(r, ENOMEM, GOF_INVALID_SOCKET); return; }
    l->st = st; l->pcb = lpcb; l->port = lpcb->local_port;
    l->next = st->listeners;
    if (st->listeners) st->listeners->prev = l;
    st->listeners = l;
    tcp_arg(lpcb, l); tcp_accept(lpcb, on_accept);
    r->listener = l;
    ustack_req_reply(r, 0, GOF_INVALID_SOCKET);
}
static void listener_free(fipsd_ustack *st, fipsd_ustack_listener *l)
{
    if (l->prev) l->prev->next = l->next; else if (st->listeners == l) st->listeners = l->next;
    if (l->next) l->next->prev = l->prev;
    void *v;
    while (go_channel_try_receive(l->accepted, &v) == 0) { ustack_accepted *a = v; ustack_stream_close(a->fd); free(a); }
    go_channel_unref(l->accepted);
    free(l);
}
static void listener_close_pcb(fipsd_ustack_listener *l)
{
    if (!l->pcb) return;
    tcp_arg(l->pcb, NULL); tcp_accept(l->pcb, NULL);
    (void)tcp_close(l->pcb);
    l->pcb = NULL;
    go_channel_close(l->accepted);
}
static void do_unlisten(fipsd_ustack *st, ustack_req *r)
{
    listener_close_pcb(r->listener);
    listener_free(st, r->listener);
    ustack_req_reply(r, 0, GOF_INVALID_SOCKET);
}

static void handle(fipsd_ustack *st, ustack_msg *m)
{
    ustack_conn *c = m->conn;
    switch (m->kind) {
    case USTACK_MSG_CONNECT: do_connect(st, m->req); break;
    case USTACK_MSG_LISTEN: do_listen(st, m->req); break;
    case USTACK_MSG_UNLISTEN: do_unlisten(st, m->req); break;
    case USTACK_MSG_QUIESCE:   /* a newer request replaces one whose requester gave up */
        if (st->quiesce) ustack_req_reply(st->quiesce, ETIMEDOUT, GOF_INVALID_SOCKET);
        st->quiesce = m->req;
        break;
    case USTACK_MSG_DATA:
        atomic_fetch_sub_explicit(&c->up_pending, m->len, memory_order_relaxed);
        if (!c->pcb || c->failed || c->shut_req) break;
        m->next = NULL; m->off = 0;
        if (c->tail) c->tail->next = m; else c->head = m;
        c->tail = m;
        flush(c);
        (void)conn_maybe_free(c);
        return;
    case USTACK_MSG_SHUT:
        c->shut_req = true;
        c->app_gone = c->probe && !c->remote_fin && ustack_stream_app_gone(c->fd);
        flush(c);
        free(m);
        (void)conn_maybe_free(c);
        return;
    case USTACK_MSG_CONSUMED:
        c->consumed += m->len;
        if (c->pcb) tcp_recved(c->pcb, (u16_t)m->len);
        down_flush(c);
        maybe_release(c);
        break;
    case USTACK_MSG_PUMP_DONE:
        c->exited[m->pump] = true;
        if (m->failed) conn_fail(c, true);   /* e.g. the application closed while the peer still sends */
        free(m);
        (void)conn_maybe_free(c);
        return;
    }
    free(m);
}

/* ---- quiesce ---- */
/* Whether c still carries data: bytes queued here (head), on their way from
 * the application (on a loopback TCP pair still in or leaving its end's send
 * buffer; on fd; taken by pump up and not yet handled here: up_pending), the
 * application's end of stream on its way (its FIN, or on fd before pump up
 * posted USTACK_MSG_SHUT), or bytes acknowledged and not yet in the
 * application's fd.
 *
 * What is on its way is sampled upstream first, the reverse of the order in
 * which each step hands it on, and every step takes a byte only after the
 * next one holds it. The application end's send buffer keeps a byte or the
 * FIN until the stack end acknowledges it, after it is in fd
 * (ustack_stream_app_unacked). Pump up counts a chunk in up_pending (release)
 * and only then takes it off fd (nostrc-ip5iq): if fd no longer shows the
 * chunk, the recv that took it has run, and the socket's own lock orders that
 * recv before this sample (both are syscalls on the one socket buffer), so
 * the count made before that recv happens before the load below, which sees
 * it (only this fiber subtracts it, as it queues the chunk on head). Read
 * downstream first, a chunk could fall between two samples and a graceful
 * stop would drop it.
 *
 * The application's end of stream has no count (nostrc-7axc8): pump up posts
 * USTACK_MSG_SHUT only after its peek returns 0, and only once the scheduler
 * wakes it. So the fd sample shows it (ustack_stream_pending), as it shows
 * bytes, until this fiber handles the message and sets shut_req, after which
 * the FIN it queued in lwIP holds the quiesce (quiesced). A check that ran in
 * that gap found the connection idle, and the stop reset a stream whose
 * application had just half-closed: its peer got a RST, not the FIN. */
static bool conn_busy(const ustack_conn *c)
{
    if (c->head) return true;
    bool reading = c->spawned[0] && !c->exited[0] && !c->shut_req;
    bool sent = false;
    if (c->app_end != GOF_INVALID_SOCKET) {
        /* The saved handle is not ownership: it can disappear while a dup
         * keeps the endpoint open. If the tuple no longer matches, only the
         * stack-side samples are usable; a missing handle is not pending I/O. */
        if (reading) sent = ustack_stream_app_unacked(c->app_end, c->pair_ports) > 0;
        ustack_seam(USTACK_SEAM_QUIESCE_APP_SAMPLED, c, false);
    }
    ustack_fd_state fd = reading ? ustack_stream_pending(c->fd) : USTACK_FD_EMPTY;
    ustack_seam(USTACK_SEAM_QUIESCE_SAMPLED, c, false);
    if (sent || fd != USTACK_FD_EMPTY || atomic_load_explicit(&c->up_pending, memory_order_acquire)) return true;
    return !c->exited[1] && c->received != c->consumed;   /* acknowledged, not yet in fd */
}
static bool quiesced(const fipsd_ustack *st)
{
    for (const ustack_conn *c = st->conns; c; c = c->next) {
        if (c->failed || c->connecting) continue;
        bool busy = conn_busy(c);
        ustack_seam(USTACK_SEAM_QUIESCE_VERDICT, c, busy);
        if (busy) return false;
    }
    /* Data, not states: a PCB stays in ESTABLISHED or CLOSE_WAIT with its FIN
     * held when lwIP could not queue it (shutdown_tx). */
    for (const struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next) {
        if (p->state == SYN_SENT || p->state == SYN_RCVD) continue;
        const ustack_rec *r = rec_of(p);
        if (p->unsent || p->unacked || (p->flags & TF_CLOSEPEND) || (r && r->fin_held) ||
            p->state == FIN_WAIT_1 || p->state == CLOSING || p->state == LAST_ACK) return false;
    }
    for (const struct tcp_pcb *p = tcp_tw_pcbs; p; p = p->next)
        if ((u32_t)(tcp_ticks - p->tmr) * TCP_SLOW_INTERVAL < FIPSD_USTACK_LINGER_MS) return false;
    return true;
}

/* An application that shut down its writing side and closed its descriptor
 * later, while the peer stays silent, leaves no event behind: the pair is
 * checked again on each lwIP slow timer tick, which runs anyway while the
 * PCB is open (it adds no wakeup), and only for connections waiting for the
 * peer's FIN on a pair that shows the close. */
static void check_orphans(fipsd_ustack *st)
{
    if (tcp_ticks == st->ticks) return;
    st->ticks = tcp_ticks;
    for (ustack_conn *c = st->conns; c; c = c->next) {
        if (!c->pcb || !c->probe || !c->shut_done || c->remote_fin || c->app_gone || c->failed) continue;
        if ((c->app_gone = ustack_stream_app_gone(c->fd))) maybe_release(c);   /* c stays until pump down exits */
    }
}

/* ---- pipes ---- */
static void count_unsent(ustack_if *u, int error)
{
    if (error == EPIPE) USTACK_COUNT(u->st, out_closed);   /* no shim: dropped, as a down link drops */
    else USTACK_COUNT(u->st, out_errors);
}
/* Held retransmissions into the pipe, oldest first; false when it is full
 * again (the pipe is marked blocked for its wake). */
static bool flush_rexmits(ustack_if *u)
{
    while (u->rexmit_head) {
        ustack_rexmit *r = u->rexmit_head;
        if (fipsd_ipv6_pipe_send(u->pipe, r->bytes, r->len) == 0) USTACK_COUNT(u->st, frames_out);
        else {
            int error = fipsd_io_errno();
            if (error == EAGAIN) { u->blocked = true; return false; }
            count_unsent(u, error);
        }
        u->rexmit_head = r->next;
        if (!u->rexmit_head) u->rexmit_tail = NULL;
        --u->rexmits;
        free(r);
    }
    return true;
}
/* ustack_test_hold_out: one more packet went into u's pipe (all: or the
 * oldest held packet waited USTACK_HOLD_MAX_MS); those due go now. */
static void release_held(ustack_if *u, bool all)
{
    for (ustack_held **at = &u->held; *at;) {
        ustack_held *h = *at;
        if (!all && --h->after) { at = &h->next; continue; }
        *at = h->next;
        if (fipsd_ipv6_pipe_send(u->pipe, h->bytes, h->len) != 0) USTACK_COUNT(u->st, out_errors);
        free(h);
    }
}
static void expire_held(ustack_if *u)
{
    if (!u->held || sys_now() - u->held->since < USTACK_HOLD_MAX_MS) return;
    atomic_fetch_add(&g_hold_expired, 1);
    release_held(u, true);
}
static void free_rexmits(ustack_if *u)
{
    for (ustack_rexmit *r = u->rexmit_head, *next; r; r = next) { next = r->next; free(r); }
    u->rexmit_head = u->rexmit_tail = NULL; u->rexmits = 0;
}
/* A full pipe is back-pressure, not loss (nostrc-rm89s): the shim parks on
 * the node rather than dropping (nostrc-c65a5), so the pipe fills only while
 * the node is behind. ERR_MEM leaves the segment on lwIP's unsent queue
 * (tcp_output stops at it, a pure ACK keeps TF_ACK_NOW) and the stack fiber
 * waits on the pipe's writable wake to send again (resume_output), instead of
 * dropping it for an RTO to resend.
 * Not a retransmission, though: a segment tcp_rexmit moved back to unsent
 * should not linger there. While it is the unsent tail nothing can be written
 * (unsent_tail_behind), and an RTO puts it behind its own successors until
 * restore_rto_order repairs that. So lwIP sees every retransmission sent: a
 * refused one waits here (at most USTACK_REXMIT_HELD per pipe; past that it
 * is lost, as before back-pressure, for the RTO to repair) and goes first on
 * the wake. */
static err_t if_output(struct netif *n, struct pbuf *p, const ip6_addr_t *dst)
{
    (void)dst;
    ustack_if *u = n->state;
    bool rexmit = fipsd_lwip_out_rexmit;
    fipsd_lwip_out_rexmit = false;
    if (p->tot_len > u->mtu) { USTACK_COUNT(u->st, out_errors); return ERR_OK; }
    uint8_t *bytes = p->payload;
    if (p->len != p->tot_len) { (void)pbuf_copy_partial(p, u->scratch, p->tot_len, 0); bytes = u->scratch; }
    drop_fn drop = atomic_load_explicit(&g_drop, memory_order_relaxed);
    if (drop && drop(atomic_load_explicit(&g_drop_user, memory_order_relaxed), bytes, p->tot_len, rexmit)) {
        USTACK_COUNT(u->st, frames_out); return ERR_OK;
    }
    hold_fn hold = atomic_load_explicit(&g_hold, memory_order_relaxed);
    unsigned after = hold ? hold(atomic_load_explicit(&g_hold_user, memory_order_relaxed), bytes, p->tot_len, rexmit) : 0;
    ustack_held *h = after ? malloc(sizeof *h + p->tot_len) : NULL;
    if (h) {
        h->next = NULL; h->after = after; h->since = sys_now(); h->len = p->tot_len; memcpy(h->bytes, bytes, p->tot_len);
        ustack_held **at = &u->held;
        while (*at) at = &(*at)->next;
        *at = h;
        USTACK_COUNT(u->st, frames_out); return ERR_OK;
    }
    if (!u->rexmit_head || flush_rexmits(u)) {
        if (fipsd_ipv6_pipe_send(u->pipe, bytes, p->tot_len) == 0) {
            USTACK_COUNT(u->st, frames_out);
            if (u->held) release_held(u, false);
            return ERR_OK;
        }
        int error = fipsd_io_errno();
        if (error != EAGAIN) { count_unsent(u, error); return ERR_OK; }
    }
    USTACK_COUNT(u->st, out_full);
    u->blocked = true;
    if (!rexmit) return ERR_MEM;
    if (u->rexmits < USTACK_REXMIT_HELD) {
        ustack_rexmit *r = malloc(sizeof *r + p->tot_len);
        if (r) {
            r->next = NULL; r->len = p->tot_len; memcpy(r->bytes, bytes, p->tot_len);
            if (u->rexmit_tail) u->rexmit_tail->next = r; else u->rexmit_head = r;
            u->rexmit_tail = r; ++u->rexmits;
        }
    }
    return ERR_OK;
}
/* lwIP's RTO (tcp_rexmit_rto_prepare) puts the whole unacked queue in front
 * of the unsent one, as if every unsent segment followed every unacked one.
 * A retransmission tcp_rexmit moved back to unsent (lwIP's fast retransmit,
 * a NewReno partial ACK) that could not go at once does not: the peer's
 * window was smaller than it (a kernel peer whose reader is behind offers
 * 512 bytes), or cwnd. After the RTO it sits behind its own successors.
 * tcp_output measures the head from lastack, so the head never fits; with
 * nothing in flight persist starts, which only splits the head down to the
 * window, and that never fits past the hole either: nothing is sent again
 * and the connection stalls for good (the mixed TUN run at 1% loss, about 1
 * run in 5; base lwIP has it too). After lwIP's timers such a queue goes back
 * in sequence order and tcp_output decides again; lwIP's RTO state (TF_RTO,
 * rto_end, cwnd) stands. */
static bool seg_before(const struct tcp_seg *a, const struct tcp_seg *b)
{
    return TCP_SEQ_LT(lwip_ntohl(a->tcphdr->seqno), lwip_ntohl(b->tcphdr->seqno));
}
static void restore_rto_order(fipsd_ustack *st)
{
    for (struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next) {
        if (!(p->flags & TF_RTO) || !p->unsent) continue;
        struct tcp_seg *s = p->unsent;
        while (s->next && !seg_before(s->next, s)) s = s->next;
        if (!s->next) continue;   /* in order */
        struct tcp_seg *tail = s->next;
        while (tail->next) tail = tail->next;
        struct tcp_seg *sorted = NULL;
        for (s = p->unsent; s;) {   /* stable insertion: short and nearly sorted */
            struct tcp_seg *next = s->next, **at = &sorted;
            while (*at && !seg_before(s, *at)) at = &(*at)->next;
            s->next = *at; *at = s;
            s = next;
        }
        p->unsent = sorted;
        for (s = sorted; s->next; s = s->next) {}
#if TCP_OVERSIZE
        if (s != tail) p->unsent_oversize = 0;   /* the room tcp_write would fill was the old tail's */
#endif
        if (!p->unacked) p->persist_backoff = 0;   /* started for the misplaced head */
        USTACK_COUNT(st, rto_reorders);
        (void)tcp_output(p);
    }
}
/* The pipe has room again: every PCB with output held back sends it, from a
 * rotating start so no connection always goes first. A PCB whose output the
 * pipe refuses again marks the pipe blocked, and the next wake resumes it.
 * A connection that enters TIME_WAIT leaves tcp_active_pcbs for tcp_tw_pcbs
 * with its last ACK (of the peer's FIN) owed: when the pipe refused that ACK,
 * TF_ACK_NOW stays set and nothing else sends it (lwIP's timers walk only
 * the active list), so the peer waited out an RTO and sent its FIN again
 * (nostrc-sluuo). The wake sends it too. */
static void resume_output(fipsd_ustack *st)
{
    for (struct tcp_pcb *p = tcp_tw_pcbs; p; p = p->next)
        if (p->flags & TF_ACK_NOW) (void)tcp_output(p);
    size_t count = 0;
    for (struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next) ++count;
    if (!count) return;
    size_t first = st->resume_turn++ % count;
    for (size_t pass = 0; pass < 2; ++pass) {
        size_t i = 0;
        for (struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next, ++i) {
            if ((pass == 0) != (i >= first)) continue;
            if (p->unsent || (p->flags & TF_ACK_NOW)) (void)tcp_output(p);
        }
    }
}
static err_t if_init(struct netif *n)
{
    ustack_if *u = n->state;
    n->name[0] = 'f'; n->name[1] = 'p';
    n->output_ip6 = if_output;
    n->mtu = u->mtu;
#if LWIP_ND6_ALLOW_RA_UPDATES
    n->mtu6 = u->mtu;
#endif
    n->flags = 0;
    return ERR_OK;
}
static void input(ustack_if *u, fipsd_ipv6_packet *packet)
{
    USTACK_COUNT(u->st, frames_in);
    struct pbuf *p = packet->len <= 0xffffu ? pbuf_alloc(PBUF_RAW, (u16_t)packet->len, PBUF_RAM) : NULL;
    if (p && pbuf_take(p, packet->bytes, (u16_t)packet->len) == ERR_OK) {
        if (u->netif->input(p, u->netif) != ERR_OK) { pbuf_free(p); USTACK_COUNT(u->st, in_errors); }
        fipsd_lwip_tcp_input_done();
    } else {
        if (p) pbuf_free(p);
        USTACK_COUNT(u->st, in_errors);
    }
    fipsd_ipv6_packet_free(packet);
}
/* On the starting thread, before the stack fiber exists. */
static bool if_up(ustack_if *u)
{
    fips_ipv6_address address;
    if (!fipsd_ipv6_pipe_address(u->pipe, &address)) return false;
    if (!u->netif && !(u->netif = calloc(1, sizeof *u->netif))) return false;
    memcpy(u->addr, address.bytes, 16);
    if (!netif_add_noaddr(u->netif, u, if_init, ip6_input)) return false;
    ip6_addr_t a;
    memset(&a, 0, sizeof a);
    memcpy(a.addr, u->addr, 16);
    netif_ip6_addr_set(u->netif, 0, &a);
    netif_ip6_addr_set_state(u->netif, 0, IP6_ADDR_PREFERRED);
    netif_set_up(u->netif);
    netif_set_link_up(u->netif);
    u->up = true;
    return true;
}
static void if_down(ustack_if *u)
{
    free_rexmits(u);
    for (ustack_held *h = u->held, *next; h; h = next) { next = h->next; free(h); }
    u->held = NULL;
    if (!u->up) return;
    netif_remove(u->netif);
    u->up = false;
}

/* ---- the stack fiber ---- */
/* After the stop: everything still open is aborted (the peers see a reset),
 * the pumps are woken to exit, and requesters are answered. The stop waits
 * for the pumps, which exit at once (their descriptor shut down and woken,
 * their channels closed), so each stack end closes now and the application
 * sees end of stream or EPIPE during the stop, not at destroy. */
static void teardown(fipsd_ustack *st)
{
    atomic_store(&st->running, false);
    if (st->quiesce) { ustack_req_reply(st->quiesce, ECANCELED, GOF_INVALID_SOCKET); st->quiesce = NULL; }
    for (fipsd_ustack_listener *l = st->listeners; l; l = l->next) listener_close_pcb(l);
    for (ustack_conn *c = st->conns, *next; c; c = next) {
        next = c->next;
        if (c->connecting) {
            ustack_req *r = c->connecting;
            c->connecting = NULL;
            USTACK_COUNT(st, connect_failed);
            ustack_req_reply(r, ECANCELED, GOF_INVALID_SOCKET);
        }
        conn_fail(c, true);
        (void)conn_maybe_free(c);
    }
    while (st->conns) {
        void *v = NULL;
        if (go_channel_receive(st->events, &v) != 0 || !v) break;
        ustack_msg *m = v;
        if (m->kind == USTACK_MSG_UNLISTEN) do_unlisten(st, m->req);
        else if (m->req) ustack_req_reply(m->req, ECANCELED, GOF_INVALID_SOCKET);   /* posted as the stop began */
        if (m->req) { free(m); continue; }
        handle(st, m);
    }
    /* PCBs released to lwIP (closing, TIME_WAIT) die with the stack. */
    while (tcp_active_pcbs) {
        tcp_err(tcp_active_pcbs, NULL);   /* an orphan's callback would count it twice */
        tcp_abort(tcp_active_pcbs);
        USTACK_COUNT(st, aborts);
    }
    while (tcp_tw_pcbs) tcp_abort(tcp_tw_pcbs);
    for (size_t i = 0; i < st->npipes; ++i) if_down(&st->pipes[i]);
    fipsd_lwip_tcp_input_hook = NULL;
    fipsd_lwip_tcp_xmit_hook = NULL;
    go_channel_close(st->events);
    go_channel_close(st->done);
}
static void stack_fiber(void *arg)
{
    fipsd_ustack *st = arg;
    for (;;) {
        GoSelectCase cases[2 + 2 * FIPSD_USTACK_MAX_PIPES];
        void *values[2 + 2 * FIPSD_USTACK_MAX_PIPES] = {0};
        ustack_if *from[2 + 2 * FIPSD_USTACK_MAX_PIPES] = {0};
        bool room[2 + 2 * FIPSD_USTACK_MAX_PIPES] = {0};
        size_t n = 0;
        cases[n] = (GoSelectCase){GO_SELECT_RECEIVE, st->events, NULL, &values[n]}; ++n;
        cases[n] = (GoSelectCase){GO_SELECT_RECEIVE, st->stop, NULL, &values[n]}; ++n;
        fipsd_ipv6_pipe *muted = atomic_load_explicit(&g_mute_in, memory_order_relaxed);
        for (size_t i = 0; i < st->npipes; ++i) {
            if (!st->pipes[i].up) continue;
            if (st->pipes[i].pipe != muted) {
                from[n] = &st->pipes[i];
                cases[n] = (GoSelectCase){GO_SELECT_RECEIVE, fipsd_ipv6_pipe_inbound(st->pipes[i].pipe), NULL, &values[n]};
                ++n;
            }
            if (!st->pipes[i].blocked) continue;
            from[n] = &st->pipes[i]; room[n] = true;
            cases[n] = (GoSelectCase){GO_SELECT_RECEIVE, fipsd_ipv6_pipe_writable(st->pipes[i].pipe), NULL, &values[n]};
            ++n;
        }
        /* Wake for a message, a packet, room toward the mesh, the stop,
         * lwIP's next timer, or a loss probe's. */
        u32_t sleep = sys_timeouts_sleeptime();
        if (st->loss_due) {
            uint64_t now = fipsd_lwip_now_us();
            uint64_t ms = st->loss_due > now ? (st->loss_due - now + 999u) / 1000u : 0;
            if (sleep == SYS_TIMEOUTS_SLEEPTIME_INFINITE || ms < sleep) sleep = (u32_t)ms;
        }
        for (size_t k = 0; k < st->npipes; ++k)   /* ustack_test_hold_out: a held packet's bound */
            if (st->pipes[k].held && (sleep == SYS_TIMEOUTS_SLEEPTIME_INFINITE || sleep > USTACK_HOLD_MAX_MS)) sleep = USTACK_HOLD_MAX_MS;
        int i = sleep == SYS_TIMEOUTS_SLEEPTIME_INFINITE ? go_select(cases, n)
                                                         : go_select_timeout(cases, n, sleep).selected_case;
        if (i == 1) break;
        if (i == 0 && values[0]) {
            handle(st, values[0]);
            void *v;
            for (int k = 0; k < BATCH && go_channel_try_receive(st->events, &v) == 0 && v; ++k) handle(st, v);
        } else if (i >= 2 && room[i]) {
            from[i]->blocked = false;
            (void)flush_rexmits(from[i]);
            resume_output(st);
        } else if (i >= 2) {
            ustack_if *u = from[i];
            if (!values[i]) {   /* the pipe's channel closed: it is gone */
                if_down(u);
            } else {
                input(u, values[i]);
                fipsd_ipv6_packet *packet;
                for (int k = 0; k < BATCH && (packet = fipsd_ipv6_pipe_try_receive(u->pipe)); ++k) input(u, packet);
            }
        }
        /* What the pipes already hold goes into lwIP before its timers
         * (nostrc-73694). The wait above takes one case per turn, so after a
         * stall of this thread a turn that chose another case would run a
         * due RTO (or probe) while the ACK that answers it sat unread in a
         * pipe: a go-back-N resend and a cwnd collapse for a segment that
         * arrived. Bounded per pipe, so arrivals cannot hold off the timers. */
        for (size_t k = 0; k < st->npipes; ++k) {
            ustack_if *u = &st->pipes[k];
            fipsd_ipv6_packet *packet;
            for (int b = 0; u->up && b < BATCH && (packet = fipsd_ipv6_pipe_try_receive(u->pipe)); ++b) input(u, packet);
        }
        in_timers = true;
        sys_check_timeouts();
        in_timers = false;
        GoChannel *ticks = atomic_load_explicit(&g_ticks, memory_order_acquire);
        if (ticks && tcp_ticks != st->ticks_seen) { st->ticks_seen = tcp_ticks; (void)go_channel_try_send(ticks, st); }
        syn_backoff();
        for (size_t k = 0; k < st->npipes; ++k) if (st->pipes[k].up) expire_held(&st->pipes[k]);
        restore_rto_order(st);
        send_held_fins();
        st->loss_due = loss_timers(st);
        check_orphans(st);
        atomic_store_explicit(&st->retransmits, fipsd_lwip_retransmits - st->rexmit_base, memory_order_relaxed);
        atomic_store_explicit(&st->oow_acks, fipsd_lwip_oow_acks - st->oow_base, memory_order_relaxed);
        atomic_store_explicit(&st->dsacks, fipsd_lwip_dsacks - st->dsack_base, memory_order_relaxed);
        if (st->quiesce && quiesced(st)) {
            USTACK_COUNT(st, quiesced);
            ustack_req_reply(st->quiesce, 0, GOF_INVALID_SOCKET);
            st->quiesce = NULL;
        }
    }
    teardown(st);
}

/* ---- lifecycle ---- */
static void stop_stack(fipsd_ustack *st)
{
    if (!atomic_exchange(&st->stopping, true)) go_channel_close(st->stop);
}
/* The graceful stop's first two steps (ustack.h): quiesce within the bound,
 * then stop the stack fiber and wait for its teardown, so its last segments
 * are in the pipe before the shim's drain carries the pipe into the node. */
static void sub_drain(fipsd_subsystem *self, fipsd_runtime *rt)
{
    (void)rt;
    fipsd_ustack *st = self->user;
    if (fipsd_ustack_quiesce(st, st->quiesce_ms) != 0 && errno == ETIMEDOUT) { /* errno-after-park: allow -- set by the call after its own wait; the later wait has no back edge here */
        USTACK_COUNT(st, quiesce_expired);
        FIPSD_WARN(MOD, "streams still carrying data after %u ms; resetting them", st->quiesce_ms);
    }
    stop_stack(st);
    void *v;
    while (go_channel_receive(st->done, &v) == 0) {}   /* returns once done is closed */
}
static int sub_start(fipsd_subsystem *self, fipsd_runtime *rt)
{
    fipsd_ustack *st = self->user;
    if (st->started) { errno = EALREADY; return -1; }
    st->started = true;
    st->rt = rt;
    st->rexmit_base = fipsd_lwip_retransmits;
    st->oow_base = fipsd_lwip_oow_acks;
    st->dsack_base = fipsd_lwip_dsacks;
    fipsd_lwip_tcp_input_hook = on_tcp_input;
    fipsd_lwip_tcp_xmit_hook = on_tcp_xmit;
    size_t up = 0;
    for (size_t i = 0; i < st->npipes; ++i) {
        if (if_up(&st->pipes[i])) ++up;
        else FIPSD_WARN(MOD, "packet pipe %zu has no address (its shim is not running); it stays down", i);
    }
    atomic_store(&st->running, true);
    if (fipsd_runtime_spawn(rt, stack_fiber, st) != 0) {
        atomic_store(&st->running, false);
        for (size_t i = 0; i < st->npipes; ++i) if_down(&st->pipes[i]);
        go_channel_close(st->done);
        return -1;
    }
    (void)fipsd_runtime_set_drain(rt, self, sub_drain);
    FIPSD_INFO(MOD, "userspace TCP stack up on %zu of %zu packet pipe(s)", up, st->npipes);
    return 0;
}
/* An immediate stop, or the runtime's stop after the drain: the stack fiber
 * tears down on its own; the runtime waits for it within its grace. */
static void sub_stop(fipsd_subsystem *self, fipsd_runtime *rt)
{
    (void)rt;
    stop_stack(self->user);
}
fipsd_ustack *fipsd_ustack_create(const fipsd_ustack_config *config)
{
    static _Atomic bool initialised;
    fipsd_ustack *st = calloc(1, sizeof *st);
    if (!st) return NULL;
    fipsd_ustack *none = NULL;
    if (!atomic_compare_exchange_strong(&g_stack, &none, st)) { free(st); errno = EBUSY; return NULL; }
    if (!atomic_exchange(&initialised, true)) { lwip_init(); rec_id = tcp_ext_arg_alloc_id(); }
    /* Each stack's ISNs under a new key (RFC 6528, nostrc-nkmdx): no stack
     * runs (g_stack), so no fiber reads it. */
    if (fipsd_lwip_isn_rekey() != 0) { fipsd_ustack_destroy(st); errno = EIO; return NULL; }
    st->events = go_channel_create(USTACK_EVENT_DEPTH);
    st->stop = go_channel_create(1);
    st->done = go_channel_create(1);
    atomic_init(&st->running, false);
    atomic_init(&st->stopping, false);
    st->quiesce_ms = config && config->quiesce_ms ? config->quiesce_ms : FIPSD_USTACK_QUIESCE_DEFAULT_MS;
    st->sub = (fipsd_subsystem){.name = "ustack", .start = sub_start, .stop = sub_stop, .user = st};
    if (!st->events || !st->stop || !st->done) { fipsd_ustack_destroy(st); errno = ENOMEM; return NULL; }
    return st;
}
int fipsd_ustack_attach(fipsd_ustack *st, fipsd_ipv6_pipe *pipe)
{
    if (!st || !pipe) { errno = EINVAL; return -1; }
    if (st->started) { errno = EALREADY; return -1; }
    if (st->npipes == FIPSD_USTACK_MAX_PIPES) { errno = ENOSPC; return -1; }
    ustack_if *u = &st->pipes[st->npipes];
    memset(u, 0, sizeof *u);
    u->st = st; u->pipe = pipe; u->mtu = fipsd_ipv6_pipe_mtu(pipe);
    if (!(u->scratch = malloc(u->mtu))) { errno = ENOMEM; return -1; }
    ++st->npipes;
    return 0;
}
fipsd_subsystem *fipsd_ustack_subsystem(fipsd_ustack *st) { return st ? &st->sub : NULL; }
void fipsd_ustack_destroy(fipsd_ustack *st)
{
    if (!st) return;
    void *v;
    while (st->events && go_channel_try_receive(st->events, &v) == 0) {
        ustack_msg *m = v;
        if (m && m->req) ustack_req_reply(m->req, ECANCELED, GOF_INVALID_SOCKET);
        free(m);
    }
    if (st->quiesce) ustack_req_reply(st->quiesce, ECANCELED, GOF_INVALID_SOCKET);
    while (st->conns) {
        ustack_conn *c = st->conns;
        if (c->connecting) ustack_req_reply(c->connecting, ECANCELED, GOF_INVALID_SOCKET);
        conn_free(st, c);
    }
    while (st->listeners) listener_free(st, st->listeners);
    for (size_t i = 0; i < st->npipes; ++i) {
        if_down(&st->pipes[i]);
        free(st->pipes[i].netif);
        free(st->pipes[i].scratch);
    }
    if (st->events) go_channel_unref(st->events);
    if (st->stop) go_channel_unref(st->stop);
    if (st->done) go_channel_unref(st->done);
    fipsd_ustack *self = st;
    (void)atomic_compare_exchange_strong(&g_stack, &self, NULL);
    free(st);
}
