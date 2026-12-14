/* Spike nostrc-28k61, mixed mode, now on the production pieces: ONE embedded
 * node (no TUN, unprivileged) built by the fipsd assembly from a normal fipsd
 * YAML config (identity, UDP transport, configured peers) with the userspace
 * TCP stack as its host interface (fipsd_assembly_options.userspace_stack,
 * nostrc-n64iq.3). It reaches the peer by npub alone:
 *   --listen P   accept one TCP connection on [our fd00::]:P and echo it
 *                (a TUN-mode peer's kernel connects to us through its TUN);
 *   --connect P  open TCP to [peer fd00::]:P (a kernel socket behind the
 *                peer's TUN), send --bytes of a pattern, verify echo and EOF;
 *                SYN retransmission covers the time the link takes to form.
 * Lines on stdout (EMBEDDED/LISTENING/CONNECTED/VERIFIED/ECHOED/DONE) drive
 * mixed_tun_interop.sh. The in-process cases moved to FipsdUstackTest. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "assembly.h"
#include "node/context.h"
#include "config/config.h"
#include "control/protocol.h"
#include <fips/identity/peer.h>
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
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

static uint8_t pattern(size_t i) { return (uint8_t)(i * 2654435761u >> 13); }
/* Writes are bounded by SO_SNDTIMEO; reads wait in poll() first, as on macOS
 * a read blocked under SO_RCVTIMEO can miss the peer's end of stream (ustack.h). */
static void timeouts(int fd)
{
    struct timeval tv = {.tv_sec = WAIT_MS / 1000u};
    CHECK(setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) == 0);
}
static ssize_t read_bounded(int fd, void *b, size_t n)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};
    int r;
    while ((r = poll(&p, 1, (int)WAIT_MS)) < 0 && errno == EINTR) {}
    if (r == 0) errno = EAGAIN;
    return r > 0 ? read(fd, b, n) : -1;
}
static void write_all(int fd, const uint8_t *b, size_t n)
{
    while (n) { ssize_t w = write(fd, b, n); if (w < 0 && errno == EINTR) continue; CHECK(w > 0); b += w; n -= (size_t)w; }
}
static double now_s(void);
typedef struct echo_job { fipsd_ustack_listener *l; size_t total; double eof_at; } echo_job;
static void *echo_thread(void *arg)
{
    echo_job *j = arg;
    int fd = fipsd_ustack_accept(j->l, NULL, 0); CHECK(fd >= 0);
    timeouts(fd);
    uint8_t buf[32768];
    for (;;) {
        ssize_t n = read_bounded(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        CHECK(n >= 0);
        if (n == 0) break;
        write_all(fd, buf, (size_t)n); j->total += (size_t)n;
    }
    j->eof_at = now_s();   /* what is still queued goes after the release (the close tail, nostrc-gvvki) */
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
/* --stats FILE: the node's own control answers, one JSON line per query, for
 * the mixed script's drop accounting (nostrc-9q3af). */
static void write_stats(const char *path, fipsd_control_provider provider)
{
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "--stats %s: errno %d\n", path, errno); return; }
    static const char *const queries[] = {"show_transports", "show_metrics", "show_links", "show_sessions"};
    for (size_t i = 0; i < sizeof queries / sizeof *queries; ++i) {
        json_t *request = json_pack("{s:s}", "command", queries[i]);
        json_t *response = request ? fipsd_control_dispatch(&provider, request) : NULL;
        char *text = response ? json_dumps(response, JSON_COMPACT | JSON_SORT_KEYS) : NULL;
        fprintf(f, "%s %s\n", queries[i], text ? text : "null");
        free(text); json_decref(response); json_decref(request);
    }
    fclose(f);
}
static double now_s(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9; }

