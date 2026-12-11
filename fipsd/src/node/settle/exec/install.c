/* Host effects of an accepted first-link install. A successful key import and
 * reserved insertion precede binding the receive indices and publishing UP.
 * A refused import/insertion returns ownership without announcing the peer. */
#include "node/handlers/internal.h"

/* Shared post-promotion effects for both directions. */
static void promoted(handlers *h, peer_rec *rec)
{
    ++h->counters.hs_promoted;
    rec->established_at = rec->last_heard = hs_now(h);
    rec->tree_pending = true; rec->filter_pending = true;
    configured_peer *c = hs_configured_find(h, &rec->addr);
    if (c) { fipsd_peer_retry_init(&c->retry); c->dialing = false; }
    hs_mmp_peer_added(h, rec);
    hs_path_peer_added(h, rec);
    hs_tree_peer_added(h, rec);
    hs_bloom_peer_added(h, rec);
    char hex[33]; (void)fips_node_addr_format(&rec->addr, hex, sizeof hex);
    FIPSD_INFO(HMOD, "link established with %s (%s)", hex,
        fipsd_active_peer_info(rec->peer)->direction == FIPS_LINK_OUTBOUND ? "outbound" : "inbound");
    hs_notice(h, FIPSD_NOTICE_LINK_UP, &rec->addr, NULL, 0);
    hs_mark_dirty(h);
}
/* Import into a reserved peer slot. On refusal the caller disposes of any
 * resources not consumed here, including the retained ticket. */
peer_rec *hs_install_peer(handlers *h, const fips_peer_identity *identity, fipsd_transport *t,
    const fips_transport_addr *addr, fips_link_id link, fips_link_direction direction,
    fips_rekey_completed *done, fips_rekey_index_lease *lease, fips_rekey_index theirs,
    const fips_rekey_carry *carry, fipsd_peer_ticket *ticket)
{
    fips_instant now = hs_now(h);
    fipsd_active_peer *peer = fipsd_active_peer_create(identity, t->id, addr, link, direction, hs_wall_ms(h), now, h->cfg.timing);
    if (!peer) return NULL;
    fips_rekey_env env; hs_env(h, &env, t->id.value);
    fips_rekey_ids ids = {.lease = *lease, .theirs = theirs, .transport = t->id.value};
    fips_rekey_setup_facts facts = *carry;
    if (!facts.has_peer_epoch) { memcpy(facts.peer_epoch, done->epoch, 8); facts.has_peer_epoch = true; }
    if (!facts.link_since.ops) facts.link_since = now;
    if (!facts.started.ops) facts.started = now;
    if (!facts.last_rx.ops) facts.last_rx = now;
    hs_outputs_clear(&h->link_out);
    fips_status s = fipsd_active_peer_link_established(peer, &fips_fmp_rekey_profile, h->link_params, h->me,
        done, &ids, &facts, now, &env, &h->link_out);
    if (s != FIPS_OK) {
        FIPSD_WARN(HMOD, "link import refused");
        hs_outputs_clear(&h->link_out);
        if (ids.lease.live) { uint32_t index; if (fips_rekey_index_lease_release(&ids.lease, &index)) (void)fips_index_allocator_free(&h->indices, (fips_session_index){index}); }
        *lease = (fips_rekey_index_lease){0};
        (void)fipsd_active_peer_destroy(peer);
        return NULL;
    }
    *lease = (fips_rekey_index_lease){0};
    peer_rec *rec = hs_rec_alloc(h, peer);
    if (!rec || fipsd_peer_table_insert_reserved(h->peers->table, peer, ticket) != FIPSD_ADMIT_OK) {
        FIPSD_WARN(HMOD, "peer admission refused after handshake");
        if (rec) hs_rec_free(h, rec);
        fips_rekey_carry unused;
        hs_outputs_clear(&h->link_out);
        fipsd_active_peer_link_close(peer, FIPS_REKEY_CLOSE_Admin, &h->link_out, &unused);
        hs_release_outputs(h, &identity->node_addr, &h->link_out);
        (void)fipsd_active_peer_destroy(peer);
        return NULL;
    }
    link_exec_result r = {0};
    (void)hs_link_execute(h, rec, addr, NULL, 0, &r);
    if (t->ops->authenticated) t->ops->authenticated(t, addr, direction);
    promoted(h, rec);
    return rec;
}
