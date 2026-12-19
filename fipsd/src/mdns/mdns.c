/* The mdns subsystem: upstream's LanRendezvous runtime and the node's LAN
 * candidate handling, over this daemon's runtime, the node's netmon, its dial
 * path and its path candidate intake. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "mdns/mdns.h"
#include "mdns/browser.h"
#include "mdns/lan.h"
#include "mdns/responder.h"
#include "mdns/socket.h"
#include "config/config.h"
#include "control/snapshot.h"
#include "log.h"
#include "transport/udp/udp.h"
#include <errno.h>
#include <nsync.h>
#include <fips/identity/encoding.h>
#include <fips/identity/node_addr.h>
#include <libgo/fiber.h>
#include <select.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MODULE "mdns"
#define RX_QUEUE 256u
#define SENT_RING 64u
#define SENT_WINDOW_MS 5000u
/* Upstream re-offers held LAN candidates on its one-second node tick; here
 * the same retry is a deadline armed only while candidates are held. */
#define LAN_RETRY_MS 1000u
/* A dial the dispatcher has not published within this long after it was
 * queued is over (refused, or failed before its leg was published). */
#define DIAL_SETTLE_MS 1000u
#define OUT_MAX 16u
#define NODES_MAX 256u

typedef struct lan_publication {
    nsync_mu mu;
    fips_lan_snapshot current, next; /* next belongs to the engine only */
    void (*changed)(void *);
    void *user;
    bool dirty, network_failed;
} lan_publication;

typedef struct sent_hash { uint64_t hash, at_ms; } sent_hash;
struct fipsd_mdns_service {
    fipsd_subsystem subsystem;
    GoSwap *configs;
    const fips_secp *secp;
    bool report_only;
    lan_publication *publication;
    fipsd_node_handlers *handlers;
    const fipsd_node_context *ctx;
    const fipsd_transport_registry *transports;
    fipsd_mdns_sockets sockets;
    fipsd_mdns_io io;
    fipsd_netmon *netmon;        /* the node's; mDNS watches it */
    fipsd_netmon_watch *watch;
    GoChannel *rx, *bound, *stop, *events, *netwake;
    fipsd_runtime *rt;
    bool running;
    /* Engine-owned from here. */
    char npub[128], label[FIPSD_MDNS_TEXT_MAX], service_type[FIPSD_MDNS_TEXT_MAX], scope[FIPSD_MDNS_TEXT_MAX];
    bool has_scope;
    uint64_t handshake_timeout_ms;
    fipsd_mdns_responder *responder;
    fipsd_mdns_browser *browser;
    fipsd_lan_pending lan;
    uint64_t lan_next_ms;
    bool browsing;                  /* a UDP transport bound: the browser runs from then on */
    uint16_t port;                  /* advertised; 0 while no bound UDP transport accepts */
    fipsd_mdns_families families;   /* the advertised socket's (when port) */
    size_t iface_count;
    fipsd_mdns_iface_addrs ifaces[FIPSD_MDNS_MAX_INTERFACES];
    bool joined[FIPSD_MDNS_MAX_INTERFACES][2];
    bool have_net;
    uint64_t net_generation;
    GoRefPtr net;
    sent_hash sent[SENT_RING];
    size_t sent_at;
    fipsd_mdns_message *msg;
    fipsd_mdns_out *outs;
    fipsd_mdns_resolved *resolved;
};

static uint32_t rng_uniform(void *user, uint32_t bound) { (void)user; return bound ? randombytes_uniform(bound) : 0; }
static const fipsd_mdns_rng rng = {rng_uniform, NULL};
static uint64_t clock_ms(clockid_t id)
{
    struct timespec ts; clock_gettime(id, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
static uint64_t mono_ms(void) { return clock_ms(CLOCK_MONOTONIC); }
static uint64_t fnv(const uint8_t *p, size_t n)
{
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

static void post(fipsd_mdns_service *s, const fipsd_mdns_event *e)
{
    if (!s->events) return;
    fipsd_mdns_event *owned = malloc(sizeof *owned);
    if (!owned) return;
    *owned = *e;
    if (go_channel_try_send(s->events, owned) != 0) free(owned);
}
static void post_peer(fipsd_mdns_service *s, fipsd_mdns_event_kind kind, const char *npub, const fipsd_mdns_advert_fields *f,
                      const fipsd_mdns_sockaddr *addr, const uint32_t *ifaces, size_t n, const char *reason, const char *fullname)
{
    if (!s->events) return;
    fipsd_mdns_event e = {.kind = kind};
    if (npub) snprintf(e.npub, sizeof e.npub, "%s", npub);
    if (f && f->has_scope) { e.has_scope = true; snprintf(e.scope, sizeof e.scope, "%s", f->scope); }
    if (addr) e.addr = *addr;
    for (size_t i = 0; i < n && i < FIPSD_MDNS_MAX_IFACES; ++i) e.ifaces[e.iface_count++] = ifaces[i];
    if (reason) snprintf(e.reason, sizeof e.reason, "%s", reason);
    if (fullname) snprintf(e.fullname, sizeof e.fullname, "%s", fullname);
    post(s, &e);
}

/* ---- transports ---------------------------------------------------- */
static bool udp_local(fipsd_transport *t, fipsd_mdns_sockaddr *local)
{
    fips_transport_addr addr; const char *text; size_t len; char buf[300]; fipsd_udp_endpoint e;
    if (!fipsd_udp_address(t, &addr) || fips_transport_addr_as_str(&addr, &text, &len) != FIPS_OK || len >= sizeof buf) return false;
    memcpy(buf, text, len); buf[len] = 0;
    if (!fipsd_udp_endpoint_numeric(buf, &e)) return false;
    memset(local, 0, sizeof *local);
    if (e.address.ss_family == AF_INET) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)&e.address;
        local->ip.width = 4; memcpy(local->ip.bytes, &in->sin_addr, 4); local->port = ntohs(in->sin_port);
    } else {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)&e.address;
        local->ip.width = 16; memcpy(local->ip.bytes, &in6->sin6_addr, 16); local->port = ntohs(in6->sin6_port);
        local->scope_id = in6->sin6_scope_id;
    }
    return true;
}
static bool udp_bound(fipsd_transport *t, int *family, uint16_t *port)
{
    fipsd_mdns_sockaddr local;
    if (!udp_local(t, &local)) return false;
    *family = local.ip.width == 4 ? AF_INET : AF_INET6;
    *port = local.port;
    return true;
}
/* Upstream Child::Mdns: the advert names the lowest-id bound UDP transport
 * that accepts inbound handshakes (not outbound_only, accept_connections),
 * listing only the families its socket receives. Bound UDP with none
 * accepting browses only: an advert would name a port that refuses a
 * stranger's first message, and the node still dials what it finds from the
 * lowest-id binding (lowest_udp, upstream find_udp_transport_for_remote_addr). */
