#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "transport/tcp/internal.h"
#include "transport/medium.h"
#include "test_tmpdir.h"
#include "blocking_executor.h"
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
static pthread_mutex_t park_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t park_cv = PTHREAD_COND_INITIALIZER;
static int watch_fd = -1, watch_events;
static bool parked, intercept_arm, release_arm;
/* Written once by an intercepting arm, when set: lets a native thread wait for
 * the stall and for socket readiness in one poll. */
static int parked_pipe = -1;
/* The step a scenario fiber is in: the main thread's wait for its end
 * reports it, since the step itself may block outside any channel. */
static _Atomic(const char *) step = "setup";
/* The transports of the running lifecycle, reported when a wait fails. */
static fipsd_transport *watched[3];
static const char *const watched_names[3] = {"a", "b", "dial"};
static void report_transport(const char *name, fipsd_transport *t)
{
    tcp_instance *u = t->user;
    fprintf(stderr, "  %s:", name);
#define NONZERO(field) { uint64_t v = atomic_load(&u->shared.stats.field); if (v) fprintf(stderr, " " #field "=%llu", (unsigned long long)v); }
    FIPSD_STATS_PACKET(NONZERO) FIPSD_STATS_TCP_ONLY(NONZERO)
#undef NONZERO
#define NONZERO(field) { uint64_t v = atomic_load(&u->shared.diagnostics.field); if (v) fprintf(stderr, " diag." #field "=%llu", (unsigned long long)v); }
    FIPSD_TRANSPORT_DIAGNOSTICS(NONZERO)
#undef NONZERO
    nsync_mu_lock(&u->mu);
    fprintf(stderr, "; binding %d, accept loop %s, pool inbound %zu outbound %zu:", (int)u->binding,
            !t->accept_connections ? "none" : go_channel_is_closed(u->accept_done) ? "EXITED" : "running",
            (size_t)u->inbound, (size_t)u->outbound);
    for (tcp_conn *c = u->connections; c; c = c->next) {
        char peer[96] = {0}; size_t len = 0;
        if (fips_transport_addr_format(&c->peer, peer, sizeof peer - 1, &len) != FIPS_OK) len = 0;
        peer[len < sizeof peer ? len : sizeof peer - 1] = 0;
        fprintf(stderr, " [%s %s%s%s]", peer, c->direction == FIPS_LINK_INBOUND ? "in" : "out",
                c->established ? " established" : "", c->closing ? " closing" : "");
    }
    nsync_mu_unlock(&u->mu);
    fputc('\n', stderr);
}
/* Every wait names its caller, so a timeout says which step it was in and
 * what the transports looked like; the bound only ends a failed run. */
