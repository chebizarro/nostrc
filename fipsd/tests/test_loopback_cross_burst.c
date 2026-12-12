/* Regression for nostrc-gptnw: two nodes burst application datagrams at each
 * other at once over the loopback transport, with node mailboxes small enough
 * that both transport-event channels are full for most of the run. A
 * loopback send used to park the sending node's dispatcher on the
 * destination node's full channel; with both dispatchers sending, each
 * parked on the other's channel and neither ever read its own again, so
 * both bursts stopped for good. Sends now join the endpoint's own backlog
 * and its delivery fiber does the waiting.
 *
 * Both bursts must arrive whole, each datagram exactly once (the originating
 * path is lossless: senders park in send_wait, never drop), and each
 * endpoint must have found its peer's channel full at least once, so the
 * deadlock's precondition really held. Progress is observed through the
 * burst threads and DATAGRAM notices with bounded waits; a stuck burst fails
 * at NT_WAIT_MS instead of hanging. No sleeps, no timing assertions. */
#define _POSIX_C_SOURCE 200809L
#include "node_test.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>

#define BURST 4000u
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

typedef struct burst {
    const char *name;
    test_node *from, *to;
    GoChannel *cancel, *finished;
    _Atomic uint32_t sent;
    uint8_t seen[BURST / 8 + 1]; /* at the receiver, by sequence number */
    uint32_t received, duplicates, bad;
} burst;

static void *blast(void *arg)
{
    burst *b = arg;
    for (uint32_t seq = 0; seq < BURST; ++seq) {
        uint8_t payload[32] = {0};
        memcpy(payload, &seq, sizeof seq);
        memcpy(payload + sizeof seq, b->name, 1);
        if (fipsd_node_handlers_send_wait(b->from->h, &b->to->identity.node_addr, 7000, 7001,
                                          payload, sizeof payload, b->cancel) != 0) break;
        atomic_fetch_add(&b->sent, 1);
    }
    CHECK(go_channel_try_send(b->finished, b) == 0);
    return NULL;
}
/* Every DATAGRAM of the burst at its receiver, each sequence number once. */
static void collect(burst *b)
{
    GoChannel *notices = fipsd_node_handlers_notices(b->to->h);
    while (b->received < BURST) {
        void *value = NULL;
        GoSelectCase cases[] = {{GO_SELECT_RECEIVE, notices, NULL, &value}};
        GoSelectResult r = go_select_timeout(cases, 1, NT_WAIT_MS);
        if (r.selected_case != 0 || !value) {
            fprintf(stderr, "%s burst: received %u of %u (sent %u, duplicates %u, bad %u) before the wait ran out\n",
                    b->name, b->received, BURST, atomic_load(&b->sent), b->duplicates, b->bad);
            CHECK(!"burst incomplete");
        }
        fipsd_node_notice *e = value;
        if (e->kind == FIPSD_NOTICE_DATAGRAM && e->dst_port == 7001) {
            uint32_t seq = UINT32_MAX;
            if (e->len == 32 && e->payload[sizeof seq] == (uint8_t)b->name[0]) memcpy(&seq, e->payload, sizeof seq);
            if (seq >= BURST || memcmp(e->peer.bytes, b->from->identity.node_addr.bytes, 16)) ++b->bad;
            else if (b->seen[seq / 8] & (1u << (seq % 8))) ++b->duplicates;
            else { b->seen[seq / 8] |= (uint8_t)(1u << (seq % 8)); ++b->received; }
        }
        fipsd_node_notice_free(e);
    }
}
static void small_mailboxes(fipsd_node_options *o) { o->queue_capacity = 4; }

