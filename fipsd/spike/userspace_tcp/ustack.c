/* Spike (nostrc-28k61): lwIP driven by libgo fibers. See ustack.h. */
#define _DEFAULT_SOURCE 1
#define _DARWIN_C_SOURCE 1
#include "ustack.h"
#include "ustack_hooks.h"
#include "fiber_errno.h"
#include "select.h"
#include <libgo/fiber.h>
#include "lwip/init.h"
#include "lwip/timeouts.h"
#include "lwip/netif.h"
#include "lwip/ip6.h"
#include "lwip/tcp.h"
#include "lwip/pbuf.h"
#include "lwip/priv/tcp_priv.h"  /* tcp_active_pcbs, for the quiesce check */
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_IFS 4
#define FRAME_MAX 2048u
#define CHUNK 16384u
#define CREDITS 8u
#define DOWN_DEPTH 1024u
#define EVENT_DEPTH 1024u

enum { EV_FRAME, EV_CONNECT, EV_LISTEN, EV_DATA, EV_SHUT, EV_CONSUMED, EV_QUIESCE, EV_DUMP };
typedef struct req {               /* an application thread's request */
    _Atomic int refs;              /* requester + stack */
    ustack_if *uif;
    uint8_t dst[16];
    uint16_t port;
    GoChannel *reply;
    int error, fd;
    bool taken;
    ustack_listener *listener;
} req;
typedef struct ev {                /* every message to the stack fiber; also a byte chunk */
    int kind;
    ustack_if *uif;
    struct uconn *conn;
    req *req;
    struct ev *next;               /* pending list (stack fiber) */
    size_t len, off;
    uint8_t bytes[];
} ev;
typedef struct uconn {
    ustack *st;
    struct tcp_pcb *pcb;           /* stack fiber only; NULL once lwIP owns or freed it */
    int fd, app_fd;
    GoChannel *credits, *down;
    ev *head, *tail;               /* application bytes not yet accepted by lwIP */
    ev *ovf_head, *ovf_tail;       /* bytes for the application past the channel's depth, in order */
    bool shut_req, shut_done, remote_fin, closed, failed;
    _Atomic uint64_t rx_bytes, consumed, written, app_read;  /* diagnostics */
    req *connecting;
    struct uconn *next;
} uconn;
struct ustack_if { struct netif netif; ustack *st; int host_fd; uint8_t addr[16]; uint16_t mtu; ustack_address_fn address; void *ctx; bool added; };
struct ustack_listener { ustack *st; struct tcp_pcb *pcb; GoChannel *accepted; ustack_listener *next; };
struct ustack {
    fipsd_subsystem sub;
    fipsd_runtime *rt;
    ustack_if *ifs[MAX_IFS];
    size_t nifs;
    GoChannel *events, *stop;
    uconn *conns;
    ustack_listener *listeners;
    req *quiesce;                  /* stack fiber only */
    _Atomic uint64_t frames_in, frames_out, out_drops, in_errors, accepted, connected;
};
static ustack *g_stack;            /* lwIP is a process singleton, so is this */
static int token;
#define TOKEN ((void *)&token)
#define COUNT(st, f) atomic_fetch_add_explicit(&(st)->f, 1, memory_order_relaxed)

u32_t sys_now(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}
static void set_ip(ip_addr_t *a, const uint8_t b[16])
{
    memset(a, 0, sizeof *a);
    memcpy(ip_2_ip6(a)->addr, b, 16);
    IP_SET_TYPE_VAL(*a, IPADDR_TYPE_V6);
}
struct netif *ustack_route_hook(const struct ip6_addr *src, const struct ip6_addr *dest)
{
    (void)dest;
    ustack *st = g_stack;
    if (!st || !src) return NULL;
    for (size_t i = 0; i < st->nifs; ++i)
        if (st->ifs[i]->added && !memcmp(src->addr, st->ifs[i]->addr, 16)) return &st->ifs[i]->netif;
    return NULL;
}

