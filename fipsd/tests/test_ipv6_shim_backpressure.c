/* The IPv6 shim's back-pressure toward the host (nostrc-c65a5, nostrc-rm89s):
 * a full node mailbox parks the shim's reader instead of dropping, and a full
 * pipe refuses the host with EAGAIN and wakes it on fipsd_ipv6_pipe_writable,
 * so nothing between the host and the mesh is lost. Two in-process nodes over
 * the loopback transport, each with a packet pipe; the test is both hosts.
 *   serial:   one worker. A fiber queues a burst in A's pipe without yielding,
 *             so A's reader meets the two-slot mailbox full and must park:
 *             every datagram reaches B exactly once, none refused. B's real
 *             host queue and notice channel are both much smaller than the
 *             burst, and the test pauses its host until both are full.
 *   saturate: two workers, a one-slot mailbox and four-slot pipes, both hosts
 *             sending at once and retrying on the writable wake. The queues
 *             past the node hold a whole burst, so any loss is the shim's or
 *             the pipe's; any wait inside a dispatcher on what it must drain
 *             itself stalls a direction and fails the bounded waits.
 * Every wait is a bounded channel receive; no sleeps. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ipv6/shim.h"
#include "ipv6/pipe.h"
#include "ipv6/icmp.h"
#include "ipv6/tcp_mss.h"
#include "node/context.h"
#include "node/handlers/internal.h"
#include "node/netmon.h"
#include "transport/loopback.h"
#include "config/config.h"
#include "select.h"
#include "fiber_errno.h"
#include <fips/proto/framing.h>
#include <fips/identity/address.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WAIT_MS 60000u
#define SERIAL_BURST 200u
#define SATURATE_BURST 2000u
#define PORT0 10000u
typedef struct tn {
    const char *name;
    fipsd_config *config; GoSwap *configs;
    fipsd_node_handlers *h; fipsd_node *node; fipsd_transport *transport;
    fipsd_netmon_source netmon; fips_peer_identity identity; const fips_transport_addr *addr;
    fipsd_ipv6_pipe *pipe; fipsd_ipv6_shim *shim; GoChannel *pass;
    uint8_t our[16];
} tn;
static const char *yaml_a = "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true}, control: {enabled: false}}";
static const char *yaml_b = "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222', persistent: true}, control: {enabled: false}}";
static fipsd_network_snapshot *network(void *arg) { (void)arg; fipsd_network_snapshot *s = calloc(1, sizeof *s); assert(s); return s; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)((unsigned)p[0] << 8 | p[1]); }
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static GoChannel *stalled_host;
static bool (*transport_ready)(void *);
static bool observe_transport_ready(void *user)
{
    handlers *h = user;
    bool ready = transport_ready(user);
    if (h->host_notice_head) {
        assert(!ready);
        (void)go_channel_try_send(stalled_host, h);
    }
    return ready;
}
static void init(tn *n, fipsd_loopback_network *net, const char *name, const char *address, const char *yaml,
                 const fipsd_node_handlers_config *hcfg, size_t pipe_depth, size_t host_queue)
{
    memset(n, 0, sizeof *n); n->name = name;
    n->config = fipsd_config_parse(yaml, strlen(yaml), NULL); assert(n->config);
    n->configs = go_swap_create(n->config, fipsd_config_free); assert(n->configs);
    n->h = fipsd_node_handlers_create(hcfg); assert(n->h);
    n->netmon = (fipsd_netmon_source){.read = network, .injected = true};
    fipsd_node_options options = {.workers = 2, .peer_capacity = hcfg->peer_capacity, .netmon_source = &n->netmon};
    fipsd_node_handlers_install(n->h, &options);
    if (stalled_host && !strcmp(name, "B")) {
        transport_ready = options.transport_ready;
        options.transport_ready = observe_transport_ready;
    }
    n->node = fipsd_node_create(n->configs, &options); assert(n->node);
    n->transport = fipsd_loopback_transport_create(net, (fips_transport_id){1}, "loop", address, 1357); assert(n->transport);
    n->addr = fipsd_loopback_transport_address(n->transport);
    assert(fipsd_transport_register(fipsd_node_transports(n->node), n->transport) == 0);
    n->pipe = fipsd_ipv6_pipe_create(&(fipsd_ipv6_pipe_config){.depth = pipe_depth}); assert(n->pipe);
    n->pass = go_channel_create(256); assert(n->pass);
    fipsd_ipv6_shim_config scfg = {.pipe = n->pipe, .node = n->node, .handlers = n->h, .passthrough = n->pass,
        .passthrough_control_only = true, .payload_limit = fips_framing_payload_limit(1357), .host_queue = host_queue,
        .path_capacity = 8, .key_capacity = 8};
    n->shim = fipsd_ipv6_shim_create(&scfg); assert(n->shim);
}
static void identity(tn *n)
{
    const fipsd_node_context *c = fipsd_node_get_context(n->node);
    fips_xonly_pubkey key = fips_identity_pubkey(fipsd_node_identity(c));
    assert(fips_peer_identity_from_pubkey(fipsd_node_secp(c), &key, &n->identity) == FIPS_IDENTITY_OK);
    memcpy(n->our, fips_identity_address(fipsd_node_identity(c)).bytes, 16);
}
static void await(tn *n, fipsd_notice_kind kind, const fips_node_addr *peer)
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
static void drain_notices(tn *n) { void *v; while (go_channel_try_receive(n->pass, &v) == 0) fipsd_node_notice_free(v); }
static size_t udp(const uint8_t src[16], const uint8_t dst[16], size_t len, uint16_t sport, uint8_t *p)
{
    memset(p, 0, len); p[0] = 0x60; put16(p + 4, (uint16_t)(len - 40)); p[6] = 17; p[7] = 64; memcpy(p + 8, src, 16); memcpy(p + 24, dst, 16);
    put16(p + 40, sport); put16(p + 42, 5000); put16(p + 44, (uint16_t)(len - 40));
    for (size_t i = 48; i < len; ++i) p[i] = (uint8_t)(i * 13 + sport);
    fipsd_ipv6_recalculate_l4_checksum(p, len);
    return len;
}
/* One packet off the host's side of n's pipe; NULL on timeout. */
static fipsd_ipv6_packet *host_read(tn *n)
{
    void *v = NULL; GoSelectCase cases[] = {{GO_SELECT_RECEIVE, fipsd_ipv6_pipe_inbound(n->pipe), NULL, &v}};
    GoSelectResult r = go_select_timeout(cases, 1, WAIT_MS);
    return r.selected_case == 0 ? v : NULL;
}
/* A host's send that holds the packet over EAGAIN and sends it again on the
 * pipe's writable wake, as the userspace stack does; false on a stall. */
