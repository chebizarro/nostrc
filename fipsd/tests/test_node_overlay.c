/* Nostr open discovery through the peering overlay (nostrc-qtpj9.8, upstream
 * 6e44e88b run_open_discovery_sweep + process_pending_retries). The test
 * stands in for the rendezvous runtime: it hands the handlers an author's
 * vetted advert and receives the dispatcher's answer through the overlay
 * feedback, exactly as nostr/driver.c does.
 *  - open: a catch-up (startup sweep) refuses an advert past the sweep's max
 *    age; outside a sweep the advert is enqueued (OPEN_ADVERT), the next
 *    retry slot dials it, and the promotion drops the entry;
 *  - closed: without open discovery the advert is refused, and nothing is
 *    scheduled, stored or dialled (read on the dispatcher, inside a control
 *    command);
 *  - budget: with room for one pending author, a second advert is refused
 *    for budget; once the first author's entry goes, the dispatcher asks for
 *    a re-offer with that room, and the re-offered advert is dialled. */
#include "node_test.h"
#include "node/handlers/internal.h"
#include "nostr/driver.h"
#include <sodium.h>

static const char *yaml_open =
    "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true},"
    " control: {enabled: false}, rendezvous: {nostr: {enabled: true, policy: open, open_discovery_max_pending: %u}}}";
static const char *yaml_closed =
    "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true},"
    " control: {enabled: false}}";
static const char *yaml_b =
    "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222', persistent: true}, control: {enabled: false}}";

/* Feedback events, on A's dispatcher fiber: OUTCOME | peer << 8 | outcome, or REOFFER | room. */
enum { OUTCOME = 1 << 16, REOFFER = 2 << 16, TRAVERSE = 3 << 16, PEER_B = 1, PEER_C = 2 };
static GoChannel *events;
static fips_node_addr addr_b, addr_c;
static void outcome(void *user, const fips_peer_identity *author, const char *event_id, fipsd_node_overlay_outcome o)
{
    (void)user; (void)event_id;
    uintptr_t who = !memcmp(author->node_addr.bytes, addr_b.bytes, 16) ? PEER_B :
        !memcmp(author->node_addr.bytes, addr_c.bytes, 16) ? PEER_C : 0;
    assert(go_channel_try_send(events, (void *)(uintptr_t)(OUTCOME | who << 8 | (uintptr_t)o)) == 0);
}
static bool reoffer(void *user, size_t room)
{
    (void)user;
    assert(room && room < 256);
    return go_channel_try_send(events, (void *)(uintptr_t)(REOFFER | room)) == 0;
}
static const fipsd_node_overlay_feedback feedback = {.outcome = outcome, .reoffer = reoffer};
static uintptr_t next_event(void)
{
    void *v = NULL;
    GoSelectCase cases[] = {{GO_SELECT_RECEIVE, events, NULL, &v}};
    GoSelectResult r = go_select_timeout(cases, 1, NT_WAIT_MS);
    assert(r.selected_case == 0 && v);
    return (uintptr_t)v;
}
static void expect_outcome(uintptr_t who, fipsd_node_overlay_outcome o)
{
    uintptr_t e = next_event();
    if (e != (OUTCOME | who << 8 | (uintptr_t)o))
        fprintf(stderr, "event %#lx, wanted outcome %d for peer %lu\n", (unsigned long)e, (int)o, (unsigned long)who);
    assert(e == (OUTCOME | who << 8 | (uintptr_t)o));
}

/* Dispatcher-side checks, run inside the next control command (nt_barrier). */
typedef enum { CHECK_NONE, CHECK_CLOSED, CHECK_BUDGET, CHECK_NAT_ROUTE } check_kind;
static _Atomic int check, checked;
static void control_hook(void *user, handlers *h, const char *name)
{
    (void)user; (void)name;
    const hs_peering *p = &h->peering;
    switch (atomic_load(&check)) {
    case CHECK_CLOSED:
        assert(!p->policy.open_discovery && !fipsd_peering_pending(&p->core) && !p->reoffer_wanted);
        assert(!p->overlay_capacity);
        for (size_t i = 0; i < h->cfg.peer_capacity; ++i) assert(!h->legs[i].used && !h->recs[i].used);
        break;
    case CHECK_BUDGET: {
        const fipsd_peering_retry *e = fipsd_peering_find(&p->core, &addr_c);
        assert(e && !e->configured && e->source == FIPSD_PEERING_OPEN_ADVERT && e->has_expires);
        assert(!fipsd_peering_find(&p->core, &addr_b) && p->reoffer_wanted);
        break;
    }
    case CHECK_NAT_ROUTE: {
        const fipsd_peering_retry *e = fipsd_peering_find(&p->core, &addr_b);
        assert(e && e->source == FIPSD_PEERING_OPEN_ADVERT);
        bool found = false;
        for (size_t i = 0; i < p->overlay_capacity; ++i) {
            const hs_overlay_slot *slot = &p->overlay[i];
            if (!slot->used || memcmp(slot->identity.node_addr.bytes, addr_b.bytes, 16)) continue;
            assert(slot->count == 1 && slot->to[0].traverse);
            found = true;
        }
        assert(found);
        break;
    }
    default: return;
    }
    atomic_store(&check, CHECK_NONE); atomic_fetch_add(&checked, 1);
}
static void barrier_check(test_node *a, check_kind kind)
{
    int before = atomic_load(&checked);
    atomic_store(&check, (int)kind);
    assert(nt_barrier(a, nt_ms() + NT_WAIT_MS)); /* FIFO mailbox: earlier commands ran first */
    assert(atomic_load(&checked) == before + 1);
}

