/* nostrc-fz3ea: a control connect for a peer the node holds whose link is not
 * live dials the address beside that link, as upstream 6e44e88b api_connect
 * does through try_active_peer_alternative_addresses, and answers upstream's
 * {npub, address, transport, refreshed: true}. A live peer is still not
 * dialled; with a dial to the peer already under way nothing more is dialled
 * and refreshed is false. The held link survives the dial beside it.
 *
 * The link goes quiet as upstream's tests make it (test_backdate_session_
 * established): A's record of B is backdated past the heartbeat interval in
 * the connect command's own dispatcher step, so no frame can refresh it in
 * between. While the dial is in flight the loopback holds B's frames to A,
 * so the dial cannot settle before the second connect. Every wait is a
 * notice, a barrier or a converged view; nothing sleeps. */
#include "node_test.h"
#include "node/handlers/internal.h"
#include <stdatomic.h>

static const char *yaml_a =
    "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true}, control: {enabled: false}, path: {enabled: false}}";
static const char *yaml_b =
    "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222', persistent: true}, control: {enabled: false}, path: {enabled: false}}";

static struct {
    handlers *holder;
    const test_node *peer;
    const fips_transport_addr *peer_addr;
    _Atomic bool quiet, silent;
    bool held, beside;
    size_t legs;
    fips_transport_addr leg_addr;
} seen;

/* Runs on A's dispatcher at the start of the command named. */
static void hook(void *unused, handlers *h, const char *name)
{
    (void)unused;
    if (h != seen.holder) return;
    peer_rec *rec = hs_rec_find(h, &seen.peer->identity.node_addr);
    if (!strcmp(name, "connect") && atomic_exchange(&seen.quiet, false)) {
        assert(rec);
        uint64_t stale_after = h->cfg.timing.heartbeat_ms > 1000 ? h->cfg.timing.heartbeat_ms : 1000;
        fips_instant now = hs_now(h), before;
        assert(now.ops->checked_sub(now, fips_duration_from_millis(stale_after + 1000), &before) == FIPS_OK);
        rec->last_heard = before; rec->established_at = before;
    }
    if (strcmp(name, "path_show")) return;
    seen.held = rec != NULL; seen.legs = 0; seen.beside = false;
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i) {
        const pending_leg *leg = &h->legs[i];
        if (!leg->used || memcmp(leg->expected.node_addr.bytes, seen.peer->identity.node_addr.bytes, 16)) continue;
        ++seen.legs; seen.beside = leg->beside; seen.leg_addr = leg->addr;
    }
}
/* B's frames to A, held back while `silent`. */
static bool filter(void *user, const fips_transport_addr *from, const fips_transport_addr *to, const uint8_t *bytes, size_t len)
{
    (void)user; (void)to; (void)bytes; (void)len;
    return !atomic_load(&seen.silent) || !fips_transport_addr_equal(from, seen.peer_addr);
}

static void connect_to(test_node *a, const test_node *b, const char *address, json_t *want)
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
    json_object_set_new(want, "npub", json_string(npub));
    json_t *expected = fipsd_control_ok(want);
    char *got = json_dumps(reply, JSON_SORT_KEYS | JSON_COMPACT);
    printf("connect %s: %s\n", address, got ? got : "(null)"); fflush(stdout); free(got);
    assert(reply && expected && json_equal(reply, expected));
    json_decref(reply); json_decref(expected);
    assert(nt_barrier(a, nt_ms() + NT_WAIT_MS));
}

