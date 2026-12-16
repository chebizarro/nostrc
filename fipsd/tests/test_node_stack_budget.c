/* nostrc-4pg4o: the node dispatcher runs on a 256 KB fiber stack, and the
 * handshake settlement it drives (dial -> settle -> the core's stage/run, and
 * the msg1/msg2/restart installs with their removals) once used ~243 KB of it
 * under ASan+UBSan Debug: one inlining change overflowed it (nostrc-fz3ea).
 * This drives those chains on a production dispatcher with libgo's stack
 * paint on and holds the deepest the dispatcher's stack has gone to a budget,
 * so a large local or an inlined callee on the chain fails here, in every
 * build this runs in, rather than as a guard-page hang elsewhere. Where libgo
 * does not own fiber stacks (Windows) nothing is painted and the test skips;
 * fipsd's -Wframe-larger-than on the chain's sources guards frames there. */
#include "handshake_fixture.h"
#include "node_test.h"
#include <libgo/fiber.h>
#include <stdio.h>
#include <string.h>

/* Half the stack: wave 38's chain needed ~243 KB of the 256 KB under ASan
 * Debug; this one needs well under a quarter of it (see the printed peak). */
#define STACK_BUDGET_PERCENT 50u

static void dial_remote(handshake_fixture *f, void *arg)
{
    (void)arg;
    assert(hs_dial(f->h, &f->remote, (fips_transport_id){1}, fipsd_loopback_transport_address(f->client), false));
}
static void disconnect(handshake_fixture *f, void *arg)
{ (void)arg; assert(hs_disconnect(f->h, &f->remote.node_addr, FIPS_FMP_Shutdown, true)); }

/* The deepest any dispatcher's stack has been used so far, and its size. */
static size_t dispatcher_peak(size_t *stack_size)
{
    gof_info list[512];
    size_t n = gof_list(list, sizeof list / sizeof *list), peak = 0;
    *stack_size = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!list[i].name || strcmp(list[i].name, "fipsd-dispatch")) continue;
        if (list[i].stack_used > peak) peak = list[i].stack_used;
        *stack_size = list[i].stack_size;
    }
    return peak;
}
static size_t worst, worst_size;
static void measure(const char *chain)
{
    size_t size = 0, peak = dispatcher_peak(&size);
    assert(size);
    printf("%s: dispatcher stack peak %zu of %zu bytes (headroom %zu)\n", chain, peak, size, size - peak);
    if (peak > worst) { worst = peak; worst_size = size; }
}

/* This node dials the wire peer, which answers; the link comes up and the
 * operator disconnects it: hs_dial_from -> dial_open/dial_start -> settle ->
 * stage/run, then the own-msg2 install and the Disconnect removal. */
static void dial_chain(void)
{
    handshake_fixture f; hf_init(&f);
    memset(f.local.epoch, 0xd1, sizeof f.local.epoch);
    hf_call(&f, dial_remote, NULL);
    fipsd_transport_event *msg1 = hf_wire(&f, 1);
    fips_fmp_ik_msg1 token = {0};
    assert(fips_fmp_rekey_read_msg1(&f.local, msg1->bytes, msg1->size, &token));
    fips_rekey_completed done = {0};
    fips_rekey_wire msg2 = {0};
    assert(fips_fmp_rekey_profile.msg1_answer(&token, &f.local, (fips_rekey_index){41, true}, &done, &msg2));
    free(msg1); fips_fmp_rekey_msg1_clear(&token);
    hf_send(&f, f.client, msg2.bytes, msg2.len);
    hf_state s; hf_snapshot(&f, &s); assert(s.peers == 1 && s.legs == 0);
    hf_call(&f, disconnect, NULL);
    hf_snapshot(&f, &s); assert(s.peers == 0);
    measure("dial, own msg2 install, disconnect");
    fips_rekey_completed_clear(&done);
    hf_destroy(&f);
}
/* The wire peer dials the node, then restarts: its msg1 at a new epoch is
 * held beside the link and its first frame proves it, which removes the
 * incumbent and installs the candidate in one settlement. */
