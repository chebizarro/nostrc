/* Stop ordering of the userspace TCP stack (nostrc-n64iq.5): a graceful
 * runtime drain runs stream quiesce -> stack stop -> shim drain -> node drain
 * (ustack.h), so a stop never truncates data the stack accepted or
 * acknowledged, unless its bound expires first, and never runs much past
 * that bound. Two in-process nodes (ustack_harness.h); one scenario per run,
 * as a stop ends the runtime:
 *   transfers   STREAMS streams whose writers have written everything and
 *               half-closed while the bytes are still on their way, two of
 *               them to readers that start only after the drain began: the
 *               stop delivers every byte and the EOF to each reader;
 *   busy        a writer that never stops: quiesce expires at its bound, the
 *               stack resets the stream, the writer's writes fail instead of
 *               hanging and the reader holds a correct prefix;
 *   halfopen    idle half-open streams do not hold the stop, and bytes still
 *               in flight on a half-open stream's open side are delivered;
 *   connecting  a SYN nobody answers, a connect and an accept in progress do
 *               not hold the stop; both calls return ECANCELED;
 *   inflight    bytes pump up has taken off the descriptor but not yet
 *               posted hold the quiesce, whatever the order of the pump's
 *               steps and the quiesce check's two samples (nostrc-ip5iq).
 * A second argument "tcp" runs it over the loopback TCP descriptor pairs
 * (test_ustack.c). A reader's end is a clean end of stream or a reset, never
 * its receive timeout: the stop closes each stream's stack end.
 * Waits are joins, channel receives and socket calls bounded by APP_WAIT_MS
 * (ustack_app.h); the clock only measures the stop. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include "ustack/internal.h"   /* ustack_stream_force_loopback, ustack_stream_unread, ustack_test_seam */
#include <stdint.h>
#include <pthread.h>
#include <time.h>

#define STREAMS 4u
#define BYTES (1u << 20)
#define SLACK_MS 10000u   /* teardown, shim and node drain, runtime stop: well under this */

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
typedef struct stream {
    gof_socket_t fd;
    uint32_t seed;
    size_t bytes;          /* writer: how many (0: until a write fails); reader: how many it saw */
    bool half_close;       /* writer: shutdown(SHUT_WR) after the bytes */
    int error;             /* writer: the failing write's errno; reader: 0 for a clean end of stream */
    pthread_mutex_t mu; pthread_cond_t cv; bool flowing;   /* reader: 256 KiB seen */
} stream;
static void *writer(void *arg)
{
    stream *s = arg;
    uint8_t buf[16384];
    for (size_t off = 0; !s->bytes || off < s->bytes; off += sizeof buf) {
        size_t n = s->bytes && s->bytes - off < sizeof buf ? s->bytes - off : sizeof buf;
        for (size_t i = 0; i < n; ++i) buf[i] = pattern(s->seed, off + i);
        if ((s->error = write_all(s->fd, buf, n)) != 0) return NULL;
    }
    if (s->half_close) CHECK(shutdown(s->fd, SHUT_WR) == 0);
    return NULL;
}
/* Reads and verifies until end of stream or an error (recorded). */
static void *reader(void *arg)
{
    stream *s = arg;
    uint8_t buf[32768];
    for (;;) {
        ssize_t n = app_recv(s->fd, buf, sizeof buf);
        if (n < 0 && app_errno() == EINTR) continue;
        if (n <= 0) { s->error = n < 0 ? app_errno() : 0; break; }
        for (ssize_t i = 0; i < n; ++i) CHECK(buf[i] == pattern(s->seed, s->bytes + (size_t)i));
        s->bytes += (size_t)n;
        if (s->bytes >= 256u * 1024u && !s->flowing) {
            pthread_mutex_lock(&s->mu); s->flowing = true; pthread_cond_signal(&s->cv); pthread_mutex_unlock(&s->mu);
        }
    }
    pthread_mutex_lock(&s->mu); s->flowing = true; pthread_cond_signal(&s->cv); pthread_mutex_unlock(&s->mu);
    return NULL;
}
static void stream_init(stream *s, gof_socket_t fd, uint32_t seed)
{
    memset(s, 0, sizeof *s);
    s->fd = fd; s->seed = seed;
    pthread_mutex_init(&s->mu, NULL); pthread_cond_init(&s->cv, NULL);
}
static bool ended(const stream *s) { return s->error == 0 || s->error == ECONNRESET || s->error == ECONNABORTED; }
static void stream_fini(stream *s) { pthread_mutex_destroy(&s->mu); pthread_cond_destroy(&s->cv); }
/* One connection from A to [B]:port: *client on A, *server on B. */
static void open_stream(world *w, fipsd_ustack_listener *l, uint16_t port, gof_socket_t *client, gof_socket_t *server)
{
    *client = fipsd_ustack_connect(w->st, &w->a.our, &w->b.our, port, WAIT_MS); CHECK(*client != GOF_INVALID_SOCKET);
    *server = fipsd_ustack_accept(l, NULL, WAIT_MS); CHECK(*server != GOF_INVALID_SOCKET);
    bound(*client); bound(*server);
}
/* The graceful stop, timed. */
static uint64_t graceful_stop(world *w)
{
    uint64_t t0 = now_ms();
    fipsd_runtime_drain(w->rt);
    CHECK(fipsd_runtime_run(w->rt) == FIPSD_RUN_OK);
    return now_ms() - t0;
}