static bool host_send(tn *n, const uint8_t *frame, size_t len, uint64_t *waits)
{
    for (;;) {
        if (fipsd_ipv6_pipe_send(n->pipe, frame, len) == 0) return true;
        assert(fipsd_io_errno() == EAGAIN);
        ++*waits;
        void *v = NULL; GoSelectCase cases[] = {{GO_SELECT_RECEIVE, fipsd_ipv6_pipe_writable(n->pipe), NULL, &v}};
        if (go_select_timeout(cases, 1, WAIT_MS).selected_case != 0) return false;
    }
}
/* Takes `count` datagrams from `to`'s host side, each one of `from`'s ports
 * exactly once, byte for byte. */
static void expect_all(tn *to, const tn *from, unsigned count, bool *seen)
{
    uint8_t want[256];
    memset(seen, 0, count * sizeof *seen);
    for (unsigned k = 0; k < count; ++k) {
        fipsd_ipv6_packet *p = host_read(to);
        if (!p) { fprintf(stderr, "%s: %u of %u datagrams arrived\n", to->name, k, count); abort(); }
        assert(p->len == 200 && !memcmp(p->bytes + 8, from->our, 16) && !memcmp(p->bytes + 24, to->our, 16));
        unsigned i = be16(p->bytes + 40) - PORT0;
        assert(i < count && !seen[i]);
        seen[i] = true;
        udp(from->our, to->our, 200, (uint16_t)(PORT0 + i), want);
        assert(!memcmp(p->bytes, want, 200));
        fipsd_ipv6_packet_free(p);
    }
}