typedef struct advert_choice { bool bound; uint16_t port; fipsd_mdns_families families; } advert_choice;
static advert_choice choose_advert(const fipsd_mdns_service *s)
{
    advert_choice c = {0};
    fipsd_transport *best = NULL;
    for (size_t i = 0; i < s->transports->count; ++i) {
        fipsd_transport *t = s->transports->items[i]; fipsd_mdns_sockaddr local;
        if (strcmp(t->type, "udp") || !udp_local(t, &local)) continue;
        c.bound = true;
        if (!t->accept_connections || !local.port || (best && t->id.value >= best->id.value)) continue;
        best = t;
        c.port = local.port;
        c.families = fipsd_mdns_socket_families(&local, fipsd_udp_only_v6(t));
    }
    return c;
}
static const char *families_text(uint16_t port, fipsd_mdns_families f)
{
    if (!port) return "browse-only";
    return f.v4 && f.v6 ? "ipv4 ipv6" : f.v4 ? "ipv4" : "ipv6";
}
/* The lowest-id bound UDP transport, of `family` unless it is AF_UNSPEC. */
static fipsd_transport *lowest_udp(const fipsd_mdns_service *s, int family, uint16_t *port)
{
    fipsd_transport *best = NULL;
    for (size_t i = 0; i < s->transports->count; ++i) {
        fipsd_transport *t = s->transports->items[i]; int f; uint16_t p;
        if (strcmp(t->type, "udp") || !udp_bound(t, &f, &p) || (family != AF_UNSPEC && f != family)) continue;
        if (!best || t->id.value < best->id.value) { best = t; if (port) *port = p; }
    }
    return best;
}

/* ---- sending ------------------------------------------------------- */
static size_t iface_slot(const fipsd_mdns_service *s, uint32_t index)
{
    for (size_t i = 0; i < s->iface_count; ++i) if (s->ifaces[i].index == index) return i;
    return SIZE_MAX;
}
/* The engine keys both families' DNS records by adapter so a response
 * arriving via IPv4 can also resolve a scoped AAAA record on that link. */
static uint32_t socket_index(const fipsd_mdns_iface_addrs *iface, int family)
{
#if defined(_WIN32)
    if (family == AF_INET6) return iface->ipv6_index;
#else
    (void)family;
#endif
    return iface->index;
}
static bool resolved_socket_addr(const fipsd_mdns_service *s, const fipsd_mdns_scoped_ip *ip,
                                 uint16_t port, fipsd_mdns_sockaddr *out)
{
#if defined(_WIN32)
    if (ip->ip.width == 16) {
        size_t slot = iface_slot(s, ip->scope);
        if (slot == SIZE_MAX || !s->joined[slot][1]) {
            *out = (fipsd_mdns_sockaddr){.ip = ip->ip, .port = port};
            return false;
        }
        fipsd_mdns_scoped_ip native = *ip;
        native.scope = fipsd_mdns_ipv6_is_unicast_link_local(ip->ip.bytes) ? s->ifaces[slot].ipv6_index : 0;
        return fipsd_mdns_socket_addr(&native, port, out);
    }
#else
    (void)s;
#endif
    return fipsd_mdns_socket_addr(ip, port, out);
}
static void remember_sent(fipsd_mdns_service *s, const uint8_t *buf, size_t len, uint64_t now)
{
    s->sent[s->sent_at] = (sent_hash){fnv(buf, len), now};
    s->sent_at = (s->sent_at + 1) % SENT_RING;
}
static bool is_own(const fipsd_mdns_service *s, const uint8_t *buf, size_t len, uint64_t now)
{
    uint64_t h = fnv(buf, len);
    for (size_t i = 0; i < SENT_RING; ++i)
        if (s->sent[i].at_ms && s->sent[i].hash == h && now - s->sent[i].at_ms < SENT_WINDOW_MS) return true;
    return false;
}
static void send_multicast(fipsd_mdns_service *s, size_t slot, const uint8_t *buf, size_t len, uint64_t now)
{
    const fipsd_mdns_iface_addrs *a = &s->ifaces[slot];
    static const uint8_t none[4] = {0};
    remember_sent(s, buf, len, now);
    if (s->joined[slot][0]) (void)s->io.send(s->io.user, a->index, AF_INET, a->v4_count ? a->v4[0] : none, NULL, buf, len);
    if (s->joined[slot][1]) (void)s->io.send(s->io.user, socket_index(a, AF_INET6), AF_INET6, none, NULL, buf, len);
}
static void send_outs(fipsd_mdns_service *s, size_t n, uint64_t now)
{
    static const uint8_t none[4] = {0};
    for (size_t i = 0; i < n; ++i) {
        const fipsd_mdns_out *o = &s->outs[i];
        size_t slot = iface_slot(s, o->ifindex);
        if (slot == SIZE_MAX) continue;
        if (!o->unicast) { send_multicast(s, slot, o->bytes, o->len, now); continue; }
        int family = o->dst.ip.width == 4 ? AF_INET : AF_INET6;
        const fipsd_mdns_iface_addrs *a = &s->ifaces[slot];
        remember_sent(s, o->bytes, o->len, now);
        (void)s->io.send(s->io.user, socket_index(a, family), family, a->v4_count ? a->v4[0] : none, &o->dst, o->bytes, o->len);
    }
}

/* ---- the LAN candidate path (upstream lifecycle handle_lan_events) -- */
typedef struct peer_view {
    fips_node_addr configured[NODES_MAX], connected[NODES_MAX], connecting[NODES_MAX];
    size_t nconfigured, nconnected, nconnecting;
    uint64_t snapshot_wall_ms;
    fipsd_lan_known_labels known;
} peer_view;
static bool hex_node(const char *hex, fips_node_addr *out)
{
    if (!hex || strlen(hex) != 32) return false;
    return sodium_hex2bin(out->bytes, sizeof out->bytes, hex, 32, NULL, NULL, NULL) == 0;
}
/* Configured peers from the configuration; connected and connecting peers
 * from the dispatcher's published snapshot, read afresh at each use so a
 * reload or a dropped link applies at once. */
static peer_view *peer_view_load(fipsd_mdns_service *s)
{
    peer_view *v = calloc(1, sizeof *v);
    if (!v) return NULL;
    const fips_secp *secp = fipsd_node_secp(s->ctx);
    GoRefPtr cfg = fipsd_node_config(s->ctx);
    const fipsd_config_value *peers = cfg.ptr ? fipsd_config_get(cfg.ptr, "peers") : NULL;
    for (size_t i = 0; peers && i < fipsd_config_count(peers) && v->nconfigured < NODES_MAX; ++i) {
        const char *npub = fipsd_config_string(fipsd_config_member(fipsd_config_at(peers, i), "npub"));
        fips_peer_identity id; char canon[128];
        if (!npub || fips_peer_identity_from_npub(secp, npub, strlen(npub), &id) != FIPS_IDENTITY_OK) continue;
        v->configured[v->nconfigured++] = id.node_addr;
        if (fips_peer_identity_npub(&id, canon, sizeof canon) == FIPS_IDENTITY_OK)
            fipsd_lan_known_labels_add(&v->known, canon, &id.node_addr);
    }
    if (cfg.ptr) go_refptr_release(&cfg);
    fipsd_control_provider p = fipsd_node_handlers_provider(s->handlers);
    GoRefPtr ref = p.acquire ? p.acquire(p.user) : (GoRefPtr){0};
    const fipsd_control_snapshot *snap = ref.ptr;
    if (snap) {
        v->snapshot_wall_ms = snap->now_ms;
        for (size_t i = 0; i < snap->peer_meta_count && v->nconnected < NODES_MAX; ++i) {
            if (!snap->peer_meta[i].is_active) continue;
            fips_node_addr a; memcpy(a.bytes, snap->peer_meta[i].node_addr, sizeof a.bytes);
            v->connected[v->nconnected++] = a;
            if (snap->peer_meta[i].npub) fipsd_lan_known_labels_add(&v->known, snap->peer_meta[i].npub, &a);
        }
        for (size_t i = 0; i < snap->connections_count && v->nconnecting < NODES_MAX; ++i)
            if (hex_node(snap->connections[i].expected_peer, &v->connecting[v->nconnecting])) ++v->nconnecting;
        go_refptr_release(&ref);
    }
    return v;
}
static fipsd_lan_nodes nodes(const fips_node_addr *items, size_t n) { return (fipsd_lan_nodes){items, n}; }
static const fips_onlink_prefixes *on_link_of(const fipsd_mdns_service *s)
{
    static const fips_onlink_prefixes empty_failed = {0};
    const fipsd_network_snapshot *snap = s->net.ptr;
    return snap ? &snap->onlink : &empty_failed;
}
static bool onlink_failed(const fipsd_mdns_service *s)
{
    const fipsd_network_snapshot *snap = s->net.ptr;
    return !snap || snap->failed || fips_onlink_read_failed(&snap->onlink);
}
typedef struct dial_ctx { const peer_view *v; uint64_t now; uint64_t timeout_ms; } dial_ctx;
static bool dial_over(void *user, const fipsd_lan_dialed *d)
{
    const dial_ctx *c = user;
    if (fipsd_lan_nodes_contain(nodes(c->v->connected, c->v->nconnected), &d->node)) return true;
    if (c->now - d->at_ms >= c->timeout_ms) return true;
    return c->v->snapshot_wall_ms >= d->at_wall_ms + DIAL_SETTLE_MS &&
        !fipsd_lan_nodes_contain(nodes(c->v->connecting, c->v->nconnecting), &d->node);
}
/* Upstream dial_pending_lan: drop held pairs of connected nodes and pairs
 * off this node's links, then dial what the in-flight bounds allow. */
