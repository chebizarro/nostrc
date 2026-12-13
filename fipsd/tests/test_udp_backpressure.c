/* UDP send backpressure (nostrc-6onh5, upstream AsyncUdpSocket::send_to and
 * the encrypt workers' send retry): a full socket send buffer holds a send,
 * never drops it.
 *
 * Seam cases, every platform (Windows included), through fipsd_udp_sendmsg
 * (and fipsd_udp_sendmmsg on Linux) answering a zero-timeout send as a full
 * socket does through libgo: ETIMEDOUT (POSIX: EAGAIN past an expired
 * deadline; Windows: an overlapped send that pended and was aborted), and
 * the raw EAGAIN (also libgo's WSAEWOULDBLOCK). A send on a fiber
 * parks until the socket takes the datagram and is neither failed nor lost; a
 * plain thread's send never parks; a worker batch hands the refused frame and
 * every later one back deferred, uncounted as failures, in order; ENOBUFS
 * (no readiness event announces its end) fails the frame, counted.
 *
 * Kernel case (--kernel; Linux, root, sch_plug; 77 otherwise): loopback
 * frees a datagram's buffer as it transmits, so only a qdisc holding
 * datagrams can fill a UDP send buffer there, and one that keeps them charged
 * to the socket (netem orphans what it delays). In a private network
 * namespace a plug qdisc on lo holds every datagram, so a minimal SO_SNDBUF
 * fills after a few. The sender parks for real on the socket's writability
 * (libgo's committed park on its fd, observed through gof_trace_on_block);
 * unplugging delivers the held datagrams, which frees their buffer and wakes
 * it: every send succeeds and every datagram arrives, in order. A worker
 * batch defers on the real EAGAIN, a GSO batch too. Closing a connected
 * socket cancels a send parked on it (before this fix close awaited the
 * parked sender's lease forever). */
#define _GNU_SOURCE
#include "transport/udp/internal.h"
#include "transport/framing.h"
#include "libgo/fiber.h"
#include "test_tmpdir.h"
#include "select.h"
#include "blocking_executor.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static void *receive(GoChannel *c)
{
    void *value = NULL;
    GoSelectCase wait = {GO_SELECT_RECEIVE, c, NULL, &value};
    GoSelectResult r = go_select_timeout(&wait, 1, 20000); /* failure bound only */
    assert(r.selected_case == 0);
    return value;
}
static int token;
/* An established-phase frame of n bytes, marked in its counter field. */
static void established(uint8_t *p, size_t n, uint8_t mark)
{
    memset(p, 0, n); p[2] = (uint8_t)(n - FIPS_FRAMING_FMP_ENCRYPTED_MIN_SIZE);
    p[3] = (uint8_t)((n - FIPS_FRAMING_FMP_ENCRYPTED_MIN_SIZE) >> 8); p[8] = mark;
}
typedef struct fixture {
    fipsd_transport *a, *b;
    fipsd_runtime *runtime;
    GoChannel *events, *done, *sent;
    fips_transport_addr aa, ba;
    bool kernel;
} fixture;
static void expect_marked(fixture *f, size_t n, uint8_t mark)
{
    fipsd_transport_event *e = receive(f->events);
    assert(e && e->kind == FIPSD_TRANSPORT_PACKET && e->id.value == 2 && e->size == n && e->bytes[8] == mark); free(e);
}
static uint64_t diag(fipsd_transport *t, int which)
{ return atomic_load(which ? &t->shared->diagnostics.send_deferred : &t->shared->diagnostics.send_parked); }
enum { PARKED, DEFERRED };

