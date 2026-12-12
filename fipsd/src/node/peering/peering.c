#include "node/peering/peering.h"
#include <fips/proto/fmp/limits.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static bool same(const fips_node_addr *a, const fips_node_addr *b) { return !memcmp(a->bytes, b->bytes, sizeof a->bytes); }
static bool in(const fips_node_addr *set, size_t n, const fips_node_addr *a)
{
    for (size_t i = 0; i < n; ++i) if (same(&set[i], a)) return true;
    return false;
}
static size_t count_of(const fipsd_peering_count *set, size_t n, const fips_node_addr *a)
{
    for (size_t i = 0; i < n; ++i) if (same(&set[i].peer, a)) return set[i].count;
    return 0;
}
static size_t min3(size_t a, size_t b, size_t c) { size_t m = a < b ? a : b; return m < c ? m : c; }
static bool due(const fips_instant *at, fips_instant now) { return now.ops->compare(now, *at) >= 0; }
static fips_instant after_ms(fips_instant now, uint64_t ms) { return fips_deadline(now, fips_duration_from_millis(ms)); }
static void emit(fipsd_peering_actions *out, fipsd_peering_action a)
{
    if (out->count < out->capacity) out->items[out->count++] = a; else ++out->dropped;
}
static void emit_connect(fipsd_peering_actions *out, const fips_node_addr *peer, fipsd_peering_provenance source)
{
    /* A peer-level dial: the driver expands the peer's addresses. */
    emit(out, (fipsd_peering_action){.kind = FIPSD_PEERING_CONNECT, .source = source,
        .candidate = {.has_identity = true, .peer = *peer, .active_refresh = true}});
}
static void scheduled(fipsd_peering_actions *out, const fips_node_addr *peer, uint64_t backoff)
{
    if (out) emit(out, (fipsd_peering_action){.kind = FIPSD_PEERING_SCHEDULE_RETRY, .peer = *peer, .backoff_ms = backoff});
}

fipsd_peering_gate fipsd_peering_gate_from_state(fipsd_node_state s)
{
    if (s == FIPSD_NODE_READY || s == FIPSD_NODE_DEGRADED) return FIPSD_PEERING_RECONCILING;
    return s == FIPSD_NODE_DRAINING ? FIPSD_PEERING_SUSPENDED : FIPSD_PEERING_NOT_RUNNING;
}
static size_t slots(size_t max, size_t used) { return !max ? SIZE_MAX : max > used ? max - used : 0; }
fipsd_peering_budget fipsd_peering_budget_from(size_t max_peers, size_t peers, size_t max_links, size_t links,
    size_t max_connections, size_t connections, size_t pending_connects)
{
    size_t pending = connections > SIZE_MAX - pending_connects ? SIZE_MAX : connections + pending_connects;
    return (fipsd_peering_budget){.handshake_slots = slots(max_connections, pending),
        .link_slots = slots(max_links, links), .peer_slots = slots(max_peers, peers),
        .admission_ok = !max_peers || peers < max_peers,
        .discovery_per_tick = FIPSD_PEERING_DISCOVERY_PER_TICK, .retry_per_tick = FIPSD_PEERING_RETRY_PER_TICK,
        .per_peer_cap = FIPSD_PEERING_PATHS_PER_PEER};
}