static void dial_pending(fipsd_mdns_service *s, peer_view *v, uint64_t now)
{
    s->lan_next_ms = UINT64_MAX;
    fipsd_lan_nodes configured = nodes(v->configured, v->nconfigured);
    fipsd_lan_prune_connected(&s->lan, nodes(v->connected, v->nconnected));
    if (onlink_failed(s)) {
        FIPSD_DEBUG(MODULE, "lan: interface read failed; held candidates kept for the next tick held=%zu", s->lan.count);
        if (s->lan.count) s->lan_next_ms = now + LAN_RETRY_MS;
        return;
    }
    size_t dropped = fipsd_lan_retain_on_link(&s->lan, on_link_of(s));
    if (dropped) FIPSD_DEBUG(MODULE, "lan: dropped pending candidates no longer on this node's links dropped=%zu reason=off-link", dropped);
    dial_ctx dc = {v, now, s->handshake_timeout_ms};
    fipsd_lan_prune_dialed(&s->lan, dial_over, &dc);
    if (!s->lan.count) return;
    size_t order[FIPSD_LAN_MAX_PENDING], n = fipsd_lan_ordered(&s->lan, configured, rng, order);
    fipsd_lan_pair dial[FIPSD_LAN_MAX_PENDING]; size_t nd = 0;
    fips_node_addr picked[FIPSD_LAN_MAX_PENDING]; size_t np = 0;
    size_t in_flight = fipsd_lan_in_flight(&s->lan);
    for (size_t i = 0; i < n; ++i) {
        const fipsd_lan_pair *p = &s->lan.pairs[order[i]];
        bool conf = fipsd_lan_nodes_contain(configured, &p->identity.node_addr);
        if (fipsd_lan_nodes_contain(nodes(picked, np), &p->identity.node_addr) ||
            fipsd_lan_is_dialed(&s->lan, &p->identity.node_addr) ||
            fipsd_lan_nodes_contain(nodes(v->connecting, v->nconnecting), &p->identity.node_addr)) continue;
        if (!conf && in_flight >= FIPSD_LAN_MAX_DIALS_IN_FLIGHT) continue;
        picked[np++] = p->identity.node_addr;
        dial[nd++] = *p;
        if (!conf) ++in_flight;
    }
    uint64_t wall = clock_ms(CLOCK_REALTIME);
    for (size_t i = 0; i < nd; ++i) {
        const fipsd_lan_pair *p = &dial[i];
        fips_transport_addr to; char text[80], short_npub[24];
        (void)fipsd_mdns_sockaddr_text(&p->addr, text, sizeof text);
        if (fips_peer_identity_short_npub(&p->identity, short_npub, sizeof short_npub) != FIPS_IDENTITY_OK) short_npub[0] = 0;
        if (fips_transport_addr_from_socket_addr(p->addr.ip.bytes, p->addr.ip.width, p->addr.port, p->addr.scope_id, &to) != FIPS_OK)
            continue;
        /* Upstream poll_lan_rendezvous: the dial is addressed for a
         * configured peer and an mDNS advert's otherwise (DialOrigin). */
        bool conf = fipsd_lan_nodes_contain(configured, &p->identity.node_addr);
        if (fipsd_node_handlers_learn_identity(s->handlers, &p->identity) != 0 ||
            fipsd_node_handlers_connect_from(s->handlers, &p->identity, p->transport, &to,
                conf ? FIPSD_DIAL_ADDRESSED : FIPSD_DIAL_MDNS_ADVERT) != 0) {
            FIPSD_DEBUG(MODULE, "lan: dial not queued; the dispatcher's command queue is full npub=%s addr=%s", short_npub, text);
            continue;
        }
        FIPSD_INFO(MODULE, "lan: dialling mDNS-discovered peer npub=%s addr=%s", short_npub, text);
        char npub[128];
        if (fips_peer_identity_npub(&p->identity, npub, sizeof npub) != FIPS_IDENTITY_OK) npub[0] = 0;
        post_peer(s, FIPSD_MDNS_EVENT_DIALLED, npub, NULL, &p->addr, p->ifaces, p->iface_count, NULL, NULL);
        fipsd_lan_take(&s->lan, &p->identity.node_addr, &p->addr);
        if (!conf)
            fipsd_lan_note_dialed(&s->lan, &p->identity.node_addr, &p->addr, now, wall);
    }
    if (s->lan.count) s->lan_next_ms = now + LAN_RETRY_MS;
}
/* Upstream udp_lanes: the bound UDP transports with the index of the
 * interface each is bound to, from the netmon snapshot (an interface named
 * there exists now). fipsd has no NAT-traversal bootstrap UDP transports in
 * the registry, which upstream leaves out. */
