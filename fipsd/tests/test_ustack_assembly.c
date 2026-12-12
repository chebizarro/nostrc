/* The userspace TCP stack as the assembly's host interface (nostrc-n64iq.3):
 * fipsd_assembly_create_with(.userspace_stack) builds a node from YAML with a
 * packet pipe, the IPv6 shim on it and the ustack instead of a TUN, and
 * registers them in that order. No device, no root. The node talks to itself:
 * a connection to its own fd00:: address leaves lwIP through the pipe, the
 * shim hairpins it back, and the stack accepts it, so the stream crosses the
 * same path a mesh stream does up to the node. Plain fipsd keeps the TUN:
 * fipsd_assembly_create() builds no pipe and no stack. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "assembly.h"
#include "ipv6/shim.h"
#include "config/config.h"
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define WAIT_MS 60000u
#define BYTES (1u << 20)
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: check failed: %s (errno %d)\n", __FILE__, __LINE__, #x, errno); abort(); } } while (0)

static const char yaml[] =
    "node: {identity: {nsec: '3333333333333333333333333333333333333333333333333333333333333333', persistent: true},"
    " control: {enabled: false}}\n"
    "transports: {udp: {bind_addr: '127.0.0.1:0'}}\n"
    "tun: {enabled: true}\n";   /* ignored with the userspace stack */

static void bound(gof_socket_t fd)
{
    struct timeval tv = {.tv_sec = WAIT_MS / 1000u};
    CHECK(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0);
    CHECK(setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) == 0);
}
static uint8_t pattern(size_t i) { return (uint8_t)((uint32_t)i * 2654435761u >> 13); }
static void *send_all(void *arg)
{
    gof_socket_t fd = *(gof_socket_t *)arg;
    uint8_t buf[16384];
    for (size_t off = 0; off < BYTES; off += sizeof buf) {
        for (size_t i = 0; i < sizeof buf; ++i) buf[i] = pattern(off + i);
        for (size_t done = 0; done < sizeof buf;) {
            ssize_t w = write(fd, buf + done, sizeof buf - done);
            CHECK(w > 0 || errno == EINTR);
            if (w > 0) done += (size_t)w;
        }
    }
    CHECK(shutdown(fd, SHUT_WR) == 0);
    return NULL;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);   /* until nostrc-n64iq.4 */
    fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), NULL); CHECK(config);
    GoSwap *snapshots = go_swap_create(config, fipsd_config_free); CHECK(snapshots);

    /* fipsd's default: no pipe, no stack (the TUN is built at register). */
    fipsd_assembly *plain = fipsd_assembly_create(config, snapshots); CHECK(plain);
    CHECK(!fipsd_assembly_pipe(plain) && !fipsd_assembly_ustack(plain));
    fipsd_assembly_destroy(plain);

    fipsd_assembly *a = fipsd_assembly_create_with(config, snapshots, &(fipsd_assembly_options){.userspace_stack = true});
    CHECK(a && !fipsd_assembly_tun(a) && fipsd_assembly_pipe(a) && fipsd_assembly_ustack(a));
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg);
    rcfg.workers = 2; rcfg.handle_signals = false; rcfg.grace_ms = 20000;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); CHECK(rt);
    CHECK(fipsd_assembly_register(a, rt, NULL, 0) == 0);
    CHECK(fipsd_runtime_start(rt) == 0);
    fipsd_assembly_started(a);
    fipsd_ustack *st = fipsd_assembly_ustack(a);
    fips_ipv6_address self;
    CHECK(fipsd_ipv6_pipe_address(fipsd_assembly_pipe(a), &self) && self.bytes[0] == 0xfd);

    fipsd_ustack_listener *l = fipsd_ustack_listen(st, NULL, 443); CHECK(l);
    gof_socket_t c = fipsd_ustack_connect(st, NULL, &self, 443, WAIT_MS); CHECK(c != GOF_INVALID_SOCKET);
    fips_ipv6_address peer;
    gof_socket_t s = fipsd_ustack_accept(l, &peer, WAIT_MS); CHECK(s != GOF_INVALID_SOCKET);
    CHECK(!memcmp(peer.bytes, self.bytes, 16));
    bound(c); bound(s);
    pthread_t t;
    CHECK(pthread_create(&t, NULL, send_all, &c) == 0);
    uint8_t buf[32768]; size_t got = 0; ssize_t n;
    while ((n = read(s, buf, sizeof buf)) > 0) {
        for (ssize_t i = 0; i < n; ++i) CHECK(buf[i] == pattern(got + (size_t)i));
        got += (size_t)n;
    }
    CHECK(n == 0 && got == BYTES);
    CHECK(pthread_join(t, NULL) == 0);
    static const char reply[] = "done";
    CHECK(write(s, reply, sizeof reply) == (ssize_t)sizeof reply && shutdown(s, SHUT_WR) == 0);
    char r[8] = {0};
    CHECK(read(c, r, sizeof r) == (ssize_t)sizeof reply && !strcmp(r, reply) && read(c, r, sizeof r) == 0);
    CHECK(close(c) == 0 && close(s) == 0);
    fipsd_ustack_listener_close(l);
    CHECK(fipsd_ustack_quiesce(st, WAIT_MS) == 0);

    fipsd_ipv6_pipe_counters pk = fipsd_ipv6_pipe_counters_read(fipsd_assembly_pipe(a));
    fipsd_ustack_counters k = fipsd_ustack_counters_read(st);
    printf("hairpinned %u bytes through the shim: pipe sent=%llu received=%llu; ustack connected=%llu accepted=%llu\n",
           BYTES, (unsigned long long)pk.sent, (unsigned long long)pk.received,
           (unsigned long long)k.connected, (unsigned long long)k.accepted);
    CHECK(k.connected == 1 && k.accepted == 1 && pk.sent > 0 && pk.received > 0);

    fipsd_runtime_shutdown(rt); CHECK(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    fipsd_runtime_destroy(rt);
    fipsd_assembly_destroy(a);
    go_swap_free(snapshots);
    puts("assembly with the userspace stack: ok");
    return 0;
}
