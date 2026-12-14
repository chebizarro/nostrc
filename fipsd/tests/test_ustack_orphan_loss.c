/* Loss recovery after the close (nostrc-gvvki). A connection the stack
 * releases to lwIP at close with data still queued (stack.c, maybe_release)
 * must recover a loss in that tail as it would have before the release. Two
 * in-process nodes (ustack_harness.h); A sends HEAD_BYTES + TAIL_BYTES and
 * releases its connection, B reads it all. Two kinds of release:
 *   1. an orphan: A closes its descriptor while B's side stays open;
 *   2. detached after the peer's FIN: B shuts down its writing side first,
 *      then A writes and shuts down (LAST_ACK).
 * The stack's drop seam holds B's window edge at HEAD_BYTES until A's
 * connection is freed (the release seen), so the tail is still queued in A's
 * lwIP; then it loses two of the tail's segments (LOSE_FIRST, LOSE_SECOND)
 * and makes B's window move as a Linux receiver's does: each pure ACK of B's
 * offers a little more than the last. lwIP's own Reno counts a duplicate ACK
 * only with the window unchanged, so it never fast-retransmits there, and it
 * leaves recovery on the first new ACK (the second hole then waits too).
 * Each hole must be sent again once, within LOSS_BOUND_S of its loss, with no
 * retransmission timeout (the stack's rtos counter; the RTO is at least
 * 0.5 s and in practice about 1 s here): fast retransmit from SACK (RFC 6675)
 * for the first, a NewReno partial ACK for the second. Before the fix both
 * waited for the RTO: a released PCB kept lwIP's Reno.
 * Where the pair cannot show the application's close (Windows, stream.c),
 * case 1 cannot make an orphan and is skipped.
 * Every wait is bounded (ustack_app.h); no sleeps, no polling. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include "ustack/internal.h"   /* ustack_test_drop_out, ustack_test_watch_frees */
#include <time.h>

#define HEAD_BYTES (32u * 1024u)    /* B's window edge stays here until the release */
#define TAIL_BYTES (56u * 1024u)    /* queued in A's lwIP at the release (TCP_SND_BUF is 76 KiB) */
#define LOSE_FIRST 8u               /* the tail's new data segments, counted from the release */
#define LOSE_SECOND 12u
#define TAIL_MIN 24u                /* tail segments at least: the release came with the tail queued */
#define GROW_MAX 255u               /* window units (4 bytes, TCP_RCV_SCALE 2) B's ACKs may gain */
#define LOSS_BOUND_S 0.25

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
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

enum { OFF, HOLD, TAIL };
typedef struct path {
    uint8_t a[16], b[16];
    _Atomic int phase;
    /* the stack fiber's */
    uint16_t port;                 /* A's port on the case's connection, from its first data */
    bool started; uint32_t base, next;
    unsigned grow;
    uint32_t lost_seq[2]; double lost_at[2], resent_at[2];
    /* read by the test once B has read everything */
    _Atomic unsigned tail, lost, resent[2], other_resent, grown;
} path;
static path x;

