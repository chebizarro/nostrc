/* Spike nostrc-28k61: two in-process FIPS nodes over the loopback transport,
 * no TUN device and no root. Each node runs the real IPv6 shim; the shim's
 * "device" is one end of a datagram socketpair injected through the existing
 * fipsd_tun_ops/fipsd_tun_platform seam, and the other end is an lwIP netif
 * (ustack) carrying the node's fd00::/8 address. Applications on ordinary
 * threads then use plain blocking sockets:
 *   1. B listens on [B]:7000; A connects to B's fd00:: address; A streams
 *      PAYLOAD bytes, B echoes them, A verifies every byte and the EOFs.
 *   2. The reverse direction: A listens on [A]:7001, B connects, a
 *      request/response exchange and an orderly close.
 *   3. A connect to a closed port on B is refused (RST across the mesh).
 * Every wait is a channel select, a parked fiber or a blocking socket call
 * with a bound; no sleeps, no polling. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack.h"
#include "ipv6/shim.h"
#include "tun/internal.h"
#include "tun/lifecycle.h"
#include "node/context.h"
#include "node/handlers/handlers.h"
#include "node/netmon.h"
#include "transport/loopback.h"
#include "config/config.h"
#include "select.h"
#include <fips/proto/framing.h>
#include <fips/identity/address.h>
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define WAIT_MS 60000u
#define PAYLOAD (4u * 1024u * 1024u)
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

typedef struct node {
    const char *name;
    fipsd_config *config; GoSwap *configs;
    fipsd_node_handlers *h; fipsd_node *node; fipsd_transport *transport;
    fipsd_netmon_source netmon; fips_peer_identity identity; const fips_transport_addr *addr;
    int pair[2]; fipsd_tun *tun; fipsd_tun_service service; fipsd_ipv6_shim *shim; GoChannel *pass;
    ustack_if *uif; uint8_t our[16];
} node;
static const char *yaml_a = "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true}, control: {enabled: false}}";
static const char *yaml_b = "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222', persistent: true}, control: {enabled: false}}";
static fipsd_network_snapshot *network(void *arg) { (void)arg; fipsd_network_snapshot *s = calloc(1, sizeof *s); CHECK(s); return s; }

/* The packet pipe: the shim's device is pair[0]; ustack owns pair[1]. */
static int pipe_open(fipsd_tun *t)
{
    node *n = t->ops.user;
    CHECK(fipsd_network_fd_prepare(n->pair[0]) == 0);
    memcpy(t->name, "pipe0", 6);
    return n->pair[0];
}
static int nothing(fipsd_tun *t, bool up) { (void)t; (void)up; return 0; }
static int mtu_ok(fipsd_tun *t) { (void)t; return 0; }
static int route(fipsd_tun *t, bool up) { t->routed = up; return 0; }
static int close_fd(void *arg, int fd) { node *n = arg; CHECK(fd == n->pair[0]); return close(fd); }
static unsigned index_of(void *arg, const char *name) { (void)arg; (void)name; return 3; }
static const fipsd_tun_platform pipe_platform = {.os = FIPSD_TUN_LINUX, .family_header = 0, .open = pipe_open,
    .address = nothing, .mtu = mtu_ok, .up = nothing, .route = route, .destroy = fipsd_tun_no_destroy};

