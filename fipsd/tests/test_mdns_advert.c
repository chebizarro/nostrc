/* Which UDP binding the mDNS advert names, and which address families it
 * lists (nostrc-ai6eh; upstream 9e3f0e30, cc54849d): one fipsd node with
 * several real UDP transports and its mDNS engine on an in-memory multicast
 * link (the fipsd_mdns_io seam) whose one interface, lan0, holds 127.0.0.1/8
 * and fd00::7/64. Every packet the engine sends is captured and decoded.
 *
 *   posture  outbound-only (1) and refusing (2) bindings below an accepting
 *            IPv4 one (3): the advert names 3's port with A records only.
 *            3 goes away: goodbyes for its advert, then the accepting IPv6
 *            binding (4, IPV6_V6ONLY as read back from its socket) is
 *            advertised with AAAA records only. 3 returns and, the lowest
 *            accepting id again, takes the advert back the same way.
 *   withdraw a refusing binding (1) and an accepting one (2): 2 goes away,
 *            goodbyes follow and the node browses with its responder silent.
 *   browse   no binding accepts from the start: the node browses (sends its
 *            PTR query), answers nothing, and still discovers and dials a
 *            LAN peer.
 *
 * A binding comes and goes through its watcher's injected presence facts
 * (the production interface-loss path). Silence is proven, not waited for:
 * a legacy query (answered in the same engine turn when advertising) is
 * followed by FIPSD_MDNS_RX_BATCH undecodable datagrams and then a sentinel
 * advert; one turn handles at most that many datagrams before sending what
 * is due, so once the engine reports the sentinel, the query's turn, reply
 * included, is over.
 *
 * Every wait is a bounded channel select; nothing sleeps. */
#include "node/context.h"
#include "node/handlers/handlers.h"
#include "transport/udp/udp.h"
#include "transport/sockos.h"
#include "config/config.h"
#include "select.h"
#include "test_tmpdir.h"
#include "mdns/mdns.h"
#include "mdns/records.h"
#include "transport/watcher.h"
#include "host_os.h"
#include <fips/identity/local.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <assert.h>
#include <fips/identity/encoding.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define LINK_IF 7u
#define WAIT_MS 30000u
static uint64_t nt_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
static const uint8_t lan_v6[16] = {0xfd, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 7};