/* Streams 0 and 1 carry BYTES each to readers that keep up. Streams 2 and 3
 * carry LATE bytes each, less than B's receive window (TCP_WND), to readers
 * that start only once the drain has begun: B's stack acknowledges all of
 * them, A has nothing left to send, and the stop must hold the bytes still
 * on their way into B's descriptors until the application takes them. */
#define LATE (24u * 1024u)
static void transfers(world *w, unsigned bound_ms)
{
    fipsd_ustack_listener *l = fipsd_ustack_listen(w->st, &w->b.our, 7100); CHECK(l);
    gof_socket_t c[STREAMS], s[STREAMS];
    stream out[STREAMS], in[STREAMS];
    pthread_t tw[STREAMS], tr[STREAMS];
    for (unsigned i = 0; i < STREAMS; ++i) {
        open_stream(w, l, 7100, &c[i], &s[i]);
        stream_init(&out[i], c[i], 10 + i); out[i].bytes = i < 2 ? BYTES : LATE; out[i].half_close = true;
        stream_init(&in[i], s[i], 10 + i);
        if (i < 2) CHECK(pthread_create(&tr[i], NULL, reader, &in[i]) == 0);
        CHECK(pthread_create(&tw[i], NULL, writer, &out[i]) == 0);
    }
    for (unsigned i = 0; i < STREAMS; ++i) { CHECK(pthread_join(tw[i], NULL) == 0); CHECK(out[i].error == 0); }
    /* Every byte is written and half-closed; much of it is still in the
     * descriptors, lwIP's queues, the pipes and the mesh. Quiesced means
     * every acknowledged byte is in the application's descriptor: while the
     * late readers do not read, a quiesce either expires or finds all of
     * their bytes readable there (socket buffers differ by platform). */
    uint64_t probes = 0;
    errno = 0;
    if (fipsd_ustack_quiesce(w->st, 300) == 0) {
        ++probes;
        for (unsigned i = 2; i < STREAMS; ++i) CHECK(ustack_stream_unread(s[i]) == LATE);
    } else {
        CHECK(errno == ETIMEDOUT);
    }
    uint64_t t0 = now_ms();
    fipsd_runtime_drain(w->rt);
    for (unsigned i = 2; i < STREAMS; ++i) CHECK(pthread_create(&tr[i], NULL, reader, &in[i]) == 0);
    CHECK(fipsd_runtime_run(w->rt) == FIPSD_RUN_OK);
    uint64_t took = now_ms() - t0;
    size_t delivered = 0;
    for (unsigned i = 0; i < STREAMS; ++i) {
        CHECK(pthread_join(tr[i], NULL) == 0);
        CHECK(in[i].bytes == out[i].bytes && in[i].error == 0);   /* all of it, then a clean end of stream */
        delivered += in[i].bytes;
        CHECK(app_close(c[i]) == 0 && app_close(s[i]) == 0);
        stream_fini(&out[i]); stream_fini(&in[i]);
    }
    fipsd_ustack_counters k = fipsd_ustack_counters_read(w->st);
    printf("transfers: %zu bytes on %u streams delivered across the stop in %llu ms (bound %u ms); probe %s\n",
           delivered, STREAMS, (unsigned long long)took, bound_ms, probes ? "quiesced" : "expired");
    CHECK(k.quiesced == 1 + probes && k.quiesce_expired == 0 && took < bound_ms);
}

