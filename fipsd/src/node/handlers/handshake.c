/* The dispatcher owns IK credentials; settlement owns pending index leases
 * and decides which authenticated credentials may become a live link. */
#include "node/handlers/internal.h"
#include "node/settle/table.h"

typedef struct handshake_plan {
    handlers *h;
    const fips_peer_identity *identity;
    fips_rekey_completed *done;
    restart_candidate *crossed_restart;
    fipsd_peer_ticket *crossed_ticket;
    fipsd_peer_ticket *ticket;
    /* The handshake an install sets up from: msg1's bytes and the msg2
     * answering it, or (setup_from_leg) this dial's msg1 in the core's leg on
     * link. prepare derives the rekey setup record into the run's scratch,
     * which also holds the removed link's carry: no plan holds either
     * (~8.5 KB each) on the dispatcher's fiber stack (nostrc-4pg4o). */
    const uint8_t *setup_msg1;
    size_t setup_msg1_len;
    const fips_rekey_wire *setup_msg2;
    bool setup_from_leg;
    fips_settle_pair arrival, removed_pair;
    fipsd_active_peer *prepared;
    peer_rec *created;
    uint64_t link;
    bool expect_install, opened, asked, beside, rekey, on_link, rejected, sent, failed;
    bool carry_link, notify, host_close, cancel_candidate;
    bool heard, redial, adopt, reconcile_candidates, reopen_session, keep_crossed_restart, keep_ble_session;
    bool poll_dials;
    fips_instant expiry_at;
    uint64_t obsolete_candidate;
    fips_node_addr removed_peer;
    bool removed;
    fips_settle_why removed_why;
    fips_rekey_close removed_close; /* the removal's own, for LINK_DOWN */
    fips_fmp_disconnect_reason removed_reason;
    fips_rekey_close close;
    fips_fmp_disconnect_reason reason;
    /* A redial's proof (LEG_HEARD): the leg's address, and what the node read
     * of the held peer before the core stepped, for a redial-loop bar. */
    const fips_settle_pair *leg_to;
    bool has_looping, has_flipping;
    fips_settle_looping looping, flipping;
    hs_seen seen;
    bool looped;
} handshake_plan;

static bool settle(handshake_plan *, const fips_settle_input *, fips_instant, const fips_node_addr *);
static bool retire(handlers *, uint64_t, fips_settle_input_kind, fips_instant);
static void restart_clear(handlers *, peer_rec *, fips_instant);
static void leg_free(handlers *, pending_leg *);

static fips_fmp_epoch link_epoch(peer_rec *rec)
{
    fips_rekey_view v = fipsd_active_peer_link_view(rec->peer);
    fips_fmp_epoch e = {.present = v.has_peer_epoch};
    if (v.has_peer_epoch) memcpy(e.bytes, v.peer_epoch, 8);
    return e;
}
/* H1 restart admission. IK authenticates the recorded identity, not freshness,
 * and FMP classifies any differing known epoch as a restart. A replayed msg1
 * from an earlier epoch therefore used to evict the healthy link here. Now the
 * candidate is held (own receive index, msg2 answered, bounded hold) and the
 * incumbent closes only in hs_restart_result, once a frame authenticates under
 * keys derived from our fresh msg2 ephemeral: a recording cannot produce one.
 *
 * The settlement core is the single authority for the supplementary memory
 * (libfips-core table.h, "H1 memory"): epochs a peer proved it left and the
 * msg1 ephemerals of candidates whose hold expired unconfirmed (refused for
 * one more hold window) come back from the core's Msg1 step as a Reject. It is
 * bounded and never a freshness oracle: forgotten or unseen recordings still
 * have to answer a fresh msg2 before replacing a live link. */
static void restart_forget(handlers *h, peer_rec *rec)
{
    restart_candidate *c = &rec->restart;
    if (!c->used) return;
    fips_rekey_completed_clear(&c->done);
    sodium_memzero(c, sizeof *c);
    --h->restart_pending;
}
static void restart_clear(handlers *h, peer_rec *rec, fips_instant now)
{
    if (rec->restart.used && retire(h, rec->restart.link.value, FIPS_SETTLE_IN_UNSENDABLE, now))
        restart_forget(h, rec);
}

static fips_instant restart_deadline(const handlers *h, const restart_candidate *c)
{
    const fips_settle_table *table = hs_settle_view(h);
    if (!table || !c->used) return (fips_instant){0};
    const fips_settle_leg *leg = fips_settle_leg_get(fips_settle_table_legs(table), c->link.value);
    return leg ? leg->deadline : (fips_instant){0};
}
static pending_leg *leg_find(handlers *h, const fips_node_addr *peer)
{
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i)
        if (h->legs[i].used && !memcmp(h->legs[i].expected.node_addr.bytes, peer->bytes, 16)) return &h->legs[i];
    return NULL;
}
static void leg_free(handlers *h, pending_leg *leg)
{
    if (leg->hs_live) { fips_rekey_hs_clear(&leg->hs); leg->hs_live = false; }
    if (leg->settled) (void)retire(h, leg->link.value, FIPS_SETTLE_IN_CONNECT_FAILED, hs_now(h));
    if (leg->lease.live) {
        uint32_t index;
        if (fips_rekey_index_lease_release(&leg->lease, &index))
            (void)fips_index_allocator_free(&h->indices, (fips_session_index){index});
    }
    if (leg->has_ticket) { fipsd_peer_budget_release(&leg->ticket); leg->has_ticket = false; }
    sodium_memzero(leg, sizeof *leg);
    hs_timers_invalidate(h); /* the peer's dial round may have ended */
    hs_mark_dirty(h);
}
static bool leg_send(handlers *h, pending_leg *leg, const uint8_t *bytes, size_t len)
{
    fipsd_transport *t = hs_transport(h, leg->transport);
    bool ok = t && fipsd_transport_send_lane(t, FIPSD_TRANSPORT_LANE_CONTROL, &leg->addr, bytes, len) == 0;
    if (ok) ++h->counters.frames_sent; else ++h->counters.send_failed;
    return ok;
}
/* A msg1 resend that found no connection at the address its leg dialled
 * starts a connect there in the background, as upstream's send_nowait
 * (nowait_on and may_dial): the leg is outbound, so the address is one it may
 * dial, and its next resend finds the connection. A live leg no longer reads
 * its address's CONNECTED or DISCONNECTED (hs_leg_transport_event), so without
 * this a connection that died under the leg leaves every resend failing until
 * the handshake timeout (nostrc-ingdr). A connect in flight, or held off by
 * the transport's dial backoff, is left alone. Upstream's split: the node
 * dials for a transport whose send reports NotConnected (TCP, Tor, Nym); BLE's
 * send dials on a miss itself and reports SendFailed (nostrc-n8pt0), leaving
 * the address CONNECTING, or FAILED under its backoff, so nothing more is
 * started here. */
static bool leg_resend(handlers *h, pending_leg *leg, const uint8_t *bytes, size_t len)
{
    if (leg_send(h, leg, bytes, len)) return true;
    fipsd_transport *t = hs_transport(h, leg->transport);
    if (t && t->ops->connect_async && t->ops->connection_state &&
        t->ops->connection_state(t, &leg->addr) == FIPSD_TRANSPORT_CONN_NONE &&
        t->ops->connect_async(t, &leg->addr) != 0)
        FIPSD_DEBUG(HMOD, "msg1 resend: background connect not started");
    return false;
}
/* ending: the failed leg's link while it is still registered, NULL once freed.
 * A dial toward a peer held meanwhile on another link lost only a way to
 * reach it, not the peer: as upstream, whose dial-failure reflex drops it
 * (note_dial_failure's connected guard) and whose leg reap only logs, the
 * host is told nothing, so a linked peer is never announced HANDSHAKE_FAILED
 * (nostrc-hllw3). */
static void handshake_failed(handlers *h, const fips_node_addr *peer, const fips_link_id *ending)
{
    ++h->counters.hs_failed;
    hs_peering_dial_failed(h, peer, ending);
    if (!hs_rec_find(h, peer)) hs_notice(h, FIPSD_NOTICE_HANDSHAKE_FAILED, peer, NULL, 0);
}
static void dial_lost(handlers *h, pending_leg *leg, bool timed_out)
{
    fips_node_addr peer = leg->expected.node_addr;
    if (timed_out) ++h->counters.hs_timeouts;
    leg_free(h, leg);
    handshake_failed(h, &peer, NULL);
}
/* Upstream reap_leg: the dial's leg is past its handshake deadline. It is
 * lost as any dial is; then, as upstream hold_lost_dial, a dial that raced a
 * sibling and lost (its peer came up on another link meanwhile, typically by
 * answering there first) leaves its address to the peer's path machine, by
 * the dial's origin. A dial still connecting is not reaped here: upstream
 * holds nothing for a pending connect that fails. */
static void dial_reaped(handlers *h, pending_leg *leg)
{
    fips_node_addr peer = leg->expected.node_addr;
    fips_transport_id transport = leg->transport;
    fips_transport_addr addr = leg->addr;
    fipsd_dial_origin origin = leg->origin;
    dial_lost(h, leg, true);
    hs_path_hold_lost_dial(h, &peer, transport, &addr, origin);
}

static bool dial_start(handlers *h, pending_leg *leg, fips_instant now)
{
    fips_rekey_env env; hs_env(h, &env, leg->transport.value);
    if (!fips_rekey_allocate(env.indices, &leg->lease)) return false;
    fips_peer_key key = fips_peer_key_from_xonly(&leg->expected.pubkey);
    fips_rekey_wire msg1 = {0};
    if (!fips_fmp_rekey_profile.initiate(&h->local, &key, (fips_rekey_index){leg->lease.index, true}, &leg->hs, &msg1))
        return false;
    leg->hs_live = true;
    leg->index = leg->lease.index;
    fips_settle_input input = {.kind = FIPS_SETTLE_IN_DIAL, .data.dial = {
        .peer = leg->expected.node_addr, .to = {leg->transport, leg->addr},
        .msg1 = {msg1.bytes, msg1.len}, .lease = &leg->lease,
        .has_link = true, .link = leg->link.value}};
    bool ok = hs_settle_feedback(h, &input) && !leg->lease.live &&
        fips_settle_leg_get(fips_settle_table_legs(hs_settle_view(h)), leg->link.value);
    if (ok && !leg_send(h, leg, msg1.bytes, msg1.len))
        (void)retire(h, leg->link.value, FIPS_SETTLE_IN_SEND_FAILED, now);
    sodium_memzero(&msg1, sizeof msg1);
    hs_timers_invalidate(h);
    hs_mark_dirty(h);
    return ok;
}