/* ---- the link: the node's endpoint and the captured packets ------------- */
typedef struct endpoint { GoChannel *rx; bool joined[2]; bool open; } endpoint;
static pthread_mutex_t link_mu = PTHREAD_MUTEX_INITIALIZER;
static endpoint ep;
static GoChannel *captured;
typedef struct packet { size_t len; uint8_t bytes[FIPSD_MDNS_MAX_PACKET]; } packet;
static void deliver(const uint8_t src[4], uint16_t port, const uint8_t *buf, size_t len)
{
    fipsd_mdns_datagram *d = malloc(sizeof *d + len);
    assert(d);
    memset(d, 0, sizeof *d);
    d->ifindex = LINK_IF; d->len = len; memcpy(d->bytes, buf, len);
    d->src.ip.width = 4; memcpy(d->src.ip.bytes, src, 4); d->src.port = port;
    pthread_mutex_lock(&link_mu);
    assert(ep.open && go_channel_try_send(ep.rx, d) == 0);
    pthread_mutex_unlock(&link_mu);
}
static int link_open(void *user, fipsd_runtime *rt, GoChannel *rx)
{
    (void)user; (void)rt;
    pthread_mutex_lock(&link_mu); ep.rx = rx; ep.open = true; pthread_mutex_unlock(&link_mu);
    return 0;
}
static bool link_join(void *user, uint32_t ifindex, int family, const uint8_t v4[4])
{
    (void)user; (void)v4;
    if (ifindex != LINK_IF) return false;
    pthread_mutex_lock(&link_mu); ep.joined[family == AF_INET6] = true; pthread_mutex_unlock(&link_mu);
    return true;
}
static void link_leave(void *user, uint32_t ifindex, int family, const uint8_t v4[4])
{
    (void)user; (void)ifindex; (void)v4;
    pthread_mutex_lock(&link_mu); ep.joined[family == AF_INET6] = false; pthread_mutex_unlock(&link_mu);
}
/* Captured once per packet (the IPv4 send of a multicast; any unicast). */
static bool link_send(void *user, uint32_t ifindex, int family, const uint8_t v4[4], const fipsd_mdns_sockaddr *dst,
                      const uint8_t *buf, size_t len)
{
    (void)user; (void)v4;
    if (ifindex != LINK_IF) return false;
    if (!dst && family == AF_INET6 && ep.joined[0]) return true;
    packet *p = malloc(sizeof *p);
    assert(p && len <= sizeof p->bytes);
    p->len = len; memcpy(p->bytes, buf, len);
    assert(go_channel_try_send(captured, p) == 0);
    return true;
}
static void link_close(void *user)
{
    (void)user;
    pthread_mutex_lock(&link_mu); ep.open = false; ep.joined[0] = ep.joined[1] = false; pthread_mutex_unlock(&link_mu);
}
static fipsd_network_snapshot *lan_read(void *user)
{
    (void)user;
    fipsd_network_snapshot *s = calloc(1, sizeof *s);
    assert(s);
    s->interface_count = 1;
    snprintf(s->interfaces[0].name, sizeof s->interfaces[0].name, "lan0");
    s->interfaces[0].index = LINK_IF; s->interfaces[0].up = true; s->interfaces[0].carrier = true;
#if defined(_WIN32)
    s->interfaces[0].ipv6_index = LINK_IF;
#endif
    s->address_count = 2;
    s->addresses[0] = (fipsd_interface_address){.index = LINK_IF, .ip = {.bytes = {127, 0, 0, 1}, .width = 4}, .prefix = 8};
    s->addresses[1] = (fipsd_interface_address){.index = LINK_IF, .ip = {.width = 16}, .prefix = 64};
    memcpy(s->addresses[1].ip.bytes, lan_v6, 16);
    return s;
}
static const fipsd_netmon_source lan_source = {.read = lan_read, .injected = true};

/* ---- transports: presence through injected facts ------------------------ */
static _Atomic uint64_t clock_now = 1000000;
typedef struct presence { _Atomic bool exists; GoChannel *ticks; fipsd_watcher_source source; } presence;
static fipsd_presence_facts presence_read(void *user)
{
    presence *p = user;
    if (!atomic_load(&p->exists)) return (fipsd_presence_facts){.valid = true};
    return (fipsd_presence_facts){.valid = true, .exists = true, .up = true, .carrier = true, .index = LINK_IF, .medium = FIPS_PATH_Wired};
}
static uint64_t presence_now(void *user) { (void)user; return atomic_load(&clock_now); }
static void presence_init(presence *p)
{
    atomic_init(&p->exists, true);
    p->ticks = go_channel_create(1); assert(p->ticks);
    p->source = (fipsd_watcher_source){.read = presence_read, .user = p, .ticks = p->ticks, .now_ms = presence_now};
}
static void presence_set(presence *p, bool exists)
{
    atomic_store(&p->exists, exists);
    atomic_fetch_add(&clock_now, 20000);
    assert(go_channel_send(p->ticks, p) == 0);
}
typedef enum { ACCEPTING, REFUSING, OUTBOUND_ONLY } posture;
static fipsd_transport *udp(uint32_t id, const char *name, posture how, const char *bind, presence *dynamic)
{
    fipsd_udp_config c; fipsd_udp_config_default(&c);
    c.bind_addr = bind; c.mtu = 1280; c.optional = dynamic != NULL;
    /* Registration's mapping (fipsd_udp_register_config): outbound_only
     * binds an ephemeral port and accepts nothing. */
    c.accept_connections = how == ACCEPTING;
    if (dynamic) c.watcher_source = &dynamic->source;
    fipsd_transport *t = fipsd_udp_create((fips_transport_id){id}, name, &c);
    assert(t && t->accept_connections == (how == ACCEPTING));
    return t;
}

