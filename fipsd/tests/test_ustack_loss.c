/* Loss recovery of the userspace TCP stack (nostrc-o2xea, nostrc-0fqh4):
 * NewReno partial acknowledgements (RFC 6582) around lwIP's Reno. Two
 * in-process nodes (ustack_harness.h); the stack's drop seam loses three new
 * data segments of one stream inside one window, every other one. lwIP's fast
 * retransmit repairs the first hole; each partial ACK then retransmits the
 * next at once, so the three are sent again exactly once each and no RTO
 * (go-back-N over the whole window, at least 1 s) runs. Only two segments
 * arrive between the holes, so the third duplicate ACK, which starts recovery,
 * answers one sent after the last hole: all three are below the recovery point
 * however far the sending application is behind. (Spaced further, a sender
 * whose application is behind can start recovery before it sends the last
 * hole, which is then a new loss after that recovery, RFC 6582's `recover`: an
 * RTO, not a partial ACK, repairs it.) Plain Reno leaves fast recovery on the
 * first new ACK and waits for the RTO or new duplicate ACKs for each of the
 * other two.
 * The seam sees every segment, so the data segments sent again are counted
 * there, by the stack's own mark of a retransmission (a new segment a full
 * pipe refused comes back to the seam when it is sent, which is not one).
 * The stack's own count agrees: it took each active open's SYN for a
 * retransmission (nostrc-sluuo; the "repeated FIN" was that SYN here).
 * Then the mixed TUN run's stall at 1% loss: the second hole's partial ACK
 * offers a window smaller than a segment (a kernel peer whose reader is
 * behind does), so its retransmission cannot go and waits in front of
 * segments in flight; the RTO puts those in front of it. Unless the stack
 * restores the order, the head never fits the window, persist never sends,
 * and the transfer stalls for good.
 * Last, the same run's other half: a peer in loss recovery resends old data
 * carrying fresh ACKs while its window edge stays put. lwIP took the window
 * only from newer segments, so it advanced lastack under the old window and
 * sent past the peer's edge. The receiver's ACKs come first numbered ahead,
 * then at their own, older, sequence number with a window that keeps one
 * edge; nothing the sender sends may end past it.
 * Then the other side of recovery, a spurious one (nostrc-0fqh4): bare ACKs
 * that RFC 9293 finds unacceptable must not count as duplicate ACKs (three
 * forged below the sender's window, which lwIP read and turned into a fast
 * retransmit and some 60 NewReno resends), and bare ACKs at the right edge,
 * where Linux numbers them, are acceptable and get no answer. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include "ustack/internal.h"   /* ustack_test_drop_out */
#include <pthread.h>
#include <time.h>

#define STREAM_BYTES (2u * 1024u * 1024u)
static const unsigned lose[] = {200, 202, 204};   /* new data segments, counted from the stream's first */
#define LOSSES (sizeof lose / sizeof lose[0])

typedef struct lossy {
    uint8_t from[16];
    bool started; uint32_t next;   /* the sequence number after the highest sent */
    unsigned segments;             /* new data segments seen */
    _Atomic unsigned dropped, resent;
} lossy;
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
/* The stack fiber's: new data from `from` (a sequence number at or past the
 * highest seen; a retransmission always goes through, and so does a new
 * segment seen before, which a full pipe refused). */
static bool drop(void *user, uint8_t *p, size_t len, bool retransmission)
{
    lossy *x = user;
    if (len < 60 || p[6] != 6 || memcmp(p + 8, x->from, 16)) return false;
    size_t data = len - 40 - (size_t)(p[52] >> 4) * 4;
    if (!data) return false;
    if (retransmission) { atomic_fetch_add(&x->resent, 1); return false; }
    uint32_t seq = be32(p + 44), end = seq + (uint32_t)data;
    if (x->started && (int32_t)(seq - x->next) < 0) return false;
    x->started = true; x->next = end;
    unsigned i = x->segments++;
    for (size_t k = 0; k < LOSSES; ++k)
        if (i == lose[k]) { atomic_fetch_add(&x->dropped, 1); return true; }
    return false;
}
/* The second phase's seam: loses two new segments of `from`'s stream; from
 * the first retransmission until the second, every segment `to` sends offers
 * a window of CLAMP_WINDOW bytes (lwIP takes it from the ACK that advances,
 * the partial ACK). The second retransmission can only be the hole the
 * window held back, sent once the RTO and persist get to it. */