void hs_leg_transport_event(handlers *h, pending_leg *leg, bool connected)
{
    if (leg->hs_live) return;
    /* As upstream's pending connects poll the address, the event only says
     * to look: one queued by a link the address had before this leg joined a
     * dial in flight is not that dial's outcome (nostrc-dyelh). */
    fipsd_transport *t = hs_transport(h, leg->transport);
    if (t && t->ops->connection_state) {
        fipsd_transport_connection state = t->ops->connection_state(t, &leg->addr);
        if (state == FIPSD_TRANSPORT_CONN_CONNECTING) return;
        connected = state == FIPSD_TRANSPORT_CONN_CONNECTED;
    }
    fips_instant now = hs_now(h);
    bool expired = leg->connect_deadline.ops->compare(now, leg->connect_deadline) >= 0;
    if (!connected || expired || !hs_acl_authorize(h, &leg->expected, "outbound_connect") ||
        !dial_start(h, leg, now))
        dial_lost(h, leg, !connected || expired);
}
/* Finish the CONNECTING plan before entering the DIAL executor. Both use
 * sizeable plan scratch and the dispatcher runs on a bounded fiber stack, so
 * this plan's frame must be gone before dial_start's: never inlined into its
 * caller, where the plan would stay live under the DIAL settlement (the
 * nostrc-fz3ea split of dial_leg let the inliner do exactly that). */
__attribute__((noinline)) static bool dial_open(handlers *h, pending_leg *leg)
{
    handshake_plan plan = {.h = h};
    fips_settle_input connecting = {.kind = FIPS_SETTLE_IN_CONNECTING,
        .data.connecting = {.peer = leg->expected.node_addr, .to = {leg->transport, leg->addr}}};
    if (!settle(&plan, &connecting, leg->started, NULL) || !plan.opened) return false;
    leg->settled = true;
    leg->link = (fips_link_id){plan.link};
    return true;
}

bool hs_dial(handlers *h, const fips_peer_identity *peer, fips_transport_id transport, const fips_transport_addr *addr, bool configured)
{ return hs_dial_from(h, peer, transport, addr, configured, FIPSD_DIAL_ADDRESSED); }
/* Upstream OutboundConnect gate: before reserve, index allocation or DH. */
static bool dial_admitted(handlers *h, const fips_peer_identity *peer)
{
    if (!memcmp(peer->node_addr.bytes, h->me.bytes, 16)) return false;
    if (hs_acl_authorize(h, peer, "outbound_connect")) return true;
    hs_notice(h, FIPSD_NOTICE_HANDSHAKE_FAILED, &peer->node_addr, NULL, 0); return false;
}
static bool dial_leg(handlers *h, const fips_peer_identity *peer, fips_transport_id transport,
                     const fips_transport_addr *addr, bool configured, fipsd_dial_origin origin, bool beside);
bool hs_dial_from(handlers *h, const fips_peer_identity *peer, fips_transport_id transport, const fips_transport_addr *addr,
                  bool configured, fipsd_dial_origin origin)
{
    if (!dial_admitted(h, peer)) return false;
    if (hs_rec_find(h, &peer->node_addr) || leg_find(h, &peer->node_addr)) return true;
    return dial_leg(h, peer, transport, addr, configured, origin, false);
}
/* The core opens the leg's link beside the held one (its CONNECTING records
 * where the peer is held) and settles it at the leg's msg2, as it does the
 * other half of a crossing: a restart at a newer epoch, or a move onto the
 * leg's link. */
bool hs_dial_beside(handlers *h, const fips_peer_identity *peer, fips_transport_id transport,
                    const fips_transport_addr *addr, bool *started)
{
    *started = false;
    if (!dial_admitted(h, peer)) return false;
    if (leg_find(h, &peer->node_addr)) return true;
    return *started = dial_leg(h, peer, transport, addr, false, FIPSD_DIAL_ADDRESSED, true);
}
static bool dial_leg(handlers *h, const fips_peer_identity *peer, fips_transport_id transport,
                     const fips_transport_addr *addr, bool configured, fipsd_dial_origin origin, bool beside)
{
    fipsd_transport *t = hs_transport(h, transport);
    if (!t) { hs_notice(h, FIPSD_NOTICE_HANDSHAKE_FAILED, &peer->node_addr, NULL, 0); return false; }
    pending_leg *leg = NULL;
    for (size_t i = 0; i < h->cfg.peer_capacity && !leg; ++i) if (!h->legs[i].used) leg = &h->legs[i];
    if (!leg) return false;
    memset(leg, 0, sizeof *leg);
    leg->used = true; leg->configured = configured; leg->origin = origin; leg->beside = beside;
    leg->expected = *peer; leg->transport = transport; leg->addr = *addr;
    leg->started = hs_now(h);
    if (fipsd_peer_table_reserve(h->peers->table, transport, &leg->ticket) != FIPSD_ADMIT_OK) {
        FIPSD_WARN(HMOD, "dial refused by admission caps");
        leg->used = false; hs_notice(h, FIPSD_NOTICE_HANDSHAKE_FAILED, &peer->node_addr, NULL, 0); return false;
    }
    leg->has_ticket = true;
    if (!dial_open(h, leg)) {
        leg_free(h, leg);
        return false;
    }
    leg->connect_deadline = fips_deadline(leg->started, fips_duration_from_millis(h->cfg.timing.handshake_timeout_ms));
    hs_timers_invalidate(h);
    hs_mark_dirty(h);
    bool connecting_ok = t->ops->connect_async ? t->ops->connect_async(t, addr) == 0 : dial_start(h, leg, leg->started);
    if (!connecting_ok) dial_lost(h, leg, true);
    return connecting_ok;
}
/* Crossing legs (nostrc-8rtmi). hs_dial keys legs by identity, as upstream's
 * dial guard does (a shared-address transport carries both directions on one
 * address, so the address cannot tell them apart), admits one per peer and none
 * while a link is held: a leg alive beside a link was dialled before that link
 * promoted, the other half of a crossing, unless an operator connect dialled
 * it beside a link gone quiet (hs_dial_beside, nostrc-fz3ea). As upstream,
 * only its own msg2 settles the tie-break (Swap/Keep, or a restart at a newer
 * epoch), or its handshake timeout ends it. Nothing else known before that
 * msg2 decides it: a msg1 is IK-authentic but replayable, and the link's first
 * AEAD frame says nothing about the epoch the leg's msg2 will carry. The one
 * addition is the link's loss, below, which ends a crossing leg (it may ride
 * the lost channel). A leg dialled beside the link is there to replace it and
 * survives its loss, unless it shares the lost link's pair. */
static void crossing_leg_end(handlers *h, const fips_node_addr *peer, const fips_settle_pair *lost)
{
    pending_leg *leg = leg_find(h, peer);
    if (!leg) return;
    /* Field by field: no pair temporary in settle's frame, which inlines this. */
    if (leg->beside && !(lost->transport.value == leg->transport.value && fips_transport_addr_equal(&lost->addr, &leg->addr))) return;
    char hex[33]; (void)fips_node_addr_format(peer, hex, sizeof hex);
    FIPSD_DEBUG(HMOD, "link with %s lost: ending its crossing handshake leg", hex);
    leg_free(h, leg);
}
/* Remove an established peer: outputs of the link close run before the table
 * forgets the member; carry (the run's scratch) keeps the anchors for a
 * replacement. */
static void remove_peer_carry(handlers *h, peer_rec *rec, fips_rekey_close why, bool notify_peer,
                              fips_fmp_disconnect_reason reason, fips_rekey_carry *carry, bool same_process)
{
    if (!rec->used) return;
    /* With no incumbent left, the peer's identical retransmit must establish
     * through the ordinary new-peer path (the core's H1 memory refuses only
     * while the peer is held). */
    restart_forget(h, rec);
    rec->disconnecting = true;
    /* From here a queued data frame comes back unsent and is dropped as stale
     * at completion, as before worker send. */
    fipsd_dp_link_moved(h, rec);
    {
        char hex[33]; (void)fips_node_addr_format(&rec->addr, hex, sizeof hex);
        FIPSD_INFO(HMOD, "closing link with %s (%s, close=%d)", hex, fips_fmp_disconnect_reason_name(reason), (int)why);
    }
    /* The farewell reaches the transport here, before anything closes the
     * link's connection: the host close after settlement and a core Close
     * both follow this Remove (nostrc-zx71h; upstream api_disconnect,
     * bar_redial and shutdown all send it before the removal). */
    if (notify_peer) {
        fips_fmp_disconnect d = {reason};
        uint8_t msg[8]; fips_writer w; fips_writer_init(&w, msg, sizeof msg);
        if (fips_fmp_disconnect_encode(&d, &w, NULL) == FIPS_OK) (void)fipsd_dp_link_farewell(h, rec, msg, fips_writer_len(&w));
    }
    fips_node_addr addr = rec->addr;
    fipsd_active_peer *peer = rec->peer;
    if (!same_process) {
        hs_tree_peer_removed(h, rec);
        hs_bloom_peer_removed(h, rec);
    }
    hs_path_peer_removed(h, rec);
    const fipsd_peer_info *info = fipsd_active_peer_info(peer);
    fipsd_transport *transport = hs_transport(h, info->transport);
    if (transport && transport->ops->peer_link) transport->ops->peer_link(transport, &info->addr, &addr, false, true);
    hs_session_peer_removed(h, &addr);
    hs_outputs_clear(&h->link_out);
    fipsd_active_peer_link_close(peer, why, &h->link_out, carry);
    hs_release_outputs(h, &addr, &h->link_out);
    hs_rec_free(h, rec);
    /* The table owns admitted members: remove destroys the peer and releases
     * its charge. A member it refuses (still attached) is a logic error here. */
    if (fipsd_peer_table_remove(h->peers->table, &addr) != FIPSD_ADMIT_OK) {
        FIPSD_ERROR(HMOD, "peer table removal refused after link close");
        (void)fipsd_active_peer_destroy(peer);
    }
    hs_mark_dirty(h);
}
/* No fallible cryptography or heap allocation after an incumbent is
 * removed. Prepare the successor with the exact, authenticated identity and
 * endpoint; its output lease still belongs to the core until commit. */
