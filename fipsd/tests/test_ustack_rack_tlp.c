/* A lost retransmission and a lost tail are resent without waiting for
 * lwIP's retransmission timeout (nostrc-w4ktp: RACK-TLP, RFC 8985, lighter).
 * Two in-process nodes (ustack_harness.h), one connection, A sending to B;
 * the drop seam loses A's segments by their order among the new ones:
 *  1. lost retransmission: segment LOSE of a fresh connection's
 *     BULK_BYTES, and the fast retransmission of it too. In slow start cwnd,
 *     not B's window, bounds the flight, so new data follows that
 *     retransmission (behind a full window only the probe could find it). The segments sent after that
 *     retransmission are SACKed, so it was lost: resent again (RACK), well
 *     before the RTO (lwIP's is 0.5 to 1 s past the last ACK that moved).
 *  2. lost last segment: the last of TAIL_SEGS. No duplicate ACK comes; a
 *     tail loss probe resends it a PTO after the last ACK (in-process: the
 *     stack's 200 ms floor, or 300 ms with one segment out, whose ACK may
 *     be a delayed one).
 *  3. lost last two: the probe resends the last; its SACK shows the one
 *     before it missing, which goes at once.
 * Each case: B reads every byte in order, no RTO, and the case's counter
 * moved. Every wait is bounded (ustack_app.h). */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include "ustack/internal.h"   /* ustack_test_drop_out */
#include <pthread.h>
#include <time.h>

#define BULK_BYTES (256u * 1024u)
#define LOSE 20u
#define TAIL_SEGS 8u
#define RESEND_BOUND_S 0.45   /* under lwIP's RTO, which is at least 0.5 s after the last ACK that moved */

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

#define MAX_LOSE 2
typedef struct path {
    uint8_t a[16], b[16];
    _Atomic bool on;
    /* set by the test while A sends nothing */
    _Atomic unsigned lose_n, lose_idx[MAX_LOSE];   /* new segments to lose, counted from case_base */
    _Atomic unsigned case_base;
    _Atomic bool lose_rexmit;                      /* the first retransmission of the first lost one too */
    /* the stack fiber's */
    bool started; uint16_t port; uint32_t next;
    _Atomic unsigned news, mss;
    uint32_t lost_seq[MAX_LOSE]; double lost_at[MAX_LOSE], last_resend_at[MAX_LOSE];
    _Atomic unsigned lost, resends[MAX_LOSE], rexmit_dropped, other_resends;
    double rexmit_dropped_at;
} path;
static path x;

static bool seam(void *user, uint8_t *p, size_t len, bool retransmission)
{
    path *q = user;
    if (!atomic_load(&q->on) || len < 60 || p[6] != 6 || memcmp(p + 8, q->a, 16)) return false;
    uint8_t *tcp = p + 40;
    size_t data = len - 40 - (size_t)(tcp[12] >> 4) * 4;
    if (!data) return false;
    uint32_t seq = be32(tcp + 4), end = seq + (uint32_t)data;
    if (!q->started) { q->started = true; q->port = be16(tcp); q->next = seq; }
    if (be16(tcp) != q->port) return false;
    double now = now_s();
    if ((int32_t)(seq - q->next) < 0 || retransmission) {
        unsigned lost = atomic_load(&q->lost);
        for (unsigned k = 0; k < lost; ++k) {
            if (seq != q->lost_seq[k]) continue;
            if (k == 0 && atomic_load(&q->lose_rexmit) && !atomic_load(&q->rexmit_dropped)) {
                q->rexmit_dropped_at = now; atomic_store(&q->rexmit_dropped, 1);
                return true;
            }
            q->last_resend_at[k] = now;
            atomic_fetch_add(&q->resends[k], 1);
            return false;
        }
        atomic_fetch_add(&q->other_resends, 1);
        return false;
    }
    q->next = end;
    if ((unsigned)data > atomic_load(&q->mss)) atomic_store(&q->mss, (unsigned)data);
    unsigned i = atomic_fetch_add(&q->news, 1) - atomic_load(&q->case_base);
    for (unsigned k = 0; k < atomic_load(&q->lose_n); ++k) {
        if (i != atomic_load(&q->lose_idx[k])) continue;
        unsigned n = atomic_load(&q->lost);
        q->lost_seq[n] = seq; q->lost_at[n] = now;
        atomic_store(&q->lost, n + 1);
        return true;
    }
    return false;
}

