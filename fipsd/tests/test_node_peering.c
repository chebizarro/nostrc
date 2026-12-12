/* Peering reconciler core (nostrc-qtpj9.8): pins upstream 6e44e88b
 * node/peering semantics — gate, mandatory floor, retry dial cap and
 * re-fire hold, monotonic backoff, once-per-round loss, budget arithmetic,
 * the two-phase overlay queue with provenance and expiry, opportunistic caps
 * and the dial-time endpoint rule. */
#include "node/peering/peering.h"
#include "host_os.h"
#include "nostr/driver.h"
#include <fips/proto/fmp/limits.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

static fips_instant base;
static fips_instant at(uint64_t ms) { return fips_deadline(base, fips_duration_from_millis(ms)); }
static fips_node_addr addr(uint8_t n) { fips_node_addr a; memset(a.bytes, n, sizeof a.bytes); return a; }
static fipsd_peering_retry storage[64];
static fipsd_peering_action items[128];
static fipsd_peering_actions fresh(void) { return (fipsd_peering_actions){items, 0, 128, 0}; }
static fipsd_peering_peer peers[3];
static fipsd_peering_policy policy(void)
{
    peers[0] = (fipsd_peering_peer){addr(1), true};
    peers[1] = (fipsd_peering_peer){addr(2), false};
    peers[2] = (fipsd_peering_peer){addr(3), true};
    return (fipsd_peering_policy){.peers = peers, .peer_count = 3, .retry_base_ms = 5000, .retry_cap_ms = 300000,
        .handshake_timeout_ms = 30000, .max_retries = 5, .open_discovery = true, .open_max_pending = 64,
        .open_expires_ms = 2 * 3600 * 1000};
}
static const fipsd_peering_budget open_budget = {SIZE_MAX, SIZE_MAX, SIZE_MAX, true, 16, 16, 4};
static bool due_at(const fipsd_peering_retry *e, uint64_t ms)
{ return e->has_after && !e->after.ops->compare(e->after, at(ms)); }
static size_t connects(const fipsd_peering_actions *a)
{
    size_t n = 0;
    for (size_t i = 0; i < a->count; ++i) n += a->items[i].kind == FIPSD_PEERING_CONNECT;
    return n;
}

