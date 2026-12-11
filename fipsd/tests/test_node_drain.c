/* Graceful drain over real handlers (nostrc-qtpj9.9, upstream 6e44e88b
 * Node::enter_drain + the receive loop's bounded drain arm): a drain publishes
 * DRAINING, sends the one shutdown Disconnect to every peer while the node
 * still serves, and closes its window as soon as the peer table is empty,
 * long before node.drain_timeout_secs; teardown follows the runtime's
 * cancellation. A drain with no peer closes at once. */
#include "node_test.h"
#include "node/lifecycle/drain.h"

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
int main(void)
{
    run(true); run(false);
    puts("node drain: DRAINING published, one shutdown Disconnect, early close on an empty table: ok");
    return 0;
}