static void inbound_chain(void)
{
    handshake_fixture f; hf_init(&f);
    hf_start(&f, 0x42);
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len);
    hf_finish(&f); hf_heartbeat(&f);
    hf_state live; hf_snapshot(&f, &live); assert(live.peers == 1);
    hf_start(&f, 0x43);
    hf_advance(&f, 16000); /* past the 15 s heard/restart dampener */
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len);
    hf_finish(&f); hf_heartbeat(&f);
    hf_state now; hf_snapshot(&f, &now);
    assert(now.peers == 1 && now.restarts == live.restarts + 1);
    hf_call(&f, disconnect, NULL);
    measure("msg1 install, proven restart, disconnect");
    hf_destroy(&f);
}
/* nostrc-ulogl: the session send path on the dispatcher, beside a live link
 * with no session and no coordinates for the peer yet: a datagram is held
 * behind a lookup (session_send's no-entry branch), a session opens and the
 * next datagram queues on it, the tick steps it (its reachability probe and
 * the held queue's retry) and every session closes. session_send and
 * hs_session_tick each once held a whole session_ext (~33 KB) for their
 * coordinate probe. */
typedef struct session_leg { bool held, opened, queued; } session_leg;
static void session_calls(handshake_fixture *f, void *arg)
{
    session_leg *r = arg;
    uint8_t payload[1200];
    memset(payload, 0x5a, sizeof payload);
    r->held = hs_session_send(f->h, &f->remote.node_addr, 0x9000, 0x9001, payload, sizeof payload);
    r->opened = hs_session_open(f->h, &f->remote.node_addr, NULL);
    r->queued = hs_session_send(f->h, &f->remote.node_addr, 0x9000, 0x9001, payload, sizeof payload);
    hs_session_tick(f->h, hs_now(f->h));
    hs_session_close_all(f->h);
}
static void probe_teardown(handshake_fixture *f, void *arg)
{
    (void)arg;
    handlers *h = f->h;
    fips_node_addr remote = f->remote.node_addr;
    fips_tree_coordinate *coords = calloc(1, sizeof *coords); assert(coords);
    coords->len = 2; coords->entries[0].node_addr = remote; coords->entries[1].node_addr = h->me;
    fips_parent_declaration d = fips_parent_declaration_new(remote, h->me, 1, 1);
    bool updated;
    assert(fips_tree_state_update_peer(h->tree, &d, coords, &updated) == FIPS_OK);
    free(coords);
    json_t *r = hs_probe_start(h, &f->remote);
    uint64_t id = (uint64_t)json_integer_value(json_object_get(json_object_get(r, "data"), "probe_id"));
    assert(id); json_decref(r);
    fips_session_entry *e = fips_session_table_by_peer(&h->sessions, remote);
    assert(e && fips_rekey_get_view(&e->machine).cycle == FIPS_REKEY_Init);
    /* A half-open session can return no carry. Even then, the shared discard
     * must be wiped; the old stack-local implementation leaves this intact. */
    memset(&h->session_discard, 0xa5, sizeof h->session_discard);
    r = hs_probe_cancel(h, id); assert(r); json_decref(r);
    assert(!fips_session_table_by_peer(&h->sessions, remote));
    assert(sodium_is_zero((const unsigned char *)&h->session_discard, sizeof h->session_discard));
}
static void session_chain(void)
{
    handshake_fixture f; hf_init(&f);
    hf_start(&f, 0x44);
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len);
    hf_finish(&f); hf_heartbeat(&f);
    hf_state live; hf_snapshot(&f, &live); assert(live.peers == 1);
    session_leg r = {0};
    hf_call(&f, session_calls, &r);
    assert(r.held && r.opened && r.queued);
    measure("session send held, opened, queued, tick, close");
    hf_call(&f, probe_teardown, NULL);
    measure("probe start and owned session teardown");
    hf_destroy(&f);
}
/* Two production nodes on the loopback transport: an FSP session opens under
 * a datagram, which goes once it is up (the pending flush), and datagrams
 * then go both ways on the established session: send_data -> send_message ->
 * the seal on each side's dispatcher, and the receive path beside it. */