/* The seam: a socket whose buffer is full after `room` zero-timeout sends. */
enum { PASS, FULL, NOBUFS };
static _Atomic int mode = PASS;
static int full_errno = ETIMEDOUT; /* what libgo answers a zero-timeout send on a full socket */
static _Atomic size_t room;
static GoChannel *parked, *drained;
static ssize_t (*real_sendmsg)(gof_socket_t, const struct msghdr *, int, int);
static ssize_t hooked_sendmsg(gof_socket_t fd, const struct msghdr *m, int flags, int timeout_ms)
{
    int now = atomic_load(&mode);
    if (now == PASS) return real_sendmsg(fd, m, flags, timeout_ms);
    if (now == NOBUFS) { errno = ENOBUFS; return -1; }
    if (timeout_ms == 0) {
        size_t left = atomic_load(&room);
        if (left) { atomic_store(&room, left - 1); return real_sendmsg(fd, m, flags, 0); }
        errno = full_errno; return -1;
    }
    /* Only a fiber waits for room: in the kernel until the socket is
     * writable, here until the test drains the buffer. */
    assert(timeout_ms < 0 && gof_in_fiber());
    assert(go_channel_send(parked, &token) == 0);
    void *v; assert(go_channel_receive(drained, &v) == 0);
    return real_sendmsg(fd, m, flags, timeout_ms);
}
#if defined(__linux__)
static int (*real_sendmmsg)(gof_socket_t, struct mmsghdr *, unsigned, int);
static int hooked_sendmmsg(gof_socket_t fd, struct mmsghdr *m, unsigned n, int flags)
{
    int now = atomic_load(&mode);
    if (now == PASS) return real_sendmmsg(fd, m, n, flags);
    if (now == NOBUFS) { errno = ENOBUFS; return -1; }
    size_t left = atomic_load(&room);
    if (!left) { errno = full_errno; return -1; }
    unsigned take = n < left ? n : (unsigned)left; /* messages, each one datagram here */
    int k = real_sendmmsg(fd, m, take, flags);
    if (k > 0) atomic_store(&room, left - (size_t)k);
    return k;
}
#endif