int main(int argc, char **argv)
{
    const char *config_path = NULL, *peer_npub = NULL, *stats_path = NULL;
    unsigned listen_port = 0, connect_port = 0;
    size_t bytes = 1u << 20;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "-c")) config_path = argv[i + 1];
        else if (!strcmp(argv[i], "--peer")) peer_npub = argv[i + 1];
        else if (!strcmp(argv[i], "--listen")) listen_port = (unsigned)strtoul(argv[i + 1], NULL, 10);
        else if (!strcmp(argv[i], "--connect")) connect_port = (unsigned)strtoul(argv[i + 1], NULL, 10);
        else if (!strcmp(argv[i], "--bytes")) bytes = (size_t)strtoull(argv[i + 1], NULL, 10);
        else if (!strcmp(argv[i], "--stats")) stats_path = argv[i + 1];
    }
    if (!config_path || !peer_npub) {
        fprintf(stderr, "usage: %s -c CONFIG.yaml --peer NPUB [--listen PORT] [--connect PORT] [--bytes N] [--stats FILE]\n", argv[0]);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);   /* this program's own writes; the stack raises none */
    setvbuf(stdout, NULL, _IOLBF, 0);
    fipsd_config *config = fipsd_config_load(config_path, NULL); CHECK(config);
    GoSwap *configs = go_swap_create(config, fipsd_config_free); CHECK(configs);
    fipsd_assembly *a = fipsd_assembly_create_with(config, configs, &(fipsd_assembly_options){.userspace_stack = true});
    CHECK(a);
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg); rcfg.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); CHECK(rt);
    CHECK(fipsd_assembly_register(a, rt, NULL, 0) == 0 && fipsd_runtime_start(rt) == 0);
    fipsd_assembly_started(a);   /* dials the configured peers */
    fipsd_ustack *st = fipsd_assembly_ustack(a);

    /* The peer by npub: its fd00:: address, and the key primed into the shim
     * the way a .fips name resolution does. */
    fips_peer_identity peer;
    CHECK(fips_peer_identity_from_npub(fipsd_node_secp(fipsd_node_get_context(fipsd_assembly_node(a))), peer_npub,
                                       strlen(peer_npub), &peer) == FIPS_IDENTITY_OK);
    (void)fipsd_ipv6_shim_learn(fipsd_assembly_shim(a), &peer.node_addr);
    fips_ipv6_address ours, theirs = fipsd_ipv6_peer_address(&peer.node_addr);
    CHECK(fipsd_ipv6_pipe_address(fipsd_assembly_pipe(a), &ours));
    char so[INET6_ADDRSTRLEN], sp[INET6_ADDRSTRLEN];
    inet_ntop(AF_INET6, ours.bytes, so, sizeof so); inet_ntop(AF_INET6, theirs.bytes, sp, sizeof sp);
    printf("EMBEDDED %s PEER %s uid=%d\n", so, sp, (int)getuid());

    pthread_t echo; echo_job ej = {0};
    if (listen_port) {
        ej.l = fipsd_ustack_listen(st, NULL, (uint16_t)listen_port); CHECK(ej.l);
        CHECK(pthread_create(&echo, NULL, echo_thread, &ej) == 0);
        printf("LISTENING %s %u\n", so, listen_port);
    }
    if (connect_port) {
        double t0 = now_s();
        int fd = fipsd_ustack_connect(st, NULL, &theirs, (uint16_t)connect_port, 0); CHECK(fd >= 0);
        printf("CONNECTED [%s]:%u in %.1f ms\n", sp, connect_port, (now_s() - t0) * 1e3);
        timeouts(fd);
        pthread_t sender; send_job sj = {fd, bytes};
        t0 = now_s();
        CHECK(pthread_create(&sender, NULL, send_thread, &sj) == 0);
        static uint8_t buf[32768]; size_t got = 0;
        for (;;) {
            ssize_t n = read_bounded(fd, buf, sizeof buf);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) fprintf(stderr, "read stalled after %zu of %zu bytes\n", got, bytes);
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
        printf("ECHO_EOF %.6f\n", ej.eof_at);   /* CLOCK_MONOTONIC, as the script's kernel client reads it */
    }
    if (stats_path) write_stats(stats_path, fipsd_assembly_provider(a));
    CHECK(fipsd_ustack_quiesce(st, WAIT_MS) == 0);  /* every stream delivered and closed before the node stops */
    /* After the quiesce: what a connection released at close still sent (its tail's RTOs) is counted too. */
    fipsd_ustack_counters us = fipsd_ustack_counters_read(st);
    fipsd_ipv6_shim_counters k = fipsd_ipv6_shim_counters_read(fipsd_assembly_shim(a));
    printf("ustack frames_in=%llu frames_out=%llu out_full=%llu retransmits=%llu partial_acks=%llu oow_acks=%llu "
           "dsacks=%llu reorder_undos=%llu partial_held=%llu rtos=%llu tlps=%llu lost_retransmits=%llu; "
           "shim forwarded=%llu delivered=%llu send_refused=%llu clamped_out=%llu clamped_in=%llu\n",
           (unsigned long long)us.frames_in, (unsigned long long)us.frames_out, (unsigned long long)us.out_full,
           (unsigned long long)us.retransmits, (unsigned long long)us.partial_acks, (unsigned long long)us.oow_acks,
           (unsigned long long)us.dsacks, (unsigned long long)us.reorder_undos, (unsigned long long)us.partial_held,
           (unsigned long long)us.rtos, (unsigned long long)us.tlps, (unsigned long long)us.lost_retransmits,
           (unsigned long long)k.forwarded, (unsigned long long)k.delivered,
           (unsigned long long)k.send_refused, (unsigned long long)k.clamped_out, (unsigned long long)k.clamped_in);
    fipsd_runtime_shutdown(rt); CHECK(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    fipsd_runtime_destroy(rt);
    fipsd_assembly_destroy(a);
    go_swap_free(configs);
    puts("DONE");
    return 0;
}
