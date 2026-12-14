/* Host-side record and receive-binding writers. The dispatcher owns these
 * stores; an index lookup selects where to authenticate, not who sent a frame.
 * Peer admissions and index leases remain with the peer table and link/leg
 * owners, respectively. Neither is owned by the lookup map. */
#include "node/handlers/internal.h"

peer_rec *hs_rec_find(handlers *h, const fips_node_addr *addr)
{
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i)
        if (h->recs[i].used && !memcmp(h->recs[i].addr.bytes, addr->bytes, 16)) return &h->recs[i];
    return NULL;
}
peer_rec *hs_rec_by_peer(handlers *h, const fipsd_active_peer *peer)
{
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i)
        if (h->recs[i].used && h->recs[i].peer == peer) return &h->recs[i];
    return NULL;
}
peer_rec *hs_rec_alloc(handlers *h, fipsd_active_peer *peer)
{
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i) if (!h->recs[i].used) {
        peer_rec *r = &h->recs[i];
        fips_path_bundle *path = r->path;
        memset(r, 0, sizeof(*r));
        r->path = path; r->used = true; r->peer = peer; r->serial = ++h->rec_serial;
        r->addr = fipsd_active_peer_info(peer)->identity.node_addr;
        h->dataplane->needs_publish = true;
        return r;
    }
    return NULL;
}
void hs_rec_free(handlers *h, peer_rec *rec)
{ fipsd_dp_link_moved(h, rec); h->dataplane->needs_publish = true; rec->used = false; rec->peer = NULL; }

configured_peer *hs_configured_find(handlers *h, const fips_node_addr *addr)
{
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i)
        if (h->configured[i].used && !memcmp(h->configured[i].identity.node_addr.bytes, addr->bytes, 16)) return &h->configured[i];
    return NULL;
}

/* Receive-index map (upstream peers_by_index): one node-wide allocator makes
 * the index unique. Transport is retained as binding provenance, not a second
 * session identity (upstream rekey.rs run_link_outputs). */
void hs_index_bind(handlers *h, const fips_node_addr *peer, fips_rekey_transport transport, uint32_t index)
{
    index_entry *slot = NULL;
    for (size_t i = 0; i < h->index_map_capacity; ++i) {
        index_entry *e = &h->index_map[i];
        if (e->used && e->index == index) { e->peer = *peer; return; }
        if (!e->used && !slot) slot = e;
    }
    if (slot) *slot = (index_entry){.used = true, .index = index, .transport = transport, .peer = *peer};
    else FIPSD_ERROR(HMOD, "receive index map full");
}
void hs_index_unbind(handlers *h, fips_rekey_transport transport, uint32_t index)
{
    (void)transport;
    for (size_t i = 0; i < h->index_map_capacity; ++i) {
        index_entry *e = &h->index_map[i];
        if (e->used && e->index == index) e->used = false;
    }
}
void hs_index_forget_peer(handlers *h, const fips_node_addr *peer)
{
    for (size_t i = 0; i < h->index_map_capacity; ++i)
        if (h->index_map[i].used && !memcmp(h->index_map[i].peer.bytes, peer->bytes, 16)) h->index_map[i].used = false;
}
peer_rec *hs_index_lookup(handlers *h, fips_rekey_transport transport, uint32_t index)
{
    for (size_t i = 0; i < h->index_map_capacity; ++i) {
        index_entry *e = &h->index_map[i];
        if (!e->used || e->index != index) continue;
        peer_rec *rec = hs_rec_find(h, &e->peer);
        /* Resolve by index alone for a multipath Bundle, as upstream's
         * encrypted ingress does. This selects a session, not an authenticated
         * peer/path: hs_link_frame must still open and replay-check the frame. */
        if (e->transport == transport || hs_rec_multipath(rec)) return rec;
        return NULL;
    }
    return NULL;
}