static void node_init(node *n, fipsd_loopback_network *net, const char *name, const char *address, const char *yaml,
                      const fipsd_node_handlers_config *hcfg)
{
    memset(n, 0, sizeof *n); n->name = name;
    n->config = fipsd_config_parse(yaml, strlen(yaml), NULL); CHECK(n->config);
    n->configs = go_swap_create(n->config, fipsd_config_free); CHECK(n->configs);
    n->h = fipsd_node_handlers_create(hcfg); CHECK(n->h);
    n->netmon = (fipsd_netmon_source){.read = network, .injected = true};
    fipsd_node_options options = {.workers = 2, .peer_capacity = hcfg->peer_capacity, .netmon_source = &n->netmon};
    fipsd_node_handlers_install(n->h, &options);
    n->node = fipsd_node_create(n->configs, &options); CHECK(n->node);
    n->transport = fipsd_loopback_transport_create(net, (fips_transport_id){1}, "loop", address, 1357); CHECK(n->transport);
    n->transport->interface_name = "loop-spike";
    n->addr = fipsd_loopback_transport_address(n->transport);
    CHECK(fipsd_transport_register(fipsd_node_transports(n->node), n->transport) == 0);
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, n->pair) == 0);
    for (int i = 0; i < 2; ++i) {
        int size = 262144;
        (void)setsockopt(n->pair[i], SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
        (void)setsockopt(n->pair[i], SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
    }
    fipsd_tun_ops ops = *fipsd_tun_system_ops(); ops.user = n; ops.close = close_fd; ops.ifindex = index_of;
    fipsd_tun_config cfg = {.name = "fips0", .transport_mtu = 1357, .mtu = 0};
    n->tun = fipsd_tun_create(&cfg, &ops, &pipe_platform); CHECK(n->tun);
    fipsd_tun_service_init(&n->service, n->tun, n->node);
    n->pass = go_channel_create(256); CHECK(n->pass);
    fipsd_ipv6_shim_config scfg = {.tun = n->tun, .handlers = n->h, .passthrough = n->pass,
        .payload_limit = fips_framing_payload_limit(1357), .host_queue = 1024, .path_capacity = 8, .key_capacity = 8};
    n->shim = fipsd_ipv6_shim_create(&scfg); CHECK(n->shim);
    fipsd_tun_service_set_shim(&n->service, n->shim);
}
/* After start: the identity is loaded once the node subsystem has started. */
static void node_identity(node *n)
{
    const fipsd_node_context *c = fipsd_node_get_context(n->node);
    fips_xonly_pubkey key = fips_identity_pubkey(fipsd_node_identity(c));
    CHECK(fips_peer_identity_from_pubkey(fipsd_node_secp(c), &key, &n->identity) == FIPS_IDENTITY_OK);
    ustack_if_address(n->uif, n->our);
    CHECK(!memcmp(n->our, fipsd_ipv6_peer_address(&n->identity.node_addr).bytes, 16));
}
/* The pipe's address: the one the TUN layer assigned at start, as the shim reads it. */
static int pipe_address(void *ctx, uint8_t out[16])
{
    node *n = ctx;
    if (fipsd_tun_status_read(n->tun).state != FIPSD_TUN_UP) { errno = ENODEV; return -1; }
    memcpy(out, fipsd_tun_address(n->tun).bytes, 16);
    return 0;
}
static void await(node *n, fipsd_notice_kind kind, const fips_node_addr *peer)
{
    for (;;) {
        void *value = NULL; GoSelectCase cases[] = {{GO_SELECT_RECEIVE, n->pass, NULL, &value}};
        GoSelectResult r = go_select_timeout(cases, 1, WAIT_MS);
        if (r.selected_case != 0 || !value) { fprintf(stderr, "%s: no notice of kind %d\n", n->name, kind); abort(); }
        fipsd_node_notice *e = value;
        bool match = e->kind == kind && (!peer || !memcmp(peer->bytes, e->peer.bytes, 16));
        fipsd_node_notice_free(e);
        if (match) return;
    }
}
static void drain(node *n) { void *v; while (go_channel_try_receive(n->pass, &v) == 0) fipsd_node_notice_free(v); }

/* ---- the application: plain blocking sockets on ordinary threads ---- */
static void timeouts(int fd)
{
    struct timeval tv = {.tv_sec = WAIT_MS / 1000u};
    CHECK(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0);
    CHECK(setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) == 0);
}
static void write_all(int fd, const uint8_t *b, size_t n)
{
    while (n) { ssize_t w = write(fd, b, n); if (w < 0 && errno == EINTR) continue; CHECK(w > 0); b += w; n -= (size_t)w; }
}
static uint8_t pattern(size_t i) { return (uint8_t)(i * 2654435761u >> 13); }
static void *echo_thread(void *arg)     /* B: echo until EOF, then close */
{
    int fd = (int)(intptr_t)arg; uint8_t buf[32768]; size_t total = 0;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        CHECK(n >= 0);
        if (n == 0) break;
        write_all(fd, buf, (size_t)n); total += (size_t)n;
    }
    CHECK(total == PAYLOAD);
    CHECK(shutdown(fd, SHUT_WR) == 0);
    return NULL;
}
static void *send_thread(void *arg)     /* A: stream the pattern, then half-close */
{
    int fd = (int)(intptr_t)arg; static uint8_t buf[65536];
    for (size_t off = 0; off < PAYLOAD; off += sizeof buf) {
        for (size_t i = 0; i < sizeof buf; ++i) buf[i] = pattern(off + i);
        write_all(fd, buf, sizeof buf);
    }
    CHECK(shutdown(fd, SHUT_WR) == 0);
    return NULL;
}
static double now_s(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9; }
static const char *fmt(const uint8_t a[16], char *out) { return inet_ntop(AF_INET6, a, out, INET6_ADDRSTRLEN); }