#define CLAMP_WINDOW 64u
static const unsigned lose2[] = {200, 203};
typedef struct clamp {
    lossy l;
    uint8_t to[16];
    _Atomic bool clamping;
    _Atomic unsigned clamped;
} clamp;
static void set16(uint8_t *tcp, size_t at, uint16_t v)   /* RFC 1624 incremental checksum */
{
    uint32_t sum = (uint16_t)~(tcp[16] << 8 | tcp[17]);
    sum += (uint16_t)~(tcp[at] << 8 | tcp[at + 1]);
    sum += v;
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    uint16_t c = (uint16_t)~sum;
    tcp[at] = (uint8_t)(v >> 8); tcp[at + 1] = (uint8_t)v;
    tcp[16] = (uint8_t)(c >> 8); tcp[17] = (uint8_t)c;
}
static void set_window(uint8_t *tcp, uint16_t wnd) { set16(tcp, 14, wnd); }
static bool clamp_drop(void *user, uint8_t *p, size_t len, bool retransmission)
{
    clamp *x = user;
    if (len < 60 || p[6] != 6) return false;
    if (!memcmp(p + 8, x->to, 16)) {
        if (atomic_load(&x->clamping)) { set_window(p + 40, CLAMP_WINDOW >> 2); atomic_fetch_add(&x->clamped, 1); }   /* TCP_RCV_SCALE 2 */
        return false;
    }
    if (memcmp(p + 8, x->l.from, 16)) return false;
    size_t data = len - 40 - (size_t)(p[52] >> 4) * 4;
    if (!data) return false;
    if (retransmission) {
        atomic_store(&x->clamping, atomic_fetch_add(&x->l.resent, 1) == 0);
        return false;
    }
    uint32_t seq = be32(p + 44), end = seq + (uint32_t)data;
    if (x->l.started && (int32_t)(seq - x->l.next) < 0) return false;
    x->l.started = true; x->l.next = end;
    unsigned i = x->l.segments++;
    for (size_t k = 0; k < sizeof lose2 / sizeof lose2[0]; ++k)
        if (i == lose2[k]) { atomic_fetch_add(&x->l.dropped, 1); return true; }
    return false;
}
/* The third phase's seam. After STEADY_ACKS of the receiver's bare ACKs
 * (the receiver sends no data) it fixes the receiver's right edge (the
 * furthest offered: the scaled window field rounds it down by up to 3 bytes,
 * so consecutive ACKs of one edge can differ), at the first such ACK with at
 * least HOLD_ROOM between it and the edge: a receiver whose reader is behind
 * offers almost no window, and an edge the ACKs have already reached holds
 * nothing back (the next ACK would end the phase with no ACK of new data under
 * the held edge). Until then every bare ACK is numbered OLD_BY ahead of its
 * own sequence number, inside the sender's receive window (the sender takes
 * its window from those); from then each carries its own, OLD_BY older than
 * the one the sender took the window from yet acceptable (RFC 9293: at the
 * sender's RCV.NXT, as a kernel's resent hole is), and the window that keeps
 * that edge, until its ACK is within EDGE_SLACK of it; the receiver
 * acknowledges at least every second segment, so with HOLD_ROOM the edge
 * holds over several ACKs of new data. Meanwhile nothing the sender sends may
 * end past the edge, data or bare ACK. (The phase once numbered the held ACKs
 * OLD_BY below their own instead, outside the sender's window: those it now
 * drops unread, nostrc-0fqh4.) */
/* Whether a segment belongs to the phase's connection: the first that sends
 * data from A (earlier phases' connections may still send while they close). */
