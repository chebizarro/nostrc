#include "nostr/driver.h"
#include "log.h"
#include "node/peering/peering.h"
#include "nostr/runtime.h"
#include "nostr/traversal_io.h"
#include "transport/tcp/tcp.h"
#include "transport/presence.h"
#include "transport/tor/tor.h"
#include "transport/udp/udp.h"
#include <select.h>
#include <ctype.h>
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netdb.h>
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
typedef struct {
    fipsd_transport *transport;
    fipsd_nostr_transport kind;
    bool advertise, is_public, has_external;
    char external[FIPSD_NOSTR_ADDR_MAX + 1];
    uint16_t advertised_port;
} advert_slot;
struct fipsd_nostr_adverts {
    advert_slot slots[FIPSD_TRANSPORT_MAX];
    size_t count, signal_count;
    GoChannel *signals[2 * FIPSD_TRANSPORT_MAX], *stop, *done; /* signals borrowed from transports */
    struct fipsd_nostr_runtime *runtime;
    fipsd_runtime *host;
    bool started;
};
/* Upstream's open-discovery sweep skips authors with an established link
 * (lifecycle `skip` over self.peers). The handlers' control snapshot is
 * republished before every link notice, so it is the node's current view. */
static bool linked(fipsd_nostr_node_driver *d, const fips_node_addr *addr)
{
    fipsd_control_provider p = fipsd_node_handlers_provider(d->handlers);
    GoRefPtr ref = p.acquire ? p.acquire(p.user) : (GoRefPtr){0};
    const fipsd_control_snapshot *snap = ref.ptr; bool active = false;
    for (size_t i = 0; snap && !active && i < snap->peer_meta_count; ++i)
        active = snap->peer_meta[i].is_active && !memcmp(snap->peer_meta[i].node_addr, addr->bytes, sizeof addr->bytes);
    if (snap) go_refptr_release(&ref);
    return active;
}
bool fipsd_nostr_node_driver_admits(const fipsd_nostr_endpoint *e, bool held)
{
    return held || e->transport == FIPSD_NOSTR_TOR || !strcasecmp(e->addr, "nat") || fipsd_peering_open_dial_admits(e->addr);
}
/* A DNS answer has a 250 ms budget per advert, not per endpoint. The
 * blocking executor's submit waits for libc with no cancellation/deadline
 * and can run synchronously. Use a bounded pair of independent OS jobs here:
 * the caller can abandon the wait, and late jobs own no node/runtime state. */
