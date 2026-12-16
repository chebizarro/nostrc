/* An ACK already queued in a pipe goes into lwIP before lwIP's timers run
 * (nostrc-73694). The stack fiber's wait takes one case per turn (a batch
 * of messages, or one pipe's packets) and then runs lwIP's timers, so a
 * turn that chose another case could run a due retransmission timeout while
 * the ACK that answers it sat unread in a pipe: after a stall of the stack's
 * thread, say, with the wait's random start choosing badly. lwIP's RTO then
 * resends go-back-N and collapses cwnd on a segment that was delivered.
 *
 * Two in-process nodes (ustack_harness.h), one connection, A sending to B.
 * Cross-wire the real packet pipes at the output seam for the measured
 * flight: the case is an ACK already queued, not a mesh worker scheduled
 * too late to deliver one before the loss timer.
 * The seam ustack_test_mute_in leaves A's pipe out of the stack fiber's wait
 * for good: every turn chooses another case (B's packets, a message, a timer)
 * before it, the worst order the wait could take. A sends one segment, B
 * reads it and its ACK queues in A's pipe, and lwIP's slow timer then
 * ticks TICKS times, well past A's RTO (lwIP's 500 ms ticks; an RTO is at
 * least two). Every queued ACK must reach lwIP before those timers: no
 * retransmission, no RTO, and a quiesce, which needs A's flight
 * acknowledged, succeeds with A's pipe still left out. Every wait is bounded
 * (ustack_app.h); the ticks are lwIP's own, posted by ustack_test_watch_ticks. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include "ustack/internal.h"   /* ustack_test_mute_in, ustack_test_watch_ticks */
#include <pthread.h>

#define WARM_BYTES (64u * 1024u)
#define SEND_BYTES 1000u         /* one segment under the MSS: with nothing in flight Nagle lets it go */
#define TICKS 8u                 /* lwIP slow timer ticks with the ACKs queued: 4 s, past any RTO here */

static const uint32_t seed = 73;
static _Atomic bool cross_wire;
static _Atomic unsigned queued_acks;