typedef struct conn_lock { bool locked; uint8_t ports[4]; } conn_lock;   /* A's source port, B's */
static bool phase_conn(conn_lock *c, const uint8_t *t, bool from_a, size_t data)
{
    if (!c->locked) {
        if (!from_a || !data) return false;
        memcpy(c->ports, t, 4); c->locked = true;
    }
    return from_a ? !memcmp(t, c->ports, 4) : !memcmp(t, c->ports + 2, 2) && !memcmp(t + 2, c->ports, 2);
}
#define STEADY_ACKS 64u
#define OLD_BY 65536u                 /* below the sender's receive window, TCP_WND (64 x 1220) */
#define EDGE_SLACK 2440u              /* two segments */
#define HOLD_ROOM (4u * EDGE_SLACK)
typedef struct edge {
    uint8_t from[16], to[16];
    conn_lock conn;
    unsigned steady, state;   /* 0 steady, 1 edge held, 2 done */
    uint32_t edge, last_ack, room;   /* room: from the ACK to the edge when it was fixed */
    _Atomic unsigned held, fresh, past_data, past_ack;
} edge;
static bool edge_seam(void *user, uint8_t *p, size_t len, bool retransmission)
{
    (void)retransmission;
    edge *x = user;
    if (len < 60 || p[6] != 6) return false;
    uint8_t *t = p + 40, flags = t[13];
    size_t data = len - 40 - (size_t)(t[12] >> 4) * 4;
    uint32_t seq = be32(t + 4), ack = be32(t + 8);
    bool bare = !data && (flags & 0x10) && !(flags & 0x07);   /* ACK, no FIN/SYN/RST */
    bool from_a = !memcmp(p + 8, x->from, 16);
    if (!phase_conn(&x->conn, t, from_a, data)) return false;
    if (!from_a) {
        if (!bare) return false;
        uint32_t edge = ack + ((uint32_t)(t[14] << 8 | t[15]) << 2);   /* TCP_RCV_SCALE 2 */
        if (x->state == 0) {
            if (!x->steady++ || (int32_t)(edge - x->edge) > 0) x->edge = edge;
            if (x->steady >= STEADY_ACKS && (int32_t)(x->edge - ack) >= (int32_t)HOLD_ROOM) {
                x->state = 1; x->last_ack = ack; x->room = x->edge - ack;
            }
            uint32_t ahead = seq + OLD_BY;
            set16(t, 4, (uint16_t)(ahead >> 16)); set16(t, 6, (uint16_t)ahead);
        }
        else if (x->state == 1) {
            if ((int32_t)(x->edge - ack) < (int32_t)EDGE_SLACK) { x->state = 2; return false; }
            if ((int32_t)(ack - x->last_ack) > 0) atomic_fetch_add(&x->fresh, 1);
            x->last_ack = ack;
            uint32_t room = x->edge - ack;   /* at least EDGE_SLACK here */
            set_window(t, (uint16_t)(room > 0x3ffffu ? 0xffffu : room >> 2));
            atomic_fetch_add(&x->held, 1);
        }
        return false;
    }
    if (x->state != 1) return false;
    if (data && (int32_t)(seq + (uint32_t)data - x->edge) > 0) atomic_fetch_add(&x->past_data, 1);
    if (bare && (int32_t)(seq - x->edge) > 0) atomic_fetch_add(&x->past_ack, 1);
    return false;
}
/* The fourth phase's seam: after STEADY_ACKS of the receiver's bare ACKs it
 * turns the next FORGED into duplicates of the last (its ACK and window, so
 * the sender's right edge stays put) numbered one below their own sequence
 * number, which is the sender's RCV.NXT: unacceptable (RFC 9293 3.10.7.4).
 * lwIP read their ACK field anyway and counted three duplicate ACKs: a fast
 * retransmit of a segment the receiver already holds, and NewReno resends
 * after it (nostrc-0fqh4). The sender must drop them unread and answer the
 * first only (500 ms apart); the ACKs after them repair the sender's view. */