enum { DIAL_DNS_MS = 250, DIAL_DNS_JOBS = 2 };
static atomic_uint dial_dns_jobs;
typedef struct {
    GoChannel *done;
    atomic_uint refs;
    char host[FIPSD_NOSTR_ADDR_MAX + 1];
    int family, socktype;
    uint16_t port;
    bool ok;
    fips_transport_addr address;
    fipsd_nostr_resolver resolver;
} dial_lookup;
static void lookup_release(dial_lookup *q)
{
    if (atomic_fetch_sub(&q->refs, 1) == 1) { go_channel_unref(q->done); free(q); }
}
static void *dial_resolve(void *arg)
{
    dial_lookup *q = arg;
    struct addrinfo hints = {.ai_family = q->family, .ai_socktype = q->socktype};
    struct addrinfo *answers = NULL;
    if (q->resolver.lookup(q->host, NULL, &hints, &answers) == 0) {
        q->ok = fipsd_peering_open_dial_select(answers, q->family, q->port, &q->address);
        q->resolver.release(answers);
    }
    (void)go_channel_try_send(q->done, NULL);
    lookup_release(q);
    atomic_fetch_sub(&dial_dns_jobs, 1);
    return NULL;
}
bool fipsd_nostr_open_hostname(const char *text, int family, int socktype, uint64_t deadline,
    const fipsd_nostr_resolver *resolver, fips_transport_addr *out)
{
    if (!text || !out || (resolver && (!resolver->lookup || !resolver->release))) return false;
    const char *colon = strchr(text, ':');
    if (!colon || colon == text || (size_t)(colon - text) > FIPSD_NOSTR_ADDR_MAX) return false;
    /* The signed advert already passed hostname syntax screening. Do not
     * submit rejected IP literals (including bracketed v6) to DNS. */
    for (const char *p = text; p < colon; ++p)
        if (!isalnum((unsigned char)*p) && *p != '.' && *p != '-' && *p != '_') return false;
    char *end;
    unsigned long port = strtoul(colon + 1, &end, 10);
    if (!port || port > UINT16_MAX || *end || fipsd_transport_now_ms() >= deadline) return false;
    unsigned active = atomic_load(&dial_dns_jobs);
    do {
        if (active >= DIAL_DNS_JOBS) return false;
    } while (!atomic_compare_exchange_weak(&dial_dns_jobs, &active, active + 1));

    dial_lookup *q = calloc(1, sizeof(*q));
    if (!q) goto fail;
    q->done = go_channel_create(1);
    if (!q->done) { free(q); goto fail; }
    memcpy(q->host, text, (size_t)(colon - text));
    atomic_init(&q->refs, 2);
    q->family = family; q->socktype = socktype; q->port = (uint16_t)port;
    q->resolver = resolver ? *resolver : (fipsd_nostr_resolver){getaddrinfo, freeaddrinfo};
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (!rc) {
        rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_t worker;
        if (!rc) rc = pthread_create(&worker, &attr, dial_resolve, q);
        pthread_attr_destroy(&attr);
    }
    if (rc) { lookup_release(q); lookup_release(q); goto fail; }
    uint64_t now = fipsd_transport_now_ms();
    GoSelectCase wait = {.op = GO_SELECT_RECEIVE, .chan = q->done};
    bool ok = now < deadline && go_select_timeout(&wait, 1, deadline - now).selected_case == 0 && fipsd_transport_now_ms() <= deadline && q->ok;
    if (ok) *out = q->address;
    lookup_release(q);
    return ok;
fail:
    atomic_fetch_sub(&dial_dns_jobs, 1);
    return false;
}
/* The node's answer to an open-discovery advert, on its dispatcher fiber:
 * forwarded to the rendezvous actor's mailbox, never blocking. A lost answer
 * leaves the advert undelivered, so the next catch-up offers it again. */
