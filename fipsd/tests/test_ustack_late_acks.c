/* ACKs that come later than the tail loss probe's floor raise the RTT
 * estimate, and the probes stop (nostrc-99vl0). Two in-process nodes
 * (ustack_harness.h), one connection, A sending to B. After a warm-up that
 * leaves SRTT at in-process speed (a few ms), the hold seam keeps every pure
 * ACK B sends until it has waited USTACK_HOLD_MAX_MS (200 ms, the PTO's
 * floor), so A's ACKs come in batches 200 ms or more late, as a starved
 * fiber or a congested pipe delivered them in the stress runs that failed
 * FipsdUstackTest. Nothing is lost: every probe is needless (each comes back
 * as a D-SACK).
 * Before the fix each retransmission, the probe included, threw away every
 * send time A was keeping, so the late ACKs that should have raised SRTT gave
 * no sample; SRTT stayed at the warm-up's, the PTO at its floor, and each
 * silence of A's (its window out, the ACKs held) drew the next probe: one
 * per batch. Now a resend voids only the segments it covers, the ACKs for the
 * rest are timed, the PTO grows past the delay, and the probes stop after
 * the first batch or two. B reads every byte in order, with no RTO.
 * Every wait is bounded (ustack_app.h). */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include "ustack/internal.h"   /* ustack_test_hold_out */
#include <pthread.h>
#include <time.h>

#define WARM_BYTES (64u * 1024u)
#define LATE_BYTES (1024u * 1024u)
#define LATE_TLPS 3u            /* the first batches', before SRTT has caught up */

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }

typedef struct path { uint8_t b[16]; _Atomic bool on; _Atomic unsigned held; } path;
static path x;
/* Every pure ACK from B, while on: held until it times out (the seam's
 * bound). B's reply, which carries data, goes at once: held, it would draw
 * B's own probe where the seam's release is coarse (Windows), and its ACK
 * field shows A's flight all acknowledged. */
static unsigned hold(void *user, const uint8_t *p, size_t len, bool retransmission)
{
    path *q = user;
    (void)retransmission;
    if (!atomic_load(&q->on) || len < 60 || p[6] != 6 || memcmp(p + 8, q->b, 16)) return 0;
    if (len != 40u + (size_t)(p[40 + 12] >> 4) * 4u) return 0;
    atomic_fetch_add(&q->held, 1);
    return 1u << 30;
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
/* `bytes` from `*at`, A sending while B reads; done once B's reply, sent
 * after everything was read, comes back behind the ACKs. */
static fipsd_ustack_counters run(fipsd_ustack *st, gof_socket_t c, gof_socket_t s, size_t *at, size_t bytes)
{
    fipsd_ustack_counters k0 = fipsd_ustack_counters_read(st);
    send_job j = {c, *at, bytes};
    pthread_t t;
    CHECK(pthread_create(&t, NULL, send_run, &j) == 0);
    read_exact(s, *at, bytes);
    CHECK(pthread_join(t, NULL) == 0);
    *at += bytes;
    CHECK(write_all(s, (const uint8_t *)"!", 1) == 0);
    uint8_t one = 0;
    CHECK(app_recv(c, &one, 1) == 1 && one == '!');
    fipsd_ustack_counters k1 = fipsd_ustack_counters_read(st), d;
#define USTACK_DELTA(name) d.name = k1.name - k0.name;
    USTACK_COUNTERS(USTACK_DELTA)
#undef USTACK_DELTA
    return d;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);   /* the lines survive a failed check's abort */
    app_watch_sigpipe();
    seed_at = 99;
    world w;
    world_init(&w, NULL);
    ustack_test_hold_out(hold, &x);
    world_up(&w);
    memcpy(x.b, w.b.our.bytes, 16);   /* B's address, known once it is up */
    fipsd_ustack *st = w.st;
    fipsd_ustack_listener *l = fipsd_ustack_listen(st, &w.b.our, 0); CHECK(l);
    gof_socket_t c = fipsd_ustack_connect(st, &w.a.our, &w.b.our, fipsd_ustack_listener_port(l), WAIT_MS);
    CHECK(c != GOF_INVALID_SOCKET);
    gof_socket_t s = fipsd_ustack_accept(l, NULL, WAIT_MS); CHECK(s != GOF_INVALID_SOCKET);
    bound(c); bound(s);
    size_t at = 0;
    fipsd_ustack_counters warm = run(st, c, s, &at, WARM_BYTES);
    printf("warm-up: %u bytes, retransmits %llu, tail loss probes %llu\n", WARM_BYTES,
           (unsigned long long)warm.retransmits, (unsigned long long)warm.tlps);
    uint64_t expired0 = ustack_test_hold_expired();
    atomic_store(&x.on, true);
    double t0 = now_s();
    fipsd_ustack_counters late = run(st, c, s, &at, LATE_BYTES);
    double took = now_s() - t0;
    atomic_store(&x.on, false);
    uint64_t batches = ustack_test_hold_expired() - expired0;
    printf("late ACKs: %u bytes in %.2f s, %u ACKs of B's held in %llu batches of 200 ms or more; "
           "retransmits %llu, tail loss probes %llu (bound %u), D-SACKs %llu, RTOs %llu\n",
           LATE_BYTES, took, atomic_load(&x.held), (unsigned long long)batches,
           (unsigned long long)late.retransmits, (unsigned long long)late.tlps, LATE_TLPS,
           (unsigned long long)late.dsacks, (unsigned long long)late.rtos);
    CHECK(batches >= 5);   /* the ACKs really were late, many times over */
    CHECK(late.rtos == 0 && late.tlps <= LATE_TLPS);

    ustack_test_hold_out(NULL, NULL);
    CHECK(shutdown(c, SHUT_WR) == 0);
    uint8_t one = 0;
    CHECK(app_recv(s, &one, 1) == 0);
    CHECK(app_close(c) == 0 && app_close(s) == 0);
    CHECK(app_sigpipes == 0);
    fipsd_ustack_listener_close(l);
    fipsd_runtime_shutdown(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
    world_destroy(&w);
    puts("ustack ACKs later than the probe's floor: SRTT caught up and the probes stopped: ok");
    return 0;
}