#define receive(channel) receive_at((channel), #channel, __LINE__)
static void *receive_at(GoChannel *channel, const char *what, int line)
{
    void *v = NULL; GoSelectCase c = {GO_SELECT_RECEIVE, channel, NULL, &v};
    GoSelectResult r = go_select_timeout(&c, 1, 15000);
    if (r.selected_case != 0) {
        fprintf(stderr, "test_tcp.c:%d: nothing arrived on %s within 15 s; scenario step: %s\n", line, what, atomic_load(&step));
        pthread_mutex_lock(&park_mu);
        fprintf(stderr, "  arm hook: watch_fd %d events %d parked %d intercept_arm %d release_arm %d\n",
                watch_fd, watch_events, (int)parked, (int)intercept_arm, (int)release_arm);
        pthread_mutex_unlock(&park_mu);
        for (size_t i = 0; i < 3; ++i) if (watched[i]) report_transport(watched_names[i], watched[i]);
    }
    assert(r.selected_case == 0); return v;
}
static void frame(uint8_t *p, size_t n)
{
    memset(p, 0, n); assert(n >= FIPS_FRAMING_FMP_ENCRYPTED_MIN_SIZE);
    size_t payload = n - FIPS_FRAMING_FMP_ENCRYPTED_MIN_SIZE;
    p[2] = (uint8_t)payload; p[3] = (uint8_t)(payload >> 8);
}
static void framing(void)
{
    uint8_t msg[114] = {1, 0, 110, 0}, buf[256], pair[228];
    memcpy(pair, msg, 114); memcpy(pair + 114, msg, 114);
    for (size_t split = 0; split < sizeof msg; ++split) {
        fipsd_stream s; fipsd_stream_init(&s, buf, sizeof buf, UINT16_MAX); size_t n;
        assert(fipsd_stream_feed(&s, msg, split, &n) == 0 && n == split);
        assert(fipsd_stream_feed(&s, msg + split, sizeof msg - split, &n) == 1);
        assert(!memcmp(buf, msg, sizeof msg));
    }
    fipsd_stream s; size_t n;
    fipsd_stream_init(&s, buf, sizeof buf, UINT16_MAX);
    assert(fipsd_stream_feed(&s, pair, sizeof pair, &n) == 1 && n == 114);
    fipsd_stream_reset(&s);
    assert(fipsd_stream_feed(&s, pair + n, sizeof pair - n, &n) == 1 && n == 114);
    fipsd_stream_reset(&s);
    uint8_t oversized[4] = {0, 0, 255, 255};
    assert(fipsd_stream_feed(&s, oversized, 4, &n) == -1 && !fipsd_stream_eof(&s));
    assert(fipsd_stream_feed(&s, msg, sizeof msg, &n) == -1);
    fipsd_stream_reset(&s); assert(fipsd_stream_eof(&s));
    assert(fipsd_stream_feed(&s, msg, 1, &n) == 0 && !fipsd_stream_eof(&s));
    puts("framing: every partial offset, coalesced frames, oversize, truncated EOF: ok");
}
static unsigned plain_sends;
static int plain_send(fipsd_transport *t, const fips_transport_addr *to, const uint8_t *bytes, size_t n)
{ (void)t; (void)to; (void)bytes; (void)n; ++plain_sends; return 0; }
static void config(void)
{
    /* A transport without send_lane (UDP, Ethernet, BLE, loopback) takes
     * every lane through its plain send. */
    const fipsd_transport_ops plain = {.send = plain_send};
    fipsd_transport single = {.ops = &plain};
    assert(fipsd_transport_send_lane(&single, FIPSD_TRANSPORT_LANE_CONTROL, NULL, NULL, 0) == 0);
    assert(fipsd_transport_send_lane(&single, FIPSD_TRANSPORT_LANE_DATA, NULL, NULL, 0) == 0 && plain_sends == 2);
    const char *yaml = "node: {limits: {max_connections: 17}}\ntransports:\n  tcp:\n    dial: {}\n    listen: {bind_addr: '[::1]:0', max_inbound_connections: 3, keepalive_secs: 0}\n";
    fipsd_config *cfg = fipsd_config_parse(yaml, strlen(yaml), NULL); assert(cfg);
    fipsd_transport_registry r = {0}; fipsd_transport *owned[32]; size_t n = 0;
    assert(fipsd_tcp_register_config(&r, cfg, owned, &n) == 0 && n == 2);
    bool dial = false, listener = false;
    for (size_t i = 0; i < n; ++i) {
        tcp_instance *u = owned[i]->user;
        if (!strcmp(owned[i]->name, "dial")) { assert(!owned[i]->accept_connections && u->config.max_inbound_connections == 17); dial = true; }
        else { assert(owned[i]->accept_connections && u->config.max_inbound_connections == 3 && !u->config.keepalive_secs); listener = true; }
        assert(owned[i]->ops->mtu(owned[i], NULL) == 1400);
        assert(fipsd_transport_medium(owned[i]) == FIPS_PATH_Unknown);
        fipsd_tcp_destroy(owned[i]);
    }
    assert(dial && listener); fipsd_config_free(cfg);
    fipsd_tcp_config c; fipsd_tcp_config_default(&c); c.bind_addr = "not-a-socket";
    assert(!fipsd_tcp_create((fips_transport_id){1}, "invalid", &c));
    tcp_endpoint x = {0}, y = {0};
    struct sockaddr_in6 *x6 = (void *)&x.address, *y6 = (void *)&y.address;
    x6->sin6_family = y6->sin6_family = AF_INET6;
    assert(inet_pton(AF_INET6, "2001:db8:1:2::1", &x6->sin6_addr) == 1);
    assert(inet_pton(AF_INET6, "2001:db8:1:2::ffff", &y6->sin6_addr) == 1 && tcp_same_source(&x, &y));
    assert(inet_pton(AF_INET6, "2001:db8:1:3::1", &y6->sin6_addr) == 1 && !tcp_same_source(&x, &y));
    assert(inet_pton(AF_INET6, "::ffff:127.0.0.1", &x6->sin6_addr) == 1);
    struct sockaddr_in *y4 = (void *)&y.address; y4->sin_family = AF_INET;
    assert(inet_pton(AF_INET, "127.0.0.1", &y4->sin_addr) == 1 && tcp_same_source(&x, &y));
    puts("config: named/outbound-only, cap override and node fallback, MTU and shared medium: ok");
}
typedef struct fixture {
    fipsd_transport *a, *b, *dial;
    fipsd_runtime *rt;
    GoChannel *ea, *eb, *ed, *done, *dial_held, *dial_release;
    fips_transport_addr ba;
} fixture;
#define event(ch, kind) event_at((ch), (kind), #ch, __LINE__)
static fipsd_transport_event *event_at(GoChannel *ch, fipsd_transport_event_kind kind, const char *what, int line)
{
    for (;;) {
        fipsd_transport_event *e = receive_at(ch, what, line); assert(e);
        if (e->kind == kind) return e;
        assert(e->kind == FIPSD_TRANSPORT_BECAME_PRESENT || e->kind == FIPSD_TRANSPORT_CONNECTED);
        free(e);
    }
}
static int start(fipsd_subsystem *sub, fipsd_runtime *rt)
{
    fixture *f = sub->user; f->rt = rt;
    if (f->a->ops->start_async(f->a, rt, NULL, f->ea) || f->b->ops->start_async(f->b, rt, NULL, f->eb)) return -1;
    return f->dial->ops->start_async(f->dial, rt, NULL, f->ed);
}
static void stop(fipsd_subsystem *sub, fipsd_runtime *rt)
{
    (void)rt; fixture *f = sub->user;
    f->a->ops->stop(f->a); f->b->ops->stop(f->b); f->dial->ops->stop(f->dial);
}
static int raw_connect(fixture *f)
{
    tcp_endpoint *items = NULL; size_t n = 0;
    assert(tcp_resolve(&f->ba, true, &items, &n));
    int fd = socket(items[0].address.ss_family, SOCK_STREAM, IPPROTO_TCP); assert(fd >= 0);
    assert(tcp_socket_configure(f->a->user, fd) == 0 && gof_io_reset_fd(fd) == 0);
    assert(gof_connect(fd, (struct sockaddr *)&items[0].address, items[0].len, 5000) == 0);
    free(items); return fd;
}
#define pool_drained(u) pool_drained_at((u), __LINE__)
static void pool_drained_at(tcp_instance *u, int line)
{
    /* A pool-removal notification, not a timing assumption, releases the next
     * admission. This channel may contain earlier notifications. */
    for (;;) {
        nsync_mu_lock(&u->mu); bool empty = !u->connections; nsync_mu_unlock(&u->mu);
        if (empty) break;
        (void)receive_at(u->changed, "a pool-removal notification", line);
    }
}
#define peer_removed(f) peer_removed_at((f), __LINE__)
static void peer_removed_at(fixture *f, int line)
{
    free(event_at(f->eb, FIPSD_TRANSPORT_DISCONNECTED, "b's DISCONNECTED", line));
    pool_drained_at(f->b->user, line);
}
/* Observe a real I/O wait at arm or committed park, depending on the
 * boundary the scenario exercises. */
