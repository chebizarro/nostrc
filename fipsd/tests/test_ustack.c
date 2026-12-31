/* The userspace TCP stack (nostrc-n64iq.3, ustack/ustack.h): two in-process
 * nodes over the loopback transport, each with its IPv6 shim on a packet pipe
 * and one ustack serving both pipes, so every segment crosses the real shims,
 * sessions and the mesh link. The applications are plain threads with
 * blocking descriptors. Covers:
 *   1. echo of PAYLOAD bytes both ways at once (A -> [B]:7000, B -> [A]:7001),
 *      with next to no retransmissions: nothing is lost (nostrc-0fqh4);
 *   2. STREAMS concurrent echoed streams A -> [B]:7002;
 *   3. a peer that closes mid-stream: B reads a little and closes while A
 *      keeps writing; B's stack resets, A's writes fail with EPIPE and its
 *      reads end;
 *   4. half-close: A sends and shuts down its side; B reads to the end, then
 *      answers on the still-open direction and closes;
 *   5. RSTs and refusals: a closed port (ECONNREFUSED), a closed listener, a
 *      port in use, a local address no pipe holds;
 *   6. quiesce once every stream is closed.
 * No SIGPIPE is raised along the way (nostrc-n64iq.4), on any platform. With
 * the argument "tcp" the descriptors are the loopback TCP pairs every
 * platform falls back to instead of the local stream pairs (AF_UNIX); on
 * Windows they are loopback TCP pairs either way (nostrc-r3nqp).
 * Every wait is a channel receive, a parked fiber or a socket call bounded
 * by APP_WAIT_MS (ustack_app.h); no sleeps, no polling. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include "ustack/internal.h"   /* ustack_stream_force_loopback, ustack_test_drop_out */
#include <pthread.h>
#include <time.h>

#define PAYLOAD (4u * 1024u * 1024u)
#define STREAMS 16u
#define STREAM_BYTES (256u * 1024u)
#define SCENARIO1_REXMITS 8u   /* see scenario 1 */

static void *writer(void *arg)   /* bytes of the pattern, then half-close */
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
static void *echoer(void *arg)   /* echo until end of stream, then half-close */
{
    job *j = arg;
    uint8_t buf[32768];
    size_t total = 0;
    for (;;) {
        ssize_t n = app_recv(j->fd, buf, sizeof buf);
        if (n < 0 && app_errno() == EINTR) continue;
        CHECK(n >= 0);
        if (n == 0) break;
        CHECK(write_all(j->fd, buf, (size_t)n) == 0);
        total += (size_t)n;
    }
    CHECK(total == j->bytes);
    CHECK(shutdown(j->fd, SHUT_WR) == 0);
    return NULL;
}
static void read_verify(gof_socket_t fd, size_t bytes, uint32_t seed)
{
    uint8_t buf[32768];
    size_t got = 0;
    for (;;) {
        ssize_t n = app_recv(fd, buf, sizeof buf);
        if (n < 0 && app_errno() == EINTR) continue;
        CHECK(n >= 0);
        if (n == 0) break;
        for (ssize_t i = 0; i < n; ++i)
            if (buf[i] != pattern(seed, got + (size_t)i)) { fprintf(stderr, "mismatch at %zu\n", got + (size_t)i); abort(); }
        got += (size_t)n;
    }
    CHECK(got == bytes);
}
/* One echoed stream from `from` to [to]:port on `l`. */
typedef struct session {
    fipsd_ustack *st; fipsd_ustack_listener *l; const fips_ipv6_address *from, *to;
    uint16_t port; size_t bytes; uint32_t seed;
} session;
static void *session_run(void *arg)
{
    session *s = arg;
    gof_socket_t c = fipsd_ustack_connect(s->st, s->from, s->to, s->port, WAIT_MS);
    CHECK(c != GOF_INVALID_SOCKET);
    fips_ipv6_address peer;
    gof_socket_t a = fipsd_ustack_accept(s->l, &peer, WAIT_MS);   /* concurrent sessions may swap servers: the echo does not mind */
    CHECK(a != GOF_INVALID_SOCKET);
    CHECK(!memcmp(peer.bytes, s->from->bytes, 16));
    bound(c); bound(a);
    job je = {a, s->bytes, s->seed, 0}, jw = {c, s->bytes, s->seed, 0};
    pthread_t e, w;
    CHECK(pthread_create(&e, NULL, echoer, &je) == 0);
    CHECK(pthread_create(&w, NULL, writer, &jw) == 0);
    read_verify(c, s->bytes, s->seed);
    CHECK(pthread_join(w, NULL) == 0 && pthread_join(e, NULL) == 0);
    CHECK(app_close(c) == 0 && app_close(a) == 0);
    return NULL;
}
/* The pair's kind, seen from the application's end: AF_UNIX for the POSIX
 * local pairs, AF_INET for the loopback TCP pairs (always on Windows). */
