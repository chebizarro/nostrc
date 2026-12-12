/* The userspace TCP stack (nostrc-n64iq.3, ustack/ustack.h): two in-process
 * nodes over the loopback transport, each with its IPv6 shim on a packet pipe
 * and one ustack serving both pipes, so every segment crosses the real shims,
 * sessions and the mesh link. The applications are plain threads with
 * blocking descriptors. Covers:
 *   1. echo of PAYLOAD bytes both ways at once (A -> [B]:7000, B -> [A]:7001);
 *   2. STREAMS concurrent echoed streams A -> [B]:7002;
 *   3. a peer that closes mid-stream: B reads a little and closes while A
 *      keeps writing; B's stack resets, A's writes fail with EPIPE and its
 *      reads end;
 *   4. half-close: A sends and shuts down its side; B reads to the end, then
 *      answers on the still-open direction and closes;
 *   5. RSTs and refusals: a closed port (ECONNREFUSED), a closed listener, a
 *      port in use, a local address no pipe holds;
 *   6. quiesce once every stream is closed.
 * No SIGPIPE is raised along the way (nostrc-n64iq.4), on any platform. With
 * the argument "tcp" the descriptors are the loopback TCP pairs every
 * platform falls back to instead of the local stream pairs (AF_UNIX;
 * on Windows a named AF_UNIX pair).
 * Every wait is a channel receive, a parked fiber or a blocking socket call
 * bounded by SO_RCVTIMEO/SO_SNDTIMEO; no sleeps, no polling. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ustack/ustack.h"
#include "ustack/internal.h"   /* ustack_stream_force_loopback */
#include "ustack_app.h"
#include "ipv6/shim.h"
#include "ipv6/pipe.h"
#include "node/context.h"
#include "node/handlers/handlers.h"
#include "node/netmon.h"
#include "transport/loopback.h"
#include "config/config.h"
#include "select.h"
#include <fips/proto/framing.h>
#include <fips/identity/address.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WAIT_MS 60000u
#define PAYLOAD (4u * 1024u * 1024u)
#define STREAMS 16u
#define STREAM_BYTES (256u * 1024u)
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: check failed: %s (errno %d, socket errno %d)\n", __FILE__, __LINE__, #x, errno, app_errno()); abort(); } } while (0)

typedef struct tn {
    const char *name;
    fipsd_config *config; GoSwap *configs;
    fipsd_node_handlers *h; fipsd_node *node; fipsd_transport *transport;
    fipsd_netmon_source netmon; fips_peer_identity identity; const fips_transport_addr *addr;
    fipsd_ipv6_pipe *pipe; fipsd_ipv6_shim *shim; GoChannel *pass;
    fips_ipv6_address our;
} tn;
static const char *yaml_a = "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true}, control: {enabled: false}}";
static const char *yaml_b = "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222', persistent: true}, control: {enabled: false}}";
static fipsd_network_snapshot *network(void *arg) { (void)arg; fipsd_network_snapshot *s = calloc(1, sizeof *s); CHECK(s); return s; }

static void init(tn *n, fipsd_loopback_network *net, const char *name, const char *address, const char *yaml,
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
    n->addr = fipsd_loopback_transport_address(n->transport);
    CHECK(fipsd_transport_register(fipsd_node_transports(n->node), n->transport) == 0);
    n->pipe = fipsd_ipv6_pipe_create(&(fipsd_ipv6_pipe_config){.depth = 1024}); CHECK(n->pipe);
    n->pass = go_channel_create(256); CHECK(n->pass);
    fipsd_ipv6_shim_config scfg = {.pipe = n->pipe, .node = n->node, .handlers = n->h, .passthrough = n->pass,
        .payload_limit = fips_framing_payload_limit(1357), .host_queue = 1024, .path_capacity = 8, .key_capacity = 8};
    n->shim = fipsd_ipv6_shim_create(&scfg); CHECK(n->shim);
}
static void identity(tn *n)
{
    const fipsd_node_context *c = fipsd_node_get_context(n->node);
    fips_xonly_pubkey key = fips_identity_pubkey(fipsd_node_identity(c));
    CHECK(fips_peer_identity_from_pubkey(fipsd_node_secp(c), &key, &n->identity) == FIPS_IDENTITY_OK);
    CHECK(fipsd_ipv6_pipe_address(n->pipe, &n->our));
    CHECK(!memcmp(n->our.bytes, fips_identity_address(fipsd_node_identity(c)).bytes, 16));
}
static void await(tn *n, fipsd_notice_kind kind, const fips_node_addr *peer)
{
    for (;;) {
        void *value = NULL;
        GoSelectCase cases[] = {{GO_SELECT_RECEIVE, n->pass, NULL, &value}};
        GoSelectResult r = go_select_timeout(cases, 1, WAIT_MS);
        if (r.selected_case != 0 || !value) { fprintf(stderr, "%s: no notice of kind %d\n", n->name, kind); abort(); }
        fipsd_node_notice *e = value;
        bool match = e->kind == kind && (!peer || !memcmp(peer->bytes, e->peer.bytes, 16));
        fipsd_node_notice_free(e);
        if (match) return;
    }
}
static void drain_notices(tn *n) { void *v; while (go_channel_try_receive(n->pass, &v) == 0) fipsd_node_notice_free(v); }