static const char *yaml_a =
    "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true}, control: {enabled: false}}";
static const char *yaml_b =
    "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222', persistent: true}, control: {enabled: false}}";
static void expect_datagram(test_node *to, const test_node *from, size_t len)
{
    fipsd_node_notice *e = nt_await(to, FIPSD_NOTICE_DATAGRAM, &from->identity.node_addr, NT_WAIT_MS);
    assert(e && e->len == len); free(e);
}
static void established_sends(void)
{
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg);
    rcfg.workers = 2; rcfg.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    fipsd_loopback_network *net = fipsd_loopback_network_create(); assert(net);
    fipsd_node_handlers_config cfg; fipsd_node_handlers_config_default(&cfg);
    cfg.peer_capacity = 4; cfg.tree_peer_capacity = 4; cfg.session_capacity = 4;
    cfg.cache_entries = 64; cfg.notice_capacity = 256;
    test_node a, b;
    assert(nt_init(&a, net, "A", "loop:a", yaml_a, &cfg, 1));
    assert(nt_init(&b, net, "B", "loop:b", yaml_b, &cfg, 1));
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0);
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(b.node)) == 0);
    assert(fipsd_runtime_start(rt) == 0);
    nt_identity(&a); nt_identity(&b);
    assert(fipsd_node_handlers_connect(a.h, &b.identity, (fips_transport_id){1}, b.addr) == 0);
    fipsd_node_notice *e = nt_await(&a, FIPSD_NOTICE_LINK_UP, &b.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    e = nt_await(&b, FIPSD_NOTICE_LINK_UP, &a.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    /* The largest datagram the loopback's 1280-byte MTU carries. */
    uint8_t payload[FIPSD_HANDLERS_DATAGRAM_MAX];
    size_t len = fips_framing_payload_limit(1280);
    assert(len && len <= sizeof payload);
    memset(payload, 0xa5, len);
    assert(fipsd_node_handlers_send(a.h, &b.identity.node_addr, 1000, 2000, payload, len) == 0);
    e = nt_await(&a, FIPSD_NOTICE_SESSION_UP, &b.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    expect_datagram(&b, &a, len);
    assert(fipsd_node_handlers_send(b.h, &a.identity.node_addr, 2000, 1000, payload, len) == 0);
    expect_datagram(&a, &b, len);
    assert(fipsd_node_handlers_send(a.h, &b.identity.node_addr, 1000, 2000, payload, len) == 0);
    expect_datagram(&b, &a, len);
    measure("session opened under a datagram, established sends both ways");
    fipsd_runtime_shutdown(rt);
    assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    nt_drain(&a); nt_drain(&b);
    fipsd_runtime_destroy(rt);
    nt_destroy(&a); nt_destroy(&b);
    fipsd_loopback_network_destroy(net);
}
/* node_test.h helpers this test does not need. */
static void (*const unused_helpers[])(void) = {(void (*)(void))nt_query, (void (*)(void))nt_print_trace};
int main(void)
{
    (void)unused_helpers;
    gof_stack_paint(1); /* before the fixtures spawn their dispatchers */
    dial_chain();
    if (!worst) {
        puts("fiber stacks are not painted here (the fiber owns its stack): skipped");
        return 77;
    }
    inbound_chain();
    session_chain();
    established_sends();
    size_t budget = worst_size / 100u * STACK_BUDGET_PERCENT;
    printf("deepest: %zu bytes; budget %zu (%u%% of %zu)\n", worst, budget, STACK_BUDGET_PERCENT, worst_size);
    assert(worst <= budget);
    puts("stack budget: the dispatcher's handshake settlement and session send chains fit: ok");
    return 0;
}
