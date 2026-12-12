/* The IPv6 shim on a packet pipe (nostrc-n64iq.1): two in-process nodes over
 * the loopback transport, each with a fipsd_ipv6_pipe instead of a TUN, the
 * shim run by its own subsystem, and the test as both hosts' IPv6 stacks. No
 * device, no root. Proves the pipe carries what the TUN path does (ping both
 * ways, hairpin, Destination Unreachable, Packet Too Big, a sub-1280 path as
 * fragments, SYN clamps out and in), the host-drop counter (a host that stops
 * reading parks the writer and fills the host queue), drain on stop (packets
 * the host queued before the shim stopped still reach the peer), a restart,
 * and the graceful drain. Runs on one worker so the drain is deterministic:
 * a fiber queues packets and stops the shim before its reader can run. Every
 * wait is a bounded channel receive; no sleeps. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "ipv6/shim.h"
#include "ipv6/pipe.h"
#include "ipv6/icmp.h"
#include "ipv6/tcp_mss.h"
#include "node/context.h"
#include "node/handlers/handlers.h"
#include "node/netmon.h"
#include "transport/loopback.h"
#include "config/config.h"
#include "select.h"
#include <fips/proto/framing.h>
#include <fips/identity/address.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WAIT_MS 60000u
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
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static fipsd_ipv6_shim_config shim_config(tn *n, size_t host_queue)
{
    return (fipsd_ipv6_shim_config){.pipe = n->pipe, .node = n->node, .handlers = n->h, .passthrough = n->pass,
        .payload_limit = fips_framing_payload_limit(1357), .host_queue = host_queue, .path_capacity = 8, .key_capacity = 8};
}
static void init(tn *n, fipsd_loopback_network *net, const char *name, const char *address, const char *yaml,
                 const fipsd_node_handlers_config *hcfg, uint16_t mtu, size_t host_queue)
{
    memset(n, 0, sizeof *n); n->name = name;
    n->config = fipsd_config_parse(yaml, strlen(yaml), NULL); assert(n->config);
    n->configs = go_swap_create(n->config, fipsd_config_free); assert(n->configs);
    n->h = fipsd_node_handlers_create(hcfg); assert(n->h);
    n->netmon = (fipsd_netmon_source){.read = network, .injected = true};
    fipsd_node_options options = {.workers = 2, .peer_capacity = hcfg->peer_capacity, .netmon_source = &n->netmon};
    fipsd_node_handlers_install(n->h, &options);
    n->node = fipsd_node_create(n->configs, &options); assert(n->node);
    n->transport = fipsd_loopback_transport_create(net, (fips_transport_id){1}, "loop", address, 1357); assert(n->transport);
    n->addr = fipsd_loopback_transport_address(n->transport);
    assert(fipsd_transport_register(fipsd_node_transports(n->node), n->transport) == 0);
    fipsd_ipv6_pipe_config pcfg = {.mtu = mtu, .depth = 64};
    n->pipe = fipsd_ipv6_pipe_create(&pcfg); assert(n->pipe && fipsd_ipv6_pipe_mtu(n->pipe) == (mtu ? mtu : 1280));
    n->pass = go_channel_create(256); assert(n->pass);
    fipsd_ipv6_shim_config scfg = shim_config(n, host_queue);
    n->shim = fipsd_ipv6_shim_create(&scfg); assert(n->shim && fipsd_ipv6_shim_subsystem(n->shim));
}
static void identity(tn *n)
{
    const fipsd_node_context *c = fipsd_node_get_context(n->node);
    fips_xonly_pubkey key = fips_identity_pubkey(fipsd_node_identity(c));
    assert(fips_peer_identity_from_pubkey(fipsd_node_secp(c), &key, &n->identity) == FIPS_IDENTITY_OK);
    memcpy(n->our, fips_identity_address(fipsd_node_identity(c)).bytes, 16);
}
static fipsd_node_notice *await(tn *n, fipsd_notice_kind kind, const fips_node_addr *peer)
{
    for (;;) {
        void *value = NULL; GoSelectCase cases[] = {{GO_SELECT_RECEIVE, n->pass, NULL, &value}};
        GoSelectResult r = go_select_timeout(cases, 1, WAIT_MS);
        if (r.selected_case != 0 || !value) { fprintf(stderr, "%s: no notice of kind %d\n", n->name, kind); abort(); }
        fipsd_node_notice *e = value;
        if (e->kind == kind && (!peer || !memcmp(peer->bytes, e->peer.bytes, 16))) return e;
        fipsd_node_notice_free(e);
    }
}
static void drain_notices(tn *n) { void *v; while (go_channel_try_receive(n->pass, &v) == 0) fipsd_node_notice_free(v); }
/* The host's side of the pipe. */
static void host_write(tn *n, const uint8_t *frame, size_t len) { assert(fipsd_ipv6_pipe_send(n->pipe, frame, len) == 0); }
static size_t host_read(tn *n, uint8_t *frame, size_t cap)
{
    void *v = NULL; GoSelectCase cases[] = {{GO_SELECT_RECEIVE, fipsd_ipv6_pipe_inbound(n->pipe), NULL, &v}};
    GoSelectResult r = go_select_timeout(cases, 1, WAIT_MS);
    if (r.selected_case != 0 || !v) { fprintf(stderr, "%s: nothing reached the host\n", n->name); abort(); }
    fipsd_ipv6_packet *p = v; assert(p->len <= cap);
    size_t len = p->len; memcpy(frame, p->bytes, len); fipsd_ipv6_packet_free(p);
    return len;
}
static size_t udp(const uint8_t src[16], const uint8_t dst[16], size_t len, uint16_t sport, uint8_t *p)
{
    memset(p, 0, len); p[0] = 0x60; put16(p + 4, (uint16_t)(len - 40)); p[6] = 17; p[7] = 64; memcpy(p + 8, src, 16); memcpy(p + 24, dst, 16);
    put16(p + 40, sport); put16(p + 42, 5000); put16(p + 44, (uint16_t)(len - 40));
    for (size_t i = 48; i < len; ++i) p[i] = (uint8_t)(i * 13);
    fipsd_ipv6_recalculate_l4_checksum(p, len);
    return len;
}
static size_t echo(const uint8_t src[16], const uint8_t dst[16], uint8_t type, uint8_t *p)
{
    size_t len = 40 + 8 + 56; memset(p, 0, len); p[0] = 0x60; put16(p + 4, 64); p[6] = 58; p[7] = 64; memcpy(p + 8, src, 16); memcpy(p + 24, dst, 16);
    p[40] = type; put16(p + 44, 0x1234); put16(p + 46, 1);
    for (size_t i = 48; i < len; ++i) p[i] = (uint8_t)i;
    uint16_t c = fipsd_ipv6_icmpv6_checksum(p + 40, 64, src, dst); put16(p + 42, c);
    return len;
}
static uint16_t tcp_sum(const uint8_t *packet, size_t len, size_t at)
{
    uint32_t sum = 0;
    for (size_t i = 8; i < 40; i += 2) sum += be16(packet + i);
    sum += (uint32_t)(len - at) + 6;
    for (size_t i = at; i < len; i += 2) sum += i + 1 < len ? be16(packet + i) : (uint32_t)packet[i] << 8;
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)sum;
}
static size_t syn(const uint8_t src[16], const uint8_t dst[16], uint16_t mss, uint8_t *p)
{
    memset(p, 0, 64); p[0] = 0x60; put16(p + 4, 24); p[6] = 6; p[7] = 64; memcpy(p + 8, src, 16); memcpy(p + 24, dst, 16);
    put16(p + 40, 40000); put16(p + 42, 22); p[52] = 6 << 4; p[53] = 0x02; put16(p + 54, 64240); p[60] = 2; p[61] = 4; put16(p + 62, mss);
    put16(p + 56, (uint16_t)~tcp_sum(p, 64, 40)); assert(tcp_sum(p, 64, 40) == 0xffff);
    return 64;
}
static void expect_icmp(const uint8_t *r, size_t n, uint8_t type, const uint8_t src[16], const uint8_t dst[16], const uint8_t *quoted, size_t quoted_len)
{
    assert(n >= 48 && r[6] == 58 && r[40] == type && !memcmp(r + 8, src, 16) && !memcmp(r + 24, dst, 16));
    size_t q = quoted_len < 1232 ? quoted_len : 1232; assert(n == 48 + q && !memcmp(r + 48, quoted, q));
    assert(be16(r + 42) == fipsd_ipv6_icmpv6_checksum(r + 40, n - 40, src, dst));
}