/* ---- one node ----------------------------------------------------------- */
#define MAX_UDP 4
typedef struct test_node { const char *name; fipsd_config *config; GoSwap *configs; fipsd_node_handlers *h; fipsd_node *node; } test_node;
typedef struct rig {
    fipsd_runtime *rt;
    test_node n;
    fipsd_transport *t[MAX_UDP];
    size_t count;
    fipsd_mdns_service *mdns;
    GoChannel *events;
    char npub[128];
} rig;
static const char yaml[] =
    "node: {identity: {nsec: '5555555555555555555555555555555555555555555555555555555555555555'}, control: {enabled: false},"
    " rendezvous: {lan: {enabled: true, service_type: '_fipstest-advert._udp.local.', scope: 'scope-advert'}}}";
#define SERVICE "_fipstest-advert._udp.local."
static rig *the_rig; /* the running one: its secp context */
static void rig_start(rig *r, fipsd_transport *const *t, size_t count)
{
    memset(r, 0, sizeof *r);
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg); rcfg.workers = 2; rcfg.handle_signals = false;
    r->rt = fipsd_runtime_create(&rcfg); assert(r->rt);
    test_node *n = &r->n;
    n->name = "A";
    n->config = fipsd_config_parse(yaml, strlen(yaml), NULL); assert(n->config);
    n->configs = go_swap_create(n->config, fipsd_config_free); assert(n->configs);
    fipsd_node_handlers_config hcfg; fipsd_node_handlers_config_default(&hcfg);
    hcfg.peer_capacity = 4; hcfg.tree_peer_capacity = 4; hcfg.session_capacity = 4; hcfg.cache_entries = 64; hcfg.notice_capacity = 256;
    n->h = fipsd_node_handlers_create(&hcfg); assert(n->h);
    fipsd_node_options options = {.workers = 2, .peer_capacity = hcfg.peer_capacity, .netmon_source = &lan_source};
    fipsd_node_handlers_install(n->h, &options);
    n->node = fipsd_node_create(n->configs, &options); assert(n->node);
    for (size_t i = 0; i < count; ++i) {
        r->t[i] = t[i];
        assert(fipsd_transport_register(fipsd_node_transports(n->node), t[i]) == 0);
    }
    r->count = count;
    r->mdns = fipsd_mdns_service_create(n->configs, n->node, n->h); assert(r->mdns);
    fipsd_mdns_io io = {.open = link_open, .join = link_join, .leave = link_leave, .send = link_send, .close = link_close};
    fipsd_mdns_service_set_io(r->mdns, &io);
    r->events = go_channel_create(1024); assert(r->events);
    fipsd_mdns_service_observe(r->mdns, r->events);
    captured = go_channel_create(4096); assert(captured);
    assert(fipsd_runtime_register(r->rt, fipsd_node_subsystem(n->node)) == 0);
    assert(fipsd_runtime_register(r->rt, fipsd_mdns_service_subsystem(r->mdns)) == 0);
    assert(fipsd_runtime_start(r->rt) == 0);
    the_rig = r;
    const fipsd_node_context *c = fipsd_node_get_context(n->node);
    fips_xonly_pubkey key = fips_identity_pubkey(fipsd_node_identity(c));
    assert(fips_encode_npub(&key, r->npub, sizeof r->npub) == FIPS_IDENTITY_OK);
}
static void free_all(GoChannel *c) { void *v; while (go_channel_try_receive(c, &v) == 0) free(v); }
static void rig_stop(rig *r)
{
    fipsd_runtime_shutdown(r->rt);
    assert(fipsd_runtime_run(r->rt) == FIPSD_RUN_OK);
    fipsd_runtime_destroy(r->rt);
    fipsd_mdns_service_destroy(r->mdns);
    fipsd_node_destroy(r->n.node);
    fipsd_node_handlers_destroy(r->n.h);
    go_swap_free(r->n.configs);
    for (size_t i = 0; i < r->count; ++i) fipsd_udp_destroy(r->t[i]);
    free_all(r->events); go_channel_unref(r->events);
    free_all(captured); go_channel_unref(captured); captured = NULL;
}
static uint16_t port_of(fipsd_transport *t)
{
    fips_transport_addr a; const char *text; size_t len; char buf[96];
    assert(fipsd_udp_address(t, &a));
    assert(fips_transport_addr_as_str(&a, &text, &len) == FIPS_OK);
    assert(len < sizeof buf);
    memcpy(buf, text, len); buf[len] = 0;
    const char *colon = strrchr(buf, ':'); assert(colon);
    return (uint16_t)strtoul(colon + 1, NULL, 10);
}
static void await_bound(fipsd_transport *t)
{
    void *v = NULL;
    GoSelectCase c = {GO_SELECT_RECEIVE, fipsd_udp_bound(t), NULL, &v};
    assert(go_select_timeout(&c, 1, WAIT_MS).selected_case == 0 && v);
}

