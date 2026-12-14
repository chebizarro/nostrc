/* Reordering without loss (nostrc-ywdqs). Two in-process nodes
 * (ustack_harness.h); the stack's hold seam (ustack_test_hold_out) makes the
 * path between them reorder: REORDERS new data segments of one stream, every
 * PERIOD-th from the FIRST, each arrive behind the DISPLACE packets sent after
 * it. Nothing is lost. Reno's three duplicate ACKs took each for a loss: a
 * fast retransmit of a segment that was only overtaken, cwnd halved, and
 * NewReno resending on every partial ACK of the recovery that followed (base:
 * 168-199 retransmissions for 149 such segments). With SACK and the stack's
 * reordering tolerance (stack.c, Reordering): the receiver reports each
 * needless retransmission as a D-SACK (RFC 2883), the sender undoes the
 * recovery (RFC 3708) and raises its duplicate ACK threshold past the
 * displacement, so after the first few reorders nothing is retransmitted;
 * partial ACKs with nothing SACKed above them resend nothing.
 * The threshold must not cost loss recovery: later in the same stream, after
 * the reordering, one segment is lost; it is sent again once, by fast
 * retransmit within LOSS_BOUND_S of its loss (the RTO is at least 1 s).
 * Every wait is bounded (ustack_app.h); no sleeps, no polling. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include "ustack/internal.h"   /* ustack_test_hold_out, ustack_test_drop_out */
#include <pthread.h>
#include <time.h>

#define STREAM_BYTES (4u * 1024u * 1024u)
#define FIRST 100u          /* new data segments, counted from the stream's first */
#define PERIOD 24u
#define REORDERS 60u
#define DISPLACE 6u
#define LEARNED 10u         /* reorders after which none may be retransmitted */
#define REXMIT_BOUND 8u     /* every retransmission of the reordering, all of them needless */
#define LOSS_AT 2000u
#define LOSS_BOUND_S 0.5

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

typedef struct path {
    uint8_t from[16];
    bool started; uint32_t next;   /* the sequence number after the highest sent */
    unsigned segments;             /* new data segments seen */
    unsigned index;                /* the one the drop seam just saw, for the hold seam; -1u: none */
    uint32_t lost_seq; double lost_at, resent_at;
    _Atomic unsigned held, resent, resent_late, lost, lost_resent;
} path;
/* Both seams run on the stack fiber, drop first: it numbers A's new data
 * segments, loses LOSS_AT and counts retransmissions; hold reorders. */
static bool drop(void *user, uint8_t *p, size_t len, bool retransmission)
{
    path *x = user;
    x->index = -1u;
    if (len < 60 || p[6] != 6 || memcmp(p + 8, x->from, 16)) return false;
    size_t data = len - 40 - (size_t)(p[52] >> 4) * 4;
    if (!data) return false;
    uint32_t seq = be32(p + 44), end = seq + (uint32_t)data;
    if (retransmission) {
        if (atomic_load(&x->lost) && seq == x->lost_seq) {
            if (!atomic_fetch_add(&x->lost_resent, 1)) x->resent_at = now_s();
        } else {
            atomic_fetch_add(&x->resent, 1);
            if (atomic_load(&x->held) > LEARNED) atomic_fetch_add(&x->resent_late, 1);
        }
        return false;
    }
    if (x->started && (int32_t)(seq - x->next) < 0) return false;   /* a new segment a full pipe refused, again */
    x->started = true; x->next = end;
    unsigned i = x->segments++;
    if (i == LOSS_AT) { x->lost_seq = seq; x->lost_at = now_s(); atomic_store(&x->lost, 1); return true; }
    x->index = i;
    return false;
}
static unsigned hold(void *user, const uint8_t *p, size_t len, bool retransmission)
{
    (void)p; (void)len; (void)retransmission;
    path *x = user;
    unsigned i = x->index;
    if (i == -1u || i < FIRST || (i - FIRST) % PERIOD || (i - FIRST) / PERIOD >= REORDERS) return 0;
    atomic_fetch_add(&x->held, 1);
    return DISPLACE;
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
    setvbuf(stdout, NULL, _IONBF, 0);   /* the line survives a failed check's abort */
    world w;
    world_init(&w, NULL);
    static path x;
    world_up(&w);
    memcpy(x.from, w.a.our.bytes, 16);
    fipsd_ustack_listener *l = fipsd_ustack_listen(w.st, &w.b.our, 0); CHECK(l);
    transfer(&w, l, 64 * 1024, 7);   /* sessions up */
    fipsd_ustack_counters k0 = fipsd_ustack_counters_read(w.st);
    uint64_t expired0 = ustack_test_hold_expired();
    ustack_test_drop_out(drop, &x);
    ustack_test_hold_out(hold, &x);
    double t0 = now_s();
    transfer(&w, l, STREAM_BYTES, 9);
    double t1 = now_s();
    ustack_test_hold_out(NULL, NULL);
    ustack_test_drop_out(NULL, NULL);
    fipsd_ustack_counters k1 = fipsd_ustack_counters_read(w.st);
    uint64_t expired = ustack_test_hold_expired() - expired0;
    unsigned held = atomic_load(&x.held), resent = atomic_load(&x.resent), resent_late = atomic_load(&x.resent_late);
    unsigned lost_resent = atomic_load(&x.lost_resent);
    printf("%u KiB, %u segments each overtaken by %u: resent %u (%u after the first %u), D-SACKs %llu, recoveries undone %llu, "
           "partial ACKs %llu (%llu resent nothing); then a loss resent %u time(s) after %.3f s; holds expired %llu, %.3f s; "
           "tail loss probes %llu, lost retransmissions %llu, RTOs %llu\n",
           STREAM_BYTES / 1024, held, DISPLACE, resent, resent_late, LEARNED,
           (unsigned long long)(k1.dsacks - k0.dsacks), (unsigned long long)(k1.reorder_undos - k0.reorder_undos),
           (unsigned long long)(k1.partial_acks - k0.partial_acks), (unsigned long long)(k1.partial_held - k0.partial_held),
           lost_resent, lost_resent ? x.resent_at - x.lost_at : -1.0,
           (unsigned long long)expired, t1 - t0, (unsigned long long)(k1.tlps - k0.tlps),
           (unsigned long long)(k1.lost_retransmits - k0.lost_retransmits), (unsigned long long)(k1.rtos - k0.rtos));
    CHECK(held == REORDERS && expired == 0);              /* each overtaken by DISPLACE, not released by the bound */
    CHECK(resent <= REXMIT_BOUND);                        /* Reno: at least one per reorder */
    CHECK(resent_late == 0);                              /* the threshold was learned */
    CHECK(k1.reorder_undos > k0.reorder_undos && k1.dsacks > k0.dsacks);
    CHECK(atomic_load(&x.lost) == 1 && lost_resent == 1);
    CHECK(x.resent_at - x.lost_at < LOSS_BOUND_S);        /* fast retransmit, not the RTO */
    CHECK(k1.retransmits - k0.retransmits == resent + 1u); /* the stack counts the same */
    fipsd_ustack_listener_close(l);
    fipsd_runtime_drain(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
    world_destroy(&w);
    puts("ustack reordering tolerance: ok");
    return 0;
}
