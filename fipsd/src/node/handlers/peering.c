/* Handlers side of the peering reconciler (nostrc-qtpj9.8): upstream
 * jmcorgan/fips 6e44e88b7f89cceea36f8c02e9b4d1baa1882801
 * crates/fips/src/node/peering/driver.rs. The sans-IO core
 * (node/peering/peering.c) owns the retry schedule; this file feeds it the
 * dispatcher's live maps and budget, applies the reflexes where the handlers
 * see a dial round fail or a link go, and executes its CONNECT actions on
 * the ordinary dial path. The gate is the published node state, so nothing
 * here dials before the node runs or once it drains. */
#include "node/handlers/internal.h"
#include "node/settle/table.h"
#include <fips/proto/settle/gates.h>
#include <fips/proto/settle/table.h>
#include <stdlib.h>
#include <string.h>

/* Storage bound for the open-discovery pending set; the schema leaves
 * node.rendezvous.nostr.open_discovery_max_pending unbounded. */
#define HS_PEERING_OPEN_MAX 1024u

static uint64_t secs_ms(uint64_t s) { return s > UINT64_MAX / 1000 ? UINT64_MAX : s * 1000; }
static size_t limit(const fipsd_config *c, const char *path)
{
    return c ? (size_t)fipsd_config_uint(fipsd_config_get(c, path)) : 0;
}

bool hs_peering_init(handlers *h)
{
    hs_peering *p = &h->peering;
    fipsd_peering_policy policy = {.retry_base_ms = 5000, .retry_cap_ms = 300000, .max_retries = 5};
    GoRefPtr ref = fipsd_node_config(h->ctx);
    const fipsd_config *c = ref.ptr;
    if (c) {
        policy.retry_base_ms = secs_ms(fipsd_config_uint(fipsd_config_get(c, "node.retry.base_interval_secs")));
        policy.retry_cap_ms = secs_ms(fipsd_config_uint(fipsd_config_get(c, "node.retry.max_backoff_secs")));
        policy.max_retries = (uint32_t)fipsd_config_uint(fipsd_config_get(c, "node.retry.max_retries"));
        const char *mode = fipsd_config_string(fipsd_config_get(c, "node.rendezvous.nostr.policy"));
        policy.open_discovery = fipsd_config_bool(fipsd_config_get(c, "node.rendezvous.nostr.enabled")) &&
            mode && !strcmp(mode, "open");
        if (policy.open_discovery) {
            policy.open_max_pending = limit(c, "node.rendezvous.nostr.open_discovery_max_pending");
            if (policy.open_max_pending > HS_PEERING_OPEN_MAX) {
                FIPSD_WARN(HMOD, "open_discovery_max_pending %zu held to %u pending open-discovery dials",
                    policy.open_max_pending, HS_PEERING_OPEN_MAX);
                policy.open_max_pending = HS_PEERING_OPEN_MAX;
            }
            uint64_t ttl = secs_ms(fipsd_config_uint(fipsd_config_get(c, "node.rendezvous.nostr.advert_ttl_secs")));
            policy.open_expires_ms = ttl > UINT64_MAX / FIPSD_PEERING_OPEN_LIFETIME_MULTIPLIER ? UINT64_MAX :
                ttl * FIPSD_PEERING_OPEN_LIFETIME_MULTIPLIER;
            p->startup_max_age_secs = fipsd_config_uint(fipsd_config_get(c, "node.rendezvous.nostr.startup_sweep_max_age_secs"));
        }
        p->max_peers = limit(c, "node.limits.max_peers");
        p->max_links = limit(c, "node.limits.max_links");
        p->max_connections = limit(c, "node.limits.max_connections");
    }
    go_refptr_release(&ref);
    size_t cap = h->cfg.peer_capacity, open = policy.open_max_pending;
    /* Configured entries never outnumber the configured slots, and only the
     * overlay inserts unconfigured ones, at most open_max_pending. */
    p->capacity = cap + open;
    p->entries = calloc(p->capacity, sizeof *p->entries);
    p->peers = calloc(cap, sizeof *p->peers);
    p->overlay_capacity = open;
    p->overlay = open ? calloc(open, sizeof *p->overlay) : NULL;
    p->connected = calloc(cap, sizeof *p->connected);
    p->connecting = calloc(cap, sizeof *p->connecting);
    p->barred = calloc(p->capacity + cap, sizeof *p->barred);
    p->legs = calloc(cap, sizeof *p->legs);
    p->action_capacity = cap + FIPSD_PEERING_RETRY_PER_TICK + open;
    p->actions = calloc(p->action_capacity, sizeof *p->actions);
    p->idle = calloc(cap, sizeof *p->idle);
    if (!p->entries || !p->peers || (open && !p->overlay) || !p->connected || !p->connecting || !p->barred ||
        !p->legs || !p->actions || !p->idle) return false;
    fipsd_peering_init(&p->core, p->entries, p->capacity);
    policy.peers = p->peers;
    p->policy = policy;
    p->gate = FIPSD_PEERING_NOT_RUNNING;
    return true;
}
void hs_peering_free(handlers *h)
{
    hs_peering *p = &h->peering;
    free(p->entries); free(p->peers); free(p->overlay); free(p->connected); free(p->connecting);
    free(p->barred); free(p->legs); free(p->actions); free(p->idle);
    *p = (hs_peering){0};
}

