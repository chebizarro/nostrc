/* nostrc-3vl7v: FipsdTcpTest's lane case for a proxied stream transport (Tor,
 * Nym), whose send_lane reaches its inner TCP owner's two lanes. The SOCKS5
 * fixture answers the CONNECT and holds the client socket unread (S5_HOLD),
 * so large data frames fill that one hop's socket buffers and the writer
 * parks inside one of them; libgo's park trace, not a delay, says it is
 * there. Then both lanes take frames up to their exact depths, and the far
 * end reads: the frames the writer had taken (the last one stalled), every
 * control frame, then the rest of the data lane (any large frames still
 * queued, then the small ones) in order. Include once per
 * test executable: it defines libgo's weak gof_trace_on_io_armed hook. */
#ifndef FIPSD_TESTS_STREAM_LANES_H
#define FIPSD_TESTS_STREAM_LANES_H
#include "transport/tcp/internal.h"
#include "blocking_executor.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/sockios.h>
#endif
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

static pthread_mutex_t lanes_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t lanes_cv = PTHREAD_COND_INITIALIZER;
static int lanes_fd = -1, lanes_signal = -1;
void gof_trace_on_io_armed(int fd, int events)
{
    pthread_mutex_lock(&lanes_mu);
    if (fd == lanes_fd && (events & 2)) {
        assert(write(lanes_signal, "p", 1) == 1);
        while (lanes_fd != -1) pthread_cond_wait(&lanes_cv, &lanes_mu);
    }
    pthread_mutex_unlock(&lanes_mu);
}
/* Tags in the last byte: stalled/large data 3, control 2, small data 1.
 * The transport's mtu must admit LANES_BIG. */
enum { LANES_BIG = 60000, LANES_SMALL = 114 };
static void lanes_frame(uint8_t *p, size_t n, uint8_t tag)
{
    memset(p, 0, n);
    size_t payload = n - FIPS_FRAMING_FMP_ENCRYPTED_MIN_SIZE;
    p[2] = (uint8_t)payload; p[3] = (uint8_t)(payload >> 8); p[n - 1] = tag;
}
static size_t lanes_fill(fipsd_transport *t, const fips_transport_addr *to, fipsd_transport_lane lane, uint8_t tag)
{
    uint8_t bytes[LANES_SMALL]; lanes_frame(bytes, sizeof bytes, tag);
    size_t n = 0;
    while (n < 1024 && fipsd_transport_send_lane(t, lane, to, bytes, sizeof bytes) == 0) ++n;
    return n;
}
static void lanes_read(int fd, uint8_t *buf, size_t want, uint8_t tag)
{
    size_t n = 0;
    assert(fipsd_stream_read(fd, buf, UINT16_MAX, &n) == 1 && n == want && buf[n - 1] == tag);
}
/* Watchdog evidence (nostrc-65sa6): which step the lane case is in, its
 * progress, and both ends' live socket state, for the test's receive
 * watchdog to print when a scenario stops. */
static struct {
    _Atomic(const char *) phase; /* NULL outside stream_lanes */
    atomic_size_t sent, whole, lowat;
    atomic_int held, writer;
    atomic_bool exact;
    const fipsd_transport_stats *stats;
    uint64_t written0;
} lanes_watch;
static int lanes_peek(int fd, int opt)
{
    int value = -1; socklen_t len = sizeof value;
    return getsockopt(fd, SOL_SOCKET, opt, &value, &len) == 0 ? value : -1;
}
static void stream_lanes_report(FILE *out)
{
    const char *phase = atomic_load(&lanes_watch.phase);
    if (!phase) return;
    int held = atomic_load(&lanes_watch.held), writer = atomic_load(&lanes_watch.writer);
    int queued = -1, unsent = -1;
    if (ioctl(held, FIONREAD, &queued) != 0) queued = -1;
#if defined(__APPLE__)
    unsent = lanes_peek(writer, SO_NWRITE);
#elif defined(__linux__)
    if (ioctl(writer, SIOCOUTQ, &unsent) != 0) unsent = -1;
#endif
    uint64_t written = atomic_load_explicit(&lanes_watch.stats->packets_sent, memory_order_relaxed) - lanes_watch.written0;
    fprintf(out, "stream lanes: in %s; large frames sent %zu, seen whole %zu, low-water %zu (%s); "
        "far end: %d bytes queued, SO_RCVBUF %d, SO_RCVLOWAT %d; writer: %llu frame(s) written, %d bytes unsent, SO_SNDBUF %d\n",
        phase, atomic_load(&lanes_watch.sent), atomic_load(&lanes_watch.whole), atomic_load(&lanes_watch.lowat),
        atomic_load(&lanes_watch.exact) ? "exact" : "capped", queued, lanes_peek(held, SO_RCVBUF),
        lanes_peek(held, SO_RCVLOWAT), (unsigned long long)written, unsent, lanes_peek(writer, SO_SNDBUF));
}
typedef struct {
    fipsd_transport *t;
    const fips_transport_addr *to;
    const uint8_t *big;
    const fipsd_transport_stats *stats;
    uint64_t written0;
    int held, writer, signal_read;
    size_t taken, queued, data, control;
} lanes_batch;