/* ---- observations ------------------------------------------------------- */
static fipsd_mdns_event *await_event(rig *r, fipsd_mdns_event_kind kind, const char *npub)
{
    uint64_t deadline = nt_ms() + WAIT_MS;
    for (;;) {
        uint64_t now = nt_ms();
        assert(now < deadline);
        void *v = NULL;
        GoSelectCase c = {GO_SELECT_RECEIVE, r->events, NULL, &v};
        assert(go_select_timeout(&c, 1, deadline - now).selected_case == 0 && v);
        fipsd_mdns_event *e = v;
        if (e->kind == kind && (!npub || !strcmp(e->npub, npub))) return e;
        free(e);
    }
}
/* A decoded captured packet's summary. */
typedef struct seen {
    bool response, probe, browse;   /* QR; a query with authority records; a PTR query for SERVICE */
    bool srv; uint16_t srv_port; uint32_t srv_ttl;
    size_t a_live, aaaa_live, a_dead, aaaa_dead; /* address records with TTL > 0 and TTL 0 */
    size_t live;                    /* records with TTL > 0 */
} seen;
static fipsd_mdns_message msg;
static seen summarize(const packet *p)
{
    seen s = {0};
    assert(fipsd_mdns_decode(p->bytes, p->len, &msg));
    s.response = fipsd_mdns_is_response(&msg);
    s.probe = !s.response && msg.nscount;
    fipsd_mdns_name svc; assert(fipsd_mdns_name_from_text(SERVICE, &svc));
    for (size_t i = 0; i < msg.qdcount; ++i)
        if (msg.questions[i].qtype == FIPSD_MDNS_TYPE_PTR && fipsd_mdns_name_equal(&msg.questions[i].name, &svc)) s.browse = !s.response;
    for (size_t i = 0; i < fipsd_mdns_record_count(&msg); ++i) {
        const fipsd_mdns_rr *rr = &msg.records[i];
        if (rr->ttl) ++s.live;
        if (rr->rtype == FIPSD_MDNS_TYPE_A) { if (rr->ttl) ++s.a_live; else ++s.a_dead; }
        if (rr->rtype == FIPSD_MDNS_TYPE_AAAA) {
            if (rr->ttl) { ++s.aaaa_live; assert(rr->rdlen == 16 && !memcmp(rr->rdata, lan_v6, 16)); }
            else ++s.aaaa_dead;
        }
        fipsd_mdns_name target;
        if (rr->rtype == FIPSD_MDNS_TYPE_SRV && fipsd_mdns_srv_fields(rr, &s.srv_port, &target)) { s.srv = true; s.srv_ttl = rr->ttl; }
    }
    return s;
}
static seen next_packet(void)
{
    void *v = NULL;
    GoSelectCase c = {GO_SELECT_RECEIVE, captured, NULL, &v};
    assert(go_select_timeout(&c, 1, WAIT_MS).selected_case == 0 && v);
    seen s = summarize(v);
    free(v);
    return s;
}
/* Consume packets until an announcement-like response naming port with
 * live records: every response on the way must be of `families`. */
static seen await_advert(uint16_t port, bool v4, bool v6)
{
    for (;;) {
        seen s = next_packet();
        if (!s.response) continue;
        assert(v4 || !s.a_live);
        assert(v6 || !s.aaaa_live);
        if (s.srv && s.srv_ttl && s.srv_port == port && (s.a_live || s.aaaa_live)) return s;
    }
}
/* Consume packets until the goodbye for old_port; responses before it name
 * old_port only. */
