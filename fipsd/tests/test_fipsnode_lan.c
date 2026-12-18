/* Exercise the public lifecycle/event/snapshot path with the production
 * browser and no OS network source or multicast sockets. */
#define _POSIX_C_SOURCE 200809L
#include "embed/internal.h"
#include "mdns/records.h"
#include <fips/identity/encoding.h>
#include <assert.h>
#include <errno.h>
#if !defined(_WIN32)
#include <poll.h>
#endif
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* This fixture uses only the LAN seams. */
void (*fipsnode_seam_after_thread_create)(fips_node *);
void (*fipsnode_seam_stop_waiting)(fips_node *);

#define IFINDEX 7u
#if defined(_WIN32)
#define IPV6_INDEX 17u
#else
#define IPV6_INDEX IFINDEX
#endif
#define SERVICE "_test-fips._udp.local."
#define SCOPE "snapshot-test"

typedef struct fixture {
    GoChannel *rx, *query_sent;
    atomic_bool up;
#if defined(_WIN32)
    _Atomic uint32_t zone; /* reported by netmon */
    uint32_t rx_zone;      /* nonzero sends the fixture packet via IPv6 */
#endif
    bool closed;
} fixture;

static fipsd_network_snapshot *network(void *user)
{
    fixture *f = user;
    fipsd_network_snapshot *net = calloc(1, sizeof *net);
    assert(net);
    if (!atomic_load(&f->up)) return net;
    net->interface_count = 1;
    net->interfaces[0] = (fipsd_interface){.name = "test0", .index = IFINDEX, .up = true};
#if defined(_WIN32)
    net->interfaces[0].ipv6_index = atomic_load(&f->zone);
#endif
    net->address_count = 2;
    net->addresses[0] = (fipsd_interface_address){.index = IFINDEX, .ip = {.bytes = {192, 168, 10, 1}, .width = 4}, .prefix = 24};
    net->addresses[1] = (fipsd_interface_address){.index = IFINDEX, .ip = {.bytes = {0xfe, 0x80, [15] = 1}, .width = 16}, .prefix = 64};
    return net;
}
static int io_open(void *user, fipsd_runtime *rt, GoChannel *rx)
{
    (void)rt;
    ((fixture *)user)->rx = rx;
    return 0;
}
static bool io_join(void *user, uint32_t index, int family, const uint8_t v4[4])
{
    (void)user; (void)v4;
#if defined(_WIN32)
    if (family == AF_INET6) return index == IPV6_INDEX || index == IPV6_INDEX + 1;
#endif
    return index == (family == AF_INET6 ? IPV6_INDEX : IFINDEX);
}
static void io_leave(void *user, uint32_t index, int family, const uint8_t v4[4])
{
    assert(io_join(user, index, family, v4));
}
static bool io_send(void *user, uint32_t index, int family, const uint8_t v4[4],
                    const fipsd_mdns_sockaddr *dst, const uint8_t *buf, size_t len)
{
    fixture *f = user;
    static fipsd_mdns_message msg; /* only the mDNS engine touches this */
    assert(io_join(user, index, family, v4) && !dst);
    assert(fipsd_mdns_decode(buf, len, &msg));
    /* The browser may send known answers, but never probes, announcements,
     * goodbyes or a response to the injected question. */
    assert(!fipsd_mdns_is_response(&msg) && msg.qdcount && !msg.nscount && !msg.arcount);
    (void)go_channel_try_send(f->query_sent, f);
    return true;
}
static void io_close(void *user) { ((fixture *)user)->closed = true; }

static void inject(fixture *f, const uint8_t *buf, size_t len)
{
    fipsd_mdns_datagram *d = calloc(1, sizeof *d + len);
    assert(d);
    d->ifindex = IFINDEX;
    d->src.port = FIPSD_MDNS_PORT;
    d->src.ip = (fips_ip_addr){.bytes = {192, 168, 10, 2}, .width = 4};
#if defined(_WIN32)
    if (f->rx_zone) {
        d->ifindex = f->rx_zone;
        d->src.ip = (fips_ip_addr){.bytes = {0xfe, 0x80, [15] = 2}, .width = 16};
        d->src.scope_id = f->rx_zone;
    }
#endif
    d->len = len;
    memcpy(d->bytes, buf, len);
    assert(go_channel_try_send(f->rx, d) == 0);
}

