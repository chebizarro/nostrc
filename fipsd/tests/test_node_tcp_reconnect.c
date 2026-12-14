/* nostrc-qi3vl: an operator `connect` at once after a `disconnect` links over
 * TCP every time, as upstream 6e44e88b, whose close_connection_async takes the
 * closed connection out of the pool before its writer drains. The closed
 * connection here still drains its writer when the next dial asks the
 * transport for a connection to the same address; that dial must not be
 * refused while it drains (HANDSHAKE_FAILED at once), nor may the old
 * connection's end take the new link down. Each round is a control connect,
 * both links up, a control disconnect and, with no wait, the next connect.
 * Every wait is a notice or a converged view; nothing sleeps. */
#include "node_test.h"

#define ROUNDS 6

static const char *yaml_a =
    "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true}, control: {enabled: false}}";
static const char *yaml_b =
    "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222', persistent: true}, control: {enabled: false}}";

static json_t *command(test_node *n, const char *name, json_t *params)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    fipsd_control_request_context rc = {
        .deadline_ns = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec + NT_WAIT_MS * UINT64_C(1000000)};
    fipsd_control_provider provider = fipsd_node_handlers_provider(n->h);
    json_t *reply = provider.command(provider.user, name, params, &rc);
    json_decref(params);
    assert(reply);
    const char *status = json_string_value(json_object_get(reply, "status"));
    if (!status || strcmp(status, "ok")) {
        char *text = json_dumps(reply, JSON_COMPACT);
        fprintf(stderr, "%s: %s\n", name, text ? text : "(null)"); free(text);
        abort();
    }
    return reply;
}
/* The dial's outcome on `n`: its LINK_UP, never a HANDSHAKE_FAILED first. */
static void linked(test_node *n, const fips_node_addr *peer, int round)
{
    GoChannel *c = fipsd_node_handlers_notices(n->h);
    for (;;) {
        void *value = NULL;
        GoSelectCase cases[] = {{GO_SELECT_RECEIVE, c, NULL, &value}};
        GoSelectResult r = go_select_timeout(cases, 1, NT_WAIT_MS);
        assert(r.selected_case == 0 && value);
        fipsd_node_notice *e = value;
        nt_record(n, e);
        bool ours = !memcmp(peer->bytes, e->peer.bytes, 16);
        bool up = ours && e->kind == FIPSD_NOTICE_LINK_UP, failed = ours && e->kind == FIPSD_NOTICE_HANDSHAKE_FAILED;
        free(e);
        if (failed) {
            fprintf(stderr, "round %d: %s's dial failed while the closed connection drained\n", round, n->name);
            nt_print_trace("tcp reconnect"); abort();
        }
        if (up) return;
    }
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
    nt_watch_publications();
    assert(fipsd_runtime_start(rt) == 0);
    for (test_node *n = &a; n; n = n == &a ? &b : NULL) {
        void *value = NULL;
        GoSelectCase bound = {GO_SELECT_RECEIVE, nt_socket_bound(n->transport), NULL, &value};
        GoSelectResult result = go_select_timeout(&bound, 1, NT_WAIT_MS);
        assert(result.selected_case == 0 && value);
        assert(nt_socket_address(n->transport, &n->udp_addr));
    }
    nt_identity(&a); nt_identity(&b);
    char npub[FIPS_NIP19_CAPACITY], address[FIPS_TRANSPORT_ADDR_CAPACITY + 1];
    assert(fips_peer_identity_npub(&b.identity, npub, sizeof npub) == FIPS_IDENTITY_OK);
    snprintf(address, sizeof address, "%.*s", (int)b.udp_addr.len, (const char *)b.udp_addr.bytes);

    for (int round = 0; round < ROUNDS; ++round) {
        json_decref(command(&a, "connect", json_pack("{s:s,s:s,s:s}", "npub", npub, "address", address, "transport", "tcp")));
        linked(&a, &b.identity.node_addr, round);
        linked(&b, &a.identity.node_addr, round);
        json_decref(command(&a, "disconnect", json_pack("{s:s}", "npub", npub)));
        fipsd_node_notice *e = nt_await(&a, FIPSD_NOTICE_LINK_DOWN, &b.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
        printf("round %d: linked, disconnected\n", round); fflush(stdout);
    }
    /* The last round's link stands on both sides. */
    json_decref(command(&a, "connect", json_pack("{s:s,s:s,s:s}", "npub", npub, "address", address, "transport", "tcp")));
    linked(&a, &b.identity.node_addr, ROUNDS);
    linked(&b, &a.identity.node_addr, ROUNDS);
    size_t one = 1;
    assert(nt_await_converged(&a, nt_peer_count, &one, nt_ms() + NT_WAIT_MS));
    assert(nt_await_converged(&b, nt_peer_count, &one, nt_ms() + NT_WAIT_MS));

    fipsd_runtime_shutdown(rt);
    assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    nt_drain(&a); nt_drain(&b);
    nt_print_trace("tcp reconnect");
    nt_unwatch_publications();
    fipsd_runtime_destroy(rt);
    nt_destroy(&a); nt_destroy(&b);
    puts("tcp reconnect: a connect right after each disconnect linked: ok");
    return 0;
}
