/* One stream, two embedded endpoints, one writer. POSIX-only, not a CTest.
 * Usage: fipsd_ustack_queue_{on,off} PATH_MBIT RTT_MS LOSS_PCT BULK_MBIT SEED
 * BULK_MBIT: 0 means small-only; 'sat' means write whenever possible. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include "perf_ustack_queue.h"
#include <limits.h>
#include <pthread.h>

#define SMALL 200u
#define BULK 1200u
#define PERIOD 20000u
#define WARM 1000000u
#define RUN 5000000u
#define NSMALL (RUN / PERIOD)

typedef struct {
    uint64_t offset, due, received;
} small_result;
typedef struct {
    gof_socket_t fd;
    uint64_t start, bulk_good, bytes;
    small_result small[NSMALL];
} receiver;

static void wait_until(uint64_t due)
{
    for (;;) {
        uint64_t now = queue_now();
        if (now >= due) return;
        uint64_t us = due - now;
        struct timespec ts = {(time_t)(us / 1000000), (long)(us % 1000000) * 1000};
        CHECK(nanosleep(&ts, NULL) == 0 || errno == EINTR);
    }
}

static bool read_exact(gof_socket_t fd, uint8_t *bytes, size_t len)
{
    for (size_t at = 0; at < len;) {
        ssize_t n = app_recv(fd, bytes + at, len - at);
        if (n < 0 && app_errno() == EINTR) continue;
        CHECK(n >= 0);
        if (!n) { CHECK(at == 0); return false; }
        at += (size_t)n;
    }
    return true;
}

static void *receive_records(void *arg)
{
    receiver *r = arg;
    uint8_t buf[BULK];
    unsigned index = 0;
    while (read_exact(r->fd, buf, 1)) {
        CHECK(buf[0] == 's' || buf[0] == 'b');
        size_t len = buf[0] == 's' ? SMALL : BULK;
        CHECK(read_exact(r->fd, buf + 1, len - 1));
        uint64_t now = queue_now();
        r->bytes += len;
        if (len == SMALL) {
            uint64_t due;
            memcpy(&due, buf + 1, sizeof due);
            CHECK(index < NSMALL && due == r->start + (uint64_t)index * PERIOD);
            r->small[index++] = (small_result){r->bytes, due, now};
        } else if (now >= r->start + WARM && now < r->start + RUN) {
            r->bulk_good += len;
        }
        for (size_t i = 1 + (len == SMALL ? sizeof(uint64_t) : 0); i < len; ++i)
            CHECK(buf[i] == pattern((uint32_t)len, i));
    }
    CHECK(index == NSMALL);
    return NULL;
}

static uint64_t send_records(gof_socket_t fd, uint64_t start, unsigned bulk_mbps)
{
    uint8_t bulk[BULK], small[SMALL];
    for (size_t i = 1; i < BULK; ++i) bulk[i] = pattern(BULK, i);
    for (size_t i = 1; i < SMALL; ++i) small[i] = pattern(SMALL, i);
    bulk[0] = 'b'; small[0] = 's';
    uint64_t bytes = 0, next_bulk = start, end = start + RUN;
    uint64_t spacing = bulk_mbps == UINT_MAX || bulk_mbps == 0 ? 0 : BULK * 8 / bulk_mbps;
    for (uint64_t due = start;;) {
        uint64_t now = queue_now();
        bool bulk_due = bulk_mbps && now < end && next_bulk < end;
        if (due == end && !bulk_due) break;
        if (due < end && now >= due) {
            memcpy(small + 1, &due, sizeof due);
            CHECK(write_all(fd, small, sizeof small) == 0);
            bytes += SMALL;
            due += PERIOD;
        } else if (bulk_due && now >= next_bulk) {
            CHECK(write_all(fd, bulk, sizeof bulk) == 0);
            bytes += BULK;
            /* Maintain phase under small scheduling jitter. Never accumulate
             * more than one record of send credit while blocked or descheduled. */
            next_bulk += spacing;
            if (next_bulk < now) next_bulk = now + spacing;
        } else {
            wait_until(bulk_due && next_bulk < due ? next_bulk : due);
        }
    }
    CHECK(shutdown(fd, SHUT_WR) == 0);
    return bytes;
}

