/* The application-facing side of the userspace TCP stack (ustack.h):
 * requests from application threads, the local stream pairs and the pump
 * fibers. No lwIP header here; the stack fiber (stack.c) owns lwIP. */
#define _DEFAULT_SOURCE 1
#define _DARWIN_C_SOURCE 1
#include "ustack/internal.h"
#include "fiber_errno.h"
#include "select.h"
#include "transport/sockos.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>     /* on Windows the Winsock stand-ins (src/compat/win32) */
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#if defined(_WIN32)
#include <windows.h>
#include <mstcpip.h>      /* SIO_TCP_INFO */
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include <linux/sockios.h>  /* SIOCOUTQ */
#elif defined(__APPLE__)
#include <netinet/tcp_fsm.h> /* TCPS_* for TCP_CONNECTION_INFO */
#endif

/* ---- stream pairs ----
 * The application gets one end of a local connected stream pair; the pumps
 * use the other. Neither end raises SIGPIPE: SO_NOSIGPIPE where the platform
 * has it (Apple, BSD) covers both ends, the pumps send with MSG_NOSIGNAL where
 * that exists (Linux; there the application's own writes need MSG_NOSIGNAL or
 * its own SIGPIPE disposition, which a library must not change), and Windows
 * has no SIGPIPE. Neither end is inherited by child processes.
 *   POSIX:   socketpair(AF_UNIX, SOCK_STREAM).
 *   Windows: the loopback TCP pair. Not AF_UNIX (nostrc-r3nqp): its streams
 *            lose end-of-stream wakeups. A receive posted as the peer shuts
 *            down, blocking or overlapped, can miss the shutdown and wait
 *            forever (or out SO_RCVTIMEO) with the end of stream queued; about
 *            1 stream in 200 on Windows 11 ARM64 with a bare pair, never on a
 *            loopback TCP pair. Both ends post such receives: the application,
 *            and pump up waiting for the application's end of stream.
 *   Either, when the above is unavailable: a loopback TCP pair (TCP_NODELAY),
 *   the accepted end checked against our own connecting socket. */
static _Atomic bool force_loopback;
void ustack_stream_force_loopback(bool on) { atomic_store(&force_loopback, on); }

static int sock_errno(void) { return gof_socket_errno(); }
static void quiet(gof_socket_t s)
{
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
#if defined(_WIN32)
    (void)SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
#else
    (void)fcntl(s, F_SETFD, FD_CLOEXEC);
#endif
}
static void close_both(gof_socket_t a, gof_socket_t b) { fipsd_socket_close(a); fipsd_socket_close(b); }
static int loopback_pair(gof_socket_t sv[2], uint16_t ports[2])
{
    struct sockaddr_in at = {.sin_family = AF_INET}, mine, peer;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof at;
    gof_socket_t l = socket(AF_INET, SOCK_STREAM, 0), c = GOF_INVALID_SOCKET, s = GOF_INVALID_SOCKET;
    if (l == GOF_INVALID_SOCKET) return -1;
    quiet(l);
    if (bind(l, (struct sockaddr *)&at, sizeof at) != 0 || listen(l, 4) != 0 ||
        getsockname(l, (struct sockaddr *)&at, &len) != 0 ||
        (c = socket(AF_INET, SOCK_STREAM, 0)) == GOF_INVALID_SOCKET) goto fail;
    quiet(c);
    if (connect(c, (struct sockaddr *)&at, sizeof at) != 0) goto fail;   /* loopback: completes at once */
    len = sizeof mine;
    if (getsockname(c, (struct sockaddr *)&mine, &len) != 0) goto fail;
    for (int tries = 0; tries < 4 && s == GOF_INVALID_SOCKET; ++tries) {   /* ours is queued: accept does not wait */
        len = sizeof peer;
        if ((s = accept(l, (struct sockaddr *)&peer, &len)) == GOF_INVALID_SOCKET) goto fail;
        if (peer.sin_port != mine.sin_port || peer.sin_addr.s_addr != mine.sin_addr.s_addr) {   /* another local process */
            fipsd_socket_close(s);
            s = GOF_INVALID_SOCKET;
        }
    }
    if (s == GOF_INVALID_SOCKET) { fipsd_io_set_errno(ECONNREFUSED); goto fail; }
    fipsd_socket_close(l);
    quiet(s);
    int one = 1;
    (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const void *)&one, sizeof one);
    (void)setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (const void *)&one, sizeof one);
    sv[0] = s; sv[1] = c;
    ports[0] = mine.sin_port; ports[1] = at.sin_port;   /* the application end's, the stack end's (the listener's) */
    return 0;