static void gate(void)
{
    assert(fipsd_peering_gate_from_state(FIPSD_NODE_READY) == FIPSD_PEERING_RECONCILING);
    assert(fipsd_peering_gate_from_state(FIPSD_NODE_DEGRADED) == FIPSD_PEERING_RECONCILING);
    assert(fipsd_peering_gate_from_state(FIPSD_NODE_DRAINING) == FIPSD_PEERING_SUSPENDED);
    fipsd_node_state inert[] = {FIPSD_NODE_CREATED, FIPSD_NODE_STARTING, FIPSD_NODE_FAILED,
        FIPSD_NODE_STOPPING, FIPSD_NODE_STOPPED};
    for (size_t i = 0; i < sizeof inert / sizeof *inert; ++i)
        assert(fipsd_peering_gate_from_state(inert[i]) == FIPSD_PEERING_NOT_RUNNING);
    fipsd_peering r; fipsd_peering_init(&r, storage, 64);
    fipsd_peering_policy p = policy(); p.floor = true;
    fipsd_peering_observed o = {0}; fipsd_peering_pools pools = {0};
    fipsd_peering_actions a = fresh();
    assert(fipsd_peering_on_handshake_timeout(&r, &peers[0].addr, at(0), &p, FIPSD_PEERING_RECONCILING));
    fipsd_peering_reconcile(&r, &p, &o, &open_budget, &pools, at(0), 0, FIPSD_PEERING_NOT_RUNNING, &a);
    assert(!a.count && fipsd_peering_pending(&r) == 1); /* inert before running */
    /* Draining: reflexes suppressed, the overlay slot leaves the schedule to
     * the drain gate, the retry slot clears it and desires nothing. */
    assert(!fipsd_peering_on_handshake_timeout(&r, &peers[2].addr, at(0), &p, FIPSD_PEERING_SUSPENDED));
    assert(!fipsd_peering_on_link_dead(&r, &peers[2].addr, at(0), &p, FIPSD_PEERING_SUSPENDED));
    assert(!fipsd_peering_on_barred(&r, &peers[2].addr, at(0), &p, FIPSD_PEERING_SUSPENDED));
    fipsd_peering_tally t;
    fipsd_peering_reconcile_overlay(&r, &p, &o, &open_budget, &pools, at(0), 0, FIPSD_PEERING_SUSPENDED, &a, &t);
    assert(fipsd_peering_pending(&r) == 1);
    fipsd_peering_reconcile(&r, &p, &o, &open_budget, &pools, at(0), 0, FIPSD_PEERING_SUSPENDED, &a);
    assert(!a.count && fipsd_peering_pending(&r) == 0);
}
static void floor_layer(void)
{
    fipsd_peering r; fipsd_peering_init(&r, storage, 64);
    fipsd_peering_policy p = policy();
    fips_node_addr connected = addr(1), connecting = addr(2), barred = addr(9);
    fipsd_peering_observed o = {.connected = &connected, .connected_count = 1,
        .connecting = &connecting, .connecting_count = 1};
    fipsd_peering_pools pools = {0}; fipsd_peering_actions a = fresh();
    fipsd_peering_budget none = {0}; /* the floor is not budget-gated */
    fipsd_peering_reconcile(&r, &p, &o, &none, &pools, at(0), 0, FIPSD_PEERING_RECONCILING, &a);
    assert(!a.count); /* only at the startup seam */
    p.floor = true;
    fipsd_peering_reconcile(&r, &p, &o, &none, &pools, at(0), 0, FIPSD_PEERING_RECONCILING, &a);
    assert(a.count == 1 && a.items[0].kind == FIPSD_PEERING_CONNECT &&
        !memcmp(&a.items[0].candidate.peer, &peers[2].addr, sizeof connected) &&
        a.items[0].source == FIPSD_PEERING_HELD);
    peers[2].addr = barred; o.barred = &barred; o.barred_count = 1; a = fresh();
    fipsd_peering_reconcile(&r, &p, &o, &none, &pools, at(0), 0, FIPSD_PEERING_RECONCILING, &a);
    assert(!a.count); /* no layer dials a barred peer */
}
static void monotonic_retry(void)
{
    fipsd_peering r; fipsd_peering_init(&r, storage, 64);
    fipsd_peering_policy p = policy();
    fipsd_peering_gate g = FIPSD_PEERING_RECONCILING;
    fips_node_addr stranger = addr(7);
    assert(!fipsd_peering_on_handshake_timeout(&r, &stranger, at(0), &p, g)); /* unconfigured: no entry */
    /* auto_reconnect: counts 1,2,3,... without limit, backoff never falls. */
    uint64_t last = 0;
    for (uint32_t round = 1; round <= 12; ++round) {
        assert(fipsd_peering_on_handshake_timeout(&r, &peers[0].addr, at(0), &p, g));
        const fipsd_peering_retry *e = fipsd_peering_find(&r, &peers[0].addr);
        assert(e && e->count == round && e->reconnect && e->configured && e->source == FIPSD_PEERING_HELD);
        uint64_t b = fips_fmp_backoff_ms(round, 5000, 300000);
        assert(due_at(e, b) && b >= last && b <= 300000);
        last = b;
    }
    assert(last == 300000); /* capped */
    /* auto_reconnect off: given up once the count passes max_retries. */
    for (uint32_t round = 1; round <= 5; ++round) {
        assert(fipsd_peering_on_handshake_timeout(&r, &peers[1].addr, at(0), &p, g));
        assert(!fipsd_peering_find(&r, &peers[1].addr)->reconnect);
    }
    assert(!fipsd_peering_on_handshake_timeout(&r, &peers[1].addr, at(0), &p, g));
    assert(!fipsd_peering_find(&r, &peers[1].addr));
    /* max_retries 0 disables the handshake reflex. */
    fipsd_peering_policy off = p; off.max_retries = 0;
    assert(!fipsd_peering_on_handshake_timeout(&r, &peers[2].addr, at(0), &off, g));
    /* A link death: fresh entries start at 0, existing ones keep their
     * accumulated backoff and rise. Off auto_reconnect: no entry. */
    assert(fipsd_peering_on_link_dead(&r, &peers[2].addr, at(0), &p, g));
    const fipsd_peering_retry *e = fipsd_peering_find(&r, &peers[2].addr);
    assert(e->count == 0 && e->reconnect && due_at(e, fips_fmp_backoff_ms(0, 5000, 300000)));
    assert(fipsd_peering_on_link_dead(&r, &peers[2].addr, at(100), &p, g));
    assert(e->count == 1 && due_at(e, 100 + fips_fmp_backoff_ms(1, 5000, 300000)));
    assert(fipsd_peering_on_link_dead(&r, &peers[0].addr, at(0), &p, g) && fipsd_peering_find(&r, &peers[0].addr)->count == 13);
    assert(!fipsd_peering_on_link_dead(&r, &peers[1].addr, at(0), &p, g) && !fipsd_peering_find(&r, &peers[1].addr));
    /* The count saturates rather than wrapping to a short backoff. */
    fipsd_peering_retry *raw = (fipsd_peering_retry *)fipsd_peering_find(&r, &peers[0].addr);
    raw->count = UINT32_MAX;
    assert(fipsd_peering_on_handshake_timeout(&r, &peers[0].addr, at(0), &p, g) && raw->count == UINT32_MAX);
    /* A bar keeps a configured reconnect due the moment the bar ends. */
    assert(fipsd_peering_on_barred(&r, &peers[2].addr, at(500), &p, g) && due_at(e, 500));
    assert(!fipsd_peering_on_barred(&r, &peers[1].addr, at(500), &p, g));
}
static void once_per_round(void)
{
    fipsd_peering r; fipsd_peering_init(&r, storage, 64);
    fipsd_peering_policy p = policy();
    fipsd_peering_gate g = FIPSD_PEERING_RECONCILING;
    fips_node_addr peer = peers[0].addr, other = addr(5);
    /* One round of four legs toward the peer plus a pending connect. */
    fipsd_peering_leg legs[] = {
        {{11}, peer, true, false}, {{12}, peer, true, false}, {{13}, peer, true, false},
        {{14}, peer, false, true}, {{15}, other, true, false}, {{16}, peer, false, false}};
    size_t n = sizeof legs / sizeof *legs;
    for (size_t i = 0; i < 3; ++i) {
        fips_link_id ending = legs[i].link;
        /* Every leg but the last that fails leaves the round open. */
        assert(!fipsd_peering_note_dial_failure(&r, &peer, &ending, legs + i, n - i, false, at(0), &p, g));
        assert(!fipsd_peering_find(&r, &peer));
    }
    /* The last one, still registered, ends the round: counted once. */
    fips_link_id last = legs[3].link;
    assert(fipsd_peering_note_dial_failure(&r, &peer, &last, legs + 3, n - 3, false, at(0), &p, g));
    assert(fipsd_peering_find(&r, &peer)->count == 1);
    /* An inbound or unrelated leg never holds a round open. */
    assert(!fipsd_peering_round_open(legs + 4, 2, &peer, NULL));
    /* A peer that connected meanwhile is not a failure. */
    assert(!fipsd_peering_note_dial_failure(&r, &peer, NULL, NULL, 0, true, at(0), &p, g));
    assert(fipsd_peering_find(&r, &peer)->count == 1);
    assert(fipsd_peering_note_dial_failure(&r, &peer, NULL, NULL, 0, false, at(0), &p, g));
    assert(fipsd_peering_find(&r, &peer)->count == 2);
}
static void retry_dial(void)
{
    fipsd_peering r; fipsd_peering_init(&r, storage, 64);
    fipsd_peering_policy p = policy();
    fipsd_peering_gate g = FIPSD_PEERING_RECONCILING;
    /* Twenty due open entries: the retry slot dials sixteen per tick. */
    fipsd_peering_overlay_row rows[20];
    for (uint8_t i = 0; i < 20; ++i) rows[i] = (fipsd_peering_overlay_row){addr((uint8_t)(100 + i)), true, false, false, 1, 0};
    fipsd_peering_pools pools = {.overlay = rows, .overlay_count = 20};
    fipsd_peering_observed o = {0}; fipsd_peering_actions a = fresh(); fipsd_peering_tally t;
    fipsd_peering_reconcile_overlay(&r, &p, &o, &open_budget, &pools, at(0), 0, g, &a, &t);
    assert(t.enqueued == 20 && !connects(&a) && fipsd_peering_pending(&r) == 20);
    fipsd_peering_pools none = {0};
    fipsd_peering_budget closed = open_budget; closed.admission_ok = false;
    a = fresh();
    fipsd_peering_reconcile(&r, &p, &o, &closed, &none, at(0), 0, g, &a);
    assert(!a.count); /* at capacity: refuse to grow */
    fips_node_addr inbound = addr(100), barred = addr(101);
    o.connected = &inbound; o.connected_count = 1; o.barred = &barred; o.barred_count = 1;
    a = fresh();
    fipsd_peering_reconcile(&r, &p, &o, &open_budget, &none, at(0), 0, g, &a);
    assert(connects(&a) == 15); /* 16 taken: one was connected inbound meanwhile */
    for (size_t i = 0; i < a.count; ++i) assert(a.items[i].source == FIPSD_PEERING_OPEN_ADVERT);
    assert(!fipsd_peering_find(&r, &inbound) && fipsd_peering_find(&r, &barred)); /* barred waits */
    a = fresh();
    fipsd_peering_reconcile(&r, &p, &o, &open_budget, &none, at(1), 0, g, &a);
    assert(connects(&a) == 3); /* the dialled ones are held for the handshake window */
    a = fresh();
    fipsd_peering_reconcile(&r, &p, &o, &open_budget, &none, at(30000), 0, g, &a);
    assert(connects(&a) == 15); /* the first tick's window closed; the second's not yet */
    a = fresh();
    fipsd_peering_reconcile(&r, &p, &o, &open_budget, &none, at(30001), 0, g, &a);
    assert(connects(&a) == 3 && !a.dropped);
    a = fresh();
    fipsd_peering_reconcile(&r, &p, &o, &open_budget, &none, at(60001), 0, g, &a);
    assert(connects(&a) == 16); /* 18 due: the per-tick cap binds */
    /* Open entries expire. */
    a = fresh();
    fipsd_peering_reconcile(&r, &p, &o, &open_budget, &none, at(p.open_expires_ms), 0, g, &a);
    assert(!a.count && fipsd_peering_pending(&r) == 0);
}
static void overlay_budget(void)
{
    fipsd_peering_budget b = fipsd_peering_budget_from(10, 4, 0, 99, 8, 5, 2);
    assert(b.peer_slots == 6 && b.link_slots == SIZE_MAX && b.handshake_slots == 1 && b.admission_ok);
    b = fipsd_peering_budget_from(4, 4, 3, 5, 0, 0, 0);
    assert(!b.peer_slots && !b.link_slots && b.handshake_slots == SIZE_MAX && !b.admission_ok);
    assert(b.retry_per_tick == 16 && b.discovery_per_tick == 16 && b.per_peer_cap == 4);

    fipsd_peering r; fipsd_peering_init(&r, storage, 64);
    fipsd_peering_policy p = policy(); p.open_max_pending = 3;
    fipsd_peering_gate g = FIPSD_PEERING_RECONCILING;
    assert(fipsd_peering_on_handshake_timeout(&r, &peers[0].addr, at(0), &p, g)); /* configured: not counted */
    fips_node_addr conn = addr(41), barred = addr(42), connecting = addr(45);
    fipsd_peering_overlay_row rows[] = {
        {peers[0].addr, true, true, false, 1, 0}, /* configured: expedite, skip */
        {addr(40), false, false, false, 1, 0},    /* bad key */
        {conn, true, false, false, 1, 0}, {barred, true, false, false, 1, 0},
        {addr(43), true, false, true, 1, 0},      /* cooldown */
        {addr(44), true, false, false, 0, 0},     /* no endpoints */
        {connecting, true, false, false, 1, 0},
        {addr(46), true, false, false, 1, 0}, {addr(47), true, false, false, 1, 0},
        {addr(48), true, false, false, 1, 0}, {addr(49), true, false, false, 1, 0}};
    fipsd_peering_pools pools = {.overlay = rows, .overlay_count = sizeof rows / sizeof *rows};
    fipsd_peering_observed o = {.connected = &conn, .connected_count = 1, .barred = &barred, .barred_count = 1,
        .connecting = &connecting, .connecting_count = 1};
    fipsd_peering_actions a = fresh(); fipsd_peering_tally t;
    fipsd_peering_reconcile_overlay(&r, &p, &o, &open_budget, &pools, at(10), 0, g, &a, &t);
    assert(t.enqueued == 3 && t.skipped_configured == 1 && t.skipped_invalid == 1 && t.skipped_connected == 1 &&
        t.skipped_barred == 1 && t.skipped_cooldown == 1 && t.skipped_no_endpoints == 1 && t.skipped_connecting == 1);
    assert(due_at(fipsd_peering_find(&r, &peers[0].addr), 10)); /* expedited to now */
    const fipsd_peering_retry *e = fipsd_peering_find(&r, &rows[7].peer);
    assert(e && e->source == FIPSD_PEERING_OPEN_ADVERT && !e->configured && !e->reconnect && e->has_expires);
    assert(!fipsd_peering_find(&r, &rows[10].peer)); /* ceiling: pending cap reached */
    /* Pending cap full: the next sweep spends nothing; a pending entry skips. */
    fipsd_peering_reconcile_overlay(&r, &p, &o, &open_budget, &pools, at(10), 0, g, &a, &t);
    assert(t.budget_zero && !t.enqueued);
    p.open_max_pending = 64;
    fipsd_peering_budget tight = open_budget; tight.handshake_slots = 1;
    fipsd_peering_reconcile_overlay(&r, &p, &o, &tight, &pools, at(10), 0, g, &a, &t);
    assert(t.enqueued == 1 && t.skipped_retry_pending == 3);
    /* The startup sweep drops stale adverts by their own wall-clock age. */
    fipsd_peering_init(&r, storage, 64);
    rows[7].created_at_secs = 1000; rows[8].created_at_secs = 1900;
    fipsd_peering_pools sweep = {.overlay = rows + 7, .overlay_count = 2, .startup_sweep = true, .startup_max_age_secs = 600};
    fipsd_peering_reconcile_overlay(&r, &p, &o, &open_budget, &sweep, at(0), 2000 * 1000, g, &a, &t);
    assert(t.skipped_age == 1 && t.enqueued == 1 && fipsd_peering_find(&r, &rows[8].peer));
    /* Disabled open discovery enqueues nothing; a full schedule refuses. */
    p.open_discovery = false;
    fipsd_peering_reconcile_overlay(&r, &p, &o, &open_budget, &pools, at(0), 0, g, &a, &t);
    assert(!t.enqueued && !t.budget_zero);
    p.open_discovery = true;
    fipsd_peering small; fipsd_peering_retry one[1]; fipsd_peering_init(&small, one, 1);
    fipsd_peering_reconcile_overlay(&small, &p, &o, &open_budget, &pools, at(0), 0, g, &a, &t);
    assert(t.enqueued == 1 && t.refused_full == 1);
    /* Two-phase: the monolithic reconcile dials last call's entries, never
     * the ones it enqueues itself. */
    fipsd_peering_init(&r, storage, 64);
    fipsd_peering_pools two = {.overlay = rows + 9, .overlay_count = 1};
    a = fresh();
    fipsd_peering_reconcile(&r, &p, &o, &open_budget, &two, at(0), 0, g, &a);
    assert(!connects(&a) && fipsd_peering_pending(&r) == 1);
    a = fresh();
    fipsd_peering_reconcile(&r, &p, &o, &open_budget, &two, at(0), 0, g, &a);
    assert(connects(&a) == 1);
}
static fipsd_peering_candidate cand(uint8_t peer, uint8_t path, bool identity)
{
    fipsd_peering_candidate c = {.transport = {1}, .has_identity = identity, .peer = addr(peer)};
    assert(fips_transport_addr_from_string((const char[]){'h', (char)('a' + path), 0}, 2, &c.addr) == FIPS_OK);
    return c;
}
static void opportunistic(void)
{
    fipsd_peering r; fipsd_peering_init(&r, storage, 64);
    fipsd_peering_gate g = FIPSD_PEERING_RECONCILING;
    fipsd_peering_candidate n[24];
    for (uint8_t i = 0; i < 20; ++i) n[i] = cand((uint8_t)(60 + i), i, true);
    n[20] = cand(60, 0, true);  /* the same path twice */
    n[21] = cand(61, 0, false); /* anonymous */
    fipsd_peering_pools pools = {.neighbors = n, .neighbor_count = 22};
    fipsd_peering_observed o = {0}; fipsd_peering_actions a = fresh();
    fipsd_peering_reconcile_opportunistic(&r, &o, &open_budget, &pools, FIPSD_PEERING_SUSPENDED, &a);
    assert(!a.count);
    fipsd_peering_reconcile_opportunistic(&r, &o, &open_budget, &pools, g, &a);
    assert(connects(&a) == 16); /* the discovery budget */
    fipsd_peering_budget b = open_budget; b.link_slots = 2; a = fresh();
    fipsd_peering_reconcile_opportunistic(&r, &o, &b, &pools, g, &a);
    assert(connects(&a) == 2);
    /* At the peer limit only claims of a connected peer, per-key capped. */
    fips_node_addr connected = addr(60);
    fipsd_peering_count claims = {connected, 2};
    for (uint8_t i = 0; i < 6; ++i) n[i] = cand(60, i, true);
    pools.neighbor_count = 8;
    o = (fipsd_peering_observed){.connected = &connected, .connected_count = 1, .claims_in_flight = &claims, .claims_count = 1};
    b = open_budget; b.admission_ok = false; a = fresh();
    fipsd_peering_reconcile_opportunistic(&r, &o, &b, &pools, g, &a);
    assert(connects(&a) == 2 && a.items[0].candidate.active_refresh);
    /* LAN: unconfigured dials held to 8 in flight, configured ones bypass. */
    fipsd_peering_candidate lan[12];
    for (uint8_t i = 0; i < 12; ++i) lan[i] = cand((uint8_t)(80 + i), i, true);
    fips_node_addr known = addr(91);
    fipsd_peering_pools lp = {.lan = lan, .lan_count = 12, .lan_configured = &known, .lan_configured_count = 1};
    fipsd_peering_count flight = {addr(80), 4};
    o = (fipsd_peering_observed){.lan_in_flight = 3, .in_flight = &flight, .in_flight_count = 1};
    a = fresh();
    fipsd_peering_reconcile_opportunistic(&r, &o, &open_budget, &lp, g, &a);
    /* 80 is at its per-peer cap; 81..85 fill the in-flight cap; 91 bypasses. */
    assert(connects(&a) == 6 && !memcmp(&a.items[5].candidate.peer, &known, sizeof known));
    b = open_budget; b.admission_ok = false; a = fresh();
    fipsd_peering_reconcile_opportunistic(&r, &o, &b, &lp, g, &a);
    assert(!a.count); /* no admission: no new LAN peer */
}
static void vetting(void)
{
    const char *ok[] = {"8.8.8.8:53", "1.2.3.4:1", "198.18.0.1:443", "[2606:4700::1]:443",
        "[::ffff:8.8.8.8]:443", "[64:ff9b::808:808]:443"};
    const char *no[] = {"10.0.0.1:1", "127.0.0.1:1", "172.16.0.1:1", "192.168.1.1:1", "100.64.0.1:1",
        "169.254.1.1:1", "0.1.2.3:1", "240.0.0.1:1", "255.255.255.255:1", "224.0.0.1:1",
        "192.0.2.1:1", "198.51.100.1:1", "203.0.113.1:1", "[::1]:1", "[::]:1", "[fe80::1]:1",
        "[fd00::1]:1", "[ff02::1]:1", "[2001:db8::1]:1", "[::ffff:10.0.0.1]:1", "[::10.0.0.1]:1",
        "[::ffff:0:8.8.8.8]:1", "[64:ff9b::a00:1]:1", "example.com:443", "localhost:1", "01.2.3.4:5",
        "1.2.3:5", "1.2.3.4.5:6", "8.8.8.8:0", "8.8.8.8:65536", "8.8.8.8", "2606:4700::1:443",
        "[2606:4700::1]", ":443", "", "8.8.8.8:+5"};
    for (size_t i = 0; i < sizeof ok / sizeof *ok; ++i) {
        if (!fipsd_peering_open_dial_admits(ok[i])) { fprintf(stderr, "refused %s\n", ok[i]); assert(0); }
    }
    for (size_t i = 0; i < sizeof no / sizeof *no; ++i) {
        if (fipsd_peering_open_dial_admits(no[i])) { fprintf(stderr, "admitted %s\n", no[i]); assert(0); }
    }
    assert(!fipsd_peering_open_dial_admits(NULL));
    /* Provenance at the Nostr dial: Held is dialled as given, OpenAdvert vetted. */
    fipsd_nostr_endpoint name = {FIPSD_NOSTR_TCP, "relay.example.org:443"}, priv = {FIPSD_NOSTR_UDP, "[::ffff:10.0.0.1]:9"},
        pub = {FIPSD_NOSTR_UDP, "8.8.8.8:2121"}, onion = {FIPSD_NOSTR_TOR, "exampleonion.onion:1234"},
        nat = {FIPSD_NOSTR_UDP, "nat"};
    assert(fipsd_nostr_node_driver_admits(&name, true) && !fipsd_nostr_node_driver_admits(&name, false));
    assert(fipsd_nostr_node_driver_admits(&priv, true) && !fipsd_nostr_node_driver_admits(&priv, false));
    assert(fipsd_nostr_node_driver_admits(&pub, false) && fipsd_nostr_node_driver_admits(&onion, false));
    assert(fipsd_nostr_node_driver_admits(&nat, false));
}
static void resolved_advert(void)
{
    struct sockaddr_in loop = {.sin_family = AF_INET};
    struct sockaddr_in6 local = {.sin6_family = AF_INET6};
    struct sockaddr_in public = {.sin_family = AF_INET};
    assert(inet_pton(AF_INET, "127.0.0.1", &loop.sin_addr) == 1);
    assert(inet_pton(AF_INET6, "::ffff:10.1.2.3", &local.sin6_addr) == 1);
    assert(inet_pton(AF_INET, "8.8.4.4", &public.sin_addr) == 1);
    struct addrinfo answers[] = {
        {.ai_family = AF_INET, .ai_addrlen = sizeof loop, .ai_addr = (struct sockaddr *)&loop},
        {.ai_family = AF_INET6, .ai_addrlen = sizeof local, .ai_addr = (struct sockaddr *)&local},
        {.ai_family = AF_INET, .ai_addrlen = sizeof public, .ai_addr = (struct sockaddr *)&public}
    };
    answers[0].ai_next = &answers[1];
    fips_transport_addr target = {0};
    assert(!fipsd_peering_open_dial_select(answers, AF_UNSPEC, 2121, &target));
    answers[1].ai_next = &answers[2];
    assert(!fipsd_peering_open_dial_select(answers, AF_INET6, 2121, &target));
    assert(fipsd_peering_open_dial_select(answers, AF_UNSPEC, 2121, &target));
    const char *text; size_t size;
    const char expect[] = "8.8.4.4:2121";
    assert(fips_transport_addr_as_str(&target, &text, &size) == FIPS_OK);
    assert(size == sizeof expect - 1 && !memcmp(text, expect, size)); /* not the hostname */
}
int main(void)
{
    resolved_advert();
    fips_clock clock = fipsd_host_os_clock(); base = clock.now(clock.ctx);
    gate(); floor_layer(); monotonic_retry(); once_per_round(); retry_dial(); overlay_budget(); opportunistic(); vetting();
    puts("node peering: gate, floor, monotonic retry, once-per-round loss, retry cap, budget, overlay, growth, vetting: ok");
    return 0;
}
