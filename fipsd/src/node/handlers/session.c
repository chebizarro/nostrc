/* FSP sessions (upstream handlers/session.rs): the session table owns one XK
 * machine per remote address; SessionDatagrams for us are classified by the
 * strict FSP ingress gate and stepped through fips_fsp_rekey_receive or the
 * table's inbound answer; datagrams for others are routed by fips_router_route
 * and re-sealed on the next hop's link. Pending application datagrams wait,
 * bounded, for the first handshake or a coordinate lookup. */
#include "node/handlers/internal.h"
#include "ipv6/link.h"
#include "native/protocol.h"

bool hs_session_init(handlers *h)
{
    fips_session_table_init(&h->sessions, h->session_entries, h->cfg.session_capacity);
    return true;
}
session_ext *hs_session_ext(handlers *h, const fips_session_entry *entry)
{
    if (!entry || entry < h->session_entries || entry >= h->session_entries + h->cfg.session_capacity) return NULL;
    return &h->session_ext[entry - h->session_entries];
}
static session_ext *ext_init(handlers *h, fips_session_entry *entry, const fips_node_addr *peer, bool initiator)
{
    session_ext *x = hs_session_ext(h, entry);
    h->dataplane->needs_publish = true;
    pending_datagram *pending = x->pending; size_t cap = x->pending_capacity;
    /* A queue left by a prior tenant of this index never survives into the new one. */
    if (pending && x->pending_len) hs_wipe(h, FIPSD_WIPE_PENDING_CLOSED, pending, x->pending_len * sizeof *pending);
    memset(x, 0, sizeof *x);
    x->pending = pending; x->pending_capacity = cap;
    x->used = true; x->peer = *peer; x->is_initiator = initiator; x->created = hs_now(h); x->last_data = x->created;
    x->mmp_live = fips_mmp_session_init(&x->mmp, h->cfg.core.session_mmp_mode, h->cfg.core.session_mmp_log_interval_secs,
        h->cfg.core.session_mmp_window ? h->cfg.core.session_mmp_window : FIPS_MMP_DEFAULT_OWD_WINDOW_SIZE,
        initiator, x->owd, 64) == FIPS_OK;
    return x;
}
/* Setup return-route hint entrypoint, shared with transit coordinate intake.
 * This is not a session-authenticated statement: existing verified coordinates
 * are preserved, and the authenticated carrier funds bounded hint placement. */
static void warm_coords(handlers *h, peer_rec *from, const fips_node_addr *key, const fips_fsp_coords *coords)
{
    fipsd_dp_hint(h, from, key, *coords);
}
/* Destination coordinates: a direct peer's tree position, else the cache. */
static bool dest_coords(handlers *h, const fips_node_addr *dest, session_ext *x)
{
    const fips_tree_coordinate *c = hs_tree_peer_coords(h, dest);
    if (c && c->len) {
        size_t n = c->len < FIPSD_HANDLERS_COORD_ADDRS ? c->len : FIPSD_HANDLERS_COORD_ADDRS;
        for (size_t i = 0; i < n; ++i) x->dest_coords[i] = c->entries[i].node_addr;
        x->dest_count = n; x->has_dest_coords = true; return true;
    }
    uint16_t mtu;
    if (hs_cache_lookup(h, dest, x->dest_coords, FIPSD_HANDLERS_COORD_ADDRS, &x->dest_count, &mtu)) { x->has_dest_coords = true; return true; }
    return false;
}
/* Whether dest_coords would find coordinates for dest, without copying them
 * (it touches the cache entry as dest_coords does). The send path and the tick
 * only ask; a session_ext to receive them is ~33 KB, which put those frames at
 * ~36 KB on the dispatcher's fiber stack (nostrc-ulogl). */
static bool dest_known(handlers *h, const fips_node_addr *dest)
{
    const fips_tree_coordinate *c = hs_tree_peer_coords(h, dest);
    if (c && c->len) return true;
    size_t count; uint16_t mtu;
    return hs_cache_lookup(h, dest, NULL, 0, &count, &mtu);
}
static bool peer_key_for(handlers *h, const fips_node_addr *dest, fips_peer_key *out)
{
    fipsd_active_peer *p = fipsd_peer_table_find(h->peers->table, dest);
    if (p) { *out = fips_peer_key_from_xonly(&fipsd_active_peer_info(p)->identity.pubkey); return true; }
    const fips_peer_identity *id = fipsd_identity_cache_touch(&h->identities, fips_node_addr_prefix(dest), hs_wall_ms(h));
    if (!id) return false;
    *out = fips_peer_key_from_xonly(&id->pubkey);
    return true;
}
static fips_rekey_route_handle route_of(handlers *h, peer_rec *rec) { return rec ? (fips_rekey_route_handle)(rec - h->recs) + 1 : 0; }

bool hs_route_datagram(handlers *h, const fips_session_datagram *dg, const fips_node_addr *exclude, bool incoming_ce)
{
    return fipsd_dp_route(h, dg, exclude, incoming_ce, NULL);
}
/* Seal one session message under the current epoch and route it. */
static bool send_message(handlers *h, fips_session_entry *entry, uint8_t msg_type, const uint8_t *body, size_t len,
                         uint64_t host_attempt)
{
    fips_rekey_sealed s = {0};
    fips_rekey_seal_refusal refusal = fips_rekey_seal(&entry->machine, hs_now(h), &s);
    if (refusal != FIPS_REKEY_SEAL_OK) { ++h->counters.send_failed; return false; }
    /* A seal advances the send counter, which can bring a rekey forward. */
    hs_timers_fold_session(h, entry);
    uint32_t ts = (uint32_t)(s.elapsed.secs * 1000 + s.elapsed.nanos / 1000000);
    fips_writer w; fips_writer_init(&w, h->session_plain, sizeof h->session_plain);
    bool ok = fips_fsp_prepend_inner_header(ts, msg_type, 0, body, len, &w, NULL) == FIPS_OK &&
        fipsd_dp_seal(h, NULL, entry, &s, h->session_plain, fips_writer_len(&w), false,
            (fips_transport_id){0}, NULL, false, NULL, host_attempt);
    if (!ok) hs_mmp_session_unsent(h, &entry->peer, s.tag, s.counter);
    fips_rekey_sealed_clear(&s);
    /* fipsd_dp_seal copied the plaintext into its pooled packet (or refused). */
    hs_wipe(h, FIPSD_WIPE_SCRATCH, h->session_plain, fips_writer_len(&w));
    if (!ok) ++h->counters.send_failed;
    return ok;
}
bool hs_session_send_message(handlers *h, fips_session_entry *entry, session_ext *x, uint8_t msg_type, const uint8_t *body, size_t len)
{
    (void)x; /* completion owns MMP accounting and DataSent */
    return send_message(h, entry, msg_type, body, len, 0);
}