void fipsd_peering_init(fipsd_peering *r, fipsd_peering_retry *entries, size_t capacity)
{
    *r = (fipsd_peering){entries, capacity};
    fipsd_peering_clear(r);
}
void fipsd_peering_clear(fipsd_peering *r)
{
    if (r->capacity) memset(r->entries, 0, r->capacity * sizeof *r->entries);
}
static fipsd_peering_retry *find(const fipsd_peering *r, const fips_node_addr *a)
{
    for (size_t i = 0; i < r->capacity; ++i)
        if (r->entries[i].used && same(&r->entries[i].peer, a)) return &r->entries[i];
    return NULL;
}
const fipsd_peering_retry *fipsd_peering_find(const fipsd_peering *r, const fips_node_addr *a) { return find(r, a); }
bool fipsd_peering_forget(fipsd_peering *r, const fips_node_addr *a)
{
    fipsd_peering_retry *e = find(r, a);
    if (e) *e = (fipsd_peering_retry){0};
    return e != NULL;
}
size_t fipsd_peering_pending(const fipsd_peering *r)
{
    size_t n = 0;
    for (size_t i = 0; i < r->capacity; ++i) n += r->entries[i].used;
    return n;
}
static fipsd_peering_retry *insert(fipsd_peering *r, const fips_node_addr *a)
{
    for (size_t i = 0; i < r->capacity; ++i)
        if (!r->entries[i].used) {
            r->entries[i] = (fipsd_peering_retry){.used = true, .peer = *a};
            return &r->entries[i];
        }
    return NULL;
}
static const fipsd_peering_peer *configured(const fipsd_peering_policy *p, const fips_node_addr *a)
{
    for (size_t i = 0; i < p->peer_count; ++i) if (same(&p->peers[i].addr, a)) return &p->peers[i];
    return NULL;
}
static bool barred(const fipsd_peering_observed *o, const fips_node_addr *a) { return in(o->barred, o->barred_count, a); }