static void overlay_outcome(void *user, const fips_peer_identity *author, const char *event_id, fipsd_node_overlay_outcome o)
{
    fipsd_nostr_node_driver *d = user;
    char hex[65];
    sodium_bin2hex(hex, sizeof hex, author->pubkey.bytes, sizeof author->pubkey.bytes);
    if (!d->adverts || !fipsd_nostr_runtime_overlay_result(d->adverts->runtime, hex, event_id,
            fipsd_node_overlay_accepted(o), fipsd_node_overlay_outcome_name(o)))
        FIPSD_DEBUG("nostr", "advert from %.16s: overlay answer not delivered (rendezvous mailbox full)", hex);
}
static bool overlay_reoffer(void *user, size_t room)
{
    fipsd_nostr_node_driver *d = user;
    return d->adverts && fipsd_nostr_runtime_reoffer(d->adverts->runtime, room);
}
static bool traverse_open_advert(void *user, const fips_peer_identity *author)
{
    fipsd_nostr_node_driver *d = user;
    char hex[65];
    sodium_bin2hex(hex, sizeof hex, author->pubkey.bytes, sizeof author->pubkey.bytes);
    return fipsd_traversal_io_connect(d->traversal, hex, true, NULL);
}
static bool dial(void *user, const char *hex, const fipsd_nostr_advert *advert, bool sweep)
{
    fipsd_nostr_node_driver *d = user;
    fips_xonly_pubkey key; fips_peer_identity peer;
    if (sodium_hex2bin(key.bytes, 32, hex, 64, NULL, NULL, NULL) ||
        fips_peer_identity_from_pubkey(fipsd_node_secp(d->node), &key, &peer) != FIPS_IDENTITY_OK) return false;
    /* No STUN/offer/punch or direct dial toward a peer already linked; the
     * refreshed endpoints stay in the advert cache for a later reconnect. */
    if (linked(d, &peer.node_addr)) {
        FIPSD_DEBUG("nostr", "advert from %.16s: active link, traversal skipped", hex); return false;
    }
    if (fipsd_node_handlers_learn_identity(d->handlers, &peer)) return false;
    bool held = d->adverts && fipsd_nostr_runtime_author_held(d->adverts->runtime, hex);
    bool queued = false;
    /* A held author is dialled as given. An open-discovery author goes to the
     * peering overlay (two-phase): the dispatcher enqueues it within the
     * overlay budget and its retry slot dials it (nostrc-qtpj9.8). It stays
     * undelivered here until the node answers that it took it. A held NAT
     * endpoint is two-phase too (nostrc-ka1el): the traversal actor answers
     * the advert's event once it accepts or declines the CONNECT. */
    fipsd_node_overlay_endpoint open[FIPSD_NODE_OVERLAY_ENDPOINTS];
    size_t opens = 0;
    uint64_t dns_deadline = fipsd_transport_now_ms() + DIAL_DNS_MS;
    for (size_t i = 0; i < advert->endpoint_count; ++i) {
        const fipsd_nostr_endpoint *e = &advert->endpoints[i];
        if (!strcasecmp(e->addr, "nat")) {
            if (e->transport != FIPSD_NOSTR_UDP) continue;
            if (held) {
                if (!fipsd_traversal_io_connect(d->traversal, hex, false, advert->event_id[0] ? advert->event_id : NULL))
                    FIPSD_DEBUG("nostr", "advert from %.16s: traversal mailbox full, offered again at the next catch-up", hex);
            } else if (opens < FIPSD_NODE_OVERLAY_ENDPOINTS)
                open[opens++] = (fipsd_node_overlay_endpoint){.traverse = traverse_open_advert, .traverse_user = d};
            continue;
        }
        bool dial_as_given = fipsd_nostr_node_driver_admits(e, held);
        const char *type = e->transport == FIPSD_NOSTR_UDP ? "udp" : e->transport == FIPSD_NOSTR_TCP ? "tcp" : "tor";
        for (size_t j = 0; j < d->transports->count; ++j) {
            fipsd_transport *t = d->transports->items[j]; fips_transport_addr addr;
            if (strcmp(t->type, type) || !t->auto_connect) continue;
            if (!held && opens == FIPSD_NODE_OVERLAY_ENDPOINTS) break;
            if (dial_as_given) {
                if (fips_transport_addr_from_string(e->addr, strlen(e->addr), &addr) != FIPS_OK) continue;
            } else {
                int family = AF_UNSPEC;
                if (e->transport == FIPSD_NOSTR_UDP) {
                    fips_transport_addr bound;
                    if (!fipsd_udp_address(t, &bound) || !bound.len) continue;
                    family = bound.bytes[0] == '[' ? AF_INET6 : AF_INET;
                }
                if (!fipsd_nostr_open_hostname(e->addr, family, e->transport == FIPSD_NOSTR_UDP ? SOCK_DGRAM : SOCK_STREAM,
                        dns_deadline, NULL, &addr)) continue;
            }
            if (held) queued |= fipsd_node_handlers_connect(d->handlers, &peer, t->id, &addr) == 0;
            else if (opens < FIPSD_NODE_OVERLAY_ENDPOINTS) open[opens++] = (fipsd_node_overlay_endpoint){.transport = t->id, .addr = addr};
        }
    }
    if (opens) {
        fipsd_node_overlay_feedback feedback = {.user = d, .outcome = overlay_outcome, .reoffer = overlay_reoffer};
        memcpy(feedback.event_id, advert->event_id, sizeof feedback.event_id);
        if (fipsd_node_handlers_overlay_advert(d->handlers, &peer, advert->created_at, sweep, open, opens, &feedback))
            FIPSD_DEBUG("nostr", "advert from %.16s: node mailbox full, offered again at the next catch-up", hex);
    }
    return queued;
}
/* One operational transport's inputs -> its endpoint. UDP is operational once
 * its bound socket finished the STUN advert round; TCP and Tor when bound. */
