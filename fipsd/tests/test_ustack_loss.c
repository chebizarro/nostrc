/* Loss recovery of the userspace TCP stack (nostrc-o2xea): NewReno partial
 * acknowledgements (RFC 6582) around lwIP's Reno. Two in-process nodes
 * (ustack_harness.h); the stack's drop seam loses three new data segments
 * of one stream inside one window, a few segments apart. lwIP's fast
 * retransmit repairs the first hole; each partial ACK then retransmits the
 * next at once, so the three are sent again exactly once each and no RTO
 * (go-back-N over the whole window, at least 1 s) runs. Plain Reno leaves
 * fast recovery on the first new ACK and waits for the RTO for the other two.
 * The seam sees every segment, so the data segments sent again are counted
 * there, by the stack's own mark of a retransmission (its total also holds
 * the closing FIN some connections repeat; and a new segment a full pipe
 * refused comes back to the seam when it is sent, which is not one). */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include "ustack/internal.h"   /* ustack_test_drop_out */
#include <pthread.h>
#include <time.h>

#define STREAM_BYTES (2u * 1024u * 1024u)
static const unsigned lose[] = {200, 203, 206};   /* new data segments, counted from the stream's first */
#define LOSSES (sizeof lose / sizeof lose[0])

typedef struct lossy {
    uint8_t from[16];
    bool started; uint32_t next;   /* the sequence number after the highest sent */
    unsigned segments;             /* new data segments seen */
    _Atomic unsigned dropped, resent;
} lossy;
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
/* The stack fiber's: new data from `from` (a sequence number at or past the
 * highest seen; a retransmission always goes through, and so does a new
 * segment seen before, which a full pipe refused). */
static bool drop(void *user, const uint8_t *p, size_t len, bool retransmission)
{
    lossy *x = user;
    if (len < 60 || p[6] != 6 || memcmp(p + 8, x->from, 16)) return false;
    size_t data = len - 40 - (size_t)(p[52] >> 4) * 4;
    if (!data) return false;
    if (retransmission) { atomic_fetch_add(&x->resent, 1); return false; }
    uint32_t seq = be32(p + 44), end = seq + (uint32_t)data;
    if (x->started && (int32_t)(seq - x->next) < 0) return false;
    x->started = true; x->next = end;
    unsigned i = x->segments++;
    for (size_t k = 0; k < LOSSES; ++k)
        if (i == lose[k]) { atomic_fetch_add(&x->dropped, 1); return true; }
    return false;
}
static void *send_run(void *arg)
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
static void transfer(world *w, fipsd_ustack_listener *l, size_t bytes, uint32_t seed)
{
    gof_socket_t c = fipsd_ustack_connect(w->st, &w->a.our, &w->b.our, fipsd_ustack_listener_port(l), WAIT_MS);
    CHECK(c != GOF_INVALID_SOCKET);
    gof_socket_t a = fipsd_ustack_accept(l, NULL, WAIT_MS); CHECK(a != GOF_INVALID_SOCKET);
    bound(c); bound(a);
    job j = {c, bytes, seed, 0};
    pthread_t t;
    CHECK(pthread_create(&t, NULL, send_run, &j) == 0);
    uint8_t buf[32768];
    size_t got = 0;
    for (;;) {
        ssize_t n = app_recv(a, buf, sizeof buf);
        if (n < 0 && app_errno() == EINTR) continue;
        CHECK(n >= 0);
        if (n == 0) break;
        for (ssize_t i = 0; i < n; ++i)
            if (buf[i] != pattern(seed, got + (size_t)i)) { fprintf(stderr, "mismatch at %zu\n", got + (size_t)i); abort(); }
        got += (size_t)n;
    }
    CHECK(got == bytes && pthread_join(t, NULL) == 0);
    CHECK(app_close(c) == 0 && app_close(a) == 0);
}

int main(void)
{
    world w;
    world_init(&w, NULL);
    static lossy x;
    world_up(&w);
    memcpy(x.from, w.a.our.bytes, 16);
    fipsd_ustack_listener *l = fipsd_ustack_listen(w.st, &w.b.our, 0); CHECK(l);
    transfer(&w, l, 64 * 1024, 7);   /* sessions up, an RTT sample taken */
    fipsd_ustack_counters k0 = fipsd_ustack_counters_read(w.st);
    struct timespec t0, t1;
    ustack_test_drop_out(drop, &x);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    transfer(&w, l, STREAM_BYTES, 9);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    ustack_test_drop_out(NULL, NULL);
    fipsd_ustack_counters k1 = fipsd_ustack_counters_read(w.st);
    uint64_t rex = k1.retransmits - k0.retransmits, partial = k1.partial_acks - k0.partial_acks;
    printf("%u KiB with %u segments lost in one window: data segments sent again %u, partial ACKs %llu "
           "(stack retransmits %llu, pipe full %llu), %.3f s\n", STREAM_BYTES / 1024, atomic_load(&x.dropped),
           atomic_load(&x.resent), (unsigned long long)partial, (unsigned long long)rex,
           (unsigned long long)(k1.out_full - k0.out_full),
           (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9);
    CHECK(atomic_load(&x.dropped) == LOSSES);
    CHECK(partial == LOSSES - 1);                /* fast retransmit, then one partial ACK per later hole */
    CHECK(atomic_load(&x.resent) == LOSSES);     /* each lost segment once: no RTO resent the window */
    fipsd_ustack_listener_close(l);
    fipsd_runtime_drain(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
    world_destroy(&w);
    puts("ustack NewReno loss recovery: ok");
    return 0;
}