/* The gate follows the published node state. A change re-arms the deadline
 * cache: hs_peering_next depends on it (DRAINING wakes to clear the
 * schedule; before the node runs the schedule arms nothing). */
void hs_peering_observe(handlers *h)
{
    GoSwap *slot = h->ctx ? fipsd_node_context_status(h->ctx) : NULL;
    fipsd_peering_gate gate = FIPSD_PEERING_NOT_RUNNING;
    if (slot) {
        GoRefPtr ref = fipsd_node_status_load(slot);
        const fipsd_node_status *s = ref.ptr;
        if (s) gate = fipsd_peering_gate_from_state(s->state);
        go_refptr_release(&ref);
    }
    if (gate != h->peering.gate) { h->peering.gate = gate; hs_timers_invalidate(h); }
}

/* The auto-connect peers (the configured slots), refreshed per use: an
 * admin disconnect drops its slot. floor only for the startup connect. */
static const fipsd_peering_policy *policy(handlers *h, bool floor)
{
    hs_peering *p = &h->peering;
    size_t n = 0;
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i) {
        const configured_peer *c = &h->configured[i];
        if (c->used) p->peers[n++] = (fipsd_peering_peer){c->identity.node_addr, c->auto_reconnect};
    }
    p->policy.peer_count = n;
    p->policy.floor = floor;
    p->policy.handshake_timeout_ms = h->cfg.timing.handshake_timeout_ms;
    return &p->policy;
}
static const fips_settle_gates *gates(const handlers *h)
{
    const fips_settle_table *t = hs_settle_view(h);
    return t ? fips_settle_table_gates(t) : NULL;
}
static bool barred(const fips_settle_gates *g, const fips_node_addr *peer, fips_instant now, fips_instant *until)
{
    fips_settle_barring b;
    if (!g || !fips_settle_gate_barred(g, peer, now, &b)) return false;
    if (until) *until = fips_deadline(now, b.remaining);
    return true;
}
typedef struct hs_counts { size_t peers, legs, handshakes, connecting; } hs_counts;
static hs_counts counts(const handlers *h)
{
    hs_counts n = {0};
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i) {
        n.peers += h->recs[i].used;
        if (!h->legs[i].used) continue;
        ++n.legs;
        if (h->legs[i].hs_live) ++n.handshakes; else ++n.connecting;
    }
    return n;
}
/* node.limits against the table: every peer and every dial leg holds one
 * link; a leg is a handshake once its msg1 is out, a pending connect before. */