/* The NAT boundary is a mailbox send in production. Record it here, on the
 * dispatcher, to observe exactly when a retry CONNECT requests traversal. */
static bool traverse(void *user, const fips_peer_identity *peer)
{
    (void)user;
    assert(!memcmp(peer->node_addr.bytes, addr_b.bytes, 16));
    assert(go_channel_try_send(events, (void *)(uintptr_t)TRAVERSE) == 0);
    return true;
}
static const fipsd_node_overlay_endpoint nat = {.traverse = traverse};
static fips_peer_identity drain_author;
static void drain_probe(void *user, const fips_node_addr *peers, size_t count)
{
    (void)peers; (void)count;
    handlers *h = user;
    hs_peering_overlay(h, &drain_author, 0, false, &nat, 1, &feedback);
    assert(h->peering.gate == FIPSD_PEERING_SUSPENDED);
    hs_peering_poll(h, hs_now(h));
    assert(!fipsd_peering_pending(&h->peering.core));
}
static void install_drain_probe(fipsd_node_options *options) { options->drain = drain_probe; }

typedef enum { OPEN, CLOSED, BUDGET, NAT_BUDGET, NAT_DRAIN, NAT_ROUTE } scenario;
static void run(scenario sc)
{
    test_node a, b;
    events = go_channel_create(64); assert(events);
    fipsd_test_control_hook = control_hook;
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg); rcfg.workers = 2; rcfg.handle_signals = false; rcfg.grace_ms = 20000;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    fipsd_loopback_network *net = fipsd_loopback_network_create(); assert(net);
    fipsd_node_handlers_config hcfg; fipsd_node_handlers_config_default(&hcfg);
    hcfg.peer_capacity = 4; hcfg.tree_peer_capacity = 4; hcfg.session_capacity = 4; hcfg.cache_entries = 64;
    hcfg.notice_capacity = 256; hcfg.tick_ms = 200; hcfg.link_dead_timeout_ms = 60000;
    char yaml[512]; snprintf(yaml, sizeof yaml, yaml_open, (sc == BUDGET || sc == NAT_BUDGET) ? 1u : 4u);
    assert(nt_init_with_options(&a, net, "A", "loop:a", sc == CLOSED ? yaml_closed : yaml, &hcfg, 1,
        sc == NAT_DRAIN ? install_drain_probe : NULL));
    assert(nt_init(&b, net, "B", "loop:b", yaml_b, &hcfg, 1));
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0);
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(b.node)) == 0);
    assert(fipsd_runtime_start(rt) == 0);
    nt_identity(&a); nt_identity(&b);
    addr_b = b.identity.node_addr;
    fipsd_node_overlay_endpoint to_b = {.transport = {1}, .addr = *b.addr};
    assert(fipsd_node_handlers_overlay_advert(a.h, &b.identity, 0, false, &to_b, 0, &feedback) == -1);
    assert(fipsd_node_handlers_overlay_advert(a.h, &b.identity, 0, false, &to_b, FIPSD_NODE_OVERLAY_ENDPOINTS + 1, &feedback) == -1);
    fipsd_nostr_node_driver node_driver; /* borrowed by callbacks until the dispatcher joins */
    if (sc == NAT_ROUTE) {
        fipsd_rendezvous_driver driver = fipsd_nostr_node_driver_init(&node_driver,
            fipsd_node_get_context(a.node), a.h, fipsd_node_transports(a.node));
        fipsd_nostr_advert advert = {.endpoint_count = 1, .endpoints = {{FIPSD_NOSTR_UDP, "nat"}}};
        char hex[65];
        sodium_bin2hex(hex, sizeof hex, b.identity.pubkey.bytes, sizeof b.identity.pubkey.bytes);
        assert(!driver.dial_candidate(driver.user, hex, &advert, false)); /* feedback, not immediate delivery */
        barrier_check(&a, CHECK_NAT_ROUTE);
        assert(fipsd_node_handlers_disconnect(a.h, &b.identity.node_addr) == 0);
        assert(nt_barrier(&a, nt_ms() + NT_WAIT_MS));
    } else if (sc == NAT_DRAIN) {
        drain_author = b.identity;
    } else if (sc == BUDGET || sc == NAT_BUDGET) {
        const fipsd_node_overlay_endpoint *target = sc == NAT_BUDGET ? &nat : &to_b;
        /* C's advert names an address nobody serves: its entry stays pending. */
        uint8_t secret[32]; memset(secret, 0x33, sizeof secret);
        fips_secp *secp = NULL; fips_identity *id = NULL; fips_peer_identity c;
        assert(fips_identity_init_secp(fipsd_host_os_entropy(), &secp) == FIPS_IDENTITY_OK);
        assert(fips_identity_from_secret_bytes(secp, fipsd_host_os_entropy(), secret, &id) == FIPS_IDENTITY_OK);
        fips_xonly_pubkey key = fips_identity_pubkey(id);
        assert(fips_peer_identity_from_pubkey(secp, &key, &c) == FIPS_IDENTITY_OK);
        fips_identity_destroy(id); fips_identity_destroy_secp(secp);
        addr_c = c.node_addr;
        fipsd_node_overlay_endpoint to_c = {.transport = {1}};
        assert(fips_transport_addr_from_string("loop:unserved", strlen("loop:unserved"), &to_c.addr) == FIPS_OK);
        assert(fipsd_node_handlers_overlay_advert(a.h, &c, 0, false, &to_c, 1, &feedback) == 0);
        expect_outcome(PEER_C, FIPSD_OVERLAY_ENQUEUED);
        assert(fipsd_node_handlers_overlay_advert(a.h, &b.identity, 0, false, target, 1, &feedback) == 0);
        expect_outcome(PEER_B, FIPSD_OVERLAY_REFUSED_BUDGET);
        barrier_check(&a, CHECK_BUDGET);
        /* An operator disconnect drops C's entry: the overlay has room again,
         * and the next dispatcher pass asks for a re-offer of that room. */
        assert(fipsd_node_handlers_disconnect(a.h, &c.node_addr) == 0);
        assert(next_event() == (REOFFER | 1u));
        /* As the runtime would: offer the undelivered advert again. */
        assert(fipsd_node_handlers_overlay_advert(a.h, &b.identity, 0, false, target, 1, &feedback) == 0);
        expect_outcome(PEER_B, FIPSD_OVERLAY_ENQUEUED);
    } else {
        if (sc == OPEN) {
            /* A catch-up delivery is the startup sweep: an advert older than
             * startup_sweep_max_age_secs (3600) is refused there, unscheduled. */
            assert(fipsd_node_handlers_overlay_advert(a.h, &b.identity, 1, true, &to_b, 1, &feedback) == 0);
            expect_outcome(PEER_B, FIPSD_OVERLAY_REFUSED_STALE);
        }
        assert(fipsd_node_handlers_overlay_advert(a.h, &b.identity, 1, false, &to_b, 1, &feedback) == 0);
        expect_outcome(PEER_B, sc == OPEN ? FIPSD_OVERLAY_ENQUEUED : FIPSD_OVERLAY_REFUSED_DISABLED);
    }
    if (sc == NAT_BUDGET) {
        /* A premature traversal would precede the re-offer or ENQUEUED. */
        assert(next_event() == TRAVERSE);
        assert(fipsd_node_handlers_disconnect(a.h, &b.identity.node_addr) == 0);
    } else if (sc == OPEN || sc == BUDGET) {
        fipsd_node_notice *e = nt_await(&a, FIPSD_NOTICE_LINK_UP, &b.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
        e = nt_await(&b, FIPSD_NOTICE_LINK_UP, &a.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    } else if (sc == CLOSED) barrier_check(&a, CHECK_CLOSED);
    fipsd_runtime_drain(rt);
    assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    if (sc == NAT_DRAIN) expect_outcome(PEER_B, FIPSD_OVERLAY_REFUSED_DRAINING);
    /* A promotion (or operator disconnect) drops its entry. */
    assert(!fipsd_peering_find(&a.h->peering.core, &b.identity.node_addr));
    assert((sc == OPEN || sc == BUDGET) ? a.h->counters.hs_promoted >= 1 : a.h->counters.hs_promoted == 0);
    void *v; assert(go_channel_try_receive(events, &v) != 0); /* no unexpected feedback */
    static const char *names[] = {"open", "closed", "budget", "NAT budget", "NAT drain", "NAT driver route"};
    printf("overlay %s: ok\n", names[sc]);
    nt_print_trace(names[sc]);
    nt_drain(&a); nt_drain(&b);
    fipsd_runtime_destroy(rt);
    nt_destroy(&a); nt_destroy(&b);
    fipsd_loopback_network_destroy(net);
    fipsd_test_control_hook = NULL;
    go_channel_unref(events);
}
int main(void)
{
    run(OPEN); run(CLOSED); run(BUDGET); run(NAT_BUDGET); run(NAT_DRAIN); run(NAT_ROUTE);
    puts("node overlay: open-discovery adverts reach the peering retry slot, refusals are re-offered: ok");
    return 0;
}