static void prepare_removal(handshake_plan *x, const fips_node_addr *peer, hs_settle_plan out)
{
    peer_rec *rec = hs_rec_find(x->h, peer);
    if (!rec) return;
    const fipsd_peer_info *info = fipsd_active_peer_info(rec->peer);
    x->removed_pair = (fips_settle_pair){info->transport, info->addr};
    x->host_close = true;
    for (size_t j = 0; j < out.close_count; ++j)
        if (fips_settle_pair_equal(&x->removed_pair, &out.closes[j])) x->host_close = false;
    if (rec->restart.used && (!x->expect_install || x->link != rec->restart.link.value)) {
        x->cancel_candidate = true;
        x->obsolete_candidate = rec->restart.link.value;
    }
}

/* The install's rekey setup record, as the run's scratch holds it. A dial's
 * msg1 is read from the committed table, whose legs the staged plan has not
 * touched, as it stands at prepare. */
static void setup_record(const handshake_plan *x, const fips_settle_table *table, fips_rekey_record *out)
{
    if (x->setup_msg1) {
        (void)fips_fmp_rekey_setup_record(x->setup_msg1, x->setup_msg1_len, x->setup_msg2, out);
    } else if (x->setup_from_leg) {
        const fips_settle_leg *leg = fips_settle_leg_get(fips_settle_table_legs(table), x->link);
        if (leg) (void)fips_fmp_rekey_setup_record(leg->msg1, leg->msg1_len, NULL, out);
    }
}
static bool prepare_plan(void *ctx, const fips_settle_table *table, hs_settle_plan out)
{
    handshake_plan *x = ctx;
    hs_settle_scratch *scratch = hs_settle_scratch_of(x->h);
    if (!scratch) return false;
    bool recorded = false;
    for (size_t i = 0; i < out.count; ++i) {
        const fips_settle_output *o = &out.items[i];
        if (o->kind == FIPS_SETTLE_OUT_REMOVE) prepare_removal(x, &o->peer, out);
        if (o->kind != FIPS_SETTLE_OUT_INSTALL) continue;
        if (!recorded) { setup_record(x, table, &scratch->record); recorded = true; }
        if (!x->done || !x->identity || !x->ticket || x->prepared || x->adopt ||
            !x->expect_install || memcmp(o->peer.bytes, x->identity->node_addr.bytes, sizeof(o->peer.bytes)))
            return false;
        const fips_settle_held *staged = fips_settle_table_staged_held(table, &o->peer);
        if (!staged || staged->link != o->link || !hs_transport(x->h, o->pair.transport)) return false;
        if (x->crossed_restart && o->link == x->crossed_restart->link.value) {
            /* The authenticated reply to our own fresh dial at this epoch
             * proved the restart; the core chose the responder on the tie. */
            restart_candidate *c = x->crossed_restart;
            x->link = c->link.value; x->done = &c->done; x->ticket = x->crossed_ticket;
            x->cancel_candidate = false;
            (void)fips_fmp_rekey_setup_record(c->msg1.bytes, c->msg1.len, &c->msg2, &scratch->record);
        }
        if (o->link != x->link) {
            const fips_settle_held *live = fips_settle_table_held(table, &o->peer);
            peer_rec *r = hs_rec_find(x->h, &o->peer);
            if (!x->redial || o->build != FIPS_SETTLE_BUILD_FROM_CARRY || !live || live->link != o->link ||
                !r || !r->restart.used || r->restart.link.value != x->link) return false;
            const fipsd_peer_info *info = fipsd_active_peer_info(r->peer);
            if (info->link.value != o->link ||
                !fips_settle_pair_equal(&o->pair, &(fips_settle_pair){info->transport, info->addr})) return false;
            x->adopt = true;
            continue;
        }
        prepare_removal(x, &o->peer, out);
        fipsd_active_peer *endpoint = fipsd_peer_table_endpoint(x->h->peers->table, o->pair.transport, &o->pair.addr);
        fipsd_active_peer *incumbent = fipsd_peer_table_find(x->h->peers->table, &o->peer);
        if (endpoint && endpoint != incumbent) return false;
        if (x->redial && incumbent) {
            const fipsd_peer_info *old = fipsd_active_peer_info(incumbent);
            /* The verified BLE tie-break is a carrier-local replacement,
             * not an end-to-end redial. Preserve its session after proof. */
            fipsd_transport *t = hs_transport(x->h, old->transport);
            x->keep_ble_session = fips_transport_id_equal(old->transport, o->pair.transport) &&
                t && t->ops->replaces_verified && t->ops->replaces_verified(t, &o->pair.addr, &old->addr, &o->peer);
        }
        if (!x->ticket->owner && fipsd_peer_table_reserve(x->h->peers->table, o->pair.transport, x->ticket) != FIPSD_ADMIT_OK)
            return false;
        if (!fipsd_peer_table_can_promote(x->h->peers->table, x->ticket, incumbent)) return false;
        fips_instant now = hs_now(x->h);
        x->prepared = fipsd_active_peer_create(x->identity, o->pair.transport, &o->pair.addr,
            (fips_link_id){o->link}, o->initiator ? FIPS_LINK_OUTBOUND : FIPS_LINK_INBOUND,
            hs_wall_ms(x->h), now, x->h->cfg.timing);
        if (!x->prepared) return false;
    }
    return true;
}

static void carry_identity(const peer_rec *old, fipsd_active_peer *next)
{
    const fipsd_peer_data *from = &fipsd_active_peer_info(old->peer)->data;
    fipsd_peer_data *to = fipsd_active_peer_data(next);
    if (from->has_tree)
        (void)fipsd_peer_data_tree(to, &from->declaration, from->ancestry, from->ancestry_count);
    if (from->has_filter)
        fipsd_peer_data_filter(to, &from->inbound_filter, from->filter_sequence, from->filter_received_at);
}

/* Upstream send_on_leg: a link message sealed under the redial leg's own
 * session, to the address its msg1 came from. Best effort. */
static bool leg_notify(handlers *h, fips_rekey_completed *done, const fips_settle_pair *to,
    fips_fmp_disconnect_reason reason)
{
    fipsd_transport *t = hs_transport(h, to->transport);
    if (!t || !done || !done->theirs.some) return false;
    enum { HDR = FIPS_FRAMING_FMP_ESTABLISHED_HEADER_SIZE };
    uint8_t msg[8], inner[16], frame[HDR + sizeof inner + FIPS_NOISE_TAG_SIZE];
    fips_writer w; fips_writer_init(&w, msg, sizeof msg);
    fips_writer iw; fips_writer_init(&iw, inner, sizeof inner);
    fips_fmp_disconnect d = {reason};
    if (fips_fmp_disconnect_encode(&d, &w, NULL) != FIPS_OK ||
        fips_fmp_prepend_inner_header(0, msg, fips_writer_len(&w), &iw, NULL) != FIPS_OK) return false;
    size_t n = fips_writer_len(&iw), sealed = 0;
    fips_fmp_build_established_header((fips_session_index){done->theirs.value},
        fips_noise_session_current_send_counter(&done->session), 0, (uint16_t)n, frame);
    bool ok = fips_noise_session_seal(&done->session, frame, HDR, inner, n, frame + HDR,
        sizeof frame - HDR, &sealed) == FIPS_NOISE_OK &&
        fipsd_transport_send_lane(t, FIPSD_TRANSPORT_LANE_CONTROL, &to->addr, frame, HDR + sealed) == 0;
    if (ok) ++h->counters.frames_sent; else ++h->counters.send_failed;
    sodium_memzero(inner, sizeof inner);
    return ok;
}
/* Upstream bar_redial, at the core's refusal of a redial's proof: the peer's
 * redials kept replacing its peering (split: none of its end-to-end traffic
 * could be read; alternating: onto another transport each time), so the core
 * barred the identity instead of swapping. The trip is logged and counted;
 * the peer is told Disconnect on the leg, here, and on the held link by the
 * Remove that follows (notify, ProtocolError), which removes it as an
 * operator disconnect does. The caller re-seeds a configured reconnect. */