static void await_goodbye(uint16_t old_port)
{
    for (;;) {
        seen s = next_packet();
        if (!s.response || !s.srv) continue;
        assert(s.srv_port == old_port);
        if (!s.srv_ttl) { assert(!s.live && (s.a_dead || s.aaaa_dead)); return; }
    }
}
static void npub_of_seed(uint8_t seed, char *out)
{
    uint8_t secret[32]; memset(secret, seed, sizeof secret);
    fips_identity *id = NULL;
    assert(fips_identity_from_secret_bytes(fipsd_node_secp(fipsd_node_get_context(the_rig->n.node)), fipsd_host_os_entropy(),
                                           secret, &id) == FIPS_IDENTITY_OK);
    assert(fips_identity_npub(id, out, 128) == FIPS_IDENTITY_OK);
    fips_identity_destroy(id);
}
/* Each advert at its own 127/8 address: at most two nodes are dialled per
 * address (FIPSD_LAN_MAX_DIALS_PER_ADDR). */
static void inject_advert(const char *npub, uint8_t host_byte)
{
    static fipsd_mdns_rr rr;
    uint8_t buf[FIPSD_MDNS_MAX_PACKET];
    char label[64], host[96];
    fipsd_mdns_advert_label(npub, label, sizeof label);
    snprintf(host, sizeof host, "%s.local.", label);
    fipsd_mdns_name svc, inst, h;
    assert(fipsd_mdns_name_from_text(SERVICE, &svc));
    assert(fipsd_mdns_name_prepend(label, &svc, &inst));
    assert(fipsd_mdns_name_from_text(host, &h));
    fipsd_mdns_writer w; fipsd_mdns_writer_init(&w, buf, sizeof buf, 0, FIPSD_MDNS_FLAG_QR | FIPSD_MDNS_FLAG_AA);
    fipsd_mdns_rr_ptr(&rr, &svc, &inst, 4500); assert(fipsd_mdns_put_rr(&w, FIPSD_MDNS_ANSWER, &rr, 0, false));
    fipsd_mdns_rr_srv(&rr, &inst, 9, &h, 120, true); assert(fipsd_mdns_put_rr(&w, FIPSD_MDNS_ANSWER, &rr, 0, false));
    fipsd_mdns_txt_entry txt[] = {{"npub", npub}, {"scope", "scope-advert"}, {"v", "1"}};
    assert(fipsd_mdns_rr_txt(&rr, &inst, txt, 3, 4500, true)); assert(fipsd_mdns_put_rr(&w, FIPSD_MDNS_ANSWER, &rr, 0, false));
    fipsd_mdns_rr_a(&rr, &h, (const uint8_t[4]){127, 0, 0, host_byte}, 120, true); assert(fipsd_mdns_put_rr(&w, FIPSD_MDNS_ADDITIONAL, &rr, 0, false));
    size_t n = fipsd_mdns_writer_finish(&w); assert(n);
    deliver((const uint8_t[4]){10, 77, 0, 99}, FIPSD_MDNS_PORT, buf, n);
}
/* A legacy (source port not 5353) PTR query for SERVICE: an advertising
 * responder answers it at once with a unicast reply. */
static void inject_legacy_query(void)
{
    uint8_t buf[FIPSD_MDNS_MAX_PACKET];
    fipsd_mdns_name svc; assert(fipsd_mdns_name_from_text(SERVICE, &svc));
    fipsd_mdns_writer w; fipsd_mdns_writer_init(&w, buf, sizeof buf, 0x77, 0);
    assert(fipsd_mdns_put_question(&w, &svc, FIPSD_MDNS_TYPE_PTR, false));
    size_t n = fipsd_mdns_writer_finish(&w); assert(n);
    deliver((const uint8_t[4]){10, 77, 0, 98}, 40000, buf, n);
}
/* A full engine turn of undecodable datagrams, then a sentinel advert:
 * once it is reported, every turn that handled a datagram delivered before
 * the fillers has sent its due work. */