fail:
    { int e = sock_errno(); fipsd_socket_close(l); close_both(c, s); fipsd_io_set_errno(e ? e : EIO); }
    return -1;
}
#if !defined(_WIN32)
static int local_pair(gof_socket_t sv[2])
{
#ifdef SOCK_CLOEXEC
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return -1;
#else
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
#endif
    quiet(sv[0]); quiet(sv[1]);
    return 0;
}
#endif
int ustack_stream_pair(gof_socket_t *stack_end, gof_socket_t *app_end, bool *probe, uint16_t tcp_ports[2])
{
    gof_socket_t sv[2];
    tcp_ports[0] = tcp_ports[1] = 0;
#if defined(_WIN32)
    if (loopback_pair(sv, tcp_ports) != 0) return -1;
    *probe = false;
#else
    bool local = !atomic_load(&force_loopback) && local_pair(sv) == 0;
    if (!local && loopback_pair(sv, tcp_ports) != 0) return -1;
    *probe = local;
    if (gof_io_register_owned_fd(sv[0]) != 0) { int e = fipsd_io_errno(); close_both(sv[0], sv[1]); fipsd_io_set_errno(e); return -1; }
#endif
    *stack_end = sv[0]; *app_end = sv[1];
    return 0;
}
void ustack_stream_close_stack_end(gof_socket_t fd)
{
    (void)gof_io_reset_fd(fd);
    fipsd_socket_close(fd);
}
void ustack_stream_close(gof_socket_t fd) { fipsd_socket_close(fd); }
/* The cancel, which latches for later waits too, is what stops the pumps; the
 * shutdown is for the application. On POSIX only the write side: after
 * SHUT_RD Linux keeps queued bytes readable but sends no window update, so on
 * a loopback TCP pair a stack end that had advertised a zero window and was
 * then drained (pump up takes what its remaining credits allow) closes with
 * nothing unread, sends no RST, and its FIN_WAIT2 orphan answers the
 * application's window probes with that zero window until tcp_fin_timeout:
 * the application's writes block for a minute instead of failing. With the
 * read side open, each drain reopens the window, so the application's next
 * bytes are unread at the close or reach the closed end, and either resets
 * it. Windows keeps SD_BOTH: there, bytes queued or arriving after
 * SD_RECEIVE reset a TCP connection at once. */
void ustack_stream_hang_up(gof_socket_t fd)
{
#if defined(_WIN32)
    (void)shutdown(fd, SHUT_RDWR);
#else
    (void)shutdown(fd, SHUT_WR);
#endif
    (void)gof_io_cancel_fd(fd);
}
size_t ustack_stream_unread(gof_socket_t fd)
{
#if defined(_WIN32)
    u_long unread = 0;
    return ioctlsocket(fd, FIONREAD, &unread) == 0 ? (size_t)unread : 0;
#else
    int unread = 0;
    return ioctl(fd, FIONREAD, &unread) == 0 && unread > 0 ? (size_t)unread : 0;
#endif
}
/* One sample of the stack end's receive buffer (nostrc-7axc8): FIONREAD
 * counts bytes but not the application's end of stream, which pump up posts
 * only once its peek returns 0 and the scheduler has woken it. POSIX: a
 * non-blocking one-byte peek, under the same socket buffer lock as the
 * pump's peek and take, so it orders with them as FIONREAD did (conn_busy,
 * stack.c). Windows has no non-blocking flag for a call: bytes from
 * FIONREAD, and a socket that is readable with none is at its end (or
 * reset). An end of stream stays readable until the stack end shuts down its
 * own reading side, which it never does while pump up reads. */