/* A datagram for a direct peer, which routing always sends on that peer's
 * own link, is refused before the session AEAD too when that link's lane
 * would refuse it now (fipsd_dp_link_send_ce's admission). */
static bool link_refuses(handlers *h, const fips_node_addr *dest)
{
    peer_rec *rec = hs_rec_find(h, dest);
    if (!rec) return false;
    const fipsd_peer_info *info = fipsd_active_peer_info(rec->peer);
    fipsd_transport *t = hs_transport(h, info->transport);
    return t && fipsd_transport_lane_admit(t, FIPSD_TRANSPORT_LANE_DATA, &info->addr) != 0;
}
static bool send_data(handlers *h, fips_session_entry *entry, session_ext *x, uint16_t sp, uint16_t dp, const uint8_t *payload,
                      size_t len, uint64_t host_attempt)
{
    if (link_refuses(h, &entry->peer)) { ++h->counters.send_failed; return false; }
    uint8_t body[FIPSD_HANDLERS_DATAGRAM_MAX + 4];
    fips_writer w; fips_writer_init(&w, body, sizeof body);
    bool ok = fips_fsp_port_header_encode((fips_fsp_port_header){sp, dp}, &w, NULL) == FIPS_OK &&
        fips_writer_write_bytes(&w, payload, len, NULL) == FIPS_OK &&
        send_message(h, entry, FIPS_SESSION_DataPacket, body, fips_writer_len(&w), host_attempt);
    hs_wipe(h, FIPSD_WIPE_SCRATCH, body, fips_writer_len(&w));
    if (!ok) return false;
    METRIC(h, native, sent_datagrams); METRIC_ADD(h, native, sent_bytes, len);
    ++x->sent; ++h->counters.sess_data_out; x->last_data = hs_now(h);
    fips_session_note_activity(entry, hs_now(h));
    return true;
}
/* The native socket reader already enforces its local payload ceiling. The
 * dispatch owner also checks the current path before accepting or replaying
 * a native datagram; the reserved-port host adapters own their own limits. */
static bool native_oversize(handlers *h, const fips_node_addr *dest, const session_ext *x,
                            uint16_t sp, uint16_t dp, size_t len)
{
    if (sp <= FIPSD_NATIVE_PORT_STANDARD_MAX || dp <= FIPSD_NATIVE_PORT_STANDARD_MAX) return false;
    uint16_t mtu = fipsd_dp_mtu_get(h->dataplane, dest);
    if (x && x->mmp_live && x->mmp.path_mtu.current_mtu && (!mtu || x->mmp.path_mtu.current_mtu < mtu))
        mtu = x->mmp.path_mtu.current_mtu;
    if (!mtu || mtu == UINT16_MAX || len <= fips_framing_payload_limit(mtu)) return false;
    METRIC(h, native, drop_oversize);
    return true;
}
static bool reserved_port(uint16_t sp, uint16_t dp);
static bool send_host(handlers *h, fips_session_entry *entry, session_ext *x, uint16_t sp, uint16_t dp,
                      const uint8_t *payload, size_t len);