/* Layer 1a: every auto-connect peer not connected, connecting or barred. */
static void floor_layer(const fipsd_peering_policy *p, const fipsd_peering_observed *o, fipsd_peering_actions *out)
{
    for (size_t i = 0; p->floor && i < p->peer_count; ++i) {
        const fips_node_addr *a = &p->peers[i].addr;
        if (in(o->connected, o->connected_count, a) || in(o->connecting, o->connecting_count, a) || barred(o, a)) continue;
        emit_connect(out, a, FIPSD_PEERING_HELD);
    }
}
/* Layer 1b: the retry dial (process_pending_retries). */
static void retry_layer(fipsd_peering *r, const fipsd_peering_policy *p, const fipsd_peering_observed *o,
    const fipsd_peering_budget *b, fips_instant now, fipsd_peering_actions *out)
{
    for (size_t i = 0; i < r->capacity; ++i) {
        fipsd_peering_retry *e = &r->entries[i];
        if (e->used && e->has_expires && due(&e->expires, now)) *e = (fipsd_peering_retry){0};
    }
    if (!b->admission_ok) return; /* at capacity: no growth */
    size_t dialled = 0;
    for (size_t i = 0; i < r->capacity && dialled < b->retry_per_tick; ++i) {
        fipsd_peering_retry *e = &r->entries[i];
        if (!e->used || barred(o, &e->peer) || (e->has_after && !due(&e->after, now))) continue;
        ++dialled;
        if (in(o->connected, o->connected_count, &e->peer)) { *e = (fipsd_peering_retry){0}; continue; }
        emit_connect(out, &e->peer, e->source);
        /* Suppress re-fire until the handshake window closes. */
        e->has_after = true; e->after = after_ms(now, p->handshake_timeout_ms);
    }
}
/* Layer 2: the overlay enqueue (run_open_discovery_sweep). */
static void overlay_layer(fipsd_peering *r, const fipsd_peering_policy *p, const fipsd_peering_observed *o,
    const fipsd_peering_budget *b, const fipsd_peering_pools *pools, fips_instant now, uint64_t wall_ms,
    fipsd_peering_actions *out, fipsd_peering_tally *t)
{
    if (!p->open_discovery) return;
    size_t open = 0;
    for (size_t i = 0; i < r->capacity; ++i) open += r->entries[i].used && !r->entries[i].configured;
    size_t cap = p->open_max_pending > open ? p->open_max_pending - open : 0;
    size_t budget = min3(cap, b->handshake_slots, b->peer_slots);
    if (!budget) { t->budget_zero = true; return; }
    uint64_t now_secs = wall_ms / 1000;
    for (size_t i = 0; i < pools->overlay_count && budget; ++i) {
        const fipsd_peering_overlay_row *row = &pools->overlay[i];
        if (pools->startup_sweep && now_secs > row->created_at_secs &&
            now_secs - row->created_at_secs > pools->startup_max_age_secs) { ++t->skipped_age; continue; }
        if (row->configured) {
            /* Expedite a configured peer's pending retry, then skip. */
            fipsd_peering_retry *e = row->valid ? find(r, &row->peer) : NULL;
            if (e && !in(o->connected, o->connected_count, &row->peer) &&
                !in(o->connecting, o->connecting_count, &row->peer) && !barred(o, &row->peer) &&
                e->has_after && !due(&e->after, now)) e->after = now;
            ++t->skipped_configured; continue;
        }
        if (!row->valid) { ++t->skipped_invalid; continue; }
        if (in(o->connected, o->connected_count, &row->peer)) { ++t->skipped_connected; continue; }
        if (barred(o, &row->peer)) { ++t->skipped_barred; continue; }
        if (find(r, &row->peer)) { ++t->skipped_retry_pending; continue; }
        if (row->cooldown) { ++t->skipped_cooldown; continue; }
        if (in(o->connecting, o->connecting_count, &row->peer)) { ++t->skipped_connecting; continue; }
        if (!row->addresses) { ++t->skipped_no_endpoints; continue; }
        fipsd_peering_retry *e = insert(r, &row->peer);
        if (!e) { ++t->refused_full; break; }
        e->source = FIPSD_PEERING_OPEN_ADVERT; e->has_after = true; e->after = now;
        e->has_expires = true; e->expires = after_ms(now, p->open_expires_ms);
        scheduled(out, &row->peer, 0);
        --budget; ++t->enqueued;
    }
}
static bool queued_path(const fipsd_peering_actions *out, size_t from, const fipsd_peering_candidate *c)
{
    for (size_t i = from; i < out->count; ++i) {
        const fipsd_peering_candidate *q = &out->items[i].candidate;
        if (out->items[i].kind == FIPSD_PEERING_CONNECT && q->transport.value == c->transport.value &&
            same(&q->peer, &c->peer) && fips_transport_addr_equal(&q->addr, &c->addr)) return true;
    }
    return false;
}
static size_t queued_for(const fipsd_peering_actions *out, size_t from, const fips_node_addr *a)
{
    size_t n = 0;
    for (size_t i = from; i < out->count; ++i)
        n += out->items[i].kind == FIPSD_PEERING_CONNECT && same(&out->items[i].candidate.peer, a);
    return n;
}
/* Layer 3: opportunistic growth (poll_transport_discovery + the LAN layer). */
static void opportunistic_layer(const fipsd_peering_observed *o, const fipsd_peering_budget *b,
    const fipsd_peering_pools *pools, fipsd_peering_actions *out)
{
    size_t budget = min3(b->handshake_slots, b->link_slots, b->discovery_per_tick), start = out->count;
    for (size_t i = 0; i < pools->neighbor_count && budget; ++i) {
        const fipsd_peering_candidate *c = &pools->neighbors[i];
        if (!c->has_identity || barred(o, &c->peer)) continue;
        bool connected = in(o->connected, o->connected_count, &c->peer);
        if (!connected && !b->admission_ok) continue;
        /* At the peer limit only claims of a connected peer pass; hold them to
         * the per-peer cap, in flight plus queued here. */
        bool capped = connected && !b->admission_ok;
        if (capped && count_of(o->claims_in_flight, o->claims_count, &c->peer) +
            queued_for(out, start, &c->peer) >= b->per_peer_cap) continue;
        if (queued_path(out, start, c)) continue;
        fipsd_peering_candidate emit_c = *c; emit_c.active_refresh = connected;
        emit(out, (fipsd_peering_action){.kind = FIPSD_PEERING_CONNECT, .candidate = emit_c});
        --budget;
    }
    size_t lan_start = out->count, lan_in_flight = o->lan_in_flight;
    for (size_t i = 0; i < pools->lan_count; ++i) {
        const fipsd_peering_candidate *c = &pools->lan[i];
        if (!c->has_identity) continue;
        const fips_node_addr *a = &c->peer;
        bool connected = in(o->connected, o->connected_count, a);
        if (connected || in(o->connecting, o->connecting_count, a) || barred(o, a) || queued_for(out, lan_start, a)) continue;
        if (!budget) break;
        size_t flight = count_of(o->in_flight, o->in_flight_count, a);
        size_t per_peer = !connected && !b->admission_ok ? 0 :
            min3(b->handshake_slots, b->link_slots, b->per_peer_cap > flight ? b->per_peer_cap - flight : 0);
        if (!per_peer) continue;
        bool known = in(pools->lan_configured, pools->lan_configured_count, a);
        if (!known && lan_in_flight >= FIPSD_PEERING_LAN_IN_FLIGHT) continue;
        emit(out, (fipsd_peering_action){.kind = FIPSD_PEERING_CONNECT, .candidate = *c});
        --budget;
        if (!known) ++lan_in_flight;
    }
}

