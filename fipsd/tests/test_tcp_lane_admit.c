/* A datagram the TCP data lane would refuse is refused before it takes an FSP
 * session counter or an FMP link counter (6d3fd6bad, nostrc-3ski6). Without
 * that admission, saturation sealed nearly every datagram twice only for the
 * lane to discard it, and the dispatcher and crypto workers it starved could
 * no longer deliver rekey evidence in time.
 *
 * Deterministic: the data lane's verdict is a test gate around the real TCP
 * ops, installed before the runtime starts and toggled only on A's dispatcher,
 * inside the control hook, where the refused sends run with no other work
 * interleaved. Delivery of the next, admitted datagram proves nothing was
 * desynchronised by the refusals. */
#include "node_test.h"
#include "node/handlers/internal.h"
#include <stdatomic.h>

static const char *yaml_a =
    "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true}, control: {enabled: false}}";
static const char *yaml_b =
    "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222', persistent: true}, control: {enabled: false}}";

enum { REFUSED = 16, PORT = 2000 };

/* The gate: the real ops, with the data lane refusing while `refuse` holds.
 * send_lane agrees with admission, so a frame a worker sealed earlier meets
 * the same full lane. */
static const fipsd_transport_ops *real_ops;
static fipsd_transport_ops gated_ops;
static _Atomic bool refuse;
static int gate_admit(fipsd_transport *t, fipsd_transport_lane lane, const fips_transport_addr *to)
{
    if (lane == FIPSD_TRANSPORT_LANE_DATA && atomic_load(&refuse)) return -1;
    return real_ops->lane_admit ? real_ops->lane_admit(t, lane, to) : 0;
}
static int gate_send_lane(fipsd_transport *t, fipsd_transport_lane lane, const fips_transport_addr *to,
    const uint8_t *bytes, size_t n)
{
    if (lane == FIPSD_TRANSPORT_LANE_DATA && atomic_load(&refuse)) return -1;
    return real_ops->send_lane ? real_ops->send_lane(t, lane, to, bytes, n) : real_ops->send(t, to, bytes, n);
}

static uint64_t send_counter(const fips_rekey *m)
{
    const fips_noise_session *ns = fips_rekey_keys(m, FIPS_REKEY_Current);
    assert(ns);
    return fips_noise_session_current_send_counter(ns);
}

static handlers *gated_node;
static fips_node_addr peer_addr;
static _Atomic bool checked;
static uint8_t marked[64];
/* Runs on A's dispatcher at its next control command. */
static void check_on_dispatcher(void *unused, handlers *h, const char *name)
{
    (void)unused;
    if (h != gated_node || strcmp(name, "path_show") || atomic_load(&checked)) return;
    fips_session_entry *entry = fips_session_table_by_peer(&h->sessions, peer_addr);
    assert(entry && hs_session_ext(h, entry)->established);
    peer_rec *rec = hs_rec_find(h, &peer_addr);
    assert(rec);
    const fips_rekey *link = fipsd_active_peer_link_machine(rec->peer);
    assert(link);
    uint64_t session0 = send_counter(&entry->machine), link0 = send_counter(link);
    uint64_t failed0 = h->counters.send_failed;

    atomic_store(&refuse, true);
    uint8_t payload[64] = {0};
    size_t accepted = 0;
    for (size_t i = 0; i < REFUSED; ++i)
        accepted += hs_session_send(h, &peer_addr, PORT, PORT, payload, sizeof payload);
    const uint8_t heartbeat = FIPS_LINK_Heartbeat;
    accepted += hs_link_send(h, rec, &heartbeat, 1);
    /* Refused at admission: no session or link counter is taken. Both are
     * reserved only on this dispatcher, so nothing else moves them here. */
    printf("refusing data lane, %d datagrams and a heartbeat (%zu accepted): session counter %llu -> %llu, "
        "link counter %llu -> %llu, send_failed +%llu\n", REFUSED, accepted,
        (unsigned long long)session0, (unsigned long long)send_counter(&entry->machine),
        (unsigned long long)link0, (unsigned long long)send_counter(link),
        (unsigned long long)(h->counters.send_failed - failed0));
    fflush(stdout);
    assert(accepted == 0);
    assert(send_counter(&entry->machine) == session0);
    assert(send_counter(link) == link0);
    assert(h->counters.send_failed == failed0 + REFUSED + 1);

    atomic_store(&refuse, false);
    assert(hs_session_send(h, &peer_addr, PORT, PORT, marked, sizeof marked));
    assert(send_counter(&entry->machine) == session0 + 1);
    atomic_store(&checked, true);
}

