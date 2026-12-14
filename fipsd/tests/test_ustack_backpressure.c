/* A full packet pipe is back-pressure for the userspace TCP stack, not loss
 * (nostrc-rm89s, over nostrc-c65a5's parking shim): two in-process nodes
 * (ustack_harness.h) with four-slot pipes and one-slot node mailboxes, and
 * streams both ways at once, so the pipes and mailboxes are full most of the
 * time in both directions. lwIP gets ERR_MEM for a segment the pipe refuses,
 * keeps it unsent and sends it when the pipe's writable wake comes. Every
 * byte arrives in order, the pipes were met full, nothing was refused by a
 * shim, and the stack retransmitted nothing (a refused segment dropped
 * instead waits out an RTO: hundreds here). That includes the last ACK of a
 * connection entering TIME_WAIT, which a full pipe refused and nothing sent
 * again until the peer's FIN came back after its RTO (nostrc-sluuo), and the
 * SYNs, which the count took for retransmissions. Ends
 * with the graceful drain, so a stall anywhere fails the bounded waits. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include "ustack/internal.h"   /* ustack_test_drop_out: counts retransmissions by kind, drops nothing */
#include <pthread.h>
#include <time.h>

#define PER_DIRECTION 4u
#define STREAM_BYTES (1024u * 1024u)