/* ---- requests from application threads ---- */
static void req_unref(req *r)
{
    if (atomic_fetch_sub(&r->refs, 1) != 1) return;
    if (!r->taken && r->fd >= 0) close(r->fd);
    go_channel_unref(r->reply);
    free(r);
}
static void reply(req *r, int error, int fd)
{
    r->error = error; r->fd = fd;
    (void)go_channel_try_send(r->reply, r);
    req_unref(r);
}
static req *request(ustack *st, int kind, ustack_if *u, const uint8_t dst[16], uint16_t port, unsigned timeout_ms)
{
    req *r = calloc(1, sizeof *r);
    ev *e = calloc(1, sizeof *e);
    if (!r || !e || !(r->reply = go_channel_create(1))) { free(r); free(e); errno = ENOMEM; return NULL; }
    atomic_init(&r->refs, 2); r->fd = -1; r->uif = u; r->port = port;
    if (dst) memcpy(r->dst, dst, 16);
    e->kind = kind; e->req = r;
    if (go_channel_send(st->events, e) != 0) {
        free(e); go_channel_unref(r->reply); free(r); errno = ESHUTDOWN; return NULL;
    }
    void *v = NULL;
    GoSelectCase cases[] = {{GO_SELECT_RECEIVE, r->reply, NULL, &v}};
    GoSelectResult got = go_select_timeout(cases, 1, timeout_ms);
    if ((got.selected_case != 0 || !v) && (go_channel_try_receive(r->reply, &v) != 0 || !v)) {
        req_unref(r); errno = ETIMEDOUT; return NULL;
    }
    return r;
}
int ustack_connect(ustack *st, ustack_if *from, const uint8_t dst[16], uint16_t port, unsigned timeout_ms)
{
    req *r = request(st, EV_CONNECT, from, dst, port, timeout_ms);
    if (!r) return -1;
    int fd = r->fd, error = r->error;
    r->taken = true; req_unref(r);
    if (fd < 0) { errno = error ? error : ECONNREFUSED; return -1; }
    return fd;
}
void ustack_debug_dump(ustack *st)
{
    req *r = request(st, EV_DUMP, NULL, NULL, 0, 5000);
    if (r) { r->taken = true; req_unref(r); }
}
int ustack_quiesce(ustack *st, unsigned timeout_ms)
{
    req *r = request(st, EV_QUIESCE, NULL, NULL, 0, timeout_ms);
    if (!r) return -1;
    int error = r->error;
    r->taken = true; req_unref(r);
    if (error) { errno = error; return -1; }
    return 0;
}
ustack_listener *ustack_listen(ustack *st, ustack_if *on, uint16_t port, unsigned timeout_ms)
{
    req *r = request(st, EV_LISTEN, on, NULL, port, timeout_ms);
    if (!r) return NULL;
    ustack_listener *l = r->listener;
    int error = r->error;
    r->taken = true; req_unref(r);
    if (!l) errno = error ? error : EADDRINUSE;
    return l;
}
int ustack_accept(ustack_listener *l, unsigned timeout_ms)
{
    void *v = NULL;
    GoSelectCase cases[] = {{GO_SELECT_RECEIVE, l->accepted, NULL, &v}};
    GoSelectResult got = go_select_timeout(cases, 1, timeout_ms);
    if (got.selected_case != 0 || !v) { errno = got.selected_case < 0 ? ETIMEDOUT : ESHUTDOWN; return -1; }
    return (int)((intptr_t)v - 1);
}

/* ---- per-connection pumps (fibers) ---- */
static bool stopping(ustack *st) { return go_channel_is_closed(st->stop); }
static void pump_up(void *arg)  /* application -> TCP, CREDITS chunks in flight */
{
    uconn *c = arg; ustack *st = c->st;
    for (;;) {
        void *tok = NULL;
        if (go_channel_receive(c->credits, &tok) != 0 || !tok) break;
        ev *e = malloc(sizeof *e + CHUNK);
        if (!e) break;
        ssize_t n = gof_read(c->fd, e->bytes, CHUNK);
        if (n < 0) {
            int error = fipsd_io_errno();
            if ((error == EINTR || error == EAGAIN) && !stopping(st)) { free(e); (void)go_channel_try_send(c->credits, tok); continue; }
        }
        memset(e, 0, sizeof *e); e->conn = c;
        if (n > 0) { e->kind = EV_DATA; e->len = (size_t)n; atomic_fetch_add(&c->app_read, (uint64_t)n); } else e->kind = EV_SHUT;
        if (go_channel_send(st->events, e) != 0) { free(e); break; }
        if (n <= 0) break;
    }
}
static void pump_down(void *arg)  /* TCP -> application; consumption reopens the window */
{
    uconn *c = arg; ustack *st = c->st;
    for (;;) {
        void *v = NULL;
        if (go_channel_receive(c->down, &v) != 0 || !v) break;
        ev *k = v;
        if (k->len == 0) { (void)shutdown(c->fd, SHUT_WR); free(k); break; }  /* the peer's FIN */
        size_t off = 0;
        while (off < k->len) {
            ssize_t w = gof_write(c->fd, k->bytes + off, k->len - off);
            if (w < 0) {
                int error = fipsd_io_errno();
                if ((error == EINTR || error == EAGAIN) && !stopping(st)) continue;
                break;
            }
            off += (size_t)w;
            atomic_fetch_add(&c->written, (uint64_t)w);
        }
        if (off < k->len) { free(k); break; }
        k->kind = EV_CONSUMED; k->conn = c;
        if (go_channel_send(st->events, k) != 0) { free(k); break; }
    }
}

