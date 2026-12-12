/* Initial sequence numbers of the userspace TCP stack (nostrc-nkmdx): RFC 6528,
 * M + F(4-tuple, key) (fipsd/lwip/port/fipsd_lwip_hooks.h). lwIP's own is a
 * process-wide counter, 6510 plus its timer ticks, so one connection's ISN
 * gave away the next. Checks:
 *  - one 4-tuple's ISN advances with the 4 us clock, as RFC 9293 3.4.1 wants;
 *  - the ISNs of tuples a port or an address byte apart, taken back to back,
 *    lie nowhere near each other (a counter would give the same or the next);
 *  - a new stack (fipsd_ustack_create) draws a new key: the same tuple's ISN
 *    moves by far more than the clock did;
 *  - the SYN and SYN-ACK lwIP sends carry the hook's ISN, through the drop
 *    seam: the hook, computed again on the same tuple when the segment
 *    leaves, is at most a few clock ticks ahead of it.
 * "Near" is within 2^16 (0.26 s of clock); a keyed hash's offsets land there
 * by chance with probability 2^-16 per pair, and each check allows one. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack_harness.h"
#include "ustack/internal.h"   /* ustack_test_drop_out */
#include "fipsd_lwip_hooks.h"  /* fipsd_lwip_isn */
#include <pthread.h>
#include <time.h>