/* Frames first.., frame i of `len + i * step` bytes. */
typedef struct send_job { fixture *f; size_t first, count, len, step; int rc[16]; } send_job;
enum { UNTRIED = 99 };
/* Sends frames first.. in order, stopping at the first failure. */
static void fiber_send(void *arg)
{
    send_job *j = arg; uint8_t bytes[1400];
    for (size_t i = 0; i < j->count; ++i) j->rc[i] = UNTRIED;
    for (size_t i = 0; i < j->count; ++i) {
        size_t len = j->len + i * j->step;
        established(bytes, len, (uint8_t)(j->first + i));
        if ((j->rc[i] = j->f->a->ops->send(j->f->a, &j->f->ba, bytes, len)) != 0) break;
    }
    assert(go_channel_send(j->f->sent, j) == 0);
}
static void *thread_send(void *arg) { fiber_send(arg); return NULL; }
static void *thread_batch(void *arg)
{
    send_job *j = arg; static uint8_t bytes[16][1400]; fipsd_transport_frame frames[16];
    assert(j->count <= 16);
    for (size_t i = 0; i < j->count; ++i) {
        size_t len = j->len + i * j->step;
        established(bytes[i], len, (uint8_t)(j->first + i));
        frames[i] = (fipsd_transport_frame){.to = &j->f->ba, .bytes = bytes[i], .len = len};
    }
    size_t sent = j->f->a->ops->send_batch(j->f->a, frames, j->count, j->rc);
    size_t ok = 0; for (size_t i = 0; i < j->count; ++i) ok += j->rc[i] == 0;
    assert(sent == ok);
    return NULL;
}
static void seam_park(fixture *f, int error)
{
    fipsd_transport_stats_view before = fipsd_transport_stats_read(&f->a->shared->stats);
    uint64_t parks = diag(f->a, PARKED);
    full_errno = error; atomic_store(&room, 0); atomic_store(&mode, FULL);
    send_job j = {.f = f, .first = 10, .count = 1, .len = 200};
    assert(fipsd_runtime_spawn(f->runtime, fiber_send, &j) == 0);
    assert(receive(parked) == &token);
    /* Parked inside its send: not returned, nothing sent, nothing failed. */
    void *v; assert(go_channel_try_receive(f->sent, &v) != 0 && go_channel_try_receive(f->events, &v) != 0);
    fipsd_transport_stats_view mid = fipsd_transport_stats_read(&f->a->shared->stats);
    assert(diag(f->a, PARKED) == parks + 1 && mid.send_errors == before.send_errors && mid.packets_sent == before.packets_sent);
    atomic_store(&mode, PASS);
    assert(go_channel_send(drained, &token) == 0);
    assert(receive(f->sent) == &j && j.rc[0] == 0);
    expect_marked(f, 200, 10);
    fipsd_transport_stats_view after = fipsd_transport_stats_read(&f->a->shared->stats);
    assert(after.packets_sent == before.packets_sent + 1 && after.send_errors == before.send_errors);
}
static void seam(fixture *f)
{
    seam_park(f, ETIMEDOUT);
    seam_park(f, EAGAIN);
    full_errno = ETIMEDOUT;
    puts("full socket: a fiber's send parks until the socket takes the datagram; none failed or lost: ok");
    /* A plain thread never parks: the full socket fails its send. */
    fipsd_transport_stats_view before = fipsd_transport_stats_read(&f->a->shared->stats);
    uint64_t parks = diag(f->a, PARKED), deferred = diag(f->a, DEFERRED);
    atomic_store(&room, 0); atomic_store(&mode, FULL);
    send_job j = {.f = f, .first = 20, .count = 1, .len = 200};
    go_blocking_submit(thread_send, &j); assert(receive(f->sent) == &j && j.rc[0] == -1);
    assert(diag(f->a, PARKED) == parks);
    assert(fipsd_transport_stats_read(&f->a->shared->stats).send_errors == before.send_errors + 1);
    /* A worker batch: the socket takes one frame, then the refused frame and
     * the rest come back deferred, in order for the dispatcher to resend.
     * Unequal sizes: one datagram per sendmmsg message (no GSO run). */
    atomic_store(&room, 1);
    send_job b = {.f = f, .first = 30, .count = 4, .len = 200, .step = 1};
    go_blocking_submit(thread_batch, &b);
    atomic_store(&mode, PASS);
    assert(!b.rc[0]);
    for (size_t i = 1; i < 4; ++i) assert(b.rc[i] == FIPSD_TRANSPORT_SEND_DEFERRED);
    assert(diag(f->a, DEFERRED) == deferred + 3 && diag(f->a, PARKED) == parks);
    assert(fipsd_transport_stats_read(&f->a->shared->stats).send_errors == before.send_errors + 1);
    send_job again = {.f = f, .first = 31, .count = 3, .len = 201, .step = 1};
    assert(fipsd_runtime_spawn(f->runtime, fiber_send, &again) == 0);
    assert(receive(f->sent) == &again && !again.rc[0] && !again.rc[1] && !again.rc[2]);
    for (uint8_t i = 30; i < 34; ++i) expect_marked(f, 200 + (size_t)(i - 30), i);
    puts("full socket: a plain thread's send fails; a worker batch defers the refused frame and the rest, in order: ok");
    /* ENOBUFS: no event announces room, so the frame fails, counted. */
    atomic_store(&mode, NOBUFS);
    send_job n = {.f = f, .first = 40, .count = 1, .len = 200};
    assert(fipsd_runtime_spawn(f->runtime, fiber_send, &n) == 0);
    assert(receive(f->sent) == &n && n.rc[0] == -1);
    atomic_store(&mode, PASS);
    assert(diag(f->a, PARKED) == parks);
    assert(fipsd_transport_stats_read(&f->a->shared->stats).send_errors == before.send_errors + 2);
    puts("ENOBUFS: the frame fails and counts as a send error, no park: ok");
}

#if defined(__linux__)
/* libgo's committed I/O parks (sched.c), filtered to writability on one fd.
 * GOF_POLL_WRITE is libgo-internal (io/netpoll.h). */