static bool slot_endpoint(fipsd_nostr_node_driver *d, const advert_slot *s, fipsd_nostr_endpoint *e)
{
    fipsd_transport *t = s->transport;
    fipsd_nostr_advert_source src = {.transport = s->kind, .advertise = true, .is_public = s->is_public,
        .external = s->has_external ? s->external : NULL, .advertised_port = s->advertised_port};
    char reflexive[65], bound[FIPSD_NOSTR_ADDR_MAX + 1]; bool has_reflexive = false;
    if (s->kind == FIPSD_NOSTR_UDP) {
        if (!fipsd_traversal_io_udp_observed(d->traversal, t, reflexive, &has_reflexive)) return false;
        if (has_reflexive) src.reflexive = reflexive;
    } else if (t->ops->state(t) != FIPSD_TRANSPORT_BOUND) return false;
    fips_transport_addr a; const char *text; size_t len;
    if (s->kind != FIPSD_NOSTR_TOR && t->ops->local_addr && t->ops->local_addr(t, &a) &&
        fips_transport_addr_as_str(&a, &text, &len) == FIPS_OK && len < sizeof bound) {
        memcpy(bound, text, len); bound[len] = 0; src.local = bound;
    }
    if (s->kind == FIPSD_NOSTR_TOR) src.onion = fipsd_tor_advertised_onion(t);
    const char *why = NULL;
    if (fipsd_nostr_advert_source_endpoint(&src, e, &why)) return true;
    if (why) FIPSD_WARN("nostr", "advert: %s: %s", t->name, why);
    return false;
}
static bool local(void *user, fipsd_nostr_advert *out)
{
    fipsd_nostr_node_driver *d = user; struct fipsd_nostr_adverts *a = d->adverts;
    for (size_t i = 0; a && i < a->count; ++i) {
        fipsd_nostr_endpoint e;
        if (!a->slots[i].advertise || !slot_endpoint(d, &a->slots[i], &e)) continue;
        if (out->endpoint_count == FIPSD_NOSTR_ENDPOINTS_MAX) {
            FIPSD_WARN("nostr", "advert: more than %u endpoints; %s and later transports omitted",
                (unsigned)FIPSD_NOSTR_ENDPOINTS_MAX, a->slots[i].transport->name);
            break;
        }
        out->endpoints[out->endpoint_count++] = e;
    }
    return out->endpoint_count != 0;
}
/* transports.<type> for a single instance, transports.<type>.<name> for a named one. */
static const fipsd_config_value *instance(const fipsd_config *c, const fipsd_transport *t)
{
    char path[64]; snprintf(path, sizeof path, "transports.%s", t->type);
    const fipsd_config_value *all = fipsd_config_get(c, path), *named = fipsd_config_member(all, t->name);
    return named ? named : all;
}
static bool adverts_prepare(fipsd_nostr_node_driver *d, const fipsd_config *c, struct fipsd_nostr_runtime *r)
{
    struct fipsd_nostr_adverts *a = d->adverts = calloc(1, sizeof *a);
    if (!a || !(a->stop = go_channel_create(1)) || !(a->done = go_channel_create(1))) return false;
    a->runtime = r;
    for (size_t i = 0; i < d->transports->count && a->count < FIPSD_TRANSPORT_MAX; ++i) {
        fipsd_transport *t = d->transports->items[i]; fipsd_nostr_transport kind;
        if (!strcmp(t->type, "udp")) kind = FIPSD_NOSTR_UDP;
        else if (fipsd_tcp_is(t)) kind = FIPSD_NOSTR_TCP;
        else if (fipsd_tor_is(t)) kind = FIPSD_NOSTR_TOR;
        else continue;
        const fipsd_config_value *v = instance(c, t);
        advert_slot *s = &a->slots[a->count++];
        *s = (advert_slot){.transport = t, .kind = kind,
            .advertise = fipsd_config_bool(fipsd_config_member(v, "advertise_on_nostr")),
            .is_public = kind == FIPSD_NOSTR_UDP && fipsd_config_bool(fipsd_config_member(v, "public"))};
        if (!s->advertise) continue;
        if (kind == FIPSD_NOSTR_TOR) {
            s->advertised_port = fipsd_tor_advertised_port(t);
            a->signals[a->signal_count++] = fipsd_tor_advert_updates(t);
            a->signals[a->signal_count++] = fipsd_tor_bound(t);
            continue;
        }
        const char *raw = fipsd_config_string(fipsd_config_member(v, "external_addr"));
        s->has_external = fipsd_nostr_advert_external(raw, fipsd_config_string(fipsd_config_member(v, "bind_addr")), s->external);
        if (raw && !s->has_external)
            FIPSD_WARN("nostr", "%s: external_addr '%s' is neither a socket address nor an IP with a parseable bind_addr port; not advertised",
                t->name, raw);
        if (kind == FIPSD_NOSTR_TCP) a->signals[a->signal_count++] = fipsd_tcp_bound(t);
    }
    return true;
}
/* Event-driven advert inputs: a listener (re)bind or a Tor onion turning
 * advertisable asks the actor to rebuild. UDP observation asks from
 * traversal_io. No timer: the actor's refresh ticker only renews the TTL. */