static size_t udp_lanes(const fipsd_mdns_service *s, fipsd_lan_lane *out)
{
    const fipsd_network_snapshot *snap = s->net.ptr;
    size_t n = 0;
    for (size_t i = 0; i < s->transports->count && n < FIPSD_TRANSPORT_MAX; ++i) {
        fipsd_transport *t = s->transports->items[i]; int family; uint16_t port;
        if (strcmp(t->type, "udp") || !udp_bound(t, &family, &port)) continue;
        uint32_t ifindex = 0;
        for (size_t k = 0; t->interface_name && snap && k < snap->interface_count && !ifindex; ++k)
            if (!strcmp(snap->interfaces[k].name, t->interface_name)) ifindex = snap->interfaces[k].index;
        out[n++] = (fipsd_lan_lane){t->id, ifindex, family == AF_INET};
    }
    return n;
}
/* A linked peer's advert, for the path intake once the advert is handled. */
typedef struct linked_pair { fips_node_addr node; fips_transport_id lane; fipsd_mdns_sockaddr addr; } linked_pair;
typedef struct linked_set { linked_pair items[FIPSD_MDNS_MAX_ADDRS]; size_t count; } linked_set;
static void log_set_full(bool first)
{
    if (first) FIPSD_WARN(MODULE, "LAN discovery candidate set full (%u); new adverts displace held unconfigured candidates",
                          FIPSD_LAN_MAX_PENDING);
}
/* One discovered (npub, address): upstream handle_lan_events's per-event body. */
static void offer_discovered(fipsd_mdns_service *s, peer_view *v, const fipsd_mdns_advert_fields *f,
                             const fipsd_mdns_sockaddr *addr, const uint32_t *ifaces, size_t nif, uint64_t now,
                             linked_set *linked)
{
    char text[80]; (void)fipsd_mdns_sockaddr_text(addr, text, sizeof text);
    fipsd_transport *t = lowest_udp(s, addr->ip.width == 4 ? AF_INET : AF_INET6, NULL);
    if (!t) {
        FIPSD_DEBUG(MODULE, "lan: skip discovered peer with no compatible UDP transport addr=%s", text);
        post_peer(s, FIPSD_MDNS_EVENT_SKIPPED, f->npub, f, addr, ifaces, nif, "no-udp-transport", NULL);
        return;
    }
    if (!fipsd_lan_target_on_link(addr, ifaces, nif, on_link_of(s))) {
        if (onlink_failed(s))
            FIPSD_DEBUG(MODULE, "lan: ignoring advert; this node's interfaces could not be read npub=%s addr=%s reason=interface-read-failed", f->npub, text);
        else
            FIPSD_DEBUG(MODULE, "lan: ignoring advert for an address off the link it arrived on npub=%s addr=%s reason=off-link", f->npub, text);
        post_peer(s, FIPSD_MDNS_EVENT_SKIPPED, f->npub, f, addr, ifaces, nif, "off-link", NULL);
        return;
    }
    fipsd_lan_pair pair = {.transport = t->id, .addr = *addr};
    if (fips_peer_identity_from_npub(fipsd_node_secp(s->ctx), f->npub, f->npub_len, &pair.identity) != FIPS_IDENTITY_OK) {
        FIPSD_DEBUG(MODULE, "lan: skip bad npub npub=%s", f->npub);
        post_peer(s, FIPSD_MDNS_EVENT_SKIPPED, f->npub, f, addr, ifaces, nif, "bad-npub", NULL);
        return;
    }
    char canon[128], short_npub[24];
    if (fips_peer_identity_npub(&pair.identity, canon, sizeof canon) != FIPS_IDENTITY_OK) canon[0] = 0;
    if (fips_peer_identity_short_npub(&pair.identity, short_npub, sizeof short_npub) != FIPS_IDENTITY_OK) short_npub[0] = 0;
    if (fipsd_lan_known_labels_is_impostor(&v->known, canon, &pair.identity.node_addr)) {
        FIPSD_DEBUG(MODULE, "lan: advert refused; its host label is a known peer's under another npub npub=%s addr=%s reason=known-label", short_npub, text);
        post_peer(s, FIPSD_MDNS_EVENT_SKIPPED, f->npub, f, addr, ifaces, nif, "known-label", NULL);
        return;
    }
    /* A linked peer's advert is a path candidate on the UDP instance on its
     * interface (multipath v1 draft, Section 5.4, the note); its offer to the
     * LAN set below stays, and the dial pacer prunes it as connected. */
    if (fipsd_lan_nodes_contain(nodes(v->connected, v->nconnected), &pair.identity.node_addr) &&
        linked->count < FIPSD_MDNS_MAX_ADDRS) {
        fipsd_lan_lane lanes[FIPSD_TRANSPORT_MAX];
        linked_pair *l = &linked->items[linked->count];
        if (fipsd_lan_mdns_lane(lanes, udp_lanes(s, lanes), addr, ifaces, nif, &l->lane)) {
            l->node = pair.identity.node_addr; l->addr = *addr; ++linked->count;
        }
    }
    for (size_t i = 0; i < nif && i < FIPSD_MDNS_MAX_IFACES; ++i) pair.ifaces[pair.iface_count++] = ifaces[i];
    fipsd_lan_pair displaced; bool first = false;
    switch (fipsd_lan_offer_pair(&s->lan, &pair, nodes(v->configured, v->nconfigured), now, rng, &displaced, &first)) {
    case FIPSD_LAN_HELD: case FIPSD_LAN_DUPLICATE: break;
    case FIPSD_LAN_REFUSED_PER_NODE:
        FIPSD_DEBUG(MODULE, "lan: advert refused; node already holds its pending addresses npub=%s addr=%s reason=per-node-limit", short_npub, text);
        post_peer(s, FIPSD_MDNS_EVENT_SKIPPED, f->npub, f, addr, ifaces, nif, "per-node-limit", NULL);
        break;
    case FIPSD_LAN_REPLACED: {
        log_set_full(first);
        char d[80]; (void)fipsd_mdns_sockaddr_text(&displaced.addr, d, sizeof d);
        FIPSD_DEBUG(MODULE, "lan: pending candidate displaced by a newer advert addr=%s reason=set-full", d);
        break;
    }
    case FIPSD_LAN_REFUSED:
        log_set_full(first);
        FIPSD_DEBUG(MODULE, "lan: advert refused; candidate set full of configured peers npub=%s addr=%s reason=set-full", short_npub, text);
        post_peer(s, FIPSD_MDNS_EVENT_SKIPPED, f->npub, f, addr, ifaces, nif, "set-full", NULL);
        break;
    }
}
/* One resolved advert: upstream's event pump (check_advert, one discovered
 * peer per usable address), then the node's handling of the discoveries. */
static void on_resolved(fipsd_mdns_service *s, const fipsd_mdns_resolved *r, uint64_t now)
{
    fipsd_mdns_advert_fields f;
    fipsd_mdns_skip skip = fipsd_mdns_check_advert(r, s->npub, s->has_scope ? s->scope : NULL, &f);
    if (skip != FIPSD_MDNS_ADVERT_OK) {
        static const char *const reasons[] = {"", "no-npub", "own", "cross-scope", "foreign-host", "zero-port"};
        char line[1024];
        if (*fipsd_mdns_skip_line(r, skip, &f, s->has_scope ? s->scope : NULL, line, sizeof line))
            FIPSD_DEBUG(MODULE, "%s", line);
        post_peer(s, FIPSD_MDNS_EVENT_SKIPPED, f.npub_len ? f.npub : NULL, &f, NULL, NULL, 0, reasons[skip], r->fullname);
        return;
    }
    peer_view *v = peer_view_load(s);
    if (!v) return;
    fipsd_lan_prune_connected(&s->lan, nodes(v->connected, v->nconnected));
    linked_set linked = {.count = 0};
    for (size_t i = 0; i < r->addr_count; ++i) {
        fipsd_mdns_sockaddr addr; uint32_t ifaces[FIPSD_MDNS_MAX_IFACES];
        size_t nif = fipsd_mdns_arrival_interfaces(&r->addrs[i], ifaces);
        if (!resolved_socket_addr(s, &r->addrs[i], f.port, &addr)) {
            FIPSD_DEBUG(MODULE, "lan: skip scope-less IPv6 link-local advert npub=%.*s",
                        (int)fipsd_mdns_short_len(f.npub, f.npub_len), f.npub);
            post_peer(s, FIPSD_MDNS_EVENT_SKIPPED, f.npub, &f, &addr, NULL, 0, "scope-less-link-local", r->fullname);
            continue;
        }
        post_peer(s, FIPSD_MDNS_EVENT_DISCOVERED, f.npub, &f, &addr, ifaces, nif, NULL, r->fullname);
        offer_discovered(s, v, &f, &addr, ifaces, nif, now, &linked);
    }
    /* Upstream intake(Feed::Mdns): the dispatcher lists the pair and steps a
     * new one into the peer's Bundle as a Discovery candidate. */
    for (size_t i = 0; i < linked.count; ++i) {
        const linked_pair *l = &linked.items[i];
        fips_transport_addr to;
        if (fips_transport_addr_from_socket_addr(l->addr.ip.bytes, l->addr.ip.width, l->addr.port, l->addr.scope_id, &to) != FIPS_OK)
            continue;
        if (fipsd_node_handlers_path_intake(s->handlers, &l->node, FIPSD_PATH_FEED_MDNS, l->lane, &to) != 0) {
            char text[80]; (void)fipsd_mdns_sockaddr_text(&l->addr, text, sizeof text);
            FIPSD_DEBUG(MODULE, "lan: path candidate not queued; the dispatcher's command queue is full addr=%s", text);
        }
    }
    dial_pending(s, v, now);
    free(v);
}
/* Project the existing browser cache, not the dial queue. Rebuild after
 * changes so a removed endpoint never survives in a truncated/merged row. */