void fipsd_peering_reconcile(fipsd_peering *r, const fipsd_peering_policy *p, const fipsd_peering_observed *o,
    const fipsd_peering_budget *b, const fipsd_peering_pools *pools, fips_instant now, uint64_t wall_ms,
    fipsd_peering_gate gate, fipsd_peering_actions *out)
{
    if (gate == FIPSD_PEERING_NOT_RUNNING) return;
    if (gate == FIPSD_PEERING_SUSPENDED) { fipsd_peering_clear(r); return; }
    fipsd_peering_tally t = {0};
    floor_layer(p, o, out);
    retry_layer(r, p, o, b, now, out); /* before the enqueue: two-phase */
    overlay_layer(r, p, o, b, pools, now, wall_ms, out, &t);
    opportunistic_layer(o, b, pools, out);
}
void fipsd_peering_reconcile_overlay(fipsd_peering *r, const fipsd_peering_policy *p, const fipsd_peering_observed *o,
    const fipsd_peering_budget *b, const fipsd_peering_pools *pools, fips_instant now, uint64_t wall_ms,
    fipsd_peering_gate gate, fipsd_peering_actions *out, fipsd_peering_tally *t)
{
    *t = (fipsd_peering_tally){0};
    if (gate == FIPSD_PEERING_RECONCILING) overlay_layer(r, p, o, b, pools, now, wall_ms, out, t);
}
void fipsd_peering_reconcile_opportunistic(const fipsd_peering *r, const fipsd_peering_observed *o,
    const fipsd_peering_budget *b, const fipsd_peering_pools *pools, fipsd_peering_gate gate, fipsd_peering_actions *out)
{
    (void)r;
    if (gate == FIPSD_PEERING_RECONCILING) opportunistic_layer(o, b, pools, out);
}

