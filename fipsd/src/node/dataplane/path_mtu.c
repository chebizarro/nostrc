#include "node/handlers/internal.h"
#include <string.h>
/* The IPv6 shim mirrors the effective minimum of the independent session/link
 * and discovery contributions. Keep the last queued value so a full notice
 * channel cannot permanently strand a clamp (including a release). */
static bool notify(fipsd_dataplane *d, const fips_node_addr *peer, uint16_t mtu)
{
    handlers *h = d->owner;
    if (!h || !h->notices) return true;
    fipsd_node_notice *n = malloc(sizeof *n);
    if (!n) { ++h->counters.notices_dropped; return false; }
    *n = (fipsd_node_notice){.kind = FIPSD_NOTICE_PATH_MTU, .peer = *peer, .value = mtu};
    if (go_channel_try_send(h->notices, n) != 0) { fipsd_node_notice_free(n); ++h->counters.notices_dropped; return false; }
    return true;
}
static struct fipsd_dp_clamp *find(const fipsd_dataplane *d, const fips_node_addr *peer)
{
    if (d) for (size_t i = 0; i < d->clamp_capacity; ++i)
        if (d->clamps[i].used && !memcmp(d->clamps[i].peer.bytes, peer->bytes, 16)) return &d->clamps[i];
    return NULL;
}
static bool lookup_live(const fipsd_dataplane *d, const struct fipsd_dp_clamp *c, uint64_t now)
{
    if (!c->lookup_mtu || now > c->lookup_expires_ms || !d->owner || !d->owner->cache.slots) return false;
    const fips_cache_entry *route = fips_coord_cache_get_entry(&d->owner->cache, c->peer.bytes);
    return route && route->source == FIPS_COORD_VERIFIED && route->has_path_mtu && now <= route->expires_at;
}
static uint16_t effective(const struct fipsd_dp_clamp *c, bool learned)
{
    uint16_t lookup = learned ? c->lookup_mtu : 0;
    return lookup && (!c->mtu || lookup < c->mtu) ? lookup : c->mtu;
}
static uint64_t clamp_now(const fipsd_dataplane *d)
{ return d->owner ? hs_now_ms(d->owner) : 0; }
static void publish(fipsd_dataplane *d, struct fipsd_dp_clamp *c, uint64_t now)
{
    bool live = lookup_live(d, c, now);
    if (!live) c->lookup_mtu = 0;
    uint16_t mtu = effective(c, live);
    if (c->published_mtu != mtu && notify(d, &c->peer, mtu)) c->published_mtu = mtu;
    if (!mtu && !c->published_mtu) c->used = false;
}
static struct fipsd_dp_clamp *slot(fipsd_dataplane *d, const fips_node_addr *peer)
{
    for (size_t i = 0; i < d->clamp_capacity; ++i) if (!d->clamps[i].used) {
        d->clamps[i] = (struct fipsd_dp_clamp){.used = true, .peer = *peer};
        return &d->clamps[i];
    }
    return NULL;
}
void fipsd_dp_mtu_set(fipsd_dataplane *d, const fips_node_addr *peer, uint16_t mtu)
{
    if (!d || !mtu || mtu == UINT16_MAX) return;
    struct fipsd_dp_clamp *c = find(d, peer);
    if (!c) c = slot(d, peer);
    if (c) { c->mtu = mtu; publish(d, c, clamp_now(d)); }
}
void fipsd_dp_mtu_learn(fipsd_dataplane *d, const fips_node_addr *peer, uint16_t mtu,
                        uint64_t now, uint64_t expires, bool same_route)
{
    if (!d || mtu < FIPS_MMP_MIN_ACTIONABLE_PATH_MTU || mtu == UINT16_MAX || now > expires) return;
    struct fipsd_dp_clamp *c = find(d, peer);
    if (!c || !c->lookup_mtu) {
        /* Keep half the table in reserve for held session/link clamps, even
         * if the adapter cannot accept an eviction notice right now. */
        size_t learned = 0;
        for (size_t i = 0; i < d->clamp_capacity; ++i) learned += d->clamps[i].lookup_mtu != 0;
        if (learned >= d->clamp_capacity / 2) return;
        if (!c) c = slot(d, peer);
        if (!c) return;
    }
    /* An equal/looser response for the same route must not indefinitely
     * refresh a tight clamp. A genuinely different route replaces it. */
    if (!same_route || !c->lookup_mtu || now > c->lookup_expires_ms || mtu < c->lookup_mtu) {
        c->lookup_mtu = mtu;
        c->lookup_expires_ms = expires;
    }
    publish(d, c, now);
}
void fipsd_dp_mtu_expire(fipsd_dataplane *d, uint64_t now)
{
    if (d) for (size_t i = 0; i < d->clamp_capacity; ++i)
        if (d->clamps[i].used) publish(d, &d->clamps[i], now);
}
uint16_t fipsd_dp_mtu_get(const fipsd_dataplane *d, const fips_node_addr *peer)
{
    const struct fipsd_dp_clamp *c = find(d, peer);
    return c ? effective(c, c->lookup_mtu && lookup_live(d, c, clamp_now(d))) : 0;
}
uint16_t fipsd_dp_mtu_get_held(const fipsd_dataplane *d, const fips_node_addr *peer)
{
    const struct fipsd_dp_clamp *c = find(d, peer);
    return c ? c->mtu : 0;
}
void fipsd_dp_mtu_release(fipsd_dataplane *d, const fips_node_addr *peer)
{
    struct fipsd_dp_clamp *c = find(d, peer);
    if (c && c->mtu) { c->mtu = 0; ++d->stats.mtu_releases; publish(d, c, clamp_now(d)); }
}

uint16_t fipsd_dp_link_mtu(handlers *h, const peer_rec *rec, fips_transport_id transport, const fips_transport_addr *to)
{
    fipsd_transport *t = hs_transport(h, transport);
    size_t mtu = t ? t->ops->mtu(t, to) : UINT16_MAX;
    if (t && !t->ops->connect_async && hs_rec_multipath(rec)) {
        size_t index = fips_path_set_find(&rec->path->set, transport, to);
        const fips_peer_path *path = fips_path_set_get(&rec->path->set, index);
        if (path) mtu = fips_path_carried(mtu, path->live.has_mtu, path->live.mtu, false);
    }
    return mtu > UINT16_MAX ? UINT16_MAX : (uint16_t)mtu;
}