static void inject_advert(fixture *f, const char *npub, uint32_t ttl, bool expanded)
{
    char label[64], host[80];
    fipsd_mdns_advert_label(npub, label, sizeof label);
    snprintf(host, sizeof host, "%s.local.", label);
    fipsd_mdns_name service, instance, target;
    assert(fipsd_mdns_name_from_text(SERVICE, &service));
    assert(fipsd_mdns_name_prepend(label, &service, &instance));
    assert(fipsd_mdns_name_from_text(host, &target));
    uint8_t buf[FIPSD_MDNS_MAX_PACKET];
    fipsd_mdns_writer w;
    fipsd_mdns_writer_init(&w, buf, sizeof buf, 0, FIPSD_MDNS_FLAG_QR | FIPSD_MDNS_FLAG_AA);
    fipsd_mdns_rr rr;
    fipsd_mdns_rr_ptr(&rr, &service, &instance, ttl);
    assert(fipsd_mdns_put_rr(&w, FIPSD_MDNS_ANSWER, &rr, 0, false));
    fipsd_mdns_rr_srv(&rr, &instance, 3390, &target, ttl, false);
    assert(fipsd_mdns_put_rr(&w, FIPSD_MDNS_ANSWER, &rr, 0, false));
    const fipsd_mdns_txt_entry txt[] = {{"npub", npub}, {"scope", SCOPE}, {"v", "1"}};
    assert(fipsd_mdns_rr_txt(&rr, &instance, txt, 3, ttl, false));
    assert(fipsd_mdns_put_rr(&w, FIPSD_MDNS_ANSWER, &rr, 0, false));
    fipsd_mdns_rr_a(&rr, &target, (uint8_t[]){10, 0, 0, 99}, ttl, false);
    assert(fipsd_mdns_put_rr(&w, FIPSD_MDNS_ADDITIONAL, &rr, 0, false));
    fipsd_mdns_rr_aaaa(&rr, &target, (uint8_t[16]){0xfe, 0x80, [15] = 2}, ttl, false);
    assert(fipsd_mdns_put_rr(&w, FIPSD_MDNS_ADDITIONAL, &rr, 0, false));
    if (expanded) {
        for (uint8_t i = 2; i <= 6; ++i) {
            fipsd_mdns_rr_a(&rr, &target, (uint8_t[]){192, 168, 10, i}, ttl, false);
            assert(fipsd_mdns_put_rr(&w, FIPSD_MDNS_ADDITIONAL, &rr, 0, false));
        }
    }
    inject(f, buf, fipsd_mdns_writer_finish(&w));
}

static void await_event(fips_node *node, fips_socket_t fd, fips_event_kind kind)
{
    fips_event e;
#if defined(_WIN32)
    WSAPOLLFD p = {.fd = (SOCKET)fd, .events = POLLRDNORM};
    assert(WSAPoll(&p, 1, 10000) == 1 && (p.revents & POLLRDNORM));
#else
    struct pollfd p = {.fd = fd, .events = POLLIN};
    assert(poll(&p, 1, 10000) == 1 && (p.revents & POLLIN));
#endif
    assert(fips_node_next_event(node, &e) == 0 && e.kind == kind && !e.value);
}