void gof_trace_on_io_armed(int fd, int events)
{
    pthread_mutex_lock(&park_mu);
    if (intercept_arm && (watch_fd == -2 || watch_fd == fd) && (events & watch_events)) {
        parked = true; pthread_cond_signal(&park_cv);
        if (parked_pipe >= 0) { ssize_t w = write(parked_pipe, "p", 1); assert(w == 1); }
        while (!release_arm) pthread_cond_wait(&park_cv, &park_mu);
    }
    pthread_mutex_unlock(&park_mu);
}
void gof_trace_on_block(int fd, int events)
{
    pthread_mutex_lock(&park_mu);
    if ((watch_fd == -2 || watch_fd == fd) && (events & watch_events)) {
        parked = true; pthread_cond_signal(&park_cv);
    }
    pthread_mutex_unlock(&park_mu);
}
static void *cancel_when_parked(void *arg)
{
    fipsd_transport *t = arg;
    pthread_mutex_lock(&park_mu);
    while (!parked) pthread_cond_wait(&park_cv, &park_mu);
    watch_fd = -1;
    pthread_mutex_unlock(&park_mu);
    t->ops->stop(t);
    pthread_mutex_lock(&park_mu); release_arm = true; pthread_cond_signal(&park_cv); pthread_mutex_unlock(&park_mu);
    return NULL;
}
static void *join_thread(void *arg) { assert(pthread_join(*(pthread_t *)arg, NULL) == 0); return NULL; }
static void cancel_connect(fixture *f)
{
    /* Intercept the real connect between readiness registration and park.
     * Loopback may complete immediately after arm, so a committed-park-only
     * test is inherently racy. The trace barrier forces cancellation to race
     * readiness in exactly the fd latch's pre-park window. */
    tcp_endpoint *items = NULL; size_t count = 0;
    assert(tcp_resolve(&f->ba, true, &items, &count));
    tcp_endpoint local = items[0]; free(items);
    if (local.address.ss_family == AF_INET) ((struct sockaddr_in *)&local.address)->sin_port = 0;
    else ((struct sockaddr_in6 *)&local.address)->sin6_port = 0;
    int listener = socket(local.address.ss_family, SOCK_STREAM, IPPROTO_TCP); assert(listener >= 0);
    assert(bind(listener, (struct sockaddr *)&local.address, local.len) == 0 && listen(listener, 1) == 0);
    assert(getsockname(listener, (struct sockaddr *)&local.address, &local.len) == 0);
    fips_transport_addr target; assert(tcp_endpoint_addr(&local, &target));
    pthread_mutex_lock(&park_mu); watch_fd = -2; watch_events = 2; parked = false; intercept_arm = true; release_arm = false; pthread_mutex_unlock(&park_mu);
    pthread_t notifier; assert(pthread_create(&notifier, NULL, cancel_when_parked, f->dial) == 0);
    assert(f->dial->ops->connect_async(f->dial, &target) == 0);
    go_blocking_submit(join_thread, &notifier);
    pthread_mutex_lock(&park_mu); intercept_arm = false; pthread_mutex_unlock(&park_mu);
    assert(fipsd_tcp_connected_count(f->dial) == 0);
    tcp_fd_close(listener);
    puts("cancellation: real connect arm/readiness race, stop before park and join: ok");
}
static void scenario(void *arg)
{
    fixture *f = arg; uint8_t bytes[1280]; frame(bytes, sizeof bytes);
    assert(f->a->ops->connect_async(f->a, &f->ba) == 0);
    free(event(f->ea, FIPSD_TRANSPORT_CONNECTED));
    assert(f->a->ops->send(f->a, &f->ba, bytes, sizeof bytes) == 0);
    memset(bytes, 0xff, sizeof bytes); /* caller storage is no longer borrowed */
    fipsd_transport_event *e = event(f->eb, FIPSD_TRANSPORT_PACKET);
    assert(e->size == 1280 && e->bytes[0] == 0 && e->bytes[1279] == 0);
    fips_transport_addr remote = e->address; free(e);
    uint8_t msg[114] = {1, 0, 110, 0};
    assert(f->b->ops->send(f->b, &remote, msg, sizeof msg) == 0);
    e = event(f->ea, FIPSD_TRANSPORT_PACKET); assert(e->size == sizeof msg); free(e);
    frame(bytes, sizeof bytes);
    assert(f->b->ops->send(f->b, &remote, bytes, sizeof bytes) == -1); /* B has 128-byte send MTU */
    assert(f->a->ops->send(f->a, &f->ba, bytes, sizeof bytes + 1) == -1);
    fipsd_transport_stats_view av = fipsd_tcp_stats_snapshot(f->a), bv = fipsd_tcp_stats_snapshot(f->b);
    assert(av.packets_recv == 1 && av.bytes_recv == 114 && av.mtu_exceeded == 1);
    assert(bv.packets_recv == 1 && bv.bytes_recv == 1280 && bv.mtu_exceeded == 1);
    assert(av.pool_outbound == 1 && bv.pool_inbound == 1 && !av.send_errors && !bv.recv_errors);
    assert(fipsd_tcp_connected_count(f->a) == 1 && fipsd_tcp_connected_count(f->b) == 1);
    tcp_instance *a = f->a->user;
    nsync_mu_lock(&a->mu); tcp_conn *active = tcp_pool_find(a, &f->ba); assert(active);
    int setting = 0; socklen_t setting_len = sizeof setting;
    assert(!getsockopt(active->fd, SOL_SOCKET, SO_KEEPALIVE, &setting, &setting_len) && setting != 0);
    assert(!getsockopt(active->fd, IPPROTO_TCP, TCP_NODELAY, &setting, &setting_len) && setting != 0);
    assert(active->mss_mtu > 0 && active->mss_mtu <= a->config.mtu);
    nsync_mu_unlock(&a->mu);
    /* Pending/established outbound share one capacity. */
    fips_transport_addr other; assert(fips_transport_addr_from_string("127.0.0.1:1", 11, &other) == FIPS_OK);
    assert(f->a->ops->connect_async(f->a, &other) == -1);
    int rejected = raw_connect(f); uint8_t byte;
    assert(gof_read(rejected, &byte, 1) <= 0); tcp_fd_close(rejected);
    assert(atomic_load(&((tcp_instance *)f->b->user)->shared.stats.source_rejected) == 1);
    f->a->ops->close_connection(f->a, &f->ba); peer_removed(f);
    bv = fipsd_tcp_stats_snapshot(f->b);
    assert(bv.packets_sent == 1 && bv.bytes_sent == 114 && bv.connections_accepted == 1);
    assert(bv.connections_rejected == 1 && bv.source_rejected == 1 && !bv.pool_inbound);
    assert(!atomic_load(&f->a->shared->stats.connections_rejected));
    puts("lifecycle: connect/read/reply, owned send, asymmetric MTU, inbound/source/outbound caps and counters: ok");
    /* Reconnect after close on a fresh four-tuple; partial/coalesced socket I/O. */
    int raw = raw_connect(f);
    assert(gof_write(raw, msg, 1) == 1 && gof_write(raw, msg + 1, 2) == 2);
    uint8_t both[225]; memcpy(both, msg + 3, 111); memcpy(both + 111, msg, 114);
    assert(gof_write(raw, both, sizeof both) == sizeof both);
    e = event(f->eb, FIPSD_TRANSPORT_PACKET); assert(e->size == 114); remote = e->address; free(e);
    e = event(f->eb, FIPSD_TRANSPORT_PACKET); assert(e->size == 114); free(e);
    uint8_t oversize[4] = {0, 0, 255, 255}; assert(gof_write(raw, oversize, sizeof oversize) == 4);
    peer_removed(f); tcp_fd_close(raw);
    assert(atomic_load(&f->b->shared->diagnostics.malformed) == 1);
    raw = raw_connect(f); assert(gof_write(raw, msg, 3) == 3); tcp_fd_close(raw); peer_removed(f);
    assert(atomic_load(&f->b->shared->diagnostics.malformed) == 2);
    bv = fipsd_tcp_stats_snapshot(f->b);
    assert(bv.recv_errors == 2 && bv.packets_recv == 3 && bv.bytes_recv == 1508);
    puts("real stream: partial/coalesced frames, oversized prefix and partial EOF rejected: ok");
    /* A peer that never reads eventually backpressures the sole writer; send
     * remains bounded/nonblocking and stop must cancel the parked writer. */
    raw = raw_connect(f);
    assert(gof_write(raw, msg, sizeof msg) == sizeof msg);
    e = event(f->eb, FIPSD_TRANSPORT_PACKET); remote = e->address; free(e);
    size_t queued = 0;
    while (queued < 100000 && f->b->ops->send(f->b, &remote, msg, sizeof msg) == 0) ++queued;
    assert(queued > 0 && queued < 100000 && atomic_load(&f->b->shared->diagnostics.dropped) > 0);
    assert(atomic_load(&f->b->shared->stats.send_errors) > 0);
    /* Committed mid-read cancellation: watch this accepted socket, rather than
     * using a warm-up delay. Its reader is idle after the complete msg1. */
    tcp_instance *b = f->b->user;
    nsync_mu_lock(&b->mu); tcp_conn *conn = tcp_pool_find(b, &remote); assert(conn); int fd = conn->fd; nsync_mu_unlock(&b->mu);
    pthread_mutex_lock(&park_mu); watch_fd = fd; watch_events = 1; parked = false; pthread_mutex_unlock(&park_mu);
    pthread_t notifier; assert(pthread_create(&notifier, NULL, cancel_when_parked, f->b) == 0);
    assert(gof_write(raw, msg, 1) == 1); /* force a new park with a partial prefix */
    go_blocking_submit(join_thread, &notifier);
    tcp_fd_close(raw);
    puts("backpressure: bounded owned queue refuses; mid-read partial-frame cancellation: ok");
    cancel_connect(f);
    assert(go_channel_send(f->done, f) == 0);
}
/* Lane frames carry their tag in the last byte: stalled 3, control 2, data 1. */
enum { LANE_BIG = 60000, LANE_SMALL = 114 };
static void lane_frame(uint8_t *p, size_t n, uint8_t tag) { frame(p, n); p[n - 1] = tag; }
static size_t fill(fixture *f, const fips_transport_addr *remote, fipsd_transport_lane lane, uint8_t tag)
{
    uint8_t bytes[LANE_SMALL]; lane_frame(bytes, sizeof bytes, tag);
    size_t n = 0;
    while (n < 1024 && fipsd_transport_send_lane(f->b, lane, remote, bytes, sizeof bytes) == 0) ++n;
    return n;
}
typedef struct {
    fixture *f;
    const fips_transport_addr *remote;
    size_t depth;
    bool close;
    int raw, fd, parked_read; /* far end, B's end, read end of parked_pipe */
    const uint8_t *big;
    uint64_t written0;        /* b's packets_sent before this stall */
    size_t sent, whole;       /* stalled-lane frames sent; of those, seen whole at the far end */
    size_t taken, queued;     /* of those sent, taken by the writer (the last one stalled); still on the data lane */
} lane_batch;
/* Readiness of the far end once `bytes` are queued on it. False where the
 * kernel caps the low-water mark below that: Linux at half the receive
 * buffer, macOS at the receive buffer's current size. */