/* serial: the burst is queued before A's reader can run (one worker). */
typedef struct burst { tn *a, *b; GoChannel *done; } burst;
static void queue_burst(void *arg)
{
    burst *x = arg;
    uint8_t frame[256];
    for (unsigned i = 0; i < SERIAL_BURST; ++i)
        assert(fipsd_ipv6_pipe_send(x->a->pipe, frame, udp(x->a->our, x->b->our, 200, (uint16_t)(PORT0 + i), frame)) == 0);
    assert(go_channel_send(x->done, x) == 0);
}
/* saturate: one sender and one receiver per host. */
typedef struct flow { tn *from, *to; GoChannel *done; uint64_t waits; bool ok; bool seen[SATURATE_BURST]; } flow;
static void send_flow(void *arg)
{
    flow *f = arg;
    uint8_t frame[256];
    f->ok = true;
    for (unsigned i = 0; i < SATURATE_BURST && f->ok; ++i)
        f->ok = host_send(f->from, frame, udp(f->from->our, f->to->our, 200, (uint16_t)(PORT0 + i), frame), &f->waits);
    assert(go_channel_send(f->done, f) == 0);
}
static void receive_flow(void *arg)
{
    flow *f = arg;
    expect_all(f->to, f->from, SATURATE_BURST, f->seen);
    assert(go_channel_send(f->done, f) == 0);
}
static void wait_done(GoChannel *done, unsigned n)
{
    for (unsigned i = 0; i < n; ++i) {
        void *v = NULL; GoSelectCase cases[] = {{GO_SELECT_RECEIVE, done, NULL, &v}};
        if (go_select_timeout(cases, 1, 4 * WAIT_MS).selected_case != 0) { fprintf(stderr, "stalled: %u of %u fibers done\n", i, n); abort(); }
    }
}