int main(void)
{
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg);
    rcfg.workers = 2; rcfg.handle_signals = false; rcfg.grace_ms = 20000;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    fipsd_loopback_network *net = fipsd_loopback_network_create(); assert(net);
    fipsd_node_handlers_config cfg; fipsd_node_handlers_config_default(&cfg);
    cfg.peer_capacity = 4; cfg.tree_peer_capacity = 4; cfg.session_capacity = 4;
    cfg.cache_entries = 64; cfg.notice_capacity = 256;
    /* B refuses the dial beside while it still hears A; the leg then ends
     * at its handshake deadline, kept short here. */
    cfg.timing.handshake_timeout_ms = 5000;
    test_node a, b;
    assert(nt_init(&a, net, "A", "loop:a", yaml_a, &cfg, 1));
    assert(nt_init(&b, net, "B", "loop:b", yaml_b, &cfg, 1));
    memset(&seen, 0, sizeof seen);
    seen.holder = (handlers *)a.h; seen.peer = &b; seen.peer_addr = fipsd_loopback_transport_address(b.transport);
    fipsd_loopback_network_set_filter(net, filter, NULL);
    fipsd_test_control_hook = hook;
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0);
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(b.node)) == 0);
    nt_watch_publications();
    assert(fipsd_runtime_start(rt) == 0);
    nt_identity(&a); nt_identity(&b);
    assert(fipsd_node_handlers_connect(a.h, &b.identity, (fips_transport_id){1}, b.addr) == 0);
    fipsd_node_notice *e = nt_await(&a, FIPSD_NOTICE_LINK_UP, &b.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    e = nt_await(&b, FIPSD_NOTICE_LINK_UP, &a.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    test_node *root = memcmp(a.identity.node_addr.bytes, b.identity.node_addr.bytes, 16) < 0 ? &a : &b;
    for (test_node *n = &a; n; n = n == &a ? &b : NULL) {
        nt_pair_state want = {.root = root, .is_root = n == root};
        assert(nt_await_converged(n, nt_pair_converged, &want, nt_ms() + NT_WAIT_MS));
    }

    /* Live: not dialled. */
    connect_to(&a, &b, "loop:b", json_pack("{s:s,s:s,s:b,s:s}", "address", "loop:b", "transport", "loopback",
        "refreshed", false, "detail", "peer live, not dialled"));
    assert(seen.held && !seen.legs);

    /* Quiet: dialled beside the held link. Its only candidate is the link's
     * own address, which upstream dials when no other differs. */
    atomic_store(&seen.silent, true);
    atomic_store(&seen.quiet, true);
    connect_to(&a, &b, "loop:b", json_pack("{s:s,s:s,s:b}", "address", "loop:b", "transport", "loopback", "refreshed", true));
    assert(seen.held && seen.legs == 1 && seen.beside && fips_transport_addr_equal(&seen.leg_addr, b.addr));

    /* Quiet again, with that dial under way: nothing more is dialled. */
    atomic_store(&seen.quiet, true);
    connect_to(&a, &b, "loop:b", json_pack("{s:s,s:s,s:b}", "address", "loop:b", "transport", "loopback", "refreshed", false));
    assert(seen.held && seen.legs == 1);

    /* The dial settles (B answers it, or refuses it while it hears A, and it
     * reaches its deadline); the link it was dialled beside carries on. */
    atomic_store(&seen.silent, false);
    size_t none = 0;
    assert(nt_await_converged(&a, nt_leg_count, &none, nt_ms() + NT_WAIT_MS));
    for (test_node *n = &a; n; n = n == &a ? &b : NULL) {
        size_t one = 1;
        assert(nt_await_converged(n, nt_peer_count, &one, nt_ms() + NT_WAIT_MS));
    }
    static const uint8_t hello[] = "after the dial beside";
    assert(fipsd_node_handlers_send(a.h, &b.identity.node_addr, 1000, 2000, hello, sizeof hello) == 0);
    for (;;) {
        e = nt_await(&b, FIPSD_NOTICE_DATAGRAM, &a.identity.node_addr, NT_WAIT_MS); assert(e);
        bool got = e->len == sizeof hello && !memcmp(e->payload, hello, sizeof hello); free(e);
        if (got) break;
    }

    fipsd_runtime_shutdown(rt);
    assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    fipsd_test_control_hook = NULL;
    nt_drain(&a); nt_drain(&b);
    nt_print_trace("control connect to a held peer");
    nt_unwatch_publications();
    fipsd_runtime_destroy(rt);
    nt_destroy(&a); nt_destroy(&b);
    fipsd_loopback_network_destroy(net);
    puts("control connect: a quiet held peer is dialled beside its link (refreshed), a live one and one being dialled are not: ok");
    return 0;
}