static fipsd_peering_budget budget(const handlers *h)
{
    const hs_peering *p = &h->peering;
    hs_counts n = counts(h);
    return fipsd_peering_budget_from(p->max_peers, n.peers, p->max_links, n.peers + n.legs,
        p->max_connections, n.handshakes, n.connecting);
}
static fipsd_peering_observed observed(handlers *h, const fipsd_peering_policy *pol, fips_instant now)
{
    hs_peering *p = &h->peering;
    size_t nc = 0, ng = 0, nb = 0;
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i) {
        if (h->recs[i].used) p->connected[nc++] = h->recs[i].addr;
        if (h->legs[i].used) p->connecting[ng++] = h->legs[i].expected.node_addr; /* outbound only */
    }
    const fips_settle_gates *g = gates(h);
    for (size_t i = 0; g && i < p->capacity; ++i)
        if (p->entries[i].used && barred(g, &p->entries[i].peer, now, NULL)) p->barred[nb++] = p->entries[i].peer;
    for (size_t i = 0; g && i < pol->peer_count; ++i)
        if (barred(g, &pol->peers[i].addr, now, NULL)) p->barred[nb++] = pol->peers[i].addr;
    return (fipsd_peering_observed){.connected = p->connected, .connected_count = nc,
        .connecting = p->connecting, .connecting_count = ng, .barred = p->barred, .barred_count = nb};
}

static hs_overlay_slot *overlay_find(handlers *h, const fips_node_addr *peer)
{
    hs_peering *p = &h->peering;
    for (size_t i = 0; i < p->overlay_capacity; ++i)
        if (p->overlay[i].used && !memcmp(p->overlay[i].identity.node_addr.bytes, peer->bytes, 16)) return &p->overlay[i];
    return NULL;
}
bool hs_dial_pending(const handlers *h, const fips_node_addr *peer)
{
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i)
        if (h->legs[i].used && !memcmp(h->legs[i].expected.node_addr.bytes, peer->bytes, 16)) return true;
    return false;
}
/* An advert's endpoints are kept while its peer is scheduled or dialling. */
static hs_overlay_slot *overlay_slot(handlers *h, const fips_node_addr *peer)
{
    hs_peering *p = &h->peering;
    hs_overlay_slot *s = overlay_find(h, peer);
    for (size_t i = 0; i < p->overlay_capacity && !s; ++i) {
        hs_overlay_slot *o = &p->overlay[i];
        if (o->used && (fipsd_peering_find(&p->core, &o->identity.node_addr) || hs_dial_pending(h, &o->identity.node_addr)))
            continue;
        s = o;
    }
    return s;
}

/* Execute a CONNECT: a HELD entry dials its configured address, an
 * OPEN_ADVERT one its first available direct or NAT endpoint. NAT has no
 * transport leg until handoff, so apply the outbound ACL and check room
 * before giving work to the traversal actor. */
