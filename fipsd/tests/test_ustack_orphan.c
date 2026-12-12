/* Orphaned connections (nostrc-n64iq.14): the application closes its
 * descriptor while the peer keeps its side open and never sends its FIN.
 * The stack used to keep the PCB in FIN_WAIT_2 with no timeout (TF_RXCLOSED
 * unset, keepalive off), and the connection, its pair and pump down with it,
 * for as long as the peer stayed silent. Now the connection goes as soon as
 * the close is seen and lwIP keeps the PCB as an orphan: data from the peer
 * is answered with a reset; a silent peer's PCB goes after
 * TCP_FIN_WAIT_TIMEOUT. Two in-process nodes (ustack_harness.h):
 *   1. A writes and closes; B reads to the end and keeps its descriptor:
 *      A's connection is freed; then B writes, and its stream is reset by
 *      A's orphan;
 *   2. A shuts down its writing side and keeps its descriptor: nothing is
 *      freed over several slow timer ticks; B answers on the open side and
 *      A reads it all (half-close is not a close);
 *   3. A shuts down its writing side, B reads to the end, and only then A
 *      closes: A's connection is freed (seen on lwIP's slow timer tick); B's
 *      writes are reset.
 * With the argument "tcp" (the loopback TCP pairs), and on Windows, the pair
 * cannot show the application's close (stream.c), so cases 1 and 3 check the
 * fallback instead: A's connection stays until B writes, then A's stack
 * resets it, and nothing is left afterwards either way.
 * Waits are channel receives and socket calls bounded by APP_WAIT_MS; case 2
 * waits a fixed 1.5 s for a free that must not come. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include "ustack/internal.h"   /* ustack_stream_force_loopback, ustack_test_watch_frees */
#include <pthread.h>

#define QUIET_MS 1500u   /* three of lwIP's 500 ms slow timer ticks */

static GoChannel *freed;
static bool can_see_close;

/* `n` connections freed within APP_WAIT_MS. */
static void await_frees(unsigned n)
{
    for (unsigned i = 0; i < n; ++i) {
        void *v = NULL;
        GoSelectCase cases[] = {{GO_SELECT_RECEIVE, freed, NULL, &v}};
        CHECK(go_select_timeout(cases, 1, APP_WAIT_MS).selected_case == 0 && v);
    }
}
static bool freed_within(unsigned ms)
{
    void *v = NULL;
    GoSelectCase cases[] = {{GO_SELECT_RECEIVE, freed, NULL, &v}};
    return go_select_timeout(cases, 1, ms).selected_case == 0;
}
static void read_to_end(gof_socket_t fd, size_t bytes, uint32_t seed)
{
    uint8_t buf[4096];
    size_t got = 0;
    for (;;) {
        ssize_t n = app_recv(fd, buf, sizeof buf);
        if (n < 0 && app_errno() == EINTR) continue;
        CHECK(n >= 0);
        if (n == 0) break;
        for (ssize_t i = 0; i < n; ++i) CHECK(buf[i] == pattern(seed, got + (size_t)i));
        got += (size_t)n;
    }
    CHECK(got == bytes);
}
static void send_pattern(gof_socket_t fd, size_t bytes, uint32_t seed)
{
    uint8_t buf[4096];
    for (size_t off = 0; off < bytes; off += sizeof buf) {
        size_t n = bytes - off < sizeof buf ? bytes - off : sizeof buf;
        for (size_t i = 0; i < n; ++i) buf[i] = pattern(seed, off + i);
        CHECK(write_all(fd, buf, n) == 0);
    }
}
typedef struct answer { gof_socket_t fd; size_t bytes; uint32_t seed; } answer;
static void *answer_run(void *arg)   /* the pattern, then close */
{
    answer *x = arg;
    send_pattern(x->fd, x->bytes, x->seed);
    CHECK(app_close(x->fd) == 0);
    return NULL;
}
/* B writes until its stream is reset, then reads its end. */
static void writes_reset(gof_socket_t fd)
{
    uint8_t buf[16384];
    memset(buf, 0x5a, sizeof buf);
    int error;
    while ((error = write_all(fd, buf, sizeof buf)) == 0) {}
    CHECK(error == EPIPE || error == ECONNRESET || error == ECONNABORTED);
    ssize_t n;
    while ((n = app_recv(fd, buf, sizeof buf)) > 0) {}
    CHECK(n == 0 || app_errno() == ECONNRESET || app_errno() == ECONNABORTED);
}
static void pair(fipsd_ustack *st, fipsd_ustack_listener *l, const tn *a, const tn *b, gof_socket_t *c, gof_socket_t *s)
{
    *c = fipsd_ustack_connect(st, &a->our, &b->our, fipsd_ustack_listener_port(l), WAIT_MS); CHECK(*c != GOF_INVALID_SOCKET);
    *s = fipsd_ustack_accept(l, NULL, WAIT_MS); CHECK(*s != GOF_INVALID_SOCKET);
    bound(*c); bound(*s);
}
/* B's stream is reset once A's application has gone, whichever way A saw it:
 * the orphan resets on B's data (counted through its error callback), or,
 * where the close cannot be seen, A's pump down fails on its closed pair. */
