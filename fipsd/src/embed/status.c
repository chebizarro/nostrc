/* libfipsnode status (nostrc-n64iq.7/.8): read from the handlers' published
 * control snapshot (the same projection fipsd's show_status, show_peers and
 * show_sessions render), never by asking the dispatcher. */
#include "embed/internal.h"
#include "control/snapshot.h"
#include <fips/identity/node_addr.h>
#include <fips/identity/peer.h>
#include <errno.h>
#include <string.h>

static GoRefPtr acquire(fips_node *node)
{
    fipsd_node_handlers *handlers = fipsd_assembly_handlers(node->assembly);
    if (!handlers) return (GoRefPtr){0};
    fipsd_control_provider p = fipsd_node_handlers_provider(handlers);
    return p.acquire ? p.acquire(p.user) : (GoRefPtr){0};
}

static void hex15(const uint8_t ipv6[16], char out[31])
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < 15; ++i) { out[2 * i] = digits[ipv6[1 + i] >> 4]; out[2 * i + 1] = digits[ipv6[1 + i] & 15]; }
    out[30] = 0;
}
/* A node address in hex names the node whose address carries its first 15 bytes. */
static bool hex_names(const char *node_addr, const char prefix[31])
{
    return node_addr && strlen(node_addr) >= 30 && !strncmp(node_addr, prefix, 30);
}
static bool put(char npub[FIPS_NPUB_MAX], const char *found)
{
    if (!found || !*found || strlen(found) >= FIPS_NPUB_MAX) return false;
    strcpy(npub, found);
    return true;
}

bool fipsnode_npub_of(fips_node *node, const uint8_t ipv6[16], char npub[FIPS_NPUB_MAX])
{
    npub[0] = 0;
    nsync_mu_lock(&node->identity_mu);
    bool self = node->identity_known && !memcmp(node->ipv6 + 1, ipv6 + 1, 15);
    if (self) strcpy(npub, node->npub);
    nsync_mu_unlock(&node->identity_mu);
    if (self) return true;
    GoRefPtr ref = acquire(node);
    const fipsd_control_snapshot *s = ref.ptr;
    bool found = false;
    if (s) {
        char prefix[31];
        hex15(ipv6, prefix);
        for (size_t i = 0; !found && i < s->peer_meta_count; ++i)
            if (!memcmp(s->peer_meta[i].node_addr, ipv6 + 1, 15)) found = put(npub, s->peer_meta[i].npub);
        for (size_t i = 0; !found && i < s->identity_count; ++i)
            if (hex_names(s->identities[i].node_addr, prefix)) found = put(npub, s->identities[i].npub);
        size_t i;
        json_t *row;
        if (!found && s->sessions) json_array_foreach(s->sessions, i, row) {
            if (hex_names(json_string_value(json_object_get(row, "remote_addr")), prefix) &&
                put(npub, json_string_value(json_object_get(row, "npub")))) { found = true; break; }
        }
    }
    go_refptr_release(&ref);
    return found;
}

fips_rendezvous_state fipsnode_rendezvous(fips_node *node, fipsd_nostr_health *out)
{
    fipsd_nostr_runtime *r = fipsd_assembly_rendezvous(node->assembly);
    memset(out, 0, sizeof *out);
    if (!r) return FIPS_RENDEZVOUS_NONE;
    fipsd_nostr_runtime_health(r, out);
    switch (out->state) {
    case FIPSD_NOSTR_HEALTH_UP: return FIPS_RENDEZVOUS_UP;
    case FIPSD_NOSTR_HEALTH_FAILED: return FIPS_RENDEZVOUS_FAILED;
    default: return FIPS_RENDEZVOUS_CONNECTING;
    }
}

int fips_node_status_get(fips_node *node, fips_node_status *out)
{
    if (!node || !out) return EINVAL;
    fips_node_status st;
    memset(&st, 0, sizeof st);
    nsync_mu_lock(&node->mu);
    st.state = node->state;
    nsync_mu_unlock(&node->mu);
    if (st.state == FIPS_NODE_RUNNING || st.state == FIPS_NODE_DEGRADED) fipsnode_learn_identity(node);
    nsync_mu_lock(&node->identity_mu);
    if (node->identity_known) { strcpy(st.npub, node->npub); memcpy(st.ipv6, node->ipv6, 16); }
    nsync_mu_unlock(&node->identity_mu);
    GoRefPtr ref = acquire(node);
    const fipsd_control_snapshot *s = ref.ptr;
    if (s) {
        st.peers = s->peer_count > UINT32_MAX ? UINT32_MAX : (uint32_t)s->peer_count;
        st.sessions = s->session_count > UINT32_MAX ? UINT32_MAX : (uint32_t)s->session_count;
    }
    go_refptr_release(&ref);
    fipsd_ustack_counters k = fipsd_ustack_counters_read(fipsd_assembly_ustack(node->assembly));
    st.streams = k.streams > UINT32_MAX ? UINT32_MAX : (uint32_t)k.streams;
    fipsd_nostr_health h;
    st.rendezvous = (uint32_t)fipsnode_rendezvous(node, &h);
    st.relays = h.relays; st.relays_usable = h.usable; st.relays_live = h.live;
    st.advert_published = h.advert ? 1u : 0u;
    *out = st;
    return 0;
}

static bool usable_connectivity(const char *c)
{
    /* fipsd marks a peer heard within the link-dead timeout "connected" and
     * an older one "stale"; both still carry traffic (metadesk's rule). */
    return c && (!strcmp(c, "connected") || !strcmp(c, "stale") || !strcmp(c, "active"));
}

int fips_node_peer_status(fips_node *node, const char *npub, fips_peer_status *out)
{
    if (!node || !npub || !out) return EINVAL;
    fips_peer_identity id;
    if (fips_peer_identity_from_npub(node->secp, npub, strlen(npub), &id) != FIPS_IDENTITY_OK) return EINVAL;
    fips_peer_status st;
    memset(&st, 0, sizeof st);
    memcpy(st.ipv6, id.address.bytes, 16);
    for (size_t i = 0; i < node->configured_count; ++i)
        if (!memcmp(node->configured[i].bytes, id.node_addr.bytes, 16)) st.configured = true;
    char hex[33];
    if (fips_node_addr_format(&id.node_addr, hex, sizeof hex) != FIPS_IDENTITY_OK) return EINVAL;
    GoRefPtr ref = acquire(node);
    const fipsd_control_snapshot *s = ref.ptr;
    if (s) {
        size_t i;
        json_t *row;
        if (s->peers) json_array_foreach(s->peers, i, row) {
            const char *addr = json_string_value(json_object_get(row, "node_addr"));
            if (!addr || strcmp(addr, hex)) continue;
            st.link_up = true;
            st.link_usable = usable_connectivity(json_string_value(json_object_get(row, "connectivity"))) &&
                             json_is_integer(json_object_get(row, "link_id"));
            break;
        }
        if (s->sessions) json_array_foreach(s->sessions, i, row) {
            const char *addr = json_string_value(json_object_get(row, "remote_addr"));
            const char *state = json_string_value(json_object_get(row, "state"));
            if (addr && !strcmp(addr, hex) && state && !strcmp(state, "established")) { st.session_up = true; break; }
        }
        for (size_t j = 0; j < s->cache.entry_count; ++j) {
            const fipsd_control_cache_entry *e = &s->cache.entries[j];
            if (e->node_addr && !strcmp(e->node_addr, hex) && e->path_mtu) { st.path_mtu = *e->path_mtu; break; }
        }
    }
    go_refptr_release(&ref);
    st.route_usable = st.session_up || st.link_usable;
    *out = st;
    return 0;
}