int main(void)
{
    nt_watch_publications();
    (void)fipsd_test_tmpdir(NULL);
    memset(marked, 0xA5, sizeof marked);
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg); rcfg.workers = 2; rcfg.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    fipsd_node_handlers_config hcfg; fipsd_node_handlers_config_default(&hcfg);
    hcfg.peer_capacity = 4; hcfg.tree_peer_capacity = 4; hcfg.session_capacity = 4; hcfg.cache_entries = 64;
    hcfg.notice_capacity = 256; hcfg.tick_ms = 200; hcfg.tree_announce_min_interval_ms = 100; hcfg.bloom_debounce_ms = 100;
    test_node a, b;
    assert(nt_init(&a, NULL, "A", NULL, yaml_a, &hcfg, 1));
    assert(nt_init(&b, NULL, "B", NULL, yaml_b, &hcfg, 1));
    GoChannel *sink = go_channel_create(8); assert(sink);
    fipsd_node_handlers_set_native_sink(b.h, sink);
    /* Before start: worker threads read the ops pointer once running. */
    real_ops = a.transport->ops; gated_ops = *real_ops;
    gated_ops.lane_admit = gate_admit; gated_ops.send_lane = gate_send_lane;
    a.transport->ops = &gated_ops;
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
    assert(fipsd_node_handlers_connect(a.h, &b.identity, (fips_transport_id){1}, b.addr) == 0);
    fipsd_node_notice *e = nt_await(&a, FIPSD_NOTICE_LINK_UP, &b.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    e = nt_await(&b, FIPSD_NOTICE_LINK_UP, &a.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    test_node *root = memcmp(a.identity.node_addr.bytes, b.identity.node_addr.bytes, 16) < 0 ? &a : &b;
    for (test_node *n = &a; n; n = n == &a ? &b : NULL) {
        nt_pair_state want = {.root = root, .is_root = n == root};
        assert(nt_await_converged(n, nt_pair_converged, &want, nt_ms() + NT_WAIT_MS));
    }
    uint8_t first[64] = {0};
    assert(fipsd_node_handlers_send(a.h, &b.identity.node_addr, PORT, PORT, first, sizeof first) == 0);
    e = nt_await(&a, FIPSD_NOTICE_SESSION_UP, &b.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    e = nt_await(&b, FIPSD_NOTICE_SESSION_UP, &a.identity.node_addr, NT_WAIT_MS); assert(e); free(e);

    gated_node = a.h; peer_addr = b.identity.node_addr;
    fipsd_test_control_hook = check_on_dispatcher;
    assert(nt_barrier(&a, nt_ms() + NT_WAIT_MS));
    assert(atomic_load(&checked));
    fipsd_test_control_hook = NULL;

    /* The admitted datagram after the refusals arrives: nothing desynchronised. */
    bool delivered = false;
    while (!delivered) {
        void *value = NULL;
        GoSelectCase c = {GO_SELECT_RECEIVE, sink, NULL, &value};
        GoSelectResult result = go_select_timeout(&c, 1, NT_WAIT_MS);
        assert(result.selected_case == 0 && value);
        fipsd_node_notice *n = value;
        assert(n->kind == FIPSD_NOTICE_DATAGRAM);
        delivered = n->len == sizeof marked && !memcmp(n->payload, marked, sizeof marked);
        fipsd_node_notice_free(n);
    }

    assert(fipsd_node_handlers_disconnect(a.h, &b.identity.node_addr) == 0);
    e = nt_await(&a, FIPSD_NOTICE_LINK_DOWN, &b.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    e = nt_await(&b, FIPSD_NOTICE_LINK_DOWN, &a.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    fipsd_runtime_shutdown(rt);
    assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    nt_drain(&a); nt_drain(&b);
    nt_print_trace("TCP data lane refusing before the seal");
    fipsd_runtime_destroy(rt);
    fipsd_node_handlers_set_native_sink(b.h, NULL);
    void *value = NULL;
    while (go_channel_try_receive(sink, &value) == 0) fipsd_node_notice_free(value);
    go_channel_free(sink);
    a.transport->ops = real_ops;
    nt_destroy(&a); nt_destroy(&b);
    nt_unwatch_publications();
    puts("tcp lane admission: refused datagrams take no session or link counter; next datagram delivered: ok");
    return 0;
}