#define POLL_WRITE 0x2
static pthread_mutex_t park_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t park_cv = PTHREAD_COND_INITIALIZER;
static int watched_fd = -1;
static unsigned write_parks;
void gof_trace_on_block(gof_socket_t fd, int events)
{
    pthread_mutex_lock(&park_mu);
    if (fd == watched_fd && (events & POLL_WRITE)) { ++write_parks; pthread_cond_broadcast(&park_cv); }
    pthread_mutex_unlock(&park_mu);
}
static void watch(int fd) { pthread_mutex_lock(&park_mu); watched_fd = fd; write_parks = 0; pthread_mutex_unlock(&park_mu); }
static void *await_park(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&park_mu);
    while (!write_parks) pthread_cond_wait(&park_cv, &park_mu);
    pthread_mutex_unlock(&park_mu); return NULL;
}
/* The plug qdisc on lo: hold buffers every datagram from now on, release
 * delivers the held ones and lets later ones through. */
static bool plugged_once;
static void *hold(void *arg)
{
    (void)arg;
    assert(system(plugged_once ? "tc qdisc change dev lo root plug block" :
        "tc qdisc add dev lo root plug limit 100000000") == 0);
    plugged_once = true; return NULL;
}
static void *release(void *arg) { (void)arg; assert(system("tc qdisc change dev lo root plug release_indefinite") == 0); return NULL; }
static int socket_fd(fipsd_transport *t, bool connected)
{
    udp_instance *u = t->user; int fd = -1;
    nsync_mu_lock(&u->mu);
    if (!connected) fd = u->listener->fd;
    else for (size_t i = 0; i < u->config.peer_capacity; ++i) if (u->peers[i]) fd = u->peers[i]->fd;
    nsync_mu_unlock(&u->mu); assert(fd >= 0); return fd;
}
typedef struct closer { fixture *f; GoChannel *closed; } closer;
static void close_peer(void *arg)
{
    closer *c = arg; c->f->a->ops->close_connection(c->f->a, &c->f->ba);
    assert(go_channel_send(c->closed, c) == 0);
}
static void kernel(fixture *f)
{
    enum { N = 16, LEN = 1200 };
    /* The dispatcher's send parks on the full socket, then completes. */
    fipsd_transport_stats_view before = fipsd_transport_stats_read(&f->a->shared->stats);
    watch(socket_fd(f->a, false)); go_blocking_submit(hold, NULL);
    send_job j = {.f = f, .first = 0, .count = N, .len = LEN};
    assert(fipsd_runtime_spawn(f->runtime, fiber_send, &j) == 0);
    go_blocking_submit(await_park, NULL);
    void *v; assert(go_channel_try_receive(f->sent, &v) != 0 && go_channel_try_receive(f->events, &v) != 0);
    fipsd_transport_stats_view mid = fipsd_transport_stats_read(&f->a->shared->stats);
    size_t held = (size_t)(mid.packets_sent - before.packets_sent); /* plugged, charged to the socket */
    assert(held >= 1 && held < N && diag(f->a, PARKED) == 1 && mid.send_errors == before.send_errors);
    go_blocking_submit(release, NULL); /* delivers the held datagrams: the socket is writable */
    assert(receive(f->sent) == &j);
    for (size_t i = 0; i < N; ++i) assert(j.rc[i] == 0);
    for (size_t i = 0; i < N; ++i) expect_marked(f, LEN, (uint8_t)i);
    fipsd_transport_stats_view after = fipsd_transport_stats_read(&f->a->shared->stats);
    assert(after.packets_sent == before.packets_sent + N && after.send_errors == before.send_errors);
    printf("kernel: SO_SNDBUF full after %zu datagrams; the send parked on writability, then all %d arrived in order: ok\n",
        held, (int)N);
    /* Worker batches on the full socket: the real EAGAIN defers. Unequal
     * sizes (a datagram per message), then equal ones (one GSO message where
     * the kernel offers it, which falls back to plain messages, then defers). */
    uint64_t deferred = diag(f->a, DEFERRED);
    go_blocking_submit(hold, NULL);
    send_job b = {.f = f, .first = 32, .count = N, .len = LEN, .step = 1};
    go_blocking_submit(thread_batch, &b);
    size_t sent = 0; while (sent < N && b.rc[sent] == 0) ++sent;
    assert(sent >= 1 && sent < N);
    for (size_t i = sent; i < N; ++i) assert(b.rc[i] == FIPSD_TRANSPORT_SEND_DEFERRED);
    send_job g = {.f = f, .first = 48, .count = 8, .len = LEN};
    go_blocking_submit(thread_batch, &g);
    for (size_t i = 0; i < 8; ++i) assert(g.rc[i] == FIPSD_TRANSPORT_SEND_DEFERRED);
    assert(diag(f->a, DEFERRED) == deferred + (N - sent) + 8);
    assert(fipsd_transport_stats_read(&f->a->shared->stats).send_errors == before.send_errors);
    go_blocking_submit(release, NULL);
    for (size_t i = 0; i < sent; ++i) expect_marked(f, LEN + i, (uint8_t)(32 + i));
    send_job barrier = {.f = f, .first = 60, .count = 1, .len = LEN};
    assert(fipsd_runtime_spawn(f->runtime, fiber_send, &barrier) == 0);
    assert(receive(f->sent) == &barrier && !barrier.rc[0]); expect_marked(f, LEN, 60);
    printf("kernel: a worker batch took %zu, deferred %zu on the full socket, a GSO batch deferred 8, failed none: ok\n",
        sent, (size_t)N - sent);
    /* Close cancels a send parked on the socket it closes. */
    f->a->ops->authenticated(f->a, &f->ba, FIPS_LINK_OUTBOUND);
    assert(fipsd_udp_connected_count(f->a) == 1);
    watch(socket_fd(f->a, true)); go_blocking_submit(hold, NULL);
    send_job c = {.f = f, .first = 64, .count = N, .len = LEN};
    assert(fipsd_runtime_spawn(f->runtime, fiber_send, &c) == 0);
    go_blocking_submit(await_park, NULL);
    uint64_t errors = fipsd_transport_stats_read(&f->a->shared->stats).send_errors;
    closer k = {f, go_channel_create(1)};
    assert(fipsd_runtime_spawn(f->runtime, close_peer, &k) == 0);
    assert(receive(k.closed) == &k); go_channel_unref(k.closed);
    assert(receive(f->sent) == &c);
    size_t ok = 0; while (ok < N && c.rc[ok] == 0) ++ok;
    assert(ok >= 1 && ok < N && c.rc[ok] == -1); /* the parked one, cancelled */
    for (size_t i = ok + 1; i < N; ++i) assert(c.rc[i] == UNTRIED);
    assert(fipsd_transport_stats_read(&f->a->shared->stats).send_errors == errors + 1);
    assert(fipsd_udp_connected_count(f->a) == 0);
    watch(-1); go_blocking_submit(release, NULL);
    for (size_t i = 0; i < ok; ++i) expect_marked(f, LEN, (uint8_t)(64 + i));
    puts("kernel: closing the connected socket cancels the send parked on it: ok");
}
#endif
static int start(fipsd_subsystem *sub, fipsd_runtime *rt)
{
    fixture *f = sub->user; f->runtime = rt;
    return f->a->ops->start_async(f->a, rt, NULL, f->events) || f->b->ops->start_async(f->b, rt, NULL, f->events) ? -1 : 0;
}
static void stop(fipsd_subsystem *sub, fipsd_runtime *rt)
{ (void)rt; fipsd_transport *a = ((fixture *)sub->user)->a, *b = ((fixture *)sub->user)->b; a->ops->stop(a); b->ops->stop(b); }
static void scenario(void *arg)
{
    fixture *f = arg;
#if defined(__linux__)
    if (f->kernel) kernel(f); else
#endif
    seam(f);
    assert(go_channel_send(f->done, f) == 0);
}
int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0); /* progress survives an abort */
    bool kernel_case = argc > 1 && !strcmp(argv[1], "--kernel");
    if (kernel_case) {
#if defined(__linux__)
        /* Before any thread exists: every later thread and child shares it. */
        if (geteuid() != 0) { puts("SKIP: --kernel needs root (a private network namespace and a qdisc)"); return 77; }
        if (unshare(CLONE_NEWNET) != 0) { perror("SKIP: unshare(CLONE_NEWNET)"); return 77; }
        if (system("ip link set lo up") != 0 || system("tc qdisc add dev lo root plug limit 1000") != 0 ||
            system("tc qdisc del dev lo root") != 0) { puts("SKIP: no ip/tc or sch_plug"); return 77; }
        /* A datagram the plug still holds keeps its socket, and the socket
         * the namespace, alive, while the plug goes only with the namespace:
         * a run that ends with datagrams held (an assertion between hold and
         * release) would leak both and pin sch_plug. The test runs in a
         * child; this process stays in the namespace and deletes the qdisc,
         * and with it every held datagram, however the child ended. */
        pid_t child = fork();
        if (child < 0) { perror("fork"); return 1; }
        if (child > 0) {
            int status = 0;
            while (waitpid(child, &status, 0) < 0) if (errno != EINTR) { perror("waitpid"); return 1; }
            int deleted = system("tc qdisc del dev lo root"); /* frees whatever the plug still holds */
            (void)deleted;
            return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        }
#else
        (void)argv; puts("SKIP: --kernel is Linux only (a plug qdisc fills the send buffer)"); return 77;
#endif
    }
    (void)fipsd_test_tmpdir(NULL);
    real_sendmsg = fipsd_udp_sendmsg; fipsd_udp_sendmsg = hooked_sendmsg;