ustack_fd_state ustack_stream_pending(gof_socket_t fd)
{
#if defined(_WIN32)
    u_long unread = 0;
    if (ioctlsocket(fd, FIONREAD, &unread) == 0 && unread) return USTACK_FD_DATA;
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(fd, &readable);
    struct timeval zero = {0, 0};
    return select(0, &readable, NULL, NULL, &zero) > 0 ? USTACK_FD_END : USTACK_FD_EMPTY;
#else
    uint8_t byte;
    ssize_t n = recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n > 0) return USTACK_FD_DATA;
    if (n == 0) return USTACK_FD_END;
    /* Nothing to peek, or an error (pump up reports it): told apart without
     * reading errno, which other fibers on this worker thread write. A socket
     * readable now has an error, or bytes or an end that came after the peek:
     * busy either way. */
    struct pollfd p = {.fd = fd, .events = POLLIN};
    return poll(&p, 1, 0) == 0 ? USTACK_FD_EMPTY : USTACK_FD_END;
#endif
}
/* nostrc-7axc8. On a loopback TCP pair the application's bytes and its FIN
 * can still be on their way when its write or shutdown returns: in its end's
 * send buffer (held behind the stack end's window, or by TCP_NOPUSH or
 * TCP_CORK), or between the two ends (macOS's loopback delivers from a
 * thread of its own), where the stack end shows nothing yet. Each leaves the
 * application end's send buffer only on the stack end's acknowledgement,
 * which follows its arrival in the stack end's receive buffer. So reading
 * this first and the stack end second cannot miss one (the order
 * nostrc-ip5iq gave the stack end and up_pending, one step further up).
 * The queries go to the application's descriptor, which only it may close:
 * a descriptor that no longer has the pair's two ports is not ours any more,
 * and the application closed its end. Checked after the query, so a query of
 * a reused descriptor is never taken (the pair's ports stay unique while the
 * stack end holds the connection). */
static bool app_end_is(gof_socket_t app, const uint16_t ports[2])
{
    struct sockaddr_in name, peer;
    socklen_t len = sizeof name;
    memset(&name, 0, sizeof name); memset(&peer, 0, sizeof peer);
    if (getsockname(app, (struct sockaddr *)&name, &len) != 0 || name.sin_family != AF_INET || name.sin_port != ports[0]) return false;
    len = sizeof peer;
    return getpeername(app, (struct sockaddr *)&peer, &len) == 0 && peer.sin_family == AF_INET && peer.sin_port == ports[1] &&
           name.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK);
}
int ustack_stream_app_unacked(gof_socket_t app, const uint16_t ports[2])
{
    bool unacked = false;
#if defined(__linux__)
    int queued = 0;   /* write_seq - snd_una: unsent and unacknowledged bytes, and the FIN */
    unacked = ioctl(app, SIOCOUTQ, &queued) == 0 && queued > 0;
#elif defined(__APPLE__)
    struct tcp_connection_info info;
    socklen_t len = sizeof info;
    memset(&info, 0, sizeof info);
    if (getsockopt(app, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &len) == 0)
        unacked = info.tcpi_snd_sbbytes > 0 || info.tcpi_state == TCPS_FIN_WAIT_1 ||
                  info.tcpi_state == TCPS_CLOSING || info.tcpi_state == TCPS_LAST_ACK;   /* bytes; the FIN */
#elif defined(_WIN32)
    /* Windows' loopback delivers and acknowledges within the send (measured
     * on Windows 11 ARM64), so this seldom shows anything; it has no count of
     * unsent bytes, which can only wait behind a window the stack end's full
     * buffer closed, and that buffer shows them. */
    TCP_INFO_v0 info;
    DWORD version = 0, got = 0;
    memset(&info, 0, sizeof info);
    if (WSAIoctl(app, SIO_TCP_INFO, &version, sizeof version, &info, sizeof info, &got, NULL, NULL) == 0)
        unacked = info.BytesInFlight > 0 || info.State == TCPSTATE_FIN_WAIT_1 ||
                  info.State == TCPSTATE_CLOSING || info.State == TCPSTATE_LAST_ACK;
#endif
    if (!app_end_is(app, ports)) return -1;
    return unacked ? 1 : 0;
}
/* A zero-length send fails with EPIPE once the other end of a POSIX
 * socketpair is closed or has shut down its reading side (Linux, macOS), and
 * succeeds after it only shut down its writing side. Nothing tells those
 * apart on a TCP pair (both are a FIN), so those pairs report *probe false. */