static void bar_redial(handshake_plan *x, const fips_settle_output *o)
{
    handlers *h = x->h;
    bool split = o->refusal == FIPS_SETTLE_GATE_LOOPED_SPLIT;
    x->looped = true;
    x->close = FIPS_REKEY_CLOSE_Disconnect; x->reason = FIPS_FMP_ProtocolError; x->notify = true;
    fips_instant now = hs_now(h);
    fips_settle_barring b = {0};
    const fips_settle_table *t = hs_settle_view(h);
    bool barring = t && fips_settle_gate_barred(fips_settle_table_gates(t), &o->peer, now, &b);
    bool has = split ? x->has_looping : x->has_flipping;
    const fips_settle_looping *chain = split ? &x->looping : &x->flipping;
    uint64_t window = has ? now.ops->saturating_duration_since(now, chain->first).secs : 0;
    uint64_t unreadable = has ? (uint64_t)chain->unreadable + x->seen.unreadable : 0;
    char hex[33]; (void)fips_node_addr_format(&o->peer, hex, sizeof hex);
    FIPSD_WARN(HMOD, "Redial loop detected: disconnected the peer and refusing its connections "
        "(peer=%s rule=%s swaps=%u window_s=%llu unreadable=%llu relayed=%u barred_s=%llu trips=%u)",
        hex, split ? "split-session" : "alternating-transports", has ? (unsigned)chain->swaps : 0u,
        (unsigned long long)window, (unsigned long long)unreadable, (unsigned)x->seen.relayed,
        (unsigned long long)(barring ? b.remaining.secs : 0), barring ? (unsigned)b.trips : 0u);
    METRIC(h, handshake, redial_loops);
    if (split) METRIC(h, handshake, split_loops); else METRIC(h, handshake, alternating_loops);
    if (x->leg_to) (void)leg_notify(h, x->done, x->leg_to, FIPS_FMP_ProtocolError);
}
/* The handshake counter a core refusal records (upstream record_reject). */
static void count_reject(handlers *h, const fips_settle_output *o)
{
    if (o->denial == FIPS_SETTLE_DENIAL_FULL) ++h->counters.hs_rate_limited;
    if (o->denial == FIPS_SETTLE_DENIAL_GATE && o->refusal == FIPS_SETTLE_GATE_BARRED) {
        char hex[33]; (void)fips_node_addr_format(&o->peer, hex, sizeof hex);
        FIPSD_DEBUG(HMOD, "Refused a peer barred after a redial loop (peer=%s context=%s)", hex,
            !o->has_source ? "msg1" : o->source == FIPS_SETTLE_SOURCE_DIAL ? "dial" :
            o->source == FIPS_SETTLE_SOURCE_OWN_MSG2 ? "msg2" : "msg1");
        METRIC(h, handshake, barred); return;
    }
    if (o->has_source && o->source == FIPS_SETTLE_SOURCE_REDIAL) {
        /* Upstream refuse_redial: held, dampened, or seen; full/cap as bad_state. */
        if (o->denial == FIPS_SETTLE_DENIAL_HELD) METRIC(h, handshake, redial_held);
        else if (o->denial != FIPS_SETTLE_DENIAL_GATE) METRIC(h, handshake, bad_state);
        else if (o->refusal == FIPS_SETTLE_GATE_DAMPENED) METRIC(h, handshake, redial_dampened);
        else METRIC(h, handshake, redial_seen);
        return;
    }
    if (o->denial == FIPS_SETTLE_DENIAL_CAP) METRIC(h, handshake, max_peers);
    if (o->refusal == FIPS_SETTLE_GATE_SILENT) METRIC(h, handshake, silent_backoff);
}
static void apply_plan(void *ctx, const fips_settle_output *o, fips_rekey_index_lease *lease)
{
    handshake_plan *x = ctx;
    handlers *h = x->h;
    hs_settle_scratch *scratch = hs_settle_scratch_of(h);
    switch (o->kind) {
    case FIPS_SETTLE_OUT_OPENED:
    case FIPS_SETTLE_OUT_ASK:
        x->opened = o->kind == FIPS_SETTLE_OUT_OPENED;
        x->asked = !x->opened; x->beside = o->leg; x->link = o->link;
        ++h->next_link_id;
        break;
    case FIPS_SETTLE_OUT_ANSWER: {
        fipsd_transport *t = hs_transport(h, x->arrival.transport);
        x->sent = t && fipsd_transport_send_lane(t, FIPSD_TRANSPORT_LANE_CONTROL,
            &x->arrival.addr, o->bytes, o->length) == 0;
        if (x->sent) ++h->counters.frames_sent; else ++h->counters.send_failed;
        break;
    }
    case FIPS_SETTLE_OUT_REKEY:
        x->rekey = true; x->on_link = o->on_link; x->heard = o->heard; break;
    case FIPS_SETTLE_OUT_REJECT:
        x->rejected = true;
        ++h->counters.hs_rejected;
        if (o->denial == FIPS_SETTLE_DENIAL_GATE && (o->refusal == FIPS_SETTLE_GATE_LOOPED_SPLIT ||
            o->refusal == FIPS_SETTLE_GATE_LOOPED_ALTERNATING)) bar_redial(x, o);
        else count_reject(h, o);
        break;
    case FIPS_SETTLE_OUT_REMOVE: {
        peer_rec *rec = hs_rec_find(h, &o->peer);
        if (!rec) break;
        fips_rekey_close why = x->close;
        fips_fmp_disconnect_reason reason = x->reason;
        bool same_process = o->why == FIPS_SETTLE_WHY_REDIAL, replaced = x->prepared != NULL;
        if (same_process && x->prepared) {
            why = FIPS_REKEY_CLOSE_CrossConnectionMove;
            x->reopen_session = rec->heard && !x->keep_ble_session;
            carry_identity(rec, x->prepared);
        } else if (x->prepared) {
            why = FIPS_REKEY_CLOSE_Restart; reason = FIPS_FMP_Restart;
            ++h->counters.hs_restart;
        }
        if (x->crossed_restart && x->link != x->crossed_restart->link.value) {
            /* This node's dial won. The core still owns the losing
             * candidate until its proof or timeout, not the departing peer. */
            x->keep_crossed_restart = true;
            x->cancel_candidate = false;
            sodium_memzero(&rec->restart, sizeof rec->restart);
        }
        x->removed = true; x->removed_peer = rec->addr; x->removed_why = o->why;
        x->removed_close = why; x->removed_reason = reason;
        remove_peer_carry(h, rec, why, x->notify, reason, &scratch->carry, same_process);
        hs_peering_removed(h, &o->peer, o->why, replaced);
        break;
    }
    case FIPS_SETTLE_OUT_INSTALL: {
        peer_rec *old = hs_rec_find(h, &o->peer);
        if (x->adopt) {
            fipsd_dp_link_moved(h, old);
            hs_outputs_clear(&h->link_out);
            fipsd_active_peer_link_close(old->peer, FIPS_REKEY_CLOSE_CrossConnectionMove,
                &h->link_out, &scratch->carry);
            hs_release_outputs(h, &old->addr, &h->link_out);
            scratch->carry.record = scratch->record;
            x->failed = !hs_import_link(h, old->peer, x->done, lease, x->done->theirs, &scratch->carry);
            if (!x->failed) {
                link_exec_result result = {0};
                (void)hs_link_execute(h, old, &o->pair.addr, NULL, 0, &result);
                x->created = old;
                old->confirmed_leg = x->link;
                h->dataplane->needs_publish = true;
            }
            break;
        }
        restart_candidate pending = {0};
        if (x->keep_crossed_restart) pending = *x->crossed_restart;
        if (old) {
            /* A same-epoch own dial may move the held link while a redial
             * crosses it. Keep the pending credentials for the core's later
             * tie-break instead of treating them as a removed peer's leg. */
            bool carry_peer = o->build == FIPS_SETTLE_BUILD_FROM_CARRY;
            if (carry_peer) {
                carry_identity(old, x->prepared);
                if (o->initiator && old->restart.redial) {
                    pending = old->restart;
                    sodium_memzero(&old->restart, sizeof old->restart);
                    x->cancel_candidate = false;
                }
            }
            x->removed = true; x->removed_peer = old->addr;
            x->removed_close = FIPS_REKEY_CLOSE_CrossConnectionMove; x->removed_reason = FIPS_FMP_Other;
            remove_peer_carry(h, old, FIPS_REKEY_CLOSE_CrossConnectionMove,
                false, FIPS_FMP_Other, &scratch->carry, carry_peer);
            ++h->counters.hs_cross_swap;
        }
        if (x->carry_link || o->build == FIPS_SETTLE_BUILD_FROM_CARRY) scratch->facts = scratch->carry;
        else memset(&scratch->facts, 0, sizeof scratch->facts);
        scratch->facts.record = scratch->record;
        fipsd_active_peer *prepared = x->prepared;
        x->prepared = NULL;
        x->created = hs_install_prepared_peer(h, prepared, hs_transport(h, o->pair.transport),
            x->done, lease, x->done->theirs, &scratch->facts, x->ticket);
        x->failed = !x->created;
        if (x->created) {
            if (pending.used) x->created->restart = pending;
        } else if (pending.used) {
            --h->restart_pending;
            x->cancel_candidate = true; x->obsolete_candidate = pending.link.value;
        }
        sodium_memzero(&pending, sizeof pending);
        break;
    }
    case FIPS_SETTLE_OUT_RESET:
        if (o->transition == FIPS_SETTLE_TRANSITION_KEEP) ++h->counters.hs_cross_keep;
        break;
    case FIPS_SETTLE_OUT_RETIRE:
        if (x->poll_dials) {
            for (size_t i = 0; i < h->cfg.peer_capacity; ++i)
                if (h->legs[i].used && h->legs[i].link.value == o->link) {
                    h->legs[i].feedback = HS_DIAL_RETIRED;
                    break;
                }
        }
        if (x->reconcile_candidates) {
            for (size_t i = 0; i < h->cfg.peer_capacity; ++i) {
                peer_rec *r = &h->recs[i];
                if (r->used && r->restart.used && r->restart.link.value == o->link) {
                    restart_forget(h, r);
                    hs_timers_invalidate(h);
                    break;
                }
            }
        }
        break;
    case FIPS_SETTLE_OUT_RELEASE:
    case FIPS_SETTLE_OUT_RETRY:
    case FIPS_SETTLE_OUT_SWAPPED:
    case FIPS_SETTLE_OUT_TURNED:
    case FIPS_SETTLE_OUT_CLOSE:
    case FIPS_SETTLE_OUT_FREE:
        break;  /* runner owns closes/leases */
    case FIPS_SETTLE_OUT_RESEND:
        if (x->poll_dials) {
            const fips_settle_leg *live = fips_settle_leg_get(fips_settle_table_legs(hs_settle_view(h)), o->link);
            /* Retry in the core also flags eligibility; an earlier wake
             * for another leg must not bypass this leg's retry deadline. */
            if (!live || !live->has_next || live->next.ops->compare(x->expiry_at, live->next) < 0) break;
            for (size_t i = 0; i < h->cfg.peer_capacity; ++i) {
                pending_leg *leg = &h->legs[i];
                if (!leg->used || !leg->hs_live || leg->link.value != o->link) continue;
                leg->feedback = leg_resend(h, leg, o->bytes, o->length) ? HS_DIAL_SENT : HS_DIAL_UNSENT;
                break;
            }
        }
        break;
    }
}

/* All expiry paths consult the same core-owned deadline. A found host
 * candidate with no core leg is stale and cannot authenticate a proof. */
static bool restart_expired(handlers *h, peer_rec *rec, fips_instant now)
{
    fips_instant at = restart_deadline(h, &rec->restart);
    if (!at.ops) {
        restart_forget(h, rec);
        hs_timers_invalidate(h);
        return true;
    }
    if (now.ops->compare(now, at) < 0) return false;
    handshake_plan plan = {.h = h, .reconcile_candidates = true, .expiry_at = now};
    const hs_settle_effects effects = {.ctx = &plan, .apply = apply_plan};
    if (hs_settle_reap(h, rec->restart.link.value, now, &effects) != HS_SETTLE_APPLIED)
        FIPSD_ERROR(HMOD, "settlement candidate expiry refused");
    return true;
}

/* LINK_DOWN with the removal's close and reason. Out of line: settle's frame
 * stays live under every settlement's core run, so it carries no notice. */
