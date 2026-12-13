/* Host datagrams behind a lost route (nostrc-3231q): the IPv6 adapter's
 * datagrams on an established session wait, in the host's order, while
 * routing has no next hop, and the host hears ICMPv6 for each one the node
 * gives up on, quoting that packet. Two in-process nodes over the loopback
 * transport, each with a packet pipe; the test is both hosts. A's link to B
 * goes down with the session up, so A has no route to B:
 *   order:    six datagrams wait; the link comes back and B's host receives
 *             all six, in order, and A's host hears nothing.
 *   expiry:   three datagrams wait past the hold; A's host receives three
 *             Destination Unreachable (no route), in order, each quoting its
 *             packet byte for byte.
 *   too big:  small, large, small wait; the link comes back over a transport
 *             whose MTU the large one exceeds. B's host receives the two small
 *             ones in order and A's host one Packet Too Big quoting the large
 *             one, at the new link's limit.
 * Waits are bounded channel receives, or bounded checks of the shim's
 * atomic counters while the node takes the host's datagrams. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ipv6/shim.h"
#include "ipv6/pipe.h"
#include "ipv6/frag.h"
#include "ipv6/mtu.h"
#include "ipv6/tcp_mss.h"
#include "node/context.h"
#include "node/handlers/internal.h"
#include "node/netmon.h"
#include "transport/loopback.h"
#include "config/config.h"
#include "select.h"
#include <fips/proto/framing.h>
#include <fips/identity/address.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define WAIT_MS 30000u
#define PORT0 20000u
#define MTU_WIDE 1357u
#define MTU_NARROW 1000u
typedef struct tn {
    const char *name;
    fipsd_config *config; GoSwap *configs;
    fipsd_node_handlers *h; fipsd_node *node; fipsd_transport *transport, *narrow;
    fipsd_netmon_source netmon; fips_peer_identity identity;
    fipsd_ipv6_pipe *pipe; fipsd_ipv6_shim *shim; GoChannel *pass;
    uint8_t our[16];
} tn;
static const char *yaml_a = "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true}, control: {enabled: false}}";
static const char *yaml_b = "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222', persistent: true}, control: {enabled: false}}";
static fipsd_network_snapshot *network(void *arg) { (void)arg; fipsd_network_snapshot *s = calloc(1, sizeof *s); assert(s); return s; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)((unsigned)p[0] << 8 | p[1]); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
/* A transport fault, armed only after session setup. The real crypto
 * completion runs unchanged and calls the real loopback send seam. Select
 * just the failing datagram by its wire length, not link control traffic. */