bool ustack_stream_app_gone(gof_socket_t fd)
{
#if defined(_WIN32)
    (void)fd;
    return false;
#else
    int flags = MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;   /* elsewhere SO_NOSIGPIPE (quiet) */
#endif
    if (send(fd, "", 0, flags) >= 0) return false;
    /* Runs on the stack fiber; other fibers on this worker write errno. */
    int error = fipsd_io_errno();
    return error == EPIPE || error == ECONNRESET || error == ENOTCONN;
#endif
}
/* The down pump's writes: never SIGPIPE (the application may have closed). */
static ssize_t pump_send(gof_socket_t fd, const uint8_t *b, size_t n)
{
#ifdef MSG_NOSIGNAL
    return gof_sendto(fd, b, n, MSG_NOSIGNAL, NULL, 0, -1);
#else
    return gof_write(fd, b, n);
#endif
}

/* ---- pumps ---- */
static _Atomic(ustack_seam_fn) g_seam;   /* ustack_test_seam */
static void *_Atomic g_seam_user;
void ustack_test_seam(ustack_seam_fn seam, void *user) { atomic_store(&g_seam_user, user); atomic_store(&g_seam, seam); }
void ustack_seam(ustack_seam_point point, const ustack_conn *c, bool busy)
{
    ustack_seam_fn seam = atomic_load(&g_seam);
    if (seam) seam(atomic_load(&g_seam_user), point, c, busy);
}
static void pump_exit(ustack_conn *c, int which, bool failed)
{
    ustack_msg *m = c->done[which];
    m->kind = USTACK_MSG_PUMP_DONE; m->conn = c; m->pump = which; m->failed = failed;
    if (go_channel_send(c->st->events, m) != 0) free(m);   /* the stack has gone; destroy frees c */
}
/* Application -> TCP, USTACK_CREDITS chunks in flight. Bytes are peeked
 * before they are taken off the descriptor and counted in up_pending before
 * the take, so at every instant each byte the application wrote is either
 * readable on fd or counted. The quiesce check samples the two in the
 * reverse order, fd first (conn_busy, stack.c), so it cannot miss a chunk in
 * transit between them (nostrc-ip5iq). */
static void pump_up(void *arg)
{
    ustack_conn *c = arg;
    bool failed = false;
    for (;;) {
        void *tok = NULL;
        if (go_channel_receive(c->credits, &tok) != 0 || !tok) break;   /* closed: the stack gave up */
        ustack_msg *m = malloc(sizeof *m + USTACK_CHUNK);
        if (!m) { failed = true; break; }
        ssize_t n = gof_recvfrom(c->fd, m->bytes, USTACK_CHUNK, MSG_PEEK, NULL, NULL, -1);
        if (n < 0 && fipsd_io_errno() == EINTR) { free(m); (void)go_channel_try_send(c->credits, tok); continue; }
        if (n > 0) {
            ustack_seam(USTACK_SEAM_PUMP_PEEKED, c, false);
            atomic_fetch_add_explicit(&c->up_pending, (uint64_t)n, memory_order_release);
            ssize_t got = gof_recvfrom(c->fd, m->bytes, (size_t)n, 0, NULL, NULL, 0);
            if (got != n) { free(m); failed = true; break; }   /* only this pump reads fd */
            ustack_seam(USTACK_SEAM_PUMP_TAKEN, c, false);
        }
        if (n < 0) { free(m); failed = true; break; }
        if (n == 0) ustack_seam(USTACK_SEAM_PUMP_EOF, c, false);
        memset(m, 0, sizeof *m);
        m->conn = c;
        m->kind = n > 0 ? USTACK_MSG_DATA : USTACK_MSG_SHUT;
        m->len = (size_t)n;
        if (go_channel_send(c->st->events, m) != 0) { free(m); break; }
        if (n == 0) break;
    }
    pump_exit(c, 0, failed);
}
/* TCP -> application; the stack reopens the window once a chunk is written. */
static void pump_down(void *arg)
{
    ustack_conn *c = arg;
    bool failed = false;
    for (;;) {
        void *v = NULL;
        if (go_channel_receive(c->down, &v) != 0 || !v) break;
        ustack_msg *k = v;
        if (k->len == 0) { (void)shutdown(c->fd, SHUT_WR); free(k); break; }   /* the peer's FIN */
        size_t off = 0;
        while (off < k->len) {
            ssize_t w = pump_send(c->fd, k->bytes + off, k->len - off);
            if (w < 0 && fipsd_io_errno() == EINTR) continue;
            if (w <= 0) break;
            off += (size_t)w;
        }
        if (off < k->len) { free(k); failed = true; break; }   /* the application closed its end */
        k->kind = USTACK_MSG_CONSUMED; k->conn = c;
        if (go_channel_send(c->st->events, k) != 0) { free(k); break; }
    }
    pump_exit(c, 1, failed);
}
int ustack_pump_spawn(ustack_conn *c, int which)
{
    return fipsd_runtime_spawn(c->st->rt, which ? pump_down : pump_up, c);
}