static uint32_t seed_at;
typedef struct send_job { gof_socket_t fd; size_t from, bytes; } send_job;
static void *send_run(void *arg)
{
    send_job *j = arg;
    uint8_t buf[16384];
    for (size_t off = j->from; off < j->from + j->bytes;) {
        size_t n = j->from + j->bytes - off < sizeof buf ? j->from + j->bytes - off : sizeof buf;
        for (size_t i = 0; i < n; ++i) buf[i] = pattern(seed_at, off + i);
        CHECK(write_all(j->fd, buf, n) == 0);
        off += n;
    }
    return NULL;
}
static void read_exact(gof_socket_t fd, size_t from, size_t bytes)
{
    uint8_t buf[16384];
    for (size_t got = 0; got < bytes;) {
        size_t want = bytes - got < sizeof buf ? bytes - got : sizeof buf;
        ssize_t n = app_recv(fd, buf, want);
        if (n < 0 && app_errno() == EINTR) continue;
        CHECK(n > 0);
        for (ssize_t i = 0; i < n; ++i) CHECK(buf[i] == pattern(seed_at, from + got + (size_t)i));
        got += (size_t)n;
    }
}

typedef struct outcome { double resend_after[MAX_LOSE]; unsigned resends[MAX_LOSE]; fipsd_ustack_counters d; } outcome;
/* One case: `bytes` from `*at` (A sends while B reads), losing the case's
 * new segments idx[0..n), and the first one's first retransmission too if
 * asked. Waits until B has read it all and A has its ACK. */