static int lanes_sockopt(int fd, int opt)
{
    int value = 0; socklen_t len = sizeof value;
    assert(getsockopt(fd, SOL_SOCKET, opt, &value, &len) == 0);
    return value;
}
static bool lanes_arrival_at(int fd, int bytes)
{
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVLOWAT, &bytes, sizeof bytes) == 0);
    return lanes_sockopt(fd, SO_RCVLOWAT) == bytes;
}
/* Native job: the arm hook holds the writer's scheduler thread. Keep the
 * test's progress independent of it, as in test_tcp.c's stall_writer.
 *
 * Nothing reads the far end before the writer parks, so its window closes
 * and the park is certain (nostrc-65sa6). Reading whole frames off whenever
 * the low-water mark could not cover one more frame, as this used to, reopened
 * the window exactly when that frame would have backpressured: the park then
 * waited on the writer arming while its send buffer was momentarily full,
 * after 110 to 28594 frames on an idle macOS and past the 15 s watchdog under
 * load. Now `ahead` frames are always sent but not yet seen whole, more than
 * one frame plus the writer's send buffer. Each wait is for the park or, while
 * the mark covers it, the next frame arriving whole; once arrival stops (the
 * window closed short of the mark, or the mark capped), the far end takes less
 * than one more frame and the writer's buffer the rest, so it parks inside
 * those frames. stream_lanes keeps the far end's receive buffer from growing. */
static void *lanes_stall_and_fill(void *arg)
{
    lanes_batch *b = arg;
    size_t sent = 0, whole = 0, ahead = 0;
    for (;;) {
        ahead = 2 + (size_t)lanes_sockopt(b->writer, SO_SNDBUF) / LANES_BIG;
        for (; sent - whole < ahead; ++sent) {
            assert(fipsd_transport_send_lane(b->t, FIPSD_TRANSPORT_LANE_DATA, b->to, b->big, LANES_BIG) == 0);
            atomic_store(&lanes_watch.sent, sent + 1);
        }
        bool exact = lanes_arrival_at(b->held, (int)((whole + 1) * LANES_BIG));
        atomic_store(&lanes_watch.lowat, (whole + 1) * LANES_BIG); atomic_store(&lanes_watch.exact, exact);
        /* A capped mark means the far end has room for less than one more frame. */
        if (!exact) assert((whole + 1) * LANES_BIG > (size_t)lanes_sockopt(b->held, SO_RCVBUF));
        struct pollfd ready[] = {{.fd = b->signal_read, .events = POLLIN}, {.fd = b->held, .events = POLLIN}};
        int n;
        do n = poll(ready, exact ? 2 : 1, -1); while (n < 0 && errno == EINTR);
        assert(n > 0 && !(ready[1].revents & (POLLERR | POLLHUP | POLLNVAL)));
        if (ready[0].revents & POLLIN) break;
        assert(ready[1].revents & POLLIN);
        atomic_store(&lanes_watch.whole, ++whole);
    }
    assert(lanes_arrival_at(b->held, 1)); /* restore normal reads on BSD */
    atomic_store(&lanes_watch.phase, "stream_lanes: filling both lanes behind the parked writer");
    /* The hook holds the writer inside a large frame: the frames it finished
     * (counted before it took that one) and that frame are taken, the rest
     * still queued on the data lane ahead of the small data frames. */
    pthread_mutex_lock(&lanes_mu);
    b->taken = (size_t)(atomic_load(&b->stats->packets_sent) - b->written0) + 1;
    pthread_mutex_unlock(&lanes_mu);
    assert(b->taken > whole && b->taken <= sent);
    b->queued = sent - b->taken;
    b->data = lanes_fill(b->t, b->to, FIPSD_TRANSPORT_LANE_DATA, 1);
    b->control = lanes_fill(b->t, b->to, FIPSD_TRANSPORT_LANE_CONTROL, 2);
    pthread_mutex_lock(&lanes_mu);
    lanes_fd = lanes_signal = -1;
    pthread_cond_signal(&lanes_cv);
    pthread_mutex_unlock(&lanes_mu);
    printf("stream lanes: writer parked in large frame %zu of %zu sent (%zu ahead), %zu seen whole at the far end first\n",
        b->taken, sent, ahead, whole);
    return NULL;
}
/* On a fiber. `t` is connected to `to` and `held` is the proxy's end of that
 * connection, taken off socks5_fixture.held; this closes it. */