/* Drain on stop, on the only worker: the reader cannot run between the sends
 * and the stop, so the stop's drain carries (nearly) all of them. */
#define DRAIN_BURST 24u
typedef struct burst { tn *a, *b; GoChannel *done; fipsd_ipv6_pipe_counters before, after; } burst;
static void burst_and_stop(void *arg)
{
    burst *x = arg;
    x->before = fipsd_ipv6_pipe_counters_read(x->a->pipe);
    uint8_t frame[256];
    for (unsigned i = 0; i < DRAIN_BURST; ++i) host_write(x->a, frame, udp(x->a->our, x->b->our, 120, (uint16_t)(6000 + i), frame));
    assert(fipsd_ipv6_shim_stop(x->a->shim) == 0);
    x->after = fipsd_ipv6_pipe_counters_read(x->a->pipe);
    assert(go_channel_send(x->done, x) == 0);
}

int main(void)
{
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg); rcfg.workers = 1; rcfg.handle_signals = false; rcfg.grace_ms = 20000;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    fipsd_loopback_network *net = fipsd_loopback_network_create(); assert(net);
    fipsd_node_handlers_config hcfg; fipsd_node_handlers_config_default(&hcfg);
    hcfg.peer_capacity = 4; hcfg.tree_peer_capacity = 4; hcfg.session_capacity = 4; hcfg.cache_entries = 64; hcfg.notice_capacity = 256;
    hcfg.tick_ms = 200; hcfg.tree_announce_min_interval_ms = 100; hcfg.bloom_debounce_ms = 100; hcfg.link_dead_timeout_ms = 30000;
    /* A presents MTU 1500 (to draw Packet Too Big) and a small host queue
     * (for the host-drop step); B the IPv6 minimum. */
    tn a, b;
    init(&a, net, "A", "loop:a", yaml_a, &hcfg, 1500, 8); init(&b, net, "B", "loop:b", yaml_b, &hcfg, 0, 64);
    a.transport->interface_name = "loop-test"; b.transport->interface_name = "loop-test";
    static uint8_t frame[2048], got[2048], original[2048];
    /* 0. Configuration and pre-start contract: one shim per pipe, a pipe needs
     *    the node, the MTU floor; nothing is taken and no address is known
     *    before the shim runs. */
    { fipsd_ipv6_shim_config c = shim_config(&a, 8); errno = 0; assert(!fipsd_ipv6_shim_create(&c) && errno == EBUSY);
      c.node = NULL; errno = 0; assert(!fipsd_ipv6_shim_create(&c) && errno == EINVAL);
      c = shim_config(&a, 8); c.pipe = NULL; errno = 0; assert(!fipsd_ipv6_shim_create(&c) && errno == EINVAL);
      fipsd_ipv6_pipe_config small = {.mtu = 1000}; errno = 0; assert(!fipsd_ipv6_pipe_create(&small) && errno == EINVAL);
      fips_ipv6_address none; assert(!fipsd_ipv6_pipe_address(a.pipe, &none));
      uint8_t zero[16] = {0}; size_t n = udp(zero, zero, 100, 4000, frame);
      errno = 0; assert(fipsd_ipv6_pipe_send(a.pipe, frame, n) == -1 && errno == EPIPE); }
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0 && fipsd_runtime_register(rt, fipsd_node_subsystem(b.node)) == 0);
    assert(fipsd_runtime_register(rt, fipsd_ipv6_shim_subsystem(a.shim)) == 0 && fipsd_runtime_register(rt, fipsd_ipv6_shim_subsystem(b.shim)) == 0);
    assert(fipsd_runtime_start(rt) == 0);
    assert(fipsd_runtime_workers(rt) == 1);
    identity(&a); identity(&b);
    { fips_ipv6_address pa, pb; assert(fipsd_ipv6_pipe_address(a.pipe, &pa) && !memcmp(pa.bytes, a.our, 16));
      assert(fipsd_ipv6_pipe_address(b.pipe, &pb) && !memcmp(pb.bytes, b.our, 16)); }
    /* 1. The link, tree and filters; the shim learns B's key from LINK_UP. */
    assert(fipsd_node_handlers_connect(a.h, &b.identity, (fips_transport_id){1}, b.addr) == 0);
    fipsd_node_notice *e = await(&a, FIPSD_NOTICE_LINK_UP, &b.identity.node_addr); fipsd_node_notice_free(e);
    e = await(&b, FIPSD_NOTICE_LINK_UP, &a.identity.node_addr); fipsd_node_notice_free(e);
    e = await(&a, FIPSD_NOTICE_FILTER_ACCEPTED, &b.identity.node_addr); fipsd_node_notice_free(e);
    e = await(&b, FIPSD_NOTICE_FILTER_ACCEPTED, &a.identity.node_addr); fipsd_node_notice_free(e);
    /* 2. Ping across, byte for byte, both ways. */
    size_t n = echo(a.our, b.our, 128, frame); host_write(&a, frame, n);
    size_t m = host_read(&b, got, sizeof got); assert(m == n && !memcmp(got, frame, n));
    n = echo(b.our, a.our, 129, frame); host_write(&b, frame, n);
    m = host_read(&a, got, sizeof got); assert(m == n && !memcmp(got, frame, n));
    /* 3. Hairpin, and an off-mesh destination answered from A's address. */
    n = udp(a.our, a.our, 100, 4000, frame); memcpy(original, frame, n); frame[46] = 0; frame[47] = 0; host_write(&a, frame, n);
    m = host_read(&a, got, sizeof got); assert(m == n && !memcmp(got, original, n));
    { uint8_t outside[16] = {0x20, 0x01, 0x0d, 0xb8}; outside[15] = 1; n = udp(a.our, outside, 100, 4000, frame); host_write(&a, frame, n);
      m = host_read(&a, got, sizeof got); expect_icmp(got, m, 1, a.our, a.our, frame, n); }
    /* 4. The pipe's MTU bounds what the host may send; over the node-wide
     *    IPv6 MTU (1280) to a known key draws Packet Too Big from B. */
    n = udp(b.our, a.our, 1281, 4000, frame); errno = 0; assert(fipsd_ipv6_pipe_send(b.pipe, frame, n) == -1 && errno == EMSGSIZE);
    n = udp(a.our, b.our, 1400, 4000, frame); host_write(&a, frame, n);
    m = host_read(&a, got, sizeof got); expect_icmp(got, m, 2, b.our, a.our, frame, n); assert(be32(got + 44) == 1280);
    /* 5. A sub-1280 path to B (payload limit 1090) carries 1280 bytes as two fragments. */
    { fipsd_ipv6_host_link link = fipsd_ipv6_shim_host_link(a.shim);
      fipsd_ipv6_from_mesh path = {.kind = FIPSD_IPV6_MESH_PATH_MTU, .peer = b.identity.node_addr, .has_limit = true, .payload_limit = 1090};
      fipsd_ipv6_host_link_send(&link, &path); }
    n = udp(a.our, b.our, 1280, 4000, frame); memcpy(original, frame, n); host_write(&a, frame, n);
    { static uint8_t f[2][1300], back[2048]; size_t fl[2], data = 0;
      for (unsigned i = 0; i < 2; ++i) fl[i] = host_read(&b, f[i], 1300);
      if (fl[0] < fl[1]) { uint8_t t[1300]; memcpy(t, f[0], 1300); memcpy(f[0], f[1], 1300); memcpy(f[1], t, 1300); size_t x = fl[0]; fl[0] = fl[1]; fl[1] = x; }
      assert(fl[0] == 1120 && fl[1] == 216);
      for (unsigned i = 0; i < 2; ++i) {
          assert(f[i][6] == 44 && !memcmp(f[i] + 8, original + 8, 32) && f[i][40] == 17);
          uint16_t om = be16(f[i] + 42); assert((om & 0xfff8u) == data && ((om & 1) == 1) == (i == 0));
          memcpy(back + 40 + data, f[i] + 48, fl[i] - 48); data += fl[i] - 48;
      }
      memcpy(back, original, 40); assert(40 + data == 1280 && !memcmp(back, original, 1280)); }
    /* 6. SYN clamps: out of A to the stored path (1063), and into A's host by
     *    its writer (B's SYN leaves B at B's 1143 ceiling, reaches A at 1063). */
    n = syn(a.our, b.our, 1440, frame); host_write(&a, frame, n);
    m = host_read(&b, got, sizeof got); assert(m == 64 && be16(got + 62) == 1063 && tcp_sum(got, 64, 40) == 0xffff);
    n = syn(b.our, a.our, 1440, frame); host_write(&b, frame, n);
    m = host_read(&a, got, sizeof got); assert(m == 64 && be16(got + 62) == 1063 && tcp_sum(got, 64, 40) == 0xffff);
    { fipsd_ipv6_shim_counters ca = fipsd_ipv6_shim_counters_read(a.shim), cb = fipsd_ipv6_shim_counters_read(b.shim);
      assert(ca.hairpinned == 1 && ca.off_mesh == 1 && ca.too_big == 1 && ca.fragments == 2 && ca.clamped_out == 1 && ca.clamped_in == 1);
      assert(cb.clamped_out == 1 && ca.host_drops == 0 && cb.host_drops == 0 && ca.send_refused == 0 && cb.send_refused == 0 && ca.write_errors == 0); }
    /* 7. Host drops: A's host stops reading. Its writer fills the pipe (64)
     *    and parks; the host queue (8) fills; further hairpins are dropped and
     *    counted where the pipe's counter reads them. Each batch ends with a
     *    packet to B: B receiving it proves A's reader got through the batch. */
    { const unsigned batches = 3, per = 32, sent = batches * per;
      for (unsigned k = 0; k < batches; ++k) {
          for (unsigned i = 0; i < per; ++i) host_write(&a, frame, udp(a.our, a.our, 100, (uint16_t)(7000 + i), frame));
          n = udp(a.our, b.our, 100, (uint16_t)(7100 + k), frame); host_write(&a, frame, n);
          m = host_read(&b, got, sizeof got); assert(m == n && !memcmp(got, frame, n));
      }
      fipsd_ipv6_pipe_counters pc = fipsd_ipv6_pipe_counters_read(a.pipe);
      fipsd_ipv6_shim_counters sc = fipsd_ipv6_shim_counters_read(a.shim);
      assert(pc.host_drops == sc.host_drops && pc.host_drops >= sent - (64 + 8 + 1) && pc.host_drops < sent);
      /* Everything not dropped still reaches the host, in order of arrival. */
      for (uint64_t i = 0; i < sent - pc.host_drops; ++i) { m = host_read(&a, got, sizeof got); assert(m == 100 && !memcmp(got + 8, a.our, 16) && !memcmp(got + 24, a.our, 16)); }
      assert(!fipsd_ipv6_pipe_try_receive(a.pipe));
      printf("host drops: %llu of %u hairpins with the host not reading\n", (unsigned long long)pc.host_drops, sent); }
    /* 8. Drain on stop: packets queued in A's pipe when its shim stops still
     *    reach B; afterwards the pipe refuses sends; a restart carries traffic. */
    { burst x = {.a = &a, .b = &b, .done = go_channel_create(1)}; assert(x.done);
      assert(fipsd_runtime_spawn(rt, burst_and_stop, &x) == 0);
      void *v = NULL; GoSelectCase cases[] = {{GO_SELECT_RECEIVE, x.done, NULL, &v}};
      assert(go_select_timeout(cases, 1, WAIT_MS).selected_case == 0 && v == &x);
      uint64_t drained = x.after.drained - x.before.drained;
      assert(x.after.sent - x.before.sent == DRAIN_BURST && drained >= DRAIN_BURST - 1);
      for (unsigned i = 0; i < DRAIN_BURST; ++i) { m = host_read(&b, got, sizeof got); assert(m == 120 && !memcmp(got + 8, a.our, 16)); }
      n = udp(a.our, b.our, 100, 4000, frame); errno = 0; assert(fipsd_ipv6_pipe_send(a.pipe, frame, n) == -1 && errno == EPIPE);
      printf("drain on stop: %llu of %u queued packets carried by the stop\n", (unsigned long long)drained, DRAIN_BURST);
      go_channel_unref(x.done); }
    assert(fipsd_ipv6_shim_start(a.shim, rt) == 0);
    n = echo(a.our, b.our, 128, frame); host_write(&a, frame, n);
    m = host_read(&b, got, sizeof got); assert(m == n && !memcmp(got, frame, n));
    { fipsd_ipv6_shim_counters ca = fipsd_ipv6_shim_counters_read(a.shim);
      assert(ca.send_refused == 0 && fipsd_ipv6_pipe_counters_read(b.pipe).host_drops == 0); }
    /* 9. Graceful drain: the shims stop in their drain hooks, ahead of the
     *    nodes; nothing is left running and both pipes refuse sends. */
    fipsd_runtime_drain(rt); assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    n = udp(b.our, a.our, 100, 4000, frame); errno = 0; assert(fipsd_ipv6_pipe_send(b.pipe, frame, n) == -1 && errno == EPIPE);
    drain_notices(&a); drain_notices(&b);
    fipsd_runtime_destroy(rt);
    for (tn *x = &a; x; x = x == &a ? &b : NULL) {
        fipsd_ipv6_shim_destroy(x->shim); fipsd_ipv6_pipe_destroy(x->pipe); fipsd_node_destroy(x->node); fipsd_node_handlers_destroy(x->h);
        fipsd_loopback_transport_destroy(x->transport); go_swap_free(x->configs); go_channel_unref(x->pass);
    }
    fipsd_loopback_network_destroy(net);
    puts("two nodes over packet pipes: ping across, hairpin/unreachable, PTB 1280, two-fragment path, SYN clamps out and in, host drops, drain on stop, restart, graceful drain: ok");
    return 0;
}
