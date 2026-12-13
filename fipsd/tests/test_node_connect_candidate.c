#include "node_test.h"
#include "node/handlers/internal.h"

static const char *yaml_a =
    "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true}, control: {enabled: false}, path: {enabled: false}}";
static const char *yaml_b =
    "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222', persistent: true}, control: {enabled: false}, path: {enabled: false}}";

static struct {
    handlers *holder;
    const test_node *peer;
    fips_transport_addr alternate;
    fips_instant established;
    bool capable, candidate, probing, requested;
    uint32_t capability_probes;
} seen;

/* Run on the holder's dispatcher. The barrier reply orders these reads of
 * the candidate table before the test inspects the result. */
static void inspect(void *unused, handlers *h, const char *name)
{
    (void)unused;
    if (h != seen.holder || strcmp(name, "path_show")) return;
    peer_rec *rec = hs_rec_find(h, &seen.peer->identity.node_addr);
    assert(rec && fips_transport_addr_equal(&fipsd_active_peer_info(rec->peer)->addr, seen.peer->addr));
    if (!seen.established.ops) seen.established = rec->established_at;
    else assert(seen.established.ops->compare(seen.established, rec->established_at) == 0);
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i) assert(!h->legs[i].used);
    if (!rec->path_live) return;
    const fips_path_bundle *path = rec->path;
    fips_transport_id id = {1};
    size_t slot = fips_path_candidates_find(&path->table, id, &seen.alternate);
    fips_path_match match = fips_path_set_classify(&path->set, id, &seen.alternate);
    seen.capable = path->capable;
    seen.candidate = slot != FIPS_PATH_NONE;
    seen.requested = seen.candidate && fips_path_sources_has(path->table.slots[slot].sources, FIPS_PATH_Request);
    seen.probing = match.kind != FIPS_PATH_MatchNone && match.state == FIPS_PATH_Probing;
    seen.capability_probes = path->record.sent;
}

static bool capable(const fipsd_control_snapshot *snapshot, const void *unused)
{ (void)snapshot; (void)unused; return seen.capable; }

static void connect_at(test_node *a, const test_node *b, const char *address, const char *detail)
{
    char npub[FIPS_NIP19_CAPACITY];
    assert(fips_peer_identity_npub(&b->identity, npub, sizeof npub) == FIPS_IDENTITY_OK);
    json_t *params = json_pack("{s:s,s:s,s:s}", "npub", npub, "address", address, "transport", "loopback");
    assert(params);
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    fipsd_control_request_context rc = {
        .deadline_ns = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec + NT_WAIT_MS * UINT64_C(1000000)};
    fipsd_control_provider provider = fipsd_node_handlers_provider(a->h);
    json_t *reply = provider.command(provider.user, "connect", params, &rc);
    json_decref(params);
    json_t *expected = fipsd_control_ok(json_pack("{s:s,s:s,s:s,s:b,s:s}",
        "npub", npub, "address", address, "transport", "loopback", "refreshed", false, "detail", detail));
    assert(reply && expected && json_equal(reply, expected));
    json_decref(reply); json_decref(expected);
    assert(nt_barrier(a, nt_ms() + NT_WAIT_MS));
}

static void run(bool enabled, bool remote_enabled)
{
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg);
    rcfg.workers = 2; rcfg.handle_signals = false; rcfg.grace_ms = 20000;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    fipsd_loopback_network *net = fipsd_loopback_network_create(); assert(net);
    fipsd_node_handlers_config cfg; fipsd_node_handlers_config_default(&cfg);
    cfg.peer_capacity = 4; cfg.tree_peer_capacity = 4; cfg.session_capacity = 4;
    cfg.cache_entries = 64; cfg.notice_capacity = 256;
    test_node a, b;
    cfg.path_enabled = enabled;
    assert(nt_init(&a, net, "A", "loop:a", yaml_a, &cfg, 1));
    cfg.path_enabled = remote_enabled;
    assert(nt_init(&b, net, "B", "loop:b", yaml_b, &cfg, 1));
    memset(&seen, 0, sizeof seen);
    seen.holder = (handlers *)a.h; seen.peer = &b;
    assert(fipsd_transport_parse_address(a.transport, "loop:alternate", &seen.alternate) == FIPS_OK);
    fipsd_test_control_hook = inspect;
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0);
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(b.node)) == 0);
    nt_watch_publications();
    assert(fipsd_runtime_start(rt) == 0);
    nt_identity(&a); nt_identity(&b);
    assert(fipsd_node_handlers_connect(a.h, &b.identity, (fips_transport_id){1}, b.addr) == 0);
    fipsd_node_notice *e = nt_await(&a, FIPSD_NOTICE_LINK_UP, &b.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    e = nt_await(&b, FIPSD_NOTICE_LINK_UP, &a.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    assert(nt_barrier(&a, nt_ms() + NT_WAIT_MS));
    assert(!seen.capable && !seen.candidate && !seen.capability_probes);
    if (remote_enabled) {
        /* Offer a different candidate, then wait for B's authenticated
         * capability reply before asking to hold the test address. */
        connect_at(&a, &b, "loop:seed", "peer live, not dialled");
        assert(nt_await_converged(&a, capable, NULL, nt_ms() + NT_WAIT_MS));
        connect_at(&a, &b, "loop:alternate", "peer live, address held as a path candidate");
        assert(seen.capable && seen.requested && seen.probing);
        connect_at(&a, &b, "loop:alternate", "peer live, not dialled");
        assert(seen.capable && seen.requested && seen.probing);
    } else {
        connect_at(&a, &b, "loop:alternate", "peer live, not dialled");
        assert(!seen.capable && !seen.probing && seen.candidate == enabled && seen.requested == enabled);
        assert((seen.capability_probes > 0) == enabled);
    }
    fipsd_runtime_shutdown(rt);
    assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    fipsd_test_control_hook = NULL;
    nt_drain(&a); nt_drain(&b);
    nt_print_trace("control connect to live peers");
    nt_unwatch_publications();
    fipsd_runtime_destroy(rt);
    nt_destroy(&a); nt_destroy(&b);
    fipsd_loopback_network_destroy(net);
}

int main(void)
{
    run(true, true);
    run(true, false);
    run(false, false);
    puts("control connect: new and known paths, unknown capability, and multipath disabled: ok");
    return 0;
}