int main(int argc, char **argv)
{
    bool saturate = argc > 1 && !strcmp(argv[1], "saturate");
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg);
    rcfg.workers = saturate ? 2 : 1; rcfg.handle_signals = false; rcfg.grace_ms = 20000;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    fipsd_loopback_network *net = fipsd_loopback_network_create(); assert(net);
    fipsd_node_handlers_config hcfg; fipsd_node_handlers_config_default(&hcfg);
    hcfg.peer_capacity = 4; hcfg.tree_peer_capacity = 4; hcfg.session_capacity = 4; hcfg.cache_entries = 64;
    hcfg.tick_ms = 200; hcfg.tree_announce_min_interval_ms = 100; hcfg.bloom_debounce_ms = 100; hcfg.link_dead_timeout_ms = 30000;
    /* The mailbox the readers meet full; everything past the node holds a
     * whole burst (notices, host queues), so delivery is lossless there. */
    hcfg.command_capacity = saturate ? 1 : 2;
    hcfg.notice_capacity = saturate ? 2 * SATURATE_BURST + 256 : 16;
    size_t depth = saturate ? 4 : 2 * SERIAL_BURST, host_queue = 2 * SATURATE_BURST;
    tn a, b;
    if (!saturate) { stalled_host = go_channel_create(1); assert(stalled_host); }
    init(&a, net, "A", "loop:a", yaml_a, &hcfg, depth, host_queue);
    init(&b, net, "B", "loop:b", yaml_b, &hcfg, saturate ? depth : 4, saturate ? host_queue : 4);
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0 && fipsd_runtime_register(rt, fipsd_node_subsystem(b.node)) == 0);
    assert(fipsd_runtime_register(rt, fipsd_ipv6_shim_subsystem(a.shim)) == 0 && fipsd_runtime_register(rt, fipsd_ipv6_shim_subsystem(b.shim)) == 0);
    assert(fipsd_runtime_start(rt) == 0);
    identity(&a); identity(&b);
    assert(fipsd_node_handlers_connect(a.h, &b.identity, (fips_transport_id){1}, b.addr) == 0);
    await(&a, FIPSD_NOTICE_LINK_UP, &b.identity.node_addr); await(&b, FIPSD_NOTICE_LINK_UP, &a.identity.node_addr);
    await(&a, FIPSD_NOTICE_FILTER_ACCEPTED, &b.identity.node_addr); await(&b, FIPSD_NOTICE_FILTER_ACCEPTED, &a.identity.node_addr);
    /* Sessions both ways first: a datagram sent before its session is up waits
     * in the node's bounded pending queue, which is not what is measured. */
    { uint8_t frame[256]; bool seen[1]; uint64_t waits = 0;
      assert(host_send(&a, frame, udp(a.our, b.our, 200, PORT0, frame), &waits)); expect_all(&b, &a, 1, seen);
      assert(host_send(&b, frame, udp(b.our, a.our, 200, PORT0, frame), &waits)); expect_all(&a, &b, 1, seen); }
    fipsd_ipv6_shim_counters ca0 = fipsd_ipv6_shim_counters_read(a.shim), cb0 = fipsd_ipv6_shim_counters_read(b.shim);
    fipsd_ipv6_pipe_counters pa0 = fipsd_ipv6_pipe_counters_read(a.pipe), pb0 = fipsd_ipv6_pipe_counters_read(b.pipe);
    if (!saturate) {
        static bool seen[SERIAL_BURST];
        burst x = {.a = &a, .b = &b, .done = go_channel_create(1)}; assert(x.done);
        assert(fipsd_runtime_spawn(rt, queue_burst, &x) == 0);
        wait_done(x.done, 1);
        wait_done(stalled_host, 1); /* don't drain B until its dispatcher sees host pressure */
        expect_all(&b, &a, SERIAL_BURST, seen);
        go_channel_unref(x.done);
        fipsd_ipv6_shim_counters ca = fipsd_ipv6_shim_counters_read(a.shim);
        assert(ca.forwarded - ca0.forwarded == SERIAL_BURST && ca.send_refused == ca0.send_refused);
        assert(ca.send_parked > ca0.send_parked);   /* the mailbox was met full */
        printf("serial: %u datagrams through a 2-slot mailbox, %llu parked hand-overs, 0 refused\n", SERIAL_BURST,
               (unsigned long long)(ca.send_parked - ca0.send_parked));
    } else {
        static flow f[4];
        GoChannel *done = go_channel_create(4); assert(done);
        f[0] = (flow){.from = &a, .to = &b, .done = done}; f[1] = (flow){.from = &b, .to = &a, .done = done};
        f[2] = f[0]; f[3] = f[1];
        assert(fipsd_runtime_spawn(rt, receive_flow, &f[2]) == 0 && fipsd_runtime_spawn(rt, receive_flow, &f[3]) == 0);
        assert(fipsd_runtime_spawn(rt, send_flow, &f[0]) == 0 && fipsd_runtime_spawn(rt, send_flow, &f[1]) == 0);
        wait_done(done, 4);
        assert(f[0].ok && f[1].ok);
        go_channel_unref(done);
        fipsd_ipv6_shim_counters ca = fipsd_ipv6_shim_counters_read(a.shim), cb = fipsd_ipv6_shim_counters_read(b.shim);
        fipsd_ipv6_pipe_counters pa = fipsd_ipv6_pipe_counters_read(a.pipe), pb = fipsd_ipv6_pipe_counters_read(b.pipe);
        assert(ca.forwarded - ca0.forwarded == SATURATE_BURST && cb.forwarded - cb0.forwarded == SATURATE_BURST);
        assert(ca.send_refused == ca0.send_refused && cb.send_refused == cb0.send_refused);
        assert(ca.host_drops == ca0.host_drops && cb.host_drops == cb0.host_drops);
        assert(pa.send_full - pa0.send_full == f[0].waits && pb.send_full - pb0.send_full == f[1].waits);
        printf("saturate: %u datagrams each way through a 1-slot mailbox and 4-slot pipes: parked %llu/%llu, "
               "host held on a full pipe %llu/%llu times, 0 lost\n", SATURATE_BURST,
               (unsigned long long)(ca.send_parked - ca0.send_parked), (unsigned long long)(cb.send_parked - cb0.send_parked),
               (unsigned long long)f[0].waits, (unsigned long long)f[1].waits);
    }
    fipsd_runtime_drain(rt); assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    drain_notices(&a); drain_notices(&b);
    fipsd_runtime_destroy(rt);
    for (tn *x = &a; x; x = x == &a ? &b : NULL) {
        fipsd_ipv6_shim_destroy(x->shim); fipsd_ipv6_pipe_destroy(x->pipe); fipsd_node_destroy(x->node); fipsd_node_handlers_destroy(x->h);
        fipsd_loopback_transport_destroy(x->transport); go_swap_free(x->configs); go_channel_unref(x->pass);
    }
    fipsd_loopback_network_destroy(net);
    if (stalled_host) go_channel_unref(stalled_host);
    puts(saturate ? "shim back-pressure, both directions saturated: ok" : "shim back-pressure, serial: ok");
    return 0;
}