/* ---- stack fiber: lwIP callbacks ---- */
/* Toward the application, in order. lwIP's own "refused data" path is never
 * used: a FIN arriving behind refused data moves the PCB to TIME_WAIT, where
 * lwIP's fast timer no longer offers that data again, stranding the bytes and
 * the EOF. Memory stays bounded by TCP_WND because tcp_recved() only follows
 * the application's consumption. */
static void down_flush(uconn *c)
{
    while (c->ovf_head && go_channel_try_send(c->down, c->ovf_head) == 0) {
        c->ovf_head = c->ovf_head->next;
        if (!c->ovf_head) c->ovf_tail = NULL;
    }
}
static void down_push(uconn *c, ev *k)
{
    k->next = NULL;
    if (!c->ovf_head && go_channel_try_send(c->down, k) == 0) return;
    if (c->ovf_tail) c->ovf_tail->next = k; else c->ovf_head = k;
    c->ovf_tail = k;
}
static void push_eof(uconn *c)
{
    ev *k = calloc(1, sizeof *k);
    if (k) down_push(c, k);
}
static void detach(struct tcp_pcb *pcb)
{
    tcp_arg(pcb, NULL); tcp_recv(pcb, NULL); tcp_sent(pcb, NULL); tcp_err(pcb, NULL);
}
static void maybe_close(uconn *c)
{
    if (!c->pcb || !c->shut_done || !c->remote_fin) return;
    detach(c->pcb);
    if (tcp_close(c->pcb) != ERR_OK) tcp_abort(c->pcb);
    c->pcb = NULL; c->closed = true;
}
static void flush(uconn *c)
{
    if (!c->pcb) return;
    while (c->head) {
        ev *k = c->head;
        size_t left = k->len - k->off;
        u16_t room = tcp_sndbuf(c->pcb);
        if (!room) break;
        u16_t n = (u16_t)(left < room ? left : room);
        if (tcp_write(c->pcb, k->bytes + k->off, n, TCP_WRITE_FLAG_COPY) != ERR_OK) break;
        k->off += n;
        if (k->off == k->len) {
            c->head = k->next; if (!c->head) c->tail = NULL;
            free(k);
            (void)go_channel_try_send(c->credits, TOKEN);
        }
    }
    if (!c->head && c->shut_req && !c->shut_done) { (void)tcp_shutdown(c->pcb, 0, 1); c->shut_done = true; }
    (void)tcp_output(c->pcb);
    maybe_close(c);
}
static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    (void)err;
    uconn *c = arg;
    if (!c) { if (p) { tcp_recved(pcb, p->tot_len); pbuf_free(p); } return ERR_OK; }
    if (!p) {
        if (!c->remote_fin) { c->remote_fin = true; push_eof(c); }
        maybe_close(c);
        return ERR_OK;
    }
    ev *k = malloc(sizeof *k + p->tot_len);
    if (!k) return ERR_MEM;
    memset(k, 0, sizeof *k);
    k->len = pbuf_copy_partial(p, k->bytes, p->tot_len, 0);
    pbuf_free(p);
    atomic_fetch_add(&c->rx_bytes, k->len);
    if (k->len) down_push(c, k); else free(k);
    return ERR_OK;
}
static err_t on_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
    (void)pcb; (void)len;
    if (arg) flush(arg);
    return ERR_OK;
}
static int errno_of(err_t err, bool connecting)
{
    switch (err) {
    case ERR_RST: return connecting ? ECONNREFUSED : ECONNRESET;
    case ERR_ABRT: return connecting ? ETIMEDOUT : ECONNABORTED;
    case ERR_CLSD: return ENOTCONN;
    default: return EIO;
    }
}
static void on_err(void *arg, err_t err)
{
    uconn *c = arg;
    if (!c) return;
    c->pcb = NULL; c->failed = true;   /* lwIP has freed it */
    if (c->connecting) { req *r = c->connecting; c->connecting = NULL; reply(r, errno_of(err, true), -1); return; }
    (void)shutdown(c->fd, SHUT_RDWR);
    push_eof(c);
}
static uconn *conn_new(ustack *st, struct tcp_pcb *pcb)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return NULL;
    uconn *c = calloc(1, sizeof *c);
    if (!c) { close(sv[0]); close(sv[1]); return NULL; }
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    (void)setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    (void)fcntl(sv[0], F_SETFD, FD_CLOEXEC); (void)fcntl(sv[1], F_SETFD, FD_CLOEXEC);
    c->st = st; c->pcb = pcb; c->fd = sv[0]; c->app_fd = sv[1];
    c->credits = go_channel_create(CREDITS); c->down = go_channel_create(DOWN_DEPTH);
    for (unsigned i = 0; c->credits && i < CREDITS; ++i) (void)go_channel_try_send(c->credits, TOKEN);
    (void)gof_io_register_owned_fd(c->fd);
    tcp_arg(pcb, c); tcp_recv(pcb, on_recv); tcp_sent(pcb, on_sent); tcp_err(pcb, on_err);
    c->next = st->conns; st->conns = c;
    return c;
}
static void conn_pumps(uconn *c)
{
    (void)fipsd_runtime_spawn(c->st->rt, pump_up, c);
    (void)fipsd_runtime_spawn(c->st->rt, pump_down, c);
}
static err_t on_connected(void *arg, struct tcp_pcb *pcb, err_t err)
{
    (void)pcb; (void)err;
    uconn *c = arg;
    COUNT(c->st, connected);
    conn_pumps(c);
    req *r = c->connecting; c->connecting = NULL;
    int fd = c->app_fd; c->app_fd = -1;  /* ownership moves to the requester */
    reply(r, 0, fd);
    return ERR_OK;
}
static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    ustack_listener *l = arg;
    if (!l || err != ERR_OK || !pcb) return ERR_VAL;
    uconn *c = conn_new(l->st, pcb);
    if (!c) { tcp_abort(pcb); return ERR_ABRT; }
    if (go_channel_try_send(l->accepted, (void *)(intptr_t)(c->app_fd + 1)) != 0) {
        detach(pcb); c->pcb = NULL; c->failed = true; tcp_abort(pcb); return ERR_ABRT;
    }
    c->app_fd = -1;
    COUNT(l->st, accepted);
    conn_pumps(c);
    return ERR_OK;
}
static void do_connect(ustack *st, req *r)
{
    ip_addr_t local, remote;
    set_ip(&local, r->uif->addr); set_ip(&remote, r->dst);
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V6);
    if (!pcb) { reply(r, ENOMEM, -1); return; }
    if (tcp_bind(pcb, &local, 0) != ERR_OK) { tcp_abort(pcb); reply(r, EADDRNOTAVAIL, -1); return; }
    uconn *c = conn_new(st, pcb);
    if (!c) { tcp_abort(pcb); reply(r, ENOMEM, -1); return; }
    c->connecting = r;
    if (tcp_connect(pcb, &remote, r->port, on_connected) != ERR_OK) {
        detach(pcb); tcp_abort(pcb); c->pcb = NULL; c->failed = true; c->connecting = NULL; reply(r, EHOSTUNREACH, -1);
    }
}
static void do_listen(ustack *st, req *r)
{
    ip_addr_t local; set_ip(&local, r->uif->addr);
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V6);
    if (!pcb) { reply(r, ENOMEM, -1); return; }
    if (tcp_bind(pcb, &local, r->port) != ERR_OK) { tcp_abort(pcb); reply(r, EADDRINUSE, -1); return; }
    struct tcp_pcb *lpcb = tcp_listen(pcb);
    ustack_listener *l = lpcb ? calloc(1, sizeof *l) : NULL;
    if (!l || !(l->accepted = go_channel_create(16))) {
        free(l); if (lpcb) tcp_close(lpcb); else tcp_abort(pcb); reply(r, ENOMEM, -1); return;
    }
    l->st = st; l->pcb = lpcb; l->next = st->listeners; st->listeners = l;
    tcp_arg(lpcb, l); tcp_accept(lpcb, on_accept);
    r->listener = l;
    reply(r, 0, -1);
}
static void handle(ustack *st, ev *e)
{
    uconn *c = e->conn;
    switch (e->kind) {
    case EV_FRAME: {
        struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)e->len, PBUF_RAM);
        COUNT(st, frames_in);
        if (p && pbuf_take(p, e->bytes, (u16_t)e->len) == ERR_OK) {
            if (e->uif->netif.input(p, &e->uif->netif) != ERR_OK) { pbuf_free(p); COUNT(st, in_errors); }
        } else { if (p) pbuf_free(p); COUNT(st, in_errors); }
        free(e); return;
    }
    case EV_CONNECT: do_connect(st, e->req); free(e); return;
    case EV_LISTEN: do_listen(st, e->req); free(e); return;
    case EV_DUMP:
        for (uconn *x = st->conns; x; x = x->next)
            fprintf(stderr, "ustack conn %p: pcb=%p state=%d rx=%llu consumed=%llu written=%llu app_read=%llu shut_req=%d shut_done=%d remote_fin=%d closed=%d failed=%d head=%p ovf=%p down_depth=%zu\n",
                (void *)x, (void *)x->pcb, x->pcb ? (int)x->pcb->state : -1, (unsigned long long)x->rx_bytes, (unsigned long long)x->consumed,
                (unsigned long long)x->written, (unsigned long long)x->app_read, x->shut_req, x->shut_done, x->remote_fin, x->closed, x->failed,
                (void *)x->head, (void *)x->ovf_head, go_channel_get_depth(x->down));
        for (const struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next)
            fprintf(stderr, "ustack active pcb %p state=%d rcv_wnd=%u snd_buf=%u unsent=%p unacked=%p refused=%p\n", (const void *)p, (int)p->state,
                (unsigned)p->rcv_wnd, (unsigned)p->snd_buf, (void *)p->unsent, (void *)p->unacked, (void *)p->refused_data);
        for (const struct tcp_pcb *p = tcp_tw_pcbs; p; p = p->next) fprintf(stderr, "ustack tw pcb %p\n", (const void *)p);
        reply(e->req, 0, -1); free(e); return;
    case EV_QUIESCE:
        if (st->quiesce) reply(e->req, EBUSY, -1); else st->quiesce = e->req;
        free(e); return;
    case EV_DATA:
        if (!c->pcb || c->shut_req) { free(e); return; }
        e->next = NULL; e->off = 0;
        if (c->tail) c->tail->next = e; else c->head = e;
        c->tail = e;
        flush(c); return;
    case EV_SHUT: c->shut_req = true; free(e); flush(c); return;
    case EV_CONSUMED:
        atomic_fetch_add(&c->consumed, e->len);
        if (c->pcb) tcp_recved(c->pcb, (u16_t)e->len);
        free(e);
        down_flush(c);
        return;
    default: free(e); return;
    }
}
/* An embedded stack dies with its node, where a kernel stack would keep the
 * connection's tail alive after the process exits. So a graceful stop holds
 * until every FIN this side sent has been acknowledged (the peer's
 * application has seen EOF and all bytes), and until each TIME_WAIT is
 * LINGER_MS old: long enough for the final ACK to leave through the shim and
 * the node (a peer in LAST_ACK needs it) and to answer one retransmitted FIN.
 * Re-evaluated after every event and lwIP timer tick; no polling. */