static void backoff(fipsd_peering_retry *e, const fipsd_peering_policy *p, fips_instant now)
{
    e->has_after = true;
    e->after = after_ms(now, fips_fmp_backoff_ms(e->count, p->retry_base_ms, p->retry_cap_ms));
}
bool fipsd_peering_on_handshake_timeout(fipsd_peering *r, const fips_node_addr *a, fips_instant now,
    const fipsd_peering_policy *p, fipsd_peering_gate gate)
{
    if (gate == FIPSD_PEERING_SUSPENDED || !p->max_retries) return false;
    fipsd_peering_retry *e = find(r, a);
    if (e) {
        if (e->count != UINT32_MAX) ++e->count; /* monotonic: never wraps back to a short backoff */
        if (!e->reconnect && e->count > p->max_retries) { *e = (fipsd_peering_retry){0}; return false; }
        backoff(e, p, now);
        return true;
    }
    const fipsd_peering_peer *peer = configured(p, a);
    if (!peer || !(e = insert(r, a))) return false;
    e->configured = true; e->count = 1; e->reconnect = peer->auto_reconnect;
    backoff(e, p, now);
    return true;
}
bool fipsd_peering_on_link_dead(fipsd_peering *r, const fips_node_addr *a, fips_instant now,
    const fipsd_peering_policy *p, fipsd_peering_gate gate)
{
    if (gate == FIPSD_PEERING_SUSPENDED) return false;
    const fipsd_peering_peer *peer = configured(p, a);
    if (!peer || !peer->auto_reconnect) return false;
    fipsd_peering_retry *e = find(r, a);
    if (e) { if (e->count != UINT32_MAX) ++e->count; }
    else if ((e = insert(r, a))) e->configured = true;
    else return false;
    e->reconnect = true;
    backoff(e, p, now);
    return true;
}
bool fipsd_peering_on_barred(fipsd_peering *r, const fips_node_addr *a, fips_instant now,
    const fipsd_peering_policy *p, fipsd_peering_gate gate)
{
    if (gate == FIPSD_PEERING_SUSPENDED) return false;
    const fipsd_peering_peer *peer = configured(p, a);
    if (!peer || !peer->auto_reconnect) return false;
    fipsd_peering_retry *e = find(r, a);
    if (!e && !(e = insert(r, a))) return false;
    e->configured = true; e->reconnect = true; e->has_after = true; e->after = now;
    return true;
}
bool fipsd_peering_round_open(const fipsd_peering_leg *legs, size_t count, const fips_node_addr *peer,
    const fips_link_id *ending)
{
    for (size_t i = 0; i < count; ++i) {
        const fipsd_peering_leg *l = &legs[i];
        if (ending && l->link.value == ending->value) continue;
        if ((l->outbound || l->pending_connect) && same(&l->peer, peer)) return true;
    }
    return false;
}
bool fipsd_peering_note_dial_failure(fipsd_peering *r, const fips_node_addr *peer, const fips_link_id *ending,
    const fipsd_peering_leg *legs, size_t leg_count, bool connected, fips_instant now,
    const fipsd_peering_policy *p, fipsd_peering_gate gate)
{
    if (connected || fipsd_peering_round_open(legs, leg_count, peer, ending)) return false;
    return fipsd_peering_on_handshake_timeout(r, peer, now, p, gate);
}

/* nostr/machine/adverts is_unroutable_direct_advert_ip with punch/plan's
 * is_never_punchable_ip, is_private_ip, is_doc_ip and is_reserved_ip. */
static bool unroutable_v4(const uint8_t a[4])
{
    return a[0] == 127 || (a[0] == 169 && a[1] == 254) || (!a[0] && !a[1] && !a[2] && !a[3]) ||
        (a[0] >= 224 && a[0] <= 239) || (a[0] == 255 && a[1] == 255 && a[2] == 255 && a[3] == 255) ||
        (a[0] == 100 && (a[1] & 0xc0) == 64) ||
        a[0] == 10 || (a[0] == 172 && (a[1] & 0xf0) == 16) || (a[0] == 192 && a[1] == 168) ||
        (a[0] == 192 && a[1] == 0 && a[2] == 2) || (a[0] == 198 && a[1] == 51 && a[2] == 100) ||
        (a[0] == 203 && a[1] == 0 && a[2] == 113) ||
        a[0] == 0 || a[0] >= 240;
}
bool fipsd_peering_unroutable_ip(int family, const uint8_t ip[16])
{
    if (family == AF_INET) return unroutable_v4(ip);
    if (family != AF_INET6) return true;
    static const uint8_t zero[10] = {0}, nat64[12] = {0, 0x64, 0xff, 0x9b, 0, 0, 0, 0, 0, 0, 0, 0};
    bool compatible = !memcmp(ip, zero, 10) && !ip[10] && !ip[11];      /* ::/96 */
    bool translated = !memcmp(ip, zero, 8) && ip[8] == 0xff && ip[9] == 0xff && !ip[10] && !ip[11];
    if (compatible || translated) return true;                          /* includes :: and ::1 */
    bool mapped = !memcmp(ip, zero, 10) && ip[10] == 0xff && ip[11] == 0xff;
    if (mapped || !memcmp(ip, nat64, 12)) return unroutable_v4(ip + 12);
    return ip[0] == 0xff ||                                           /* multicast */
        (ip[0] == 0xfe && (ip[1] & 0xc0) == 0x80) ||                  /* fe80::/10 */
        (ip[0] & 0xfe) == 0xfc ||                                      /* fc00::/7 */
        (ip[0] == 0x20 && ip[1] == 0x01 && ip[2] == 0x0d && ip[3] == 0xb8); /* 2001:db8::/32 */
}
/* Four 1-3 digit parts, no leading zero: some libcs read "01.2.3.4" (octal on
 * some) or shorthand that Rust's parser refuses. */