static void flush_pending(handlers *h, fips_session_entry *entry, session_ext *x)
{
    size_t n = x->pending_len; x->pending_len = 0;
    for (size_t i = 0; i < n; ++i) {
        pending_datagram *d = &x->pending[i];
        if (entry->occupied && x->established && reserved_port(d->src_port, d->dst_port))
            (void)send_host(h, entry, x, d->src_port, d->dst_port, d->bytes, d->len); /* refusals are its own notices */
        else if (entry->occupied && x->established &&
            !native_oversize(h, &entry->peer, x, d->src_port, d->dst_port, d->len) &&
            !send_data(h, entry, x, d->src_port, d->dst_port, d->bytes, d->len, 0)) {
            fipsd_node_notice notice = {.kind = FIPSD_NOTICE_SEND_FAILED, .peer = x->peer};
            hs_notice_full(h, &notice, NULL, 0);
        }
        hs_wipe(h, FIPSD_WIPE_PENDING_CONSUMED, d, sizeof *d); /* sent or not, its tenure is over */
    }
}
static void queue_pending(handlers *h, session_ext *x, uint16_t sp, uint16_t dp, const uint8_t *payload, size_t len)
{
    if (x->pending_len == x->pending_capacity) { /* drop oldest, as push_bounded_pending */
        memmove(x->pending, x->pending + 1, (x->pending_len - 1) * sizeof *x->pending);
        /* The shift leaves a stale copy of the newest datagram in the last slot. */
        hs_wipe(h, FIPSD_WIPE_PENDING_DROPPED, &x->pending[x->pending_len - 1], sizeof *x->pending);
        --x->pending_len;
    }
    pending_datagram *d = &x->pending[x->pending_len++];
    d->src_port = sp; d->dst_port = dp; d->len = len;
    if (len) memcpy(d->bytes, payload, len);
}
static bool hold(handlers *h, const fips_node_addr *dest, uint16_t sp, uint16_t dp, const uint8_t *payload, size_t len)
{
    size_t slot = SIZE_MAX;
    for (size_t i = 0; i < h->cfg.session_capacity; ++i) {
        if (h->held[i].used && !memcmp(h->held[i].dest.bytes, dest->bytes, 16)) { slot = i; break; }
        if (!h->held[i].used && slot == SIZE_MAX) slot = i;
    }
    if (slot == SIZE_MAX) { METRIC(h, session, pending_destinations_full); return false; }
    if (!h->held[slot].used) {
        h->held[slot].items = h->held[slot].items ? h->held[slot].items : calloc(h->cfg.pending_per_destination, sizeof(pending_datagram));
        if (!h->held[slot].items) return false;
        h->held[slot].used = true; h->held[slot].dest = *dest; h->held[slot].len = 0; h->held[slot].since = hs_now(h);
        h->held[slot].retrying = false;
        ++h->held_used;
    }
    if (h->held[slot].len == h->cfg.pending_per_destination) {
        const pending_datagram *head = &h->held[slot].items[0];
        if (dp == FIPSD_IPV6_PORT || head->dst_port == FIPSD_IPV6_PORT) return false;
        memmove(h->held[slot].items, h->held[slot].items + 1, (h->held[slot].len - 1) * sizeof(pending_datagram));
        hs_wipe(h, FIPSD_WIPE_HELD_DROPPED, &h->held[slot].items[h->held[slot].len - 1], sizeof(pending_datagram));
        --h->held[slot].len;
    }
    pending_datagram *d = &h->held[slot].items[h->held[slot].len++];
    if (h->held[slot].attempt && h->held[slot].len == h->cfg.pending_per_destination) ++h->host_attempt_full;
    d->src_port = sp; d->dst_port = dp; d->len = len;
    if (len) memcpy(d->bytes, payload, len);
    return true;
}
static bool admit_opening(handlers *h, bool new_entry, const fips_session_entry *replaced)
{
    const fips_session_table *table = &h->sessions;
    if (new_entry && table->count >= table->capacity) {
        METRIC(h, session, table_full);
        return false;
    }
    size_t share = table->capacity > 1 ? table->capacity / 2 : 1;
    size_t openings = 0;
    for (size_t i = 0; i < table->capacity; ++i) {
        const fips_session_entry *entry = &table->entries[i];
        if (!entry->occupied || entry == replaced) continue;
        fips_rekey_view view = fips_rekey_get_view(&entry->machine);
        if (view.current.present) continue;
        /* An outbound entry reserves one slot; its first crossing responder
         * can use that reservation. Additional responder candidates count
         * individually. Refusing the first crossing at both ends deadlocks XK. */
        bool outbound = view.cycle == FIPS_REKEY_Init || view.cycle == FIPS_REKEY_PendI;
        openings += view.candidates ? view.candidates : outbound;
        if (openings >= share) {
            METRIC(h, session, half_open_full);
            return false;
        }
    }
    return true;
}
static fips_session_entry *open_session(handlers *h, const fips_node_addr *dest)
{
    fips_peer_key key;
    if (!peer_key_for(h, dest, &key)) return NULL;
    fips_rekey_env env; hs_env(h, &env, 0);
    hs_outputs_clear(&h->session_out);
    fips_session_entry *entry = NULL;
    if (fips_session_table_open(&h->sessions, key, h->me, h->session_params, hs_now(h), &env, &h->session_out, &entry) != FIPS_OK) {
        METRIC(h, session, table_full);
        hs_outputs_clear(&h->session_out); return NULL;
    }
    hs_timers_invalidate(h); /* a new session machine */
    session_ext *x = ext_init(h, entry, dest, true);
    (void)dest_coords(h, dest, x);
    (void)hs_session_execute(h, entry, NULL, 0);
    hs_mark_dirty(h);
    return entry->occupied ? entry : NULL;
}
/* ---- host datagrams behind a lost route (nostrc-3231q) ----
 * Upstream's send_outbound / hold_for_relookup / send_held for the IPv6
 * adapter's datagrams (a reserved port) on an established session. One goes
 * only when routing has a next hop for it now; otherwise it is held behind a
 * lookup in dest's held queue, and every later one to dest queues behind it,
 * so the host's order survives. The queue goes again, in order, when the
 * lookup resolves, when the session's peer sends, on a new datagram once the
 * route is back, or on the tick; the first that still cannot go is held again
 * with the rest behind it. A datagram over the route's payload limit (the
 * next hop's link MTU under the path MTUs learned for dest) is refused Too
 * Big, and one that cannot be held, or whose hold ages out, No Route: each a
 * FIPSD_NOTICE_HOST_REFUSED carrying the datagram, which the IPv6 shim
 * answers with ICMPv6. Native datagrams are untouched.
 * Keep the head even after a successful probe. Only the dispatcher, on
 * terminal completion of the local link send, can commit that attempt.
 * Keeping the plaintext in place preserves both FIFO and the ICMP quote. */
static bool reserved_port(uint16_t sp, uint16_t dp)
{ return sp <= FIPSD_NATIVE_PORT_STANDARD_MAX || dp <= FIPSD_NATIVE_PORT_STANDARD_MAX; }
static size_t held_slot(handlers *h, const fips_node_addr *dest)
{
    if (!h->held_used) return SIZE_MAX;
    for (size_t i = 0; i < h->cfg.session_capacity; ++i)
        if (h->held[i].used && !memcmp(h->held[i].dest.bytes, dest->bytes, 16)) return i;
    return SIZE_MAX;
}
static void refuse_host(handlers *h, const fips_node_addr *dest, fipsd_host_refusal why, uint16_t limit,
                        uint16_t sp, uint16_t dp, const uint8_t *payload, size_t len)
{
    fipsd_node_notice n = {.kind = FIPSD_NOTICE_HOST_REFUSED, .peer = *dest, .value = why, .depth = limit,
                           .src_port = sp, .dst_port = dp};
    hs_notice_full(h, &n, payload, len);
    ++h->counters.host_refused;
}
/* Upstream's RoutingHold: with no peers routing cannot have converged, and
 * for routing_hold_ms after the first one blooms are still spreading. */
