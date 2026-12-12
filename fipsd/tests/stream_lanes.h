/* nostrc-3vl7v: FipsdTcpTest's lane case for a proxied stream transport (Tor,
 * Nym), whose send_lane reaches its inner TCP owner's two lanes. The SOCKS5
 * fixture answers the CONNECT and holds the client socket unread (S5_HOLD),
 * so a few large data frames fill that one hop's socket buffers and the
 * writer parks inside one of them; libgo's park trace, not a delay, says it
 * is there. Then both lanes take frames up to their exact depths, and the far
 * end reads: the frames the writer had taken (the last one stalled), every
 * control frame, then the rest of the data lane in order. Include once per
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
typedef struct {
    fipsd_transport *t;
    const fips_transport_addr *to;
    const uint8_t *big;
    uint8_t *buf;
    int held, writer, signal_read;
    size_t unread, data, control;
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
static void lanes_consume_whole(lanes_batch *b)
{
    assert(lanes_arrival_at(b->held, 1));
    while (b->unread) {
        /* The previous poll already established that all these bytes arrived. */
        for (size_t n = 0; n < LANES_BIG;) {
            ssize_t got = recv(b->held, b->buf + n, LANES_BIG - n, 0);
            assert(got > 0); n += (size_t)got;
        }
        assert(!memcmp(b->buf, b->big, LANES_BIG));
        --b->unread;
    }
}
/* Native job: the arm hook holds the writer's scheduler thread. Keep the
 * test's progress independent of it, as in test_tcp.c's stall_writer. */
static void *lanes_stall_and_fill(void *arg)
{
    lanes_batch *b = arg;
    size_t whole = 0;
    for (;;) {
        bool exact = lanes_arrival_at(b->held, (int)((b->unread + 1) * LANES_BIG));
        if (!exact && b->unread) {
            lanes_consume_whole(b);
            exact = lanes_arrival_at(b->held, LANES_BIG);
        }
        /* Linux caps the mark below one frame with the small receive buffer.
         * Then backpressure is the only possible outcome. */
        if (!exact) assert(lanes_sockopt(b->held, SO_RCVBUF) + lanes_sockopt(b->writer, SO_SNDBUF) < LANES_BIG);

        assert(fipsd_transport_send_lane(b->t, FIPSD_TRANSPORT_LANE_DATA, b->to, b->big, LANES_BIG) == 0);
        struct pollfd ready[] = {{.fd = b->signal_read, .events = POLLIN}, {.fd = b->held, .events = POLLIN}};
        int n;
        do n = poll(ready, exact ? 2 : 1, -1); while (n < 0 && errno == EINTR);
        assert(n > 0 && !(ready[1].revents & (POLLERR | POLLHUP | POLLNVAL)));
        if (ready[0].revents & POLLIN) break;
        assert(ready[1].revents & POLLIN);
        ++b->unread; ++whole;
    }
    assert(lanes_arrival_at(b->held, 1)); /* restore normal reads on BSD */
    ++b->unread; /* the stalled frame */
    b->data = lanes_fill(b->t, b->to, FIPSD_TRANSPORT_LANE_DATA, 1);
    b->control = lanes_fill(b->t, b->to, FIPSD_TRANSPORT_LANE_CONTROL, 2);
    pthread_mutex_lock(&lanes_mu);
    lanes_fd = lanes_signal = -1;
    pthread_cond_signal(&lanes_cv);
    pthread_mutex_unlock(&lanes_mu);
    printf("stream lanes: writer stalled after %zu whole frame(s), %zu read off first\n",
        whole, whole + 1 - b->unread);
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
#ifdef __linux__
    int recv_buf = 4096;
    assert(setsockopt(held, SOL_SOCKET, SO_RCVBUF, &recv_buf, sizeof recv_buf) == 0);
#endif
    int signals[2]; assert(pipe(signals) == 0);
    pthread_mutex_lock(&lanes_mu); lanes_fd = fd; lanes_signal = signals[1]; pthread_mutex_unlock(&lanes_mu);
    lanes_batch batch = {.t = t, .to = to, .big = big, .buf = buf, .held = held, .writer = fd, .signal_read = signals[0]};
    go_blocking_submit(lanes_stall_and_fill, &batch);
    close(signals[0]); close(signals[1]);
    assert(batch.data == depth && batch.control == FIPSD_TCP_CONTROL_DEPTH);
    assert(atomic_load(&d->data_dropped) == data0 + 1 && atomic_load(&d->control_dropped) == control0 + 1);
    int flags = fcntl(held, F_GETFL);
    assert(flags >= 0 && fcntl(held, F_SETFL, flags | O_NONBLOCK) == 0 && gof_io_reset_fd(held) == 0);
    for (size_t i = 0; i < batch.unread; ++i) lanes_read(held, buf, LANES_BIG, 3);
    for (size_t i = 0; i < batch.control; ++i) lanes_read(held, buf, LANES_SMALL, 2);
    for (size_t i = 0; i < batch.data; ++i) lanes_read(held, buf, LANES_SMALL, 1);
    t->ops->close_connection(t, to);
    size_t n = 0;
    assert(fipsd_stream_read(held, buf, UINT16_MAX, &n) == 0);
    assert(atomic_load(&d->control_sent) == sent0 + batch.control);
    tcp_fd_close(held);
    free(big); free(buf);
}
#endif