int main(void)
{
    const char *ya = "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111'}, control: {enabled: false}}";
    const char *yb = "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222'}, control: {enabled: false}}";
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.workers = 2; rc.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&rc); CHECK(rt);
    fipsd_loopback_network *net = fipsd_loopback_network_create(); CHECK(net);
    fipsd_node_handlers_config hc; fipsd_node_handlers_config_default(&hc);
    hc.peer_capacity = hc.tree_peer_capacity = hc.session_capacity = 4; hc.cache_entries = 32;
    hc.notice_capacity = 4 * BURST; hc.tick_ms = 200;
    test_node a, b;
    CHECK(nt_init_with_options(&a, net, "A", "loop:a", ya, &hc, 1, small_mailboxes));
    CHECK(nt_init_with_options(&b, net, "B", "loop:b", yb, &hc, 1, small_mailboxes));
    CHECK(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0);
    CHECK(fipsd_runtime_register(rt, fipsd_node_subsystem(b.node)) == 0);
    CHECK(fipsd_runtime_start(rt) == 0); nt_identity(&a); nt_identity(&b);

    CHECK(fipsd_node_handlers_connect(a.h, &b.identity, (fips_transport_id){1}, b.addr) == 0);
    fipsd_node_notice *e = nt_await(&a, FIPSD_NOTICE_LINK_UP, &b.identity.node_addr, NT_WAIT_MS); CHECK(e); free(e);
    e = nt_await(&b, FIPSD_NOTICE_LINK_UP, &a.identity.node_addr, NT_WAIT_MS); CHECK(e); free(e);
    e = nt_await(&a, FIPSD_NOTICE_FILTER_ACCEPTED, &b.identity.node_addr, NT_WAIT_MS); CHECK(e); free(e);
    e = nt_await(&b, FIPSD_NOTICE_FILTER_ACCEPTED, &a.identity.node_addr, NT_WAIT_MS); CHECK(e); free(e);
    /* Sessions both ways before the bursts, so neither waits on setup. */
    static const uint8_t hello[] = "hello";
    CHECK(fipsd_node_handlers_send(a.h, &b.identity.node_addr, 1, 2, hello, sizeof hello) == 0);
    e = nt_await(&b, FIPSD_NOTICE_DATAGRAM, &a.identity.node_addr, NT_WAIT_MS); CHECK(e); fipsd_node_notice_free(e);
    CHECK(fipsd_node_handlers_send(b.h, &a.identity.node_addr, 1, 2, hello, sizeof hello) == 0);
    e = nt_await(&a, FIPSD_NOTICE_DATAGRAM, &b.identity.node_addr, NT_WAIT_MS); CHECK(e); fipsd_node_notice_free(e);
    const uint64_t parked_a = fipsd_loopback_transport_parked(a.transport);
    const uint64_t parked_b = fipsd_loopback_transport_parked(b.transport);

    GoChannel *cancel = go_channel_create(1), *finished = go_channel_create(2); CHECK(cancel && finished);
    static burst ab, ba;
    ab = (burst){.name = "A>B", .from = &a, .to = &b, .cancel = cancel, .finished = finished};
    ba = (burst){.name = "B>A", .from = &b, .to = &a, .cancel = cancel, .finished = finished};
    pthread_t ta, tb;
    CHECK(pthread_create(&ta, NULL, blast, &ab) == 0);
    CHECK(pthread_create(&tb, NULL, blast, &ba) == 0);
    for (int done = 0; done < 2; ++done) {
        void *value = NULL;
        GoSelectCase cases[] = {{GO_SELECT_RECEIVE, finished, NULL, &value}};
        GoSelectResult r = go_select_timeout(cases, 1, NT_WAIT_MS);
        if (r.selected_case != 0) {
            fprintf(stderr, "bursts stalled: A>B sent %u, B>A sent %u of %u; loopback parked deliveries A %llu, B %llu\n",
                    atomic_load(&ab.sent), atomic_load(&ba.sent), BURST,
                    (unsigned long long)fipsd_loopback_transport_parked(a.transport),
                    (unsigned long long)fipsd_loopback_transport_parked(b.transport));
            CHECK(!"bursts stalled: both dispatchers stopped taking datagrams");
        }
    }
    CHECK(pthread_join(ta, NULL) == 0 && pthread_join(tb, NULL) == 0);
    CHECK(atomic_load(&ab.sent) == BURST && atomic_load(&ba.sent) == BURST);
    collect(&ab); collect(&ba);
    CHECK(ab.duplicates == 0 && ab.bad == 0 && ba.duplicates == 0 && ba.bad == 0);
    const uint64_t pa = fipsd_loopback_transport_parked(a.transport) - parked_a;
    const uint64_t pb = fipsd_loopback_transport_parked(b.transport) - parked_b;
    printf("cross burst: %u datagrams each way, each exactly once; deliveries that found the peer's mailbox full: "
           "A %llu, B %llu\n", BURST, (unsigned long long)pa, (unsigned long long)pb);
    CHECK(pa > 0 && pb > 0);

    fipsd_runtime_shutdown(rt); CHECK(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    nt_drain(&a); nt_drain(&b); nt_print_trace("loopback cross burst");
    fipsd_runtime_destroy(rt); nt_destroy(&a); nt_destroy(&b); fipsd_loopback_network_destroy(net);
    go_channel_unref(cancel); go_channel_unref(finished);
    return 0;
}