/* ---- requests ---- */
static void req_unref(ustack_req *r)
{
    if (atomic_fetch_sub_explicit(&r->refs, 1, memory_order_acq_rel) != 1) return;
    if (!r->taken && r->fd != GOF_INVALID_SOCKET) ustack_stream_close(r->fd);
    go_channel_unref(r->reply);
    free(r);
}
void ustack_req_reply(ustack_req *r, int error, gof_socket_t fd)
{
    r->error = error; r->fd = fd;
    (void)go_channel_try_send(r->reply, r);
    req_unref(r);
}
static ustack_req *req_new(void)
{
    ustack_req *r = calloc(1, sizeof *r);
    if (!r || !(r->reply = go_channel_create(1))) { free(r); fipsd_io_set_errno(ENOMEM); return NULL; }
    atomic_init(&r->refs, 2);
    atomic_init(&r->abandoned, false);
    r->fd = GOF_INVALID_SOCKET;
    return r;
}
/* Posts r and waits for its answer, the stack's end or timeout_ms (0: no
 * bound). r answered: 0 (the caller reads it, then req_done). Otherwise -1
 * with errno, r abandoned to the stack fiber. */
static int request(fipsd_ustack *st, ustack_msg_kind kind, ustack_req *r, unsigned timeout_ms)
{
    ustack_msg *m = calloc(1, sizeof *m);
    int error = !m ? ENOMEM : !atomic_load(&st->running) ? ENETDOWN : 0;
    if (!error) {
        m->kind = kind; m->req = r;
        if (go_channel_send(st->events, m) != 0) error = ECANCELED;   /* the stack fiber has gone */
    }
    if (error) {
        free(m);
        go_channel_unref(r->reply); free(r);   /* never posted: the requester's alone */
        fipsd_io_set_errno(error);
        return -1;
    }
    void *v = NULL, *d = NULL;
    GoSelectCase cases[] = {{GO_SELECT_RECEIVE, r->reply, NULL, &v}, {GO_SELECT_RECEIVE, st->done, NULL, &d}};
    int i = timeout_ms ? go_select_timeout(cases, 2, timeout_ms).selected_case : go_select(cases, 2);
    if (i == 0 && v) return 0;
    if (go_channel_try_receive(r->reply, &v) == 0 && v) return 0;   /* answered as the wait ended */
    atomic_store(&r->abandoned, true);
    req_unref(r);
    fipsd_io_set_errno(i == 1 ? ECANCELED : ETIMEDOUT);
    return -1;
}
static void req_done(ustack_req *r) { r->taken = true; req_unref(r); }