#define LINGER_MS 1000u
static bool quiesced(const ustack *st)
{
    for (const uconn *c = st->conns; c; c = c->next) {
        if (c->failed) continue;
        if (c->head) return false;                         /* written by the app, not yet in lwIP */
        int unread = 0;
        if (ioctl(c->fd, FIONREAD, &unread) == 0 && unread > 0) return false;  /* not yet read by pump_up */
    }
    /* Data, not states: lwIP leaves a PCB in ESTABLISHED/CLOSE_WAIT with
     * TF_CLOSEPEND when tcp_shutdown() could not queue the FIN behind a full
     * send queue, so anything unsent, unacked or pending close counts. */
    for (const struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next)
        if (p->unsent || p->unacked || (p->flags & TF_CLOSEPEND) ||
            p->state == FIN_WAIT_1 || p->state == CLOSING || p->state == LAST_ACK) return false;
    for (const struct tcp_pcb *p = tcp_tw_pcbs; p; p = p->next)
        if ((u32_t)(tcp_ticks - p->tmr) * TCP_SLOW_INTERVAL < LINGER_MS) return false;
    return true;
}
static void teardown(ustack *st)
{
    if (st->quiesce) { reply(st->quiesce, ESHUTDOWN, -1); st->quiesce = NULL; }
    for (ustack_listener *l = st->listeners; l; l = l->next) {
        if (l->pcb) { tcp_arg(l->pcb, NULL); tcp_close(l->pcb); l->pcb = NULL; }
        go_channel_close(l->accepted);
    }
    for (uconn *c = st->conns; c; c = c->next) {
        if (c->pcb) { detach(c->pcb); tcp_abort(c->pcb); c->pcb = NULL; }
        if (c->connecting) { req *r = c->connecting; c->connecting = NULL; reply(r, ESHUTDOWN, -1); }
        go_channel_close(c->credits); go_channel_close(c->down);
        (void)shutdown(c->fd, SHUT_RDWR);
        (void)gof_io_cancel_fd(c->fd);
    }
    go_channel_close(st->events);
}
static void stack_fiber(void *arg)
{
    ustack *st = arg;
    while (!stopping(st)) {
        /* Wake for an event, the stop, or lwIP's next protocol timer. */
        u32_t sleep = sys_timeouts_sleeptime();
        void *v = NULL, *s = NULL;
        GoSelectCase cases[] = {{GO_SELECT_RECEIVE, st->events, NULL, &v}, {GO_SELECT_RECEIVE, st->stop, NULL, &s}};
        int i = sleep == SYS_TIMEOUTS_SLEEPTIME_INFINITE ? go_select(cases, 2)
                                                        : go_select_timeout(cases, 2, sleep).selected_case;
        if (i == 0 && v) handle(st, v);
        sys_check_timeouts();
        if (st->quiesce && quiesced(st)) { reply(st->quiesce, 0, -1); st->quiesce = NULL; }
    }
    teardown(st);
}

