/* A connect outlasts a path that takes seconds to come up (nostrc-zfm86).
 * lwIP resent a SYN every second without backing off and gave up after six
 * resends, so a connect failed ETIMEDOUT about 6.75 s after it began: the
 * embedded spike peer, connecting while a lossy mesh link was still coming
 * up, aborted. A kernel backs its SYN off (RFC 6298 5.5) and waits about two
 * minutes. Two in-process nodes (ustack_harness.h); the drop seam loses
 * every SYN A sends during the first PATH_DOWN_MS of a connect with no
 * timeout of its own. The connect must succeed, after the path came up,
 * with the backoff measured in lwIP slow ticks, not host scheduling time.
 * Then a stream moves, its RTO back at lwIP's estimate, not the
 * SYN's backed-off one: a lost data segment is resent within RTO_BOUND_S.
 * Every wait is bounded (ustack_app.h, lwIP's SYN retries). */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include "ustack/internal.h"   /* ustack_test_drop_out */
#include <time.h>
#include "lwip/priv/tcp_priv.h" /* tcp_ticks on the stack fiber */

#define PATH_DOWN_MS 10000u     /* past the old 6.75 s, before the backed-off SYN at about 15 s */
#define MAX_SYNS 8u
#define RTO_BOUND_TICKS 5u      /* 2.5 s in lwIP slow ticks; initial data RTO is two ticks */

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

typedef struct path {
    uint8_t a[16], b[16];
    double t0;
    _Atomic bool on, lose_data;
    /* the stack fiber's; read by the test after the connect */
    double syn_at[MAX_SYNS];
    uint32_t syn_ticks[MAX_SYNS];
    _Atomic unsigned syns, dropped;
    uint32_t lost_seq, lost_tick, resent_tick; double lost_at, resent_at;
    _Atomic unsigned lost, resent;
} path;
static path x;

static bool seam(void *user, uint8_t *p, size_t len, bool retransmission)
{
    (void)retransmission;
    path *q = user;
    if (!atomic_load(&q->on) || len < 60 || p[6] != 6 || memcmp(p + 8, q->a, 16) || memcmp(p + 24, q->b, 16)) return false;
    uint8_t *tcp = p + 40;
    size_t data = len - 40 - (size_t)(tcp[12] >> 4) * 4;
    double now = now_s();
    if ((tcp[13] & 0x12) == 0x02) {   /* A's SYN */
        unsigned n = atomic_load(&q->syns);
        if (n < MAX_SYNS) { q->syn_at[n] = now; q->syn_ticks[n] = tcp_ticks; }
        atomic_store(&q->syns, n + 1);
        if (now - q->t0 >= PATH_DOWN_MS / 1000.0) return false;
        atomic_fetch_add(&q->dropped, 1);
        return true;
    }
    if (!data || !atomic_load(&q->lose_data)) return false;
    uint32_t seq = be32(tcp + 4);
    if (!atomic_load(&q->lost)) { q->lost_seq = seq; q->lost_at = now; q->lost_tick = tcp_ticks; atomic_store(&q->lost, 1); return true; }
    if (seq == q->lost_seq && !atomic_load(&q->resent)) { q->resent_at = now; q->resent_tick = tcp_ticks; atomic_store(&q->resent, 1); }
    return false;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);   /* the line survives a failed check's abort */
    app_watch_sigpipe();
    world w;
    world_init(&w, NULL);
    world_up(&w);
    fipsd_ustack *st = w.st;
    fipsd_ustack_listener *l = fipsd_ustack_listen(st, &w.b.our, 0); CHECK(l);
    memcpy(x.a, w.a.our.bytes, 16); memcpy(x.b, w.b.our.bytes, 16);
    ustack_test_drop_out(seam, &x);
    fipsd_ustack_counters k0 = fipsd_ustack_counters_read(st);
    x.t0 = now_s();
    atomic_store(&x.on, true);
    errno = 0;
    gof_socket_t c = fipsd_ustack_connect(st, &w.a.our, &w.b.our, fipsd_ustack_listener_port(l), 0);
    int connect_errno = errno;
    double took = now_s() - x.t0;
    unsigned syns = atomic_load(&x.syns), shown = syns < MAX_SYNS ? syns : MAX_SYNS;
    printf("connect %s after %.2f s: %u SYNs, %u lost while the path was down (%.1f s); gaps",
           c != GOF_INVALID_SOCKET ? "succeeded" : "failed", took, syns, atomic_load(&x.dropped), PATH_DOWN_MS / 1000.0);
    for (unsigned i = 1; i < shown; ++i) printf(" %.2f", x.syn_at[i] - x.syn_at[i - 1]);
    printf(" s (errno %d)\n", c != GOF_INVALID_SOCKET ? 0 : connect_errno);
    CHECK(c != GOF_INVALID_SOCKET);                     /* not ETIMEDOUT at about 6.75 s */
    CHECK(took >= PATH_DOWN_MS / 1000.0);
    CHECK(atomic_load(&x.dropped) >= 4 && syns == atomic_load(&x.dropped) + 1 && syns <= MAX_SYNS);
    for (unsigned i = 1; i < syns; ++i) {
        uint32_t ticks = x.syn_ticks[i] - x.syn_ticks[i - 1];
        CHECK(ticks == (uint32_t)(LWIP_TCP_RTO_TIME / TCP_SLOW_INTERVAL) << (i - 1));
    }
    gof_socket_t s = fipsd_ustack_accept(l, NULL, WAIT_MS); CHECK(s != GOF_INVALID_SOCKET);
    bound(c); bound(s);

    /* The data's RTO: one segment, lost; nothing after it brings duplicate
     * ACKs, so only the RTO (or a tail loss probe) resends it. */
    atomic_store(&x.lose_data, true);
    uint8_t msg[512], got[512];
    for (size_t i = 0; i < sizeof msg; ++i) msg[i] = pattern(7, i);
    CHECK(write_all(c, msg, sizeof msg) == 0);
    size_t n = 0;
    while (n < sizeof got) { ssize_t r = app_recv(s, got + n, sizeof got - n); CHECK(r > 0); n += (size_t)r; }
    CHECK(memcmp(msg, got, sizeof msg) == 0);
    fipsd_ustack_counters k1 = fipsd_ustack_counters_read(st);
    printf("data segment lost, resent %.2f s later; RTOs %llu\n",
           atomic_load(&x.resent) ? x.resent_at - x.lost_at : -1.0, (unsigned long long)(k1.rtos - k0.rtos));
    CHECK(atomic_load(&x.lost) == 1 && atomic_load(&x.resent) == 1);
    CHECK(x.resent_tick - x.lost_tick <= RTO_BOUND_TICKS);
    atomic_store(&x.on, false);
    ustack_test_drop_out(NULL, NULL);
    CHECK(app_close(c) == 0 && app_close(s) == 0);
    CHECK(app_sigpipes == 0);
    fipsd_ustack_listener_close(l);
    fipsd_runtime_shutdown(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
    world_destroy(&w);
    puts("ustack SYN backoff outlasting a path that comes up late: ok");
    return 0;
}