/* ---- the applications ---- */
static void bound(gof_socket_t fd) { CHECK(app_bound(fd, WAIT_MS) == 0); }
static int write_all(gof_socket_t fd, const uint8_t *b, size_t n)
{
    while (n) {
        ssize_t w = app_send(fd, b, n);
        if (w < 0 && app_errno() == EINTR) continue;
        if (w <= 0) return w < 0 ? app_errno() : EIO;
        b += w; n -= (size_t)w;
    }
    return 0;
}
static uint8_t pattern(uint32_t seed, size_t i) { return (uint8_t)((uint32_t)(i + seed) * 2654435761u >> 13); }
typedef struct job { gof_socket_t fd; size_t bytes; uint32_t seed; int error; } job;
static void *writer(void *arg)   /* bytes of the pattern, then half-close */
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
static void *echoer(void *arg)   /* echo until end of stream, then half-close */
{
    job *j = arg;
    uint8_t buf[32768];
    size_t total = 0;
    for (;;) {
        ssize_t n = app_recv(j->fd, buf, sizeof buf);
        if (n < 0 && app_errno() == EINTR) continue;
        CHECK(n >= 0);
        if (n == 0) break;
        CHECK(write_all(j->fd, buf, (size_t)n) == 0);
        total += (size_t)n;
    }
    CHECK(total == j->bytes);
    CHECK(shutdown(j->fd, SHUT_WR) == 0);
    return NULL;
}
static void read_verify(gof_socket_t fd, size_t bytes, uint32_t seed)
{
    uint8_t buf[32768];
    size_t got = 0;
    for (;;) {
        ssize_t n = app_recv(fd, buf, sizeof buf);
        if (n < 0 && app_errno() == EINTR) continue;
        CHECK(n >= 0);
        if (n == 0) break;
        for (ssize_t i = 0; i < n; ++i)
            if (buf[i] != pattern(seed, got + (size_t)i)) { fprintf(stderr, "mismatch at %zu\n", got + (size_t)i); abort(); }
        got += (size_t)n;
    }
    CHECK(got == bytes);
}
/* One echoed stream from `from` to [to]:port on `l`. */
typedef struct session {
    fipsd_ustack *st; fipsd_ustack_listener *l; const fips_ipv6_address *from, *to;
    uint16_t port; size_t bytes; uint32_t seed;
} session;
static void *session_run(void *arg)
{
    session *s = arg;
    gof_socket_t c = fipsd_ustack_connect(s->st, s->from, s->to, s->port, WAIT_MS);
    CHECK(c != GOF_INVALID_SOCKET);
    fips_ipv6_address peer;
    gof_socket_t a = fipsd_ustack_accept(s->l, &peer, WAIT_MS);   /* concurrent sessions may swap servers: the echo does not mind */
    CHECK(a != GOF_INVALID_SOCKET);
    CHECK(!memcmp(peer.bytes, s->from->bytes, 16));
    bound(c); bound(a);
    job je = {a, s->bytes, s->seed, 0}, jw = {c, s->bytes, s->seed, 0};
    pthread_t e, w;
    CHECK(pthread_create(&e, NULL, echoer, &je) == 0);
    CHECK(pthread_create(&w, NULL, writer, &jw) == 0);
    read_verify(c, s->bytes, s->seed);
    CHECK(pthread_join(w, NULL) == 0 && pthread_join(e, NULL) == 0);
    CHECK(app_close(c) == 0 && app_close(a) == 0);
    return NULL;
}
static void *write_until_error(void *arg)
{
    job *j = arg;
    uint8_t buf[16384];
    for (size_t off = 0;; off += sizeof buf) {
        for (size_t i = 0; i < sizeof buf; ++i) buf[i] = pattern(j->seed, off + i);
        if ((j->error = write_all(j->fd, buf, sizeof buf)) != 0) return NULL;
    }
}