static void reset_by_a(fipsd_ustack *st, gof_socket_t s)
{
    fipsd_ustack_counters before = fipsd_ustack_counters_read(st);
    writes_reset(s);
    CHECK(app_close(s) == 0);
    await_frees(can_see_close ? 1 : 2);   /* B's; and A's, which stayed */
    fipsd_ustack_counters after = fipsd_ustack_counters_read(st);
    CHECK(after.aborts > before.aborts && after.resets > before.resets && after.streams == 0);
}

int main(int argc, char **argv)
{
    app_watch_sigpipe();
    bool tcp = argc > 1 && !strcmp(argv[1], "tcp");
    if (tcp) ustack_stream_force_loopback(true);
#if defined(_WIN32)
    can_see_close = false;
#else
    can_see_close = !tcp;
#endif
    freed = go_channel_create(16); CHECK(freed);
    ustack_test_watch_frees(freed);
    world w;
    world_init(&w, NULL);
    fipsd_ustack *st = w.st;
    world_up(&w);
    tn a = w.a, b = w.b;
    fipsd_ustack_listener *l = fipsd_ustack_listen(st, &b.our, 0); CHECK(l);
    gof_socket_t c, s;

    /* 1. A writes and closes at once; B keeps its side open and silent. */
    pair(st, l, &a, &b, &c, &s);
    send_pattern(c, 100000, 11);
    CHECK(app_close(c) == 0);
    read_to_end(s, 100000, 11);   /* A's bytes and FIN */
    if (can_see_close) {
        await_frees(1);   /* A's connection, with B still open */
        CHECK(fipsd_ustack_counters_read(st).streams == 1);
    }
    reset_by_a(st, s);
    puts("1. closed with the peer silent: the connection goes, the orphan resets the peer's data: ok");

    /* 2. Half-close is not a close: A keeps reading past its FIN. */
    pair(st, l, &a, &b, &c, &s);
    send_pattern(c, 50000, 21);
    CHECK(shutdown(c, SHUT_WR) == 0);
    read_to_end(s, 50000, 21);
    CHECK(!freed_within(QUIET_MS));
    answer x = {s, 200000, 22};
    pthread_t t;
    CHECK(pthread_create(&t, NULL, answer_run, &x) == 0);
    read_to_end(c, 200000, 22);
    CHECK(pthread_join(t, NULL) == 0);
    CHECK(app_close(c) == 0);
    await_frees(2);
    CHECK(fipsd_ustack_counters_read(st).streams == 0);
    puts("2. half-closed, then answered on the open side: ok");

    /* 3. Half-close, then the close while B stays silent. */
    pair(st, l, &a, &b, &c, &s);
    CHECK(shutdown(c, SHUT_WR) == 0);
    read_to_end(s, 0, 0);
    CHECK(app_close(c) == 0);
    if (can_see_close) {
        await_frees(1);
        CHECK(fipsd_ustack_counters_read(st).streams == 1);
    }
    reset_by_a(st, s);
    puts("3. half-closed, closed later with the peer silent: the connection goes: ok");

    CHECK(app_sigpipes == 0);
    fipsd_ustack_listener_close(l);
    fipsd_runtime_shutdown(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
    world_destroy(&w);
    ustack_test_watch_frees(NULL);
    go_channel_unref(freed);
    printf("orphaned connections (%s pairs): ok\n", tcp ? "loopback TCP" : "local");
    return 0;
}
