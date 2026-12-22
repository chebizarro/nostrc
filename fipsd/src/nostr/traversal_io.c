#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "nostr/traversal_io.h"
#include "nostr/traversal_machine.h"
#include "nostr/stun.h"
#include "nostr/runtime.h"
#include "nostr/internal.h"
#include "node/status.h"
#include "blocking_executor.h"
#include "log.h"
#include <select.h>
#include <sodium.h>
#if defined(_WIN32)
#include "node/ifinfo_win32.h"
#include "node/netmon.h"
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#endif
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

#define PREFIX_MAX 32u
typedef struct udp_path {
    struct fipsd_traversal_io *owner;
    fipsd_transport *transport;
    fips_transport_addr bound;
    fipsd_stun stun;
    size_t server;
    bool observed, loopback, snapshot_ready;
    fipsd_traversal_prefix prefixes[PREFIX_MAX]; size_t prefix_count;
    fipsd_nostr_traversal addresses; /* worker owned */
    fipsd_nostr_traversal snapshot; /* snapshot_mu; actor reads */
} udp_path;
typedef struct {
    bool used, completed, resend_pending, resent, open_advert;
    char key[65];
    char event_id[65]; /* the held advert a local attempt came from; empty: none */
    uint64_t advert_order;
    fips_peer_identity peer;
    udp_path *path;
    fipsd_tr_machine machine;
    fipsd_nostr_traversal local;
    fips_transport_addr targets[FIPSD_TRAVERSAL_TARGET_MAX], selected;
    size_t target_count, routed_index;
    uint8_t hash[16];
} session;
enum { COMMAND_DEPTH = 64, IDLE_DEPTH = 64, HANDOFF_RESERVE = 16 };
typedef enum { CONNECT, SIGNAL, PUBLISH_RESULT, CONNECT_IDLE, HANDOFF_IDLE } command_kind;
typedef struct command {
    command_kind kind; char key[129]; bool ok, repair, open_advert;
    char event_id[65]; /* Held advert: answered by event id; empty: no answer */
    union {
        fipsd_nostr_traversal signal;
        struct { fips_peer_identity peer; struct command *next; uint64_t order; bool stale; } idle;
    };
} command;
typedef struct { udp_path *path; fips_transport_addr from; size_t len; uint8_t bytes[]; } datagram;
struct fipsd_traversal_io {
    fipsd_nostr_node_driver *driver;
    fipsd_nostr_runtime *relay;
    fipsd_runtime *host;
    const fips_identity *identity;
    char npub[64]; fips_node_addr ours;
    GoChannel *commands, *packets, *stop, *done;
    atomic_uint commands_queued; /* ordinary producers cannot take reserved reply slots */
    command *idle_pending; unsigned idle_count; /* actor-owned; each reply is its own correlation token */
    uint64_t connect_order;
    uint64_t routed_send_at; /* actor-owned, shared by off-link probes and ACKs */
    bool started, share_local;
    nsync_mu snapshot_mu;
    udp_path paths[FIPSD_TRANSPORT_MAX]; size_t path_count;
    char servers[FIPSD_NOSTR_STUN_MAX][FIPSD_NOSTR_URL_MAX + 1]; size_t server_count;
    fipsd_tr_config timing;
    session *sessions; size_t capacity, incoming_capacity;
};
static uint64_t wall(void)
{ struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
static uint64_t mono(void) { return fipsd_transport_now_ms(); }
static void nonce(char out[129])
{ uint8_t bytes[16]; randombytes_buf(bytes, sizeof bytes); sodium_bin2hex(out, 129, bytes, sizeof bytes); }
static bool endpoint(const fips_transport_addr *a, fipsd_udp_endpoint *ep)
{
    if (!a->len || a->len > 256) return false;
    char text[257]; memcpy(text, a->bytes, a->len); text[a->len] = 0;
    return fipsd_udp_endpoint_numeric(text, ep);
}
static const uint8_t *ip_bytes(const struct sockaddr *a)
{
    return a->sa_family == AF_INET ? (const uint8_t *)&((const struct sockaddr_in *)a)->sin_addr :
        ((const struct sockaddr_in6 *)a)->sin6_addr.s6_addr;
}
static bool same_ip(const fips_transport_addr *a, const fips_transport_addr *b)
{
    fipsd_udp_endpoint x, y;
    return endpoint(a, &x) && endpoint(b, &y) && x.address.ss_family == y.address.ss_family &&
        !memcmp(ip_bytes((struct sockaddr *)&x.address), ip_bytes((struct sockaddr *)&y.address), x.address.ss_family == AF_INET ? 4 : 16);
}
static bool unspecified(int family, const uint8_t *ip)
{ static const uint8_t zero[16] = {0}; return !memcmp(ip, zero, family == AF_INET ? 4 : 16); }
static bool is_loopback(int family, const uint8_t *ip)
{
    static const uint8_t loop6[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
    return family == AF_INET ? ip[0] == 127 : !memcmp(ip, loop6, 16);
}
static bool private_ip(int family, const uint8_t *ip)
{
    return family == AF_INET ? ip[0] == 10 || (ip[0] == 172 && (ip[1] & 0xf0) == 16) ||
        (ip[0] == 192 && ip[1] == 168) : (ip[0] & 0xfe) == 0xfc;
}
static bool forbidden(int family, const uint8_t *ip, bool loop)
{
    if (unspecified(family, ip) || (!loop && is_loopback(family, ip))) return true;
    return family == AF_INET ? ip[0] >= 224 || (ip[0] == 169 && ip[1] == 254) ||
        (ip[0] == 100 && (ip[1] & 0xc0) == 64) : ip[0] == 0xff || (ip[0] == 0xfe && (ip[1] & 0xc0) == 0x80);
}
static bool address(const fips_transport_addr *a, fipsd_nostr_address *out)
{
    fipsd_udp_endpoint ep; if (!endpoint(a, &ep)) return false;
    const struct sockaddr *sa = (const struct sockaddr *)&ep.address;
    *out = (fipsd_nostr_address){.protocol = "udp"};
    out->port = ntohs(sa->sa_family == AF_INET ? ((const struct sockaddr_in *)sa)->sin_port : ((const struct sockaddr_in6 *)sa)->sin6_port);
    return inet_ntop(sa->sa_family, ip_bytes(sa), out->ip, sizeof out->ip) != NULL;
}
static void add_local_address(udp_path *p, int family, const uint8_t *own,
    const uint8_t *ip, const uint8_t *mask, const fipsd_nostr_address *base)
{
    size_t bytes = family == AF_INET ? 4 : 16;
    if ((!unspecified(family, own) && memcmp(own, ip, bytes)) || forbidden(family, ip, p->loopback)) return;
    if (p->prefix_count < PREFIX_MAX) {
        fipsd_traversal_prefix *net = &p->prefixes[p->prefix_count++]; net->family = family;
        memcpy(net->ip, ip, bytes); memcpy(net->mask, mask, bytes);
    }
    if (p->owner->share_local && p->addresses.local_count < FIPSD_NOSTR_CANDIDATES_MAX) {
        fipsd_nostr_address a = *base;
        if (inet_ntop(family, ip, a.ip, sizeof a.ip)) p->addresses.local[p->addresses.local_count++] = a;
    }
}
static void enumerate_local_addresses(udp_path *p, int family, const uint8_t *own, const fipsd_nostr_address *base)
{
#if defined(_WIN32)
    fipsd_network_snapshot *s = calloc(1, sizeof(*s));
    if (!s) return;
    /* On truncation the snapshot still contains valid entries; on an
     * IP Helper query failure the zero-initialized snapshot stays empty. */
    (void)fipsd_win_network_read(s);
    size_t bytes = family == AF_INET ? 4 : 16;
    for (size_t i = 0; i < s->address_count; ++i) {
        const fipsd_interface_address *a = &s->addresses[i];
        if (a->ip.width != bytes || a->prefix > bytes * 8) continue;
        for (size_t j = 0; j < s->interface_count; ++j) {
            const fipsd_interface *iface = &s->interfaces[j];
            if (iface->index != a->index || !iface->up ||
                (p->transport->interface_name && strcmp(p->transport->interface_name, iface->name))) continue;
            uint8_t mask[16] = {0};
            for (unsigned bit = 0; bit < a->prefix; ++bit) mask[bit / 8] |= (uint8_t)(0x80u >> (bit % 8));
            add_local_address(p, family, own, a->ip.bytes, mask, base);
            break;
        }
    }
    free(s);
#else
    struct ifaddrs *list = NULL; if (getifaddrs(&list)) return;
    for (struct ifaddrs *i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || !i->ifa_netmask || !(i->ifa_flags & IFF_UP) || i->ifa_addr->sa_family != family ||
            (p->transport->interface_name && strcmp(i->ifa_name, p->transport->interface_name))) continue;
        add_local_address(p, family, own, ip_bytes(i->ifa_addr), ip_bytes(i->ifa_netmask), base);
    }
    freeifaddrs(list);
#endif
}
static void *local_addresses(void *arg)
{
    udp_path *p = arg; fipsd_udp_endpoint bound;
    if (!endpoint(&p->bound, &bound)) return NULL;
    int family = bound.address.ss_family;
    const uint8_t *own = ip_bytes((struct sockaddr *)&bound.address);
    p->loopback = is_loopback(family, own); p->prefix_count = 0;
    p->addresses = (fipsd_nostr_traversal){0};
    fipsd_nostr_address base;
    if (address(&p->bound, &base)) enumerate_local_addresses(p, family, own, &base);
    return NULL;
}
/* Use our own STUN observation, not a peer's STUN hint. The peer's
 * matching claim is a routing hint, not proof of shared LAN membership. */
static bool same_public_ipv4(const fipsd_nostr_traversal *local, const fipsd_nostr_traversal *remote)
{
    struct in_addr ours, theirs;
    if (!local->has_reflexive || !remote->has_reflexive ||
        strcmp(local->reflexive.protocol, "udp") || strcmp(remote->reflexive.protocol, "udp") ||
        !local->reflexive.port || !remote->reflexive.port ||
        inet_pton(AF_INET, local->reflexive.ip, &ours) != 1 ||
        inet_pton(AF_INET, remote->reflexive.ip, &theirs) != 1 ||
        ours.s_addr != theirs.s_addr) return false;
    const uint8_t *ip = (const uint8_t *)&ours;
    return ip[0] && !forbidden(AF_INET, ip, false) && !private_ip(AF_INET, ip);
}
static bool target(const fips_transport_addr *bound, bool loopback,
    const fipsd_traversal_prefix *prefixes, size_t prefix_count,
    const fipsd_nostr_address *a, bool allow_routed, fips_transport_addr *out, bool *routed)
{
    if (strcmp(a->protocol, "udp") || !a->port) return false;
    char text[96]; snprintf(text, sizeof text, strchr(a->ip, ':') ? "[%s]:%u" : "%s:%u", a->ip, a->port);
    fipsd_udp_endpoint ep, local;
    if (!fipsd_udp_endpoint_numeric(text, &ep) || !endpoint(bound, &local) || ep.address.ss_family != local.address.ss_family) return false;
    int family = ep.address.ss_family; const uint8_t *ip = ip_bytes((struct sockaddr *)&ep.address);
    if (forbidden(family, ip, loopback)) return false;
    if (private_ip(family, ip) || is_loopback(family, ip)) {
        bool onlink = false;
        for (size_t i = 0; i < prefix_count; ++i) {
            const fipsd_traversal_prefix *net = &prefixes[i]; bool match = family == net->family;
            for (size_t j = 0; match && j < (family == AF_INET ? 4u : 16u); ++j)
                if ((ip[j] & net->mask[j]) != (net->ip[j] & net->mask[j])) match = false;
            onlink |= match;
        }
        if (!onlink) {
            if (!allow_routed || family != AF_INET || !private_ip(family, ip) || a->port < 1024) return false;
            *routed = true;
        }
    }
    return fipsd_udp_endpoint_addr(&ep, out);
}
size_t fipsd_traversal_targets(const fips_transport_addr *bound, bool loopback,
    const fipsd_traversal_prefix *prefixes, size_t prefix_count,
    const fipsd_nostr_traversal *local, const fipsd_nostr_traversal *remote,
    bool admitted, fips_transport_addr out[FIPSD_TRAVERSAL_TARGET_MAX], size_t *routed_index)
{
    /* An open-discovery peer cannot opt us into probing another subnet.
     * Also require our own opt-in local candidates in this exchange. */
    bool routed_private = admitted && local->local_count && same_public_ipv4(local, remote);
    *routed_index = SIZE_MAX;
    size_t count = 0;
    for (size_t i = 0; i < remote->local_count + (remote->has_reflexive ? 1u : 0u) && count < FIPSD_TRAVERSAL_TARGET_MAX; ++i) {
        const fipsd_nostr_address *a = i < remote->local_count ? &remote->local[i] : &remote->reflexive;
        fips_transport_addr to;
        bool routed = false;
        if (!target(bound, loopback, prefixes, prefix_count, a,
            routed_private && *routed_index == SIZE_MAX && i < remote->local_count, &to, &routed)) continue;
        bool duplicate = false;
        for (size_t j = 0; j < count; ++j) if (fips_transport_addr_equal(&out[j], &to)) duplicate = true;
        if (!duplicate) {
            if (routed) *routed_index = count;
            out[count++] = to;
        }
    }
    return count;
}
unsigned fipsd_traversal_source_rank(const fips_transport_addr *targets, size_t count,
    size_t routed_index, const fips_transport_addr *source)
{
    unsigned rank = 0;
    for (size_t i = 0; i < count; ++i) {
        if (fips_transport_addr_equal(&targets[i], source)) return 2;
        /* Do not widen the off-link exception to another destination port. */
        if (i != routed_index && same_ip(&targets[i], source)) rank = 1;
    }
    return rank;
}
bool fipsd_traversal_routed_send_due(uint64_t *next, uint64_t now)
{
    if (now < *next) return false;
    *next = fn_add(now, 200);
    return true;
}
static void plan(session *s, const fipsd_nostr_traversal *remote)
{
    udp_path *p = s->path;
    s->target_count = fipsd_traversal_targets(&p->bound, p->loopback, p->prefixes, p->prefix_count,
        &s->local, remote, fipsd_nostr_runtime_peer_admitted(p->owner->relay, s->peer.pubkey.bytes), s->targets, &s->routed_index);
}
static fipsd_udp_class classify(void *arg, const uint8_t *bytes, size_t n, const fips_transport_addr *from)
{
    udp_path *p = arg;
    if (!fipsd_is_punch_packet(bytes, n) && !fipsd_stun_packet(bytes, n)) return FIPSD_UDP_FMP;
    if (!from || n > 2048 || go_channel_is_closed(p->owner->stop)) return FIPSD_UDP_DISCARD;
    datagram *d = malloc(sizeof(*d) + n);
    if (d) {
        d->path = p; d->from = *from; d->len = n; memcpy(d->bytes, bytes, n);
        if (go_channel_try_send(p->owner->packets, d)) free(d);
    }
    return FIPSD_UDP_DISCARD;
}
static void finish(fipsd_traversal_io *io, session *s)
{
    if (*s->local.session_id && !fipsd_nostr_runtime_session_finished(io->relay, s->local.session_id))
        FIPSD_WARN("nostr", "traversal reservation release refused");
}
static bool handoff(fipsd_traversal_io *io, session *s, const fipsd_established_traversal *e);
static void effects(fipsd_traversal_io *io, session *s, unsigned actions)
{
    if (actions & (FIPSD_TR_SEND_OFFER | FIPSD_TR_SEND_ANSWER)) {
        if (!fipsd_nostr_runtime_send_signal(io->relay, s->key, &s->local)) {
            actions |= fipsd_tr_step(&s->machine, (fipsd_tr_input){.event = FIPSD_TR_ANSWERED}, mono());
        }
    }
    if (actions & FIPSD_TR_SEND_PUNCH) {
        uint8_t bytes[FIPSD_PUNCH_SIZE]; fipsd_punch_build(false, s->machine.sequence - 1, s->local.session_id, bytes);
        for (size_t i = 0; i < s->target_count; ++i) {
            if (i == s->routed_index && !fipsd_traversal_routed_send_due(&io->routed_send_at, mono())) continue;
            (void)s->path->transport->ops->send(s->path->transport, &s->targets[i], bytes, sizeof bytes);
        }
    }
    if (actions & FIPSD_TR_HANDOFF) {
        /* A punch proves reachability, not identity. IK authenticates before
         * udp.authenticated promotes this SAME local tuple to a connected peer. */
        fipsd_established_traversal established = {.peer = s->peer, .transport = s->path->transport->id,
            .local_addr = s->path->bound, .remote_addr = s->selected};
        memcpy(established.session_id, s->local.session_id, sizeof established.session_id);
        bool ok = handoff(io, s, &established);
        if (!fipsd_nostr_runtime_peer_result(io->relay, s->key, ok, false)) FIPSD_WARN("nostr", "traversal result refused");
        s->completed = ok; finish(io, s);
        if (!ok) actions |= fipsd_tr_step(&s->machine, (fipsd_tr_input){.event = FIPSD_TR_CANCEL}, mono());
    }
    if (actions & FIPSD_TR_FAILED) {
        if (!fipsd_nostr_runtime_peer_result(io->relay, s->key, false, false)) FIPSD_WARN("nostr", "traversal failure refused");
    }
    if (actions & FIPSD_TR_FINISHED) finish(io, s);
}
static udp_path *usable_path(fipsd_traversal_io *io)
{
    for (size_t i = 0; i < io->path_count; ++i) {
        udp_path *p = &io->paths[i];
        if (p->observed && p->transport->auto_connect && (p->addresses.has_reflexive || p->addresses.local_count)) return p;
    }
    return NULL;
}
static void payload(fipsd_traversal_io *io, session *s)
{
    s->local = s->path->addresses;
    memcpy(s->local.sender_npub, io->npub, sizeof io->npub);
    (void)fips_peer_identity_npub(&s->peer, s->local.recipient_npub, sizeof s->local.recipient_npub);
    s->local.issued_at = wall(); s->local.expires_at = fn_add(s->local.issued_at, io->timing.answer_ms);
    nonce(s->local.nonce);
}
static bool node_running(const fipsd_traversal_io *io)
{
    GoSwap *slot = fipsd_node_context_status(io->driver->node);
    if (!slot) return false;
    GoRefPtr ref = fipsd_node_status_load(slot);
    const fipsd_node_status *status = ref.ptr;
    bool running = status && (status->state == FIPSD_NODE_READY || status->state == FIPSD_NODE_DEGRADED);
    go_refptr_release(&ref);
    return running;
}
/* The dispatcher admitted this attempt, but the traversal actor can wake
 * after drain began. Drop open-advert work before starting or advancing it. */
static bool stop_open_attempt(fipsd_traversal_io *io, session *s)
{
    if (!s->open_advert || node_running(io)) return false;
    finish(io, s);
    *s = (session){0};
    return true;
}
static void begin(fipsd_traversal_io *io, session *s)
{
    if (stop_open_attempt(io, s)) return;
    s->path = usable_path(io);
    if (!s->path) {
        for (size_t i = 0; i < io->path_count; ++i) if (!io->paths[i].observed) return;
        /* No observation can still complete: release the pending admission. */
        (void)fipsd_nostr_runtime_peer_result(io->relay, s->key, false, false);
        finish(io, s); *s = (session){0}; return;
    }
    payload(io, s); memcpy(s->local.session_id, s->local.nonce, sizeof s->local.session_id);
    uint8_t p[FIPSD_PUNCH_SIZE]; fipsd_punch_build(false, 0, s->local.session_id, p); memcpy(s->hash, p + 8, 16);
    s->resend_pending = s->resent = false;
    effects(io, s, fipsd_tr_step(&s->machine, (fipsd_tr_input){.event = FIPSD_TR_OFFER, .initiator = true}, mono()));
}
static session *find_peer(fipsd_traversal_io *io, const char *key)
{
    for (size_t i = 0; i < io->capacity; ++i) if (io->sessions[i].used && !strcmp(io->sessions[i].key, key)) return &io->sessions[i];
    return NULL;
}
static session *reserve(fipsd_traversal_io *io, const char *key, const fips_peer_identity *peer, bool initiator)
{
    /* Retained incoming cooldowns cannot consume outbound admission slots. */
    size_t first = initiator ? io->incoming_capacity : 0;
    size_t end = initiator ? io->capacity : io->incoming_capacity;
    for (size_t i = first; i < end; ++i) if (!io->sessions[i].used) {
        session *s = &io->sessions[i]; *s = (session){.used = true, .peer = *peer};
        memcpy(s->key, key, 65); fipsd_tr_init(&s->machine, &io->timing); return s;
    }
    return NULL;
}
/* A session that handed its tuple to the node (ESTABLISHED) lingers only to
 * answer the peer's late probes; upstream ends a session once it hands over
 * (Rendezvous::punched). A new local attempt for an idle peer, or its fresh
 * offer (including a restart with the same key, nostrc-89qiv), cancels the
 * lingering session, releases its reservation and frees the slot. */
static bool superseded(fipsd_traversal_io *io, session *s)
{
    if (!s || s->machine.state != FIPSD_TR_ESTABLISHED) return false;
    FIPSD_DEBUG("nostr", "traversal with %.16s: a new attempt supersedes the handed-off session", s->key);
    effects(io, s, fipsd_tr_step(&s->machine, (fipsd_tr_input){.event = FIPSD_TR_CANCEL}, mono()));
    *s = (session){0};
    return true;
}
/* A held advert's CONNECT is not delivered when queued (nostrc-ka1el): the
 * actor answers its event, accepted once a traversal for the peer is under
 * way, so a declined advert stays cached and undelivered. */
static void answer(fipsd_traversal_io *io, const command *c, bool accepted, const char *why)
{
    if (*c->event_id && !fipsd_nostr_runtime_overlay_result(io->relay, c->key, c->event_id, accepted, why))
        FIPSD_DEBUG("nostr", "traversal with %.16s: answer not delivered (rendezvous mailbox full)", c->key);
}
/* The dispatcher's idle watch, on its fiber: the IK leg that made the node
 * busy ended with the peer unlinked. Only enqueues; the rendezvous actor
 * offers the declined advert again if it is still the cached one. */
static bool peer_idle(void *user, const fips_peer_identity *peer, const char *event_id, bool handed_off)
{
    fipsd_traversal_io *io = user;
    if (go_channel_is_closed(io->commands)) return true;
    char key[65]; sodium_bin2hex(key, sizeof key, peer->pubkey.bytes, sizeof peer->pubkey.bytes);
    return fipsd_nostr_runtime_reconsider(io->relay, key, event_id, handed_off);
}
static void idle_resolved(void *message, bool idle)
{
    ((command *)message)->ok = idle;
}
static bool ask_idle(fipsd_traversal_io *io, const char *key, const char *event_id, uint64_t order,
                     bool open_advert, const fips_peer_identity *peer, const fipsd_established_traversal *dial)
{
    unsigned limit = dial ? IDLE_DEPTH : IDLE_DEPTH - HANDOFF_RESERVE;
    if (io->idle_count >= limit) return false;
    command *c = calloc(1, sizeof *c);
    if (!c) return false;
    c->kind = dial ? HANDOFF_IDLE : CONNECT_IDLE; c->open_advert = open_advert;
    c->idle.peer = *peer; c->idle.order = order;
    strcpy(c->key, key); strcpy(c->event_id, event_id);
    fipsd_node_idle_watch watch = {.user = io, .idle = peer_idle, .handed_off = dial != NULL, .order = order};
    memcpy(watch.event_id, c->event_id, sizeof watch.event_id);
    const fipsd_node_idle_watch *arm = *event_id ? &watch : NULL;
    fipsd_node_idle_reply reply = {.channel = io->commands, .message = c, .resolve = idle_resolved};
    bool queued = dial ? fipsd_nostr_node_driver_established(io->driver, dial, arm, reply) :
                         fipsd_node_handlers_traversal_idle(io->driver->handlers, peer, arm, reply);
    if (!queued) {
        free(c);
        return false;
    }
    c->idle.next = io->idle_pending; io->idle_pending = c; ++io->idle_count;
    return true;
}
/* The handoff counted the traversal a success, and its advert delivered,
 * before IK authenticated. With the dial, ask to hear if that leg ends
 * unlinked, so the advert can be offered again
 * (nostrc-ka1el). No leg and no link means the node refused the dial; that
 * is not retried from here. Open-discovery and answered sessions carry no
 * event: the peering schedule or the peer drives them. */
static bool handoff(fipsd_traversal_io *io, session *s, const fipsd_established_traversal *e)
{
    if (!ask_idle(io, s->key, s->event_id, s->advert_order, false, &s->peer, e)) return false;
    /* An earlier read might have sampled before this IK dial was queued.
     * Even if this traversal's slot expires, that result cannot authorize a
     * new local attempt. Re-read in dispatcher order if it comes back idle. */
    for (command *c = io->idle_pending; c; c = c->idle.next)
        if (c->kind == CONNECT_IDLE && !strcmp(c->key, s->key)) c->idle.stale = true;
    return true;
}
static void process(fipsd_traversal_io *io, command *c)
{
    if (c->kind == CONNECT_IDLE || c->kind == HANDOFF_IDLE) {
        command **link = &io->idle_pending;
        while (*link != c) link = &(*link)->idle.next;
        *link = c->idle.next; --io->idle_count;
        if (c->kind == HANDOFF_IDLE) {
            if (c->ok && *c->event_id) FIPSD_DEBUG("nostr", "traversal with %.16s: node took no IK leg for the handed-off tuple", c->key);
            return;
        }
        if (go_channel_is_closed(io->stop) || go_context_is_canceled(fipsd_runtime_context(io->host)) ||
            (c->open_advert && !node_running(io))) return;
        session *old = find_peer(io, c->key);
        if (old && old->machine.state != FIPSD_TR_ESTABLISHED) { answer(io, c, true, "traversal under way"); return; }
        if (c->idle.stale) {
            if (!ask_idle(io, c->key, c->event_id, c->idle.order, c->open_advert, &c->idle.peer, NULL))
                answer(io, c, false, "node idle query refused");
            return;
        }
        if (!c->ok) {
            FIPSD_DEBUG("nostr", "traversal with %.16s: node not idle, local CONNECT skipped", c->key);
            answer(io, c, false, "node busy with this peer");
            return;
        }
        if (old) (void)superseded(io, old);
        session *s = reserve(io, c->key, &c->idle.peer, true);
        if (s) {
            s->open_advert = c->open_advert;
            s->advert_order = c->idle.order;
            memcpy(s->event_id, c->event_id, sizeof s->event_id);
            /* The peering schedule, not the traversal actor, admits retries. */
            if (s->open_advert) s->machine.config.retries = 0;
            answer(io, c, true, "traversal started");
            begin(io, s);
        } else {
            (void)fipsd_nostr_runtime_peer_result(io->relay, c->key, false, false);
            answer(io, c, false, "traversal slots full");
        }
        return;
    }
    if (c->kind == CONNECT) {
        if (c->open_advert && !node_running(io)) return;
        session *old = find_peer(io, c->key);
        if (old && old->machine.state != FIPSD_TR_ESTABLISHED) { answer(io, c, true, "traversal under way"); return; }
        fips_xonly_pubkey pk; fips_peer_identity peer;
        if (sodium_hex2bin(pk.bytes, 32, c->key, 64, NULL, NULL, NULL) ||
            fips_peer_identity_from_pubkey(fipsd_node_secp(io->driver->node), &pk, &peer) != FIPS_IDENTITY_OK ||
            !memcmp(peer.node_addr.bytes, io->ours.bytes, 16)) { answer(io, c, false, "not a peer key"); return; }
        /* A HANDOFF enqueues IK before the actor can see another CONNECT.
         * Ask the dispatcher in that same command order: the earlier dial
         * may not be in a snapshot yet, or may outlive the traversal slot.
         * A fresh inbound offer is independent and does not take this gate.
         * A held advert declined for a pending leg asks to hear when that
         * leg ends unlinked, armed by the same dispatcher read. */
        if (!ask_idle(io, c->key, c->event_id, ++io->connect_order, c->open_advert, &peer, NULL))
            answer(io, c, false, "node idle query refused");
        return;
    }
    if (c->kind == PUBLISH_RESULT) {
        for (size_t i = 0; i < io->capacity; ++i) {
            session *s = &io->sessions[i];
            if (!s->used || strcmp(s->local.session_id, c->key)) continue;
            if (c->repair) { s->resend_pending = false; s->resent = c->ok; }
            /* An accepted answer can overtake a queued repair in the relay
             * actor. A missing consumed reservation must not cancel punching. */
            if (!c->ok) effects(io, s, fipsd_tr_step(&s->machine,
                (fipsd_tr_input){.event = FIPSD_TR_ANSWERED, .repair = c->repair}, mono()));
        }
        return;
    }
    const fipsd_nostr_traversal *p = &c->signal; fips_peer_identity peer;
    if (fips_peer_identity_from_npub(fipsd_node_secp(io->driver->node), p->sender_npub, strlen(p->sender_npub), &peer) != FIPS_IDENTITY_OK ||
        !memcmp(peer.node_addr.bytes, io->ours.bytes, 16)) return;
    char key[65]; sodium_bin2hex(key, sizeof key, peer.pubkey.bytes, 32);
    session *s = find_peer(io, key);
    if (s && stop_open_attempt(io, s)) {
        if (!p->answer) (void)fipsd_nostr_runtime_session_finished(io->relay, p->session_id);
        return;
    }
    if (p->answer) {
        if (!s || s->machine.state != FIPSD_TR_ANSWER || strcmp(s->local.session_id, p->session_id)) return;
        plan(s, p);
        effects(io, s, fipsd_tr_step(&s->machine, (fipsd_tr_input){.event = FIPSD_TR_ANSWERED,
            .accepted = p->accepted && s->target_count != 0}, mono()));
        return;
    }
    if (s) {
        bool active = s->machine.initiator && (s->machine.state == FIPSD_TR_ANSWER ||
            s->machine.state == FIPSD_TR_PUNCHING || s->machine.state == FIPSD_TR_SETTLING);
        if (fipsd_tr_suppress(io->ours.bytes, peer.node_addr.bytes, active)) {
            if (s->machine.state == FIPSD_TR_ANSWER && !s->resent && !s->resend_pending)
                s->resend_pending = fipsd_nostr_runtime_resend_signal(io->relay, s->key, &s->local);
            (void)fipsd_nostr_runtime_session_finished(io->relay, p->session_id); return;
        }
        if (!active && !superseded(io, s)) { (void)fipsd_nostr_runtime_session_finished(io->relay, p->session_id); return; }
        if (active) {
            effects(io, s, fipsd_tr_step(&s->machine, (fipsd_tr_input){.event = FIPSD_TR_CANCEL}, mono()));
            *s = (session){0};
        }
    }
    s = reserve(io, key, &peer, false);
    if (!s || !(s->path = usable_path(io))) {
        if (s) *s = (session){0};
        (void)fipsd_nostr_runtime_session_finished(io->relay, p->session_id); return;
    }
    payload(io, s); s->local.answer = true;
    memcpy(s->local.session_id, p->session_id, sizeof s->local.session_id);
    memcpy(s->local.in_reply_to, p->nonce, sizeof s->local.in_reply_to);
    plan(s, p); s->local.accepted = s->target_count != 0;
    if (!s->local.accepted) {
        s->local.has_reason = true; strcpy(s->local.reason, "no usable UDP candidates");
    }
    s->local.has_offer_received_at = true; s->local.offer_received_at = wall();
    s->local.has_punch = s->local.accepted;
    s->local.punch = (fipsd_nostr_punch){fn_add(wall(), io->timing.start_delay_ms), io->timing.interval_ms, io->timing.duration_ms};
    uint8_t bytes[FIPSD_PUNCH_SIZE]; fipsd_punch_build(false, 0, s->local.session_id, bytes); memcpy(s->hash, bytes + 8, 16);
    effects(io, s, fipsd_tr_step(&s->machine, (fipsd_tr_input){.event = FIPSD_TR_OFFER}, mono()));
    if (!s->local.accepted) effects(io, s, fipsd_tr_step(&s->machine, (fipsd_tr_input){.event = FIPSD_TR_ANSWERED}, mono()));
}
static void observed(udp_path *p)
{
    fipsd_traversal_io *io = p->owner; p->observed = true;
    nsync_mu_lock(&io->snapshot_mu); p->snapshot = p->addresses; p->snapshot_ready = true; nsync_mu_unlock(&io->snapshot_mu);
    if (!fipsd_nostr_runtime_refresh_advert(io->relay)) FIPSD_WARN("nostr", "observed-address advert update refused");
    for (size_t i = 0; i < io->capacity; ++i) {
        session *s = &io->sessions[i];
        if (s->used && !s->path && s->machine.state == FIPSD_TR_IDLE) begin(io, s);
    }
}
static void next_server(udp_path *p)
{
    fipsd_traversal_io *io = p->owner;
    while (p->server < io->server_count) {
        fips_transport_addr name, numeric;
        if (fipsd_stun_server(io->servers[p->server], &name) && fipsd_udp_resolve_address(p->transport, &name, &numeric)) {
            uint8_t id[12]; randombytes_buf(id, sizeof id);
            fipsd_stun_begin(&p->stun, &numeric, id, mono(), FIPSD_STUN_ADVERT_MS); return;
        }
        ++p->server;
    }
    observed(p);
}
static void bound(udp_path *p)
{
    fips_transport_addr current; if (!fipsd_udp_address(p->transport, &current)) return;
    fipsd_traversal_io *io = p->owner;
    for (size_t i = 0; i < io->capacity; ++i) if (io->sessions[i].used && io->sessions[i].path == p) {
        effects(io, &io->sessions[i], fipsd_tr_step(&io->sessions[i].machine, (fipsd_tr_input){.event = FIPSD_TR_CANCEL}, mono()));
        io->sessions[i] = (session){0};
    }
    nsync_mu_lock(&io->snapshot_mu); p->snapshot_ready = false; nsync_mu_unlock(&io->snapshot_mu);
    p->bound = current; p->observed = false; p->server = 0; p->stun = (fipsd_stun){0};
    go_blocking_submit(local_addresses, p); next_server(p);
}
static void packet(fipsd_traversal_io *io, datagram *d)
{
    udp_path *p = d->path;
    if (p->stun.active && mono() < p->stun.deadline && fipsd_stun_receive(&p->stun, &d->from, d->bytes, d->len)) {
        p->addresses.has_reflexive = address(&p->stun.mapped, &p->addresses.reflexive);
        p->addresses.has_stun = true; strcpy(p->addresses.stun, io->servers[p->server]); observed(p); return;
    }
    fipsd_punch_packet punch; if (!fipsd_punch_parse(d->bytes, d->len, &punch)) return;
    for (size_t i = 0; i < io->capacity; ++i) {
        session *s = &io->sessions[i];
        if (!s->used || s->path != p || memcmp(s->hash, punch.hash, 16)) continue;
        if (stop_open_attempt(io, s)) return;
        unsigned rank = fipsd_traversal_source_rank(s->targets, s->target_count, s->routed_index, &d->from);
        if (s->machine.state == FIPSD_TR_ESTABLISHED) rank = fips_transport_addr_equal(&s->selected, &d->from) ? 2 : 0;
        if (!rank) return;
        unsigned actions = fipsd_tr_step(&s->machine, (fipsd_tr_input){.event = FIPSD_TR_PUNCH, .rank = rank, .probe = !punch.ack}, mono());
        if (s->machine.state != FIPSD_TR_ESTABLISHED || (actions & FIPSD_TR_HANDOFF)) s->selected = d->from;
        bool routed = s->routed_index < s->target_count &&
            fips_transport_addr_equal(&s->targets[s->routed_index], &d->from);
        if ((actions & FIPSD_TR_SEND_ACK) &&
            (!routed || fipsd_traversal_routed_send_due(&io->routed_send_at, mono()))) {
            uint8_t bytes[FIPSD_PUNCH_SIZE]; fipsd_punch_build(true, punch.sequence, s->local.session_id, bytes);
            (void)p->transport->ops->send(p->transport, &d->from, bytes, sizeof bytes);
        }
        effects(io, s, actions); return;
    }
}
static void run(void *arg)
{
    fipsd_traversal_io *io = arg;
    while (!go_channel_is_closed(io->stop) && !go_context_is_canceled(fipsd_runtime_context(io->host))) {
        uint64_t deadline = UINT64_MAX, now = mono();
        for (size_t i = 0; i < io->path_count; ++i) {
            udp_path *p = &io->paths[i];
            if (p->stun.active) {
                fipsd_stun_action a = fipsd_stun_tick(&p->stun, now);
                if (a == FIPSD_STUN_SEND) (void)fipsd_stun_send(&p->stun, p->transport);
                if (a == FIPSD_STUN_FAILED) { ++p->server; next_server(p); }
                uint64_t next = fipsd_stun_deadline(&p->stun); if (next < deadline) deadline = next;
            }
        }
        for (size_t i = 0; i < io->capacity; ++i) {
            session *s = &io->sessions[i]; if (!s->used || stop_open_attempt(io, s)) continue;
            unsigned actions = fipsd_tr_step(&s->machine, (fipsd_tr_input){.event = FIPSD_TR_TIMEOUT}, mono());
            effects(io, s, actions);
            if (actions & FIPSD_TR_RETRY) begin(io, s);
            else if ((s->machine.state == FIPSD_TR_IDLE && s->path) || s->machine.state == FIPSD_TR_CANCELLED) { *s = (session){0}; continue; }
            uint64_t next = fipsd_tr_deadline(&s->machine); if (next < deadline) deadline = next;
        }
        void *value = NULL;
        GoSelectCase cases[FIPSD_TRANSPORT_MAX + 4] = {
            {.op = GO_SELECT_RECEIVE, .chan = io->stop},
            {.op = GO_SELECT_RECEIVE, .chan = go_context_done(fipsd_runtime_context(io->host))},
            {.op = GO_SELECT_RECEIVE, .chan = io->commands, .recv_buf = &value},
            {.op = GO_SELECT_RECEIVE, .chan = io->packets, .recv_buf = &value}
        };
        for (size_t i = 0; i < io->path_count; ++i) cases[i + 4] = (GoSelectCase){.op = GO_SELECT_RECEIVE, .chan = fipsd_udp_bound(io->paths[i].transport)};
        now = mono();
        GoSelectResult selected = deadline == UINT64_MAX ?
            (GoSelectResult){.selected_case = go_select(cases, io->path_count + 4)} :
            go_select_timeout(cases, io->path_count + 4, deadline > now ? deadline - now : 0);
        if (selected.selected_case == 0 || selected.selected_case == 1) break;
        if (selected.selected_case == 2 && value) {
            command *c = value;
            if (c->kind != CONNECT_IDLE && c->kind != HANDOFF_IDLE) atomic_fetch_sub(&io->commands_queued, 1);
            process(io, c); free(c);
        }
        else if (selected.selected_case == 3 && value) { packet(io, value); free(value); }
        else if (selected.selected_case >= 4) bound(&io->paths[selected.selected_case - 4]);
    }
    /* No pending entry is inspected after close: outstanding replies either
     * already belong to this mailbox's drain or are freed by the dispatcher. */
    go_channel_close(io->commands);
    go_channel_close(io->done);
}
static uint64_t setting(const fipsd_config *c, const char *name)
{ char path[160]; snprintf(path, sizeof path, "node.rendezvous.nostr.%s", name); return fipsd_config_uint(fipsd_config_get(c, path)); }
fipsd_traversal_io *fipsd_traversal_io_create(const fipsd_config *c, fipsd_nostr_node_driver *d, fipsd_nostr_runtime *r)
{
    fipsd_traversal_io *io = calloc(1, sizeof *io); if (!io) return NULL;
    io->driver = d; io->relay = r; nsync_mu_init(&io->snapshot_mu);
    atomic_init(&io->commands_queued, 0);
    io->commands = go_channel_create(COMMAND_DEPTH + IDLE_DEPTH); io->packets = go_channel_create(128);
    io->stop = go_channel_create(1); io->done = go_channel_create(1);
    uint64_t outgoing = setting(c, "open_discovery_max_pending"), incoming = setting(c, "max_concurrent_incoming_offers");
    if (outgoing > 4096 || incoming > 4096 || !(outgoing + incoming) || outgoing + incoming > 4096) goto fail;
    io->incoming_capacity = (size_t)incoming;
    io->capacity = (size_t)(outgoing + incoming);
    io->sessions = calloc(io->capacity, sizeof *io->sessions);
    if (!io->commands || !io->packets || !io->stop || !io->done || !io->sessions) goto fail;
    io->share_local = fipsd_config_bool(fipsd_config_get(c, "node.rendezvous.nostr.share_local_candidates"));
    fipsd_tr_config_default(&io->timing);
    io->timing.answer_ms = fn_mul1000(setting(c, "signal_ttl_secs"));
    io->timing.attempt_ms = fn_mul1000(setting(c, "attempt_timeout_secs"));
    io->timing.start_delay_ms = setting(c, "punch_start_delay_ms");
    io->timing.interval_ms = setting(c, "punch_interval_ms"); io->timing.duration_ms = setting(c, "punch_duration_ms");
    io->timing.cooldown_ms = fn_mul1000(setting(c, "extended_cooldown_secs"));
    io->timing.failure_threshold = (uint32_t)setting(c, "failure_streak_threshold");
    io->timing.retries = (uint32_t)fipsd_config_uint(fipsd_config_get(c, "node.retry.max_retries"));
    io->timing.retry_ms = fn_mul1000(fipsd_config_uint(fipsd_config_get(c, "node.retry.base_interval_secs")));
    io->timing.max_retry_ms = fn_mul1000(fipsd_config_uint(fipsd_config_get(c, "node.retry.max_backoff_secs")));
    if (!io->timing.answer_ms || !io->timing.attempt_ms || !io->timing.retry_ms) goto fail;
    const fipsd_config_value *servers = fipsd_config_get(c, "node.rendezvous.nostr.stun_servers");
    io->server_count = fipsd_config_count(servers); if (io->server_count > FIPSD_NOSTR_STUN_MAX) goto fail;
    for (size_t i = 0; i < io->server_count; ++i) {
        const char *s = fipsd_config_string(fipsd_config_at(servers, i));
        if (!s || strlen(s) > FIPSD_NOSTR_URL_MAX) goto fail;
        strcpy(io->servers[i], s);
    }
    for (size_t i = 0; i < d->transports->count; ++i) {
        fipsd_transport *t = d->transports->items[i]; if (strcmp(t->type, "udp")) continue;
        udp_path *p = &io->paths[io->path_count++]; p->owner = io; p->transport = t;
        if (!fipsd_udp_register_datagram_classifier(t, "nostr-traversal", classify, p)) goto fail;
    }
    return io;
fail:
    fipsd_traversal_io_destroy(io); return NULL;
}
int fipsd_traversal_io_start(fipsd_traversal_io *io, fipsd_runtime *rt, const fips_identity *id)
{
    io->host = rt; io->identity = id; io->ours = fips_identity_node_addr(id);
    if (fips_identity_npub(id, io->npub, sizeof io->npub) != FIPS_IDENTITY_OK || fipsd_runtime_spawn(rt, run, io)) return -1;
    io->started = true; return 0;
}
void fipsd_traversal_io_stop(fipsd_traversal_io *io)
{
    if (!io || !io->started) return;
    go_channel_close(io->stop); void *unused = NULL; (void)go_channel_receive(io->done, &unused); io->started = false;
}
void fipsd_traversal_io_destroy(fipsd_traversal_io *io)
{
    if (!io) return;
    fipsd_traversal_io_stop(io);
    for (size_t i = 0; i < io->path_count; ++i)
        (void)fipsd_udp_unregister_datagram_classifier(io->paths[i].transport, "nostr-traversal", &io->paths[i]);
    GoChannel *queues[] = {io->commands, io->packets, io->stop, io->done};
    for (size_t i = 0; i < 4; ++i) if (queues[i]) {
        void *p; while (go_channel_try_receive(queues[i], &p) == 0) free(p); go_channel_unref(queues[i]);
    }
    free(io->sessions); free(io);
}
static bool enqueue(fipsd_traversal_io *io, command *c)
{
    if (!c) return false;
    if (io && !go_channel_is_closed(io->stop)) {
        unsigned count = atomic_load(&io->commands_queued);
        while (count < COMMAND_DEPTH) {
            if (!atomic_compare_exchange_weak(&io->commands_queued, &count, count + 1)) continue;
            if (!go_channel_try_send(io->commands, c)) return true;
            atomic_fetch_sub(&io->commands_queued, 1);
            break;
        }
    }
    free(c);
    return false;
}
bool fipsd_traversal_io_connect(fipsd_traversal_io *io, const char *key, bool open_advert, const char *event_id)
{
    if (!key || strlen(key) != 64 || (event_id && strlen(event_id) != 64)) return false;
    command *c = calloc(1, sizeof *c);
    if (c) {
        c->kind = CONNECT; c->open_advert = open_advert; strcpy(c->key, key);
        if (event_id) memcpy(c->event_id, event_id, 65);
    }
    return enqueue(io, c);
}
bool fipsd_traversal_io_signal(fipsd_traversal_io *io, const fipsd_nostr_traversal *p)
{
    command *c = calloc(1, sizeof *c); if (c) { c->kind = SIGNAL; c->signal = *p; } return enqueue(io, c);
}
void fipsd_traversal_io_published(fipsd_traversal_io *io, const char *id, bool ok, bool repair)
{
    command *c = calloc(1, sizeof *c); if (c) { c->kind = PUBLISH_RESULT; strcpy(c->key, id); c->ok = ok; c->repair = repair; }
    if (!enqueue(io, c)) FIPSD_WARN("nostr", "traversal publish-result mailbox exhausted");
}
bool fipsd_traversal_io_udp_observed(fipsd_traversal_io *io, const fipsd_transport *t, char reflexive[65], bool *has_reflexive)
{
    bool ready = false;
    if (!io || !t || !reflexive || !has_reflexive) return false;
    *has_reflexive = false;
    nsync_mu_lock(&io->snapshot_mu);
    for (size_t i = 0; i < io->path_count; ++i) {
        udp_path *p = &io->paths[i];
        if (p->transport != t) continue;
        ready = p->snapshot_ready && t->ops->state(t) == FIPSD_TRANSPORT_BOUND;
        if (ready && p->snapshot.has_reflexive) {
            memcpy(reflexive, p->snapshot.reflexive.ip, sizeof p->snapshot.reflexive.ip); *has_reflexive = true;
        }
    }
    nsync_mu_unlock(&io->snapshot_mu); return ready;
}