#if defined(__linux__)
    real_sendmmsg = fipsd_udp_sendmmsg; fipsd_udp_sendmmsg = hooked_sendmmsg;
#endif
    parked = go_channel_create(1); drained = go_channel_create(1);
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.workers = 2; rc.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&rc); assert(rt);
    fipsd_udp_config c; fipsd_udp_config_default(&c); c.bind_addr = "127.0.0.1:0"; c.peer_capacity = 1;
    if (kernel_case) c.send_buf_size = 1; /* the kernel's minimum */
    fixture f = {.events = go_channel_create(256), .done = go_channel_create(1), .sent = go_channel_create(4),
        .kernel = kernel_case};
    f.a = fipsd_udp_create((fips_transport_id){1}, "a", &c);
    f.b = fipsd_udp_create((fips_transport_id){2}, "b", &c);
    assert(f.a && f.b && f.events && f.done && f.sent && parked && drained);
    fipsd_subsystem sub = {.name = "udp-backpressure-test", .start = start, .stop = stop, .user = &f};
    assert(fipsd_runtime_register(rt, &sub) == 0 && fipsd_runtime_start(rt) == 0);
    assert(receive(fipsd_udp_bound(f.a)) && receive(fipsd_udp_bound(f.b)));
    assert(fipsd_udp_address(f.a, &f.aa) && fipsd_udp_address(f.b, &f.ba));
    for (unsigned i = 0; i < 2; ++i) {
        fipsd_transport_event *e = receive(f.events); assert(e && e->kind == FIPSD_TRANSPORT_BECAME_PRESENT); free(e);
    }
    assert(fipsd_runtime_spawn(rt, scenario, &f) == 0); assert(receive(f.done));
    fipsd_runtime_shutdown(rt); assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    fipsd_runtime_destroy(rt); fipsd_udp_destroy(f.a); fipsd_udp_destroy(f.b);
    void *value; while (go_channel_try_receive(f.events, &value) == 0) free(value);
    go_channel_unref(f.events); go_channel_unref(f.done); go_channel_unref(f.sent);
    go_channel_unref(parked); go_channel_unref(drained);
    fipsd_udp_sendmsg = real_sendmsg;
    return 0;
}