static bool local_wire(void *arg, uint8_t *bytes, size_t len, bool retransmit)
{
    (void)retransmit;
    world *w = arg;
    if (!atomic_load(&cross_wire) || len < 60 || bytes[6] != 6) return false;
    fipsd_ipv6_pipe *dst;
    if (!memcmp(bytes + 8, w->a.our.bytes, 16) && !memcmp(bytes + 24, w->b.our.bytes, 16))
        dst = w->b.pipe;
    else if (!memcmp(bytes + 8, w->b.our.bytes, 16) && !memcmp(bytes + 24, w->a.our.bytes, 16))
        dst = w->a.pipe;
    else
        return false;
    fipsd_ipv6_packet *packet = malloc(sizeof(*packet) + len);
    CHECK(packet);
    packet->len = len;
    memcpy(packet->bytes, bytes, len);
    /* The stack is the receiver as well: fail, never park, on a full pipe. */
    CHECK(go_channel_try_send(fipsd_ipv6_pipe_inbound(dst), packet) == 0);
    if (dst == w->a.pipe && bytes[53] == 0x10 && len == 40u + 4u * (bytes[52] >> 4))
        atomic_fetch_add(&queued_acks, 1);
    return true;
}
static void read_exact(gof_socket_t fd, size_t from, size_t bytes)
{
    uint8_t buf[16384];
    for (size_t got = 0; got < bytes;) {
        size_t want = bytes - got < sizeof buf ? bytes - got : sizeof buf;
        ssize_t n = app_recv(fd, buf, want);
        if (n < 0 && app_errno() == EINTR) continue;
        CHECK(n > 0);
        for (ssize_t i = 0; i < n; ++i) CHECK(buf[i] == pattern(seed, from + got + (size_t)i));
        got += (size_t)n;
    }
}
static void send_exact(gof_socket_t fd, size_t from, size_t bytes)
{
    uint8_t buf[16384];
    for (size_t off = from; off < from + bytes;) {
        size_t n = from + bytes - off < sizeof buf ? from + bytes - off : sizeof buf;
        for (size_t i = 0; i < n; ++i) buf[i] = pattern(seed, off + i);
        CHECK(write_all(fd, buf, n) == 0);
        off += n;
    }
}
typedef struct send_job { gof_socket_t fd; size_t from, bytes; } send_job;
static void *send_run(void *arg) { send_job *j = arg; send_exact(j->fd, j->from, j->bytes); return NULL; }
static void await_ticks(GoChannel *ticks, unsigned n)
{
    for (unsigned i = 0; i < n; ++i) {
        void *v = NULL;
        GoSelectCase cases[] = {{GO_SELECT_RECEIVE, ticks, NULL, &v}};
        if (go_select_timeout(cases, 1, WAIT_MS).selected_case != 0) { fprintf(stderr, "no slow timer tick %u of %u\n", i + 1, n); abort(); }
    }
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);   /* the lines survive a failed check's abort */
    app_watch_sigpipe();
    world w;
    world_init(&w, NULL);
    ustack_test_drop_out(local_wire, &w);
    world_up(&w);
    fipsd_ustack *st = w.st;
    fipsd_ustack_listener *l = fipsd_ustack_listen(st, &w.b.our, 0); CHECK(l);
    gof_socket_t c = fipsd_ustack_connect(st, &w.a.our, &w.b.our, fipsd_ustack_listener_port(l), WAIT_MS);
    CHECK(c != GOF_INVALID_SOCKET);
    gof_socket_t s = fipsd_ustack_accept(l, NULL, WAIT_MS); CHECK(s != GOF_INVALID_SOCKET);
    bound(c); bound(s);

    /* Warm-up: round trip samples, then A has nothing in flight (B's reply
     * comes back behind the ACKs). */
    send_job j = {c, 0, WARM_BYTES};
    pthread_t t;
    CHECK(pthread_create(&t, NULL, send_run, &j) == 0);
    read_exact(s, 0, WARM_BYTES);
    CHECK(pthread_join(t, NULL) == 0);
    CHECK(write_all(s, (const uint8_t *)"!", 1) == 0);
    uint8_t one = 0;
    CHECK(app_recv(c, &one, 1) == 1 && one == '!');
    /* Reading B's reply does not acknowledge B's flight. Finish both
     * directions before taking baseline counters for A's measured flight. */
    CHECK(fipsd_ustack_quiesce(st, WAIT_MS) == 0);

    GoChannel *ticks = go_channel_create(64); CHECK(ticks);
    ustack_test_watch_ticks(ticks);
    ustack_test_mute_in(w.a.pipe);
    atomic_store(&cross_wire, true);
    fipsd_ustack_counters k0 = fipsd_ustack_counters_read(st);
    send_exact(c, WARM_BYTES, SEND_BYTES);
    read_exact(s, WARM_BYTES, SEND_BYTES);       /* B has it all; its ACKs head for A's pipe */
    void *v;
    while (go_channel_try_receive(ticks, &v) == 0) {}
    await_ticks(ticks, TICKS);
    fipsd_ustack_counters k1 = fipsd_ustack_counters_read(st);
    printf("queued ACKs, A's pipe left out of the wait for %u slow ticks: retransmits %llu, RTOs %llu, "
           "tail loss probes %llu, partial ACKs %llu; A's pipe %s\n", TICKS,
           (unsigned long long)(k1.retransmits - k0.retransmits), (unsigned long long)(k1.rtos - k0.rtos),
           (unsigned long long)(k1.tlps - k0.tlps), (unsigned long long)(k1.partial_acks - k0.partial_acks),
           go_channel_has_data(fipsd_ipv6_pipe_inbound(w.a.pipe)) ? "still holds packets" : "is empty");
    CHECK(atomic_load(&queued_acks) > 0);
    CHECK(k1.retransmits == k0.retransmits && k1.rtos == k0.rtos && k1.tlps == k0.tlps);
    /* A's flight is acknowledged although the wait never chose A's pipe. */
    CHECK(fipsd_ustack_quiesce(st, WAIT_MS) == 0);

    ustack_test_mute_in(NULL);
    ustack_test_watch_ticks(NULL);
    CHECK(shutdown(c, SHUT_WR) == 0);
    CHECK(app_recv(s, &one, 1) == 0);
    CHECK(app_close(c) == 0 && app_close(s) == 0);
    CHECK(app_sigpipes == 0);
    fipsd_ustack_listener_close(l);
    fipsd_runtime_shutdown(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
    ustack_test_drop_out(NULL, NULL);
    world_destroy(&w);
    go_channel_unref(ticks);
    puts("ustack queued ACKs reach lwIP before its timers: ok");
    return 0;
}