static void publish_snapshot(fipsd_mdns_service *s)
{
    lan_publication *pub = s->publication;
    if (!pub || !pub->dirty) return;
    pub->dirty = false;
    fips_lan_snapshot *next = &pub->next;
    memset(next, 0, sizeof *next);
    next->version = FIPS_LAN_SNAPSHOT_VERSION;
    size_t cursor = 0;
    while (!pub->network_failed && !onlink_failed(s) &&
           fipsd_mdns_browser_resolved_at(s->browser, &cursor, s->resolved)) {
        const fipsd_mdns_resolved *r = s->resolved;
        fipsd_mdns_advert_fields f;
        fips_peer_identity identity;
        char npub[FIPS_NPUB_MAX] = {0};
        if (fipsd_mdns_check_advert(r, s->npub, s->has_scope ? s->scope : NULL, &f) != FIPSD_MDNS_ADVERT_OK ||
            fips_peer_identity_from_npub(s->secp, f.npub, f.npub_len, &identity) != FIPS_IDENTITY_OK ||
            fips_peer_identity_npub(&identity, npub, sizeof npub) != FIPS_IDENTITY_OK) continue;
        uint32_t j = 0;
        while (j < next->node_count && strcmp(next->nodes[j].npub, npub)) ++j;
        if (j >= FIPS_LAN_MAX_NODES) continue;
        fips_lan_node *row = &next->nodes[j];
        for (size_t i = 0; i < r->addr_count && row->endpoint_count < FIPS_LAN_MAX_ENDPOINTS; ++i) {
            fipsd_mdns_sockaddr addr;
            if (!resolved_socket_addr(s, &r->addrs[i], f.port, &addr)) continue;
            uint32_t ifaces[FIPSD_MDNS_MAX_IFACES];
            size_t n = fipsd_mdns_arrival_interfaces(&r->addrs[i], ifaces);
            bool on_link = false;
            for (size_t k = 0; k < n && !on_link; ++k) {
                size_t slot = iface_slot(s, ifaces[k]);
                on_link = slot != SIZE_MAX && s->joined[slot][addr.ip.width == 16] &&
                    fipsd_lan_target_on_link(&addr, &ifaces[k], 1, on_link_of(s));
            }
            if (!on_link) continue;
            fips_lan_endpoint ep = {.scope_id = addr.scope_id, .port = addr.port, .address_len = addr.ip.width};
            memcpy(ep.address, addr.ip.bytes, addr.ip.width);
            uint32_t k = 0;
            while (k < row->endpoint_count && memcmp(&row->endpoints[k], &ep, sizeof ep)) ++k;
            if (k == row->endpoint_count) row->endpoints[row->endpoint_count++] = ep;
        }
        if (row->endpoint_count && j == next->node_count) {
            memcpy(row->npub, npub, sizeof npub);
            ++next->node_count;
        }
    }
    nsync_mu_lock(&pub->mu);
    bool changed = next->node_count != pub->current.node_count ||
        memcmp(next->nodes, pub->current.nodes, sizeof next->nodes) != 0;
    if (changed) {
        next->generation = pub->current.generation + 1;
        pub->current = *next;
    }
    nsync_mu_unlock(&pub->mu);
    if (changed && pub->changed) pub->changed(pub->user);
}

static void drain_browser(fipsd_mdns_service *s, uint64_t now)
{
    char name[FIPSD_MDNS_TEXT_MAX];
    while (fipsd_mdns_browser_next_removed(s->browser, name, sizeof name)) {
        if (s->publication) s->publication->dirty = true;
        FIPSD_DEBUG(MODULE, "lan: service removed fullname=%s", name);
        post_peer(s, FIPSD_MDNS_EVENT_REMOVED, NULL, NULL, NULL, NULL, 0, NULL, name);
    }
    while (fipsd_mdns_browser_next_resolved(s->browser, s->resolved)) {
        if (s->publication) s->publication->dirty = true;
        if (!s->report_only) on_resolved(s, s->resolved, now);
    }
}
static void lan_tick(fipsd_mdns_service *s, uint64_t now)
{
    uint64_t refused = 0;
    if (fipsd_lan_expire(&s->lan, now, &refused))
        FIPSD_INFO(MODULE, "LAN discovery candidate set below its bound again refused=%llu", (unsigned long long)refused);
    peer_view *v = peer_view_load(s);
    if (!v) { s->lan_next_ms = now + LAN_RETRY_MS; return; }
    dial_pending(s, v, now);
    free(v);
}

/* ---- network and advert ------------------------------------------- */
/* The responder's interfaces: each with only the advertised socket's
 * families' addresses (upstream disables mdns-sd's interfaces of a family
 * the socket does not receive), so no A or AAAA record names an address the
 * socket never answers on. An interface left with none is not announced. */