static void connect(handlers *h, const fipsd_peering_action *a, size_t *traversals_started)
{
    const fips_node_addr *peer = &a->candidate.peer;
    if (a->source == FIPSD_PEERING_OPEN_ADVERT) {
        const hs_overlay_slot *s = overlay_find(h, peer);
        if (!s || hs_rec_find(h, peer) || hs_dial_pending(h, peer)) return;
        for (size_t i = 0; i < s->count; ++i) {
            const fipsd_node_overlay_endpoint *to = &s->to[i];
            if (to->traverse) {
                fipsd_peering_budget b = budget(h);
                if (b.handshake_slots <= *traversals_started || b.link_slots <= *traversals_started ||
                    b.peer_slots <= *traversals_started) continue;
                hs_peering_observe(h);
                if (h->peering.gate != FIPSD_PEERING_RECONCILING ||
                    !hs_acl_authorize(h, &s->identity, "outbound_connect")) return;
                if (!to->traverse(to->traverse_user, &s->identity)) continue;
                ++*traversals_started;
                return;
            }
            if (hs_transport(h, to->transport)) {
                (void)hs_dial(h, &s->identity, to->transport, &to->addr, false);
                return;
            }
        }
        FIPSD_DEBUG(HMOD, "peering: open-discovery retry has no usable endpoint");
        return;
    }
    const configured_peer *c = hs_configured_find(h, peer);
    if (c) (void)hs_dial(h, &c->identity, c->transport, &c->addr, true);
}
static void execute(handlers *h, const fipsd_peering_actions *out)
{
    if (out->dropped) FIPSD_WARN(HMOD, "peering: %zu action(s) over the pass bound dropped", out->dropped);
    size_t traversals_started = 0;
    for (size_t i = 0; i < out->count; ++i)
        if (out->items[i].kind == FIPSD_PEERING_CONNECT) connect(h, &out->items[i], &traversals_started);
}
static void reconcile(handlers *h, fips_instant now, bool floor)
{
    hs_peering_observe(h);
    hs_peering *p = &h->peering;
    if (p->gate == FIPSD_PEERING_NOT_RUNNING) return;
    const fipsd_peering_policy *pol = policy(h, floor);
    fipsd_peering_observed o = observed(h, pol, now);
    fipsd_peering_budget b = budget(h);
    fipsd_peering_pools pools = {0}; /* transport and LAN growth keep their own dial paths */
    fipsd_peering_actions out = {p->actions, 0, p->action_capacity, 0};
    fipsd_peering_reconcile(&p->core, pol, &o, &b, &pools, now, hs_wall_ms(h), p->gate, &out);
    execute(h, &out);
    hs_timers_invalidate(h);
}
/* The retry slot (process_pending_retries), from the legs poll. */
void hs_peering_poll(handlers *h, fips_instant now)
{
    FIPSD_INSTR_GATE(timer_on);
    FIPSD_INSTR_BEGIN(timer_on, timer_start);
    reconcile(h, now, false);
    FIPSD_INSTR_END(timer_on, timer_start, PROCESS_PENDING_RETRIES);
}
/* The startup peer-connect seam: the only pass that runs the config floor. */
void hs_peering_startup(handlers *h) { reconcile(h, hs_now(h), true); }

/* Exact next wake for the schedule. Under RECONCILING an entry is due at its
 * after (now when unset), a barred one no earlier than its bar's end, and
 * none while admission is closed (a departing peer re-arms the cache); an
 * expiry always counts. DRAINING wakes at once while anything is scheduled,
 * so the pass clears it. */
fips_instant hs_peering_next(handlers *h, fips_instant now)
{
    hs_peering *p = &h->peering;
    fips_instant at = {0};
    if (p->gate == FIPSD_PEERING_NOT_RUNNING || !fipsd_peering_pending(&p->core)) return at;
    if (p->gate == FIPSD_PEERING_SUSPENDED) return now;
    const fips_settle_gates *g = gates(h);
    bool admit = budget(h).admission_ok;
    for (size_t i = 0; i < p->capacity; ++i) {
        const fipsd_peering_retry *e = &p->entries[i];
        if (!e->used) continue;
        if (e->has_expires) at = hs_instant_min(at, e->expires);
        if (!admit) continue;
        fips_instant due = e->has_after ? e->after : now, until;
        if (barred(g, &e->peer, now, &until) && until.ops->compare(until, due) > 0) due = until;
        at = hs_instant_min(at, due);
    }
    return at;
}

/* Once-per-round loss over the live outbound legs. ending names the failed
 * leg while it is still registered (NULL once freed). */