#define NEAR (1u << 16)
#define TUPLES 64
static bool is_near(uint32_t a, uint32_t b) { uint32_t d = a - b; return d < NEAR || d > 0u - NEAR; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

typedef struct tuple { uint8_t local[16], remote[16]; uint16_t lport, rport; } tuple;
static tuple tuple_k(unsigned k)   /* k = 0 the base; odd k a port apart, even k an address byte */
{
    tuple t = {.lport = 49152, .rport = 443};
    memset(t.local, 0xfd, 16); memset(t.remote, 0xfd, 16);
    t.local[15] = 1; t.remote[15] = 2;
    if (k % 2) t.lport = (uint16_t)(t.lport + (k + 1) / 2);
    else if (k) t.remote[15] = (uint8_t)(2 + k / 2);
    return t;
}
static uint32_t isn(const tuple *t) { return fipsd_lwip_isn(t->local, t->lport, t->remote, t->rport); }

static void same_tuple_advances(void)
{
    tuple t = tuple_k(0);
    uint64_t t0 = now_us();
    uint32_t a = isn(&t);
    uint64_t t1 = now_us();
    struct timespec ten = {0, 10 * 1000 * 1000};
    while (nanosleep(&ten, &ten) != 0 && errno == EINTR) {}
    uint64_t t2 = now_us();
    uint32_t b = isn(&t);
    uint64_t t3 = now_us();
    uint32_t d = b - a;
    printf("same tuple 10 ms apart: ISN advanced %u (clock between %llu and %llu us)\n", d,
           (unsigned long long)(t2 - t1), (unsigned long long)(t3 - t0));
    /* 4 us a tick; one tick either side for the two clocks' reads. */
    CHECK(d + 1 >= (uint32_t)((t2 - t1) / 4));
    CHECK(d <= (uint32_t)((t3 - t0) / 4) + 1);
}
static void tuples_unrelated(void)
{
    tuple base = tuple_k(0);
    unsigned nearby = 0;
    for (unsigned k = 1; k <= TUPLES; ++k) {
        tuple t = tuple_k(k);
        uint32_t a = isn(&base), b = isn(&t);
        if (is_near(a, b)) ++nearby;
    }
    printf("%u tuples a port or an address byte from the base: %u with an ISN near its\n", TUPLES, nearby);
    CHECK(nearby <= 1);
}
static void stacks_unrelated(void)
{
    uint32_t before[TUPLES];
    for (unsigned k = 0; k < TUPLES; ++k) { tuple t = tuple_k(k); before[k] = isn(&t); }
    uint64_t t0 = now_us();
    fipsd_ustack *st = fipsd_ustack_create(NULL); CHECK(st);   /* a new stack, a new key */
    fipsd_ustack_destroy(st);
    unsigned nearby = 0;
    for (unsigned k = 0; k < TUPLES; ++k) { tuple t = tuple_k(k); if (is_near(isn(&t), before[k])) ++nearby; }
    printf("%u tuples across a new stack (%llu us later): %u with an ISN near the old stack's\n", TUPLES,
           (unsigned long long)(now_us() - t0), nearby);
    CHECK(nearby <= 1);
}

typedef struct syns {
    unsigned seen; uint32_t keys[16];   /* the stack fiber's: each segment's ports and flags, once */
    _Atomic unsigned syn, synack, behind; _Atomic uint32_t worst;
} syns;
/* The stack fiber's: each connection's first SYN or SYN-ACK against the hook
 * on its tuple now. (Not by lwIP's retransmission mark: lwIP numbers an
 * active open's SYN ISN - 1 with snd_nxt at the ISN, so the hook that sets
 * the mark takes the first SYN for one; nostrc-sluuo.) */
static bool watch(void *user, uint8_t *p, size_t len, bool retransmission)
{
    (void)retransmission;
    syns *s = user;
    if (len < 60 || p[6] != 6) return false;
    uint8_t flags = p[53] & 0x3f;
    if (flags != 0x02 && flags != 0x12) return false;
    uint32_t key = (uint32_t)be16(p + 40) << 16 ^ be16(p + 42) ^ (uint32_t)flags << 8;
    for (unsigned k = 0; k < s->seen; ++k) if (s->keys[k] == key) return false;
    if (s->seen < sizeof s->keys / sizeof s->keys[0]) s->keys[s->seen++] = key;
    uint32_t seq = be32(p + 44), now = fipsd_lwip_isn(p + 8, be16(p + 40), p + 24, be16(p + 42));
    uint32_t d = now - seq;
    atomic_fetch_add(flags == 0x02 ? &s->syn : &s->synack, 1);
    if (d >= NEAR) atomic_fetch_add(&s->behind, 1);
    uint32_t w = atomic_load(&s->worst);
    while (d > w && !atomic_compare_exchange_weak(&s->worst, &w, d)) {}
    return false;
}
static void wire(void)
{
    world w;
    world_init(&w, NULL);
    world_up(&w);
    static syns s;
    ustack_test_drop_out(watch, &s);
    fipsd_ustack_listener *l = fipsd_ustack_listen(w.st, &w.b.our, 0); CHECK(l);
    for (int i = 0; i < 4; ++i) {
        gof_socket_t c = fipsd_ustack_connect(w.st, &w.a.our, &w.b.our, fipsd_ustack_listener_port(l), WAIT_MS);
        CHECK(c != GOF_INVALID_SOCKET);
        gof_socket_t a = fipsd_ustack_accept(l, NULL, WAIT_MS); CHECK(a != GOF_INVALID_SOCKET);
        bound(c); bound(a);
        uint8_t out[512], in[sizeof out];   /* the connection carries data from its ISN on */
        for (size_t k = 0; k < sizeof out; ++k) out[k] = pattern((uint32_t)i, k);
        CHECK(write_all(c, out, sizeof out) == 0);
        for (size_t got = 0; got < sizeof in;) {
            ssize_t n = app_recv(a, in + got, sizeof in - got);
            if (n < 0 && app_errno() == EINTR) continue;
            CHECK(n > 0);
            got += (size_t)n;
        }
        CHECK(!memcmp(in, out, sizeof in));
        CHECK(app_close(c) == 0 && app_close(a) == 0);
    }
    ustack_test_drop_out(NULL, NULL);
    printf("%u SYNs and %u SYN-ACKs: %u not from the hook, the hook at most %u ticks ahead\n",
           atomic_load(&s.syn), atomic_load(&s.synack), atomic_load(&s.behind), atomic_load(&s.worst));
    CHECK(atomic_load(&s.syn) == 4 && atomic_load(&s.synack) == 4);
    CHECK(atomic_load(&s.behind) == 0);
    fipsd_ustack_listener_close(l);
    fipsd_runtime_drain(w.rt); CHECK(fipsd_runtime_run(w.rt) == FIPSD_RUN_OK);
    world_destroy(&w);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    fipsd_ustack *st = fipsd_ustack_create(NULL); CHECK(st);   /* keys the hook */
    fipsd_ustack_destroy(st);
    same_tuple_advances();
    tuples_unrelated();
    stacks_unrelated();
    wire();
    puts("ustack RFC 6528 initial sequence numbers: ok");
    return 0;
}