#define FORGED 3u
typedef struct forge {
    uint8_t from[16];
    conn_lock conn;
    unsigned acks;
    uint32_t last_ack; uint16_t last_wnd;
    bool fin;                   /* A's FIN went: its bare ACKs after that close the connection */
    _Atomic unsigned forged, replies;
} forge;
static bool forge_seam(void *user, uint8_t *p, size_t len, bool retransmission)
{
    (void)retransmission;
    forge *x = user;
    if (len < 60 || p[6] != 6) return false;
    uint8_t *t = p + 40, flags = t[13];
    size_t data = len - 40 - (size_t)(t[12] >> 4) * 4;
    bool bare = !data && (flags & 0x17) == 0x10;   /* ACK, no FIN/SYN/RST */
    bool from_a = !memcmp(p + 8, x->from, 16);
    if (!phase_conn(&x->conn, t, from_a, data)) return false;
    if (from_a) {
        if (flags & 0x01) x->fin = true;
        if (bare && !x->fin && atomic_load(&x->forged)) atomic_fetch_add(&x->replies, 1);
        return false;
    }
    if (!bare) return false;
    if (x->acks++ >= STEADY_ACKS && atomic_load(&x->forged) < FORGED) {
        uint32_t below = be32(t + 4) - 1u;
        set16(t, 4, (uint16_t)(below >> 16)); set16(t, 6, (uint16_t)below);
        set16(t, 8, (uint16_t)(x->last_ack >> 16)); set16(t, 10, (uint16_t)x->last_ack);
        set_window(t, x->last_wnd);
        atomic_fetch_add(&x->forged, 1);
        return false;
    }
    x->last_ack = be32(t + 8); x->last_wnd = (uint16_t)(t[14] << 8 | t[15]);
    return false;
}
/* The fifth phase's seam: every bare ACK of the receiver is numbered at the
 * sender's right edge (the window the sender last offered, from its own
 * segments), where Linux numbers a bare ACK once its data runs past the
 * window (tcp_acceptable_seq) and where BSD and Linux accept one. The receiver
 * sends no data, so the sender's window is whole and the edge is its
 * RCV.NXT + RCV.WND exactly. lwIP took the edge for outside its window and
 * answered each such ACK with one of its own: between two lwIP ends whose
 * windows were both full, the answers went back and forth as duplicate ACKs
 * (nostrc-0fqh4). The sender must take them without a word. */