static bool arrival_at(int fd, size_t bytes)
{
    int want = (int)bytes, got = 0; socklen_t len = sizeof got;
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVLOWAT, &want, sizeof want) == 0);
    assert(getsockopt(fd, SOL_SOCKET, SO_RCVLOWAT, &got, &len) == 0);
    return got == want;
}
static int sockbuf(int fd, int option)
{
    int size = 0; socklen_t len = sizeof size;
    assert(getsockopt(fd, SOL_SOCKET, option, &size, &len) == 0);
    return size;
}
/* Stall B's writer on a real backpressured write (nostrc-ah6d0), as
 * stream_lanes.h does since nostrc-65sa6 (nostrc-o6g67). One frame used to be
 * assumed to stall, but a writer descheduled between its partial writes lets
 * loopback deliver and acknowledge each part, and macOS grows the far end's
 * window, so the frame left whole and the writer never armed. Reading whole
 * frames off the far end whenever its low-water mark could not cover one more
 * frame, as this then did, reopened the window exactly when the next frame
 * would have backpressured, leaving the park to the writer arming while its
 * send buffer was momentarily full (the Tor lane fixture needed up to 29173
 * frames). Now nothing reads the far end before the park, and `ahead` frames
 * are always sent but not yet seen whole, more than one frame plus the
 * writer's send buffer. Each wait is for the park (the arm hook writes
 * parked_pipe) or, while the mark covers it, the next frame arriving whole;
 * once arrival stops (the window closed short of the mark, or the mark
 * capped: Linux at half the receive buffer, macOS at its size), the far end
 * takes less than one more frame and the writer's buffer the rest, so it
 * parks inside those frames. lanes() keeps the far end's receive buffer from
 * growing. The frames the writer took are counted from its packets_sent
 * while the hook holds it inside the last one. */