/* ---- interfaces ---- */
static err_t if_output(struct netif *n, struct pbuf *p, const ip6_addr_t *dst)
{
    (void)dst;
    ustack_if *u = n->state;
    uint8_t buf[FRAME_MAX];
    if (p->tot_len > sizeof buf) { COUNT(u->st, out_drops); return ERR_OK; }
    u16_t len = pbuf_copy_partial(p, buf, p->tot_len, 0);
    /* Nonblocking: a full pipe drops the segment, as a full TUN queue does. */
    if (write(u->host_fd, buf, len) != (ssize_t)len) COUNT(u->st, out_drops);
    else COUNT(u->st, frames_out);
    return ERR_OK;
}
static err_t if_init(struct netif *n)
{
    ustack_if *u = n->state;
    n->name[0] = 'f'; n->name[1] = 'm';
    n->output_ip6 = if_output;
    n->mtu = u->mtu;
#if LWIP_ND6_ALLOW_RA_UPDATES
    n->mtu6 = u->mtu;
#endif
    n->flags = 0;
    return ERR_OK;
}
static void if_reader(void *arg)
{
    ustack_if *u = arg; ustack *st = u->st;
    while (!stopping(st)) {
        ev *e = malloc(sizeof *e + FRAME_MAX);
        if (!e) break;
        ssize_t n = gof_read(u->host_fd, e->bytes, FRAME_MAX);
        if (n <= 0) {
            int error = n < 0 ? fipsd_io_errno() : 0;
            free(e);
            if (n < 0 && (error == EINTR || error == EAGAIN)) continue;
            break;
        }
        memset(e, 0, sizeof *e);
        e->kind = EV_FRAME; e->uif = u; e->len = (size_t)n;
        if (go_channel_send(st->events, e) != 0) { free(e); break; }
    }
}