static void busy(world *w, unsigned bound_ms)
{
    fipsd_ustack_listener *l = fipsd_ustack_listen(w->st, &w->b.our, 7100); CHECK(l);
    gof_socket_t c, s;
    open_stream(w, l, 7100, &c, &s);
    stream out, in;
    stream_init(&out, c, 7); stream_init(&in, s, 7);
    pthread_t tw, tr;
    CHECK(pthread_create(&tr, NULL, reader, &in) == 0);
    CHECK(pthread_create(&tw, NULL, writer, &out) == 0);   /* bytes 0: never stops */
    pthread_mutex_lock(&in.mu);
    while (!in.flowing) pthread_cond_wait(&in.cv, &in.mu);
    pthread_mutex_unlock(&in.mu);
    uint64_t took = graceful_stop(w);
    CHECK(pthread_join(tw, NULL) == 0 && pthread_join(tr, NULL) == 0);
    fipsd_ustack_counters k = fipsd_ustack_counters_read(w->st);
    printf("busy: quiesce expired, stream reset; stop took %llu ms (bound %u ms); reader verified %zu bytes; writer errno %d\n",
           (unsigned long long)took, bound_ms, in.bytes, out.error);
    CHECK(k.quiesced == 0 && k.quiesce_expired == 1);   /* the bound was reached ... */
    CHECK(took < bound_ms + SLACK_MS);                  /* ... and the stop did not hang past it */
    CHECK(out.error == EPIPE || out.error == ECONNRESET || out.error == ECONNABORTED);
    CHECK(in.bytes >= 256u * 1024u && ended(&in));   /* a verified prefix, then end of stream or a reset */
    CHECK(app_close(c) == 0 && app_close(s) == 0);
    stream_fini(&out); stream_fini(&in);
}

static void halfopen(world *w, unsigned bound_ms)
{
    fipsd_ustack_listener *l = fipsd_ustack_listen(w->st, &w->b.our, 7100); CHECK(l);
    /* 1. Idle half-open: A sent and half-closed, B read it all and keeps its side open. */
    gof_socket_t c1, s1;
    open_stream(w, l, 7100, &c1, &s1);
    stream o1, i1;
    stream_init(&o1, c1, 1); o1.bytes = 256u * 1024u; o1.half_close = true;
    stream_init(&i1, s1, 1);
    pthread_t t1, t2;
    CHECK(pthread_create(&t1, NULL, writer, &o1) == 0 && pthread_create(&t2, NULL, reader, &i1) == 0);
    CHECK(pthread_join(t1, NULL) == 0 && pthread_join(t2, NULL) == 0);
    CHECK(o1.error == 0 && i1.bytes == 256u * 1024u && i1.error == 0);
    /* 2. Half-open with bytes in flight: A half-closes at once, B (having
     * seen A's end of stream) writes BYTES on its open side and stops there. */
    gof_socket_t c2, s2;
    open_stream(w, l, 7100, &c2, &s2);
    CHECK(shutdown(c2, SHUT_WR) == 0);
    uint8_t byte;
    CHECK(app_recv(s2, &byte, 1) == 0);
    stream o2, i2;
    stream_init(&o2, s2, 2); o2.bytes = BYTES;
    stream_init(&i2, c2, 2);
    pthread_t t3, t4;
    CHECK(pthread_create(&t4, NULL, reader, &i2) == 0 && pthread_create(&t3, NULL, writer, &o2) == 0);
    CHECK(pthread_join(t3, NULL) == 0 && o2.error == 0);
    uint64_t took = graceful_stop(w);
    CHECK(pthread_join(t4, NULL) == 0);
    fipsd_ustack_counters k = fipsd_ustack_counters_read(w->st);
    printf("halfopen: idle half-open stream and %zu in-flight bytes on another's open side; stop took %llu ms (bound %u ms)\n",
           i2.bytes, (unsigned long long)took, bound_ms);
    CHECK(i2.bytes == BYTES && ended(&i2));   /* every byte B's stack took, then the stop's end */
    CHECK(k.quiesced == 1 && k.quiesce_expired == 0 && took < bound_ms);
    CHECK(app_close(c1) == 0 && app_close(s1) == 0 && app_close(c2) == 0 && app_close(s2) == 0);
    stream_fini(&o1); stream_fini(&i1); stream_fini(&o2); stream_fini(&i2);
}

