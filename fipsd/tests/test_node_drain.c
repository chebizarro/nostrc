/* Graceful drain over real handlers (nostrc-qtpj9.9, upstream 6e44e88b
 * Node::enter_drain + the receive loop's bounded drain arm): a drain publishes
 * DRAINING, sends the one shutdown Disconnect to every peer while the node
 * still serves, and closes its window as soon as the peer table is empty,
 * long before node.drain_timeout_secs; teardown follows the runtime's
 * cancellation. A drain with no peer closes at once. */
#include "node_test.h"
#include "node/lifecycle/drain.h"
#include "node/handlers/internal.h"

static const char *yaml_a =
    "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true},"
    " control: {enabled: false}, drain_timeout_secs: 60}";
static const char *yaml_b =
    "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222', persistent: true}, control: {enabled: false}}";

static test_node a, b;
static _Atomic int drains;
static size_t drained_peers;
static void observed_drain(void *user, const fips_node_addr *peers, size_t count)
{
    GoRefPtr st = fipsd_node_status_load(fipsd_node_status_slot(a.node));
    assert(((fipsd_node_status *)st.ptr)->state == FIPSD_NODE_DRAINING); /* published before the fan-out */
    go_refptr_release(&st);
    drained_peers = count; ++drains;
    fipsd_lifecycle_drain_via_handlers(user, peers, count);
}
static void with_drain(fipsd_node_options *o) { o->drain = observed_drain; }
static void run(bool linked)
{
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg); rcfg.workers = 2; rcfg.handle_signals = false; rcfg.grace_ms = 20000;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    fipsd_loopback_network *net = fipsd_loopback_network_create(); assert(net);
    fipsd_node_handlers_config hcfg; fipsd_node_handlers_config_default(&hcfg);
    hcfg.peer_capacity = 4; hcfg.tree_peer_capacity = 4; hcfg.session_capacity = 4; hcfg.cache_entries = 64;
    hcfg.notice_capacity = 256; hcfg.tick_ms = 200; hcfg.link_dead_timeout_ms = 60000;
    assert(nt_init_with_options(&a, net, "A", "loop:a", yaml_a, &hcfg, 1, with_drain));
    assert(nt_init(&b, net, "B", "loop:b", yaml_b, &hcfg, 1));
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0);
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(b.node)) == 0);
    assert(fipsd_runtime_start(rt) == 0);
    nt_identity(&a); nt_identity(&b);
    if (linked) {
        assert(fipsd_node_handlers_connect(a.h, &b.identity, (fips_transport_id){1}, b.addr) == 0);
        fipsd_node_notice *e = nt_await(&a, FIPSD_NOTICE_LINK_UP, &b.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
        e = nt_await(&b, FIPSD_NOTICE_LINK_UP, &a.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    }
    drains = 0; drained_peers = 0;
    uint64_t t0 = nt_ms();
    fipsd_runtime_drain(rt);
    if (linked) {
        /* The Disconnect, not the 60 s link-dead timeout, ends B's link. */
        fipsd_node_notice *e = nt_await(&b, FIPSD_NOTICE_LINK_DOWN, &a.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    }
    assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    uint64_t elapsed = nt_ms() - t0;
    /* The window closed on an empty table, not at its 60 s bound. */
    assert(elapsed < 30000);
    assert(drains == 1 && drained_peers == (linked ? 1u : 0u));
    GoRefPtr st = fipsd_node_status_load(fipsd_node_status_slot(a.node));
    assert(((fipsd_node_status *)st.ptr)->state == FIPSD_NODE_STOPPED);
    go_refptr_release(&st);
    printf("drain %s: %llu ms\n", linked ? "with a peer" : "without peers", (unsigned long long)elapsed);
    nt_print_trace(linked ? "drain with a peer" : "drain without peers");
    nt_drain(&a); nt_drain(&b);
    fipsd_runtime_destroy(rt);
    nt_destroy(&a); nt_destroy(&b);
    fipsd_loopback_network_destroy(net);
}

/* A scheduled configured-peer retry never fires in the drain window
 * (nostrc-qtpj9.8): the peering gate follows the published state, so the
 * retry slot run while DRAINING clears the schedule instead of dialling, and
 * the reflexes stop scheduling. A is configured with an auto-connect peer at
 * an address nobody serves; its retry is seen firing while READY first. */
static fips_node_addr unserved;
static uint64_t failed_at_drain;
static void retry_drain(void *user, const fips_node_addr *peers, size_t count)
{
    handlers *h = user;
    GoRefPtr st = fipsd_node_status_load(fipsd_node_status_slot(a.node));
    assert(((fipsd_node_status *)st.ptr)->state == FIPSD_NODE_DRAINING);
    go_refptr_release(&st);
    const fipsd_peering_retry *e = fipsd_peering_find(&h->peering.core, &unserved);
    assert(e && e->configured && e->reconnect && e->count >= 2); /* still scheduled at drain entry */
    failed_at_drain = h->counters.hs_failed;
    /* Run the retry slot well past the entry's due time, inside the window. */
    hs_peering_poll(h, fips_deadline(hs_now(h), fips_duration_from_millis(3600000)));
    assert(!fipsd_peering_pending(&h->peering.core));
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i) assert(!h->legs[i].used);
    hs_peering_dial_failed(h, &unserved, NULL); /* a reflex is a no-op once draining */
    hs_peering_removed(h, &unserved, FIPS_SETTLE_WHY_DEAD, false);
    assert(!fipsd_peering_pending(&h->peering.core));
    assert(!hs_peering_next(h, hs_now(h)).ops);
    ++drains;
    fipsd_lifecycle_drain_via_handlers(user, peers, count);
}
static void with_retry_drain(fipsd_node_options *o) { o->drain = retry_drain; }
static void run_retry(void)
{
    uint8_t secret[32]; memset(secret, 0x33, sizeof secret);
    fips_secp *secp = NULL; fips_identity *id = NULL; fips_peer_identity peer;
    assert(fips_identity_init_secp(fipsd_host_os_entropy(), &secp) == FIPS_IDENTITY_OK);
    assert(fips_identity_from_secret_bytes(secp, fipsd_host_os_entropy(), secret, &id) == FIPS_IDENTITY_OK);
    fips_xonly_pubkey key = fips_identity_pubkey(id);
    assert(fips_peer_identity_from_pubkey(secp, &key, &peer) == FIPS_IDENTITY_OK);
    char npub[FIPS_NIP19_CAPACITY], yaml[1024];
    assert(fips_peer_identity_npub(&peer, npub, sizeof npub) == FIPS_IDENTITY_OK);
    fips_identity_destroy(id); fips_identity_destroy_secp(secp);
    unserved = peer.node_addr;
    snprintf(yaml, sizeof yaml,
        "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true},"
        " control: {enabled: false}, drain_timeout_secs: 60, retry: {base_interval_secs: 1, max_backoff_secs: 600}}\n"
        "peers: [{npub: '%s', connect_policy: auto_connect, addresses: [{transport: loop, addr: 'loop:unserved'}]}]\n",
        npub);
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg); rcfg.workers = 2; rcfg.handle_signals = false; rcfg.grace_ms = 20000;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    fipsd_loopback_network *net = fipsd_loopback_network_create(); assert(net);
    fipsd_node_handlers_config hcfg; fipsd_node_handlers_config_default(&hcfg);
    hcfg.peer_capacity = 4; hcfg.tree_peer_capacity = 4; hcfg.session_capacity = 4; hcfg.cache_entries = 64;
    hcfg.notice_capacity = 256; hcfg.tick_ms = 200; hcfg.link_dead_timeout_ms = 60000;
    hcfg.timing.handshake_timeout_ms = 400;
    assert(nt_init_with_options(&a, net, "A", "loop:a", yaml, &hcfg, 1, with_retry_drain));
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0);
    assert(fipsd_runtime_start(rt) == 0);
    nt_identity(&a);
    /* The startup floor dials the peer; its handshake times out, and the
     * scheduled retry fires while READY and times out again. */
    assert(fipsd_node_handlers_dial_configured(a.h) == 0);
    for (int round = 0; round < 2; ++round) {
        fipsd_node_notice *e = nt_await(&a, FIPSD_NOTICE_HANDSHAKE_FAILED, &unserved, NT_WAIT_MS); assert(e); free(e);
    }
    drains = 0;
    fipsd_runtime_drain(rt);
    assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    assert(drains == 1);
    assert(a.h->counters.hs_failed == failed_at_drain); /* nothing dialled after DRAINING */
    puts("drain: a configured peer's scheduled retry does not fire in the drain window");
    nt_drain(&a);
    fipsd_runtime_destroy(rt);
    nt_destroy(&a);
    fipsd_loopback_network_destroy(net);
}
int main(void)
{
    run(true); run(false);
    run_retry();
    puts("node drain: DRAINING published, one shutdown Disconnect, early close on an empty table: ok");
    return 0;
}
