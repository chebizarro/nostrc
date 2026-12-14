/* nostrc-zx71h: a notified removal's Disconnect reaches the peer over TCP
 * before the node closes the connection, so the peer forgets this node at
 * once, as a Disconnect, with the sender's reason (upstream 6e44e88b
 * tcp::api_disconnect_delivers_the_disconnect_before_closing). Without it
 * the peer only sees the connection close, and LINK_DOWN says the carrier
 * was lost (LinkDead, TransportFailure).
 *
 * Both operator removals: the control `disconnect` (upstream api_disconnect,
 * reason ConfigurationChange) on A's outbound connection, then, after B
 * dials A, the drain's per-peer disconnect (reason Shutdown) on A's inbound
 * one. B dials, not A: A's closed connection to B's address may still be
 * draining its writer, and until it ends the transport refuses a new one to
 * that address (nostrc-qi3vl). Every wait is a notice; nothing sleeps. */
#include "node_test.h"
#include "node/handlers/internal.h"

static const char *yaml_a =
    "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true}, control: {enabled: false}}";
static const char *yaml_b =
    "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222', persistent: true}, control: {enabled: false}}";

/* `a` dials `b`. */
static void link_up(test_node *a, test_node *b)
{
    assert(fipsd_node_handlers_connect(a->h, &b->identity, (fips_transport_id){1}, b->addr) == 0);
    fipsd_node_notice *e = nt_await(a, FIPSD_NOTICE_LINK_UP, &b->identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    e = nt_await(b, FIPSD_NOTICE_LINK_UP, &a->identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    test_node *root = memcmp(a->identity.node_addr.bytes, b->identity.node_addr.bytes, 16) < 0 ? a : b;
    for (test_node *n = a; n; n = n == a ? b : NULL) {
        nt_pair_state want = {.root = root, .is_root = n == root};
        assert(nt_await_converged(n, nt_pair_converged, &want, nt_ms() + NT_WAIT_MS));
    }
}
/* A's LINK_DOWN is its own removal; B's must be the Disconnect it read. */
static void farewell_read(test_node *a, test_node *b, fips_fmp_disconnect_reason reason, const char *how)
{
    fipsd_node_notice *e = nt_await(a, FIPSD_NOTICE_LINK_DOWN, &b->identity.node_addr, NT_WAIT_MS);
    assert(e && e->depth == FIPS_REKEY_CLOSE_Disconnect && e->value == reason); free(e);
    e = nt_await(b, FIPSD_NOTICE_LINK_DOWN, &a->identity.node_addr, NT_WAIT_MS); assert(e);
    printf("%s: the peer's LINK_DOWN is close %s, reason %s\n", how,
        e->depth == FIPS_REKEY_CLOSE_Disconnect ? "Disconnect" : e->depth == FIPS_REKEY_CLOSE_LinkDead ? "LinkDead" : "other",
        fips_fmp_disconnect_reason_name((fips_fmp_disconnect_reason)e->value));
    fflush(stdout);
    assert(e->depth == FIPS_REKEY_CLOSE_Disconnect && e->value == reason);
    free(e);
}

int main(void)
{
    (void)fipsd_test_tmpdir(NULL);
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg); rcfg.workers = 2; rcfg.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    fipsd_node_handlers_config hcfg; fipsd_node_handlers_config_default(&hcfg);
    hcfg.peer_capacity = 4; hcfg.tree_peer_capacity = 4; hcfg.session_capacity = 4; hcfg.cache_entries = 64;
    hcfg.notice_capacity = 256; hcfg.tick_ms = 200; hcfg.tree_announce_min_interval_ms = 100; hcfg.bloom_debounce_ms = 100;
    test_node a, b;
    assert(nt_init(&a, NULL, "A", NULL, yaml_a, &hcfg, 1));
    assert(nt_init(&b, NULL, "B", NULL, yaml_b, &hcfg, 1));
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0);
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(b.node)) == 0);
    assert(fipsd_runtime_start(rt) == 0);
    for (test_node *n = &a; n; n = n == &a ? &b : NULL) {
        void *value = NULL;
        GoSelectCase bound = {GO_SELECT_RECEIVE, nt_socket_bound(n->transport), NULL, &value};
        GoSelectResult result = go_select_timeout(&bound, 1, NT_WAIT_MS);
        assert(result.selected_case == 0 && value);
        assert(nt_socket_address(n->transport, &n->udp_addr));
    }
    nt_identity(&a); nt_identity(&b);

    link_up(&a, &b);
    char npub[128];
    assert(fips_peer_identity_npub(&b.identity, npub, sizeof npub) == FIPS_IDENTITY_OK);
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    fipsd_control_request_context rc = {.deadline_ns = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec +
        (uint64_t)NT_WAIT_MS * 1000000u};
    json_t *params = json_pack("{s:s}", "npub", npub); assert(params);
    fipsd_control_provider provider = fipsd_node_handlers_provider(a.h);
    json_t *reply = provider.command(provider.user, "disconnect", params, &rc);
    assert(reply && !strcmp(json_string_value(json_object_get(reply, "status")), "ok"));
    json_decref(reply); json_decref(params);
    farewell_read(&a, &b, FIPS_FMP_ConfigurationChange, "control disconnect");

    link_up(&b, &a);
    assert(fipsd_node_handlers_disconnect(a.h, &b.identity.node_addr) == 0);
    farewell_read(&a, &b, FIPS_FMP_Shutdown, "drain disconnect");

    fipsd_runtime_shutdown(rt);
    assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    nt_drain(&a); nt_drain(&b);
    nt_print_trace("TCP disconnect farewell");
    fipsd_runtime_destroy(rt);
    nt_destroy(&a); nt_destroy(&b);
    puts("tcp disconnect farewell: the peer read each Disconnect, with the sender's reason, before the close: ok");
    return 0;
}
