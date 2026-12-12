/* The application-facing side of the userspace TCP stack (ustack.h):
 * requests from application threads, the local stream pairs and the pump
 * fibers. No lwIP header here; the stack fiber (stack.c) owns lwIP. */
#define _DEFAULT_SOURCE 1
#define _DARWIN_C_SOURCE 1
#include "ustack/internal.h"
#include "fiber_errno.h"
#include "select.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

/* ---- stream pairs ---- */
int ustack_stream_pair(gof_socket_t *stack_end, gof_socket_t *app_end)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
    for (int i = 0; i < 2; ++i) {
        (void)fcntl(sv[i], F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
        int one = 1;
        (void)setsockopt(sv[i], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    }
    if (gof_io_register_owned_fd(sv[0]) != 0) { int e = fipsd_io_errno(); close(sv[0]); close(sv[1]); errno = e; return -1; }
    *stack_end = sv[0]; *app_end = sv[1];
    return 0;
}
void ustack_stream_close_stack_end(gof_socket_t fd)
{
    (void)gof_io_reset_fd(fd);
    close(fd);
}
void ustack_stream_close(gof_socket_t fd) { close(fd); }
void ustack_stream_hang_up(gof_socket_t fd)
{
    (void)shutdown(fd, SHUT_RDWR);
    (void)gof_io_cancel_fd(fd);
}
size_t ustack_stream_unread(gof_socket_t fd)
{
    int unread = 0;
    return ioctl(fd, FIONREAD, &unread) == 0 && unread > 0 ? (size_t)unread : 0;
}

/* ---- pumps ---- */
static void pump_exit(ustack_conn *c, int which, bool failed)
{
    ustack_msg *m = c->done[which];
    m->kind = USTACK_MSG_PUMP_DONE; m->conn = c; m->pump = which; m->failed = failed;
    if (go_channel_send(c->st->events, m) != 0) free(m);   /* the stack has gone; destroy frees c */
}
/* Application -> TCP, USTACK_CREDITS chunks in flight. Bytes are peeked
 * before they are taken off the descriptor and counted in up_pending before
 * the take, so at every instant each byte the application wrote is either
 * readable on fd or counted: the quiesce check cannot miss a chunk in
 * transit between the two. */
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
            atomic_fetch_add_explicit(&c->up_pending, (uint64_t)n, memory_order_release);
            ssize_t got = gof_recvfrom(c->fd, m->bytes, (size_t)n, 0, NULL, NULL, 0);
            if (got != n) { free(m); failed = true; break; }   /* only this pump reads fd */
        }
        if (n < 0) { free(m); failed = true; break; }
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
            ssize_t w = gof_write(c->fd, k->bytes + off, k->len - off);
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
    if (!r || !(r->reply = go_channel_create(1))) { free(r); errno = ENOMEM; return NULL; }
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
        if (go_channel_send(st->events, m) != 0) error = ESHUTDOWN;   /* the stack fiber has gone */
    }
    if (error) {
        free(m);
        go_channel_unref(r->reply); free(r);   /* never posted: the requester's alone */
        errno = error;
        return -1;
    }
    void *v = NULL, *d = NULL;
    GoSelectCase cases[] = {{GO_SELECT_RECEIVE, r->reply, NULL, &v}, {GO_SELECT_RECEIVE, st->done, NULL, &d}};
    int i = timeout_ms ? go_select_timeout(cases, 2, timeout_ms).selected_case : go_select(cases, 2);
    if (i == 0 && v) return 0;
    if (go_channel_try_receive(r->reply, &v) == 0 && v) return 0;   /* answered as the wait ended */
    atomic_store(&r->abandoned, true);
    req_unref(r);
    errno = i == 1 ? ESHUTDOWN : ETIMEDOUT;
    return -1;
}
static void req_done(ustack_req *r) { r->taken = true; req_unref(r); }

gof_socket_t fipsd_ustack_connect(fipsd_ustack *st, const fips_ipv6_address *local,
                                  const fips_ipv6_address *remote, uint16_t port, unsigned timeout_ms)
{
    if (!st || !remote || !port) { errno = EINVAL; return GOF_INVALID_SOCKET; }
    ustack_req *r = req_new();
    if (!r) return GOF_INVALID_SOCKET;
    if (local) { r->has_local = true; r->local = *local; }
    r->remote = *remote; r->port = port;
    if (request(st, USTACK_MSG_CONNECT, r, timeout_ms) != 0) return GOF_INVALID_SOCKET;
    gof_socket_t fd = r->fd;
    int error = r->error;
    req_done(r);
    if (fd == GOF_INVALID_SOCKET) errno = error ? error : ECONNREFUSED;
    return fd;
}
fipsd_ustack_listener *fipsd_ustack_listen(fipsd_ustack *st, const fips_ipv6_address *local, uint16_t port)
{
    if (!st) { errno = EINVAL; return NULL; }
    ustack_req *r = req_new();
    if (!r) return NULL;
    if (local) { r->has_local = true; r->local = *local; }
    r->port = port;
    if (request(st, USTACK_MSG_LISTEN, r, 0) != 0) return NULL;
    fipsd_ustack_listener *l = r->listener;
    int error = r->error;
    req_done(r);
    if (!l) errno = error ? error : EADDRINUSE;
    return l;
}
uint16_t fipsd_ustack_listener_port(const fipsd_ustack_listener *l) { return l ? l->port : 0; }
gof_socket_t fipsd_ustack_accept(fipsd_ustack_listener *l, fips_ipv6_address *remote, unsigned timeout_ms)
{
    if (!l) { errno = EINVAL; return GOF_INVALID_SOCKET; }
    void *v = NULL, *d = NULL;
    if (go_channel_try_receive(l->accepted, &v) != 0 || !v) {
        GoSelectCase cases[] = {{GO_SELECT_RECEIVE, l->accepted, NULL, &v}, {GO_SELECT_RECEIVE, l->st->done, NULL, &d}};
        int i = timeout_ms ? go_select_timeout(cases, 2, timeout_ms).selected_case : go_select(cases, 2);
        if (i != 0 || !v) { errno = i < 0 ? ETIMEDOUT : ESHUTDOWN; return GOF_INVALID_SOCKET; }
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
    if (!st) { errno = EINVAL; return -1; }
    ustack_req *r = req_new();
    if (!r) return -1;
    if (request(st, USTACK_MSG_QUIESCE, r, timeout_ms) != 0) return -1;
    int error = r->error;
    req_done(r);
    if (error) { errno = error; return -1; }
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