int main(void)
{
    signal(SIGPIPE, SIG_IGN);  /* the spike's own process; a library would use SO_NOSIGPIPE/MSG_NOSIGNAL only */
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg);
    rcfg.workers = 2; rcfg.handle_signals = false; rcfg.grace_ms = 20000;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); CHECK(rt);
    fipsd_loopback_network *net = fipsd_loopback_network_create(); CHECK(net);
    fipsd_node_handlers_config hcfg; fipsd_node_handlers_config_default(&hcfg);
    hcfg.peer_capacity = 4; hcfg.tree_peer_capacity = 4; hcfg.session_capacity = 4; hcfg.cache_entries = 64; hcfg.notice_capacity = 256;
    hcfg.tick_ms = 200; hcfg.tree_announce_min_interval_ms = 100; hcfg.bloom_debounce_ms = 100; hcfg.link_dead_timeout_ms = 30000;
    node a, b;
    node_init(&a, net, "A", "loop:a", yaml_a, &hcfg); node_init(&b, net, "B", "loop:b", yaml_b, &hcfg);
    ustack *st = ustack_create(); CHECK(st);
    a.uif = ustack_if_add(st, a.pair[1], 1280, pipe_address, &a); CHECK(a.uif);
    b.uif = ustack_if_add(st, b.pair[1], 1280, pipe_address, &b); CHECK(b.uif);
    CHECK(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0 && fipsd_runtime_register(rt, fipsd_node_subsystem(b.node)) == 0);
    CHECK(fipsd_runtime_register(rt, &a.service.subsystem) == 0 && fipsd_runtime_register(rt, &b.service.subsystem) == 0);
    CHECK(fipsd_runtime_register(rt, ustack_subsystem(st)) == 0);
    CHECK(fipsd_runtime_start(rt) == 0);
    CHECK(fipsd_tun_status_read(a.tun).state == FIPSD_TUN_UP && fipsd_tun_status_read(b.tun).state == FIPSD_TUN_UP);
    node_identity(&a); node_identity(&b);
    char sa[INET6_ADDRSTRLEN], sb[INET6_ADDRSTRLEN];
    printf("A %s, B %s; shims up on packet pipes (no TUN, uid %d)\n", fmt(a.our, sa), fmt(b.our, sb), (int)getuid());

    /* The mesh link: the shims learn each other's keys from LINK_UP. */
    CHECK(fipsd_node_handlers_connect(a.h, &b.identity, (fips_transport_id){1}, b.addr) == 0);
    await(&a, FIPSD_NOTICE_LINK_UP, &b.identity.node_addr); await(&b, FIPSD_NOTICE_LINK_UP, &a.identity.node_addr);
    await(&a, FIPSD_NOTICE_FILTER_ACCEPTED, &b.identity.node_addr); await(&b, FIPSD_NOTICE_FILTER_ACCEPTED, &a.identity.node_addr);

    /* 1. A -> [B]:7000, PAYLOAD bytes echoed and verified. */
    ustack_listener *lb = ustack_listen(st, b.uif, 7000, WAIT_MS); CHECK(lb);
    double t0 = now_s();
    int fa = ustack_connect(st, a.uif, b.our, 7000, WAIT_MS); CHECK(fa >= 0);
    int fb = ustack_accept(lb, WAIT_MS); CHECK(fb >= 0);
    double t_conn = now_s() - t0;
    timeouts(fa); timeouts(fb);
    pthread_t echo, sender;
    CHECK(pthread_create(&echo, NULL, echo_thread, (void *)(intptr_t)fb) == 0);
    t0 = now_s();
    CHECK(pthread_create(&sender, NULL, send_thread, (void *)(intptr_t)fa) == 0);
    {
        static uint8_t buf[32768]; size_t got = 0;
        for (;;) {
            ssize_t n = read(fa, buf, sizeof buf);
            if (n < 0 && errno == EINTR) continue;
            CHECK(n >= 0);
            if (n == 0) break;
            for (ssize_t i = 0; i < n; ++i)
                if (buf[i] != pattern(got + (size_t)i)) { fprintf(stderr, "mismatch at %zu\n", got + (size_t)i); abort(); }
            got += (size_t)n;
        }
        CHECK(got == PAYLOAD);
    }
    double t_echo = now_s() - t0;
    CHECK(pthread_join(sender, NULL) == 0 && pthread_join(echo, NULL) == 0);
    close(fa); close(fb);
    printf("1. A->[B]:7000 connect %.1f ms; %u bytes echoed and verified in %.2f s (%.1f Mbit/s each way)\n",
           t_conn * 1e3, PAYLOAD, t_echo, (double)PAYLOAD * 8 / t_echo / 1e6);

    /* 2. B -> [A]:7001, request/response and orderly close. */
    ustack_listener *la = ustack_listen(st, a.uif, 7001, WAIT_MS); CHECK(la);
    int cb = ustack_connect(st, b.uif, a.our, 7001, WAIT_MS); CHECK(cb >= 0);
    int ca = ustack_accept(la, WAIT_MS); CHECK(ca >= 0);
    timeouts(cb); timeouts(ca);
    static const char hello[] = "hello from B over fd00::/8", answer[] = "A heard you";
    char got[64] = {0};
    write_all(cb, (const uint8_t *)hello, sizeof hello);
    CHECK(read(ca, got, sizeof got) == (ssize_t)sizeof hello && !strcmp(got, hello));
    write_all(ca, (const uint8_t *)answer, sizeof answer); CHECK(shutdown(ca, SHUT_WR) == 0);
    memset(got, 0, sizeof got);
    CHECK(read(cb, got, sizeof got) == (ssize_t)sizeof answer && !strcmp(got, answer));
    CHECK(read(cb, got, sizeof got) == 0);  /* A's FIN */
    CHECK(shutdown(cb, SHUT_WR) == 0);
    CHECK(read(ca, got, sizeof got) == 0);  /* B's FIN */
    close(ca); close(cb);
    printf("2. B->[A]:7001 request/response and FIN both ways: ok\n");

    /* 3. Nothing listens on [B]:7999: refused by B's stack, across the mesh. */
    errno = 0;
    CHECK(ustack_connect(st, a.uif, b.our, 7999, WAIT_MS) < 0 && errno == ECONNREFUSED);
    printf("3. A->[B]:7999 refused: ok\n");

    fipsd_ipv6_shim_counters ka = fipsd_ipv6_shim_counters_read(a.shim), kb = fipsd_ipv6_shim_counters_read(b.shim);
    ustack_counters us = ustack_counters_read(st);
    printf("shim A: read=%llu forwarded=%llu delivered=%llu written=%llu clamped_out=%llu clamped_in=%llu send_refused=%llu host_drops=%llu\n",
           (unsigned long long)ka.read, (unsigned long long)ka.forwarded, (unsigned long long)ka.delivered, (unsigned long long)ka.written,
           (unsigned long long)ka.clamped_out, (unsigned long long)ka.clamped_in, (unsigned long long)ka.send_refused, (unsigned long long)ka.host_drops);
    printf("shim B: read=%llu forwarded=%llu delivered=%llu written=%llu clamped_out=%llu clamped_in=%llu send_refused=%llu host_drops=%llu\n",
           (unsigned long long)kb.read, (unsigned long long)kb.forwarded, (unsigned long long)kb.delivered, (unsigned long long)kb.written,
           (unsigned long long)kb.clamped_out, (unsigned long long)kb.clamped_in, (unsigned long long)kb.send_refused, (unsigned long long)kb.host_drops);
    printf("ustack: frames_in=%llu frames_out=%llu out_drops=%llu in_errors=%llu connected=%llu accepted=%llu\n",
           (unsigned long long)us.frames_in, (unsigned long long)us.frames_out, (unsigned long long)us.out_drops,
           (unsigned long long)us.in_errors, (unsigned long long)us.connected, (unsigned long long)us.accepted);
    CHECK(us.connected == 2 && us.accepted == 2 && ka.clamped_out >= 1 && kb.clamped_out >= 1);

    CHECK(ustack_quiesce(st, WAIT_MS) == 0);  /* every stream delivered and closed before the node stops */
    fipsd_runtime_shutdown(rt); CHECK(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    drain(&a); drain(&b);
    fipsd_runtime_destroy(rt);
    ustack_destroy(st);
    for (node *x = &a; x; x = x == &a ? &b : NULL) {
        fipsd_ipv6_shim_destroy(x->shim); fipsd_tun_destroy(x->tun); fipsd_node_destroy(x->node); fipsd_node_handlers_destroy(x->h);
        fipsd_loopback_transport_destroy(x->transport); go_swap_free(x->configs); go_channel_unref(x->pass); CHECK(close(x->pair[1]) == 0);
    }
    fipsd_loopback_network_destroy(net);
    puts("userspace TCP over the FIPS IPv6 shim, no TUN: ok");
    return 0;
}