static void push_interfaces(fipsd_mdns_service *s, uint64_t now)
{
    fipsd_mdns_iface_addrs adv[FIPSD_MDNS_MAX_INTERFACES]; size_t n = 0;
    for (size_t i = 0; i < s->iface_count; ++i) {
        fipsd_mdns_iface_addrs a = s->ifaces[i];
        if (!s->families.v4) a.v4_count = 0;
        if (!s->families.v6) a.v6_count = 0;
        if (a.v4_count || a.v6_count) adv[n++] = a;
    }
    fipsd_mdns_responder_set_interfaces(s->responder, adv, n, now);
}
static bool same_addrs(const fipsd_mdns_iface_addrs *a, const fipsd_mdns_iface_addrs *b)
{
    return a->v4_count == b->v4_count && a->v6_count == b->v6_count &&
        !memcmp(a->v4, b->v4, sizeof a->v4[0] * a->v4_count) && !memcmp(a->v6, b->v6, sizeof a->v6[0] * a->v6_count);
}
static void apply_network(fipsd_mdns_service *s, uint64_t now)
{
    GoRefPtr ref = fipsd_netmon_snapshot(s->netmon);
    const fipsd_network_snapshot *snap = ref.ptr;
    if (!snap || (s->have_net && snap->generation == s->net_generation)) { if (ref.ptr) go_refptr_release(&ref); return; }
    fipsd_mdns_iface_addrs next[FIPSD_MDNS_MAX_INTERFACES]; size_t n = 0;
    for (size_t i = 0; i < snap->interface_count && n < FIPSD_MDNS_MAX_INTERFACES; ++i) {
        const fipsd_interface *itf = &snap->interfaces[i];
        if (!itf->up || itf->loopback) continue;
        fipsd_mdns_iface_addrs a = {.index = itf->index};
#if defined(_WIN32)
        if (itf->no_multicast) continue;
        a.ipv6_index = itf->ipv6_index;
#endif
        for (size_t k = 0; k < snap->address_count; ++k) {
            const fipsd_interface_address *ad = &snap->addresses[k];
            if (ad->index != itf->index) continue;
            if (ad->ip.width == 4 && a.v4_count < FIPSD_MDNS_IFACE_ADDRS) memcpy(a.v4[a.v4_count++], ad->ip.bytes, 4);
            if (ad->ip.width == 16 && a.v6_count < FIPSD_MDNS_IFACE_ADDRS) memcpy(a.v6[a.v6_count++], ad->ip.bytes, 16);
        }
        if (a.v4_count || a.v6_count) next[n++] = a;
    }
    bool next_joined[FIPSD_MDNS_MAX_INTERFACES][2] = {{false}};
    bool rebrowse = false;
    for (size_t i = 0; i < s->iface_count; ++i) {
        const fipsd_mdns_iface_addrs *old = &s->ifaces[i];
        size_t k = 0;
        while (k < n && next[k].index != old->index) ++k;
        bool v4_same = k < n && next[k].v4_count && old->v4_count && !memcmp(next[k].v4[0], old->v4[0], 4);
        if (s->joined[i][0] && !v4_same) s->io.leave(s->io.user, old->index, AF_INET, old->v4[0]);
        else if (s->joined[i][0]) next_joined[k][0] = true;
        uint32_t old_v6 = socket_index(old, AF_INET6);
        bool v6_same = k < n && next[k].v6_count && socket_index(&next[k], AF_INET6) == old_v6;
        if (s->joined[i][1] && !v6_same) s->io.leave(s->io.user, old_v6, AF_INET6, old->v6[0]);
        else if (s->joined[i][1]) next_joined[k][1] = true;
        if (k == n) { FIPSD_DEBUG(MODULE, "lan: interface %u left", old->index); fipsd_mdns_browser_forget_interface(s->browser, old->index); }
        else if (!same_addrs(old, &next[k]) || socket_index(&next[k], AF_INET6) != old_v6) {
            FIPSD_DEBUG(MODULE, "lan: interface %u addresses changed", old->index);
#if defined(_WIN32)
            /* A still-up adapter can have moved links. Don't project old
             * records onto a replacement subnet or IPv6 zone. */
            fipsd_mdns_browser_forget_interface(s->browser, old->index);
            rebrowse = true;
#endif
        }
    }
    fipsd_mdns_iface_addrs usable[FIPSD_MDNS_MAX_INTERFACES]; size_t nu = 0;
    bool usable_joined[FIPSD_MDNS_MAX_INTERFACES][2];
    for (size_t k = 0; k < n; ++k) {
        bool known = iface_slot(s, next[k].index) != SIZE_MAX;
        if (next[k].v4_count && !next_joined[k][0]) next_joined[k][0] = s->io.join(s->io.user, next[k].index, AF_INET, next[k].v4[0]);
        uint32_t v6 = socket_index(&next[k], AF_INET6);
        if (v6 && next[k].v6_count && !next_joined[k][1])
            next_joined[k][1] = s->io.join(s->io.user, v6, AF_INET6, next[k].v6[0]);
        if (!next_joined[k][0] && !next_joined[k][1]) {
            if (known && s->publication) fipsd_mdns_browser_forget_interface(s->browser, next[k].index);
            if (!known) FIPSD_DEBUG(MODULE, "lan: interface %u has no multicast membership; not used", next[k].index);
            continue;
        }
        if (!known) { rebrowse = true; FIPSD_DEBUG(MODULE, "lan: interface %u joined (ipv4=%d ipv6=%d)", next[k].index, next_joined[k][0], next_joined[k][1]); }
        usable[nu] = next[k];
        usable_joined[nu][0] = next_joined[k][0]; usable_joined[nu][1] = next_joined[k][1];
        ++nu;
    }
    memcpy(s->ifaces, usable, sizeof usable[0] * nu);
    memcpy(s->joined, usable_joined, sizeof usable_joined[0] * nu);
    s->iface_count = nu;
    if (s->have_net) go_refptr_release(&s->net);
    s->net = ref; s->have_net = true; s->net_generation = snap->generation;
    if (s->publication) s->publication->dirty = true;
    if (s->responder) push_interfaces(s, now);
    if (rebrowse && s->browsing) fipsd_mdns_browser_restart(s->browser, now);
    if (s->lan.count) s->lan_next_ms = now; /* re-judge held candidates against the new links */
}
/* On every UDP bind and unbind: the browser starts with the first bound UDP
 * transport; the advert follows choose_advert. A change of families, or no
 * accepting binding left, withdraws the advert with goodbyes for every
 * record before any new one is probed; a port change alone re-announces
 * (the SRV is a cache-flush record). */
static void update_advert(fipsd_mdns_service *s, uint64_t now)
{
    advert_choice c = choose_advert(s);
    if (!c.bound && !s->browsing) return;
    bool first = !s->browsing;
    bool families_changed = c.port && s->port && (c.families.v4 != s->families.v4 || c.families.v6 != s->families.v6);
    if (!first && c.port == s->port && !families_changed) return;
    if (s->port && (!c.port || families_changed)) {
        size_t n = fipsd_mdns_responder_goodbye(s->responder, s->outs, OUT_MAX);
        send_outs(s, n, now);
        fipsd_mdns_responder_set_port(s->responder, 0, now);
    }
    uint16_t old = s->port;
    s->port = c.port;
    if (c.port) s->families = c.families;
    push_interfaces(s, now);
    if (c.port) fipsd_mdns_responder_set_port(s->responder, c.port, now);
    const char *fam = families_text(c.port, c.families);
    fipsd_mdns_event e = {.kind = first ? FIPSD_MDNS_EVENT_STARTED : FIPSD_MDNS_EVENT_ADVERTISED, .addr = {.port = c.port}};
    snprintf(e.npub, sizeof e.npub, "%s", s->npub);
    snprintf(e.reason, sizeof e.reason, "%s", fam);
    if (first) {
        s->browsing = true;
        fipsd_mdns_browser_restart(s->browser, now);
        if (c.port)
            FIPSD_INFO(MODULE, "lan: mDNS discovery started instance=%s.%s port=%u families=%s scope=%s",
                       fipsd_mdns_responder_label(s->responder), s->service_type, c.port, fam, s->has_scope ? s->scope : "(none)");
        else
            FIPSD_INFO(MODULE, "lan: mDNS discovery started browsing only; no UDP transport accepts inbound handshakes, "
                       "so this node is not advertised scope=%s", s->has_scope ? s->scope : "(none)");
    } else if (!c.port) FIPSD_INFO(MODULE, "lan: advert withdrawn; no bound UDP transport accepts inbound handshakes, browsing only");
    else if (!old) FIPSD_INFO(MODULE, "lan: advertising UDP port=%u families=%s", c.port, fam);
    else if (old != c.port && !families_changed) FIPSD_INFO(MODULE, "lan: advertised UDP port changed port=%u", c.port);
    else FIPSD_INFO(MODULE, "lan: advert withdrawn and restarted for a binding of other families port=%u families=%s", c.port, fam);
    post(s, &e);
}