static void stall_writer(lane_batch *batch)
{
    tcp_instance *b = batch->f->b->user;
    char drained;
    while (read(batch->parked_read, &drained, 1) == 1) {}
    batch->sent = batch->whole = 0;
    batch->written0 = atomic_load(&b->shared.stats.packets_sent);
    size_t ahead = 0;
    for (;;) {
        ahead = 2 + (size_t)sockbuf(batch->fd, SO_SNDBUF) / LANE_BIG;
        for (; batch->sent - batch->whole < ahead; ++batch->sent)
            assert(batch->f->b->ops->send(batch->f->b, batch->remote, batch->big, LANE_BIG) == 0);
        bool exact = arrival_at(batch->raw, (batch->whole + 1) * LANE_BIG);
        /* A capped mark means the far end has room for less than one more frame. */
        if (!exact) assert((batch->whole + 1) * LANE_BIG > (size_t)sockbuf(batch->raw, SO_RCVBUF));
        struct pollfd ready[2] = {{.fd = batch->parked_read, .events = POLLIN}, {.fd = batch->raw, .events = POLLIN}};
        int n;
        do n = poll(ready, exact ? 2 : 1, -1); while (n < 0 && errno == EINTR);
        assert(n > 0 && !(ready[1].revents & (POLLERR | POLLHUP | POLLNVAL)));
        if (ready[0].revents & POLLIN) break;
        assert(ready[1].revents & POLLIN);
        ++batch->whole;
    }
    assert(arrival_at(batch->raw, 1)); /* reads below take what is there */
    pthread_mutex_lock(&park_mu);
    assert(parked); watch_fd = -1;
    batch->taken = (size_t)(atomic_load(&b->shared.stats.packets_sent) - batch->written0) + 1;
    pthread_mutex_unlock(&park_mu);
    assert(batch->taken > batch->whole && batch->taken <= batch->sent);
    batch->queued = batch->sent - batch->taken;
    printf("lanes: writer parked in large frame %zu of %zu sent (%zu ahead), %zu seen whole at the far end first\n",
        batch->taken, batch->sent, ahead, batch->whole);
}
static void *queue_while_armed(void *arg)
{
    lane_batch *batch = arg;
    stall_writer(batch);
    assert(fill(batch->f, batch->remote, FIPSD_TRANSPORT_LANE_DATA, 1) == batch->depth - batch->queued);
    assert(fill(batch->f, batch->remote, FIPSD_TRANSPORT_LANE_CONTROL, 2) == FIPSD_TCP_CONTROL_DEPTH);
    if (batch->close) batch->f->b->ops->close_connection(batch->f->b, batch->remote);
    pthread_mutex_lock(&park_mu);
    intercept_arm = false; release_arm = true; pthread_cond_signal(&park_cv);
    pthread_mutex_unlock(&park_mu);
    return NULL;
}
static void stall_and_queue(lane_batch *batch, int fd)
{
    /* Readiness after registering can bypass committed park. Hold the real
     * backpressured write at arm instead, and stall and fill from a native
     * worker so progress does not depend on the scheduler thread held by the
     * hook. */
    pthread_mutex_lock(&park_mu);
    watch_fd = fd; watch_events = 2; parked = false; intercept_arm = true; release_arm = false;
    pthread_mutex_unlock(&park_mu);
    go_blocking_submit(queue_while_armed, batch);
}
/* The stalled-lane frames the writer took (the last one stalled), then every
 * control frame, then the data queued before them (the large frames still on
 * the data lane, then the small ones): what the far end must read once it
 * reads again. */