static _Atomic bool arm_fault;
static GoChannel *fault_seen;
static bool fail_send;
static size_t failed_wire;
static uint64_t refused_before;
static fipsd_transport_ops fault_ops;
static int (*send_frame)(fipsd_transport *, const fips_transport_addr *, const uint8_t *, size_t);
static bool (*crypto_result)(void *, const fipsd_crypto_job *);
static int fault_send(fipsd_transport *t, const fips_transport_addr *to, const uint8_t *frame, size_t len)
{
    if (!fail_send) return send_frame(t, to, frame, len);
    assert(len == failed_wire);
    fail_send = false;
    (void)go_channel_try_send(fault_seen, t);
    return -1;
}
static bool fault_result(void *user, const fipsd_crypto_job *j)
{
    handlers *h = user;
    const fipsd_dp_packet *p = j->recycle ? j->owner : NULL;
    if (atomic_load(&arm_fault) && p && !p->session && p->host_attempt && j->result == FIPS_NOISE_OK) {
        size_t wire = p->body + j->output_size;
        if (!failed_wire) { failed_wire = wire; refused_before = h->counters.host_refused; }
        fail_send = wire == failed_wire;
        if (!fail_send) assert(h->counters.host_refused == refused_before + 1);
    }
    bool ok = crypto_result(user, j);
    assert(!fail_send); /* the first failure really was the final transport send */
    return ok;
}
static void init(tn *n, fipsd_loopback_network *net, const char *name, const char *address, const char *narrow,
                 const char *yaml, const fipsd_node_handlers_config *hcfg)
{
    memset(n, 0, sizeof *n); n->name = name;
    n->config = fipsd_config_parse(yaml, strlen(yaml), NULL); assert(n->config);
    n->configs = go_swap_create(n->config, fipsd_config_free); assert(n->configs);
    n->h = fipsd_node_handlers_create(hcfg); assert(n->h);
    n->netmon = (fipsd_netmon_source){.read = network, .injected = true};
    fipsd_node_options options = {.workers = 2, .peer_capacity = hcfg->peer_capacity, .netmon_source = &n->netmon};
    fipsd_node_handlers_install(n->h, &options);
    if (!strcmp(name, "A")) { crypto_result = options.crypto_result; options.crypto_result = fault_result; }
    n->node = fipsd_node_create(n->configs, &options); assert(n->node);
    n->transport = fipsd_loopback_transport_create(net, (fips_transport_id){1}, "loop", address, MTU_WIDE); assert(n->transport);
    if (!strcmp(name, "A")) {
        fault_ops = *n->transport->ops; send_frame = fault_ops.send; fault_ops.send = fault_send;
        n->transport->ops = &fault_ops;
    }
    n->narrow = fipsd_loopback_transport_create(net, (fips_transport_id){2}, "narrow", narrow, MTU_NARROW); assert(n->narrow);
    assert(fipsd_transport_register(fipsd_node_transports(n->node), n->transport) == 0);
    assert(fipsd_transport_register(fipsd_node_transports(n->node), n->narrow) == 0);
    n->pipe = fipsd_ipv6_pipe_create(&(fipsd_ipv6_pipe_config){.depth = 64}); assert(n->pipe);
    n->pass = go_channel_create(256); assert(n->pass);
    fipsd_ipv6_shim_config scfg = {.pipe = n->pipe, .node = n->node, .handlers = n->h, .passthrough = n->pass,
        .passthrough_control_only = true, .payload_limit = fips_framing_payload_limit(MTU_WIDE), .host_queue = 256,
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
static fipsd_ipv6_packet *host_read(tn *n)
{
    void *v = NULL; GoSelectCase cases[] = {{GO_SELECT_RECEIVE, fipsd_ipv6_pipe_inbound(n->pipe), NULL, &v}};
    GoSelectResult r = go_select_timeout(cases, 1, WAIT_MS);
    if (r.selected_case != 0 || !v) { fprintf(stderr, "%s: nothing for the host\n", n->name); abort(); }
    return v;
}
static void host_send(tn *from, const tn *to, size_t len, uint16_t port)
{
    uint8_t frame[1400];
    assert(fipsd_ipv6_pipe_send(from->pipe, frame, udp(from->our, to->our, len, port, frame)) == 0);
}
/* Until the node has taken `want` more of the host's datagrams than `base`. */
static void taken(tn *n, uint64_t base, uint64_t want)
{
    for (unsigned ms = 0; fipsd_ipv6_shim_counters_read(n->shim).forwarded - base < want; ++ms) {
        if (ms > WAIT_MS) { fprintf(stderr, "%s: the node did not take %llu datagrams\n", n->name, (unsigned long long)want); abort(); }
        struct timespec t = {0, 1000000}; nanosleep(&t, NULL);
    }
}
/* B's host receives the datagram A's host sent on `port`, byte for byte. */
static void expect_datagram(tn *to, const tn *from, size_t len, uint16_t port)
{
    uint8_t want[1400];
    fipsd_ipv6_packet *p = host_read(to);
    if (p->len != len || be16(p->bytes + 40) != port) {
        fprintf(stderr, "%s: got %zu bytes from port %u, wanted %zu from %u\n", to->name, p->len, be16(p->bytes + 40), len, port);
        abort();
    }
    udp(from->our, to->our, len, port, want);
    assert(!memcmp(p->bytes, want, len));
    fipsd_ipv6_packet_free(p);
}
/* An ICMPv6 error to `to`'s host of `type` quoting the packet it sent on
 * `port` (as much as fits); returns the MTU field. */
static uint32_t expect_icmp(tn *to, const tn *dest, uint8_t type, size_t len, uint16_t port)
{
    uint8_t sent[1400];
    udp(to->our, dest->our, len, port, sent);
    fipsd_ipv6_packet *p = host_read(to);
    if (p->len < 48 + 48 || p->bytes[6] != 58 || p->bytes[40] != type || p->bytes[41] != 0 || memcmp(p->bytes + 24, to->our, 16)) {
        fprintf(stderr, "%s: not ICMPv6 type %u code 0 to us (%zu bytes, next %u, type %u)\n", to->name, type, p->len,
                p->bytes[6], p->bytes[40]);
        abort();
    }
    size_t quoted = p->len - 48;
    assert(quoted == (len < 1280 - 48 ? len : 1280 - 48));
    if (memcmp(p->bytes + 48, sent, quoted)) {
        fprintf(stderr, "%s: ICMPv6 type %u quotes port %u, wanted %u\n", to->name, type, be16(p->bytes + 88), port);
        abort();
    }
    uint32_t mtu = be32(p->bytes + 44);
    fipsd_ipv6_packet_free(p);
    return mtu;
}
static void expect_nothing(tn *n)
{
    fipsd_ipv6_packet *p = fipsd_ipv6_pipe_try_receive(n->pipe);
    if (p) { fprintf(stderr, "%s: unexpected %zu-byte packet for the host\n", n->name, p->len); abort(); }
}
static void link_down(tn *a, tn *b)
{
    assert(fipsd_node_handlers_disconnect(a->h, &b->identity.node_addr) == 0);
    await(a, FIPSD_NOTICE_LINK_DOWN, &b->identity.node_addr); await(b, FIPSD_NOTICE_LINK_DOWN, &a->identity.node_addr);
}
static void link_up(tn *a, tn *b, fipsd_transport *via)
{
    assert(fipsd_node_handlers_connect(a->h, &b->identity, (fips_transport_id){via == b->narrow ? 2 : 1},
                                       fipsd_loopback_transport_address(via)) == 0);
    await(a, FIPSD_NOTICE_LINK_UP, &b->identity.node_addr); await(b, FIPSD_NOTICE_LINK_UP, &a->identity.node_addr);
}

int main(void)
{
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg);
    rcfg.workers = 2; rcfg.handle_signals = false; rcfg.grace_ms = 20000;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    fipsd_loopback_network *net = fipsd_loopback_network_create(); assert(net);
    fipsd_node_handlers_config hcfg; fipsd_node_handlers_config_default(&hcfg);
    hcfg.peer_capacity = 4; hcfg.tree_peer_capacity = 4; hcfg.session_capacity = 4; hcfg.cache_entries = 64;
    hcfg.tick_ms = 100; hcfg.tree_announce_min_interval_ms = 100; hcfg.bloom_debounce_ms = 100; hcfg.link_dead_timeout_ms = 30000;
    hcfg.notice_capacity = 512; hcfg.session_idle_timeout_ms = 600000;
    /* The hold ages out after the handshake timeout, a tick and the lookup
     * ladder: about 1.6 s here. */
    hcfg.timing.handshake_timeout_ms = 500; hcfg.lookup_attempt_count = 1; hcfg.lookup_attempt_timeouts_secs[0] = 1;
    tn a, b;
    init(&a, net, "A", "loop:a", "narrow:a", yaml_a, &hcfg); init(&b, net, "B", "loop:b", "narrow:b", yaml_b, &hcfg);
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0 && fipsd_runtime_register(rt, fipsd_node_subsystem(b.node)) == 0);
    assert(fipsd_runtime_register(rt, fipsd_ipv6_shim_subsystem(a.shim)) == 0 && fipsd_runtime_register(rt, fipsd_ipv6_shim_subsystem(b.shim)) == 0);
    assert(fipsd_runtime_start(rt) == 0);
    identity(&a); identity(&b);
    link_up(&a, &b, b.transport);
    /* Sessions both ways, so what follows meets an established session. */
    host_send(&a, &b, 200, PORT0); expect_datagram(&b, &a, 200, PORT0);
    host_send(&b, &a, 200, PORT0); expect_datagram(&a, &b, 200, PORT0);

    fault_seen = go_channel_create(1); assert(fault_seen);
    atomic_store(&arm_fault, true);
    host_send(&a, &b, 777, PORT0 + 31);
    void *failed = NULL;
    GoSelectCase fc = {GO_SELECT_RECEIVE, fault_seen, NULL, &failed};
    assert(go_select_timeout(&fc, 1, WAIT_MS).selected_case == 0 && failed == a.transport);
    host_send(&a, &b, 200, PORT0 + 32);
    (void)expect_icmp(&a, &b, 1, 777, PORT0 + 31);
    expect_datagram(&b, &a, 200, PORT0 + 32);
    atomic_store(&arm_fault, false);
    expect_nothing(&a); expect_nothing(&b);
    puts("async send failure: exact ICMP for the retained head before its follower can send");

    /* order */
    link_down(&a, &b);
    uint64_t base = fipsd_ipv6_shim_counters_read(a.shim).forwarded;
    for (uint16_t i = 1; i <= 6; ++i) host_send(&a, &b, 200, (uint16_t)(PORT0 + i));
    taken(&a, base, 6);
    expect_nothing(&b);
    link_up(&a, &b, b.transport);
    for (uint16_t i = 1; i <= 6; ++i) expect_datagram(&b, &a, 200, (uint16_t)(PORT0 + i));
    expect_nothing(&a);
    printf("order: 6 datagrams held across a lost route, delivered in order\n");

    /* expiry */
    link_down(&a, &b);
    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
    for (uint16_t i = 11; i <= 13; ++i) host_send(&a, &b, 300, (uint16_t)(PORT0 + i));
    for (uint16_t i = 11; i <= 13; ++i) (void)expect_icmp(&a, &b, 1, 300, (uint16_t)(PORT0 + i));
    clock_gettime(CLOCK_MONOTONIC, &t1);
    expect_nothing(&b);
    printf("expiry: 3 Destination Unreachable after %.2f s, in order, each quoting its packet\n",
           (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9);

    /* too big */
    const size_t large = 1200;
    uint16_t narrow_limit = fips_framing_payload_limit(MTU_NARROW);
    assert(large - 33 > narrow_limit && large - 33 <= fips_framing_payload_limit(MTU_WIDE));
    uint8_t fragmentable[1200];
    udp(a.our, b.our, large, PORT0 + 22, fragmentable);
    assert(fipsd_ipv6_can_fragment(fragmentable, large, fipsd_ipv6_mtu_of_limit(narrow_limit)));
    base = fipsd_ipv6_shim_counters_read(a.shim).forwarded;
    host_send(&a, &b, 200, PORT0 + 21); host_send(&a, &b, large, PORT0 + 22); host_send(&a, &b, 200, PORT0 + 23);
    taken(&a, base, 3);
    link_up(&a, &b, b.narrow);
    expect_datagram(&b, &a, 200, PORT0 + 21);
    expect_datagram(&b, &a, 200, PORT0 + 23);
    uint32_t mtu = expect_icmp(&a, &b, 2, large, PORT0 + 22);
    uint32_t want = fipsd_ipv6_packet_too_big_mtu(large, fipsd_ipv6_mtu_of_limit(narrow_limit));
    if (mtu != want) { fprintf(stderr, "Packet Too Big reports MTU %u, wanted %u\n", mtu, want); abort(); }
    expect_nothing(&a); expect_nothing(&b);
    printf("too big: released over a %u-byte link, Packet Too Big at MTU %u for the large one, the rest in order\n",
           MTU_NARROW, mtu);

    fipsd_runtime_drain(rt); assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    drain_notices(&a); drain_notices(&b);
    fipsd_runtime_destroy(rt);
    go_channel_unref(fault_seen);
    for (tn *x = &a; x; x = x == &a ? &b : NULL) {
        fipsd_ipv6_shim_destroy(x->shim); fipsd_ipv6_pipe_destroy(x->pipe); fipsd_node_destroy(x->node); fipsd_node_handlers_destroy(x->h);
        fipsd_loopback_transport_destroy(x->transport); fipsd_loopback_transport_destroy(x->narrow);
        go_swap_free(x->configs); go_channel_unref(x->pass);
    }
    fipsd_loopback_network_destroy(net);
    puts("IPv6 host datagrams held behind a lost route: ok");
    return 0;
}