void hs_peering_dial_failed(handlers *h, const fips_node_addr *peer, const fips_link_id *ending)
{
    hs_peering_observe(h);
    hs_peering *p = &h->peering;
    size_t n = 0;
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i) {
        const pending_leg *leg = &h->legs[i];
        if (leg->used) p->legs[n++] = (fipsd_peering_leg){leg->link, leg->expected.node_addr, true, !leg->hs_live};
    }
    (void)fipsd_peering_note_dial_failure(&p->core, peer, ending, p->legs, n, hs_rec_find(h, peer) != NULL,
        hs_now(h), policy(h, false), p->gate);
    hs_timers_invalidate(h);
}
/* The Reconnect row of a removal (upstream settle table): a dead, orphaned
 * or disconnected link, and a peer replaced by its successor (whose
 * promotion then drops the entry), are noted for a reconnect; an admin
 * removal drops the schedule; any other removal (a restart, redial or own
 * restart without a successor, an ended or closed link) keeps it. */
void hs_peering_removed(handlers *h, const fips_node_addr *peer, fips_settle_why why, bool replaced)
{
    hs_peering_observe(h);
    hs_peering *p = &h->peering;
    if (replaced || why == FIPS_SETTLE_WHY_DEAD || why == FIPS_SETTLE_WHY_ORPHANED || why == FIPS_SETTLE_WHY_DISCONNECT)
        (void)fipsd_peering_on_link_dead(&p->core, peer, hs_now(h), policy(h, false), p->gate);
    else if (why == FIPS_SETTLE_WHY_ADMIN)
        (void)fipsd_peering_forget(&p->core, peer);
    hs_timers_invalidate(h); /* also: a departing peer may reopen admission */
}
void hs_peering_forget(handlers *h, const fips_node_addr *peer)
{
    if (fipsd_peering_forget(&h->peering.core, peer)) hs_timers_invalidate(h);
}
/* Upstream note_barred, after a redial loop's admin removal forgot the entry:
 * a configured auto-reconnect peer keeps one, held back until the bar ends. */
void hs_peering_barred(handlers *h, const fips_node_addr *peer)
{
    hs_peering_observe(h);
    hs_peering *p = &h->peering;
    if (fipsd_peering_on_barred(&p->core, peer, hs_now(h), policy(h, false), p->gate)) hs_timers_invalidate(h);
}

bool fipsd_node_overlay_accepted(fipsd_node_overlay_outcome o)
{
    return o == FIPSD_OVERLAY_ENQUEUED || o == FIPSD_OVERLAY_PENDING || o == FIPSD_OVERLAY_CONFIGURED;
}
const char *fipsd_node_overlay_outcome_name(fipsd_node_overlay_outcome o)
{
    switch (o) {
    case FIPSD_OVERLAY_ENQUEUED: return "enqueued";
    case FIPSD_OVERLAY_PENDING: return "already pending";
    case FIPSD_OVERLAY_CONFIGURED: return "configured peer";
    case FIPSD_OVERLAY_REFUSED_BUDGET: return "no overlay budget";
    case FIPSD_OVERLAY_REFUSED_NOT_RUNNING: return "node not running";
    case FIPSD_OVERLAY_REFUSED_DRAINING: return "node draining";
    case FIPSD_OVERLAY_REFUSED_STALE: return "older than the startup sweep's max age";
    case FIPSD_OVERLAY_REFUSED_CONNECTED: return "already linked";
    case FIPSD_OVERLAY_REFUSED_INELIGIBLE: return "ineligible";
    case FIPSD_OVERLAY_REFUSED_DISABLED: return "open discovery disabled";
    }
    return "unknown";
}
/* How many more authors the overlay could take now (the core's overlay
 * budget, bounded by the endpoint store's reclaimable slots). */