static void expect_order(int raw, uint8_t *buf, const lane_batch *batch, size_t controls)
{
    size_t n = 0;
    for (size_t i = 0; i < batch->taken; ++i)
        assert(fipsd_stream_read(raw, buf, UINT16_MAX, &n) == 1 && n == LANE_BIG && buf[n - 1] == 3);
    for (size_t i = 0; i < controls; ++i)
        assert(fipsd_stream_read(raw, buf, UINT16_MAX, &n) == 1 && n == LANE_SMALL && buf[n - 1] == 2);
    for (size_t i = 0; i < batch->queued; ++i)
        assert(fipsd_stream_read(raw, buf, UINT16_MAX, &n) == 1 && n == LANE_BIG && buf[n - 1] == 3);
    for (size_t i = 0; i < batch->depth - batch->queued; ++i)
        assert(fipsd_stream_read(raw, buf, UINT16_MAX, &n) == 1 && n == LANE_SMALL && buf[n - 1] == 1);
}
static void lanes(void *arg)
{
    fixture *f = arg; tcp_instance *b = f->b->user;
    fipsd_transport_diagnostics *d = &b->shared.diagnostics;
    const size_t depth = b->config.send_queue_depth;
    uint8_t msg[114] = {1, 0, 110, 0}, *big = malloc(LANE_BIG), *buf = malloc(UINT16_MAX);
    assert(big && buf); lane_frame(big, LANE_BIG, 3);
    atomic_store(&step, "lanes: first frame over a raw connection");
    int raw = raw_connect(f);
    assert(gof_write(raw, msg, sizeof msg) == sizeof msg);
    fipsd_transport_event *e = event(f->eb, FIPSD_TRANSPORT_PACKET);
    fips_transport_addr remote = e->address; free(e);
    nsync_mu_lock(&b->mu); tcp_conn *conn = tcp_pool_find(b, &remote); assert(conn); int fd = conn->fd; nsync_mu_unlock(&b->mu);
    /* A far end whose receive buffer grew while the writer fills it could
     * absorb the frames sent ahead. Linux locks the SO_RCVBUF raw_connect set.
     * macOS grows loopback buffers even past a set SO_RCVBUF, up to
     * net.inet.tcp.autorcvbufmax; one set at that maximum stays put. */
#if defined(__APPLE__)
    int recv_buf = 0; size_t recv_len = sizeof recv_buf;
    assert(sysctlbyname("net.inet.tcp.autorcvbufmax", &recv_buf, &recv_len, NULL, 0) == 0 && recv_buf > 0);
    assert(setsockopt(raw, SOL_SOCKET, SO_RCVBUF, &recv_buf, sizeof recv_buf) == 0);
    assert(sockbuf(raw, SO_RCVBUF) >= recv_buf);
#endif
    /* A full data lane refuses data but still takes control frames, up to
     * their own bound, and the writer sends every one before that data. */
    int pipe_fds[2]; assert(pipe(pipe_fds) == 0);
    assert(fcntl(pipe_fds[0], F_SETFL, O_NONBLOCK) == 0);
    pthread_mutex_lock(&park_mu); parked_pipe = pipe_fds[1]; pthread_mutex_unlock(&park_mu);
    lane_batch batch = {.f = f, .remote = &remote, .depth = depth, .raw = raw, .fd = fd, .parked_read = pipe_fds[0], .big = big};
    atomic_store(&step, "lanes: stalled write, then fill both lanes");
    stall_and_queue(&batch, fd);
    size_t bigs = batch.sent, smalls = depth - batch.queued;
    atomic_store(&step, "lanes: read the stalled frame, control, then data");
    assert(atomic_load(&d->data_dropped) == 1 && atomic_load(&d->control_dropped) == 1);
    assert(atomic_load(&d->dropped) == 2 && atomic_load(&b->shared.stats.send_errors) == 2);
    expect_order(raw, buf, &batch, FIPSD_TCP_CONTROL_DEPTH);
    assert(atomic_load(&d->control_sent) == FIPSD_TCP_CONTROL_DEPTH);
    puts("lanes: full data lane still queues control, written before the queued data; per-lane refusals: ok");
    /* Deliberate close drains both lanes in the same order, then closes. */
    batch.close = true;
    atomic_store(&step, "lanes: stalled write, fill both lanes, close");
    stall_and_queue(&batch, fd);
    bigs += batch.sent; smalls += depth - batch.queued;
    pthread_mutex_lock(&park_mu); parked_pipe = -1; pthread_mutex_unlock(&park_mu);
    close(pipe_fds[0]); close(pipe_fds[1]);
    atomic_store(&step, "lanes: read the drained lanes after close");
    expect_order(raw, buf, &batch, FIPSD_TCP_CONTROL_DEPTH);
    atomic_store(&step, "lanes: EOF after the drained lanes");
    size_t n = 0; assert(fipsd_stream_read(raw, buf, UINT16_MAX, &n) == 0);
    atomic_store(&step, "lanes: pool drained after close");
    pool_drained(b); tcp_fd_close(raw);
    assert(atomic_load(&d->control_sent) == 2 * FIPSD_TCP_CONTROL_DEPTH);
    assert(atomic_load(&b->shared.stats.packets_sent) == bigs + 2 * FIPSD_TCP_CONTROL_DEPTH + smalls);
    free(big); free(buf);
    puts("lanes: deliberate close drains control, then data, then EOF: ok");
    assert(go_channel_send(f->done, f) == 0);
}
static void admission_limits(void *arg)
{
    fixture *f = arg; uint8_t msg[114] = {1, 0, 110, 0};
    assert(f->dial->ops->send(f->dial, &f->ba, msg, sizeof msg) == -1);
    assert(!atomic_load(&f->dial->shared->stats.send_errors)); /* NotConnected, not enqueue failure */
    assert(f->a->ops->connect_async(f->a, &f->ba) == 0);
    free(event(f->ea, FIPSD_TRANSPORT_CONNECTED));
    assert(f->a->ops->send(f->a, &f->ba, msg, sizeof msg) == 0);
    free(event(f->eb, FIPSD_TRANSPORT_PACKET));
    int rejected = raw_connect(f); uint8_t byte;
    assert(gof_read(rejected, &byte, 1) <= 0); tcp_fd_close(rejected);
    fipsd_transport_stats_view b = fipsd_tcp_stats_snapshot(f->b);
    assert(b.connections_rejected == 1 && b.source_rejected == 0 && b.connections_accepted == 1);
    /* Both caps are at one: upstream's global gate wins, not the source gate. */
    tcp_endpoint *items = NULL; size_t n = 0; assert(tcp_resolve(&f->ba, true, &items, &n));
    tcp_endpoint reserved = items[0]; free(items);
    if (reserved.address.ss_family == AF_INET) ((struct sockaddr_in *)&reserved.address)->sin_port = 0;
    else ((struct sockaddr_in6 *)&reserved.address)->sin6_port = 0;
    int fd = socket(reserved.address.ss_family, SOCK_STREAM, IPPROTO_TCP); assert(fd >= 0);
    assert(bind(fd, (struct sockaddr *)&reserved.address, reserved.len) == 0);
    assert(getsockname(fd, (struct sockaddr *)&reserved.address, &reserved.len) == 0);
    fips_transport_addr refused; assert(tcp_endpoint_addr(&reserved, &refused));
    tcp_fd_close(fd); /* a closed loopback port replies with RST on both OSes */
    assert(f->dial->ops->connect_async(f->dial, &refused) == 0);
    free(event(f->ed, FIPSD_TRANSPORT_DISCONNECTED)); /* real ECONNREFUSED */
    fipsd_transport_stats_view d = fipsd_tcp_stats_snapshot(f->dial);
    assert(d.connect_refused == 1 && !d.connect_timeouts && !d.send_errors && !d.pool_outbound);
    puts("accounting: global-before-source gate, NotConnected, real refused connect: ok");
    assert(go_channel_send(f->done, f) == 0);
}
/* b's first-frame deadline runs from its accept of the connection, so a client
 * that only starts sending after the host stalled it for first_frame_ms loses
 * the race to a DISCONNECTED, and a deadline that fires is the behaviour under
 * test, not an error. One connection: a frame, then silence. True only when b
 * took the frame (PACKET) and reclaimed the connection no sooner than idle_ms
 * after it was written; false when the first-frame deadline won, which
 * DISCONNECTED (the only event that ends the wait) and b's deadline counter
 * identify. */
