/* A FIN lwIP could not queue must still go at the stream's end
 * (nostrc-46i2p). When lwIP cannot allocate the FIN's segment it marks the
 * FIN pending (TF_CLOSEPEND) and its fast timer puts it on the last unsent
 * segment later, whatever that is. If a retransmission tcp_rexmit moved
 * back to an otherwise empty unsent queue is waiting there (the peer's
 * window was smaller than it), the FIN lands inside the stream: the
 * receiver, holding the data above it, takes the stream as ended there.
 *
 * Two in-process nodes (ustack_harness.h). A sends BULK_BYTES, which B
 * reads, then TAIL_SEGS full segments in one write and shuts down, with the
 * stack's seam failing every FIN it asks lwIP for. A's send buffer holds the
 * whole tail, so the stack takes it in one pump chunk and sends it in one
 * flight (an 8 KiB AF_UNIX buffer split it in two: B's ACK at the hole could
 * close the window before the second half went, nostrc-h3n5u.12). The drop
 * seam loses tail segment LOSE_SEG; B's ACKs at the hole (once A's tail is
 * all sent; earlier ones are dropped, as lost ACKs) offer a window smaller
 * than a segment, so the fast retransmission the later segments' duplicate
 * ACKs bring cannot go.
 * After one of lwIP's fast timer periods (STUCK_MS) the FIN may be queued
 * again and B writes a byte, whose window lets the retransmission go.
 * Every FIN A sends must end at the stream's end, and B must read the whole
 * stream before its end. Before the fix, the FIN went on the retransmission
 * and B read end of stream after LOSE_SEG.
 * Every wait is bounded (ustack_app.h). */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include "ustack/internal.h"   /* ustack_test_drop_out, ustack_test_fail_fins */
#include <limits.h>
#include <pthread.h>
#include <time.h>

#define BULK_BYTES (256u * 1024u)
#define TAIL_SEGS 12u               /* full segments: a partial last one would wait (Nagle) and take the FIN */
#define LOSE_SEG 5u                 /* the tail's sixth segment: the later ones bring the duplicate ACKs */
#define SMALL_UNITS 128u            /* 512 bytes at TCP_RCV_SCALE 2: less than a segment */
#define STUCK_MS 300u               /* longer than lwIP's fast timer (250 ms), shorter than its RTO */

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

enum { OFF, ON, OPEN };
typedef struct path {
    uint8_t a[16], b[16];
    _Atomic int phase;
    GoChannel *stuck;              /* the duplicate ACKs that bring the fast retransmission have passed */
    /* the stack fiber's */
    bool started;
    _Atomic bool all_out, lost;    /* atomic: also read by the test if the wait below times out */
    uint16_t port;                 /* A's port, from its first data */
    uint32_t base, lost_seq, next;
    unsigned tail_segs;
    _Atomic unsigned hole_acks;
    double stuck_at, resent_at;
    /* read by the test once B has read everything */
    _Atomic unsigned fins, fins_misplaced, resent, acks_dropped;
    _Atomic uint32_t mss;          /* A's largest segment (the mesh clamps the MSS) */
    _Atomic uint32_t tail_bytes;   /* TAIL_SEGS of them, set before the tail is written */
} path;
static path x;