typedef struct pending { world *w; fipsd_ustack_listener *l; const fips_ipv6_address *to; gof_socket_t fd; int error; } pending;
static void *connecting_thread(void *arg)
{
    pending *p = arg;
    errno = 0;
    p->fd = fipsd_ustack_connect(p->w->st, &p->w->a.our, p->to, 7200, 0);
    p->error = errno;
    return NULL;
}
static void *accepting_thread(void *arg)
{
    pending *p = arg;
    errno = 0;
    p->fd = fipsd_ustack_accept(p->l, NULL, 0);
    p->error = errno;
    return NULL;
}
static void connecting(world *w, unsigned bound_ms)
{
    /* An fd00:: address no node holds: nothing answers the SYN, which
     * keeps retrying in SYN_SENT after the connect gives up. */
    fips_ipv6_address nowhere = {{0xfd, 0xde, 0xad, 0xbe, 0xef}};
    errno = 0;
    CHECK(fipsd_ustack_connect(w->st, &w->a.our, &nowhere, 7200, 300) == GOF_INVALID_SOCKET && errno == ETIMEDOUT);
    fipsd_ustack_listener *l = fipsd_ustack_listen(w->st, &w->a.our, 7201); CHECK(l);
    pending pc = {w, NULL, &nowhere, GOF_INVALID_SOCKET, 0}, pa = {w, l, NULL, GOF_INVALID_SOCKET, 0};
    pthread_t tc, ta;
    CHECK(pthread_create(&tc, NULL, connecting_thread, &pc) == 0 && pthread_create(&ta, NULL, accepting_thread, &pa) == 0);
    uint64_t took = graceful_stop(w);
    CHECK(pthread_join(tc, NULL) == 0 && pthread_join(ta, NULL) == 0);
    fipsd_ustack_counters k = fipsd_ustack_counters_read(w->st);
    printf("connecting: stop took %llu ms with a SYN unanswered and a connect and an accept waiting (connect errno %d, accept errno %d)\n",
           (unsigned long long)took, pc.error, pa.error);
    /* The connect may have reached the stack or found it already stopped. */
    CHECK(pc.fd == GOF_INVALID_SOCKET && (pc.error == ECANCELED || pc.error == ENETDOWN));
    CHECK(pa.fd == GOF_INVALID_SOCKET && pa.error == ECANCELED);
    CHECK(k.quiesced == 1 && k.quiesce_expired == 0 && took < bound_ms);
}

/* nostrc-ip5iq. The seam (ustack_test_seam) runs the race the quiesce check
 * must survive, step by step: pump up has peeked the writer's bytes and not
 * yet counted them; the check takes its first sample of the connection; the
 * pump counts the bytes and takes them off the descriptor, and stops before
 * posting them; the check takes its second sample. Nothing then shows the
 * bytes but the count, and the verdict must be busy. Sampling up_pending
 * before the descriptor gave "quiesced" here, and the stop dropped them. */