/* Both directions of the case's connection pass here, on the stack fiber. */
static bool seam(void *user, uint8_t *p, size_t len, bool retransmission)
{
    path *q = user;
    int phase = atomic_load(&q->phase);
    if (phase == OFF || len < 60 || p[6] != 6) return false;
    uint8_t *tcp = p + 40;
    size_t data = len - 40 - (size_t)(tcp[12] >> 4) * 4;
    if (!memcmp(p + 8, q->b, 16)) {   /* B toward A */
        if (!q->started || be16(tcp + 2) != q->port || !(tcp[13] & 0x10) || (tcp[13] & 0x07)) return false;
        uint16_t wnd = be16(tcp + 14);
        if (phase == HOLD) {   /* the edge stays; one unit open, so lwIP's persist splits new data, never a 1-byte probe */
            int32_t room = (int32_t)(q->base + HEAD_BYTES - be32(tcp + 8));
            uint32_t units = room > 4 ? (uint32_t)room >> 2 : 1u;
            if (units < wnd) set16(tcp, 14, (uint16_t)units);
        } else if (!data) {    /* a Linux receiver's window moves: never the same edge twice */
            if (q->grow < GROW_MAX) ++q->grow;
            if (wnd + q->grow <= 0xffffu) { set16(tcp, 14, (uint16_t)(wnd + q->grow)); atomic_fetch_add(&q->grown, 1); }
        }
        return false;
    }
    if (memcmp(p + 8, q->a, 16) || !data) return false;
    uint32_t seq = be32(tcp + 4), end = seq + (uint32_t)data;
    if (!q->started) { q->started = true; q->port = be16(tcp); q->base = q->next = seq; }
    if (be16(tcp) != q->port) return false;
    if (retransmission) {
        if (phase != TAIL) return false;
        for (unsigned k = 0; k < atomic_load(&q->lost); ++k)
            if (seq == q->lost_seq[k]) {
                if (!atomic_load(&q->resent[k])) q->resent_at[k] = now_s();   /* this fiber is the only writer */
                atomic_fetch_add(&q->resent[k], 1);
                return false;
            }
        atomic_fetch_add(&q->other_resent, 1);
        return false;
    }
    if ((int32_t)(seq - q->next) < 0) return false;   /* a new segment a full pipe refused, again */
    q->next = end;
    if (phase != TAIL) return false;
    unsigned i = atomic_fetch_add(&q->tail, 1), k = atomic_load(&q->lost);
    if (i != LOSE_FIRST && i != LOSE_SECOND) return false;
    q->lost_seq[k] = seq; q->lost_at[k] = now_s();
    atomic_store(&q->lost, k + 1);
    return true;
}

static GoChannel *freed;
static void await_free(void)
{
    void *v = NULL;
    GoSelectCase cases[] = {{GO_SELECT_RECEIVE, freed, NULL, &v}};
    CHECK(go_select_timeout(cases, 1, APP_WAIT_MS).selected_case == 0 && v);
}
static void send_pattern(gof_socket_t fd, size_t bytes, uint32_t seed)
{
    uint8_t buf[4096];
    for (size_t off = 0; off < bytes; off += sizeof buf) {
        size_t n = bytes - off < sizeof buf ? bytes - off : sizeof buf;
        for (size_t i = 0; i < n; ++i) buf[i] = pattern(seed, off + i);
        CHECK(write_all(fd, buf, n) == 0);
    }
}
static void read_to_end(gof_socket_t fd, size_t bytes, uint32_t seed)
{
    uint8_t buf[16384];
    size_t got = 0;
    for (;;) {
        ssize_t n = app_recv(fd, buf, sizeof buf);
        if (n < 0 && app_errno() == EINTR) continue;
        CHECK(n >= 0);
        if (n == 0) break;
        for (ssize_t i = 0; i < n; ++i)
            if (buf[i] != pattern(seed, got + (size_t)i)) { fprintf(stderr, "mismatch at %zu\n", got + (size_t)i); abort(); }
        got += (size_t)n;
    }
    CHECK(got == bytes);
}