__attribute__((noinline)) static void link_down(handlers *h, const fips_node_addr *peer,
                                                fips_rekey_close close, fips_fmp_disconnect_reason reason)
{
    fipsd_node_notice n = {.kind = FIPSD_NOTICE_LINK_DOWN, .peer = *peer, .depth = close, .value = reason};
    hs_notice_full(h, &n, NULL, 0);
}
static bool settle(handshake_plan *x, const fips_settle_input *in, fips_instant now, const fips_node_addr *protect)
{
    hs_settle_effects effects = {x, prepare_plan, apply_plan};
    hs_settle_result status = hs_settle_run(x->h, in, now, protect, &effects);
    if (x->prepared) { (void)fipsd_active_peer_destroy(x->prepared); x->prepared = NULL; }
    if (status == HS_SETTLE_BROKEN || x->failed) {
        FIPSD_ERROR(HMOD, "settlement host effect failed after commit");
        if (x->identity) {
            handshake_plan cleanup = {.h = x->h, .close = FIPS_REKEY_CLOSE_Admin, .reason = FIPS_FMP_ResourceExhaustion};
            hs_settle_effects until_clean = {&cleanup, prepare_plan, apply_plan};
            fips_settle_input stop = {.kind = FIPS_SETTLE_IN_ADMIN, .data.peer = x->identity->node_addr};
            (void)hs_settle_run(x->h, &stop, now, NULL, &until_clean);
        }
    }
    if (status == HS_SETTLE_APPLIED) {
        if (x->host_close && !hs_settle_uses(x->h, &x->removed_pair, UINT64_MAX) &&
            !fipsd_peer_table_endpoint(x->h->peers->table, x->removed_pair.transport, &x->removed_pair.addr)) {
            fipsd_transport *t = hs_transport(x->h, x->removed_pair.transport);
            if (t && t->ops->close_connection) t->ops->close_connection(t, &x->removed_pair.addr);
        }
        if (x->cancel_candidate) (void)retire(x->h, x->obsolete_candidate, FIPS_SETTLE_IN_UNSENDABLE, now);
    }
    /* The core batch's Retire/Close and the host's final connection close
     * must precede an observable LinkDown. A crossing leg sharing the
     * connection also retires here, before notifying either endpoint. */
    if (x->removed) {
        if (x->close == FIPS_REKEY_CLOSE_LinkDead || x->close == FIPS_REKEY_CLOSE_Disconnect)
            crossing_leg_end(x->h, &x->removed_peer, &x->removed_pair);
        link_down(x->h, &x->removed_peer, x->removed_close, x->removed_reason);
    }
    if (x->adopt && x->created) hs_path_peer_renew(x->h, x->created);
    if (x->redial && x->created) {
        fips_bloom_peer *p = fips_bloom_state_peer(&x->h->bloom, &x->created->addr);
        if (p) fips_bloom_state_peer_restarted(&x->h->bloom, p);
        x->created->tree_pending = true; x->created->filter_pending = true;
        hs_timers_invalidate(x->h);
        hs_mark_dirty(x->h);
    }
    if (x->created && !x->adopt)
        hs_notice(x->h, FIPSD_NOTICE_LINK_UP, &x->created->addr, NULL, 0);
    return status == HS_SETTLE_APPLIED && !x->failed;
}

static bool retire(handlers *h, uint64_t link, fips_settle_input_kind kind, fips_instant now)
{
    handshake_plan x = {.h = h};
    return settle(&x, &(fips_settle_input){.kind = kind, .data.link = link}, now, NULL);
}

bool hs_settle_feedback(handlers *h, const fips_settle_input *input)
{
    handshake_plan plan = {.h = h};
    return settle(&plan, input, hs_now(h), NULL);
}

/* Every held peer was installed by settlement, so every removal cause is a
 * settlement input: the core's Remove (with its Retire/Close of the link and
 * any candidate legs) drives remove_peer_carry, in plan order. */
static void remove_via(handlers *h, peer_rec *rec, fips_settle_input_kind kind,
    fips_rekey_close why, bool notify_peer, fips_fmp_disconnect_reason reason)
{
    if (!rec->used) return;
    handshake_plan plan = {.h = h, .close = why, .reason = reason, .notify = notify_peer};
    if (!settle(&plan, &(fips_settle_input){.kind = kind, .data.peer = rec->addr}, hs_now(h), NULL))
        FIPSD_ERROR(HMOD, "settlement removal refused");
}
void hs_remove_peer(handlers *h, peer_rec *rec, fips_rekey_close why, bool notify_peer, fips_fmp_disconnect_reason reason)
{
    fips_settle_input_kind kind = why == FIPS_REKEY_CLOSE_LinkDead ? FIPS_SETTLE_IN_DEAD :
        why == FIPS_REKEY_CLOSE_Disconnect ? FIPS_SETTLE_IN_DISCONNECT :
        why == FIPS_REKEY_CLOSE_Admin && reason == FIPS_FMP_ProtocolError ? FIPS_SETTLE_IN_ENDED : FIPS_SETTLE_IN_ADMIN;
    remove_via(h, rec, kind, why, notify_peer, reason);
}
void hs_carrier_lost(handlers *h, peer_rec *rec, bool orphaned)
{
    remove_via(h, rec, orphaned ? FIPS_SETTLE_IN_ORPHANED : FIPS_SETTLE_IN_ENDED,
        FIPS_REKEY_CLOSE_LinkDead, false, FIPS_FMP_TransportFailure);
}
/* Whether `rec` still sends on the connection a DISCONNECTED at (id, addr)
 * ended. The event names an endpoint, not a connection: once the transport
 * holds a newer connection there it is stale, as for a leg
 * (hs_leg_transport_event, nostrc-dyelh), and the peer carries on over the new
 * one, as upstream's peers outlive their connections (nostrc-qi3vl).
 * A replacement that is only dialing is not a live carrier: waiting for
 * that dial can defer the loss until the dial times out and enters backoff. */
static bool carrier_ended(handlers *h, const peer_rec *rec, fips_transport_id id, const fips_transport_addr *addr)
{
    if (fipsd_peer_table_endpoint(h->peers->table, id, addr) != rec->peer) return false;
    fipsd_transport *t = hs_transport(h, id);
    if (!t || !t->ops->connection_state) return true;
    fipsd_transport_connection state = t->ops->connection_state(t, addr);
    return state != FIPSD_TRANSPORT_CONN_CONNECTED;
}
/* A transport's DISCONNECTED at the endpoint `rec` sends on. Frames read
 * before the close may still be opening off the dispatcher, among them the
 * Disconnect a peer sends before it closes (nostrc-zx71h): the loss waits for
 * the opens submitted before it, which complete first (one shard per link),
 * so it cannot overtake what the peer said (nostrc-2fbim). */
void hs_carrier_closed(handlers *h, peer_rec *rec, fips_transport_id id, const fips_transport_addr *addr)
{
    rec->closed_wait = 0;
    if (!carrier_ended(h, rec, id, addr)) return;
    if (rec->link_opens) {
        rec->closed_wait = rec->link_opens; rec->closed_transport = id; rec->closed_addr = *addr;
        return;
    }
    hs_carrier_lost(h, rec, false);
}
/* A link open submitted for record incarnation `serial` of `carrier` has
 * completed, after its frame took effect. */
void hs_link_open_done(handlers *h, const fips_node_addr *carrier, uint64_t serial)
{
    peer_rec *rec = hs_rec_find(h, carrier);
    if (!rec || rec->serial != serial || !rec->link_opens) return;
    --rec->link_opens;
    if (!rec->closed_wait || --rec->closed_wait) return;
    if (carrier_ended(h, rec, rec->closed_transport, &rec->closed_addr)) hs_carrier_lost(h, rec, false);
}
bool hs_disconnect(handlers *h, const fips_node_addr *peer, fips_fmp_disconnect_reason reason, bool notify_peer)
{
    bool any = false;
    peer_rec *rec = hs_rec_find(h, peer);
    if (rec) { remove_via(h, rec, FIPS_SETTLE_IN_ADMIN, FIPS_REKEY_CLOSE_Disconnect, notify_peer, reason); any = true; }
    pending_leg *leg = leg_find(h, peer);
    if (leg) { leg_free(h, leg); any = true; }
    /* An operator disconnect also stops its reconnects (retry_pending.remove). */
    hs_peering_forget(h, peer);
    configured_peer *c = hs_configured_find(h, peer);
    if (c) c->used = false;
    return any;
}
/* Upstream api_unbar: the core clears the bar; a configured reconnect held
 * back for it is due now. */
bool hs_unbar(handlers *h, const fips_node_addr *peer)
{
    fips_instant now = hs_now(h);
    fips_settle_barring b;
    const fips_settle_table *t = hs_settle_view(h);
    if (!t || !fips_settle_gate_barred(fips_settle_table_gates(t), peer, now, &b)) return false;
    handshake_plan plan = {.h = h};
    if (!settle(&plan, &(fips_settle_input){.kind = FIPS_SETTLE_IN_UNBAR, .data.peer = *peer}, now, NULL)) return false;
    char hex[33]; (void)fips_node_addr_format(peer, hex, sizeof hex);
    FIPSD_INFO(HMOD, "Cleared the peer's redial-loop bar (peer=%s)", hex);
    hs_timers_invalidate(h);
    hs_mark_dirty(h); /* show_acl's barred list */
    return true;
}
/* A refused authenticated arrival can release its carrier only when
 * nothing else uses it. A probing Bundle path is also a host reservation
 * even though it does not qualify for the established IK rate bucket. */
static void close_refused_arrival(handlers *h, fipsd_transport *t, const fips_settle_pair *pair)
{
    if (!t->ops->close_connection || hs_settle_uses(h, pair, UINT64_MAX) ||
        fipsd_peer_table_endpoint(h->peers->table, pair->transport, &pair->addr)) return;
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i) {
        const peer_rec *r = &h->recs[i];
        if (r->used && r->path_live &&
            fips_path_set_find(&r->path->set, pair->transport, &pair->addr) != FIPS_PATH_NONE)
            return;
    }
    t->ops->close_connection(t, &pair->addr);
}