/* Both directions of A's connection pass here, on the stack fiber. */
static bool seam(void *user, uint8_t *p, size_t len, bool retransmission)
{
    path *q = user;
    int phase = atomic_load(&q->phase);
    if (phase == OFF || len < 60 || p[6] != 6) return false;
    uint8_t *tcp = p + 40;
    size_t data = len - 40 - (size_t)(tcp[12] >> 4) * 4;
    uint32_t seq = be32(tcp + 4);
    if (!memcmp(p + 8, q->b, 16)) {   /* B toward A */
        if (!q->started || be16(tcp + 2) != q->port || !(tcp[13] & 0x10) || phase != ON || !q->lost) return false;
        if (be32(tcp + 8) != q->lost_seq) return false;
        if (!q->all_out) { atomic_fetch_add(&q->acks_dropped, 1); return true; }   /* lost: A's next ACK at the hole moves its window */
        if (be16(tcp + 14) > SMALL_UNITS) set16(tcp, 14, SMALL_UNITS);
        if (++q->hole_acks == 4) {   /* the window's move, then three duplicate ACKs */
            q->stuck_at = now_s();
            (void)go_channel_try_send(q->stuck, q);
        }
        return false;
    }
    if (memcmp(p + 8, q->a, 16)) return false;
    if (!q->started) {
        if (!data) return false;
        q->started = true; q->port = be16(tcp); q->base = q->next = seq;
    }
    if (be16(tcp) != q->port) return false;
    if (tcp[13] & 0x01) {   /* FIN */
        atomic_fetch_add(&q->fins, 1);
        if (seq + (uint32_t)data != q->base + BULK_BYTES + atomic_load(&q->tail_bytes)) atomic_fetch_add(&q->fins_misplaced, 1);
    }
    if (!data) return false;
    if (data > atomic_load(&q->mss)) atomic_store(&q->mss, (uint32_t)data);
    uint32_t off = seq - q->base;
    uint32_t tail = atomic_load(&q->tail_bytes);   /* 0 during the bulk, whose end is not the tail's */
    if (tail && off + (uint32_t)data == BULK_BYTES + tail) q->all_out = true;
    if (retransmission) {
        if (q->lost && seq == q->lost_seq) {
            if (!atomic_load(&q->resent)) q->resent_at = now_s();
            atomic_fetch_add(&q->resent, 1);
        }
        return false;
    }
    if (q->lost || (int32_t)(off - BULK_BYTES) < 0 || (int32_t)(seq - q->next) < 0) return false;
    q->next = seq + (uint32_t)data;
    if (q->tail_segs++ != LOSE_SEG) return false;
    q->lost = true; q->lost_seq = seq;
    return true;
}