typedef struct flow { fipsd_ustack *st; fipsd_ustack_listener *l; const tn *from, *to; uint32_t seed; double connect_s; } flow;
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
/* What a retransmission was, should one happen (nostrc-xxptg): the stack fiber's seam. */
static _Atomic unsigned rx_syn, rx_fin, rx_data;
static bool count_rexmits(void *user, uint8_t *p, size_t len, bool retransmission)
{
    (void)user;
    if (!retransmission || len < 60 || p[6] != 6) return false;
    const uint8_t *tcp = p + 40;
    size_t data = len - 40 - (size_t)(tcp[12] >> 4) * 4;
    if (tcp[13] & 0x02) atomic_fetch_add(&rx_syn, 1);
    else if (!data) atomic_fetch_add(&rx_fin, 1);
    else atomic_fetch_add(&rx_data, 1);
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
static void *flow_run(void *arg)
{
    flow *f = arg;
    double t0 = now_s();
    gof_socket_t c = fipsd_ustack_connect(f->st, &f->from->our, &f->to->our, fipsd_ustack_listener_port(f->l), WAIT_MS);
    CHECK(c != GOF_INVALID_SOCKET);
    f->connect_s = now_s() - t0;
    gof_socket_t a = fipsd_ustack_accept(f->l, NULL, WAIT_MS); CHECK(a != GOF_INVALID_SOCKET);
    bound(c); bound(a);
    job j = {c, STREAM_BYTES, f->seed, 0};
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
            if (buf[i] != pattern(f->seed, got + (size_t)i)) { fprintf(stderr, "mismatch at %zu\n", got + (size_t)i); abort(); }
        got += (size_t)n;
    }
    CHECK(got == STREAM_BYTES && pthread_join(t, NULL) == 0);
    CHECK(app_close(c) == 0 && app_close(a) == 0);
    return NULL;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);   /* the counts survive a failed check's abort (nostrc-xxptg) */
    harness_pipe_depth = 4; harness_commands = 1;
    world w;
    world_init(&w, NULL);
    world_up(&w);
    /* One listener per stream: an accept pairs with whichever connection came first. */
    fipsd_ustack_listener *lb = fipsd_ustack_listen(w.st, &w.b.our, 0), *l[2 * PER_DIRECTION];
    CHECK(lb);
    for (unsigned i = 0; i < 2 * PER_DIRECTION; ++i) { l[i] = fipsd_ustack_listen(w.st, i % 2 ? &w.a.our : &w.b.our, 0); CHECK(l[i]); }
    ustack_test_drop_out(count_rexmits, NULL);
    fipsd_ustack_counters k0 = fipsd_ustack_counters_read(w.st);
    /* One stream first: the sessions come up before the streams, as a SYN
     * sent before its session waits in the node's bounded pending queue. */
    flow warm = {w.st, lb, &w.a, &w.b, 99, 0};
    CHECK(flow_run(&warm) == NULL);
    fipsd_ustack_counters k1 = fipsd_ustack_counters_read(w.st);
    fipsd_ipv6_shim_counters sa0 = fipsd_ipv6_shim_counters_read(w.a.shim), sb0 = fipsd_ipv6_shim_counters_read(w.b.shim);
    flow f[2 * PER_DIRECTION]; pthread_t t[2 * PER_DIRECTION];
    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
    for (unsigned i = 0; i < 2 * PER_DIRECTION; ++i) {
        bool back = i % 2;
        f[i] = (flow){w.st, l[i], back ? &w.b : &w.a, back ? &w.a : &w.b, i + 1, 0};
        CHECK(pthread_create(&t[i], NULL, flow_run, &f[i]) == 0);
    }
    for (unsigned i = 0; i < 2 * PER_DIRECTION; ++i) CHECK(pthread_join(t[i], NULL) == 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    fipsd_ustack_counters k2 = fipsd_ustack_counters_read(w.st);
    fipsd_ipv6_shim_counters sa = fipsd_ipv6_shim_counters_read(w.a.shim), sb = fipsd_ipv6_shim_counters_read(w.b.shim);
    double secs = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    uint64_t rex = k2.retransmits - k1.retransmits, full = k2.out_full - k1.out_full;
    double slowest = 0;
    for (unsigned i = 0; i < 2 * PER_DIRECTION; ++i) if (f[i].connect_s > slowest) slowest = f[i].connect_s;
    printf("%u streams each way, %u KiB each, through 4-slot pipes and 1-slot mailboxes: %.2f s (%.1f Mbit/s), "
           "out_full %llu, retransmits %llu (warm-up stream %llu), shim parked %llu, refused %llu\n",
           PER_DIRECTION, STREAM_BYTES / 1024, secs, 2.0 * PER_DIRECTION * STREAM_BYTES * 8 / secs / 1e6,
           (unsigned long long)full, (unsigned long long)rex, (unsigned long long)(k1.retransmits - k0.retransmits),
           (unsigned long long)(sa.send_parked - sa0.send_parked + sb.send_parked - sb0.send_parked),
           (unsigned long long)(sa.send_refused + sb.send_refused));
    /* What any retransmission was: an RTO, a probe, a fast retransmission, in the warm-up or the streams. */
    printf("streams: rtos %llu tlps %llu lost_retransmits %llu partial_acks %llu dsacks %llu reorder_undos %llu oow_acks %llu; "
           "warm-up: rtos %llu tlps %llu; retransmitted SYNs %u, bare FINs %u, data %u; connects: warm-up %.3f s, slowest stream %.3f s\n",
           (unsigned long long)(k2.rtos - k1.rtos), (unsigned long long)(k2.tlps - k1.tlps),
           (unsigned long long)(k2.lost_retransmits - k1.lost_retransmits), (unsigned long long)(k2.partial_acks - k1.partial_acks),
           (unsigned long long)(k2.dsacks - k1.dsacks), (unsigned long long)(k2.reorder_undos - k1.reorder_undos),
           (unsigned long long)(k2.oow_acks - k1.oow_acks), (unsigned long long)(k1.rtos - k0.rtos), (unsigned long long)(k1.tlps - k0.tlps),
           atomic_load(&rx_syn), atomic_load(&rx_fin), atomic_load(&rx_data), warm.connect_s, slowest);
    CHECK(full > 0);                                       /* the pipes were met full */
    CHECK(sa.send_refused == 0 && sb.send_refused == 0);   /* the shims never dropped */
    CHECK(k2.out_closed == k0.out_closed && k2.out_errors == k0.out_errors);
    CHECK(rex == 0 && k1.retransmits == k0.retransmits);
    ustack_test_drop_out(NULL, NULL);
    for (unsigned i = 0; i < 2 * PER_DIRECTION; ++i) fipsd_ustack_listener_close(l[i]);
    fipsd_ustack_listener_close(lb);
    fipsd_runtime_drain(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
    world_destroy(&w);
    puts("ustack back-pressure through full pipes, both directions: ok");
    return 0;
}