static uint8_t sentinel_seed = 0x60;
static void barrier(rig *r)
{
    static const uint8_t filler[2] = {0};
    for (unsigned i = 0; i < FIPSD_MDNS_RX_BATCH; ++i) deliver((const uint8_t[4]){10, 77, 0, 97}, FIPSD_MDNS_PORT, filler, sizeof filler);
    char npub[128]; npub_of_seed(sentinel_seed, npub);
    inject_advert(npub, sentinel_seed++);
    free(await_event(r, FIPSD_MDNS_EVENT_DISCOVERED, npub));
}
/* Whether the legacy query was answered: the captured packets up to the
 * barrier hold a response with live records. */
static bool answers_legacy(rig *r)
{
    free_all(captured);
    inject_legacy_query();
    barrier(r);
    bool answered = false;
    void *v;
    while (go_channel_try_receive(captured, &v) == 0) {
        seen s = summarize(v); free(v);
        if (s.response && s.live) answered = true;
    }
    return answered;
}

/* ---- cases -------------------------------------------------------------- */
static bool ipv6_loopback(void)
{
    gof_socket_t fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd == GOF_INVALID_SOCKET) return false;
    struct sockaddr_in6 a = {.sin6_family = AF_INET6};
    a.sin6_addr = in6addr_loopback;
    bool ok = bind(fd, (struct sockaddr *)&a, sizeof a) == 0;
    fipsd_socket_close(fd);
    return ok;
}
static void posture_and_families(void)
{
    if (!ipv6_loopback()) { puts("SKIP posture and families: no IPv6 loopback"); return; }
    presence p3; presence_init(&p3);
    fipsd_transport *t[] = {udp(1, "out", OUTBOUND_ONLY, "127.0.0.1:0", NULL), udp(2, "refuse", REFUSING, "127.0.0.1:0", NULL),
                            udp(3, "accept4", ACCEPTING, "127.0.0.1:0", &p3), udp(4, "accept6", ACCEPTING, "[::1]:0", NULL)};
    rig r; rig_start(&r, t, 4);
    for (size_t i = 0; i < 4; ++i) await_bound(t[i]);
    uint16_t port3 = port_of(t[3 - 1]), port4 = port_of(t[4 - 1]);
    assert(port3 != port_of(t[0]) && port3 != port_of(t[1]));
    assert(!fipsd_udp_only_v6(t[2]) && fipsd_udp_only_v6(t[3]));
    /* The lowest accepting id, IPv4: A records, no AAAA though lan0 has one. */
    fipsd_mdns_event *e = await_event(&r, FIPSD_MDNS_EVENT_STARTED, r.npub);
    while (e->addr.port != port3) { free(e); e = await_event(&r, FIPSD_MDNS_EVENT_ADVERTISED, r.npub); }
    assert(!strcmp(e->reason, "ipv4")); free(e);
    seen s = await_advert(port3, true, false);
    assert(s.a_live && !s.aaaa_live);
    assert(answers_legacy(&r));
    /* 3 goes away: goodbyes for its advert, then 4's with AAAA only. */
    free_all(captured);
    presence_set(&p3, false);
    e = await_event(&r, FIPSD_MDNS_EVENT_ADVERTISED, r.npub);
    assert(e->addr.port == port4 && !strcmp(e->reason, "ipv6")); free(e);
    await_goodbye(port3);
    s = await_advert(port4, false, true);
    assert(s.aaaa_live && !s.a_live);
    /* 3 returns: the lowest accepting id takes the advert back. */
    free_all(captured);
    presence_set(&p3, true);
    await_bound(t[2]);
    for (;;) {
        e = await_event(&r, FIPSD_MDNS_EVENT_ADVERTISED, r.npub);
        bool back = e->addr.port && e->addr.port != port4;
        if (back) { port3 = e->addr.port; assert(!strcmp(e->reason, "ipv4")); }
        free(e);
        if (back) break;
    }
    assert(port3 == port_of(t[2]));
    await_goodbye(port4);
    s = await_advert(port3, true, false);
    assert(s.a_live && !s.aaaa_live);
    rig_stop(&r);
    go_channel_unref(p3.ticks);
    puts("posture and families: outbound-only and refusing bindings skipped; IPv4 advert A-only; turnover withdraws "
         "then advertises the V6ONLY binding AAAA-only, and back: ok");
}
static void withdraw_to_browsing(void)
{
    presence p2; presence_init(&p2);
    fipsd_transport *t[] = {udp(1, "refuse", REFUSING, "127.0.0.1:0", NULL), udp(2, "accept", ACCEPTING, "127.0.0.1:0", &p2)};
    rig r; rig_start(&r, t, 2);
    for (size_t i = 0; i < 2; ++i) await_bound(t[i]);
    uint16_t port2 = port_of(t[1]);
    fipsd_mdns_event *e = await_event(&r, FIPSD_MDNS_EVENT_STARTED, r.npub);
    while (e->addr.port != port2) { free(e); e = await_event(&r, FIPSD_MDNS_EVENT_ADVERTISED, r.npub); }
    free(e);
    (void)await_advert(port2, true, false);
    assert(answers_legacy(&r));
    free_all(captured);
    presence_set(&p2, false);
    e = await_event(&r, FIPSD_MDNS_EVENT_ADVERTISED, r.npub);
    assert(!e->addr.port && !strcmp(e->reason, "browse-only")); free(e);
    await_goodbye(port2);
    /* Silent from here: no response with live records, the legacy query
     * unanswered, and a peer's advert still discovered. */
    assert(!answers_legacy(&r));
    rig_stop(&r);
    go_channel_unref(p2.ticks);
    puts("withdraw: the last accepting binding gone, goodbyes then a silent responder, browsing on: ok");
}
static void browse_only(void)
{
    fipsd_transport *t[] = {udp(1, "out", OUTBOUND_ONLY, "127.0.0.1:0", NULL), udp(2, "refuse", REFUSING, "127.0.0.1:0", NULL)};
    rig r; rig_start(&r, t, 2);
    for (size_t i = 0; i < 2; ++i) await_bound(t[i]);
    fipsd_mdns_event *e = await_event(&r, FIPSD_MDNS_EVENT_STARTED, r.npub);
    assert(!e->addr.port && !strcmp(e->reason, "browse-only")); free(e);
    /* It browses, and sends neither probes nor responses. */
    for (;;) {
        seen s = next_packet();
        assert(!s.response && !s.probe);
        if (s.browse) break;
    }
    assert(!answers_legacy(&r));
    /* A LAN peer is discovered and dialled from the lowest-id binding. */
    char peer[128]; npub_of_seed(0x42, peer);
    inject_advert(peer, 0x42);
    free(await_event(&r, FIPSD_MDNS_EVENT_DISCOVERED, peer));
    free(await_event(&r, FIPSD_MDNS_EVENT_DIALLED, peer));
    void *v;
    while (go_channel_try_receive(captured, &v) == 0) { seen s = summarize(v); free(v); assert(!s.response && !s.probe); }
    rig_stop(&r);
    puts("browse only: no accepting binding, the node browses silently and dials what it finds: ok");
}

