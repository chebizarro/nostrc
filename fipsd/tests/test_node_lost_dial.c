/* A dial reaped beside its peer's live link (nostrc-hllw3, upstream
 * 6e44e88b handlers/timeout.rs reap_leg and hold_lost_dial). Two in-process
 * nodes on real UDP sockets with multipath enabled. A dials B at a bound
 * socket nobody reads, so its leg stays unanswered; B then dials A, and the
 * link comes up while A's leg is still pending (the late leg of a crossing).
 * At the leg's handshake deadline it is reaped and, as upstream, its address
 * stays with B's path machine as a candidate by the dial's origin: a
 * connect request for an addressed dial, the mDNS feed for an advert's, none
 * for a neighbour's key claim. The host is not told HANDSHAKE_FAILED for a
 * peer it holds; a dial with no link beside it still is. Every wait is a
 * notice or a published snapshot; nothing sleeps. */
#include "node_test.h"
#include "transport/transport.h"
#include "node/handlers/internal.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <unistd.h>

static const char *yaml_a =
    "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true}, control: {enabled: false}}";
static const char *yaml_b =
    "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222', persistent: true}, control: {enabled: false}}";

/* A loopback UDP address that receives and never answers. */
static int black_hole(fipsd_transport *t, fips_transport_addr *out)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0); assert(fd >= 0);
    struct sockaddr_in sa; memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof sa;
    assert(bind(fd, (struct sockaddr *)&sa, sizeof sa) == 0 && getsockname(fd, (struct sockaddr *)&sa, &len) == 0);
    char text[32]; snprintf(text, sizeof text, "127.0.0.1:%u", (unsigned)ntohs(sa.sin_port));
    assert(fipsd_transport_parse_address(t, text, out) == FIPS_OK);
    return fd;
}
static void links_up(test_node *a, test_node *b)
{
    fipsd_node_notice *e = nt_await(a, FIPSD_NOTICE_LINK_UP, &b->identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    e = nt_await(b, FIPSD_NOTICE_LINK_UP, &a->identity.node_addr, NT_WAIT_MS); assert(e); free(e);
}
static void links_down(test_node *a, test_node *b)
{
    fipsd_node_notice *e = nt_await(a, FIPSD_NOTICE_LINK_DOWN, &b->identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    e = nt_await(b, FIPSD_NOTICE_LINK_DOWN, &a->identity.node_addr, NT_WAIT_MS); assert(e); free(e);
}
static size_t legs_of(test_node *n)
{
    assert(nt_barrier(n, nt_ms() + NT_WAIT_MS));
    GoRefPtr ref = nt_snapshot(n); assert(ref.ptr);
    size_t legs = ((const fipsd_control_snapshot *)ref.ptr)->connections_count;
    go_refptr_release(&ref);
    return legs;
}
/* Count the HANDSHAKE_FAILED notices for `peer` queued at n, spending every
 * queued notice. Run after a barrier: a notice the reap published is queued. */
static unsigned handshake_failed_for(test_node *n, const fips_node_addr *peer)
{
    unsigned count = 0;
    void *value;
    while (go_channel_try_receive(fipsd_node_handlers_notices(n->h), &value) == 0) {
        fipsd_node_notice *e = value;
        nt_record(n, e);
        count += e->kind == FIPSD_NOTICE_HANDSHAKE_FAILED && !memcmp(e->peer.bytes, peer->bytes, 16);
        free(e);
    }
    return count;
}
/* What the holder's dispatcher holds for (peer, at): read in the control
 * hook, on the dispatcher, during a barrier; the barrier's reply orders it
 * before the test reads it. */
static struct {
    handlers *node; fips_node_addr peer; fips_transport_addr at;
    bool held, path_live, found; fips_path_sources sources;
} seen;
static atomic_bool read_done;
static void read_candidate(void *unused, handlers *h, const char *name)
{
    (void)unused;
    if (h != seen.node || strcmp(name, "path_show") || atomic_load(&read_done)) return;
    peer_rec *rec = hs_rec_find(h, &seen.peer);
    seen.held = rec != NULL; seen.path_live = rec && rec->path_live;
    size_t slot = seen.path_live ? fips_path_candidates_find(&rec->path->table, (fips_transport_id){1}, &seen.at) : FIPS_PATH_NONE;
    seen.found = slot != FIPS_PATH_NONE;
    seen.sources = seen.found ? rec->path->table.slots[slot].sources : 0;
    atomic_store(&read_done, true);
}
static void read_at(test_node *holder, const test_node *peer, const fips_transport_addr *at)
{
    seen.node = (handlers *)holder->h; seen.peer = peer->identity.node_addr; seen.at = *at;
    atomic_store(&read_done, false);
    fipsd_test_control_hook = read_candidate;
    assert(nt_barrier(holder, nt_ms() + NT_WAIT_MS));
    fipsd_test_control_hook = NULL;
    assert(atomic_load(&read_done));
}
int main(void)
{
    (void)fipsd_test_tmpdir(NULL);
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg); rcfg.workers = 2; rcfg.handle_signals = false; rcfg.grace_ms = 20000;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    fipsd_node_handlers_config hcfg; fipsd_node_handlers_config_default(&hcfg);
    hcfg.peer_capacity = 4; hcfg.tree_peer_capacity = 4; hcfg.session_capacity = 4; hcfg.cache_entries = 64;
    hcfg.notice_capacity = 256; hcfg.tick_ms = 200; hcfg.tree_announce_min_interval_ms = 100; hcfg.bloom_debounce_ms = 100;
    hcfg.link_dead_timeout_ms = 30000; hcfg.path_enabled = true;
    /* The reaped leg's deadline. B's dial must link inside it, which each
     * round asserts (the leg is still pending beside the link). */
    hcfg.timing.handshake_timeout_ms = 4000;
    test_node a, b;
    assert(nt_init(&a, NULL, "A", NULL, yaml_a, &hcfg, 1) && nt_init(&b, NULL, "B", NULL, yaml_b, &hcfg, 1));
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0);
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(b.node)) == 0);
    nt_watch_publications();
    assert(fipsd_runtime_start(rt) == 0);
    for (test_node *n = &a; n; n = n == &a ? &b : NULL) {
        void *value = NULL;
        GoSelectCase bound = {GO_SELECT_RECEIVE, nt_socket_bound(n->transport), NULL, &value};
        GoSelectResult result = go_select_timeout(&bound, 1, NT_WAIT_MS);
        assert(result.selected_case == 0 && value);
        assert(nt_socket_address(n->transport, &n->udp_addr));
    }
    nt_identity(&a); nt_identity(&b);
    fips_transport_addr hole;
    int hole_fd = black_hole(a.transport, &hole);
    test_node *root = memcmp(a.identity.node_addr.bytes, b.identity.node_addr.bytes, 16) < 0 ? &a : &b;
    size_t one = 1, none = 0;
    static const struct { fipsd_dial_origin origin; const char *name; bool held; fips_path_source source; } rounds[] = {
        {FIPSD_DIAL_ADDRESSED, "addressed", true, FIPS_PATH_Request},
        {FIPSD_DIAL_MDNS_ADVERT, "mDNS advert", true, FIPS_PATH_Discovery},
        {FIPSD_DIAL_NEIGHBOUR_CLAIM, "neighbour claim", false, FIPS_PATH_Request},
    };
    for (size_t r = 0; r < sizeof rounds / sizeof rounds[0]; ++r) {
        assert(fipsd_node_handlers_connect_from(a.h, &b.identity, (fips_transport_id){1}, &hole, rounds[r].origin) == 0);
        assert(nt_await_converged(&a, nt_leg_count, &one, nt_ms() + NT_WAIT_MS));
        assert(fipsd_node_handlers_connect(b.h, &a.identity, (fips_transport_id){1}, a.addr) == 0);
        links_up(&a, &b);
        for (test_node *n = &a; n; n = n == &a ? &b : NULL) {
            nt_pair_state want = {.root = root, .is_root = n == root};
            assert(nt_await_converged(n, nt_pair_converged, &want, nt_ms() + NT_WAIT_MS));
        }
        /* The link came up before the leg's deadline: the leg is beside it. */
        assert(legs_of(&a) == 1 && legs_of(&b) == 0);
        read_at(&a, &b, &hole);
        assert(seen.held && seen.path_live && !seen.found);
        uint64_t started = nt_ms();
        assert(nt_await_converged(&a, nt_leg_count, &none, nt_ms() + NT_WAIT_MS));
        read_at(&a, &b, &hole);
        assert(seen.held && seen.path_live);
        assert(seen.found == rounds[r].held);
        assert(!seen.found || fips_path_sources_has(seen.sources, rounds[r].source));
        assert(handshake_failed_for(&a, &b.identity.node_addr) == 0);
        printf("lost dial (%s): reaped beside the live link after %llu ms; address %s\n", rounds[r].name,
               (unsigned long long)(nt_ms() - started), seen.found ? "held as a path candidate" : "not held");
        assert(fipsd_node_handlers_disconnect(a.h, &b.identity.node_addr) == 0);
        links_down(&a, &b);
        nt_drain(&a); nt_drain(&b);
    }
    /* With no link beside it, the reaped dial is the peer's failure. */
    assert(fipsd_node_handlers_connect(a.h, &b.identity, (fips_transport_id){1}, &hole) == 0);
    fipsd_node_notice *e = nt_await(&a, FIPSD_NOTICE_HANDSHAKE_FAILED, &b.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    read_at(&a, &b, &hole);
    assert(!seen.held);

    fipsd_runtime_shutdown(rt);
    assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    nt_drain(&a); nt_drain(&b);
    nt_print_trace("dials reaped beside a live link");
    nt_unwatch_publications();
    fipsd_runtime_destroy(rt);
    nt_destroy(&a); nt_destroy(&b);
    close(hole_fd);
    puts("lost dials: an addressed and an mDNS dial reaped beside a live link held as path candidates, a claim not; "
         "no HANDSHAKE_FAILED for a linked peer: ok");
    return 0;
}