static bool frame_then_idle(fixture *f, uint64_t idle_ms)
{
    uint8_t msg[114] = {1, 0, 110, 0};
    int raw = raw_connect(f);
    uint64_t sent = fipsd_transport_now_ms(); /* b stamps the frame after this */
    ssize_t wrote = gof_write(raw, msg, sizeof msg); /* fails once b has closed the socket */
    bool packet = false;
    for (;;) {
        fipsd_transport_event *e = receive(f->eb); assert(e);
        fipsd_transport_event_kind kind = e->kind; free(e);
        if (kind == FIPSD_TRANSPORT_DISCONNECTED) break;
        if (kind == FIPSD_TRANSPORT_PACKET) packet = true;
        else assert(kind == FIPSD_TRANSPORT_BECAME_PRESENT || kind == FIPSD_TRANSPORT_CONNECTED);
    }
    uint64_t gone = fipsd_transport_now_ms();
    pool_drained(f->b->user); tcp_fd_close(raw);
    return packet && wrote == (ssize_t)sizeof msg && gone - sent >= idle_ms;
}
static void deadlines(void *arg)
{
    fixture *f = arg; tcp_instance *b = f->b->user;
    /* Never sends. b cannot accept before this connect starts, so its first-frame
     * deadline cannot fire sooner than first_frame_ms after this timestamp; that
     * bound is exact however long setup takes. Firing at all is the DISCONNECTED;
     * receive()'s 15 s is the late bound, under the 30 s default b keeps when its
     * configured deadline is ignored. */
    uint64_t armed = fipsd_transport_now_ms();
    int raw = raw_connect(f);
    peer_removed(f); tcp_fd_close(raw); /* no first frame */
    assert(fipsd_transport_now_ms() - armed >= b->config.first_frame_ms);
    /* A frame, then silence: the idle deadline runs from the frame, so it is
     * measured from the frame. Starved past first_frame_ms the attempt is lost
     * to the first-frame deadline instead, and is repeated: a deadline that
     * fires early every time still fails here, one that fires once because the
     * host stalled does not. */
    unsigned attempts = 0; bool reclaimed = false;
    while (!reclaimed && attempts < 5) { ++attempts; reclaimed = frame_then_idle(f, b->config.idle_ms); }
    if (attempts > 1) printf("note: %u attempt(s) lost to the first-frame deadline on a stalled host\n", attempts - 1);
    if (!reclaimed) fprintf(stderr, "no frame outlived the first-frame deadline and then idled out in %u attempts\n", attempts);
    assert(reclaimed);
    assert(atomic_load(&b->shared.diagnostics.deadlines) == 1 + attempts);
    assert(atomic_load(&b->shared.stats.recv_errors) == 0);
    puts("inbound deadlines: silent first frame and post-frame idle reclaim slots without sleeps: ok");
    assert(go_channel_send(f->done, f) == 0);
}
static void notification_pressure(void *arg)
{
    fixture *f = arg;
    free(event(f->ea, FIPSD_TRANSPORT_BECAME_PRESENT));
    for (unsigned i = 0; i < 64; ++i) {
        fipsd_transport_event *e = calloc(1, sizeof *e); assert(e);
        e->kind = FIPSD_TRANSPORT_BECAME_PRESENT; e->id.value = 77;
        assert(go_channel_try_send(f->ea, e) == 0);
    }
    assert(f->a->ops->connect_async(f->a, &f->ba) == 0);
    peer_removed(f); /* the unpublished outbound connection has closed its fd */
    f->a->ops->close_connection(f->a, &f->ba); /* cancel its backpressured exit event */
    tcp_instance *a = f->a->user;
    for (;;) {
        nsync_mu_lock(&a->mu); bool empty = !a->connections; nsync_mu_unlock(&a->mu);
        if (empty) break;
        (void)receive(a->changed);
    }
    for (unsigned i = 0; i < 64; ++i) {
        fipsd_transport_event *e = receive(f->ea); assert(e && e->id.value == 77); free(e);
    }
    void *v = NULL; assert(go_channel_try_receive(f->ea, &v) != 0);
    assert(!fipsd_tcp_connected_count(f->a));
    puts("control backpressure: unpublished connect tears down; explicit close cancels exit event; no stale CONNECTED: ok");
    assert(go_channel_send(f->done, f) == 0);
}
static int hold_dial(void *user, int fd, const fips_transport_addr *to, uint64_t deadline, int *error)
{
    (void)fd; (void)to; (void)deadline; (void)error;
    fixture *f = user;
    assert(go_channel_send(f->dial_held, f) == 0);
    assert(receive(f->dial_release) == f);
    return 0;
}
static void stale_disconnect(void *arg)
{
    fixture *f = arg; fipsd_transport *a = f->a;
    assert(a->ops->connect_async(a, &f->ba) == 0);
    assert(receive(f->dial_held) == f && go_channel_send(f->dial_release, f) == 0);
    free(event(f->ea, FIPSD_TRANSPORT_CONNECTED));
    uint8_t msg[114] = {1, 0, 110, 0};
    assert(a->ops->send(a, &f->ba, msg, sizeof msg) == 0);
    fipsd_transport_event *e = event(f->eb, FIPSD_TRANSPORT_PACKET);
    f->b->ops->close_connection(f->b, &e->address); free(e);
    pool_drained(a->user); pool_drained(f->b->user);

    /* The old owner's DISCONNECTED is still queued. Admit a replacement
     * for the same address and hold it before CONNECTED can be published. */
    assert(a->ops->connect_async(a, &f->ba) == 0 && receive(f->dial_held) == f);
    e = event(f->ea, FIPSD_TRANSPORT_DISCONNECTED);
    assert(e->id.value == a->id.value && fips_transport_addr_equal(&e->address, &f->ba));
    assert(a->ops->connection_state &&
           a->ops->connection_state(a, &e->address) == FIPSD_TRANSPORT_CONN_CONNECTING);
    free(e);
    assert(go_channel_send(f->dial_release, f) == 0);
    e = event(f->ea, FIPSD_TRANSPORT_CONNECTED);
    assert(a->ops->connection_state(a, &e->address) == FIPSD_TRANSPORT_CONN_CONNECTED);
    free(e);
    assert(a->ops->send(a, &f->ba, msg, sizeof msg) == 0);
    free(event(f->eb, FIPSD_TRANSPORT_PACKET));
    a->ops->close_connection(a, &f->ba);
    pool_drained(a->user);
    assert(a->ops->connection_state(a, &f->ba) == FIPSD_TRANSPORT_CONN_NONE);
    puts("stale disconnect: old event sees the replacement dial as connecting; replacement carries traffic: ok");
    assert(go_channel_send(f->done, f) == 0);
}
/* Hold accepted socket setup after the owner is pooled but before it can
 * establish. The blocking executor owns this wait, not the TCP pool lock. */
static GoChannel *inbound_held, *inbound_release;
static int hold_inbound(tcp_instance *u, int fd)
{
    assert(go_channel_send(inbound_held, u) == 0 && receive(inbound_release) == u);
    return tcp_socket_configure(u, fd);
}
static void adopt_inbound(void *arg)
{
    fixture *f = arg; fipsd_transport *b = f->b;
    for (unsigned via_dial = 0; via_dial < 2; ++via_dial) {
        int raw = raw_connect(f);
        tcp_endpoint local = {.len = sizeof local.address}; fips_transport_addr peer;
        assert(getsockname(raw, (struct sockaddr *)&local.address, &local.len) == 0);
        assert(tcp_endpoint_addr(&local, &peer));
        assert(receive(inbound_held) == b->user);
        if (via_dial) assert(b->ops->connect_async(b, &peer) == 0);
        else assert(b->ops->connection_state(b, &peer) == FIPSD_TRANSPORT_CONN_CONNECTING);
        assert(go_channel_send(inbound_release, b->user) == 0);
        fipsd_transport_event *e = event(f->eb, FIPSD_TRANSPORT_CONNECTED);
        assert(fips_transport_addr_equal(&e->address, &peer)); free(e);
        assert(b->ops->connection_state(b, &peer) == FIPSD_TRANSPORT_CONN_CONNECTED);
        tcp_fd_close(raw);
        peer_removed(f);
    }
    puts("inbound adoption: state query and connect both get an establishment wakeup: ok");
    assert(go_channel_send(f->done, f) == 0);
}
/* Drive the real watcher and listener. The fatal error is released only
 * after a real socket accepted after the transient failures delivers a frame. */
