/* Throughput and retransmissions of the userspace TCP stack (nostrc-n64iq.12):
 * two in-process nodes (ustack_harness.h), so every segment crosses both
 * shims, the sessions and the loopback mesh link. Not a ctest: a measuring
 * tool, built on demand (fipsd_ustack_perf).
 *   fipsd_ustack_perf [oneway|both|streams] [MiB] [runs]
 * oneway: A -> [B] one stream; both: A -> B and B -> A at once; streams: 16
 * concurrent A -> B streams sharing MiB. Each run prints Mbit/s (application
 * bytes over the time to the reader's end of stream), the stack's
 * retransmissions, segments held back by a full pipe (out_full), the shims'
 * parked hand-overs and refusals, and the datagrams lost between the shims
 * (forwarded by one, not delivered by the other: notices or host queue
 * full); then the medians. Each flow has its own listener, so a reader
 * accepts its own writer's connection (nostrc-s1dy6: with one listener for
 * all, an accept paired with whichever connection came first and a stalled
 * stream's time went to another reader), and its own pattern, which the
 * reader checks; streams also prints the fastest and slowest stream. An
 * unmeasured stream each way first brings the sessions up. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include <pthread.h>
#include <time.h>

#define MAXSTREAMS 16u
#define MAXRUNS 64u

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}
#define BLOCK 65536u   /* each stream's pattern repeats every BLOCK bytes */
typedef struct flow { fipsd_ustack *st; fipsd_ustack_listener *l; const tn *from, *to; size_t bytes; uint32_t seed; double done; } flow;
static void *send_run(void *arg)
{
    job *j = arg;
    static _Thread_local uint8_t buf[BLOCK];
    for (size_t i = 0; i < sizeof buf; ++i) buf[i] = pattern(j->seed, i);
    for (size_t off = 0; off < j->bytes; off += sizeof buf) {
        size_t n = j->bytes - off < sizeof buf ? j->bytes - off : sizeof buf;
        CHECK(write_all(j->fd, buf, n) == 0);
    }
    CHECK(shutdown(j->fd, SHUT_WR) == 0);
    return NULL;
}
static void *flow_run(void *arg)
{
    flow *f = arg;
    gof_socket_t c = fipsd_ustack_connect(f->st, &f->from->our, &f->to->our, fipsd_ustack_listener_port(f->l), WAIT_MS);
    CHECK(c != GOF_INVALID_SOCKET);
    gof_socket_t a = fipsd_ustack_accept(f->l, NULL, WAIT_MS); CHECK(a != GOF_INVALID_SOCKET);
    bound(c); bound(a);
    job j = {c, f->bytes, f->seed, 0};
    pthread_t t;
    CHECK(pthread_create(&t, NULL, send_run, &j) == 0);
    static _Thread_local uint8_t want[BLOCK], buf[BLOCK];
    for (size_t i = 0; i < sizeof want; ++i) want[i] = pattern(f->seed, i);
    size_t got = 0;
    for (;;) {
        ssize_t n = app_recv(a, buf, sizeof buf);
        if (n < 0 && app_errno() == EINTR) continue;
        CHECK(n >= 0);
        if (n == 0) break;
        for (size_t k = 0, at = got % BLOCK; k < (size_t)n;) {   /* this stream's bytes, in order */
            size_t span = (size_t)n - k < BLOCK - at ? (size_t)n - k : BLOCK - at;
            if (memcmp(buf + k, want + at, span)) { fprintf(stderr, "stream %u: wrong bytes near %zu\n", f->seed, got + k); abort(); }
            k += span; at = 0;
        }
        got += (size_t)n;
    }
    f->done = now_s();
    CHECK(got == f->bytes && pthread_join(t, NULL) == 0);
    CHECK(app_close(c) == 0 && app_close(a) == 0);
    return NULL;
}
static int cmp(const void *x, const void *y) { double a = *(const double *)x, b = *(const double *)y; return (a > b) - (a < b); }
static double median(double *v, unsigned n) { qsort(v, n, sizeof *v, cmp); return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2; }

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "oneway";
    size_t mib = argc > 2 ? (size_t)strtoul(argv[2], NULL, 10) : 32;
    unsigned runs = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 10) : 5;
    if (runs > MAXRUNS) runs = MAXRUNS;
    bool both = !strcmp(mode, "both"), many = !strcmp(mode, "streams");
    /* Experiments: FIPSD_PERF_PIPE_DEPTH, _HOST_QUEUE, _NOTICES, _COMMANDS. */
    const char *e;
    if ((e = getenv("FIPSD_PERF_PIPE_DEPTH"))) harness_pipe_depth = strtoul(e, NULL, 10);
    if ((e = getenv("FIPSD_PERF_HOST_QUEUE"))) harness_host_queue = strtoul(e, NULL, 10);
    if ((e = getenv("FIPSD_PERF_NOTICES"))) harness_notices = strtoul(e, NULL, 10);
    if ((e = getenv("FIPSD_PERF_COMMANDS"))) harness_commands = strtoul(e, NULL, 10);
    world w;
    world_init(&w, NULL);
    world_up(&w);
    tn a = w.a, b = w.b;
    unsigned nf = many ? MAXSTREAMS : both ? 2 : 1;
    fipsd_ustack_listener *l[MAXSTREAMS];
    for (unsigned i = 0; i < nf; ++i) { l[i] = fipsd_ustack_listen(w.st, both && i == 1 ? &a.our : &b.our, 0); CHECK(l[i]); }
    /* Unmeasured warm-up, one stream each way used: the sessions come up
     * before the runs, as a SYN sent before its session waits in the node's
     * bounded pending queue (16 at once lose some, and a 1 s SYN RTO). */
    for (unsigned i = 0; i < (both ? 2u : 1u); ++i) {
        flow warm = {w.st, l[i], i ? &b : &a, i ? &a : &b, 64u * 1024u, 99, 0};
        CHECK(flow_run(&warm) == NULL);
    }
    CHECK(fipsd_ustack_quiesce(w.st, WAIT_MS) == 0);
    double mbps[MAXRUNS], rex[MAXRUNS], full[MAXRUNS], refused[MAXRUNS], parked[MAXRUNS], lost[MAXRUNS];
    for (unsigned r = 0; r < runs; ++r) {
        fipsd_ustack_counters k0 = fipsd_ustack_counters_read(w.st);
        fipsd_ipv6_shim_counters sa0 = fipsd_ipv6_shim_counters_read(w.a.shim), sb0 = fipsd_ipv6_shim_counters_read(w.b.shim);
        flow f[MAXSTREAMS]; pthread_t t[MAXSTREAMS];
        size_t each = (mib << 20) / (many ? MAXSTREAMS : 1);
        double t0 = now_s();
        for (unsigned i = 0; i < nf; ++i) {
            bool back = both && i == 1;
            f[i] = (flow){w.st, l[i], back ? &b : &a, back ? &a : &b, each, i + 1, 0};
            CHECK(pthread_create(&t[i], NULL, flow_run, &f[i]) == 0);
        }
        double end = t0, first = 0;
        for (unsigned i = 0; i < nf; ++i) {
            CHECK(pthread_join(t[i], NULL) == 0);
            if (f[i].done > end) end = f[i].done;
            if (!first || f[i].done < first) first = f[i].done;
        }
        /* Counters once every FIN is acknowledged: segments still crossing at
         * the last end of stream are not losses. */
        CHECK(fipsd_ustack_quiesce(w.st, WAIT_MS) == 0);
        fipsd_ustack_counters k1 = fipsd_ustack_counters_read(w.st);
        fipsd_ipv6_shim_counters sa1 = fipsd_ipv6_shim_counters_read(w.a.shim), sb1 = fipsd_ipv6_shim_counters_read(w.b.shim);
        double total = (double)each * nf * 8.0;
        mbps[r] = total / (end - t0) / 1e6;
        rex[r] = (double)(k1.retransmits - k0.retransmits);
        full[r] = (double)(k1.out_full - k0.out_full);
        refused[r] = (double)(sa1.send_refused - sa0.send_refused + sb1.send_refused - sb0.send_refused);
        parked[r] = (double)(sa1.send_parked - sa0.send_parked + sb1.send_parked - sb0.send_parked);
        /* Delivered counts what reached the host queue; host_drops what it then dropped. */
        lost[r] = (double)(sa1.forwarded - sa0.forwarded + sb1.forwarded - sb0.forwarded) -
                  (double)(sa1.delivered - sa0.delivered + sb1.delivered - sb0.delivered) +
                  (double)(sa1.host_drops - sa0.host_drops + sb1.host_drops - sb0.host_drops);
        printf("run %u: %s %zu MiB: %.1f Mbit/s, %.2f s, retransmits %.0f, out_full %.0f, shim send_parked %.0f, "
               "send_refused %.0f, lost between shims %.0f, frames_out %llu",
               r + 1, mode, mib, mbps[r], end - t0, rex[r], full[r], parked[r], refused[r], lost[r],
               (unsigned long long)(k1.frames_out - k0.frames_out));
        if (nf > 1) printf(", streams done %.2f-%.2f s", first - t0, end - t0);
        printf("\n");
        fflush(stdout);
    }
    printf("median: %.1f Mbit/s, retransmits %.0f, out_full %.0f, shim send_parked %.0f, send_refused %.0f, "
           "lost between shims %.0f (%u runs)\n",
           median(mbps, runs), median(rex, runs), median(full, runs), median(parked, runs), median(refused, runs),
           median(lost, runs), runs);
    for (unsigned i = 0; i < nf; ++i) fipsd_ustack_listener_close(l[i]);
    fipsd_runtime_shutdown(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
    world_destroy(&w);
    return 0;
}