static void stream_lanes(fipsd_transport *t, fipsd_transport *inner, const fips_transport_addr *to, int held)
{
    tcp_instance *u = inner->user;
    fipsd_transport_diagnostics *d = &u->shared.diagnostics;
    const size_t depth = u->config.send_queue_depth;
    uint64_t data0 = atomic_load(&d->data_dropped), control0 = atomic_load(&d->control_dropped);
    uint64_t sent0 = atomic_load(&d->control_sent);
    uint8_t *big = malloc(LANES_BIG), *buf = malloc(UINT16_MAX);
    assert(big && buf); lanes_frame(big, LANES_BIG, 3);
    nsync_mu_lock(&u->mu); tcp_conn *conn = tcp_pool_find(u, to); assert(conn); int fd = conn->fd; nsync_mu_unlock(&u->mu);
    /* A far end whose receive buffer grew while the writer fills it could
     * absorb the frames sent ahead. Linux locks a set SO_RCVBUF. macOS grows
     * loopback buffers even past a set SO_RCVBUF, up to
     * net.inet.tcp.autorcvbufmax; one set at that maximum stays put. */
#if defined(__linux__)
    int recv_buf = 4096;
    assert(setsockopt(held, SOL_SOCKET, SO_RCVBUF, &recv_buf, sizeof recv_buf) == 0);
#elif defined(__APPLE__)
    int recv_buf = 0; size_t recv_len = sizeof recv_buf;
    assert(sysctlbyname("net.inet.tcp.autorcvbufmax", &recv_buf, &recv_len, NULL, 0) == 0 && recv_buf > 0);
    assert(setsockopt(held, SOL_SOCKET, SO_RCVBUF, &recv_buf, sizeof recv_buf) == 0);
    assert(lanes_sockopt(held, SO_RCVBUF) >= recv_buf);
#endif
    int signals[2]; assert(pipe(signals) == 0);
    pthread_mutex_lock(&lanes_mu); lanes_fd = fd; lanes_signal = signals[1]; pthread_mutex_unlock(&lanes_mu);
    lanes_batch batch = {.t = t, .to = to, .big = big, .stats = &u->shared.stats,
        .written0 = atomic_load(&u->shared.stats.packets_sent), .held = held, .writer = fd, .signal_read = signals[0]};
    lanes_watch.stats = batch.stats; lanes_watch.written0 = batch.written0;
    atomic_store(&lanes_watch.sent, 0); atomic_store(&lanes_watch.whole, 0); atomic_store(&lanes_watch.lowat, 0);
    atomic_store(&lanes_watch.held, held); atomic_store(&lanes_watch.writer, fd);
    atomic_store(&lanes_watch.phase, "stream_lanes: awaiting writer park or whole-frame arrival");
    go_blocking_submit(lanes_stall_and_fill, &batch);
    atomic_store(&lanes_watch.phase, "stream_lanes: reading the far end back");
    close(signals[0]); close(signals[1]);
    assert(batch.queued + batch.data == depth && batch.control == FIPSD_TCP_CONTROL_DEPTH);
    assert(atomic_load(&d->data_dropped) == data0 + 1 && atomic_load(&d->control_dropped) == control0 + 1);
    int flags = fcntl(held, F_GETFL);
    assert(flags >= 0 && fcntl(held, F_SETFL, flags | O_NONBLOCK) == 0 && gof_io_reset_fd(held) == 0);
    for (size_t i = 0; i < batch.taken; ++i) lanes_read(held, buf, LANES_BIG, 3);
    for (size_t i = 0; i < batch.control; ++i) lanes_read(held, buf, LANES_SMALL, 2);
    for (size_t i = 0; i < batch.queued; ++i) lanes_read(held, buf, LANES_BIG, 3);
    for (size_t i = 0; i < batch.data; ++i) lanes_read(held, buf, LANES_SMALL, 1);
    t->ops->close_connection(t, to);
    atomic_store(&lanes_watch.phase, "stream_lanes: far end EOF after close_connection");
    size_t n = 0;
    assert(fipsd_stream_read(held, buf, UINT16_MAX, &n) == 0);
    assert(atomic_load(&d->control_sent) == sent0 + batch.control);
    atomic_store(&lanes_watch.phase, NULL);
    tcp_fd_close(held);
    free(big); free(buf);
}
#endif