gof_socket_t fipsd_ustack_connect(fipsd_ustack *st, const fips_ipv6_address *local,
                                  const fips_ipv6_address *remote, uint16_t port, unsigned timeout_ms)
{
    if (!st || !remote || !port) { fipsd_io_set_errno(EINVAL); return GOF_INVALID_SOCKET; }
    ustack_req *r = req_new();
    if (!r) return GOF_INVALID_SOCKET;
    if (local) { r->has_local = true; r->local = *local; }
    r->remote = *remote; r->port = port;
    if (request(st, USTACK_MSG_CONNECT, r, timeout_ms) != 0) return GOF_INVALID_SOCKET;
    gof_socket_t fd = r->fd;
    int error = r->error;
    req_done(r);
    if (fd == GOF_INVALID_SOCKET) fipsd_io_set_errno(error ? error : ECONNREFUSED);
    return fd;
}
fipsd_ustack_listener *fipsd_ustack_listen(fipsd_ustack *st, const fips_ipv6_address *local, uint16_t port)
{
    if (!st) { fipsd_io_set_errno(EINVAL); return NULL; }
    ustack_req *r = req_new();
    if (!r) return NULL;
    if (local) { r->has_local = true; r->local = *local; }
    r->port = port;
    if (request(st, USTACK_MSG_LISTEN, r, 0) != 0) return NULL;
    fipsd_ustack_listener *l = r->listener;
    int error = r->error;
    req_done(r);
    if (!l) fipsd_io_set_errno(error ? error : EADDRINUSE);
    return l;
}
uint16_t fipsd_ustack_listener_port(const fipsd_ustack_listener *l) { return l ? l->port : 0; }
gof_socket_t fipsd_ustack_accept(fipsd_ustack_listener *l, fips_ipv6_address *remote, unsigned timeout_ms)
{ return fipsd_ustack_accept_until(l, remote, timeout_ms, NULL); }
gof_socket_t fipsd_ustack_accept_until(fipsd_ustack_listener *l, fips_ipv6_address *remote, unsigned timeout_ms,
                                       GoChannel *cancel)
{
    if (!l) { fipsd_io_set_errno(EINVAL); return GOF_INVALID_SOCKET; }
    void *v = NULL, *d = NULL, *c = NULL;
    if (go_channel_try_receive(l->accepted, &v) != 0 || !v) {
        GoSelectCase cases[] = {{GO_SELECT_RECEIVE, l->accepted, NULL, &v}, {GO_SELECT_RECEIVE, l->st->done, NULL, &d},
                                {GO_SELECT_RECEIVE, cancel, NULL, &c}};
        size_t n = cancel ? 3 : 2;
        int i = timeout_ms ? go_select_timeout(cases, n, timeout_ms).selected_case : go_select(cases, n);
        if (i != 0 || !v) { fipsd_io_set_errno(i < 0 ? ETIMEDOUT : ECANCELED); return GOF_INVALID_SOCKET; }
    }
    ustack_accepted *a = v;
    gof_socket_t fd = a->fd;
    if (remote) *remote = a->remote;
    free(a);
    return fd;
}
void fipsd_ustack_listener_close(fipsd_ustack_listener *l)
{
    if (!l) return;
    ustack_req *r = req_new();
    if (!r) return;   /* destroy frees it */
    r->listener = l;
    if (request(l->st, USTACK_MSG_UNLISTEN, r, 0) == 0) req_done(r);
}
int fipsd_ustack_quiesce(fipsd_ustack *st, unsigned timeout_ms)
{
    if (!st) { fipsd_io_set_errno(EINVAL); return -1; }
    ustack_req *r = req_new();
    if (!r) return -1;
    if (request(st, USTACK_MSG_QUIESCE, r, timeout_ms) != 0) return -1;
    int error = r->error;
    req_done(r);
    if (error) { fipsd_io_set_errno(error); return -1; }
    return 0;
}
fipsd_ustack_counters fipsd_ustack_counters_read(const fipsd_ustack *st)
{
    fipsd_ustack_counters k = {0};
    if (!st) return k;
#define USTACK_COUNTER_LOAD(name) k.name = atomic_load_explicit(&st->name, memory_order_relaxed);
    USTACK_COUNTERS(USTACK_COUNTER_LOAD)
#undef USTACK_COUNTER_LOAD
    return k;
}