static bool msg1(handlers *h, fipsd_transport *t, const fips_transport_addr *from, uint8_t *frame, size_t len)
{
    ++h->counters.hs_msg1;
    fips_instant now = hs_now(h);
    fips_settle_pair pair = {t->id, *from};
    fips_node_addr expected;
    bool has_expected = hs_settle_expected(h, &pair, &expected);
    fips_pending_handshake slot = {0};
    fips_msg1_result admitted = fips_handshake_start(&h->hs_limiter, has_expected ? FIPS_MSG1_ESTABLISHED : FIPS_MSG1_STRANGER, now, &slot);
    if (admitted != FIPS_MSG1_ADMIT) { ++h->counters.hs_rate_limited; return false; }
    bool ok = false;
    fips_fmp_ik_msg1 token = {0};
    fips_rekey_completed done = {0};
    fipsd_peer_ticket ticket = {0};
    bool has_ticket = false;
    fips_rekey_index_lease lease = {0};
    if (!t->accept_connections && !has_expected) { ++h->counters.hs_rejected; goto out; }
    if (!fips_fmp_rekey_read_msg1(&h->local, frame, len, &token)) { ++h->counters.hs_failed; goto out; }
    fips_peer_identity identity;
    if (!hs_peer_identity(h, &token.proof.remote, &identity) || !memcmp(identity.node_addr.bytes, h->me.bytes, 16)) { ++h->counters.hs_rejected; goto out; }
    /* IK authenticates the normalized identity, not freshness. Admission must
     * precede even same-epoch rekey/rebind and restart classification effects. */
    if (has_expected && memcmp(expected.bytes, identity.node_addr.bytes, sizeof(expected.bytes))) {
        ++h->counters.hs_rejected;
        goto out; /* The established pair remains owned by its peer. */
    }
    if (!hs_acl_authorize(h, &identity, "inbound_handshake")) {
        close_refused_arrival(h, t, &pair);
        hs_notice(h, FIPSD_NOTICE_HANDSHAKE_FAILED, &identity.node_addr, NULL, 0); goto out;
    }
    peer_rec *rec = hs_rec_find(h, &identity.node_addr);
    if (rec && rec->restart.used) {
        restart_candidate *c = &rec->restart;
        if (!restart_expired(h, rec, now) && c->msg1.len == len && !memcmp(c->msg1.bytes, frame, len)) {
            if (fips_transport_id_equal(t->id, c->transport)) {
                /* The authenticated exact transcript identifies the leg by
                 * its setup pair. Reply to the actual same-carrier arrival,
                 * not to the old address the leg was opened on. */
                handshake_plan resend = {.h = h, .arrival = {t->id, *from}};
                fips_settle_input arrival = {.kind = FIPS_SETTLE_IN_ARRIVED,
                    .data.arrived = {.from = {c->transport, c->addr}, .bytes = {frame, len}}};
                ok = settle(&resend, &arrival, now, &identity.node_addr) && resend.sent;
            }
            goto out;
        }
    }
    if (!rec) {
        has_ticket = fipsd_peer_table_reserve(h->peers->table, t->id, &ticket) == FIPSD_ADMIT_OK;
        if (!has_ticket) {
            ++h->counters.hs_rejected; METRIC(h, handshake, max_peers);
            close_refused_arrival(h, t, &pair); goto out;
        }
    }
    fips_settle_read read = {.peer = identity.node_addr, .from = pair, .bytes = {frame, len}};
    memcpy(read.epoch, token.proof.epoch, sizeof(read.epoch));
    memcpy(read.ephemeral, token.proof.ephemeral, sizeof(read.ephemeral));
    handshake_plan plan = {.h = h, .arrival = read.from};
    fips_settle_input input = {.kind = FIPS_SETTLE_IN_MSG1, .data.msg1 = {.read = read, .reachable = true}};
    if (!settle(&plan, &input, now, NULL)) goto out;
    if (plan.rejected) { close_refused_arrival(h, t, &pair); goto out; }
    bool replacing = false, redial = false;
    if (plan.rekey && rec) {
        link_exec_result r = {0};
        fips_rekey_input in = {.kind = FIPS_REKEY_IN_PeerMsg1, .tok = &token.proof,
            .on_link = plan.on_link, .reachable = true, .heard = plan.heard};
        ok = hs_link_step(h, rec, in, from, frame, len, &r);
        if (r.teardown && rec->used) { hs_remove_peer(h, rec, FIPS_REKEY_CLOSE_Admin, false, FIPS_FMP_ProtocolError); goto out; }
        if (!r.replace && !r.redial) goto out;
        replacing = r.replace; redial = r.redial;
        input = (fips_settle_input){.kind = redial ? FIPS_SETTLE_IN_REDIAL : FIPS_SETTLE_IN_STAGE_REPLACE,
            .data.read = read};
        if (!settle(&plan, &input, now, NULL)) { ok = false; goto out; }
        if (plan.rejected) { ok = false; close_refused_arrival(h, t, &pair); goto out; }
    }
    if (!plan.asked) goto out;
    uint64_t link = plan.link;
    bool beside = plan.beside;
    if (beside && (!rec || len > FIPS_REKEY_WIRE_MAX)) goto abandon;
    if (redial) {
        fips_rekey_digest ephemeral;
        memcpy(ephemeral.bytes, token.proof.ephemeral, sizeof(ephemeral.bytes));
        fips_rekey *m = fipsd_active_peer_link_machine(rec->peer);
        fips_rekey_record_push(&m->record, ephemeral);
    }
    fips_rekey_env env; hs_env(h, &env, t->id.value);
    if (!fips_rekey_allocate(env.indices, &lease)) goto abandon;
    uint32_t index = lease.index;
    fips_rekey_wire msg2 = {0};
    if (!fips_fmp_rekey_profile.msg1_answer(&token, &h->local, (fips_rekey_index){index, true}, &done, &msg2)) {
        ++h->counters.hs_failed; goto abandon;
    }
    input = (fips_settle_input){.kind = FIPS_SETTLE_IN_HELLO, .data.hello = {
        .link = link, .msg2 = {msg2.bytes, msg2.len}, .lease = &lease}};
    plan.reconcile_candidates = beside;
    if (!settle(&plan, &input, now, beside ? &identity.node_addr : NULL) || lease.live) goto abandon;
    if (beside && rec->restart.used) goto abandon; /* the older owner must have retired */
    if (!plan.sent) { (void)retire(h, link, FIPS_SETTLE_IN_UNSENDABLE, now); goto out; }
    input = (fips_settle_input){.kind = FIPS_SETTLE_IN_SENT, .data.link = link};
    plan.identity = &identity; plan.done = &done; plan.ticket = &ticket;
    plan.expect_install = !beside;
    plan.setup_msg1 = frame; plan.setup_msg1_len = len; plan.setup_msg2 = &msg2;
    if (!settle(&plan, &input, now, beside ? &identity.node_addr : NULL)) {
        (void)retire(h, link, FIPS_SETTLE_IN_UNSENDABLE, now);
        goto out;
    }
    if (beside) {
        restart_candidate *c = &rec->restart;
        *c = (restart_candidate){.used = true, .replace = replacing, .redial = redial, .done = done,
            .index = index, .transport = t->id, .addr = *from, .link = {link}, .msg2 = msg2};
        sodium_memzero(&done, sizeof done);
        memcpy(c->msg1.bytes, frame, len); c->msg1.len = len;
        memcpy(c->ephemeral, token.proof.ephemeral, sizeof(c->ephemeral));
        ++h->restart_pending; hs_timers_invalidate(h);
        if (redial) METRIC(h, handshake, redials); else METRIC(h, handshake, restarts_held);
    }
    ok = beside || plan.created;
    sodium_memzero(&msg2, sizeof msg2);
    goto out;
abandon:
    (void)settle(&plan, &(fips_settle_input){.kind = FIPS_SETTLE_IN_ABANDON, .data.abandon = {.link = link, .authorized = true}}, now, NULL);

out:
    if (lease.live) { uint32_t index; if (fips_rekey_index_lease_release(&lease, &index)) (void)fips_index_allocator_free(&h->indices, (fips_session_index){index}); }
    if (has_ticket) fipsd_peer_budget_release(&ticket);
    fips_rekey_completed_clear(&done);
    fips_fmp_rekey_msg1_clear(&token);
    fips_pending_handshake_release(&slot);
    return ok;
}
static bool candidate_pair(handlers *h, const peer_rec *rec, const restart_candidate *c,
    const fips_settle_pair *from)
{
    if (fips_transport_id_equal(c->transport, from->transport)) return true;
    return c->redial && hs_settle_on_link(h, from, fipsd_active_peer_info(rec->peer)->link.value);
}

/* Resolve a candidate index without ever publishing its keys as the peer's
 * live epoch. Workers receive only a key clone; the dispatcher owns admission. */
bool hs_restart_frame(handlers *h, fipsd_transport *t, const fips_transport_addr *from,
    const uint8_t *frame, size_t len, const fips_fmp_encrypted_header *header)
{
    if (!h->restart_pending) return false;
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i) {
        peer_rec *rec = &h->recs[i]; restart_candidate *c = &rec->restart;
        if (!rec->used || !c->used || c->index != header->receiver_idx.value) continue;
        fips_instant now = hs_now(h);
        if (restart_expired(h, rec, now)) return true;
        /* Other transports may prove adoption only on an attributed held pair. */
        if (!candidate_pair(h, rec, c, &(fips_settle_pair){t->id, *from})) return false;
        size_t aad = FIPS_FRAMING_FMP_ESTABLISHED_HEADER_SIZE;
        if (len < aad + FIPS_NOISE_TAG_SIZE || len > FIPSD_DP_WIRE) return true;
        fipsd_dp_packet *p = fipsd_dp_acquire(h);
        if (!p) return true;
        p->restart = true; p->peer = p->carrier = rec->addr; p->tag = c->link.value;
        p->transport = t->id; p->endpoint = *from; p->body = aad; p->wire_size = len;
        p->k = (header->flags & FIPS_FMP_FLAG_KEY_EPOCH) != 0;
        p->ce = (header->flags & FIPS_FMP_FLAG_CE) != 0;
        if (fips_noise_session_recv_cipher_clone(&c->done.session, &p->job.key) != FIPS_NOISE_OK) {
            fipsd_crypto_job_destroy(&p->job); return true;
        }
        memcpy(p->ad, frame, aad); memcpy(p->input, frame + aad, len - aad);
        p->job.operation = FIPSD_CRYPTO_OPEN; p->job.counter = header->counter; p->job.token = c->index;
        p->job.ad = p->ad; p->job.ad_size = aad; p->job.input = p->input; p->job.input_size = len - aad;
        p->job.output = p->output + aad; p->job.capacity = FIPSD_DP_WIRE - aad;
        p->job.worker_counts = h->dataplane->stats.opened;
        p->job.shard = fipsd_dp_shard(&rec->addr, false);
        (void)fipsd_dp_submit(h, p);
        return true;
    }
    return false;
}
/* The eviction gate. A frame that authenticates under the candidate's keys
 * proves the sender holds the msg1 ephemeral AND processed our fresh msg2; a
 * recording of an earlier epoch can do neither. Only then is the incumbent
 * closed, and the proving frame is the new link's first authenticated input. */