static bool routing_hold_active(handlers *h, bool has_peers)
{
    fips_instant now = hs_now(h);
    if (!has_peers) { h->peers_seen = false; return true; }
    if (!h->peers_seen) { h->peers_seen = true; h->peers_since = now; }
    return hs_elapsed_ms(now, h->peers_since) < h->cfg.routing_hold_ms;
}
/* Whether dest has a next hop now; *limit, the largest datagram payload it carries. */
static bool host_route(handlers *h, const fips_node_addr *dest, const session_ext *x, uint16_t *limit, bool *has_peers)
{
    uint16_t mtu;
    if (!fipsd_dp_route_probe(h, dest, &mtu, has_peers)) return false;
    if (x && x->mmp_live && x->mmp.path_mtu.current_mtu && x->mmp.path_mtu.current_mtu < mtu) mtu = x->mmp.path_mtu.current_mtu;
    *limit = mtu && mtu != UINT16_MAX ? fips_framing_payload_limit(mtu) : UINT16_MAX;
    return true;
}
static bool hold_host(handlers *h, const fips_node_addr *dest, uint16_t sp, uint16_t dp, const uint8_t *payload, size_t len)
{
    if (hold(h, dest, sp, dp, payload, len)) { ++h->counters.host_held; return true; }
    refuse_host(h, dest, FIPSD_HOST_REFUSED_NO_ROUTE, 0, sp, dp, payload, len);
    return false;
}
static bool relookup(handlers *h, struct hs_held *q, bool has_peers)
{
    fips_probe_lookup_outcome_kind kind = hs_lookup_initiate_outcome(h, &q->dest, NULL);
    if (kind == FIPS_PROBE_LOOKUP_Sent) q->since = hs_now(h);
    return kind == FIPS_PROBE_LOOKUP_Sent || kind == FIPS_PROBE_LOOKUP_Deduplicated || routing_hold_active(h, has_peers);
}
static void pop_held(handlers *h, struct hs_held *q)
{
    --q->len;
    if (q->len) memmove(q->items, q->items + 1, q->len * sizeof *q->items);
    hs_wipe(h, FIPSD_WIPE_HELD_CONSUMED, &q->items[q->len], sizeof *q->items);
    q->retrying = false;
    if (!q->len) { q->used = false; --h->held_used; }
}
static bool held_expired(handlers *h, const struct hs_held *q, fips_instant now)
{
    uint64_t age = hs_elapsed_ms(now, q->since), budget = h->cfg.timing.handshake_timeout_ms;
    if (age <= budget || (age -= budget) <= h->cfg.tick_ms) return false;
    age -= h->cfg.tick_ms;
    for (size_t i = 0; i < h->cfg.lookup_attempt_count; ++i) {
        uint64_t seconds = h->cfg.lookup_attempt_timeouts_secs[i];
        if (seconds > UINT64_MAX / 1000 || age <= seconds * 1000) return false;
        age -= seconds * 1000;
    }
    return true;
}
static void expire_held(handlers *h, struct hs_held *q, fips_instant now)
{
    if (q->retrying) {
        const pending_datagram *d = &q->items[0];
        refuse_host(h, &q->dest, FIPSD_HOST_REFUSED_NO_ROUTE, 0, d->src_port, d->dst_port, d->bytes, d->len);
        pop_held(h, q);
        q->since = now;
        return;
    }
    fipsd_node_notice n = {.kind = FIPSD_NOTICE_SEND_FAILED, .peer = q->dest, .value = q->len};
    hs_notice_full(h, &n, NULL, 0);
    for (size_t i = 0; i < q->len; ++i) {
        const pending_datagram *d = &q->items[i];
        if (reserved_port(d->src_port, d->dst_port))
            refuse_host(h, &q->dest, FIPSD_HOST_REFUSED_NO_ROUTE, 0, d->src_port, d->dst_port, d->bytes, d->len);
    }
    hs_wipe(h, FIPSD_WIPE_HELD_EXPIRED, q->items, q->len * sizeof *q->items);
    q->used = false; q->len = 0; --h->held_used;
}
static void run_held(handlers *h, struct hs_held *q, fips_session_entry *entry, session_ext *x, bool lookup)
{
    while (q->len && !q->attempt && h->running) {
        fips_instant now = hs_now(h);
        if (held_expired(h, q, now)) { expire_held(h, q, now); continue; }
        pending_datagram *d = &q->items[0];
        uint16_t limit; bool has_peers;
        if (!host_route(h, &q->dest, x, &limit, &has_peers)) {
            if (!lookup || relookup(h, q, has_peers)) return;
            refuse_host(h, &q->dest, FIPSD_HOST_REFUSED_NO_ROUTE, 0, d->src_port, d->dst_port, d->bytes, d->len);
        } else if (!reserved_port(d->src_port, d->dst_port)) {
            if (!native_oversize(h, &q->dest, x, d->src_port, d->dst_port, d->len))
                (void)send_data(h, entry, x, d->src_port, d->dst_port, d->bytes, d->len, 0);
        } else if (d->len > limit) {
            refuse_host(h, &q->dest, FIPSD_HOST_REFUSED_TOO_BIG, limit, d->src_port, d->dst_port, d->bytes, d->len);
        } else if (d->dst_port != FIPSD_IPV6_PORT) {
            if (!send_data(h, entry, x, d->src_port, d->dst_port, d->bytes, d->len, 0)) return;
        } else {
            uint64_t id = ++h->next_host_attempt;
            if (!id) id = ++h->next_host_attempt;
            /* Submission can queue a result inline, but never dispatch it. */
            if (send_data(h, entry, x, d->src_port, d->dst_port, d->bytes, d->len, id)) {
                q->attempt = id;
                if (q->len == h->cfg.pending_per_destination) ++h->host_attempt_full;
            } else q->retrying = true;
            return;
        }
        pop_held(h, q);
    }
}
static bool send_host(handlers *h, fips_session_entry *entry, session_ext *x, uint16_t sp, uint16_t dp,
                      const uint8_t *payload, size_t len)
{
    /* Other reserved services keep their existing submit-time contract.
     * In particular a session's pending queue drains independently of the
     * route-lookup queue; only IPv6 attaches a terminal-send lifetime. */
    if (dp != FIPSD_IPV6_PORT) {
        uint16_t limit; bool has_peers;
        if (host_route(h, &entry->peer, x, &limit, &has_peers)) {
            if (len > limit) {
                refuse_host(h, &entry->peer, FIPSD_HOST_REFUSED_TOO_BIG, limit, sp, dp, payload, len);
                return false;
            }
            if (send_data(h, entry, x, sp, dp, payload, len, 0)) return true;
            return hold_host(h, &entry->peer, sp, dp, payload, len);
        }
    }
    bool first = held_slot(h, &entry->peer) == SIZE_MAX;
    if (!hold_host(h, &entry->peer, sp, dp, payload, len)) return false;
    run_held(h, &h->held[held_slot(h, &entry->peer)], entry, x, first);
    return true;
}
void hs_host_complete(handlers *h, const fips_node_addr *dest, uint64_t attempt, bool sent)
{
    size_t slot = held_slot(h, dest);
    if (slot == SIZE_MAX || h->held[slot].attempt != attempt) return;
    struct hs_held *q = &h->held[slot];
    if (q->len == h->cfg.pending_per_destination) --h->host_attempt_full;
    q->attempt = 0;
    if (sent) {
        ++h->counters.host_released;
        pop_held(h, q);
        if (!q->used) return;
        q->since = hs_now(h);
    } else q->retrying = true;
    if (!h->running) return;
    fips_session_entry *entry = fips_session_table_by_peer(&h->sessions, *dest);
    session_ext *x = entry ? hs_session_ext(h, entry) : NULL;
    if (sent) {
        if (x && x->established) run_held(h, q, entry, x, true);
    } else {
        uint16_t limit; bool has_peers;
        if (!held_expired(h, q, hs_now(h)) && !host_route(h, dest, x, &limit, &has_peers))
            (void)relookup(h, q, has_peers);
        /* No immediate resubmit on failure: a failed transport may keep
         * failing. Ordinary routing events or the hold timer drive retry. */
    }
}
static bool session_send(handlers *h, const fips_node_addr *dest, uint16_t sp, uint16_t dp, const uint8_t *payload,
                         size_t len);