static outcome run_case(fipsd_ustack *st, gof_socket_t c, gof_socket_t s, size_t *at, size_t bytes,
                        const unsigned *idx, unsigned n, bool lose_rexmit)
{
    atomic_store(&x.lost, 0); atomic_store(&x.rexmit_dropped, 0); atomic_store(&x.other_resends, 0);
    for (unsigned k = 0; k < MAX_LOSE; ++k) atomic_store(&x.resends[k], 0);
    for (unsigned k = 0; k < n; ++k) atomic_store(&x.lose_idx[k], idx[k]);
    atomic_store(&x.lose_rexmit, lose_rexmit);
    atomic_store(&x.case_base, atomic_load(&x.news));
    atomic_store(&x.lose_n, n);
    fipsd_ustack_counters k0 = fipsd_ustack_counters_read(st);
    send_job j = {c, *at, bytes};
    pthread_t t;
    CHECK(pthread_create(&t, NULL, send_run, &j) == 0);
    read_exact(s, *at, bytes);
    CHECK(pthread_join(t, NULL) == 0);
    *at += bytes;
    /* A's side of it is done once B's reply, sent after everything was
     * read, comes back after the ACKs. */
    CHECK(write_all(s, (const uint8_t *)"!", 1) == 0);
    uint8_t one = 0;
    CHECK(app_recv(c, &one, 1) == 1 && one == '!');
    atomic_store(&x.lose_n, 0);
    outcome o = {0};
    fipsd_ustack_counters k1 = fipsd_ustack_counters_read(st);
#define USTACK_DELTA(name) o.d.name = k1.name - k0.name;
    USTACK_COUNTERS(USTACK_DELTA)
#undef USTACK_DELTA
    for (unsigned k = 0; k < n; ++k) {
        o.resends[k] = atomic_load(&x.resends[k]);
        double from = k == 0 && lose_rexmit ? x.rexmit_dropped_at : x.lost_at[k];
        o.resend_after[k] = o.resends[k] ? x.last_resend_at[k] - from : -1.0;
    }
    CHECK(atomic_load(&x.lost) == n);
    CHECK(!lose_rexmit || atomic_load(&x.rexmit_dropped) == 1);
    return o;
}
static void report(const char *name, const outcome *o, unsigned n)
{
    printf("%s: resent", name);
    for (unsigned k = 0; k < n; ++k) printf(" %u time(s) %.3f s after the loss;", o->resends[k], o->resend_after[k]);
    printf(" retransmits %llu, tail loss probes %llu, lost retransmissions %llu, RTOs %llu, D-SACKs %llu, other resends %u\n",
           (unsigned long long)o->d.retransmits, (unsigned long long)o->d.tlps, (unsigned long long)o->d.lost_retransmits,
           (unsigned long long)o->d.rtos, (unsigned long long)o->d.dsacks, atomic_load(&x.other_resends));
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);   /* the lines survive a failed check's abort */
    app_watch_sigpipe();
    seed_at = 85;
    world w;
    world_init(&w, NULL);
    world_up(&w);
    fipsd_ustack *st = w.st;
    fipsd_ustack_listener *l = fipsd_ustack_listen(st, &w.b.our, 0); CHECK(l);
    memcpy(x.a, w.a.our.bytes, 16); memcpy(x.b, w.b.our.bytes, 16);
    ustack_test_drop_out(seam, &x);
    atomic_store(&x.on, true);
    gof_socket_t c = fipsd_ustack_connect(st, &w.a.our, &w.b.our, fipsd_ustack_listener_port(l), WAIT_MS);
    CHECK(c != GOF_INVALID_SOCKET);
    gof_socket_t s = fipsd_ustack_accept(l, NULL, WAIT_MS); CHECK(s != GOF_INVALID_SOCKET);
    bound(c); bound(s);
    size_t at = 0;
    const unsigned lose1[] = {LOSE};
    outcome o1 = run_case(st, c, s, &at, BULK_BYTES, lose1, 1, true);
    report("lost retransmission", &o1, 1);
    size_t mss = atomic_load(&x.mss);
    CHECK(mss > 0 && TAIL_SEGS * mss <= 16384);   /* a tail is one pump chunk (USTACK_CHUNK) */
    const unsigned lose2[] = {TAIL_SEGS - 1};
    outcome o2 = run_case(st, c, s, &at, TAIL_SEGS * mss, lose2, 1, false);
    report("lost last segment", &o2, 1);
    const unsigned lose3[] = {TAIL_SEGS - 2, TAIL_SEGS - 1};
    outcome o3 = run_case(st, c, s, &at, TAIL_SEGS * mss, lose3, 2, false);
    report("lost last two segments", &o3, 2);

    CHECK(o1.d.rtos == 0 && o1.d.lost_retransmits >= 1 && o1.d.tlps == 0 && o1.resends[0] >= 1 && o1.resend_after[0] < RESEND_BOUND_S);
    CHECK(o2.d.rtos == 0 && o2.d.tlps >= 1 && o2.resends[0] >= 1 && o2.resend_after[0] < RESEND_BOUND_S);
    CHECK(o3.d.rtos == 0 && o3.d.tlps >= 1 && o3.resends[0] >= 1 && o3.resends[1] >= 1 &&
          o3.resend_after[0] < RESEND_BOUND_S && o3.resend_after[1] < RESEND_BOUND_S);

    atomic_store(&x.on, false);
    ustack_test_drop_out(NULL, NULL);
    CHECK(shutdown(c, SHUT_WR) == 0);
    uint8_t one = 0;
    CHECK(app_recv(s, &one, 1) == 0);
    CHECK(app_close(c) == 0 && app_close(s) == 0);
    CHECK(app_sigpipes == 0);
    fipsd_ustack_listener_close(l);
    fipsd_runtime_shutdown(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
    world_destroy(&w);
    puts("ustack lost retransmission and lost tail, recovered without the RTO: ok");
    return 0;
}