/* ---- the engine ---------------------------------------------------- */
static void handle_datagram(fipsd_mdns_service *s, fipsd_mdns_datagram *d, uint64_t now)
{
    if (!s->browsing || !d->ifindex) return;
    uint32_t adapter = d->ifindex;
#if defined(_WIN32)
    bool v6 = d->src.ip.width == 16;
    size_t slot = 0;
    while (slot < s->iface_count &&
           (!s->joined[slot][v6] || socket_index(&s->ifaces[slot], v6 ? AF_INET6 : AF_INET) != d->ifindex))
        ++slot;
    if (slot == s->iface_count) return;
    adapter = s->ifaces[slot].index;
#else
    if (iface_slot(s, adapter) == SIZE_MAX) return;
#endif
    if (!fipsd_mdns_decode(d->bytes, d->len, s->msg)) return;
    /* RFC 6762 Section 6: a response not from port 5353 is ignored. */
    if (fipsd_mdns_is_response(s->msg) && d->src.port != FIPSD_MDNS_PORT) return;
    /* Only responses and probes are judged as our own echo: they carry our
     * names, so another node never sends the same bytes. A plain browse query
     * from another node on this host can be byte-identical to ours, and must
     * still be answered. */
    bool own = (fipsd_mdns_is_response(s->msg) || s->msg->nscount) && is_own(s, d->bytes, d->len, now);
    if (s->responder) fipsd_mdns_responder_on_message(s->responder, s->msg, adapter, &d->src, own, now);
    if (fipsd_mdns_is_response(s->msg)) {
        fipsd_mdns_browser_ingest(s->browser, s->msg, adapter, now);
        drain_browser(s, now);
    }
}
static void run_due(fipsd_mdns_service *s, uint64_t now)
{
    if (s->responder) send_outs(s, fipsd_mdns_responder_poll(s->responder, now, s->outs, OUT_MAX), now);
    if (!s->browsing) return;
    fipsd_mdns_browser_expire(s->browser, now);
    drain_browser(s, now);
    publish_snapshot(s);
    uint8_t query[FIPSD_MDNS_MAX_PACKET];
    size_t len = fipsd_mdns_browser_query(s->browser, now, query, sizeof query);
    if (len) for (size_t i = 0; i < s->iface_count; ++i) send_multicast(s, i, query, len, now);
    if (!s->report_only && s->lan_next_ms <= now) lan_tick(s, now);
}
static uint64_t next_deadline(const fipsd_mdns_service *s)
{
    uint64_t at = s->responder ? fipsd_mdns_responder_deadline(s->responder) : UINT64_MAX;
    if (s->browsing) {
        uint64_t b = fipsd_mdns_browser_deadline(s->browser);
        if (b < at) at = b;
        if (s->lan_next_ms < at) at = s->lan_next_ms;
        uint64_t e = fipsd_lan_next_expiry(&s->lan);
        if (e < at) at = e;
    }
    return at;
}
static void engine(void *arg)
{
    fipsd_mdns_service *s = arg;
    gof_set_name("mdns");
    GoChannel *done = go_context_done(fipsd_runtime_context(s->rt));
    uint64_t now = mono_ms();
    apply_network(s, now);
    if (s->report_only) {
        s->browsing = true;
        fipsd_mdns_browser_restart(s->browser, now);
        FIPSD_INFO(MODULE, "lan: report-only mDNS browser started");
    } else update_advert(s, now);
    run_due(s, now);
    GoChannel *network = s->report_only ? fipsd_netmon_events(s->netmon) : s->netwake;
    for (;;) {
        void *value = NULL, *cancel = NULL;
        GoSelectCase cases[] = {
            {GO_SELECT_RECEIVE, s->stop, NULL, &cancel},
            {GO_SELECT_RECEIVE, done, NULL, &cancel},
            {GO_SELECT_RECEIVE, s->rx, NULL, &value},
            {GO_SELECT_RECEIVE, network, NULL, &value},
            {GO_SELECT_RECEIVE, s->bound, NULL, &value}};
        now = mono_ms();
        uint64_t at = next_deadline(s);
        int selected;
        if (at == UINT64_MAX) selected = go_select(cases, 5);
        else selected = go_select_timeout(cases, 5, at > now ? at - now : 0).selected_case;
        if (selected == 0 || selected == 1) break;
        now = mono_ms();
        if (selected == 2 && value) {
            handle_datagram(s, value, now); free(value);
            for (unsigned k = 1; k < FIPSD_MDNS_RX_BATCH && go_channel_try_receive(s->rx, &value) == 0; ++k) { handle_datagram(s, value, now); free(value); }
        } else if (selected == 3) {
            /* The node's netmon events since the last wake, coalesced. */
            uint32_t kinds;
            if (s->report_only) {
                fipsd_netmon_event *event = value;
                if (!event) break; /* our monitor has stopped */
                kinds = 1u << event->kind;
                free(event);
            } else kinds = fipsd_netmon_watch_take(s->watch);
            const uint32_t edges = 1u << FIPSD_INTERFACE_UP | 1u << FIPSD_INTERFACE_DOWN | 1u << FIPSD_INTERFACE_ADDR_CHANGE;
            const bool refresh = kinds & (1u << FIPSD_NETWORK_REFRESH);
            if (s->publication) {
                bool failed = kinds & (1u << FIPSD_NETWORK_READ_FAILED);
                if ((failed || refresh) && s->publication->network_failed != failed) {
                    s->publication->network_failed = failed;
                    s->publication->dirty = true;
                }
            }
            if ((kinds & edges) || (refresh && !s->have_net)) apply_network(s, now);
        } else if (selected == 4 && !s->report_only) update_advert(s, now);
        run_due(s, now);
    }
    /* Goodbyes for every record (RFC 6762 Section 10.1), then the sockets. */
    if (s->responder) send_outs(s, fipsd_mdns_responder_goodbye(s->responder, s->outs, OUT_MAX), mono_ms());
    for (size_t i = 0; i < s->iface_count; ++i) {
        if (s->joined[i][0]) s->io.leave(s->io.user, s->ifaces[i].index, AF_INET, s->ifaces[i].v4[0]);
        if (s->joined[i][1]) s->io.leave(s->io.user, s->ifaces[i].index, AF_INET6, s->ifaces[i].v6[0]);
    }
    s->io.close(s->io.user);
    if (!s->report_only) fipsd_netmon_watch_remove(s->netmon, s->watch);
    s->watch = NULL;
    FIPSD_INFO(MODULE, "lan: mDNS discovery stopped");
}