enum { SEAM_ARMED, SEAM_PEEKED, SEAM_SAMPLED, SEAM_TAKEN, SEAM_VERDICT, SEAM_DONE };
typedef struct inflight_seam {
    GoChannel *to_test, *to_pump, *to_check;   /* tokens: where each paused side waits */
    _Atomic(const ustack_conn *) conn;          /* the writer's: the first to peek */
    _Atomic int stage;
    _Atomic bool busy;
} inflight_seam;
static void seam_pause(inflight_seam *s, int stage, GoChannel *resume)
{
    atomic_store(&s->stage, stage);
    CHECK(go_channel_send(s->to_test, (void *)(intptr_t)stage) == 0);
    void *v = NULL;
    CHECK(go_channel_receive(resume, &v) == 0 && v);
}
static void inflight_hook(void *user, ustack_seam_point point, const ustack_conn *c, bool busy)
{
    inflight_seam *s = user;
    const ustack_conn *mine = NULL;
    int stage = atomic_load(&s->stage);
    if (point == USTACK_SEAM_PUMP_PEEKED && stage == SEAM_ARMED) {
        if (atomic_compare_exchange_strong(&s->conn, &mine, c)) seam_pause(s, SEAM_PEEKED, s->to_pump);
        return;
    }
    if (c != atomic_load(&s->conn)) return;
    if (point == USTACK_SEAM_QUIESCE_SAMPLED && stage == SEAM_PEEKED) seam_pause(s, SEAM_SAMPLED, s->to_check);
    else if (point == USTACK_SEAM_PUMP_TAKEN && stage == SEAM_SAMPLED) seam_pause(s, SEAM_TAKEN, s->to_pump);
    else if (point == USTACK_SEAM_QUIESCE_VERDICT && stage == SEAM_TAKEN) {
        atomic_store(&s->busy, busy);
        atomic_store(&s->stage, SEAM_VERDICT);
        CHECK(go_channel_send(s->to_test, (void *)(intptr_t)SEAM_VERDICT) == 0);
    }
}
static void seam_expect(inflight_seam *s, int stage)
{
    void *v = NULL;
    GoSelectCase cases[] = {{GO_SELECT_RECEIVE, s->to_test, NULL, &v}};
    if (go_select_timeout(cases, 1, WAIT_MS).selected_case != 0 || (intptr_t)v != stage) {
        fprintf(stderr, "inflight: expected seam stage %d, got %d (stage %d)\n", stage, (int)(intptr_t)v, atomic_load(&s->stage));
        abort();
    }
}
#define INFLIGHT 3000u   /* well under one pump chunk: one peek takes it all */
static void inflight(world *w, unsigned bound_ms)
{
    fipsd_ustack_listener *l = fipsd_ustack_listen(w->st, &w->b.our, 7100); CHECK(l);
    gof_socket_t c, s;
    open_stream(w, l, 7100, &c, &s);
    inflight_seam seam = {go_channel_create(4), go_channel_create(1), go_channel_create(1), NULL, SEAM_ARMED, false};
    CHECK(seam.to_test && seam.to_pump && seam.to_check);
    ustack_test_seam(inflight_hook, &seam);
    stream in;
    stream_init(&in, s, 5);
    pthread_t tr;
    CHECK(pthread_create(&tr, NULL, reader, &in) == 0);
    uint8_t buf[INFLIGHT];
    for (size_t i = 0; i < sizeof buf; ++i) buf[i] = pattern(5, i);
    CHECK(write_all(c, buf, sizeof buf) == 0);
    seam_expect(&seam, SEAM_PEEKED);               /* pump up: peeked, not counted */
    uint64_t t0 = now_ms();
    fipsd_runtime_drain(w->rt);                    /* the quiesce starts its checks */
    seam_expect(&seam, SEAM_SAMPLED);              /* the check took its first sample */
    CHECK(go_channel_send(seam.to_pump, (void *)1) == 0);
    seam_expect(&seam, SEAM_TAKEN);                /* counted, off fd, not posted */
    CHECK(go_channel_send(seam.to_check, (void *)1) == 0);
    seam_expect(&seam, SEAM_VERDICT);              /* the check's second sample, its verdict */
    bool busy = atomic_load(&seam.busy);
    printf("inflight: %u bytes between the descriptor and the stack; the quiesce check said %s\n",
           INFLIGHT, busy ? "busy" : "quiesced");
    CHECK(busy);
    atomic_store(&seam.stage, SEAM_DONE);
    CHECK(go_channel_send(seam.to_pump, (void *)1) == 0);   /* the pump posts them */
    CHECK(fipsd_runtime_run(w->rt) == FIPSD_RUN_OK);
    uint64_t took = now_ms() - t0;
    CHECK(pthread_join(tr, NULL) == 0);
    ustack_test_seam(NULL, NULL);
    fipsd_ustack_counters k = fipsd_ustack_counters_read(w->st);
    printf("inflight: stop took %llu ms (bound %u ms); the reader got %zu of %u bytes\n",
           (unsigned long long)took, bound_ms, in.bytes, INFLIGHT);
    CHECK(in.bytes == INFLIGHT && ended(&in));
    CHECK(k.quiesced == 1 && k.quiesce_expired == 0 && took < bound_ms);
    CHECK(app_close(c) == 0 && app_close(s) == 0);
    stream_fini(&in);
    go_channel_unref(seam.to_test); go_channel_unref(seam.to_pump); go_channel_unref(seam.to_check);
}

int main(int argc, char **argv)
{
    app_watch_sigpipe();
    const char *which = argc > 1 ? argv[1] : "";
    if (argc > 2 && !strcmp(argv[2], "tcp")) ustack_stream_force_loopback(true);
    bool is_busy = !strcmp(which, "busy");
    /* Graceful cases: a bound they must not reach. busy: a short one it must. */
    unsigned bound_ms = is_busy ? 1500u : 20000u;
    world w;
    world_init(&w, &(fipsd_ustack_config){.quiesce_ms = bound_ms});
    world_up(&w);
    if (!strcmp(which, "transfers")) transfers(&w, bound_ms);
    else if (is_busy) busy(&w, bound_ms);
    else if (!strcmp(which, "halfopen")) halfopen(&w, bound_ms);
    else if (!strcmp(which, "connecting")) connecting(&w, bound_ms);
    else if (!strcmp(which, "inflight")) inflight(&w, bound_ms);
    else { fprintf(stderr, "usage: %s transfers|busy|halfopen|connecting|inflight\n", argv[0]); return 2; }
    CHECK(app_sigpipes == 0);
    world_destroy(&w);
    printf("stop ordering, %s%s: ok\n", which, argc > 2 ? " over loopback TCP" : "");
    return 0;
}