static void families(void)
{
    fipsd_mdns_sockaddr a = {.ip = {.width = 4, .bytes = {127, 0, 0, 1}}};
    fipsd_mdns_families f = fipsd_mdns_socket_families(&a, true);
    assert(f.v4 && !f.v6);
    a = (fipsd_mdns_sockaddr){.ip = {.width = 16, .bytes = {[10] = 0xff, [11] = 0xff, 10, 0, 0, 1}}};
    f = fipsd_mdns_socket_families(&a, false); assert(f.v4 && !f.v6);
    a = (fipsd_mdns_sockaddr){.ip = {.width = 16}};
    f = fipsd_mdns_socket_families(&a, false); assert(f.v4 && f.v6);
    f = fipsd_mdns_socket_families(&a, true); assert(!f.v4 && f.v6);
    a.ip.bytes[15] = 1;
    f = fipsd_mdns_socket_families(&a, false); assert(!f.v4 && f.v6);
    puts("socket families (upstream AdvertFamilies::of_socket): ok");
}
int main(void)
{
#if defined(_WIN32)
    WSADATA wsa;
    assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
    (void)fipsd_test_tmpdir(NULL);
    families();
    posture_and_families();
    withdraw_to_browsing();
    browse_only();
#if defined(_WIN32)
    assert(WSACleanup() == 0);
#endif
    puts("mdns advert: ok");
    return 0;
}