bool hs_restart_result(handlers *h, const fipsd_crypto_job *j)
{
    fipsd_dp_packet *p = j->owner;
    if (!h->running) { ++h->dataplane->stats.stale; return true; }
    peer_rec *rec = hs_rec_find(h, &p->peer);
    restart_candidate *c = rec ? &rec->restart : NULL;
    if (!c || !c->used || c->link.value != p->tag || c->index != j->token) {
        /* A sibling frame overtaken by the confirmation now names the promoted
         * link: re-enter the ordinary path under the published keys and replay
         * window. The link id (p->tag) pins it to this candidate's promotion. */
        if (rec && j->result == FIPS_NOISE_OK &&
            (fipsd_active_peer_info(rec->peer)->link.value == p->tag || rec->confirmed_leg == p->tag) &&
            hs_index_lookup(h, p->transport.value, (uint32_t)j->token) == rec &&
            p->body <= p->wire_size && p->wire_size <= sizeof h->in_wire) {
            memcpy(h->in_wire, p->ad, p->body); memcpy(h->in_wire + p->body, p->input, p->wire_size - p->body);
            (void)fipsd_dp_open(h, rec, NULL, p->transport, &p->endpoint, h->in_wire, p->wire_size);
            return true;
        }
        ++h->dataplane->stats.stale; return true;
    }
    fips_instant now = hs_now(h);
    if (restart_expired(h, rec, now)) { ++h->dataplane->stats.stale; return true; }
    /* Upstream redial_frame: a frame at a pending redial's index that does
     * not open under its session changes nothing and charges no peer. */
    bool opened = j->result == FIPS_NOISE_OK && fips_fmp_rekey_profile.keys->fresh(&c->done.session, j->counter);
    if (!opened && c->redial) { METRIC(h, dataplane, redial_unopened); return true; }
    if (j->result != FIPS_NOISE_OK) {
        ++h->dataplane->stats.authentication_failed; fipsd_dp_reject_frame(h, FIPSD_DP_AUTH); return true;
    }
    if (!opened) { fipsd_dp_reject_frame(h, FIPSD_DP_REPLAY); return true; }
    /* Admission is rechecked at confirmation (A1): a reload while msg2 was in
     * flight must not let a now-denied candidate evict the incumbent. */
    fips_peer_identity identity = fipsd_active_peer_info(rec->peer)->identity;
    if (!hs_acl_authorize(h, &identity, "inbound_confirmation")) {
        hs_notice(h, FIPSD_NOTICE_HANDSHAKE_FAILED, &identity.node_addr, NULL, 0);
        restart_clear(h, rec, now); return true;
    }
    if (!candidate_pair(h, rec, c, &(fips_settle_pair){p->transport, p->endpoint})) {
        ++h->dataplane->stats.stale; return true;
    }
    if (!hs_transport(h, c->transport)) { restart_clear(h, rec, now); return true; }

    restart_candidate confirmed = *c;
    fips_settle_pair leg_to = {confirmed.transport, confirmed.addr};
    fipsd_peer_ticket ticket = {0};
    handshake_plan plan = {.h = h, .identity = &identity, .done = &confirmed.done,
        .ticket = &ticket, .link = confirmed.link.value, .expect_install = true, .carry_link = confirmed.replace,
        .redial = confirmed.redial, .reconcile_candidates = true,
        .close = FIPS_REKEY_CLOSE_Admin, .reason = FIPS_FMP_Other, .leg_to = &leg_to, .seen = rec->seen};
    plan.setup_msg1 = confirmed.msg1.bytes; plan.setup_msg1_len = confirmed.msg1.len; plan.setup_msg2 = &confirmed.msg2;
    const fips_settle_gates *gates = fips_settle_table_gates(hs_settle_view(h));
    plan.has_looping = fips_settle_gate_looping(gates, &rec->addr, &plan.looping);
    plan.has_flipping = fips_settle_gate_flipping(gates, &rec->addr, &plan.flipping);
    fips_settle_input proof = {.kind = FIPS_SETTLE_IN_LEG_HEARD,
        .data.leg_heard = {.link = confirmed.link.value, .from = {p->transport, p->endpoint},
            .seen = {.readable = rec->seen.readable, .unreadable = rec->seen.unreadable,
                .has_lastbad = rec->seen.has_lastbad}}};
    if (rec->seen.has_lastbad)
        proof.data.leg_heard.seen.lastbad = rec->seen.lastbad.ops->saturating_duration_since(rec->seen.lastbad, rec->established_at);
    fips_node_addr held = rec->addr;
    bool committed = settle(&plan, &proof, now, NULL);
    peer_rec *created = plan.created;
    if (!committed && rec->used && rec->restart.used) restart_clear(h, rec, now);
    if (created && confirmed.redial && !plan.adopt) {
        fips_settle_input live_path = {.kind = FIPS_SETTLE_IN_STATE, .data.state = {
            .link = confirmed.link.value, .pair = {p->transport, p->endpoint}, .proven = FIPS_SETTLE_LIVE}};
        (void)hs_settle_feedback(h, &live_path);
    }
    if (created && plan.reopen_session && hs_session_redial(h, &created->addr))
        METRIC(h, handshake, redial_session_reopens);
    if (created && plan.adopt) METRIC(h, handshake, redials_adopted);
    else if (created && plan.removed && plan.removed_why == FIPS_SETTLE_WHY_RESTART) METRIC(h, handshake, restarts_proven);
    else if (created) METRIC(h, handshake, redials_proven);
    if (committed && plan.looped) hs_peering_barred(h, &held);
    if (created) {
        memcpy(p->output, p->ad, p->body);
        size_t len = p->body + j->output_size;
        uint64_t tag = 0;
        (void)fips_rekey_tag(fipsd_active_peer_link_machine(created->peer), FIPS_REKEY_Current, &tag);
        fips_rekey_input in = {.kind = FIPS_REKEY_IN_AuthenticatedFrame, .tag = tag,
            .buf = p->output, .bytes = p->output, .len = len,
            .hint = {j->counter, p->k, (uint32_t)j->token, p->body}};
        link_exec_result result = {.counter = j->counter};
        (void)hs_link_step(h, created, in, &p->endpoint, p->output, len, &result);
        if (result.teardown) hs_remove_peer(h, created, FIPS_REKEY_CLOSE_Admin, false, FIPS_FMP_ProtocolError);
        else if (result.delivered && result.begin <= result.end && result.end <= len) {
            p->tag = result.epoch;
            fipsd_dp_link_deliver(h, created, p, p->output + result.begin, result.end - result.begin);
        }
    } else {
        if (ticket.owner) fipsd_peer_budget_release(&ticket);
        if (!plan.looped) ++h->counters.hs_failed;
    }
    fips_rekey_completed_clear(&confirmed.done); sodium_memzero(&confirmed, sizeof confirmed);
    hs_mark_dirty(h);
    return true;
}
static bool msg2(handlers *h, fipsd_transport *t, const fips_transport_addr *from, uint8_t *frame, size_t len)
{
    ++h->counters.hs_msg2;
    fips_fmp_msg2_header header;
    if (!fips_fmp_msg2_header_parse(frame, len, &header)) return false;
    pending_leg *leg = NULL;
    for (size_t i = 0; i < h->cfg.peer_capacity && !leg; ++i) {
        pending_leg *l = &h->legs[i];
        if (l->used && l->hs_live && l->index == header.receiver_idx.value &&
            fips_transport_id_equal(l->transport, t->id)) leg = l;
    }
    if (!leg) {
        /* A rekey reply for an established link resolves through its index. */
        peer_rec *rec = hs_index_lookup(h, t->id.value, header.receiver_idx.value);
        if (!rec) {
            /* No pending dial and no link holds the index: a late copy after
             * the dial completed or was given up, or a stranger's. */
            FIPSD_DEBUG(HMOD, "No pending outbound handshake for index %u", (unsigned)header.receiver_idx.value);
            ++h->counters.frames_dropped; METRIC(h, handshake, unknown_connection); return false;
        }
        /* The indexed link already pins an authenticated identity. Refuse
         * revoked peers before the rekey machine authenticates/transitions. */
        if (!hs_acl_authorize(h, &fipsd_active_peer_info(rec->peer)->identity, "outbound_rekey")) return false;
        link_exec_result r = {0};
        const fipsd_peer_info *info = fipsd_active_peer_info(rec->peer);
        bool on_link = hs_settle_on_link(h, &(fips_settle_pair){t->id, *from}, info->link.value);
        fips_rekey_input in = {.kind = FIPS_REKEY_IN_Reply, .bytes = frame, .buf = frame, .len = len,
            .on_link = on_link};
        /* The machine judges the reply and hs_metrics_rekey counts what it
         * refuses, as upstream's msg2_to_link does: a late or duplicate copy
         * (LateReply/UnknownAttempt/UnknownIndex) as unknown_connection, a
         * reply that fails its read (ReplyUnauthenticated) as bad_state with
         * the rekey cycle kept. Nothing else changes for either. */
        bool ok = hs_link_step(h, rec, in, from, frame, len, &r);
        if (r.teardown && rec->used) hs_remove_peer(h, rec, FIPS_REKEY_CLOSE_Admin, false, FIPS_FMP_ProtocolError);
        return ok;
    }
    const fips_settle_leg *dial = fips_settle_leg_get(fips_settle_table_legs(hs_settle_view(h)), leg->link.value);
    if (!leg->hs_live || !dial) return false;
    fips_instant arrival_at = hs_now(h);
    if (dial->deadline.ops->compare(arrival_at, dial->deadline) >= 0) {
        dial_reaped(h, leg); /* the poll's reap, met first by a late msg2 */
        return false;
    }
    fips_rekey_read read = {0};
    bool ok = fips_fmp_rekey_profile.reply(&leg->hs, &h->local, frame, len, &read);
    if (!ok) {
        /* Nothing authenticated this msg2 before the read and the index it
         * names travels in cleartext in our msg1, so it may be a forgery: the
         * leg keeps its attempt, and the genuine msg2 can still complete it. */
        FIPSD_DEBUG(HMOD, "msg2 did not authenticate, keeping the handshake attempt");
        METRIC(h, handshake, bad_state);
        ++h->counters.hs_failed; sodium_memzero(&read, sizeof read); return false;
    }
    if (memcmp(read.done.remote.bytes, leg->expected.pubkey.bytes, 32)) {
        /* Authenticated as a different node than the one dialed. */
        METRIC(h, handshake, bad_state);
        ++h->counters.hs_rejected;
        fips_rekey_completed_clear(&read.done); sodium_memzero(&read, sizeof read);
        handshake_failed(h, &leg->expected.node_addr, &leg->link); leg_free(h, leg);
        return false;
    }
    /* Upstream OutboundHandshake recheck catches policy changes during IK. */
    if (!hs_acl_authorize(h, &leg->expected, "outbound_handshake")) {
        fips_rekey_completed_clear(&read.done); sodium_memzero(&read, sizeof read);
        handshake_failed(h, &leg->expected.node_addr, &leg->link); leg_free(h, leg); return false;
    }
    fips_instant now = hs_now(h);
    peer_rec *incumbent = hs_rec_find(h, &leg->expected.node_addr);
    fips_fmp_epoch old_epoch = incumbent ? link_epoch(incumbent) : (fips_fmp_epoch){0};
    bool changed_epoch = old_epoch.present && memcmp(old_epoch.bytes, read.done.epoch, sizeof(old_epoch.bytes));
    restart_candidate crossed = {0};
    fipsd_peer_ticket crossed_ticket = {0};
    if (changed_epoch && incumbent->restart.used) {
        restart_candidate *c = &incumbent->restart;
        if (!restart_expired(h, incumbent, now) && !c->replace && !c->redial &&
            !memcmp(c->done.epoch, read.done.epoch, sizeof(read.done.epoch)))
            crossed = *c;
    }
    handshake_plan plan = {.h = h, .identity = &leg->expected, .done = &read.done,
        .ticket = &leg->ticket, .link = leg->link.value, .expect_install = true,
        .crossed_restart = crossed.used ? &crossed : NULL, .crossed_ticket = &crossed_ticket,
        .setup_from_leg = true};
    fips_settle_input in = {.kind = FIPS_SETTLE_IN_MSG2,
        .data.msg2 = {.link = leg->link.value, .from = {t->id, *from}}};
    memcpy(in.data.msg2.epoch, read.done.epoch, sizeof(in.data.msg2.epoch));
    bool committed = settle(&plan, &in, now, NULL);
    /* The restart's leg won this dial's tie-break: its msg2 proved it. */
    if (plan.created && crossed.used && plan.link == crossed.link.value) METRIC(h, handshake, restarts_proven);
    if (crossed_ticket.owner) fipsd_peer_budget_release(&crossed_ticket);
    fips_rekey_completed_clear(&crossed.done); sodium_memzero(&crossed, sizeof crossed);
    fips_rekey_completed_clear(&read.done); sodium_memzero(&read, sizeof read);
    if (!committed || plan.rejected) handshake_failed(h, &leg->expected.node_addr, &leg->link);
    leg_free(h, leg);
    return committed && !plan.rejected;
}
bool hs_handshake_frame(handlers *h, fipsd_transport *t, const fips_transport_addr *from, uint8_t *frame, size_t len, int phase)
{ hs_timers_invalidate(h); return phase == 1 ? msg1(h, t, from, frame, len) : msg2(h, t, from, frame, len); }