static GoChannel *fail_accept;
static _Atomic size_t accept_calls;
static gof_socket_t inject_accept(gof_socket_t fd, struct sockaddr *sa, socklen_t *len, int timeout)
{
    static const int transient[] = {EINTR, ECONNABORTED, EPROTO, EMFILE, ENOBUFS};
    size_t call = atomic_fetch_add(&accept_calls, 1);
    size_t count = sizeof transient / sizeof transient[0];
    if (call == count + 1) {
        assert(receive(fail_accept));
        fipsd_io_set_errno(EBADF);
    } else if (call < count) {
        fipsd_io_set_errno(transient[call]);
    } else {
        return gof_accept(fd, sa, len, timeout);
    }
    return GOF_INVALID_SOCKET;
}
static void accept_errors(void *arg)
{
    fixture *f = arg;
    free(event(f->eb, FIPSD_TRANSPORT_BECAME_PRESENT));
    int raw = raw_connect(f);
    uint8_t msg[114] = {1, 0, 110, 0};
    assert(gof_write(raw, msg, sizeof msg) == sizeof msg);
    fipsd_transport_event *e = event(f->eb, FIPSD_TRANSPORT_PACKET);
    assert(e->size == sizeof msg && !memcmp(e->bytes, msg, sizeof msg));
    free(e);
    assert(go_channel_send(fail_accept, f) == 0);
    free(event(f->eb, FIPSD_TRANSPORT_BECAME_ABSENT));
    size_t n = 0;
    assert(gof_read(raw, &n, 1) == 0);
    tcp_fd_close(raw);
    puts("accept errors: transient failures allow a later frame; fatal failure reports binding loss: ok");
    assert(go_channel_send(f->done, f) == 0);
}
static void lifecycle(const char *bind_addr, unsigned mode)
{
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.workers = 2; rc.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&rc); assert(rt);
    fixture f = {.ea = go_channel_create(64), .eb = go_channel_create(64), .ed = go_channel_create(64), .done = go_channel_create(1)};
    fipsd_tcp_config c; fipsd_tcp_config_default(&c); c.bind_addr = bind_addr; c.max_outbound_connections = 1;
    c.max_inbound_connections = c.max_inbound_per_source = 0;
    c.mtu = 1280; c.recv_buf_size = c.send_buf_size = 4096;
    fipsd_stream_dialer held = {.via = &f.ba, .upgrade = hold_dial, .user = &f};
    if (mode == 6) {
        f.dial_held = go_channel_create(1); f.dial_release = go_channel_create(1);
        assert(f.dial_held && f.dial_release);
        c.dialer = &held;
    }
    f.a = fipsd_tcp_create((fips_transport_id){1}, "a", &c);
    c.dialer = NULL;
    if (mode == 1) c.first_frame_ms = c.idle_ms = 100;
    c.mtu = mode == 4 ? 60000 : 128; c.max_outbound_connections = 0; c.max_inbound_connections = mode == 3 ? 1 : 2; c.max_inbound_per_source = 1;
    f.b = fipsd_tcp_create((fips_transport_id){2}, "b", &c);
    c.bind_addr = NULL; c.max_outbound_connections = 1; f.dial = fipsd_tcp_create((fips_transport_id){3}, "dial", &c);
    assert(f.a && f.b && f.dial);
    if (mode == 5) {
        fail_accept = go_channel_create(1); assert(fail_accept);
        atomic_store(&accept_calls, 0);
        ((tcp_instance *)f.b->user)->accept_socket = inject_accept;
    }
    if (mode == 7) {
        inbound_held = go_channel_create(1); inbound_release = go_channel_create(1);
        assert(inbound_held && inbound_release);
        ((tcp_instance *)f.b->user)->configure_accepted_socket = hold_inbound;
    }
    watched[0] = f.a; watched[1] = f.b; watched[2] = f.dial;
    atomic_store(&step, mode == 7 ? "inbound adoption" : mode == 6 ? "stale disconnect" : mode == 5 ? "accept errors" : mode == 4 ? "lanes: start" : mode == 3 ? "admission limits" : mode == 2 ? "notification pressure" :
                        mode == 1 ? "deadlines" : "scenario");
    fipsd_subsystem sub = {.name = "tcp-test", .start = start, .stop = stop, .user = &f};
    assert(!fipsd_runtime_register(rt, &sub) && !fipsd_runtime_start(rt));
    assert(receive(fipsd_tcp_bound(f.a)) && receive(fipsd_tcp_bound(f.b)) && receive(fipsd_tcp_bound(f.dial)));
    assert(fipsd_tcp_address(f.b, &f.ba));
    void (*run)(void *) = mode == 7 ? adopt_inbound : mode == 6 ? stale_disconnect : mode == 5 ? accept_errors : mode == 4 ? lanes :
        mode == 3 ? admission_limits : mode == 2 ? notification_pressure : mode == 1 ? deadlines : scenario;
    assert(fipsd_runtime_spawn(rt, run, &f) == 0 && receive(f.done));
    fipsd_runtime_shutdown(rt); assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    assert(!atomic_load(&f.a->shared->stats.pool_outbound) && !atomic_load(&f.b->shared->stats.pool_inbound));
    watched[0] = watched[1] = watched[2] = NULL;
    fipsd_runtime_destroy(rt); fipsd_tcp_destroy(f.a); fipsd_tcp_destroy(f.b); fipsd_tcp_destroy(f.dial);
    if (mode == 5) go_channel_unref(fail_accept);
    if (mode == 6) { go_channel_unref(f.dial_held); go_channel_unref(f.dial_release); }
    if (mode == 7) { go_channel_unref(inbound_held); go_channel_unref(inbound_release); }
    GoChannel *channels[] = {f.ea, f.eb, f.ed, f.done};
    for (size_t i = 0; i < 4; ++i) { void *v; while (go_channel_try_receive(channels[i], &v) == 0) free(v); go_channel_unref(channels[i]); }
}
int main(void)
{
    (void)fipsd_test_tmpdir(NULL); framing(); config(); lifecycle("127.0.0.1:0", 0); lifecycle("[::1]:0", 0);
    lifecycle("127.0.0.1:0", 1); lifecycle("127.0.0.1:0", 2); lifecycle("127.0.0.1:0", 3);
    lifecycle("127.0.0.1:0", 4); lifecycle("127.0.0.1:0", 5);
    lifecycle("127.0.0.1:0", 6); lifecycle("127.0.0.1:0", 7); return 0;
}
