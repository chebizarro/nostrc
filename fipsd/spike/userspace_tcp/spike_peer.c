/* Spike nostrc-28k61, mixed mode: ONE embedded node (no TUN, unprivileged)
 * assembled like fipsd's main from a normal fipsd YAML config (identity, UDP
 * transport, configured peers), with the IPv6 shim on a packet pipe and lwIP
 * (ustack) as its host stack. It reaches the peer by npub alone:
 *   --listen P   accept one TCP connection on [our fd00::]:P and echo it
 *                (a TUN-mode peer's kernel connects to us through its TUN);
 *   --connect P  open TCP to [peer fd00::]:P (a kernel socket behind the
 *                peer's TUN), send --bytes of a pattern, verify echo and EOF.
 * Lines on stdout (EMBEDDED/LISTENING/CONNECTED/VERIFIED/ECHOED/DONE) drive
 * mixed_tun_interop.sh. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack.h"
#include "ipv6/shim.h"
#include "tun/internal.h"
#include "tun/lifecycle.h"
#include "tun/status.h"
#include "node/context.h"
#include "node/netmon.h"
#include "node/handlers/handlers.h"
#include "transport/udp/udp.h"
#include "config/config.h"
#include "select.h"
#include <fips/proto/framing.h>
#include <fips/identity/peer.h>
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

#define WAIT_MS 15000u
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: check failed: %s (errno %d)\n", __FILE__, __LINE__, #x, errno); abort(); } } while (0)

static int pair[2];
static fipsd_tun *tun;
static int pipe_open(fipsd_tun *t) { CHECK(fipsd_network_fd_prepare(pair[0]) == 0); memcpy(t->name, "pipe0", 6); return pair[0]; }
static int nothing(fipsd_tun *t, bool up) { (void)t; (void)up; return 0; }
static int mtu_ok(fipsd_tun *t) { (void)t; return 0; }
static int route(fipsd_tun *t, bool up) { t->routed = up; return 0; }
static int close_fd(void *arg, int fd) { (void)arg; CHECK(fd == pair[0]); return close(fd); }
static unsigned index_of(void *arg, const char *name) { (void)arg; (void)name; return 3; }
static const fipsd_tun_platform pipe_platform = {.os = FIPSD_TUN_LINUX, .family_header = 0, .open = pipe_open,
    .address = nothing, .mtu = mtu_ok, .up = nothing, .route = route, .destroy = fipsd_tun_no_destroy};
static int pipe_address(void *ctx, uint8_t out[16])
{
    (void)ctx;
    if (fipsd_tun_status_read(tun).state != FIPSD_TUN_UP) { errno = ENODEV; return -1; }
    memcpy(out, fipsd_tun_address(tun).bytes, 16);
    return 0;
}
static uint8_t pattern(size_t i) { return (uint8_t)(i * 2654435761u >> 13); }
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
typedef struct echo_job { ustack_listener *l; size_t total; } echo_job;
static void *echo_thread(void *arg)
{
    echo_job *j = arg;
    int fd = ustack_accept(j->l, WAIT_MS); CHECK(fd >= 0);
    timeouts(fd);
    uint8_t buf[32768];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        CHECK(n >= 0);
        if (n == 0) break;
        write_all(fd, buf, (size_t)n); j->total += (size_t)n;
    }
    CHECK(shutdown(fd, SHUT_WR) == 0);
    close(fd);
    return NULL;
}
typedef struct send_job { int fd; size_t bytes; } send_job;
static void *send_thread(void *arg)
{
    send_job *j = arg; static uint8_t buf[65536];
    for (size_t off = 0; off < j->bytes;) {
        size_t n = j->bytes - off < sizeof buf ? j->bytes - off : sizeof buf;
        for (size_t i = 0; i < n; ++i) buf[i] = pattern(off + i);
        write_all(j->fd, buf, n); off += n;
    }
    CHECK(shutdown(j->fd, SHUT_WR) == 0);
    return NULL;
}
static double now_s(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9; }

int main(int argc, char **argv)
{
    const char *config_path = NULL, *peer_npub = NULL;
    unsigned listen_port = 0, connect_port = 0;
    size_t bytes = 1u << 20;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "-c")) config_path = argv[i + 1];
        else if (!strcmp(argv[i], "--peer")) peer_npub = argv[i + 1];
        else if (!strcmp(argv[i], "--listen")) listen_port = (unsigned)strtoul(argv[i + 1], NULL, 10);
        else if (!strcmp(argv[i], "--connect")) connect_port = (unsigned)strtoul(argv[i + 1], NULL, 10);
        else if (!strcmp(argv[i], "--bytes")) bytes = (size_t)strtoull(argv[i + 1], NULL, 10);
    }
    if (!config_path || !peer_npub) {
        fprintf(stderr, "usage: %s -c CONFIG.yaml --peer NPUB [--listen PORT] [--connect PORT] [--bytes N]\n", argv[0]);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    fipsd_config *config = fipsd_config_load(config_path, NULL); CHECK(config);
    GoSwap *configs = go_swap_create(config, fipsd_config_free); CHECK(configs);
    fipsd_node_handlers_config hcfg; fipsd_node_handlers_config_default(&hcfg);
    fipsd_node_handlers *h = fipsd_node_handlers_create(&hcfg); CHECK(h);
    fipsd_node_options options = {0};
    fipsd_node_handlers_install(h, &options);
    fipsd_node *node = fipsd_node_create(configs, &options); CHECK(node);
    fipsd_transport *udp[FIPSD_TRANSPORT_MAX] = {0}; size_t udp_count = 0;
    CHECK(fipsd_udp_register_config(fipsd_node_transports(node), config, udp, &udp_count) == 0 && udp_count > 0);
    fipsd_subsystem *node_subsystem = fipsd_node_subsystem(node); CHECK(node_subsystem);
    /* The TUN layer without a device: the packet pipe through the ops seam. */
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
    for (int i = 0; i < 2; ++i) {
        int size = 262144;
        (void)setsockopt(pair[i], SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
        (void)setsockopt(pair[i], SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
    }
    fipsd_tun_ops ops = *fipsd_tun_system_ops(); ops.close = close_fd; ops.ifindex = index_of;
    fipsd_tun_config tcfg = {.name = "fips0", .transport_mtu = fipsd_tun_transport_mtu(config)};
    tun = fipsd_tun_create(&tcfg, &ops, &pipe_platform); CHECK(tun);
    fipsd_tun_service service; fipsd_tun_service_init(&service, tun, node);
    GoChannel *pass = go_channel_create(256); CHECK(pass);
    uint32_t budget = tcfg.transport_mtu > UINT16_MAX ? UINT16_MAX : tcfg.transport_mtu;
    fipsd_ipv6_shim_config scfg = {.tun = tun, .handlers = h, .passthrough = pass,
        .payload_limit = fips_framing_payload_limit((uint16_t)budget),
        .host_queue = (size_t)fipsd_config_uint(fipsd_config_get(config, "node.buffers.host_channel"))};
    fipsd_ipv6_shim *shim = fipsd_ipv6_shim_create(&scfg); CHECK(shim);
    fipsd_tun_service_set_shim(&service, shim);
    ustack *st = ustack_create(); CHECK(st);
    ustack_if *uif = ustack_if_add(st, pair[1], fipsd_tun_effective_mtu(tun), pipe_address, NULL); CHECK(uif);

    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg); rcfg.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); CHECK(rt);
    CHECK(fipsd_runtime_register(rt, node_subsystem) == 0 && fipsd_runtime_register(rt, &service.subsystem) == 0 &&
          fipsd_runtime_register(rt, ustack_subsystem(st)) == 0 && fipsd_runtime_start(rt) == 0);
    CHECK(fipsd_tun_status_read(tun).state == FIPSD_TUN_UP);
    CHECK(fipsd_node_handlers_dial_configured(h) == 0);

    /* The peer by npub: its fd00:: address, and the key primed into the shim
     * the way a .fips name resolution does. */
    fips_peer_identity peer;
    CHECK(fips_peer_identity_from_npub(fipsd_node_secp(fipsd_node_get_context(node)), peer_npub, strlen(peer_npub), &peer) == FIPS_IDENTITY_OK);
    (void)fipsd_ipv6_shim_learn(shim, &peer.node_addr);
    uint8_t ours[16], theirs[16];
    ustack_if_address(uif, ours);
    memcpy(theirs, fipsd_ipv6_peer_address(&peer.node_addr).bytes, 16);
    char so[INET6_ADDRSTRLEN], sp[INET6_ADDRSTRLEN];
    inet_ntop(AF_INET6, ours, so, sizeof so); inet_ntop(AF_INET6, theirs, sp, sizeof sp);
    for (;;) {
        void *v = NULL; GoSelectCase cases[] = {{GO_SELECT_RECEIVE, pass, NULL, &v}};
        GoSelectResult r = go_select_timeout(cases, 1, WAIT_MS);
        CHECK(r.selected_case == 0 && v);
        fipsd_node_notice *n = v;
        bool up = n->kind == FIPSD_NOTICE_LINK_UP && !memcmp(n->peer.bytes, peer.node_addr.bytes, 16);
        fipsd_node_notice_free(n);
        if (up) break;
    }
    printf("EMBEDDED %s PEER %s uid=%d\n", so, sp, (int)getuid());

    pthread_t echo; echo_job ej = {0};
    if (listen_port) {
        ej.l = ustack_listen(st, uif, (uint16_t)listen_port, WAIT_MS); CHECK(ej.l);
        CHECK(pthread_create(&echo, NULL, echo_thread, &ej) == 0);
        printf("LISTENING %s %u\n", so, listen_port);
    }
    if (connect_port) {
        double t0 = now_s();
        int fd = ustack_connect(st, uif, theirs, (uint16_t)connect_port, WAIT_MS); CHECK(fd >= 0);
        printf("CONNECTED [%s]:%u in %.1f ms\n", sp, connect_port, (now_s() - t0) * 1e3);
        timeouts(fd);
        pthread_t sender; send_job sj = {fd, bytes};
        t0 = now_s();
        CHECK(pthread_create(&sender, NULL, send_thread, &sj) == 0);
        static uint8_t buf[32768]; size_t got = 0;
        for (;;) {
            ssize_t n = read(fd, buf, sizeof buf);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) { fprintf(stderr, "read stalled after %zu of %zu bytes\n", got, bytes); ustack_debug_dump(st); }
            CHECK(n >= 0);
            if (n == 0) break;
            for (ssize_t i = 0; i < n; ++i) CHECK(buf[i] == pattern(got + (size_t)i));
            got += (size_t)n;
        }
        CHECK(got == bytes && pthread_join(sender, NULL) == 0);
        double t = now_s() - t0;
        printf("VERIFIED %zu bytes echoed by the TUN peer's kernel in %.2f s (%.1f Mbit/s each way)\n", got, t, (double)got * 8 / t / 1e6);
        close(fd);
    }
    if (listen_port) {
        CHECK(pthread_join(echo, NULL) == 0);
        printf("ECHOED %zu bytes for a kernel TCP client over the TUN peer\n", ej.total);
    }
    ustack_counters us = ustack_counters_read(st);
    fipsd_ipv6_shim_counters k = fipsd_ipv6_shim_counters_read(shim);
    printf("ustack frames_in=%llu frames_out=%llu out_drops=%llu; shim forwarded=%llu delivered=%llu clamped_out=%llu clamped_in=%llu\n",
           (unsigned long long)us.frames_in, (unsigned long long)us.frames_out, (unsigned long long)us.out_drops,
           (unsigned long long)k.forwarded, (unsigned long long)k.delivered, (unsigned long long)k.clamped_out, (unsigned long long)k.clamped_in);
    CHECK(ustack_quiesce(st, WAIT_MS) == 0);  /* every stream delivered and closed before the node stops */
    fipsd_runtime_shutdown(rt); CHECK(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    void *v; while (go_channel_try_receive(pass, &v) == 0) fipsd_node_notice_free(v);
    fipsd_runtime_destroy(rt);
    ustack_destroy(st);
    fipsd_ipv6_shim_destroy(shim); fipsd_tun_destroy(tun);
    fipsd_node_destroy(node); fipsd_node_handlers_destroy(h);
    for (size_t i = 0; i < udp_count; ++i) fipsd_udp_destroy(udp[i]);
    go_swap_free(configs); go_channel_unref(pass); close(pair[1]);
    puts("DONE");
    return 0;
}