typedef struct edge_ack {
    uint8_t from[16];
    conn_lock conn;
    bool known, fin;
    uint32_t edge;              /* the sender's right edge: its ACK plus its window */
    _Atomic unsigned moved, replies;
} edge_ack;
static bool edge_ack_seam(void *user, uint8_t *p, size_t len, bool retransmission)
{
    (void)retransmission;
    edge_ack *x = user;
    if (len < 60 || p[6] != 6) return false;
    uint8_t *t = p + 40, flags = t[13];
    size_t data = len - 40 - (size_t)(t[12] >> 4) * 4;
    bool bare = !data && (flags & 0x17) == 0x10;
    bool from_a = !memcmp(p + 8, x->from, 16);
    if (!phase_conn(&x->conn, t, from_a, data)) return false;
    if (from_a) {
        if (flags & 0x01) x->fin = true;
        if (flags & 0x10) { x->edge = be32(t + 8) + ((uint32_t)(t[14] << 8 | t[15]) << 2); x->known = true; }   /* TCP_RCV_SCALE 2 */
        if (bare && !x->fin) atomic_fetch_add(&x->replies, 1);
        return false;
    }
    if (!bare || !x->known) return false;
    set16(t, 4, (uint16_t)(x->edge >> 16)); set16(t, 6, (uint16_t)x->edge);
    atomic_fetch_add(&x->moved, 1);
    return false;
}
static void *send_run(void *arg)
{
    job *j = arg;
    uint8_t buf[32768];
    for (size_t off = 0; off < j->bytes; off += sizeof buf) {
        size_t n = j->bytes - off < sizeof buf ? j->bytes - off : sizeof buf;
        for (size_t i = 0; i < n; ++i) buf[i] = pattern(j->seed, off + i);
        CHECK(write_all(j->fd, buf, n) == 0);
    }
    CHECK(shutdown(j->fd, SHUT_WR) == 0);
    return NULL;
}
static void transfer(world *w, fipsd_ustack_listener *l, size_t bytes, uint32_t seed)
{
    gof_socket_t c = fipsd_ustack_connect(w->st, &w->a.our, &w->b.our, fipsd_ustack_listener_port(l), WAIT_MS);
    CHECK(c != GOF_INVALID_SOCKET);
    gof_socket_t a = fipsd_ustack_accept(l, NULL, WAIT_MS); CHECK(a != GOF_INVALID_SOCKET);
    bound(c); bound(a);
    job j = {c, bytes, seed, 0};
    pthread_t t;
    CHECK(pthread_create(&t, NULL, send_run, &j) == 0);
    uint8_t buf[32768];
    size_t got = 0;
    for (;;) {
        ssize_t n = app_recv(a, buf, sizeof buf);
        if (n < 0 && app_errno() == EINTR) continue;
        CHECK(n >= 0);
        if (n == 0) break;
        for (ssize_t i = 0; i < n; ++i)
            if (buf[i] != pattern(seed, got + (size_t)i)) { fprintf(stderr, "mismatch at %zu\n", got + (size_t)i); abort(); }
        got += (size_t)n;
    }
    CHECK(got == bytes && pthread_join(t, NULL) == 0);
    CHECK(app_close(c) == 0 && app_close(a) == 0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);   /* each phase's line survives a failed check's abort */
    world w;
    world_init(&w, NULL);
    static lossy x;
    world_up(&w);
    memcpy(x.from, w.a.our.bytes, 16);
    fipsd_ustack_listener *l = fipsd_ustack_listen(w.st, &w.b.our, 0); CHECK(l);
    transfer(&w, l, 64 * 1024, 7);   /* sessions up, an RTT sample taken */
    fipsd_ustack_counters k0 = fipsd_ustack_counters_read(w.st);
    struct timespec t0, t1;
    ustack_test_drop_out(drop, &x);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    transfer(&w, l, STREAM_BYTES, 9);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    ustack_test_drop_out(NULL, NULL);
    fipsd_ustack_counters k1 = fipsd_ustack_counters_read(w.st);
    uint64_t rex = k1.retransmits - k0.retransmits, partial = k1.partial_acks - k0.partial_acks;
    printf("%u KiB with %u segments lost in one window: data segments sent again %u, partial ACKs %llu "
           "(stack retransmits %llu, pipe full %llu), %.3f s\n", STREAM_BYTES / 1024, atomic_load(&x.dropped),
           atomic_load(&x.resent), (unsigned long long)partial, (unsigned long long)rex,
           (unsigned long long)(k1.out_full - k0.out_full),
           (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9);
    CHECK(atomic_load(&x.dropped) == LOSSES);
    CHECK(partial == LOSSES - 1);                /* fast retransmit, then one partial ACK per later hole */
    CHECK(atomic_load(&x.resent) == LOSSES);     /* each lost segment once: no RTO resent the window */
    CHECK(rex == atomic_load(&x.resent));        /* and nothing else, a SYN or a FIN, counted as one */

    static clamp y;
    memcpy(y.l.from, w.a.our.bytes, 16); memcpy(y.to, w.b.our.bytes, 16);
    k0 = fipsd_ustack_counters_read(w.st);
    ustack_test_drop_out(clamp_drop, &y);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    transfer(&w, l, STREAM_BYTES, 11);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    ustack_test_drop_out(NULL, NULL);
    k1 = fipsd_ustack_counters_read(w.st);
    printf("%u KiB, %u segments lost, the partial ACK offering %u bytes: %u ACKs clamped, send queue reordered after "
           "the RTO %llu, %.3f s\n", STREAM_BYTES / 1024, atomic_load(&y.l.dropped), CLAMP_WINDOW,
           atomic_load(&y.clamped), (unsigned long long)(k1.rto_reorders - k0.rto_reorders),
           (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9);
    CHECK(atomic_load(&y.l.dropped) == 2);
    CHECK(atomic_load(&y.clamped) > 0);
    CHECK(k1.rto_reorders > k0.rto_reorders);    /* the state was reached, and repaired */

    static edge z;
    memcpy(z.from, w.a.our.bytes, 16); memcpy(z.to, w.b.our.bytes, 16);
    ustack_test_drop_out(edge_seam, &z);
    k0 = fipsd_ustack_counters_read(w.st);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    transfer(&w, l, STREAM_BYTES, 13);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    ustack_test_drop_out(NULL, NULL);
    k1 = fipsd_ustack_counters_read(w.st);
    printf("%u KiB, the receiver's edge held %u bytes ahead over %u old-sequence ACKs (%u acknowledging new data, "
           "%llu dropped out of window): sent past it %u data, %u bare ACKs, %.3f s\n", STREAM_BYTES / 1024, z.room,
           atomic_load(&z.held), atomic_load(&z.fresh), (unsigned long long)(k1.oow_acks - k0.oow_acks),
           atomic_load(&z.past_data), atomic_load(&z.past_ack),
           (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9);
    CHECK(k1.oow_acks == k0.oow_acks);   /* every held ACK was acceptable: the window rule saw it */
    CHECK(z.state == 2 && atomic_load(&z.fresh) > 0);   /* the window came on old segments acknowledging new data */
    CHECK(atomic_load(&z.past_data) == 0 && atomic_load(&z.past_ack) == 0);

    static forge f;
    memcpy(f.from, w.a.our.bytes, 16);
    ustack_test_drop_out(forge_seam, &f);
    k0 = fipsd_ustack_counters_read(w.st);
    transfer(&w, l, STREAM_BYTES, 15);
    ustack_test_drop_out(NULL, NULL);
    k1 = fipsd_ustack_counters_read(w.st);
    printf("%u KiB, %u duplicate ACKs forged below the sender's window: dropped %llu, answered %u, "
           "retransmissions %llu, partial ACKs %llu\n", STREAM_BYTES / 1024, atomic_load(&f.forged),
           (unsigned long long)(k1.oow_acks - k0.oow_acks), atomic_load(&f.replies),
           (unsigned long long)(k1.retransmits - k0.retransmits), (unsigned long long)(k1.partial_acks - k0.partial_acks));
    CHECK(atomic_load(&f.forged) == FORGED && k1.oow_acks - k0.oow_acks == FORGED);
    CHECK(k1.retransmits == k0.retransmits && k1.partial_acks == k0.partial_acks);   /* no duplicate ACK counted */
    CHECK(atomic_load(&f.replies) == 1);                                             /* RFC 9293's answer, rate-limited */

    static edge_ack e;
    memcpy(e.from, w.a.our.bytes, 16);
    ustack_test_drop_out(edge_ack_seam, &e);
    k0 = fipsd_ustack_counters_read(w.st);
    transfer(&w, l, STREAM_BYTES, 17);
    ustack_test_drop_out(NULL, NULL);
    k1 = fipsd_ustack_counters_read(w.st);
    printf("%u KiB, %u bare ACKs numbered at the sender's right edge: answered %u, dropped %llu, retransmissions %llu\n",
           STREAM_BYTES / 1024, atomic_load(&e.moved), atomic_load(&e.replies),
           (unsigned long long)(k1.oow_acks - k0.oow_acks), (unsigned long long)(k1.retransmits - k0.retransmits));
    CHECK(atomic_load(&e.moved) > STEADY_ACKS);
    CHECK(atomic_load(&e.replies) == 0 && k1.oow_acks == k0.oow_acks && k1.retransmits == k0.retransmits);
    fipsd_ustack_listener_close(l);
    fipsd_runtime_drain(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
    world_destroy(&w);
    puts("ustack NewReno loss recovery: ok");
    return 0;
}
