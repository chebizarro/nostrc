/* Host effects of an accepted first-link install. A successful key import and
 * reserved insertion precede binding the receive indices. The plan runner
 * publishes UP after the carrier effects drain.
 * A refused import/insertion returns ownership without announcing the peer. */
#include "node/handlers/internal.h"

/* Shared post-promotion effects for both directions. */
static void promoted(handlers *h, peer_rec *rec)
{
    ++h->counters.hs_promoted;
    rec->established_at = rec->last_heard = hs_now(h);
    rec->seen = (hs_seen){0}; /* counted from this promotion */
    rec->tree_pending = true; rec->filter_pending = true;
    hs_peering_forget(h, &rec->addr); /* a promotion drops its pending retry */
    hs_mmp_peer_added(h, rec);
    hs_path_peer_added(h, rec);
    hs_tree_peer_added(h, rec);
    hs_bloom_peer_added(h, rec);
    char hex[33]; (void)fips_node_addr_format(&rec->addr, hex, sizeof hex);
    FIPSD_INFO(HMOD, "link established with %s (%s)", hex,
        fipsd_active_peer_info(rec->peer)->direction == FIPS_LINK_OUTBOUND ? "outbound" : "inbound");
    hs_mark_dirty(h);
}
/* Both first installs and adoption use the same import and lease handoff. */
bool hs_import_link(handlers *h, fipsd_active_peer *peer, fips_rekey_completed *done,
    fips_rekey_index_lease *lease, fips_rekey_index theirs, const fips_rekey_carry *carry)
{
    fips_instant now = hs_now(h);
    fips_rekey_transport transport = fipsd_active_peer_info(peer)->transport.value;
    fips_rekey_env env; hs_env(h, &env, transport);
    fips_rekey_ids ids = {.lease = *lease, .theirs = theirs, .transport = transport};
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
    }
    *lease = (fips_rekey_index_lease){0};
    return s == FIPS_OK;
}

/* Import into a reserved peer slot. The ticket stays with the caller on refusal. */
peer_rec *hs_install_prepared_peer(handlers *h, fipsd_active_peer *peer, fipsd_transport *t,
    fips_rekey_completed *done, fips_rekey_index_lease *lease, fips_rekey_index theirs,
    const fips_rekey_carry *carry, fipsd_peer_ticket *ticket)
{
    const fipsd_peer_info *info = fipsd_active_peer_info(peer);
    const fips_transport_addr *addr = &info->addr;
    const fips_peer_identity *identity = &info->identity;
    if (!hs_import_link(h, peer, done, lease, theirs, carry)) {
        (void)fipsd_active_peer_destroy(peer);
        return NULL;
    }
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
    if (t->ops->authenticated) t->ops->authenticated(t, addr, info->direction);
    promoted(h, rec);
    return rec;
}