static int pair_family(gof_socket_t fd)
{
    struct sockaddr_storage peer;
    socklen_t len = sizeof peer;
    memset(&peer, 0, sizeof peer);
    CHECK(getpeername(fd, (struct sockaddr *)&peer, &len) == 0);
    return peer.ss_family;
}
static void *write_until_error(void *arg)
{
    job *j = arg;
    uint8_t buf[16384];
    for (size_t off = 0;; off += sizeof buf) {
        for (size_t i = 0; i < sizeof buf; ++i) buf[i] = pattern(j->seed, off + i);
        if ((j->error = write_all(j->fd, buf, sizeof buf)) != 0) return NULL;
    }
}

static _Atomic(const fips_ipv6_address *) ack_receiver;
static _Atomic int64_t small_sent_us;   /* 0: not sent yet, -1: retransmission came first */

static int64_t monotonic_us(void)
{
    struct timespec t;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static bool withhold_acks(void *arg, uint8_t *p, size_t len, bool retransmission)
{
    (void)arg;
    const fips_ipv6_address *receiver = atomic_load(&ack_receiver);
    if (!receiver || len < 60 || p[6] != 6) return false;
    /* There is just one established flow; the receiver isn't writing. */
    if (!memcmp(p + 8, receiver->bytes, 16)) return true;
    size_t header = 40u + (size_t)(p[52] >> 4) * 4u;
    if (atomic_load(&small_sent_us) == 0) {
        if (retransmission) atomic_store(&small_sent_us, -1);
        else if (len == header + 1 && p[header] == '!') atomic_store(&small_sent_us, monotonic_us());
    }
    return false;
}

static void check_small_write(world *w, bool passive)
{
    fipsd_ustack_listener *l = fipsd_ustack_listen(w->st, &w->b.our, 0); CHECK(l);
    gof_socket_t c = fipsd_ustack_connect(w->st, &w->a.our, &w->b.our,
                                          fipsd_ustack_listener_port(l), WAIT_MS);
    CHECK(c != GOF_INVALID_SOCKET);
    gof_socket_t s = fipsd_ustack_accept(l, NULL, WAIT_MS); CHECK(s != GOF_INVALID_SOCKET);
    bound(c); bound(s);
    gof_socket_t tx = passive ? s : c, rx = passive ? c : s;
    atomic_store(&small_sent_us, 0);
    atomic_store(&ack_receiver, passive ? &w->a.our : &w->b.our);
    uint8_t first[1100], received[sizeof first];
    memset(first, 'b', sizeof first);
    CHECK(write_all(tx, first, sizeof first) == 0);
    for (size_t got = 0; got < sizeof received;) {
        ssize_t n = app_recv(rx, received + got, sizeof received - got);
        if (n < 0 && app_errno() == EINTR) continue;
        CHECK(n > 0);
        got += (size_t)n;
    }
    CHECK(!memcmp(first, received, sizeof first));
    /* The first write is on the wire, but its ACK cannot reach the sender.
     * Don't close or shut down tx to flush the second write. */
    uint64_t out_full = fipsd_ustack_counters_read(w->st).out_full;
    int64_t start = monotonic_us();
    CHECK(write_all(tx, (const uint8_t *)"!", 1) == 0);
    /* Socket readiness is only a bounded delivery check. Timing is measured
     * at the ustack output, independent of when the reader is scheduled. */
    enum { FAST_TICK_US = 250000, DELIVERY_WAIT_MS = 1000 };
#if defined(_WIN32)
    WSAPOLLFD readable = {.fd = (SOCKET)rx, .events = POLLRDNORM};
    int ready = WSAPoll(&readable, 1, DELIVERY_WAIT_MS);
#else
    struct pollfd readable = {.fd = rx, .events = POLLIN};
    int ready;
    do { ready = poll(&readable, 1, DELIVERY_WAIT_MS); } while (ready < 0 && errno == EINTR);
#endif
    uint8_t small = 0;
    ssize_t n = ready > 0 ? app_recv(rx, &small, 1) : 0;
    int64_t sent = atomic_load(&small_sent_us);
    fprintf(stderr, "%s: small write with ACKs withheld: poll=%d recv=%zd, %s (%.3f ms)\n",
            passive ? "accept" : "connect", ready, n,
            sent < 0 ? "retransmission first" : sent == 0 ? "no wire output" : "wire output",
            sent > 0 ? (double)(sent - start) / 1000.0 : 0.0);
    CHECK(n == 1 && small == '!');
    CHECK(sent >= start && sent - start < FAST_TICK_US);   /* TCP_FAST_INTERVAL */
    CHECK(fipsd_ustack_counters_read(w->st).out_full == out_full);
    atomic_store(&ack_receiver, NULL);
    CHECK(app_close(c) == 0 && app_close(s) == 0);
    fipsd_ustack_listener_close(l);
    CHECK(fipsd_ustack_quiesce(w->st, WAIT_MS) == 0);
}

int main(int argc, char **argv)
{
    app_watch_sigpipe();
    bool tcp = argc > 1 && !strcmp(argv[1], "tcp");
    if (tcp) ustack_stream_force_loopback(true);
    world w;
    world_init(&w, NULL);
    fipsd_ustack *st = w.st;
    tn *const pa = &w.a, *const pb = &w.b;
    errno = 0; CHECK(!fipsd_ustack_create(NULL) && errno == EBUSY);   /* one per process */
    /* Before start: nothing runs the stack. */
    fips_ipv6_address nowhere = {{0xfd}};
    errno = 0; CHECK(fipsd_ustack_connect(st, NULL, &nowhere, 1, WAIT_MS) == GOF_INVALID_SOCKET && errno == ENETDOWN);
    bool nodelay = argc > 1 && !strcmp(argv[1], "nodelay");
    if (nodelay) ustack_test_drop_out(withhold_acks, NULL);
    world_up(&w);
    if (nodelay) {
        check_small_write(&w, false);
        check_small_write(&w, true);
        CHECK(app_sigpipes == 0);
        fipsd_runtime_shutdown(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
        world_destroy(&w);
        ustack_test_drop_out(NULL, NULL);
        return 0;
    }
    errno = 0; CHECK(fipsd_ustack_attach(st, pa->pipe) == -1 && errno == EALREADY);
    tn a = *pa, b = *pb;   /* addresses and pipes, read-only from here */

    /* 1. Both directions at once, PAYLOAD bytes each, echoed and verified. */
    fipsd_ustack_listener *lb = fipsd_ustack_listen(st, &b.our, 7000); CHECK(lb && fipsd_ustack_listener_port(lb) == 7000);
    fipsd_ustack_listener *la = fipsd_ustack_listen(st, &a.our, 7001); CHECK(la);
    errno = 0; CHECK(!fipsd_ustack_listen(st, &b.our, 7000) && errno == EADDRINUSE);
    session s1 = {st, lb, &a.our, &b.our, 7000, PAYLOAD, 1}, s2 = {st, la, &b.our, &a.our, 7001, PAYLOAD, 2};
    pthread_t t1, t2;
    fipsd_ustack_counters k0 = fipsd_ustack_counters_read(st);
    struct timespec c0, c1;
    clock_gettime(CLOCK_MONOTONIC, &c0);
    CHECK(pthread_create(&t1, NULL, session_run, &s1) == 0 && pthread_create(&t2, NULL, session_run, &s2) == 0);
    CHECK(pthread_join(t1, NULL) == 0 && pthread_join(t2, NULL) == 0);
    clock_gettime(CLOCK_MONOTONIC, &c1);
    /* Nothing is lost in process, so nothing should go twice. Both directions
     * window-limited made about 1,000 retransmissions (nostrc-0fqh4): lwIP read
     * the ACK field of bare ACKs outside its window as duplicate ACKs, and
     * answered every one at the window's edge, so the two ends' answers
     * tripped spurious fast retransmits, each turned by NewReno's partial ACKs
     * into half a window of resends. Quiesced first, so the closing
     * segments count here too. */
    CHECK(fipsd_ustack_quiesce(st, WAIT_MS) == 0);
    fipsd_ustack_counters k1 = fipsd_ustack_counters_read(st);
    double secs = (double)(c1.tv_sec - c0.tv_sec) + (double)(c1.tv_nsec - c0.tv_nsec) / 1e9;
    printf("1. retransmits=%llu partial_acks=%llu oow_acks=%llu frames_out=%llu, %.2f s (%.0f Mbit/s each way)\n",
           (unsigned long long)(k1.retransmits - k0.retransmits), (unsigned long long)(k1.partial_acks - k0.partial_acks),
           (unsigned long long)(k1.oow_acks - k0.oow_acks), (unsigned long long)(k1.frames_out - k0.frames_out),
           secs, 2.0 * PAYLOAD * 8 / secs / 1e6);
    CHECK(k1.retransmits - k0.retransmits <= SCENARIO1_REXMITS);
    puts("1. 4 MiB echoed both ways at once: ok");

    /* 2. Many concurrent streams. */
    fipsd_ustack_listener *lm = fipsd_ustack_listen(st, NULL, 7002); CHECK(lm);   /* every pipe */
    session many[STREAMS]; pthread_t tm[STREAMS];
    for (unsigned i = 0; i < STREAMS; ++i) {
        many[i] = (session){st, lm, &a.our, &b.our, 7002, STREAM_BYTES, 100 + i};
        CHECK(pthread_create(&tm[i], NULL, session_run, &many[i]) == 0);
    }
    for (unsigned i = 0; i < STREAMS; ++i) CHECK(pthread_join(tm[i], NULL) == 0);
    printf("2. %u concurrent streams of %u KiB echoed: ok\n", STREAMS, STREAM_BYTES / 1024u);

    /* 3. B reads a little and closes while A keeps writing: B's stack resets
     * the connection (bytes for a closed descriptor), A's writes fail. */
    fipsd_ustack_counters before = fipsd_ustack_counters_read(st);
    fipsd_ustack_listener *lr = fipsd_ustack_listen(st, &b.our, 7003); CHECK(lr);
    gof_socket_t c3 = fipsd_ustack_connect(st, &a.our, &b.our, 7003, WAIT_MS); CHECK(c3 != GOF_INVALID_SOCKET);
    gof_socket_t a3 = fipsd_ustack_accept(lr, NULL, WAIT_MS); CHECK(a3 != GOF_INVALID_SOCKET);
    bound(c3); bound(a3);
#if defined(_WIN32)
    const int local_family = AF_INET;
#else
    const int local_family = AF_UNIX;
#endif
    CHECK(pair_family(c3) == (tcp ? AF_INET : local_family) && pair_family(a3) == pair_family(c3));
    job jr = {c3, 0, 3, 0};
    pthread_t tr;
    CHECK(pthread_create(&tr, NULL, write_until_error, &jr) == 0);
    {
        uint8_t buf[65536]; size_t got = 0;
        while (got < sizeof buf) { ssize_t n = app_recv(a3, buf + got, sizeof buf - got); CHECK(n > 0); got += (size_t)n; }
        for (size_t i = 0; i < got; ++i) CHECK(buf[i] == pattern(3, i));
    }
    CHECK(app_close(a3) == 0);
    CHECK(pthread_join(tr, NULL) == 0);
    CHECK(jr.error == EPIPE || jr.error == ECONNRESET || jr.error == ECONNABORTED);
    {
        uint8_t buf[256]; ssize_t n;
        while ((n = app_recv(c3, buf, sizeof buf)) > 0) {}
        CHECK(n == 0 || app_errno() == ECONNRESET || app_errno() == ECONNABORTED);
    }
    CHECK(app_close(c3) == 0);
    fipsd_ustack_counters after = fipsd_ustack_counters_read(st);
    CHECK(after.aborts > before.aborts && after.resets > before.resets);
    puts("3. peer closed mid-stream: reset, the writer's writes fail: ok");

    /* 4. Half-close: A's request and FIN, then B's answer on the open side. */
    fipsd_ustack_listener *lh = fipsd_ustack_listen(st, &b.our, 0); CHECK(lh);
    uint16_t hport = fipsd_ustack_listener_port(lh); CHECK(hport != 0);
    gof_socket_t c4 = fipsd_ustack_connect(st, &a.our, &b.our, hport, WAIT_MS); CHECK(c4 != GOF_INVALID_SOCKET);
    gof_socket_t a4 = fipsd_ustack_accept(lh, NULL, WAIT_MS); CHECK(a4 != GOF_INVALID_SOCKET);
    bound(c4); bound(a4);
    job jq = {c4, 1u << 20, 4, 0};
    pthread_t tq;
    CHECK(pthread_create(&tq, NULL, writer, &jq) == 0);   /* 1 MiB, then shutdown(SHUT_WR) */
    read_verify(a4, 1u << 20, 4);                          /* to A's FIN */
    CHECK(pthread_join(tq, NULL) == 0);
    job ja = {a4, 1u << 20, 5, 0};
    CHECK(pthread_create(&tq, NULL, writer, &ja) == 0);   /* B answers after A's FIN */
    read_verify(c4, 1u << 20, 5);
    CHECK(pthread_join(tq, NULL) == 0);
    CHECK(app_close(c4) == 0 && app_close(a4) == 0);
    puts("4. half-close: request, FIN, answer on the open side: ok");

    /* 5. Refusals. */
    errno = 0; CHECK(fipsd_ustack_connect(st, &a.our, &b.our, 7999, WAIT_MS) == GOF_INVALID_SOCKET && errno == ECONNREFUSED);
    fipsd_ustack_listener_close(lb);
    errno = 0; CHECK(fipsd_ustack_connect(st, &a.our, &b.our, 7000, WAIT_MS) == GOF_INVALID_SOCKET && errno == ECONNREFUSED);
    errno = 0; CHECK(fipsd_ustack_connect(st, &nowhere, &b.our, 7001, WAIT_MS) == GOF_INVALID_SOCKET && errno == EADDRNOTAVAIL);
    errno = 0; CHECK(!fipsd_ustack_listen(st, &nowhere, 7005) && errno == EADDRNOTAVAIL);
    puts("5. closed port, closed listener, port in use, foreign address: refused");

    /* 6. Every stream closed: the stack quiesces. */
    CHECK(fipsd_ustack_quiesce(st, WAIT_MS) == 0);
    fipsd_ustack_counters k = fipsd_ustack_counters_read(st);
    fipsd_ipv6_shim_counters ka = fipsd_ipv6_shim_counters_read(pa->shim), kb = fipsd_ipv6_shim_counters_read(pb->shim);
    printf("ustack: frames_in=%llu frames_out=%llu out_full=%llu retransmits=%llu partial_acks=%llu oow_acks=%llu out_closed=%llu connects=%llu connected=%llu failed=%llu accepted=%llu resets=%llu aborts=%llu streams=%llu\n",
           (unsigned long long)k.frames_in, (unsigned long long)k.frames_out, (unsigned long long)k.out_full, (unsigned long long)k.retransmits,
           (unsigned long long)k.partial_acks, (unsigned long long)k.oow_acks,
           (unsigned long long)k.out_closed, (unsigned long long)k.connects, (unsigned long long)k.connected,
           (unsigned long long)k.connect_failed, (unsigned long long)k.accepted, (unsigned long long)k.resets,
           (unsigned long long)k.aborts, (unsigned long long)k.streams);
    printf("shims: A forwarded=%llu delivered=%llu clamped_out=%llu; B forwarded=%llu delivered=%llu clamped_out=%llu\n",
           (unsigned long long)ka.forwarded, (unsigned long long)ka.delivered, (unsigned long long)ka.clamped_out,
           (unsigned long long)kb.forwarded, (unsigned long long)kb.delivered, (unsigned long long)kb.clamped_out);
    unsigned streams = 2 + STREAMS + 2;
    CHECK(k.connected == streams && k.accepted == streams && k.connects == streams + 3 && k.connect_failed == 3);
    CHECK(k.quiesced == 2 && ka.clamped_out >= 1 && kb.clamped_out >= 1 && k.in_errors == 0);
    CHECK(k.retransmits < k.frames_out);   /* counted by lwIP's transmit hook (nostrc-n64iq.12) */
    CHECK(app_sigpipes == 0);

    fipsd_ustack_listener_close(la); fipsd_ustack_listener_close(lm); fipsd_ustack_listener_close(lr);
    /* lh is left open: the stop closes it and destroy frees it. */
    fipsd_runtime_shutdown(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
    errno = 0; CHECK(fipsd_ustack_connect(st, &a.our, &b.our, 7001, WAIT_MS) == GOF_INVALID_SOCKET && errno == ENETDOWN);
    world_destroy(&w);
    puts("userspace TCP over two nodes' packet pipes: ok");
    return 0;
}