bool hs_peer_effects(handlers *h, fipsd_active_peer *peer, const fipsd_peer_actions *actions)
{
    peer_rec *rec = hs_rec_by_peer(h, peer);
    if (!rec) return true;
    bool remove = false;
    for (size_t i = 0; i < actions->count && rec->used; ++i) {
        switch (actions->items[i].kind) {
        case FIPSD_PEER_SEND_HEARTBEAT: {
            uint8_t hb = FIPS_LINK_Heartbeat;
            if (hs_link_send(h, rec, &hb, 1)) ++h->counters.heartbeats_sent;
            break;
        }
        case FIPSD_PEER_POLL_LINK: {
            FIPSD_INSTR_GATE(rekey_on);
            FIPSD_INSTR_BEGIN(rekey_on, rekey_start);
            link_exec_result r = {0};
            (void)hs_link_step(h, rec, (fips_rekey_input){.kind = FIPS_REKEY_IN_Poll}, NULL, NULL, 0, &r);
            FIPSD_INSTR_END(rekey_on, rekey_start, POLL_LINK_REKEYS);
            if (r.teardown) remove = true;
            break;
        }
        }
    }
    /* The link machine's own teardown; link death and disconnects are
     * settlement removals (hs_remove_peer / hs_carrier_lost). */
    if (remove && rec->used) hs_remove_peer(h, rec, FIPS_REKEY_CLOSE_Admin, false, FIPS_FMP_ProtocolError);
    return true;
}
fips_instant hs_legs_next(handlers *h, fips_instant now)
{
    fips_instant at = {0};
    const fips_settle_table *table = hs_settle_view(h);
    if (table) (void)fips_settle_legs_next_wake(fips_settle_table_legs(table), &at);
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i) {
        const pending_leg *leg = &h->legs[i];
        if (leg->used && !leg->hs_live) at = hs_instant_min(at, leg->connect_deadline);
    }
    return hs_instant_min(at, hs_peering_next(h, now));
}
static void poll_ik(handlers *h, fips_instant now)
{
    const fips_settle_table *table = hs_settle_view(h);
    fips_instant due;
    if (table && fips_settle_legs_next_wake(fips_settle_table_legs(table), &due) && due.ops->compare(now, due) >= 0) {
        handshake_plan plan = {.h = h, .reconcile_candidates = true,
            .expiry_at = now, .poll_dials = true};
        const hs_settle_effects effects = {.ctx = &plan, .apply = apply_plan};
        if (hs_settle_poll(h, now, &effects) != HS_SETTLE_APPLIED)
            FIPSD_ERROR(HMOD, "settlement handshake poll refused");
    }
}
bool hs_legs_poll(handlers *h, fips_instant now)
{
    FIPSD_INSTR_GATE(timer_on);
    FIPSD_INSTR_BEGIN(timer_on, timer_start);
    FIPSD_INSTR_BEGIN(timer_on, pending_start);
    poll_ik(h, now);
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i) {
        pending_leg *leg = &h->legs[i];
        if (!leg->used) continue;
        if (leg->feedback == HS_DIAL_RETIRED) {
            leg->settled = false; /* terminal output already freed the lease and carrier */
            dial_reaped(h, leg);
        } else if (!leg->hs_live && leg->connect_deadline.ops->compare(now, leg->connect_deadline) >= 0) {
            dial_lost(h, leg, true);
        } else if (leg->feedback != HS_DIAL_IDLE) {
            fips_settle_input_kind kind = leg->feedback == HS_DIAL_SENT ? FIPS_SETTLE_IN_SENT : FIPS_SETTLE_IN_SEND_FAILED;
            leg->feedback = HS_DIAL_IDLE;
            (void)retire(h, leg->link.value, kind, now);
            hs_mark_dirty(h);
        }
    }
    FIPSD_INSTR_END(timer_on, pending_start, POLL_PENDING_CONNECTS);
    hs_peering_poll(h, now);
    FIPSD_INSTR_RETURN(timer_on, timer_start, CHECK_TIMEOUTS, true);
}
bool hs_dial_configured(handlers *h)
{
    GoRefPtr cfg = fipsd_node_config(h->ctx);
    const fipsd_config *c = cfg.ptr;
    bool ok = c != NULL;
    size_t count = c ? fipsd_config_count(fipsd_config_get(c, "peers")) : 0;
    for (size_t i = 0; i < count; ++i) {
        char path[64];
        snprintf(path, sizeof path, "peers.%zu.npub", i);
        const char *npub = fipsd_config_string(fipsd_config_get(c, path));
        snprintf(path, sizeof path, "peers.%zu.connect_policy", i);
        const char *policy = fipsd_config_string(fipsd_config_get(c, path));
        if (!npub || (policy && strcmp(policy, "auto_connect"))) continue;
        snprintf(path, sizeof path, "peers.%zu.auto_reconnect", i);
        const fipsd_config_value *reconnect = fipsd_config_get(c, path);
        fips_peer_identity identity;
        if (fips_peer_identity_from_npub(h->secp, npub, strlen(npub), &identity) != FIPS_IDENTITY_OK) continue;
        (void)fipsd_identity_cache_put(&h->identities, identity, hs_wall_ms(h));
        snprintf(path, sizeof path, "peers.%zu.addresses", i);
        const fipsd_config_value *addresses = fipsd_config_get(c, path);
        size_t n = fipsd_config_count(addresses);
        for (size_t j = 0; j < n; ++j) {
            const fipsd_config_value *a = fipsd_config_at(addresses, j);
            const char *tname = fipsd_config_string(fipsd_config_member(a, "transport"));
            const char *text = fipsd_config_string(fipsd_config_member(a, "addr"));
            if (!tname || !text) continue;
            fipsd_transport *t = NULL;
            for (size_t k = 0; k < h->registry->count && !t; ++k)
                if (!strcmp(h->registry->items[k]->name, tname) || !strcmp(h->registry->items[k]->type, tname)) t = h->registry->items[k];
            if (!t) continue;
            configured_peer *slot = hs_configured_find(h, &identity.node_addr);
            for (size_t k = 0; k < h->cfg.peer_capacity && !slot; ++k) if (!h->configured[k].used) slot = &h->configured[k];
            if (!slot) continue;
            slot->used = true; slot->identity = identity; slot->transport = t->id;
            slot->auto_reconnect = !reconnect || fipsd_config_bool(reconnect);
            if (fipsd_transport_parse_address(t, text, &slot->addr) != FIPS_OK) { slot->used = false; continue; }
            break; /* first usable address; path intake owns the rest (Tier B4) */
        }
    }
    go_refptr_release(&cfg);
    /* The mandatory floor dials every auto-connect peer not linked or dialling. */
    hs_peering_startup(h);
    return ok;
}
void hs_close_all(handlers *h)
{
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i)
        if (h->recs[i].used) hs_remove_peer(h, &h->recs[i], FIPS_REKEY_CLOSE_Shutdown, true, FIPS_FMP_Shutdown);
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i) if (h->legs[i].used) leg_free(h, &h->legs[i]);
}