static size_t overlay_room(handlers *h)
{
    hs_peering *p = &h->peering;
    size_t open = 0, store = 0;
    for (size_t i = 0; i < p->capacity; ++i) open += p->entries[i].used && !p->entries[i].configured;
    for (size_t i = 0; i < p->overlay_capacity; ++i) {
        const hs_overlay_slot *o = &p->overlay[i];
        store += !o->used || (!fipsd_peering_find(&p->core, &o->identity.node_addr) &&
            !hs_dial_pending(h, &o->identity.node_addr));
    }
    fipsd_peering_budget b = budget(h);
    size_t room = p->policy.open_max_pending > open ? p->policy.open_max_pending - open : 0;
    if (room > b.handshake_slots) room = b.handshake_slots;
    if (room > b.peer_slots) room = b.peer_slots;
    return room < store ? room : store;
}
static fipsd_node_overlay_outcome tallied(const fipsd_peering_tally *t)
{
    if (t->enqueued) return FIPSD_OVERLAY_ENQUEUED;
    if (t->skipped_configured) return FIPSD_OVERLAY_CONFIGURED;
    if (t->skipped_retry_pending || t->skipped_connecting) return FIPSD_OVERLAY_PENDING;
    if (t->budget_zero || t->refused_full) return FIPSD_OVERLAY_REFUSED_BUDGET;
    if (t->skipped_age) return FIPSD_OVERLAY_REFUSED_STALE;
    if (t->skipped_connected) return FIPSD_OVERLAY_REFUSED_CONNECTED;
    return FIPSD_OVERLAY_REFUSED_INELIGIBLE;
}

/* Nostr open discovery, the overlay slot (run_open_discovery_sweep): one
 * cached advert's row enqueues an OPEN_ADVERT entry, due now and expiring,
 * within the overlay budget; the next retry slot dials it (two-phase). The
 * outcome goes back to the advert's source; a refusal for budget or before
 * the node runs arms a re-offer (hs_peering_reoffer). */
void hs_peering_overlay(handlers *h, const fips_peer_identity *peer, uint64_t created_at_secs, bool sweep,
    const fipsd_node_overlay_endpoint *to, size_t count, const fipsd_node_overlay_feedback *feedback)
{
    hs_peering_observe(h);
    hs_peering *p = &h->peering;
    fipsd_node_overlay_outcome outcome;
    bool configured = hs_configured_find(h, &peer->node_addr) != NULL;
    hs_overlay_slot *s = NULL;
    if (!p->policy.open_discovery) outcome = FIPSD_OVERLAY_REFUSED_DISABLED;
    else if (!count || !memcmp(peer->node_addr.bytes, h->me.bytes, 16)) outcome = FIPSD_OVERLAY_REFUSED_INELIGIBLE;
    else if (p->gate == FIPSD_PEERING_NOT_RUNNING) outcome = FIPSD_OVERLAY_REFUSED_NOT_RUNNING;
    else if (p->gate == FIPSD_PEERING_SUSPENDED) outcome = FIPSD_OVERLAY_REFUSED_DRAINING;
    else if (!configured && !(s = overlay_slot(h, &peer->node_addr))) outcome = FIPSD_OVERLAY_REFUSED_BUDGET;
    else {
        if (s) {
            bool fresh = !s->used || memcmp(s->identity.node_addr.bytes, peer->node_addr.bytes, 16);
            if (fresh) *s = (hs_overlay_slot){.used = true, .identity = *peer};
            s->count = count < FIPSD_NODE_OVERLAY_ENDPOINTS ? count : FIPSD_NODE_OVERLAY_ENDPOINTS;
            memcpy(s->to, to, s->count * sizeof *to);
        }
        fips_instant now = hs_now(h);
        const fipsd_peering_policy *pol = policy(h, false);
        fipsd_peering_overlay_row row = {.peer = peer->node_addr, .valid = true, .configured = configured,
            .addresses = count, .created_at_secs = created_at_secs};
        fipsd_peering_observed o = observed(h, pol, now);
        fipsd_peering_budget b = budget(h);
        fipsd_peering_pools pools = {.overlay = &row, .overlay_count = 1,
            .startup_sweep = sweep, .startup_max_age_secs = p->startup_max_age_secs};
        fipsd_peering_actions out = {p->actions, 0, p->action_capacity, 0};
        fipsd_peering_tally t;
        fipsd_peering_reconcile_overlay(&p->core, pol, &o, &b, &pools, now, hs_wall_ms(h), p->gate, &out, &t);
        outcome = tallied(&t);
        hs_timers_invalidate(h);
    }
    FIPSD_DEBUG(HMOD, "peering: open-discovery advert %s", fipsd_node_overlay_outcome_name(outcome));
    if (outcome == FIPSD_OVERLAY_REFUSED_BUDGET || outcome == FIPSD_OVERLAY_REFUSED_NOT_RUNNING) {
        if (feedback && feedback->reoffer) { p->reoffer = *feedback; p->reoffer_wanted = true; }
    }
    if (feedback && feedback->outcome) feedback->outcome(feedback->user, peer, feedback->event_id, outcome);
}
/* Event-driven re-offer: after a refusal for budget or before the node ran,
 * the first dispatcher pass that finds the node running with overlay room
 * asks the advert source to offer its undelivered adverts again, up to that
 * room. No timer: room opens on a departure, a forgotten or expired entry or
 * a dial ending, each followed by a pass. */