/* ---- lifecycle ---- */
static int if_bring_up(ustack_if *u);
static int sub_start(fipsd_subsystem *self, fipsd_runtime *rt)
{
    ustack *st = self->user;
    st->rt = rt;
    for (size_t i = 0; i < st->nifs; ++i)
        if (if_bring_up(st->ifs[i]) != 0) return -1;
    for (size_t i = 0; i < st->nifs; ++i)
        if (gof_io_register_owned_fd(st->ifs[i]->host_fd) != 0 || fipsd_runtime_spawn(rt, if_reader, st->ifs[i]) != 0) return -1;
    return fipsd_runtime_spawn(rt, stack_fiber, st);
}
static void sub_stop(fipsd_subsystem *self, fipsd_runtime *rt)
{
    (void)rt;
    ustack *st = self->user;
    go_channel_close(st->stop);
    for (size_t i = 0; i < st->nifs; ++i) (void)gof_io_cancel_fd(st->ifs[i]->host_fd);
}
ustack *ustack_create(void)
{
    if (g_stack) { errno = EBUSY; return NULL; }
    static bool initialised;
    if (!initialised) { lwip_init(); initialised = true; }
    ustack *st = calloc(1, sizeof *st);
    if (!st) return NULL;
    st->events = go_channel_create(EVENT_DEPTH); st->stop = go_channel_create(1);
    if (!st->events || !st->stop) { if (st->events) go_channel_unref(st->events); if (st->stop) go_channel_unref(st->stop); free(st); errno = ENOMEM; return NULL; }
    st->sub = (fipsd_subsystem){.name = "ustack", .start = sub_start, .stop = sub_stop, .user = st};
    g_stack = st;
    return st;
}
ustack_if *ustack_if_add(ustack *st, int host_fd, uint16_t mtu, ustack_address_fn address, void *ctx)
{
    if (!address) { errno = EINVAL; return NULL; }
    if (st->nifs == MAX_IFS) { errno = ENOSPC; return NULL; }
    ustack_if *u = calloc(1, sizeof *u);
    if (!u) return NULL;
    u->st = st; u->host_fd = host_fd; u->mtu = mtu; u->address = address; u->ctx = ctx;
    st->ifs[st->nifs++] = u;
    return u;
}
void ustack_if_address(const ustack_if *u, uint8_t out[16]) { memcpy(out, u->addr, 16); }
/* On the starting thread before any stack fiber exists. */
static int if_bring_up(ustack_if *u)
{
    if (u->address(u->ctx, u->addr) != 0) return -1;
    if (!netif_add_noaddr(&u->netif, u, if_init, ip6_input)) { errno = EINVAL; return -1; }
    u->added = true;
    ip6_addr_t a; memset(&a, 0, sizeof a); memcpy(a.addr, u->addr, 16);
    netif_ip6_addr_set(&u->netif, 0, &a);
    netif_ip6_addr_set_state(&u->netif, 0, IP6_ADDR_PREFERRED);
    netif_set_up(&u->netif); netif_set_link_up(&u->netif);
    return 0;
}
fipsd_subsystem *ustack_subsystem(ustack *st) { return &st->sub; }
ustack_counters ustack_counters_read(const ustack *st)
{
#define LOAD(f) atomic_load_explicit(&st->f, memory_order_relaxed)
    return (ustack_counters){.frames_in = LOAD(frames_in), .frames_out = LOAD(frames_out), .out_drops = LOAD(out_drops),
        .in_errors = LOAD(in_errors), .accepted = LOAD(accepted), .connected = LOAD(connected)};
#undef LOAD
}
void ustack_destroy(ustack *st)
{
    if (!st) return;
    void *v;
    while (go_channel_try_receive(st->events, &v) == 0) {
        ev *e = v;
        if (e && e->req) reply(e->req, ESHUTDOWN, -1);
        free(e);
    }
    while (st->conns) {
        uconn *c = st->conns; st->conns = c->next;
        while (c->head) { ev *k = c->head; c->head = k->next; free(k); }
        while (c->ovf_head) { ev *k = c->ovf_head; c->ovf_head = k->next; free(k); }
        while (c->down && go_channel_try_receive(c->down, &v) == 0) free(v);
        if (c->credits) go_channel_unref(c->credits);
        if (c->down) go_channel_unref(c->down);
        (void)gof_io_reset_fd(c->fd); close(c->fd);
        if (c->app_fd >= 0) close(c->app_fd);
        free(c);
    }
    while (st->listeners) {
        ustack_listener *l = st->listeners; st->listeners = l->next;
        while (go_channel_try_receive(l->accepted, &v) == 0) close((int)((intptr_t)v - 1));
        go_channel_unref(l->accepted);
        free(l);
    }
    for (size_t i = 0; i < st->nifs; ++i) {
        (void)gof_io_reset_fd(st->ifs[i]->host_fd);
        if (st->ifs[i]->added) netif_remove(&st->ifs[i]->netif);
        free(st->ifs[i]);
    }
    go_channel_unref(st->events); go_channel_unref(st->stop);
    g_stack = NULL;
    free(st);
}