static void send_pattern(gof_socket_t fd, size_t from, size_t bytes, uint32_t seed)
{
    uint8_t buf[16384];
    for (size_t off = from; off < from + bytes;) {
        size_t n = from + bytes - off < sizeof buf ? from + bytes - off : sizeof buf;
        for (size_t i = 0; i < n; ++i) buf[i] = pattern(seed, off + i);
        CHECK(write_all(fd, buf, n) == 0);
        off += n;
    }
}
/* Reads up to `bytes` from offset `from`, or to end of stream: what it read. */
static size_t read_pattern(gof_socket_t fd, size_t from, size_t bytes, uint32_t seed, bool to_end)
{
    uint8_t buf[16384];
    size_t got = 0;
    while (to_end || got < bytes) {
        size_t want = to_end || bytes - got > sizeof buf ? sizeof buf : bytes - got;
        ssize_t n = app_recv(fd, buf, want);
        if (n < 0 && app_errno() == EINTR) continue;
        CHECK(n >= 0);
        if (n == 0) break;
        for (ssize_t i = 0; i < n; ++i)
            if (buf[i] != pattern(seed, from + got + (size_t)i)) { fprintf(stderr, "mismatch at %zu\n", from + got + (size_t)i); abort(); }
        got += (size_t)n;
    }
    return got;
}
typedef struct bulk { gof_socket_t fd; } bulk;
static void *bulk_run(void *arg) { send_pattern(((bulk *)arg)->fd, 0, BULK_BYTES, 46); return NULL; }

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);   /* the line survives a failed check's abort */
    app_watch_sigpipe();
    x.stuck = go_channel_create(1); CHECK(x.stuck);
    world w;
    world_init(&w, NULL);
    world_up(&w);
    fipsd_ustack *st = w.st;
    fipsd_ustack_listener *l = fipsd_ustack_listen(st, &w.b.our, 0); CHECK(l);
    memcpy(x.a, w.a.our.bytes, 16); memcpy(x.b, w.b.our.bytes, 16);
    ustack_test_drop_out(seam, &x);
    atomic_store(&x.phase, ON);
    gof_socket_t c = fipsd_ustack_connect(st, &w.a.our, &w.b.our, fipsd_ustack_listener_port(l), WAIT_MS);
    CHECK(c != GOF_INVALID_SOCKET);
    gof_socket_t s = fipsd_ustack_accept(l, NULL, WAIT_MS); CHECK(s != GOF_INVALID_SOCKET);
    bound(c); bound(s);
    bulk b = {c};
    pthread_t t;
    CHECK(pthread_create(&t, NULL, bulk_run, &b) == 0);
    CHECK(read_pattern(s, 0, BULK_BYTES, 46, false) == BULK_BYTES);
    CHECK(pthread_join(t, NULL) == 0);

    const size_t tail_bytes = TAIL_SEGS * (size_t)atomic_load(&x.mss);
    CHECK(tail_bytes > 0 && tail_bytes <= USTACK_CHUNK);   /* one pump chunk */
    int sndbuf = (int)(4 * USTACK_CHUNK);   /* the whole tail fits: one write, one pump chunk */
    CHECK(setsockopt(c, SOL_SOCKET, SO_SNDBUF, (const void *)&sndbuf, sizeof sndbuf) == 0);
    atomic_store(&x.tail_bytes, (uint32_t)tail_bytes);
    fipsd_ustack_counters k0 = fipsd_ustack_counters_read(st);
    ustack_test_fail_fins(UINT_MAX);   /* every FIN the stack asks for stays pending */
    send_pattern(c, BULK_BYTES, tail_bytes, 46);
    CHECK(shutdown(c, SHUT_WR) == 0);
    void *v = NULL;
    GoSelectCase cases[] = {{GO_SELECT_RECEIVE, x.stuck, NULL, &v}};
    if (go_select_timeout(cases, 1, WAIT_MS).selected_case != 0 || !v) {
        fipsd_ustack_counters k = fipsd_ustack_counters_read(st);
        fprintf(stderr, "no stuck retransmission: tail all out %d, hole %s, ACKs at the hole dropped %u, counted %u; RTOs %llu\n",
                (int)atomic_load(&x.all_out), atomic_load(&x.lost) ? "made" : "not made", atomic_load(&x.acks_dropped),
                atomic_load(&x.hole_acks),
                (unsigned long long)(k.rtos - k0.rtos));
        CHECK(!"the duplicate ACKs that bring the fast retransmission behind the small window");
    }
    /* The retransmission waits behind the window for one of lwIP's fast
     * timer periods, which retries a pending FIN (a sleep: that timer is
     * the subject). */
    struct timespec nap = {0, (long)STUCK_MS * 1000000L};
    while (nanosleep(&nap, &nap) != 0 && errno == EINTR) {}
    ustack_test_fail_fins(0);          /* the FIN can be queued from now on */
    atomic_store(&x.phase, OPEN);      /* B's window is its own again */
    CHECK(write_all(s, (const uint8_t *)"!", 1) == 0);
    size_t tail = read_pattern(s, BULK_BYTES, 0, 46, true);
    uint8_t one = 0;
    CHECK(app_recv(c, &one, 1) == 1 && one == '!');
    CHECK(shutdown(s, SHUT_WR) == 0);
    CHECK(app_recv(c, &one, 1) == 0);
    fipsd_ustack_counters k1 = fipsd_ustack_counters_read(st);
    atomic_store(&x.phase, OFF);
    unsigned resent = atomic_load(&x.resent);
    printf("tail: B read %zu of %zu bytes before end of stream (segments of %u bytes); hole at segment %u resent %u time(s), %.3f s after the "
           "duplicate ACKs (%u ACKs dropped before the tail was out); FINs from A %u, %u not at the stream's end; "
           "FINs held %llu, RTOs %llu\n",
           tail, tail_bytes, atomic_load(&x.mss), LOSE_SEG, resent, resent ? x.resent_at - x.stuck_at : -1.0,
           atomic_load(&x.acks_dropped), atomic_load(&x.fins), atomic_load(&x.fins_misplaced),
           (unsigned long long)(k1.fins_held - k0.fins_held), (unsigned long long)(k1.rtos - k0.rtos));
    CHECK(atomic_load(&x.fins_misplaced) == 0);       /* never a FIN inside the stream */
    CHECK(tail == tail_bytes);                         /* the whole stream before its end */
    CHECK(atomic_load(&x.fins) >= 1);
    CHECK(resent >= 1 && x.resent_at - x.stuck_at >= STUCK_MS / 2000.0);   /* the retransmission did wait */
    CHECK(k1.fins_held - k0.fins_held == 1);
    CHECK(app_close(c) == 0 && app_close(s) == 0);
    ustack_test_drop_out(NULL, NULL);
    CHECK(app_sigpipes == 0);
    fipsd_ustack_listener_close(l);
    fipsd_runtime_shutdown(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
    world_destroy(&w);
    go_channel_unref(x.stuck);
    puts("ustack pending FIN behind a waiting retransmission: ok");
    return 0;
}