static int start(fipsd_subsystem *subsystem, fipsd_runtime *rt)
{
    fipsd_mdns_service *s = subsystem->user;
    s->rt = rt;
    GoRefPtr cfg = go_swap_load(s->configs);
    const fipsd_config *config = cfg.ptr;
    const char *type = fipsd_config_string(fipsd_config_get(config, "node.rendezvous.lan.service_type"));
    snprintf(s->service_type, sizeof s->service_type, "%s", type ? type : FIPSD_MDNS_SERVICE_TYPE);
    s->has_scope = fipsd_mdns_resolve_scope(fipsd_config_string(fipsd_config_get(config, "node.rendezvous.lan.scope")),
                                            fipsd_config_string(fipsd_config_get(config, "node.rendezvous.nostr.app")),
                                            s->scope, sizeof s->scope);
    uint64_t hs = fipsd_config_uint(fipsd_config_get(config, "node.rate_limit.handshake_timeout_secs"));
    s->handshake_timeout_ms = (hs ? hs : 30) * 1000u;
    go_refptr_release(&cfg);
    size_t tl = strlen(s->service_type);
    if (tl < 8 || strcmp(s->service_type + tl - 7, ".local.")) {
        FIPSD_WARN(MODULE, "LAN mDNS discovery not started: service type %s must end with .local.", s->service_type);
        return s->report_only ? -1 : 0;
    }
    uint64_t now = mono_ms();
    if (!s->report_only) {
        bool any_udp = false;
        for (size_t i = 0; i < s->transports->count; ++i) any_udp |= !strcmp(s->transports->items[i]->type, "udp");
        if (!any_udp) {
            FIPSD_WARN(MODULE, "LAN mDNS discovery not started: no advertised port, configure a UDP transport");
            return 0;
        }
        s->secp = fipsd_node_secp(s->ctx);
        fips_xonly_pubkey key = fips_identity_pubkey(fipsd_node_identity(s->ctx));
        if (fips_encode_npub(&key, s->npub, sizeof s->npub) != FIPS_IDENTITY_OK) {
            FIPSD_ERROR(MODULE, "cannot encode this node's npub"); return -1;
        }
        fipsd_mdns_advert_label(s->npub, s->label, sizeof s->label);
        fipsd_mdns_txt_entry txt[3]; size_t ntxt = 0;
        txt[ntxt++] = (fipsd_mdns_txt_entry){FIPSD_MDNS_TXT_NPUB, s->npub};
        if (s->has_scope && *s->scope) txt[ntxt++] = (fipsd_mdns_txt_entry){FIPSD_MDNS_TXT_SCOPE, s->scope};
        txt[ntxt++] = (fipsd_mdns_txt_entry){FIPSD_MDNS_TXT_VERSION, FIPSD_MDNS_TXT_PROTOCOL_VERSION};
        fipsd_mdns_responder_config rc = {
            .service_type = s->service_type, .label = s->label, .txt = txt, .txt_count = ntxt, .rng = rng};
        s->responder = fipsd_mdns_responder_create(&rc);
        s->outs = malloc(sizeof *s->outs * OUT_MAX);
    }
    s->browser = fipsd_mdns_browser_create(s->service_type, rng, now);
    s->msg = malloc(sizeof *s->msg);
    s->resolved = malloc(sizeof *s->resolved);
    if ((!s->report_only && (!s->responder || !s->outs)) || !s->browser || !s->msg || !s->resolved) {
        FIPSD_WARN(MODULE, "LAN mDNS discovery not started: invalid service type %s or out of memory", s->service_type);
        return s->report_only ? -1 : 0;
    }
    if (s->io.open(s->io.user, rt, s->rx) != 0) {
        FIPSD_WARN(MODULE, "LAN mDNS discovery not started: cannot open the mDNS sockets on port %u", FIPSD_MDNS_PORT);
        return s->report_only ? -1 : 0;
    }
    /* One netmon per daemon: watch the node's. Changes from here on wake the
     * engine; it reads the snapshot already published when it starts. */
    if (!s->report_only) s->watch = fipsd_netmon_watch_add(s->netmon, s->netwake);
    bool netmon_ok = s->report_only ? fipsd_netmon_start(s->netmon, rt, 1) == 0 : s->watch != NULL;
    if (!netmon_ok || fipsd_runtime_spawn(rt, engine, s) != 0) {
        FIPSD_ERROR(MODULE, "cannot start the mDNS engine");
        if (s->report_only) fipsd_netmon_stop(s->netmon);
        else fipsd_netmon_watch_remove(s->netmon, s->watch);
        s->watch = NULL;
        s->io.close(s->io.user);
        return -1;
    }
    s->running = true;
    return 0;
}
static void stop(fipsd_subsystem *subsystem, fipsd_runtime *rt)
{
    (void)rt;
    fipsd_mdns_service *s = subsystem->user;
    if (!s->running) return;
    go_channel_close(s->stop);
    if (s->report_only) fipsd_netmon_stop(s->netmon);
}
static fipsd_mdns_service *service_create(GoSwap *configs, bool report_only)
{
    if (sodium_init() < 0) { errno = EIO; return NULL; }
    fipsd_mdns_service *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->configs = configs; s->report_only = report_only;
    s->lan_next_ms = UINT64_MAX;
    fipsd_mdns_sockets_init(&s->sockets);
    s->io = fipsd_mdns_sockets_io(&s->sockets);
    s->rx = go_channel_create(RX_QUEUE);
    s->bound = go_channel_create(8);
    s->stop = go_channel_create(1);
    if (!report_only) s->netwake = go_channel_create(1);
    if (!s->rx || !s->bound || !s->stop || (!report_only && !s->netwake)) {
        fipsd_mdns_service_destroy(s);
        errno = ENOMEM;
        return NULL;
    }
    s->subsystem = (fipsd_subsystem){.name = "mdns", .start = start, .stop = stop, .user = s};
    return s;
}
fipsd_mdns_service *fipsd_mdns_service_create(GoSwap *configs, fipsd_node *node, fipsd_node_handlers *handlers)
{
    fipsd_mdns_service *s = service_create(configs, false);
    if (!s) return NULL;
    s->handlers = handlers;
    s->ctx = fipsd_node_get_context(node);
    s->transports = fipsd_node_transports(node);
    s->netmon = fipsd_node_netmon(s->ctx);
    for (size_t i = 0; i < s->transports->count; ++i)
        if (!strcmp(s->transports->items[i]->type, "udp")) (void)fipsd_udp_watch_bound(s->transports->items[i], s->bound);
    return s;
}
fipsd_mdns_service *fipsd_mdns_report_create(GoSwap *configs, const fips_secp *secp, const fipsd_netmon_source *source)
{
    fipsd_mdns_service *s = service_create(configs, true);
    if (!s) return NULL;
    s->secp = secp;
    s->netmon = fipsd_netmon_create(source);
    if (!s->netmon) { fipsd_mdns_service_destroy(s); errno = ENOMEM; return NULL; }
    return s;
}
int fipsd_mdns_enable_snapshot(fipsd_mdns_service *s, void (*changed)(void *), void *user)
{
    lan_publication *pub = calloc(1, sizeof *pub);
    if (!pub) return ENOMEM;
    pub->current.version = FIPS_LAN_SNAPSHOT_VERSION;
    pub->changed = changed;
    pub->user = user;
    s->publication = pub;
    return 0;
}
int fipsd_mdns_snapshot(fipsd_mdns_service *s, fips_lan_snapshot *out)
{
    if (!s || !s->running || !s->publication) return ENOTSUP;
    lan_publication *pub = s->publication;
    nsync_mu_lock(&pub->mu);
    *out = pub->current;
    nsync_mu_unlock(&pub->mu);
    return 0;
}
fipsd_subsystem *fipsd_mdns_service_subsystem(fipsd_mdns_service *s) { return &s->subsystem; }
static void drain_free(GoChannel *c)
{
    void *v;
    if (!c) return;
    while (go_channel_try_receive(c, &v) == 0) free(v);
}
void fipsd_mdns_service_destroy(fipsd_mdns_service *s)
{
    if (!s) return;
    if (s->have_net) go_refptr_release(&s->net);
    fipsd_mdns_sockets_release(&s->sockets);
    drain_free(s->rx);
    if (s->rx) go_channel_unref(s->rx);
    if (s->bound) { void *v; while (go_channel_try_receive(s->bound, &v) == 0) {} go_channel_unref(s->bound); }
    if (s->stop) go_channel_unref(s->stop);
    if (s->netwake) { void *v; while (go_channel_try_receive(s->netwake, &v) == 0) {} go_channel_unref(s->netwake); }
    fipsd_mdns_responder_destroy(s->responder);
    fipsd_mdns_browser_destroy(s->browser);
    if (s->report_only) fipsd_netmon_destroy(s->netmon);
    free(s->publication);
    free(s->msg); free(s->outs); free(s->resolved);
    free(s);
}
void fipsd_mdns_service_set_io(fipsd_mdns_service *s, const fipsd_mdns_io *io) { s->io = *io; }
void fipsd_mdns_service_observe(fipsd_mdns_service *s, GoChannel *events) { s->events = events; }