int main(int argc, char **argv)
{
    app_watch_sigpipe();
    if (argc > 1 && !strcmp(argv[1], "tcp")) ustack_stream_force_loopback(true);
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg);
    rcfg.workers = 2; rcfg.handle_signals = false; rcfg.grace_ms = 20000;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); CHECK(rt);
    fipsd_loopback_network *net = fipsd_loopback_network_create(); CHECK(net);
    fipsd_node_handlers_config hcfg; fipsd_node_handlers_config_default(&hcfg);
    hcfg.peer_capacity = 4; hcfg.tree_peer_capacity = 4; hcfg.session_capacity = 4; hcfg.cache_entries = 64; hcfg.notice_capacity = 256;
    hcfg.tick_ms = 200; hcfg.tree_announce_min_interval_ms = 100; hcfg.bloom_debounce_ms = 100; hcfg.link_dead_timeout_ms = 30000;
    tn a, b;
    init(&a, net, "A", "loop:a", yaml_a, &hcfg); init(&b, net, "B", "loop:b", yaml_b, &hcfg);
    fipsd_ustack *st = fipsd_ustack_create(); CHECK(st);
    errno = 0; CHECK(!fipsd_ustack_create() && errno == EBUSY);   /* one per process */
    CHECK(fipsd_ustack_attach(st, a.pipe) == 0 && fipsd_ustack_attach(st, b.pipe) == 0);
    /* Before start: nothing runs the stack. */
    fips_ipv6_address nowhere = {{0xfd}};
    errno = 0; CHECK(fipsd_ustack_connect(st, NULL, &nowhere, 1, WAIT_MS) == GOF_INVALID_SOCKET && errno == ENETDOWN);
    CHECK(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0 && fipsd_runtime_register(rt, fipsd_node_subsystem(b.node)) == 0);
    CHECK(fipsd_runtime_register(rt, fipsd_ipv6_shim_subsystem(a.shim)) == 0 && fipsd_runtime_register(rt, fipsd_ipv6_shim_subsystem(b.shim)) == 0);
    CHECK(fipsd_runtime_register(rt, fipsd_ustack_subsystem(st)) == 0);
    CHECK(fipsd_runtime_start(rt) == 0);
    errno = 0; CHECK(fipsd_ustack_attach(st, a.pipe) == -1 && errno == EALREADY);
    identity(&a); identity(&b);
    CHECK(fipsd_node_handlers_connect(a.h, &b.identity, (fips_transport_id){1}, b.addr) == 0);
    await(&a, FIPSD_NOTICE_LINK_UP, &b.identity.node_addr); await(&b, FIPSD_NOTICE_LINK_UP, &a.identity.node_addr);
    await(&a, FIPSD_NOTICE_FILTER_ACCEPTED, &b.identity.node_addr); await(&b, FIPSD_NOTICE_FILTER_ACCEPTED, &a.identity.node_addr);

    /* 1. Both directions at once, PAYLOAD bytes each, echoed and verified. */
    fipsd_ustack_listener *lb = fipsd_ustack_listen(st, &b.our, 7000); CHECK(lb && fipsd_ustack_listener_port(lb) == 7000);
    fipsd_ustack_listener *la = fipsd_ustack_listen(st, &a.our, 7001); CHECK(la);
    errno = 0; CHECK(!fipsd_ustack_listen(st, &b.our, 7000) && errno == EADDRINUSE);
    session s1 = {st, lb, &a.our, &b.our, 7000, PAYLOAD, 1}, s2 = {st, la, &b.our, &a.our, 7001, PAYLOAD, 2};
    pthread_t t1, t2;
    CHECK(pthread_create(&t1, NULL, session_run, &s1) == 0 && pthread_create(&t2, NULL, session_run, &s2) == 0);
    CHECK(pthread_join(t1, NULL) == 0 && pthread_join(t2, NULL) == 0);
    puts("1. 4 MiB echoed both ways at once: ok");

    /* 2. Many concurrent streams. */
    fipsd_ustack_listener *lm = fipsd_ustack_listen(st, NULL, 7002); CHECK(lm);   /* every pipe */
    session many[STREAMS]; pthread_t tm[STREAMS];
    for (unsigned i = 0; i < STREAMS; ++i) {
        many[i] = (session){st, lm, &a.our, &b.our, 7002, STREAM_BYTES, 100 + i};
        CHECK(pthread_create(&tm[i], NULL, session_run, &many[i]) == 0);
    }
    for (unsigned i = 0; i < STREAMS; ++i) CHECK(pthread_join(tm[i], NULL) == 0);
    printf("2. %u concurrent streams of %u KiB echoed: ok\n", STREAMS, STREAM_BYTES / 1024u);

    /* 3. B reads a little and closes while A keeps writing: B's stack resets
     * the connection (bytes for a closed descriptor), A's writes fail. */
    fipsd_ustack_counters before = fipsd_ustack_counters_read(st);
    fipsd_ustack_listener *lr = fipsd_ustack_listen(st, &b.our, 7003); CHECK(lr);
    gof_socket_t c3 = fipsd_ustack_connect(st, &a.our, &b.our, 7003, WAIT_MS); CHECK(c3 != GOF_INVALID_SOCKET);
    gof_socket_t a3 = fipsd_ustack_accept(lr, NULL, WAIT_MS); CHECK(a3 != GOF_INVALID_SOCKET);
    bound(c3); bound(a3);
    job jr = {c3, 0, 3, 0};
    pthread_t tr;
    CHECK(pthread_create(&tr, NULL, write_until_error, &jr) == 0);
    {
        uint8_t buf[65536]; size_t got = 0;
        while (got < sizeof buf) { ssize_t n = app_recv(a3, buf + got, sizeof buf - got); CHECK(n > 0); got += (size_t)n; }
        for (size_t i = 0; i < got; ++i) CHECK(buf[i] == pattern(3, i));
    }
    CHECK(app_close(a3) == 0);
    CHECK(pthread_join(tr, NULL) == 0);
    CHECK(jr.error == EPIPE || jr.error == ECONNRESET || jr.error == ECONNABORTED);
    {
        uint8_t buf[256]; ssize_t n;
        while ((n = app_recv(c3, buf, sizeof buf)) > 0) {}
        CHECK(n == 0 || app_errno() == ECONNRESET || app_errno() == ECONNABORTED);
    }
    CHECK(app_close(c3) == 0);
    fipsd_ustack_counters after = fipsd_ustack_counters_read(st);
    CHECK(after.aborts > before.aborts && after.resets > before.resets);
    puts("3. peer closed mid-stream: reset, the writer's writes fail: ok");

    /* 4. Half-close: A's request and FIN, then B's answer on the open side. */
    fipsd_ustack_listener *lh = fipsd_ustack_listen(st, &b.our, 0); CHECK(lh);
    uint16_t hport = fipsd_ustack_listener_port(lh); CHECK(hport != 0);
    gof_socket_t c4 = fipsd_ustack_connect(st, &a.our, &b.our, hport, WAIT_MS); CHECK(c4 != GOF_INVALID_SOCKET);
    gof_socket_t a4 = fipsd_ustack_accept(lh, NULL, WAIT_MS); CHECK(a4 != GOF_INVALID_SOCKET);
    bound(c4); bound(a4);
    job jq = {c4, 1u << 20, 4, 0};
    pthread_t tq;
    CHECK(pthread_create(&tq, NULL, writer, &jq) == 0);   /* 1 MiB, then shutdown(SHUT_WR) */
    read_verify(a4, 1u << 20, 4);                          /* to A's FIN */
    CHECK(pthread_join(tq, NULL) == 0);
    job ja = {a4, 1u << 20, 5, 0};
    CHECK(pthread_create(&tq, NULL, writer, &ja) == 0);   /* B answers after A's FIN */
    read_verify(c4, 1u << 20, 5);
    CHECK(pthread_join(tq, NULL) == 0);
    CHECK(app_close(c4) == 0 && app_close(a4) == 0);
    puts("4. half-close: request, FIN, answer on the open side: ok");

    /* 5. Refusals. */
    errno = 0; CHECK(fipsd_ustack_connect(st, &a.our, &b.our, 7999, WAIT_MS) == GOF_INVALID_SOCKET && errno == ECONNREFUSED);
    fipsd_ustack_listener_close(lb);
    errno = 0; CHECK(fipsd_ustack_connect(st, &a.our, &b.our, 7000, WAIT_MS) == GOF_INVALID_SOCKET && errno == ECONNREFUSED);
    errno = 0; CHECK(fipsd_ustack_connect(st, &nowhere, &b.our, 7001, WAIT_MS) == GOF_INVALID_SOCKET && errno == EADDRNOTAVAIL);
    errno = 0; CHECK(!fipsd_ustack_listen(st, &nowhere, 7005) && errno == EADDRNOTAVAIL);
    puts("5. closed port, closed listener, port in use, foreign address: refused");

    /* 6. Every stream closed: the stack quiesces. */
    CHECK(fipsd_ustack_quiesce(st, WAIT_MS) == 0);
    fipsd_ustack_counters k = fipsd_ustack_counters_read(st);
    fipsd_ipv6_shim_counters ka = fipsd_ipv6_shim_counters_read(a.shim), kb = fipsd_ipv6_shim_counters_read(b.shim);
    printf("ustack: frames_in=%llu frames_out=%llu out_full=%llu out_closed=%llu connects=%llu connected=%llu failed=%llu accepted=%llu resets=%llu aborts=%llu streams=%llu\n",
           (unsigned long long)k.frames_in, (unsigned long long)k.frames_out, (unsigned long long)k.out_full,
           (unsigned long long)k.out_closed, (unsigned long long)k.connects, (unsigned long long)k.connected,
           (unsigned long long)k.connect_failed, (unsigned long long)k.accepted, (unsigned long long)k.resets,
           (unsigned long long)k.aborts, (unsigned long long)k.streams);
    printf("shims: A forwarded=%llu delivered=%llu clamped_out=%llu; B forwarded=%llu delivered=%llu clamped_out=%llu\n",
           (unsigned long long)ka.forwarded, (unsigned long long)ka.delivered, (unsigned long long)ka.clamped_out,
           (unsigned long long)kb.forwarded, (unsigned long long)kb.delivered, (unsigned long long)kb.clamped_out);
    unsigned streams = 2 + STREAMS + 2;
    CHECK(k.connected == streams && k.accepted == streams && k.connects == streams + 3 && k.connect_failed == 3);
    CHECK(k.quiesced == 1 && ka.clamped_out >= 1 && kb.clamped_out >= 1 && k.in_errors == 0);
    CHECK(app_sigpipes == 0);

    fipsd_ustack_listener_close(la); fipsd_ustack_listener_close(lm); fipsd_ustack_listener_close(lr);
    /* lh is left open: the stop closes it and destroy frees it. */
    fipsd_runtime_shutdown(rt); CHECK(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    errno = 0; CHECK(fipsd_ustack_connect(st, &a.our, &b.our, 7001, WAIT_MS) == GOF_INVALID_SOCKET && errno == ENETDOWN);
    drain_notices(&a); drain_notices(&b);
    fipsd_runtime_destroy(rt);
    fipsd_ustack_destroy(st);
    for (tn *x = &a; x; x = x == &a ? &b : NULL) {
        fipsd_ipv6_shim_destroy(x->shim); fipsd_ipv6_pipe_destroy(x->pipe);
        fipsd_node_destroy(x->node); fipsd_node_handlers_destroy(x->h);
        fipsd_loopback_transport_destroy(x->transport); go_swap_free(x->configs); go_channel_unref(x->pass);
    }
    fipsd_loopback_network_destroy(net);
    puts("userspace TCP over two nodes' packet pipes: ok");
    return 0;
}