/* Send slot's held datagrams again in order (upstream send_held). Each goes
 * as a new one would, so the first that still cannot go is held again (in a
 * fresh queue) and the rest queue behind it. */
static void release_held(handlers *h, size_t slot)
{
    fips_node_addr dest = h->held[slot].dest;
    fips_instant since = h->held[slot].since;
    pending_datagram *items = h->held[slot].items; size_t n = h->held[slot].len;
    h->held[slot].items = NULL; h->held[slot].used = false; h->held[slot].len = 0; --h->held_used;
    for (size_t j = 0; j < n; ++j) {
        pending_datagram *d = &items[j];
        if (reserved_port(d->src_port, d->dst_port)) ++h->counters.host_released;
        (void)session_send(h, &dest, d->src_port, d->dst_port, d->bytes, d->len);
        hs_wipe(h, FIPSD_WIPE_HELD_CONSUMED, d, sizeof *d);
    }
    /* Re-held before session establishment: preserve the original wait. */
    size_t again = held_slot(h, &dest);
    if (again != SIZE_MAX) h->held[again].since = since;
    if (!h->held[slot].items) h->held[slot].items = items;
    else free(items); /* re-held meanwhile into a fresh array; this one is zero */
}
/* Release dest's held datagrams when its session is up and the route is back. */
static void retry_held(handlers *h, const fips_node_addr *dest)
{
    size_t slot = held_slot(h, dest);
    if (slot == SIZE_MAX) return;
    fips_session_entry *entry = fips_session_table_by_peer(&h->sessions, *dest);
    session_ext *x = entry ? hs_session_ext(h, entry) : NULL;
    if (x && x->established) run_held(h, &h->held[slot], entry, x, false);
}
bool hs_session_open(handlers *h, const fips_node_addr *dest, bool *not_admitted)
{
    if (not_admitted) *not_admitted = false;
    if (fips_session_table_by_peer(&h->sessions, *dest)) return true;
    if (!admit_opening(h, true, NULL)) {
        if (not_admitted) *not_admitted = true;
        return false;
    }
    return open_session(h, dest) != NULL;
}
static bool session_send(handlers *h, const fips_node_addr *dest, uint16_t sp, uint16_t dp, const uint8_t *payload,
                         size_t len)
{
    if (!memcmp(dest->bytes, h->me.bytes, 16)) { hs_native_deliver(h, dest, sp, dp, payload, len); return true; }
    fips_session_entry *entry = fips_session_table_by_peer(&h->sessions, *dest);
    session_ext *x = entry ? hs_session_ext(h, entry) : NULL;
    if (native_oversize(h, dest, x, sp, dp, len)) return false;
    if (reserved_port(sp, dp)) {
        if (x && x->established) {
            if (dp != FIPSD_IPV6_PORT) {
                retry_held(h, dest);
                if (held_slot(h, dest) != SIZE_MAX) return hold_host(h, dest, sp, dp, payload, len);
            }
            return send_host(h, entry, x, sp, dp, payload, len);
        }
        size_t slot = held_slot(h, dest);
        if (slot != SIZE_MAX && (h->held[slot].attempt || h->held[slot].retrying))
            return hold_host(h, dest, sp, dp, payload, len);
    }
    if (entry && x->established) return send_data(h, entry, x, sp, dp, payload, len, 0);
    if (!entry) {
        if (!admit_opening(h, true, NULL)) {
            if (sp > FIPSD_NATIVE_PORT_STANDARD_MAX && dp > FIPSD_NATIVE_PORT_STANDARD_MAX)
                METRIC(h, native, drop_not_admitted);
            else {
                fipsd_node_notice n = {.kind = FIPSD_NOTICE_SEND_FAILED, .peer = *dest};
                hs_notice_full(h, &n, NULL, 0);
            }
            return false;
        }
        fips_peer_key key;
        if (!peer_key_for(h, dest, &key)) {
            fipsd_node_notice n = {.kind = FIPSD_NOTICE_SEND_FAILED, .peer = *dest};
            hs_notice_full(h, &n, NULL, 0); return false;
        }
        if (!dest_known(h, dest)) {
            bool queued = reserved_port(sp, dp) ? hold_host(h, dest, sp, dp, payload, len) :
                hold(h, dest, sp, dp, payload, len);
            if (queued) (void)hs_lookup_initiate(h, dest);
            return queued;
        }
        entry = open_session(h, dest);
        if (!entry) { fipsd_node_notice n = {.kind = FIPSD_NOTICE_SEND_FAILED, .peer = *dest}; hs_notice_full(h, &n, NULL, 0); return false; }
        x = hs_session_ext(h, entry);
        if (x->established) return reserved_port(sp, dp) ? send_host(h, entry, x, sp, dp, payload, len) :
            send_data(h, entry, x, sp, dp, payload, len, 0);
    }
    queue_pending(h, x, sp, dp, payload, len);
    return true;
}
bool hs_session_send(handlers *h, const fips_node_addr *dest, uint16_t sp, uint16_t dp, const uint8_t *payload, size_t len)
{
    return session_send(h, dest, sp, dp, payload, len);
}
void hs_session_coords_resolved(handlers *h, const fips_node_addr *dest)
{
    fips_session_entry *entry = fips_session_table_by_peer(&h->sessions, *dest);
    if (entry) {
        session_ext *x = hs_session_ext(h, entry);
        if (!x->has_dest_coords) (void)dest_coords(h, dest, x);
        if (x->established) {
            flush_pending(h, entry, x);
            retry_held(h, dest);
            return;
        }
    }
    /* release_held detaches the queue first: a replay that holds again takes
     * a fresh array (hold allocates when items is NULL) instead of the one
     * being drained. */
    size_t slot = held_slot(h, dest);
    if (slot != SIZE_MAX && !h->held[slot].attempt && !h->held[slot].retrying) release_held(h, slot);
}
static void setup_received(handlers *h, peer_rec *rec, const fips_session_datagram *dg, uint8_t *frame, size_t len)
{
    ++h->counters.sess_setup_received;
    fips_session_entry *entry = fips_session_table_by_peer(&h->sessions, dg->src_addr);
    bool admitted = false;
    if (fips_session_setup_admit(&h->setup_limiter, rec->addr.bytes, entry ? FIPS_MSG1_ESTABLISHED : FIPS_MSG1_STRANGER, hs_now(h), &admitted) != FIPS_OK || !admitted) {
        ++h->counters.sess_setup_rate_limited; return;
    }
    fips_reader r; fips_reader_init(&r, frame + FIPS_FRAMING_FSP_COMMON_PREFIX_SIZE, len - FIPS_FRAMING_FSP_COMMON_PREFIX_SIZE);
    fips_fsp_session_setup msg;
    if (fips_fsp_session_setup_decode_strict(&r, &msg, NULL) != FIPS_OK || msg.src_coords.count == 0 ||
        msg.src_coords.count > FIPSD_HANDLERS_COORD_ADDRS) { ++h->counters.sess_decode_error; return; }
    fips_rekey_env env; hs_env(h, &env, 0);
    if (entry) {
        /* Overdue work first, then re-admit the setup to the surviving entry. */
        fips_instant wake = fips_rekey_next_wake(&entry->machine);
        if (wake.ops && wake.ops->compare(hs_now(h), wake) >= 0) {
            hs_outputs_clear(&h->session_out);
            if (fips_rekey_step(&entry->machine, hs_now(h), (fips_rekey_input){.kind = FIPS_REKEY_IN_Poll}, &env, &h->session_out) == FIPS_OK)
                (void)hs_session_execute(h, entry, NULL, 0);
            entry = fips_session_table_by_peer(&h->sessions, dg->src_addr);
        }
    }
    if (entry) {
        session_ext *x = hs_session_ext(h, entry);
        fips_rekey_view view = fips_rekey_get_view(&entry->machine);
        bool reserved = !view.candidates && (view.cycle == FIPS_REKEY_Init || view.cycle == FIPS_REKEY_PendI);
        if (!x->established && !reserved && fips_rekey_grows(&entry->machine, hs_now(h), msg.handshake_payload.data,
                msg.handshake_payload.len, rec->addr) && !admit_opening(h, false, NULL)) return;
        x->carrier = rec->addr;
        hs_outputs_clear(&h->session_out);
        size_t held = fips_rekey_get_view(&entry->machine).candidates;
        if (fips_fsp_rekey_receive(&entry->machine, hs_now(h), rec->addr, route_of(h, rec), frame, len, &env, &h->session_out) == FIPS_OK) {
            if (x->established && fips_rekey_get_view(&entry->machine).candidates > held) METRIC(h, session, rekey_armed);
            (void)hs_session_execute(h, entry, frame, len);
        }
        else hs_outputs_clear(&h->session_out);
        return;
    }
    if (!admit_opening(h, true, NULL)) return;
    fips_rekey_input in = {.kind = FIPS_REKEY_IN_Setup, .bytes = msg.handshake_payload.data, .len = msg.handshake_payload.len,
        .carrier = rec->addr, .route = route_of(h, rec)};
    hs_outputs_clear(&h->session_out);
    if (fips_session_table_answer(&h->sessions, dg->src_addr, h->me, h->session_params, hs_now(h), in, &env, &h->session_out, &entry) != FIPS_OK) {
        METRIC(h, session, table_full);
        hs_outputs_clear(&h->session_out); return;
    }
    hs_timers_invalidate(h); /* a new session machine */
    session_ext *x = ext_init(h, entry, &dg->src_addr, false);
    x->carrier = rec->addr;
    for (size_t i = 0; i < msg.src_coords.count; ++i) memcpy(x->dest_coords[i].bytes, msg.src_coords.addrs + 16 * i, 16);
    x->dest_count = msg.src_coords.count; x->has_dest_coords = true;
    warm_coords(h, rec, &dg->src_addr, &msg.src_coords);
    (void)hs_session_execute(h, entry, frame, len);
    hs_mark_dirty(h);
}
void hs_session_datagram_received(handlers *h, peer_rec *rec, const uint8_t *body, size_t len)
{
    ++h->counters.fwd_received_packets; h->counters.fwd_received_bytes += len;
    fips_reader r; fips_reader_init(&r, body, len);
    fips_session_datagram dg;
    if (fips_session_datagram_decode(&r, &dg, NULL) != FIPS_OK) { ++h->counters.fwd_decode_error_packets; METRIC_ADD(h, forwarding, decode_error_bytes, len); return; }
    if (memcmp(dg.dest_addr.bytes, h->me.bytes, 16)) {
        (void)hs_route_datagram(h, &dg, &rec->addr, false);
        return;
    }
    ++h->counters.fwd_delivered_packets; h->counters.fwd_delivered_bytes += len;
    if (dg.payload_len > sizeof h->session_frame) { ++h->counters.sess_decode_error; return; }
    memcpy(h->session_frame, dg.payload, dg.payload_len);
    uint8_t *frame = h->session_frame; size_t flen = dg.payload_len;
    fips_fsp_action action; fips_fsp_action_list list = {&action, 0, 1};
    if (fips_fsp_receive(dg.src_addr, frame, flen, &list) != FIPS_OK || action.kind == FIPS_FSP_DropFrame) { ++h->counters.sess_decode_error; return; }
    if (action.kind != FIPS_FSP_ReceiveEncrypted) h->dataplane->needs_publish = true;
    if (action.kind == FIPS_FSP_ReceiveRoutingSignal) { hs_routing_signal(h, rec, &dg.src_addr, frame, flen); return; }
    if (action.kind == FIPS_FSP_ReceiveSetup) { setup_received(h, rec, &dg, frame, flen); return; }
    fips_session_entry *entry = fips_session_table_by_peer(&h->sessions, dg.src_addr);
    if (!entry) {
        ++h->counters.sess_decode_error; METRIC(h, session, unknown_session);
        if (action.kind == FIPS_FSP_ReceiveEncrypted) hs_session_seen(h, &dg.src_addr, &rec->addr, false);
        return;
    }
    session_ext *x = hs_session_ext(h, entry);
    x->carrier = rec->addr;
    if (action.kind == FIPS_FSP_ReceiveEncrypted) {
        /* Inbound fusion: opened with the link frame; admitted here. */
        if (fipsd_dp_preopened(h, rec, entry, &dg.src_addr, frame, flen)) return;
        const fipsd_peer_info *info = fipsd_active_peer_info(rec->peer);
        /* No key to try before the session is established: unreadable, as
         * upstream counts its not-established drop. */
        if (!fipsd_dp_open(h, rec, entry, info->transport, &info->addr, frame, flen) && !x->established)
            hs_session_seen(h, &dg.src_addr, &rec->addr, false);
        return;
    }
    fips_rekey_env env; hs_env(h, &env, 0);
    hs_outputs_clear(&h->session_out);
    if (fips_fsp_rekey_receive(&entry->machine, hs_now(h), rec->addr, route_of(h, rec), frame, flen, &env, &h->session_out) == FIPS_OK)
        (void)hs_session_execute(h, entry, frame, flen);
    else hs_outputs_clear(&h->session_out);
}
void hs_session_message(handlers *h, fips_session_entry *entry, uint64_t epoch, uint64_t counter, const uint8_t *plaintext, size_t len)
{
    session_ext *x = hs_session_ext(h, entry);
    fips_fsp_inner_header inner; fips_fsp_bytes payload;
    if (!fips_fsp_strip_inner_header(plaintext, len, &inner, &payload)) return;
    if (x && x->mmp_live && hs_mmp_current_epoch(&entry->machine, epoch)) {
        /* Session-layer receive accounting rides the authenticated frame. */
        fips_mmp_receiver_record_frame(&x->mmp.roles.receiver, counter, inner.timestamp_ms, len, false, hs_now_ms(h), true);
    }
    if (inner.msg_type == FIPS_SESSION_DataPacket) {
        fips_reader r; fips_reader_init(&r, payload.data, payload.len);
        fips_fsp_port_header ports;
        if (fips_fsp_port_header_decode(&r, &ports, NULL) != FIPS_OK) { ++h->counters.sess_decode_error; return; }
        if (x) { ++x->received; x->last_data = hs_now(h); }
        ++h->counters.sess_data_in;
        fips_session_note_activity(entry, hs_now(h));
        const uint8_t *data = fips_reader_rest(&r);
        size_t data_len = fips_reader_remaining(&r);
        fips_node_addr from = entry->peer;
        hs_native_deliver(h, &from, ports.src_port, ports.dst_port, data, data_len);
        if (h->held_used) retry_held(h, &from); /* the peer's traffic: try its held datagrams again */
        return;
    }
    if (x) hs_mmp_session_message(h, entry, x, epoch, inner.msg_type, payload.data, payload.len);
}
void hs_routing_signal(handlers *h, peer_rec *rec, const fips_node_addr *src, const uint8_t *frame, size_t len)
{
    if (len < FIPS_FRAMING_FSP_COMMON_PREFIX_SIZE + 1) return;
    fips_routing_signal_type type;
    if (!fips_routing_signal_type_from_byte(frame[FIPS_FRAMING_FSP_COMMON_PREFIX_SIZE], &type)) return;
    fips_reader r; fips_reader_init(&r, frame + FIPS_FRAMING_FSP_COMMON_PREFIX_SIZE + 1, len - FIPS_FRAMING_FSP_COMMON_PREFIX_SIZE - 1);
    fips_fsp_action items[4]; fips_fsp_action_list actions = {items, 0, 4};
    (void)src;
    if (type == FIPS_ROUTING_CoordsRequired) {
        fips_coords_required m;
        if (fips_coords_required_decode(&r, &m, NULL) != FIPS_OK) return;
        METRIC(h, errors, coords_required);
        bool cached = fipsd_identity_cache_touch(&h->identities, fips_node_addr_prefix(&m.dest_addr), hs_wall_ms(h)) != NULL;
        (void)fips_fsp_plan_coords_required_lookup(m.dest_addr, cached, &actions);
    } else if (type == FIPS_ROUTING_PathBroken) {
        fips_path_broken m;
        if (fips_path_broken_decode(&r, &m, h->coord_scratch, NULL) != FIPS_OK) return;
        METRIC(h, errors, path_broken);
        const fips_cache_entry *e = fips_coord_cache_get_entry(&h->cache, m.dest_addr.bytes);
        bool verified = e && fips_cache_entry_is_verified(e, fips_coord_cache_millis(&h->cache, hs_now(h)));
        /* Quorum votes are keyed on the authenticated link peer, never the body. */
        fips_fsp_quorum_entry storage[8]; fips_fsp_link_quorum q; fips_fsp_link_quorum_init(&q, storage, 8);
        fips_fsp_quorum_verdict v = {FIPS_FSP_Below, 1};
        (void)fips_fsp_link_quorum_record(&q, m.dest_addr, rec->addr, hs_now_ms(h), &v);
        (void)fips_fsp_plan_path_broken(m.dest_addr, verified, v, &actions);
    } else {
        fips_mtu_exceeded m;
        if (fips_mtu_exceeded_decode(&r, &m, NULL) != FIPS_OK) return;
        METRIC(h, errors, mtu_exceeded);
        const fips_cache_entry *e = fips_coord_cache_get_entry(&h->cache, m.dest_addr.bytes);
        if (e && fips_fsp_should_apply_path_mtu(e->has_path_mtu, e->path_mtu, m.mtu)) {
            (void)fips_coord_cache_insert_verified_with_path_mtu(&h->cache, m.dest_addr.bytes, &e->coords, hs_now(h), m.mtu);
            fipsd_dp_mtu_set(h->dataplane, &m.dest_addr, m.mtu);
        }
        return;
    }
    for (size_t i = 0; i < actions.len; ++i) {
        const fips_fsp_action *a = &items[i];
        switch (a->kind) {
        case FIPS_FSP_InvalidateCoords: (void)fips_coord_cache_remove(&h->cache, a->dest.bytes, NULL); break;
        case FIPS_FSP_DemoteCoords: (void)fips_coord_cache_demote(&h->cache, a->dest.bytes); break;
        case FIPS_FSP_InitiateLookup: (void)hs_lookup_initiate(h, &a->dest); break;
        default: break;
        }
    }
}
static void close_entry(handlers *h, fips_session_entry *entry, fips_rekey_close why)
{
    session_ext *x = hs_session_ext(h, entry);
    fips_node_addr peer = entry->peer;
    fipsd_dp_mtu_release(h->dataplane, &peer);
    h->dataplane->needs_publish = true;
    hs_outputs_clear(&h->session_out);
    bool removed = fips_session_table_remove(&h->sessions, entry, why, &h->session_out, &h->session_discard);
    sodium_memzero(&h->session_discard, sizeof h->session_discard);
    if (removed) {
        /* The entry is wiped; its released leases still need executing. */
        for (size_t i = 0; i < h->session_out.count; ++i)
            if (h->session_out.items[i].kind == FIPS_REKEY_OUT_Release) {
                uint32_t index;
                if (fips_rekey_index_lease_release(&h->session_out.items[i].lease, &index)) (void)fips_index_allocator_free(&h->indices, (fips_session_index){index});
            }
    }
    hs_outputs_clear(&h->session_out);
    if (x) {
        if (x->pending_len) hs_wipe(h, FIPSD_WIPE_PENDING_CLOSED, x->pending, x->pending_len * sizeof *x->pending);
        x->used = false; x->established = false; x->pending_len = 0;
    }
    ++h->counters.sess_closed;
    hs_notice(h, FIPSD_NOTICE_SESSION_DOWN, &peer, NULL, 0);
    hs_mark_dirty(h);
}
fips_instant hs_session_next(handlers *h)
{
    fips_instant at = {0};
    for (size_t i = 0; i < h->cfg.session_capacity; ++i)
        if (h->session_entries[i].occupied && h->session_entries[i].machine.live)
            at = hs_instant_min(at, fips_rekey_next_wake(&h->session_entries[i].machine));
    return at;
}
void hs_session_poll(handlers *h, fips_instant now)
{
    FIPSD_INSTR_GATE(timer_on);
    FIPSD_INSTR_BEGIN(timer_on, timer_start);
    fips_rekey_env env; hs_env(h, &env, 0);
    for (size_t i = 0; i < h->cfg.session_capacity; ++i) {
        fips_session_entry *entry = &h->session_entries[i];
        if (!entry->occupied || !entry->machine.live) continue;
        fips_instant wake = fips_rekey_next_wake(&entry->machine);
        if (!wake.ops || wake.ops->compare(now, wake) < 0) continue;
        hs_outputs_clear(&h->session_out);
        if (fips_rekey_step(&entry->machine, now, (fips_rekey_input){.kind = FIPS_REKEY_IN_Poll}, &env, &h->session_out) == FIPS_OK)
            (void)hs_session_execute(h, entry, NULL, 0);
        else hs_outputs_clear(&h->session_out);
    }
    FIPSD_INSTR_END(timer_on, timer_start, POLL_SESSION_REKEYS);
}
void hs_session_tick(handlers *h, fips_instant now)
{
    fips_rekey_env env; hs_env(h, &env, 0);
    for (size_t i = 0; i < h->cfg.session_capacity; ++i) {
        fips_session_entry *entry = &h->session_entries[i];
        if (!entry->occupied || !entry->machine.live) continue;
        session_ext *x = hs_session_ext(h, entry);
        /* Route facts gate own rekeys: a reachable destination and the session SRTT. */
        bool reachable = hs_rec_find(h, &entry->peer) != NULL || dest_known(h, &entry->peer);
        fips_rekey_input facts = {.kind = FIPS_REKEY_IN_PathFacts, .reachable = reachable};
        double srtt;
        if (x && x->mmp_live && fips_mmp_metrics_srtt_ms(&x->mmp.roles.metrics, &srtt)) {
            facts.has_srtt = true; facts.srtt = fips_duration_from_millis((uint64_t)srtt);
        }
        hs_outputs_clear(&h->session_out);
        if (fips_rekey_step(&entry->machine, now, facts, &env, &h->session_out) == FIPS_OK) (void)hs_session_execute(h, entry, NULL, 0);
        else hs_outputs_clear(&h->session_out);
        if (!entry->occupied) continue;
        FIPSD_INSTR_GATE(purge_on);
        FIPSD_INSTR_BEGIN(purge_on, purge_start);
        if (x && x->established && h->cfg.session_idle_timeout_ms && hs_elapsed_ms(now, x->last_data) > h->cfg.session_idle_timeout_ms)
            close_entry(h, entry, FIPS_REKEY_CLOSE_IdlePurge);
        FIPSD_INSTR_END(purge_on, purge_start, PURGE_IDLE_SESSIONS);
    }
    /* The same deadline applies to timer, route and command-driven retry. */
    for (size_t i = 0; i < h->cfg.session_capacity && h->held_used; ++i) {
        struct hs_held *q = &h->held[i];
        if (!q->used || q->attempt) continue;
        if (held_expired(h, q, now)) expire_held(h, q, now);
        if (q->used) retry_held(h, &q->dest);
    }
}
void hs_session_close_all(handlers *h)
{
    for (size_t i = 0; i < h->cfg.session_capacity; ++i)
        if (h->session_entries[i].occupied) close_entry(h, &h->session_entries[i], FIPS_REKEY_CLOSE_Shutdown);
}
void hs_session_peer_removed(handlers *h, const fips_node_addr *peer) { fipsd_dp_mtu_release(h->dataplane, peer); }
void hs_session_seen(handlers *h, const fips_node_addr *src, const fips_node_addr *link_peer, bool readable)
{
    peer_rec *rec = hs_rec_find(h, src);
    if (!rec) return;
    hs_seen *s = &rec->seen;
    if (readable) {
        if (s->readable < UINT32_MAX) ++s->readable;
    } else if (!memcmp(src->bytes, link_peer->bytes, sizeof src->bytes)) {
        /* Only a frame over the peer's own authenticated link is evidence of
         * a split; a transit node could forge any other. */
        if (s->unreadable < UINT32_MAX) ++s->unreadable;
        s->has_lastbad = true; s->lastbad = hs_now(h);
    } else if (s->relayed < UINT32_MAX) {
        ++s->relayed;
    }
}
bool hs_session_redial(handlers *h, const fips_node_addr *peer)
{
    fips_session_entry *entry = fips_session_table_by_peer(&h->sessions, *peer);
    if (!entry || !admit_opening(h, false, entry)) return false;
    close_entry(h, entry, FIPS_REKEY_CLOSE_CrossConnectionMove);
    return open_session(h, peer) != NULL;
}