static bool dotted_quad(const char *s)
{
    unsigned parts = 0;
    for (;;) {
        size_t digits = 0;
        while (isdigit((unsigned char)s[digits])) ++digits;
        if (!digits || digits > 3 || (digits > 1 && s[0] == '0')) return false;
        ++parts; s += digits;
        if (!*s) return parts == 4;
        if (*s++ != '.' || parts == 4) return false;
    }
}
bool fipsd_peering_open_dial_admits(const char *endpoint)
{
    char text[FIPS_TRANSPORT_ADDR_CAPACITY];
    size_t n = endpoint ? strlen(endpoint) : 0;
    if (!n || n >= sizeof text) return false;
    memcpy(text, endpoint, n + 1);
    char *colon = strrchr(text, ':');
    if (!colon || colon == text) return false;
    *colon = 0;
    char *end, *port = colon + 1;
    unsigned long p = strtoul(port, &end, 10);
    if (!*port || *end || !p || p > UINT16_MAX || !isdigit((unsigned char)*port)) return false;
    char *host = text;
    size_t h = strlen(host);
    if (host[0] == '[') {
        if (h < 3 || host[h - 1] != ']') return false;
        host[h - 1] = 0; ++host;
    }
    uint8_t ip[16] = {0};
    if (host != text) /* IPv6 only bracketed, as SocketAddr */
        return inet_pton(AF_INET6, host, ip) == 1 && !fipsd_peering_unroutable_ip(AF_INET6, ip);
    if (!dotted_quad(host) || inet_pton(AF_INET, host, ip) != 1) return false;
    return !fipsd_peering_unroutable_ip(AF_INET, ip);
}

bool fipsd_peering_open_dial_select(const struct addrinfo *answers, int family, uint16_t port,
    fips_transport_addr *out)
{
    if (!out || !port) return false;
    for (const struct addrinfo *a = answers; a; a = a->ai_next) {
        if (!a->ai_addr || (family != AF_UNSPEC && family != a->ai_family)) continue;
        const uint8_t *ip;
        size_t size;
        if (a->ai_family == AF_INET && a->ai_addrlen >= sizeof(struct sockaddr_in)) {
            ip = (const uint8_t *)&((const struct sockaddr_in *)a->ai_addr)->sin_addr;
            size = 4;
        } else if (a->ai_family == AF_INET6 && a->ai_addrlen >= sizeof(struct sockaddr_in6)) {
            const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)a->ai_addr;
            if (v6->sin6_scope_id) continue;
            ip = (const uint8_t *)&v6->sin6_addr;
            size = 16;
        } else continue;
        if (!fipsd_peering_unroutable_ip(a->ai_family, ip) &&
            fips_transport_addr_from_socket_addr(ip, size, port, 0, out) == FIPS_OK) return true;
    }
    return false;
}