/* One release with a lossy tail; `peer_fin_first` selects case 2. */
static void run_case(world *w, fipsd_ustack_listener *l, bool peer_fin_first, uint32_t seed, const char *name)
{
    fipsd_ustack *st = w->st;
    /* The seam reads nothing but the phase while it is OFF. */
    memcpy(x.a, w->a.our.bytes, 16); memcpy(x.b, w->b.our.bytes, 16);
    x.port = 0; x.started = false; x.base = x.next = 0; x.grow = 0;
    atomic_store(&x.tail, 0); atomic_store(&x.lost, 0); atomic_store(&x.other_resent, 0); atomic_store(&x.grown, 0);
    atomic_store(&x.resent[0], 0); atomic_store(&x.resent[1], 0);
    gof_socket_t c = fipsd_ustack_connect(st, &w->a.our, &w->b.our, fipsd_ustack_listener_port(l), WAIT_MS);
    CHECK(c != GOF_INVALID_SOCKET);
    gof_socket_t s = fipsd_ustack_accept(l, NULL, WAIT_MS); CHECK(s != GOF_INVALID_SOCKET);
    bound(c); bound(s);
    if (peer_fin_first) {
        CHECK(shutdown(s, SHUT_WR) == 0);
        read_to_end(c, 0, 0);   /* A's stack has B's FIN */
    }
    atomic_store(&x.phase, HOLD);
    send_pattern(c, HEAD_BYTES + TAIL_BYTES, seed);
    if (peer_fin_first) CHECK(shutdown(c, SHUT_WR) == 0);   /* A's connection is detached in LAST_ACK */
    else CHECK(app_close(c) == 0);                         /* an orphan */
    await_free();   /* A's connection: lwIP has the PCB, with the tail behind B's held edge */
    CHECK(fipsd_ustack_counters_read(st).streams == 1);
    fipsd_ustack_counters k0 = fipsd_ustack_counters_read(st);
    atomic_store(&x.phase, TAIL);
    read_to_end(s, HEAD_BYTES + TAIL_BYTES, seed);
    atomic_store(&x.phase, OFF);
    fipsd_ustack_counters k1 = fipsd_ustack_counters_read(st);
    unsigned tail = atomic_load(&x.tail), lost = atomic_load(&x.lost), other = atomic_load(&x.other_resent);
    unsigned r0 = atomic_load(&x.resent[0]), r1 = atomic_load(&x.resent[1]);
    double d0 = r0 ? x.resent_at[0] - x.lost_at[0] : -1.0, d1 = r1 ? x.resent_at[1] - x.lost_at[1] : -1.0;
    printf("%s: tail of %u segments; holes %u and %u resent %u and %u time(s) after %.3f and %.3f s; other resends %u; "
           "RTOs %llu, retransmits %llu, partial ACKs %llu; B's window moved %u times\n",
           name, tail, LOSE_FIRST, LOSE_SECOND, r0, r1, d0, d1, other,
           (unsigned long long)(k1.rtos - k0.rtos), (unsigned long long)(k1.retransmits - k0.retransmits),
           (unsigned long long)(k1.partial_acks - k0.partial_acks), atomic_load(&x.grown));
    CHECK(tail >= TAIL_MIN && lost == 2);
    CHECK(k1.rtos == k0.rtos);                              /* no retransmission timeout */
    CHECK(r0 == 1 && r1 == 1 && other == 0);                /* each hole once, nothing else */
    CHECK(d0 < LOSS_BOUND_S && d1 < LOSS_BOUND_S);          /* fast, not the RTO */
    CHECK(k1.retransmits - k0.retransmits == 2u);           /* the stack counts the same */
    CHECK(app_close(s) == 0);
    if (peer_fin_first) CHECK(app_close(c) == 0);
    await_free();   /* B's */
    CHECK(fipsd_ustack_counters_read(st).streams == 0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);   /* the line survives a failed check's abort */
    app_watch_sigpipe();
#if defined(_WIN32)
    const bool can_see_close = false;
#else
    const bool can_see_close = true;
#endif
    freed = go_channel_create(16); CHECK(freed);
    world w;
    world_init(&w, NULL);
    world_up(&w);
    fipsd_ustack_listener *l = fipsd_ustack_listen(w.st, &w.b.our, 0); CHECK(l);
    ustack_test_drop_out(seam, &x);
    ustack_test_watch_frees(freed);
    if (can_see_close) run_case(&w, l, false, 31, "1. orphan");
    else puts("1. orphan: skipped (the pair cannot show the application's close here)");
    run_case(&w, l, true, 32, "2. detached after the peer's FIN");
    ustack_test_watch_frees(NULL);
    ustack_test_drop_out(NULL, NULL);
    CHECK(app_sigpipes == 0);
    fipsd_ustack_listener_close(l);
    fipsd_runtime_shutdown(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
    world_destroy(&w);
    go_channel_unref(freed);
    puts("ustack loss recovery after the close: ok");
    return 0;
}