static void watch(void *arg)
{
    struct fipsd_nostr_adverts *a = arg;
    for (;;) {
        GoSelectCase cases[2 + 2 * FIPSD_TRANSPORT_MAX]; void *v = NULL;
        cases[0] = (GoSelectCase){.op = GO_SELECT_RECEIVE, .chan = a->stop, .recv_buf = &v};
        cases[1] = (GoSelectCase){.op = GO_SELECT_RECEIVE, .chan = go_context_done(fipsd_runtime_context(a->host)), .recv_buf = &v};
        for (size_t i = 0; i < a->signal_count; ++i)
            cases[i + 2] = (GoSelectCase){.op = GO_SELECT_RECEIVE, .chan = a->signals[i], .recv_buf = &v};
        if (go_select(cases, a->signal_count + 2) < 2) break;
        if (!fipsd_nostr_runtime_refresh_advert(a->runtime)) FIPSD_WARN("nostr", "advert input change refused (rendezvous mailbox full)");
    }
    go_channel_close(a->done);
}
static bool prepare(void *user, const fipsd_config *c, struct fipsd_nostr_runtime *r)
{
    fipsd_nostr_node_driver *d = user;
    d->traversal = fipsd_traversal_io_create(c, d, r);
    return d->traversal != NULL && adverts_prepare(d, c, r);
}
static void adverts_stop(struct fipsd_nostr_adverts *a)
{
    if (!a || !a->started) return;
    go_channel_close(a->stop); void *unused = NULL; (void)go_channel_receive(a->done, &unused); a->started = false;
}
static int start(void *user, fipsd_runtime *rt, const fips_identity *id)
{
    fipsd_nostr_node_driver *d = user; struct fipsd_nostr_adverts *a = d->adverts;
    if (fipsd_traversal_io_start(d->traversal, rt, id)) return -1;
    a->host = rt;
    if (a->signal_count && fipsd_runtime_spawn(rt, watch, a)) { fipsd_traversal_io_stop(d->traversal); return -1; }
    a->started = a->signal_count != 0; return 0;
}
static void stop(void *user)
{
    fipsd_nostr_node_driver *d = user;
    adverts_stop(d->adverts); fipsd_traversal_io_stop(d->traversal);
}
static void destroy(void *user)
{
    fipsd_nostr_node_driver *d = user; fipsd_traversal_io_destroy(d->traversal); d->traversal = NULL;
    struct fipsd_nostr_adverts *a = d->adverts; d->adverts = NULL;
    if (!a) return;
    adverts_stop(a);
    if (a->stop) go_channel_unref(a->stop);
    if (a->done) go_channel_unref(a->done);
    free(a);
}
static bool traversal_signal(void *user, const fipsd_nostr_traversal *p)
{ return fipsd_traversal_io_signal(((fipsd_nostr_node_driver *)user)->traversal, p); }
static void published_signal(void *user, const char *id, bool ok, bool repair)
{ fipsd_traversal_io_published(((fipsd_nostr_node_driver *)user)->traversal, id, ok, repair); }
fipsd_rendezvous_driver fipsd_nostr_node_driver_init(fipsd_nostr_node_driver *d,
    const fipsd_node_context *node, fipsd_node_handlers *handlers, const fipsd_transport_registry *transports)
{
    *d = (fipsd_nostr_node_driver){.node = node, .handlers = handlers, .transports = transports};
    return (fipsd_rendezvous_driver){.user = d, .dial_candidate = dial, .local_advert = local,
        .prepare = prepare, .start = start, .stop = stop, .destroy = destroy,
        .traversal_offer = traversal_signal, .traversal_answer = traversal_signal, .signal_result = published_signal};
}

bool fipsd_nostr_node_driver_established(fipsd_nostr_node_driver *d, const fipsd_established_traversal *e,
    const fipsd_node_idle_watch *watch, fipsd_node_idle_reply reply)
{
    fipsd_transport *t = fipsd_transport_find(d->transports, e->transport);
    fips_transport_addr current;
    if (!t || strcmp(t->type, "udp") || !fipsd_udp_address(t, &current) ||
        !fips_transport_addr_equal(&current, &e->local_addr)) return false;
    return fipsd_node_handlers_traversal_handoff(d->handlers, &e->peer, e->transport, &e->remote_addr, watch, reply);
}