int main(void)
{
    fixture f = {.up = true, .query_sent = go_channel_create(1)};
#if defined(_WIN32)
    atomic_init(&f.zone, IPV6_INDEX);
#endif
    GoChannel *wake = go_channel_create(1), *ticks = go_channel_create(1);
    assert(f.query_sent && wake && ticks);

    /* A valid node key, with no relation to the ignored local
     * secret passed below. A published hint never becomes a configured peer. */
    const fips_xonly_pubkey key = {.bytes = {
        0x79, 0xbe, 0x66, 0x7e, 0xf9, 0xdc, 0xbb, 0xac, 0x55, 0xa0, 0x62, 0x95, 0xce, 0x87, 0x0b, 0x07,
        0x02, 0x9b, 0xfc, 0xdb, 0x2d, 0xce, 0x28, 0xd9, 0x59, 0xf2, 0x81, 0x5b, 0x16, 0xf8, 0x17, 0x98}};
    char npub[FIPS_NPUB_MAX];
    assert(fips_encode_npub(&key, npub, sizeof npub) == FIPS_IDENTITY_OK);
    const uint8_t secret[32] = {[31] = 2};
    const char yaml[] =
        "node:\n"
        "  rendezvous:\n"
        "    lan: {enabled: false, service_type: '" SERVICE "', scope: '" SCOPE "'}\n"
        "    nostr: {enabled: true}\n"
        "transports:\n"
        "  udp: {bind_addr: '127.0.0.1:0'}\n";
    fipsd_netmon_source source = {.read = network, .user = &f, .wake = wake, .ticks = ticks, .injected = true};
    fipsd_mdns_io io = {.user = &f, .open = io_open, .join = io_join, .leave = io_leave, .send = io_send, .close = io_close};
    fips_node_config *c = NULL;
    assert(fips_node_config_new(&c) == 0);
    assert(fips_node_config_set_yaml(c, yaml, 0) == 0);
    assert(fips_node_config_set_secret_key(c, secret) == 0);
    assert(fips_node_config_set_lan_report_only(NULL, true) == EINVAL);
    assert(fips_node_config_set_lan_report_only(c, true) == 0);
    c->lan_source = &source; c->lan_io = &io;
    fips_node *node = NULL;
    char error[256];
    int r = fips_node_create(c, &node, error, sizeof error);
    if (r) fprintf(stderr, "create: %d %s\n", r, error);
    assert(r == 0 && node && !node->assembly && !node->notices);
    fips_node_config_free(c);
    fips_lan_snapshot before, snap;
    memset(&before, 0xa5, sizeof before);
    snap = before;
    assert(fips_node_lan_snapshot(NULL, &snap) == EINVAL);
    assert(fips_node_lan_snapshot(node, &snap) == ENETDOWN && !memcmp(&before, &snap, sizeof snap));
    fips_socket_t fd = FIPS_INVALID_SOCKET;
    assert(fips_node_event_fd(node, &fd) == 0);
    assert(fips_node_start(node) == 0);
    await_event(node, fd, FIPS_EVENT_STARTED);
    assert(fips_node_lan_snapshot(node, &snap) == 0);
    assert(!snap.node_count && !snap.generation && snap.version == FIPS_LAN_SNAPSHOT_VERSION);
    fips_node_status st;
    assert(fips_node_status_get(node, &st) == 0 && st.state == FIPS_NODE_RUNNING && !st.npub[0] &&
           st.rendezvous == FIPS_RENDEZVOUS_NONE && !st.peers && !st.sessions);
    assert(fips_node_peer_connect(node, npub, "udp", "192.168.10.2:3390", 0, NULL) == ENOTSUP);
    assert(fips_node_peer_add(node, npub, 0) == ENOTSUP);
    fips_listener *listener = NULL;
    assert(fips_stream_listen(node, 3390, &listener) == ENOTSUP && !listener);

    /* A query on the mock link is the interface-join/readiness barrier. */
    void *token = NULL;
    GoSelectCase select = {GO_SELECT_RECEIVE, f.query_sent, NULL, &token};
    assert(go_select_timeout(&select, 1, 10000).selected_case == 0 && token == &f);
    uint8_t question[512];
    fipsd_mdns_name name;
    assert(fipsd_mdns_name_from_text(SERVICE, &name));
    fipsd_mdns_writer w;
    fipsd_mdns_writer_init(&w, question, sizeof question, 0, 0);
    assert(fipsd_mdns_put_question(&w, &name, FIPSD_MDNS_TYPE_PTR, false));
    inject(&f, question, fipsd_mdns_writer_finish(&w));

    inject_advert(&f, npub, 120, false);
    await_event(node, fd, FIPS_EVENT_LAN_CHANGED);
    assert(fips_node_lan_snapshot(node, &before) == 0 && before.generation == 1 && before.node_count == 1);
    assert(!strcmp(before.nodes[0].npub, npub) && before.nodes[0].endpoint_count == 1);
    const fips_lan_endpoint *ep = &before.nodes[0].endpoints[0];
    assert(ep->address_len == 16 && ep->scope_id == IPV6_INDEX && ep->port == 3390 && ep->address[15] == 2);
    assert(fips_node_lan_snapshot(node, &snap) == 0 && !memcmp(&snap, &before, sizeof snap));
    snap.nodes[0].endpoints[0].port = 1;
    assert(fips_node_lan_snapshot(node, &snap) == 0 && !memcmp(&snap, &before, sizeof snap));

    inject_advert(&f, npub, 120, false); /* duplicate must not change the generation */
    inject_advert(&f, npub, 120, true);
    await_event(node, fd, FIPS_EVENT_LAN_CHANGED);
    assert(fips_node_lan_snapshot(node, &snap) == 0 && snap.generation == 2 && snap.node_count == 1);
    assert(snap.nodes[0].endpoint_count == FIPS_LAN_MAX_ENDPOINTS);
    inject_advert(&f, npub, 0, true);
    await_event(node, fd, FIPS_EVENT_LAN_CHANGED);
    assert(fips_node_lan_snapshot(node, &snap) == 0 && snap.generation == 3 && !snap.node_count);

    inject_advert(&f, npub, 1, false);
    await_event(node, fd, FIPS_EVENT_LAN_CHANGED);
    await_event(node, fd, FIPS_EVENT_LAN_CHANGED); /* TTL deadline, no packets */
    assert(fips_node_lan_snapshot(node, &snap) == 0 && snap.generation == 5 && !snap.node_count);

    inject_advert(&f, npub, 120, false);
    await_event(node, fd, FIPS_EVENT_LAN_CHANGED);
    uint64_t removed_generation = 7;
#if defined(_WIN32)
    /* An unchanged address list with a replacement Winsock zone must
     * invalidate the old cache entry, then accept IPv6 in the new zone. */
    atomic_store(&f.zone, IPV6_INDEX + 1);
    assert(go_channel_try_send(wake, &f) == 0);
    await_event(node, fd, FIPS_EVENT_LAN_CHANGED);
    assert(fips_node_lan_snapshot(node, &snap) == 0 && snap.generation == 7 && !snap.node_count);
    f.rx_zone = IPV6_INDEX + 1;
    inject_advert(&f, npub, 120, false);
    await_event(node, fd, FIPS_EVENT_LAN_CHANGED);
    assert(fips_node_lan_snapshot(node, &snap) == 0 && snap.generation == 8 && snap.node_count == 1);
    assert(snap.nodes[0].endpoint_count == 1 && snap.nodes[0].endpoints[0].scope_id == IPV6_INDEX + 1);
    removed_generation = 9;
#endif
    atomic_store(&f.up, false);
    assert(go_channel_try_send(wake, &f) == 0);
    await_event(node, fd, FIPS_EVENT_LAN_CHANGED);
    assert(fips_node_lan_snapshot(node, &snap) == 0 && snap.generation == removed_generation && !snap.node_count);
    fips_peer_status peer;
    assert(fips_node_peer_status(node, npub, &peer) == 0 && !peer.configured && !peer.link_up && !peer.session_up);

    assert(fips_node_stop(node, FIPS_NODE_STOP_GRACEFUL) == 0);
    await_event(node, fd, FIPS_EVENT_STOPPED);
    assert(fips_node_lan_snapshot(node, &snap) == ENETDOWN && snap.generation == removed_generation);
    fips_node_destroy(node);
    assert(f.closed && before.generation == 1 && ep->port == 3390 && !strcmp(before.nodes[0].npub, npub));
    go_channel_unref(wake);
    go_channel_unref(ticks);
    go_channel_unref(f.query_sent);
    return 0;
}