static uint64_t crossed(const queue_trace *t, uint64_t offset)
{
    size_t lo = 0, hi = t->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (t->v[mid].end < offset) lo = mid + 1; else hi = mid;
    }
    CHECK(lo < t->n);
    return t->v[lo].us;
}
static int compare(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static void quantiles(const char *label, uint64_t *v, size_t n, bool latency)
{
    if (!n) { printf(",%s=NA", label); return; }
    qsort(v, n, sizeof *v, compare);
    printf(",%s=%llu/%llu", label, (unsigned long long)v[(n * 50 + 99) / 100 - 1],
           (unsigned long long)v[(n * 95 + 99) / 100 - 1]);
    if (latency) printf("/%llu", (unsigned long long)v[(n * 99 + 99) / 100 - 1]);
    printf("/%llu", (unsigned long long)v[n - 1]);
}
static void report(const receiver *r)
{
    uint64_t total[NSMALL], before[NSMALL], bridge[NSMALL], lwip[NSMALL], internal[NSMALL], after[NSMALL];
    size_t n = 0;
    for (size_t i = WARM / PERIOD; i < NSMALL; ++i) {
        const small_result *s = &r->small[i];
        uint64_t taken = crossed(&queue_taken, s->offset), copied = crossed(&queue_copied, s->offset);
        uint64_t sent = crossed(&queue_sent, s->offset);
        CHECK(s->due <= taken && taken <= copied && copied <= sent && sent <= s->received);
        total[n] = s->received - s->due;
        before[n] = taken - s->due;
        bridge[n] = copied - taken;
        lwip[n] = sent - copied;
        internal[n] = sent - taken;
        after[n++] = s->received - sent;
    }
    printf("bulk_mbps=%.3f,small=%zu", (double)r->bulk_good * 8 / (RUN - WARM), n);
    quantiles("total_us", total, n, true);
    quantiles("pre_us", before, n, true);
    quantiles("bridge_us", bridge, n, true);
    quantiles("lwip_us", lwip, n, true);
    quantiles("internal_us", internal, n, true);
    quantiles("post_us", after, n, true);
    uint64_t *v = malloc(queue_sample_count * sizeof *v);
    CHECK(v);
    const char *labels[Q_STAGES] = {"socket_partial", "bridge", "unsent", "unacked", "rx_bridge", "rx_ooseq",
                                    "internal", "messages", "credits"};
    for (size_t stage = 0; stage < Q_STAGES; ++stage) {
        n = 0;
        for (size_t i = 0; i < queue_sample_count; ++i) {
            const queue_occupancy *s = &queue_samples[i];
            if (s->us >= r->start + WARM && s->us < r->start + RUN && s->bytes[stage] >= 0)
                v[n++] = (uint64_t)s->bytes[stage];
        }
        if (stage != Q_SOCKET) CHECK(n > 0);
        quantiles(labels[stage], v, n, false);
        if (stage == Q_SOCKET) printf(",socket_samples=%zu", n);
    }
    printf(",samples=%zu,packets=%u,drops=%u,link_peak=%u,link_late_us=%llu\n", n, queue_data_packets,
           queue_drops, queue_peak_packets, (unsigned long long)queue_wake_late_us);
    free(v);
}
static unsigned number(const char *arg, unsigned min, unsigned max)
{
    char *end;
    unsigned long n = strtoul(arg, &end, 10);
    CHECK(end != arg && !*end && n >= min && n <= max);
    return (unsigned)n;
}

int main(int argc, char **argv)
{
    if (argc != 6) {
        fprintf(stderr, "usage: %s PATH_MBIT RTT_MS LOSS_PCT BULK_MBIT|sat SEED\n", argv[0]);
        return 2;
    }
    queue_cfg = (queue_config){number(argv[1], 1, 100), number(argv[2], 1, 200),
                               number(argv[3], 0, 10), number(argv[5], 1, UINT_MAX)};
    unsigned bulk = !strcmp(argv[4], "sat") ? UINT_MAX : number(argv[4], 0, 100);
    world w;
    world_init(&w, NULL); world_up(&w);
    fipsd_ustack_listener *l = fipsd_ustack_listen(w.st, &w.b.our, 0);
    CHECK(l);
    gof_socket_t c = fipsd_ustack_connect(w.st, &w.a.our, &w.b.our, fipsd_ustack_listener_port(l), WAIT_MS);
    CHECK(c != GOF_INVALID_SOCKET);
    gof_socket_t a = fipsd_ustack_accept(l, NULL, WAIT_MS);
    CHECK(a != GOF_INVALID_SOCKET);
    bound(a); bound(c);
    int sndbuf;
    socklen_t size = sizeof sndbuf;
    CHECK(getsockopt(c, SOL_SOCKET, SO_SNDBUF, &sndbuf, &size) == 0);
    /* Metadesk's AF_UNIX fallback: cap without enlarging. Linux returns
     * twice the requested size, including kernel bookkeeping. */
    int requested = 128 * 1024;
#ifdef __linux__
    int cap = requested * 2;
#else
    int cap = requested;
#endif
    if (sndbuf > cap) {
        CHECK(setsockopt(c, SOL_SOCKET, SO_SNDBUF, &requested, sizeof requested) == 0);
        CHECK(getsockopt(c, SOL_SOCKET, SO_SNDBUF, &sndbuf, &size) == 0);
    }
    printf("sndbuf=%d,", sndbuf);
    receiver r = {.fd = a, .start = queue_now() + 50000};
    pthread_t reader;
    CHECK(pthread_create(&reader, NULL, receive_records, &r) == 0);
    uint64_t bytes = send_records(c, r.start, bulk);
    CHECK(pthread_join(reader, NULL) == 0 && r.bytes == bytes);
    CHECK(fipsd_ustack_quiesce(w.st, WAIT_MS) == 0);
    CHECK(app_close(a) == 0 && app_close(c) == 0);
    fipsd_ustack_listener_close(l);
    fipsd_runtime_shutdown(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
    world_destroy(&w);
    CHECK(queue_taken.n && queue_copied.n && queue_sent.n && queue_samples);
    CHECK(queue_taken.v[queue_taken.n - 1].end == bytes && queue_copied.v[queue_copied.n - 1].end == bytes &&
          queue_sent.v[queue_sent.n - 1].end == bytes);
    report(&r);
    free(queue_taken.v); free(queue_copied.v); free(queue_sent.v); free(queue_samples);
    return 0;
}