void hs_peering_reoffer(handlers *h)
{
    hs_peering *p = &h->peering;
    if (!p->reoffer_wanted || p->gate != FIPSD_PEERING_RECONCILING) return;
    size_t room = overlay_room(h);
    if (room && p->reoffer.reoffer(p->reoffer.user, room)) p->reoffer_wanted = false;
}

/* nostrc-ka1el. A held advert is not lost when the IK leg toward its author
 * fails: neither one whose traversal was declined because that leg was
 * pending, nor the one whose own handed-off tuple the leg was. The watch kept
 * here, one per peer and at most one per leg (peer_capacity), hands the
 * advert's event back to its source on the first pass that finds the peer
 * with neither leg nor link. Only a leg holds a watch, so a peer with a link
 * is answered busy with none kept. */
bool hs_peering_traversal_idle(handlers *h, const fips_peer_identity *peer, const fipsd_node_idle_watch *watch)
{
    if (hs_rec_find(h, &peer->node_addr)) return false;
    if (!hs_dial_pending(h, &peer->node_addr)) return true;
    hs_peering *p = &h->peering;
    if (!watch || !watch->idle || !p->idle) return false;
    struct hs_idle_watch *slot = NULL;
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i) {
        struct hs_idle_watch *w = &p->idle[i];
        if (w->used && !memcmp(w->peer.node_addr.bytes, peer->node_addr.bytes, 16)) { slot = w; break; }
        if (!w->used && !slot) slot = w;
    }
    if (!slot) {
        FIPSD_WARN(HMOD, "traversal idle watch table full; a declined advert waits for its next delivery");
        return false;
    }
    /* An older CONNECT can be rechecked after a more recent advert or handoff
     * has already armed the watch. Keep the newest advert's event id, but
     * still count a failure if this was a handed-off IK leg. */
    if (slot->used && slot->watch.order > watch->order) {
        slot->watch.handed_off |= watch->handed_off;
        return false;
    }
    bool handed_off = slot->used && slot->watch.handed_off;
    if (!slot->used) ++p->idle_used;
    *slot = (struct hs_idle_watch){.used = true, .peer = *peer, .watch = *watch};
    slot->watch.handed_off |= handed_off;
    return false;
}
void hs_peering_idle(handlers *h)
{
    hs_peering *p = &h->peering;
    for (size_t i = 0; p->idle_used && i < h->cfg.peer_capacity; ++i) {
        struct hs_idle_watch *w = &p->idle[i];
        if (!w->used || (!hs_rec_find(h, &w->peer.node_addr) && hs_dial_pending(h, &w->peer.node_addr))) continue;
        /* A link came up: nothing to reconsider. Unlinked with no leg: the
         * attempt ended; a refused enqueue tries again on a later pass. */
        if (!hs_rec_find(h, &w->peer.node_addr) &&
            !w->watch.idle(w->watch.user, &w->peer, w->watch.event_id, w->watch.handed_off)) continue;
        *w = (struct hs_idle_watch){0};
        --p->idle_used;
    }
}
