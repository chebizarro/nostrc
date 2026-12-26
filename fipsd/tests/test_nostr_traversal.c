#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "nostr/stun.h"
#include "nostr/events.h"
#include "log.h"
#include "nostr/traversal_machine.h"
#include "nostr/runtime.h"
#include "nostr/traversal_io.h"
#include "host_os.h"
#include "nostr_relay_fixture.h"
#include "stun_fixture.h"
#include "test_tmpdir.h"
#include "transport/stats_common.h"
#include <select.h>
#include <sodium.h>
#include <assert.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void *receive_at(GoChannel *c, const char *caller, unsigned line)
{
    void *p = NULL; GoSelectCase cs = {.op = GO_SELECT_RECEIVE, .chan = c, .recv_buf = &p};
    GoSelectResult r = go_select_timeout(&cs, 1, 20000);
    if (r.selected_case != 0 || !p)
        fprintf(stderr, "channel receive failed at %s:%u (selected=%d, value=%p)\n", caller, line, r.selected_case, p);
    assert(r.selected_case == 0 && p); return p;
}
#define receive(c) receive_at((c), __func__, __LINE__)
static fips_transport_addr addr(const char *s)
{ fips_transport_addr a; assert(fips_transport_addr_from_string(s, strlen(s), &a) == FIPS_OK); return a; }
static void codecs(void)
{
    static const uint8_t id[12] = {1,2,3,4,5,6,7,8,9,10,11,12};
    static const uint8_t request[20] = {0,1,0,0,0x21,0x12,0xa4,0x42,1,2,3,4,5,6,7,8,9,10,11,12};
    uint8_t out[20]; fipsd_stun_request(id, out); assert(!memcmp(out, request, 20));
    /* Upstream tests/stun.rs: 192.0.2.1:1234, XOR-MAPPED, fixed txn. */
    uint8_t response[48] = {1,1,0,12,0x21,0x12,0xa4,0x42,1,2,3,4,5,6,7,8,9,10,11,12,
        0,0x20,0,8,0,1,0x25,0xc0,0xe1,0x12,0xa6,0x43};
    fips_transport_addr mapped, want = addr("192.0.2.1:1234");
    assert(fipsd_stun_response(response, 32, id, &mapped) && fips_transport_addr_equal(&mapped, &want));
    for (size_t n = 0; n < 32; ++n) assert(!fipsd_stun_response(response, n, id, &mapped));
    response[8] ^= 1; assert(!fipsd_stun_response(response, 32, id, &mapped)); response[8] ^= 1;
    response[3] = 8; assert(!fipsd_stun_response(response, 32, id, &mapped)); response[3] = 12;
    response[23] = 255; assert(!fipsd_stun_response(response, 32, id, &mapped)); response[23] = 8;
    /* Unknown padded attribute before mapped address. */
    memmove(response + 28, response + 20, 12); memset(response + 20, 0, 8);
    response[21] = 0xff; response[23] = 1; response[24] = 7; response[3] = 20;
    assert(fipsd_stun_response(response, 40, id, &mapped) && fips_transport_addr_equal(&mapped, &want));
    static const uint8_t ipv6[44] = {1,1,0,24,0x21,0x12,0xa4,0x42,1,2,3,4,5,6,7,8,9,10,11,12,
        0,0x20,0,20,0,2,0x25,0xc0,0x01,0x13,0xa9,0xfa,1,2,3,4,5,6,7,8,9,10,11,13};
    want = addr("[2001:db8::1]:1234");
    assert(fipsd_stun_response(ipv6, sizeof ipv6, id, &mapped) && fips_transport_addr_equal(&mapped, &want));
    memcpy(response, ipv6, sizeof ipv6); response[21] = 1; response[26] = 4; response[27] = 0xd2;
    memset(response + 28, 0, 16); response[28] = 0x20; response[29] = 1; response[30] = 0xd; response[31] = 0xb8; response[43] = 1;
    assert(fipsd_stun_response(response, 44, id, &mapped) && fips_transport_addr_equal(&mapped, &want));
    assert(fipsd_stun_server("stun:[::1]:3478", &mapped));
    assert(!fipsd_stun_server("stun:example:65536", &mapped)); assert(!fipsd_stun_server("stun::0", &mapped));
    uint8_t punch[24]; fipsd_punch_packet parsed;
    fipsd_punch_build(false, 42, "session-classify-vectors", punch);
    /* SHA-256 first 16 bytes independently fixed below, not a round-trip oracle. */
    static const uint8_t hash[16] = {0x85,0xad,0x23,0x1f,0x2c,0xff,0x7f,0x8b,0xe0,0xe1,0x7f,0x4f,0x7c,0x6c,0xfc,0x53};
    assert(!memcmp(punch, "NPTC\0\0\0\x2a", 8) && !memcmp(punch + 8, hash, 16));
    assert(fipsd_punch_parse(punch, sizeof punch, &parsed) && !parsed.ack && parsed.sequence == 42);
    assert(!fipsd_punch_parse(punch, 23, &parsed));
    fipsd_punch_build(true, 3, "session-classify-vectors", punch);
    assert(fipsd_punch_parse(punch, 24, &parsed) && parsed.ack && parsed.sequence == 3);
    assert(fipsd_udp_classify(NULL, punch, 24) == FIPSD_UDP_DISCARD);
    assert(fipsd_udp_classify(NULL, (const uint8_t *)"NPTC", 4) == FIPSD_UDP_DISCARD);
    uint8_t fmp[24] = {0x10}; assert(fipsd_udp_classify(NULL, fmp, sizeof fmp) == FIPSD_UDP_FMP);
    fipsd_stun s; want = addr("127.0.0.1:3478"); fipsd_stun_begin(&s, &want, id, 100, 2000);
    assert(fipsd_stun_tick(&s, 100) == FIPSD_STUN_SEND && fipsd_stun_deadline(&s) == 600);
    assert(fipsd_stun_tick(&s, 599) == FIPSD_STUN_WAIT && fipsd_stun_tick(&s, 600) == FIPSD_STUN_SEND);
    assert(fipsd_stun_tick(&s, 1600) == FIPSD_STUN_SEND && fipsd_stun_deadline(&s) == 2100);
    assert(fipsd_stun_tick(&s, 2100) == FIPSD_STUN_FAILED);
    puts("STUN IPv4/IPv6 MAPPED/XOR, truncation/txn/length/padding; NPTC/NPTA and FMP vectors: OK");
}
static void same_nat_targets(void)
{
    const fips_transport_addr bound = addr("0.0.0.0:33100"), routed = addr("10.7.2.4:33200");
    const fips_transport_addr reflexive = addr("192.0.2.11:43200");
    const fipsd_traversal_prefix prefix = {.family = AF_INET, .ip = {10,7,1,4}, .mask = {255,255,255,0}};
    fipsd_nostr_traversal local = {.has_reflexive = true, .reflexive = {"udp", "192.0.2.11", 43100},
        .local_count = 1, .local = {{"udp", "10.7.1.4", 33100}}};
    fipsd_nostr_traversal remote = {.has_reflexive = true, .reflexive = {"udp", "192.0.2.11", 43200},
        .local_count = 6, .local = {{"udp", "10.7.2.2", 1023}, {"udp", "10.7.2.4", 33200},
            {"udp", "10.7.2.5", 33201}, {"udp", "169.254.1.2", 33200},
            {"udp", "127.0.0.1", 33200}, {"udp", "10.7.2.4", 33200}}};
    fips_transport_addr out[FIPSD_TRAVERSAL_TARGET_MAX];
    size_t routed_index;
    assert(fipsd_traversal_targets(&bound, false, &prefix, 1, &local, &remote, true, out, &routed_index) == 2);
    assert(routed_index == 0);
    assert(fips_transport_addr_equal(&out[0], &routed) && fips_transport_addr_equal(&out[1], &reflexive));
    const fips_transport_addr moved_private = addr("10.7.2.4:33201"), moved_reflexive = addr("192.0.2.11:43201");
    assert(fipsd_traversal_source_rank(out, 2, routed_index, &routed) == 2);
    assert(fipsd_traversal_source_rank(out, 2, routed_index, &moved_private) == 0);
    assert(fipsd_traversal_source_rank(out, 2, routed_index, &moved_reflexive) == 1);
    uint64_t next = 0;
    assert(fipsd_traversal_routed_send_due(&next, 0));
    assert(!fipsd_traversal_routed_send_due(&next, 0));
    assert(!fipsd_traversal_routed_send_due(&next, 199));
    assert(fipsd_traversal_routed_send_due(&next, 200));
    assert(fipsd_traversal_targets(&bound, false, &prefix, 1, &local, &remote, false, out, &routed_index) == 1);
    assert(fips_transport_addr_equal(&out[0], &reflexive));
    local.local_count = 0; /* no opt-in local candidates */
    assert(fipsd_traversal_targets(&bound, false, &prefix, 1, &local, &remote, true, out, &routed_index) == 1);
    local.local_count = 1;
    strcpy(local.reflexive.ip, "192.0.2.12");
    assert(fipsd_traversal_targets(&bound, false, &prefix, 1, &local, &remote, true, out, &routed_index) == 1);
    local.has_reflexive = false;
    assert(fipsd_traversal_targets(&bound, false, &prefix, 1, &local, &remote, true, out, &routed_index) == 1);
    local.has_reflexive = true;
    strcpy(local.reflexive.ip, "10.7.2.4");
    strcpy(remote.reflexive.ip, "10.7.2.4");
    assert(fipsd_traversal_targets(&bound, false, &prefix, 1, &local, &remote, true, out, &routed_index) == 0);
    puts("shared public IPv4: exact admitted peer's routed private candidate, no unplanned targets: OK");
}

static void states(void)
{
    fipsd_tr_config c; fipsd_tr_config_default(&c);
    struct row { fipsd_tr_state from; fipsd_tr_input in; uint64_t at; fipsd_tr_state to; unsigned effects; } rows[] = {
        {FIPSD_TR_IDLE,{.event=FIPSD_TR_OFFER,.initiator=true},0,FIPSD_TR_ANSWER,FIPSD_TR_SEND_OFFER},
        {FIPSD_TR_IDLE,{.event=FIPSD_TR_OFFER},0,FIPSD_TR_PUNCHING,FIPSD_TR_SEND_ANSWER},
        {FIPSD_TR_ANSWER,{.event=FIPSD_TR_ANSWERED,.accepted=true},0,FIPSD_TR_PUNCHING,0},
        {FIPSD_TR_ANSWER,{.event=FIPSD_TR_ANSWERED},0,FIPSD_TR_COOLDOWN,FIPSD_TR_FAILED|FIPSD_TR_FINISHED},
        {FIPSD_TR_ANSWER,{.event=FIPSD_TR_TIMEOUT},100,FIPSD_TR_COOLDOWN,FIPSD_TR_FAILED|FIPSD_TR_FINISHED},
        {FIPSD_TR_PUNCHING,{.event=FIPSD_TR_PUNCH,.rank=2,.probe=true},0,FIPSD_TR_ESTABLISHED,FIPSD_TR_HANDOFF|FIPSD_TR_SEND_ACK},
        {FIPSD_TR_SETTLING,{.event=FIPSD_TR_PUNCH,.rank=2},0,FIPSD_TR_ESTABLISHED,FIPSD_TR_HANDOFF},
        {FIPSD_TR_PUNCHING,{.event=FIPSD_TR_PUNCH,.rank=1,.probe=true},0,FIPSD_TR_SETTLING,FIPSD_TR_SEND_ACK},
        {FIPSD_TR_SETTLING,{.event=FIPSD_TR_PUNCH,.rank=1},0,FIPSD_TR_SETTLING,0},
        {FIPSD_TR_ESTABLISHED,{.event=FIPSD_TR_PUNCH,.rank=2,.probe=true},0,FIPSD_TR_ESTABLISHED,FIPSD_TR_SEND_ACK},
        {FIPSD_TR_SETTLING,{.event=FIPSD_TR_TIMEOUT},50,FIPSD_TR_ESTABLISHED,FIPSD_TR_HANDOFF},
        {FIPSD_TR_PUNCHING,{.event=FIPSD_TR_TIMEOUT},100,FIPSD_TR_COOLDOWN,FIPSD_TR_FAILED|FIPSD_TR_FINISHED},
        {FIPSD_TR_PUNCHING,{.event=FIPSD_TR_TIMEOUT},10,FIPSD_TR_PUNCHING,FIPSD_TR_SEND_PUNCH},
        {FIPSD_TR_SETTLING,{.event=FIPSD_TR_TIMEOUT},10,FIPSD_TR_SETTLING,FIPSD_TR_SEND_PUNCH},
        {FIPSD_TR_ESTABLISHED,{.event=FIPSD_TR_TIMEOUT},100,FIPSD_TR_IDLE,FIPSD_TR_FINISHED},
        {FIPSD_TR_COOLDOWN,{.event=FIPSD_TR_TIMEOUT},100,FIPSD_TR_IDLE,FIPSD_TR_RETRY},
        {FIPSD_TR_PUNCHING,{.event=FIPSD_TR_ANSWERED},0,FIPSD_TR_COOLDOWN,FIPSD_TR_FAILED|FIPSD_TR_FINISHED},
        {FIPSD_TR_SETTLING,{.event=FIPSD_TR_ANSWERED},0,FIPSD_TR_COOLDOWN,FIPSD_TR_FAILED|FIPSD_TR_FINISHED}
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; ++i) {
        fipsd_tr_machine m; fipsd_tr_init(&m, &c); m.state = rows[i].from; m.initiator = true;
        m.deadline = 100; m.next_punch = 10; m.send_until = 100; m.settle_at = 50;
        unsigned a = fipsd_tr_step(&m, rows[i].in, rows[i].at); assert(a == rows[i].effects && m.state == rows[i].to);
    }
    /* Every state/event pair is defined: unlisted inputs are inert. */
    for (int state = 0; state < FIPSD_TR_STATES; ++state) for (int event = 0; event < FIPSD_TR_EVENTS; ++event) {
        fipsd_tr_machine m; fipsd_tr_init(&m, &c); m.state = (fipsd_tr_state)state;
        m.deadline = 100; m.next_punch = 10; m.send_until = 100; m.settle_at = 50;
        unsigned a = fipsd_tr_step(&m, (fipsd_tr_input){.event=(fipsd_tr_event)event}, 0);
        if (event == FIPSD_TR_CANCEL && state != FIPSD_TR_CANCELLED) assert(m.state == FIPSD_TR_CANCELLED && a == FIPSD_TR_FINISHED);
        else if (!(state == FIPSD_TR_IDLE && event == FIPSD_TR_OFFER) &&
            !((state == FIPSD_TR_ANSWER || state == FIPSD_TR_PUNCHING || state == FIPSD_TR_SETTLING) && event == FIPSD_TR_ANSWERED)) assert(!a && m.state == (fipsd_tr_state)state);
    }
    fipsd_tr_machine m; fipsd_tr_init(&m, &c);
    for (unsigned i = 0; i < 5; ++i) {
        uint64_t now = i * UINT64_C(2000000);
        assert(fipsd_tr_step(&m,(fipsd_tr_input){.event=FIPSD_TR_OFFER,.initiator=true},now)==FIPSD_TR_SEND_OFFER);
        (void)fipsd_tr_step(&m,(fipsd_tr_input){.event=FIPSD_TR_TIMEOUT},now+c.answer_ms);
        uint64_t wait = i == 4 ? c.cooldown_ms : c.retry_ms << i;
        assert(m.deadline == now+c.answer_ms+wait);
        assert(!fipsd_tr_step(&m,(fipsd_tr_input){.event=FIPSD_TR_TIMEOUT},m.deadline-1));
        assert(fipsd_tr_step(&m,(fipsd_tr_input){.event=FIPSD_TR_TIMEOUT},m.deadline)==FIPSD_TR_RETRY);
    }
    m.state = FIPSD_TR_COOLDOWN; m.attempts = 6;
    assert(!fipsd_tr_step(&m,(fipsd_tr_input){.event=FIPSD_TR_TIMEOUT},m.deadline));
    /* Repair results may follow a valid answer that consumed the actor's
     * reservation. They are nonfatal after punching begins, unlike rejection. */
    fipsd_tr_init(&m, &c);
    (void)fipsd_tr_step(&m, (fipsd_tr_input){.event=FIPSD_TR_OFFER,.initiator=true}, 0);
    (void)fipsd_tr_step(&m, (fipsd_tr_input){.event=FIPSD_TR_ANSWERED,.accepted=true}, 1);
    assert(!fipsd_tr_step(&m, (fipsd_tr_input){.event=FIPSD_TR_ANSWERED,.repair=true}, 2));
    assert(m.state == FIPSD_TR_PUNCHING);
    (void)fipsd_tr_step(&m, (fipsd_tr_input){.event=FIPSD_TR_PUNCH,.rank=1}, 3);
    assert(!fipsd_tr_step(&m, (fipsd_tr_input){.event=FIPSD_TR_ANSWERED,.repair=true}, 4));
    assert(m.state == FIPSD_TR_SETTLING);
    fipsd_tr_init(&m, &c);
    (void)fipsd_tr_step(&m, (fipsd_tr_input){.event=FIPSD_TR_OFFER,.initiator=true}, 0);
    assert(fipsd_tr_step(&m, (fipsd_tr_input){.event=FIPSD_TR_ANSWERED,.repair=true}, 1) ==
        (FIPSD_TR_FAILED | FIPSD_TR_FINISHED));
    assert(m.state == FIPSD_TR_COOLDOWN);
    /* Jump over the last punch send opportunity without expiring the attempt. */
    for (int state = FIPSD_TR_PUNCHING; state <= FIPSD_TR_SETTLING; ++state) {
        fipsd_tr_init(&m, &c); m.state = (fipsd_tr_state)state;
        m.next_punch = 10; m.send_until = 20; m.deadline = 100; m.settle_at = 80;
        assert(!fipsd_tr_step(&m, (fipsd_tr_input){.event=FIPSD_TR_TIMEOUT}, 30));
        assert(m.next_punch == UINT64_MAX);
        assert(fipsd_tr_deadline(&m) == (state == FIPSD_TR_PUNCHING ? 100u : 80u));
    }
    uint8_t a[16] = {1}, b[16] = {2}; assert(fipsd_tr_suppress(a,b,true)); assert(!fipsd_tr_suppress(a,b,false)); assert(!fipsd_tr_suppress(b,a,true));
    puts("all traversal rows, inert inputs, cancellation, remapped settle, bounded retry and 5-failure/1800s cooldown: OK");
}

typedef struct {
    fipsd_nostr_node_driver driver; /* callbacks' user is this first member */
    GoChannel *live, *published, *advertised, *cached, *fetched, *dialed;
    bool (*dial)(void *, const char *, const fipsd_nostr_advert *, bool); /* the production driver's */
    fipsd_config *config; GoSwap *configs; fipsd_node *node; fipsd_node_handlers *handlers;
    fipsd_transport *udp; fipsd_nostr_runtime *relay; fipsd_netmon_source netmon;
} node;
static fipsd_network_snapshot *network(void *arg)
{ (void)arg; fipsd_network_snapshot *s = calloc(1,sizeof *s); assert(s); return s; }
static void live(void *arg, const char *url, bool ready, const char *reason)
{ (void)url; (void)reason; node *n = arg; if (ready) assert(!go_channel_try_send(n->live, n)); }
static void published(void *arg, const char *url, int kind, bool ok)
{
    (void)url; node *n = arg;
    if (kind == NOSTR_KIND_FIPS_TRAVERSAL && ok) assert(!go_channel_try_send(n->published, n));
    if (kind == NOSTR_KIND_FIPS_OVERLAY_ADVERT && ok) assert(!go_channel_try_send(n->advertised, n));
}
/* Observers around the production driver: what it was offered and whether it
 * dialled (true: traversal or a direct connect was queued). */
static void cached(void *arg, const char *key, bool live)
{ (void)key; node *n = arg; if (live) assert(!go_channel_try_send(n->cached, n)); }
static void fetched(void *arg, const char *key, fipsd_nostr_refetch_outcome o)
{ (void)key; node *n = arg; assert(!go_channel_try_send(n->fetched, (void *)(uintptr_t)(o + 1))); }
static bool dialed(void *arg, const char *key, const fipsd_nostr_advert *a, bool sweep)
{
    node *n = arg; bool queued = n->dial(arg, key, a, sweep);
    assert(!go_channel_try_send(n->dialed, (void *)(uintptr_t)(queued ? 2 : 1))); return queued;
}
static void init_node_paths(node *n, fipsd_runtime *rt, const char *yaml, bool relay, uint64_t handshake_ms,
                            fipsd_transport *extra)
{
    *n = (node){0}; n->live = go_channel_create(8); n->published = go_channel_create(16); n->advertised = go_channel_create(16);
    n->cached = go_channel_create(16); n->fetched = go_channel_create(16); n->dialed = go_channel_create(64);
    n->config = fipsd_config_parse(yaml,strlen(yaml),NULL); assert(n->config);
    n->configs = go_swap_create(n->config,fipsd_config_free);
    fipsd_node_handlers_config hc; fipsd_node_handlers_config_default(&hc); hc.peer_capacity=4; hc.notice_capacity=256;
    if (handshake_ms) hc.timing.handshake_timeout_ms = handshake_ms;
    n->handlers = fipsd_node_handlers_create(&hc); assert(n->handlers);
    n->netmon = (fipsd_netmon_source){.read=network,.injected=true};
    fipsd_node_options options={.workers=2,.peer_capacity=4,.netmon_source=&n->netmon};
    fipsd_node_handlers_install(n->handlers,&options); n->node=fipsd_node_create(n->configs,&options); assert(n->node);
    fipsd_udp_config uc; fipsd_udp_config_default(&uc); uc.bind_addr="127.0.0.1:0";
    n->udp=fipsd_udp_create((fips_transport_id){1},"udp",&uc); assert(n->udp);
    assert(!fipsd_transport_register(fipsd_node_transports(n->node),n->udp));
    if (extra) assert(!fipsd_transport_register(fipsd_node_transports(n->node), extra));
    assert(!fipsd_runtime_register(rt,fipsd_node_subsystem(n->node)));
    if (relay) {
        fipsd_rendezvous_driver d=fipsd_nostr_node_driver_init(&n->driver,fipsd_node_get_context(n->node),n->handlers,fipsd_node_transports(n->node));
        d.boundary=live; d.publish_result=published;
        n->dial=d.dial_candidate; d.dial_candidate=dialed; d.advert_cached=cached; d.refetch_result=fetched;
        n->relay=fipsd_nostr_runtime_create(n->config,NULL,fipsd_node_get_context(n->node),d); assert(n->relay);
        assert(!fipsd_runtime_register(rt,fipsd_nostr_runtime_subsystem(n->relay)));
    }
}
static void init_node(node *n, fipsd_runtime *rt, const char *yaml, bool relay, uint64_t handshake_ms)
{ init_node_paths(n, rt, yaml, relay, handshake_ms, NULL); }
static void destroy_node(node *n)
{
    fipsd_nostr_runtime_destroy(n->relay); fipsd_node_destroy(n->node); fipsd_node_handlers_destroy(n->handlers);
    fipsd_udp_destroy(n->udp); go_swap_free(n->configs); go_channel_unref(n->live); go_channel_unref(n->published); go_channel_unref(n->advertised);
    go_channel_unref(n->cached); go_channel_unref(n->fetched); go_channel_unref(n->dialed);
}
static fipsd_runtime *runtime(void)
{
    fipsd_runtime_config c; fipsd_runtime_config_default(&c); c.workers=2;c.handle_signals=false;c.grace_ms=20000;
    fipsd_runtime *r=fipsd_runtime_create(&c);assert(r);return r;
}
typedef struct { fips_transport_addr from; size_t n; uint8_t bytes[64]; } reply;
static fipsd_udp_class collect(void *arg,const uint8_t *p,size_t n,const fips_transport_addr *from)
{
    if (!fipsd_stun_packet(p,n)) return FIPSD_UDP_FMP;
    assert(n<=64); reply *r=calloc(1,sizeof *r);assert(r);r->from=*from;r->n=n;memcpy(r->bytes,p,n);
    assert(!go_channel_try_send(arg,r));return FIPSD_UDP_DISCARD;
}
static void stun_io(void)
{
    fipsd_runtime *rt=runtime();node n;
    init_node(&n,rt,"node: {control: {enabled: false}}",false, 0);
    GoChannel *responses=go_channel_create(16);assert(fipsd_udp_register_datagram_classifier(n.udp,"stun-test",collect,responses));
    assert(!fipsd_runtime_start(rt));(void)receive(fipsd_udp_bound(n.udp));
    fips_transport_addr bound;assert(fipsd_udp_address(n.udp,&bound));
    for (unsigned scenario=0;scenario<3;++scenario) {
        stun_fixture server;stun_fixture_start(&server,scenario==1?1:0,scenario==2);
        uint8_t id[12];randombytes_buf(id,sizeof id);fipsd_stun s;
        fipsd_stun_begin(&s,&server.address,id,fipsd_transport_now_ms(),FIPSD_STUN_TRAVERSAL_MS);
        unsigned sends=0;
        while (s.active) {
            fipsd_stun_action action=fipsd_stun_tick(&s,fipsd_transport_now_ms());
            if (action==FIPSD_STUN_FAILED) break;
            if (action==FIPSD_STUN_SEND) {assert(!fipsd_stun_send(&s,n.udp));++sends;}
            uint64_t now=fipsd_transport_now_ms(),deadline=fipsd_stun_deadline(&s);void *value=NULL;
            GoSelectCase c={.op=GO_SELECT_RECEIVE,.chan=responses,.recv_buf=&value};
            GoSelectResult result=go_select_timeout(&c,1,deadline>now?deadline-now:0);
            if (result.selected_case==0) {
                reply *p=value;fips_transport_addr wrong=addr("127.0.0.1:1");
                assert(!fipsd_stun_receive(&s,&wrong,p->bytes,p->n));
                assert(fipsd_stun_receive(&s,&p->from,p->bytes,p->n));free(p);
            }
        }
        assert(s.complete==(scenario!=2));assert(sends==(scenario==0?1u:scenario==1?2u:3u));
        if(s.complete)assert(fips_transport_addr_equal(&s.mapped,&bound));
        for(unsigned i=0;i<sends;++i){stun_request *q=receive(server.requests);assert(fips_transport_addr_equal(&q->source,&bound));assert(!memcmp(q->request,s.request,20));free(q);}
        stun_fixture_stop(&server);
    }
    fipsd_runtime_shutdown(rt);assert(fipsd_runtime_run(rt)==FIPSD_RUN_OK);fipsd_runtime_destroy(rt);
    destroy_node(&n);go_channel_unref(responses);
    puts("real UDP listener: binding success, first-request loss/retry, bounded give-up, exact source and stable txn/local port: OK");
}
static void link_up(node *n)
{
    for (;;) { fipsd_node_notice *e=receive(fipsd_node_handlers_notices(n->handlers));
        assert(e->kind!=FIPSD_NOTICE_HANDSHAKE_FAILED);bool done=e->kind==FIPSD_NOTICE_LINK_UP;free(e);if(done)return; }
}
/* RFC 5389 retransmits reuse their transaction id, so a request either
 * belongs to a recorded STUN transaction or starts a new one. */
typedef struct { uint8_t id[4][12]; size_t n; } stun_rounds;
static bool stun_round(stun_rounds *r, const stun_request *q, bool record)
{
    for (size_t i = 0; i < r->n; ++i) if (!memcmp(r->id[i], q->request + 8, 12)) return true;
    if (!record) return false;
    assert(r->n < 4); memcpy(r->id[r->n++], q->request + 8, 12); return true;
}
static void traverse(bool shared_nat)
{
    fixture *f=fixture_start();stun_fixture server;
    if (shared_nat) stun_fixture_start_shared_nat(&server);
    else stun_fixture_start(&server,1,false);
    fipsd_runtime *rt=runtime();node nodes[2];
    for(unsigned i=0;i<2;++i){char yaml[2048];
        snprintf(yaml,sizeof yaml,"node:\n  identity: {nsec: '%s', persistent: true}\n  control: {enabled: false}\n  rendezvous:\n    nostr:\n      enabled: true\n      policy: %s\n      advertise: true\n      advert_relays: ['%s']\n      dm_relays: ['%s']\n      stun_servers: ['%s']\n      share_local_candidates: %s\ntransports: {udp: {bind_addr: '127.0.0.1:0', advertise_on_nostr: true}}\n",
            i?"2222222222222222222222222222222222222222222222222222222222222222":"1111111111111111111111111111111111111111111111111111111111111111",
            shared_nat ? "configured_only" : "open", fixture_url(f,0),fixture_url(f,0),server.url,
            shared_nat ? "true" : "false");
        init_node(&nodes[i],rt,yaml,true,0);
    }
    assert(!fipsd_runtime_start(rt));
    (void)receive(nodes[0].live);(void)receive(nodes[1].live);
    if (shared_nat) {
        for (unsigned i = 0; i < 2; ++i) (void)receive(nodes[i].advertised);
        for (unsigned i = 0; i < 2; ++i) {
            const fips_identity *other = fipsd_node_identity(fipsd_node_get_context(nodes[1-i].node));
            fips_xonly_pubkey key = fips_identity_pubkey(other);
            assert(!fipsd_nostr_runtime_add_peer(nodes[i].relay, key.bytes));
        }
    }
    /* Both nodes discover udp:nat from real signed relay adverts. No direct
     * connect(), fake driver offer callback or injected traversal packet. */
    link_up(&nodes[0]);link_up(&nodes[1]);
    if (shared_nat) {
        assert(receive(server.hairpin) == &server);
        fipsd_runtime_shutdown(rt); assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK); fipsd_runtime_destroy(rt);
        for (unsigned i = 0; i < 2; ++i) destroy_node(&nodes[i]);
        stun_fixture_stop(&server); fixture_destroy(f);
        puts("shared STUN mapping blackholed: two configured-only nodes link on real loopback candidates");
        return;
    }
    (void)receive(nodes[0].published);(void)receive(nodes[1].published);
    /* Windows keeps traversal and established peers on the shared UDP socket:
     * unlike POSIX it does not install a connected per-peer socket. */
#if defined(_WIN32)
    const size_t connected_sockets = 0;
#else
    const size_t connected_sockets = 1;
#endif
    for(unsigned i=0;i<2;++i)assert(fipsd_udp_connected_count(nodes[i].udp)==connected_sockets);
    fips_transport_addr bound[2];for(unsigned i=0;i<2;++i)assert(fipsd_udp_address(nodes[i].udp,&bound[i]));
    /* One advert-round transaction per node on its shared UDP tuple. The
     * fixture drops the first request, so one round retransmits; how often a
     * round retransmits is timing (500 ms RTO against a loaded scheduler), so
     * record transactions until both tuples were seen rather than count. */
    stun_rounds rounds={0};bool saw[2]={false,false};
    while(!saw[0]||!saw[1]){
        stun_request *q=receive(server.requests);(void)stun_round(&rounds,q,true);
        for(unsigned i=0;i<2;++i){if(fips_transport_addr_equal(&q->source,&bound[i]))saw[i]=true;}
        free(q);
    }
    assert(rounds.n==2);
    /* nostrc-tbcl6: node 1's advert refreshed twice while the IK link is up.
     * Each cycle evicts node 0's cached copy (refetch against an empty relay)
     * and re-delivers node 1's signed advert live, so it reaches the dial
     * decision again. The driver must decline: no CONNECT, so no STUN, offer
     * or punch, while the refreshed advert stays cached for a reconnect. */
    fips_xonly_pubkey peer_key=fips_identity_pubkey(fipsd_node_identity(fipsd_node_get_context(nodes[1].node)));
    char peer_hex[65];sodium_bin2hex(peer_hex,sizeof peer_hex,peer_key.bytes,32);
    size_t stored;char *peer_advert=fixture_latest(f,0,NOSTR_KIND_FIPS_OVERLAY_ADVERT,peer_hex,&stored);assert(peer_advert);
    void *v;while(!go_channel_try_receive(nodes[0].dialed,&v)){}
    while(!go_channel_try_receive(nodes[0].cached,&v)){}
    while(!go_channel_try_receive(nodes[0].published,&v)){}
    for(unsigned cycle=0;cycle<2;++cycle){
        fixture_call(f,CLEAR,0,NULL);assert(fipsd_nostr_runtime_refetch(nodes[0].relay,peer_hex));
        assert((uintptr_t)receive(nodes[0].fetched)==FIPSD_REFETCH_EVICTED+1);
        fixture_call(f,INJECT,0,peer_advert);
        (void)receive(nodes[0].cached);assert((uintptr_t)receive(nodes[0].dialed)==1);
    }
    free(peer_advert);
    /* dial() declined synchronously: nothing was queued to traversal_io. A
     * late retransmit of a completed advert round may still be queued; any
     * other request would be a new STUN transaction. */
    while(!go_channel_try_receive(server.requests,&v)){assert(stun_round(&rounds,v,false));free(v);}
    assert(go_channel_try_receive(nodes[0].published,&v));
    assert(fipsd_udp_connected_count(nodes[0].udp)==connected_sockets);
    puts("advert refresh for an IK-linked peer, two cycles: dial declined, zero STUN/offer activity: OK");
    fipsd_runtime_shutdown(rt);assert(fipsd_runtime_run(rt)==FIPSD_RUN_OK);fipsd_runtime_destroy(rt);
    for(unsigned i=0;i<2;++i)destroy_node(&nodes[i]);
    stun_fixture_stop(&server);fixture_destroy(f);
    puts("two nodes: STUN on shared UDP tuple -> Nostr advert/offer/answer -> NPTC/NPTA -> authenticated UDP IK link: OK (loopback, not NAT)");
}
/* Let STUN/punch through but drop FMP until both real IK legs have failed.
 * Receipt of the first FMP datagram at each end proves the other handed off. */
typedef struct { atomic_bool muted, saw_ik; GoChannel *first_ik; } ik_gate;
static fipsd_udp_class mute_ik(void *user, const uint8_t *bytes, size_t len, const fips_transport_addr *from)
{
    (void)from;
    ik_gate *g = user;
    if (fipsd_is_punch_packet(bytes, len) || fipsd_stun_packet(bytes, len) || !atomic_load(&g->muted)) return FIPSD_UDP_FMP;
    if (!atomic_exchange(&g->saw_ik, true)) assert(!go_channel_try_send(g->first_ik, g));
    return FIPSD_UDP_DISCARD;
}
enum { SKIPPED_CONNECT = 1, SUPERSEDED_HANDOFF, RECONSIDERED };
static int traversal_decision(void *user, const char *line, size_t len)
{
    (void)len;
    if (strstr(line, "node not idle, local CONNECT skipped"))
        assert(!go_channel_try_send(user, (void *)(uintptr_t)SKIPPED_CONNECT));
    if (strstr(line, "cached advert reconsidered"))
        assert(!go_channel_try_send(user, (void *)(uintptr_t)RECONSIDERED));
    if (strstr(line, "a new attempt supersedes the handed-off session"))
        assert(!go_channel_try_send(user, (void *)(uintptr_t)SUPERSEDED_HANDOFF));
    return 0;
}
static void inject_refresh(fixture *f, const fips_identity *id, const char *stun)
{
    struct timespec now; clock_gettime(CLOCK_REALTIME, &now);
    fipsd_nostr_advert a = {.endpoint_count = 1, .endpoints = {{FIPSD_NOSTR_UDP, "nat"}},
        .has_relays = true, .relay_count = 1, .has_stun = true, .stun_count = 1};
    snprintf(a.relays[0], sizeof a.relays[0], "%s", fixture_url(f, 0));
    snprintf(a.stun[0], sizeof a.stun[0], "%s", stun);
    NostrEvent *e = NULL;
    assert(fipsd_nostr_advert_build(id, &a, "fips-overlay-v1", (uint64_t)now.tv_sec, 3600, &e) == FIPSD_NOSTR_OK);
    char *json = fipsd_nostr_event_json(e, true); assert(json);
    fixture_call(f, INJECT, 0, json);
    free(json); nostr_event_free(e);
}
static void handshake_failed(node *n)
{
    for (;;) {
        fipsd_node_notice *e = receive(fipsd_node_handlers_notices(n->handlers));
        fipsd_notice_kind k = e->kind;
        fipsd_node_notice_free(e);
        assert(k != FIPSD_NOTICE_LINK_UP);
        if (k == FIPSD_NOTICE_HANDSHAKE_FAILED) return;
    }
}
/* refresh: a newer advert arrives while the handed-off IK leg is pending and
 * is declined (frbjo, ka1el). Without it, the accepted traversal's own advert
 * is the only one (the ka1el follow-up). Either way, after the real IK
 * deadline retires both legs, nothing new arrives, and the cached advert
 * must be reconsidered, supersede the lingering session and link. */
static void handoff(bool refresh)
{
    fixture *f = fixture_start();
    stun_fixture server; stun_fixture_start(&server, 0, false);
    fipsd_runtime *rt = runtime();
    node nodes[2]; ik_gate gates[2];
    GoChannel *decisions = go_channel_create(16); assert(decisions);
    fipsd_log_sink sink = {.write = traversal_decision, .ctx = decisions};
    fipsd_log *log = fipsd_log_create(FIPSD_LOG_DEBUG, &sink); assert(log);
    fipsd_log_set_default(log);
    for (unsigned i = 0; i < 2; ++i) {
        char yaml[2048];
        snprintf(yaml, sizeof yaml,
            "node:\n  identity: {nsec: '%s', persistent: true}\n  control: {enabled: false}\n"
            "  rendezvous:\n    nostr:\n      enabled: true\n      policy: open\n      advertise: %s\n"
            "      attempt_timeout_secs: 20\n      share_local_candidates: false\n"
            "      advert_relays: ['%s']\n      dm_relays: ['%s']\n      stun_servers: ['%s']\n"
            "transports: {udp: {bind_addr: '127.0.0.1:0', advertise_on_nostr: true}}\n",
            i ? "2222222222222222222222222222222222222222222222222222222222222222" :
                "1111111111111111111111111111111111111111111111111111111111111111",
            i ? "true" : "false", fixture_url(f, 0), fixture_url(f, 0), server.url);
        init_node(&nodes[i], rt, yaml, true, 6000);
        atomic_init(&gates[i].muted, true); atomic_init(&gates[i].saw_ik, false);
        gates[i].first_ik = go_channel_create(1); assert(gates[i].first_ik);
        assert(fipsd_udp_register_datagram_classifier(nodes[i].udp, "ik-gate", mute_ik, &gates[i]));
    }
    assert(!fipsd_runtime_start(rt));
    const fips_identity *b = fipsd_node_identity(fipsd_node_get_context(nodes[1].node));
    fips_xonly_pubkey b_key = fips_identity_pubkey(b);
    assert(!fipsd_nostr_runtime_add_peer(nodes[0].relay, b_key.bytes));
    (void)receive(nodes[1].advertised);
    (void)receive(nodes[0].published);
    (void)receive(nodes[1].published);
    (void)receive(gates[0].first_ik); (void)receive(gates[1].first_ik);

    /* Both traversal actors handed off and neither node can authenticate.
     * The normal signed live-advert path must reach CONNECT, but the actor
     * must decline it rather than supersede and queue a second offer. */
    if (refresh) {
        inject_refresh(f, b, server.url);
        assert((uintptr_t)receive(decisions) == SKIPPED_CONNECT);
        void *extra = NULL;
        assert(go_channel_try_receive(nodes[0].published, &extra) != 0);
    }

    /* IK's own deadline retires both legs; only then may FMP pass, so no
     * old leg can link. nostrc-ka1el: no newer advert and no offer follows.
     * The end of the leg alone must bring back the cached advert (the one
     * declined above, or the accepted one whose IK failed), supersede the
     * lingering session and link. */
    for (unsigned i = 0; i < 2; ++i) handshake_failed(&nodes[i]);
    for (unsigned i = 0; i < 2; ++i) atomic_store(&gates[i].muted, false);
    /* While undelivered, the same advert may be offered again (a catch-up
     * or the overlay's re-offer) and declined again with the same watch. */
    for (bool reconsidered = false, superseded = false; !reconsidered || !superseded;) {
        uintptr_t d = (uintptr_t)receive(decisions);
        if (d == RECONSIDERED) reconsidered = true;
        else if (d == SUPERSEDED_HANDOFF) superseded = true;
        else assert(d == SKIPPED_CONNECT);
    }
    (void)receive(nodes[0].published);
    link_up(&nodes[0]); link_up(&nodes[1]);

    fipsd_runtime_shutdown(rt); assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK); fipsd_runtime_destroy(rt);
    for (unsigned i = 0; i < 2; ++i) {
        destroy_node(&nodes[i]);
        go_channel_unref(gates[i].first_ik);
    }
    fipsd_log_set_default(NULL); fipsd_log_destroy(log); go_channel_unref(decisions);
    stun_fixture_stop(&server); fixture_destroy(f);
    puts(refresh ? "live advert during handed-off IK: no second offer; after real IK failure the same cached advert: traversal and link up"
                 : "accepted traversal's IK failed: its cached advert reconsidered without a newer advert or offer: traversal and link up");
}
typedef struct { GoChannel *live, *signals; } signal_observer;
static void signal_ready(void *arg, const char *url, bool ready, const char *reason)
{
    (void)url; (void)reason; signal_observer *o = arg;
    if (ready) assert(!go_channel_try_send(o->live, o));
}
static bool record_signal(void *arg, const fipsd_nostr_traversal *p)
{
    signal_observer *o = arg; fipsd_nostr_traversal *copy = malloc(sizeof *copy); assert(copy);
    *copy = *p; assert(!go_channel_try_send(o->signals, copy)); return true;
}
static void guards(void)
{
    fixture *f = fixture_start(); stun_fixture server; stun_fixture_start(&server, 0, false);
    fipsd_runtime *rt = runtime(); node n; char yaml[2048];
    snprintf(yaml, sizeof yaml,
        "node:\n  control: {enabled: false}\n  retry: {base_interval_secs: 3600, max_backoff_secs: 3600}\n"
        "  rendezvous:\n    nostr:\n      enabled: true\n      policy: open\n      advertise: true\n"
        "      open_discovery_max_pending: 1\n      max_concurrent_incoming_offers: 1\n"
        "      advert_relays: ['%s']\n      dm_relays: ['%s']\n      stun_servers: ['%s']\n"
        "transports: {udp: {bind_addr: '127.0.0.1:0', advertise_on_nostr: true}}\n",
        fixture_url(f, 0), fixture_url(f, 0), server.url);
    init_node(&n, rt, yaml, true, 0);
    fips_secp *secp; assert(fips_identity_init_secp(fipsd_host_os_entropy(), &secp) == FIPS_IDENTITY_OK);
    fips_identity *identities[3];
    for (unsigned i = 0; i < 3; ++i)
        assert(fips_identity_generate(secp, fipsd_host_os_entropy(), &identities[i]) == FIPS_IDENTITY_OK);
    signal_observer observers[2]; fipsd_nostr_runtime *remotes[2];
    snprintf(yaml, sizeof yaml,
        "node:\n  rendezvous:\n    nostr:\n      enabled: true\n      policy: open\n      advertise: false\n"
        "      advert_relays: ['%s']\n      dm_relays: ['%s']\n", fixture_url(f, 0), fixture_url(f, 0));
    fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), NULL); assert(config);
    for (unsigned i = 0; i < 2; ++i) {
        observers[i] = (signal_observer){go_channel_create(8), go_channel_create(8)};
        fipsd_rendezvous_driver driver = {.user=&observers[i], .boundary=signal_ready,
            .traversal_offer=record_signal, .traversal_answer=record_signal};
        remotes[i] = fipsd_nostr_runtime_create(config, identities[i], NULL, driver); assert(remotes[i]);
        assert(!fipsd_runtime_register(rt, fipsd_nostr_runtime_subsystem(remotes[i])));
    }
    fipsd_config_free(config); assert(!fipsd_runtime_start(rt));
    (void)receive(n.live); (void)receive(n.advertised); /* STUN observation published, not merely sent. */
    for (unsigned i = 0; i < 2; ++i) (void)receive(observers[i].live);
    const fips_identity *ours = fipsd_node_identity(fipsd_node_get_context(n.node));
    fips_xonly_pubkey key = fips_identity_pubkey(ours); char our_key[65];
    sodium_bin2hex(our_key, sizeof our_key, key.bytes, 32);
    uint64_t now = (uint64_t)time(NULL) * 1000;
    fipsd_nostr_traversal offer = {.issued_at=now, .expires_at=now+120000};
    assert(fips_identity_npub(ours, offer.recipient_npub, sizeof offer.recipient_npub) == FIPS_IDENTITY_OK);
    assert(fips_identity_npub(identities[0], offer.sender_npub, sizeof offer.sender_npub) == FIPS_IDENTITY_OK);
    strcpy(offer.session_id, "reject-without-targets"); strcpy(offer.nonce, "reject-nonce");
    assert(fipsd_nostr_runtime_send_signal(remotes[0], our_key, &offer));
    fipsd_nostr_traversal *answer = receive(observers[0].signals);
    assert(answer->answer && !answer->accepted && answer->has_reason && answer->reason[0]);
    fipsd_nostr_freshness fresh;
    assert(fipsd_nostr_traversal_answer_for_offer(&offer, answer, now, 120000, &fresh) == FIPSD_NOSTR_OK);
    free(answer);
    /* Exercise the authenticated-signal worker seam with another identity.
     * FIFO admission precedes CONNECT; the retained inbound cooldown must not
     * consume the one outbound slot. The first rejection above used real relay
     * admission and publication; this second input isolates worker accounting. */
    assert(fips_identity_npub(identities[2], offer.sender_npub, sizeof offer.sender_npub) == FIPS_IDENTITY_OK);
    strcpy(offer.session_id, "incoming-over-quota"); strcpy(offer.nonce, "quota-nonce");
    assert(fipsd_traversal_io_signal(n.driver.traversal, &offer));
    key = fips_identity_pubkey(identities[1]); char remote_key[65];
    sodium_bin2hex(remote_key, sizeof remote_key, key.bytes, 32);
    assert(fipsd_traversal_io_connect(n.driver.traversal, remote_key, false, NULL));
    fipsd_nostr_traversal *outbound = receive(observers[1].signals);
    assert(!outbound->answer && outbound->has_reflexive); free(outbound);
    fipsd_runtime_shutdown(rt); assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK); fipsd_runtime_destroy(rt);
    for (unsigned i = 0; i < 2; ++i) {
        fipsd_nostr_runtime_destroy(remotes[i]);
        go_channel_unref(observers[i].live); go_channel_unref(observers[i].signals);
    }
    destroy_node(&n);
    for (unsigned i = 0; i < 3; ++i) fips_identity_destroy(identities[i]);
    fips_identity_destroy_secp(secp); stun_fixture_stop(&server); fixture_destroy(f);
    puts("real relay negative answer validation; retained inbound cooldown cannot consume outbound worker quota: OK");
}
#ifdef FIPSD_TEST_HOOKS
static GoChannel *idle_entered, *idle_release;
static void hold_idle_reply(fipsd_node_handlers *h)
{
    assert(!go_channel_try_send(idle_entered, h));
    (void)receive(idle_release);
}

static void dispatcher_slow(void)
{
    fixture *f = fixture_start(); stun_fixture server; stun_fixture_start(&server, 0, false);
    fipsd_runtime *rt = runtime(); node n; char yaml[2048];
    snprintf(yaml, sizeof yaml,
        "node:\n  control: {enabled: false}\n  rendezvous:\n    nostr:\n"
        "      enabled: true\n      policy: open\n      advertise: true\n      share_local_candidates: false\n"
        "      advert_relays: ['%s']\n      dm_relays: ['%s']\n      stun_servers: ['%s']\n"
        "transports: {udp: {bind_addr: '127.0.0.1:0', advertise_on_nostr: true}}\n",
        fixture_url(f, 0), fixture_url(f, 0), server.url);
    fipsd_udp_config uc; fipsd_udp_config_default(&uc); uc.bind_addr = "127.0.0.1:0";
    fipsd_transport *second = fipsd_udp_create((fips_transport_id){2}, "udp-second", &uc); assert(second);
    init_node_paths(&n, rt, yaml, true, 0, second);

    fips_secp *secp; assert(fips_identity_init_secp(fipsd_host_os_entropy(), &secp) == FIPS_IDENTITY_OK);
    fips_identity *remote, *unrelated;
    assert(fips_identity_generate(secp, fipsd_host_os_entropy(), &remote) == FIPS_IDENTITY_OK);
    assert(fips_identity_generate(secp, fipsd_host_os_entropy(), &unrelated) == FIPS_IDENTITY_OK);
    signal_observer o = {go_channel_create(8), go_channel_create(8)};
    fipsd_rendezvous_driver d = {.user = &o, .boundary = signal_ready, .traversal_answer = record_signal};
    fipsd_nostr_runtime *r = fipsd_nostr_runtime_create(n.config, remote, NULL, d); assert(r);
    assert(!fipsd_runtime_register(rt, fipsd_nostr_runtime_subsystem(r)));

    fixture_socket fd = socket(AF_INET, SOCK_DGRAM, 0); assert(fd != FIXTURE_INVALID_SOCKET);
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(!bind(fd, (struct sockaddr *)&local, sizeof local));
    socklen_t len = sizeof local;
    assert(!getsockname(fd, (struct sockaddr *)&local, &len));
    idle_entered = go_channel_create(1); idle_release = go_channel_create(1);
    assert(idle_entered && idle_release);
    fipsd_test_traversal_idle_hook = hold_idle_reply;
    assert(!fipsd_runtime_start(rt));
    (void)receive(n.live); (void)receive(n.advertised); (void)receive(o.live);

    const fips_identity *ours = fipsd_node_identity(fipsd_node_get_context(n.node));
    fips_xonly_pubkey key = fips_identity_pubkey(ours); char hex[65];
    sodium_bin2hex(hex, sizeof hex, key.bytes, sizeof key.bytes);
    uint64_t now = (uint64_t)time(NULL) * 1000;
    fipsd_nostr_traversal offer = {.issued_at = now, .expires_at = now + 120000, .has_reflexive = true,
        .reflexive = {.protocol = "udp", .ip = "127.0.0.1", .port = ntohs(local.sin_port)}};
    assert(fips_identity_npub(ours, offer.recipient_npub, sizeof offer.recipient_npub) == FIPS_IDENTITY_OK);
    assert(fips_identity_npub(remote, offer.sender_npub, sizeof offer.sender_npub) == FIPS_IDENTITY_OK);
    strcpy(offer.session_id, "dispatcher-slow"); strcpy(offer.nonce, "dispatcher-slow-offer");
    assert(fipsd_nostr_runtime_send_signal(r, hex, &offer));
    fipsd_nostr_traversal *answer = receive(o.signals);
    assert(answer->answer && answer->accepted && answer->has_reflexive);
    struct sockaddr_in target = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        .sin_port = htons(answer->reflexive.port)};
    char text[64]; snprintf(text, sizeof text, "127.0.0.1:%u", answer->reflexive.port);
    fips_transport_addr punch_path = addr(text), other;
    assert(fipsd_udp_address(second, &other));
    fipsd_transport *stun_path = second;
    if (fips_transport_addr_equal(&punch_path, &other)) {
        stun_path = n.udp; assert(fipsd_udp_address(stun_path, &other));
    }
    free(answer);

    /* Identify the other path's initial STUN transaction so an old queued
     * request or retry cannot masquerade as progress after the dispatcher parks. */
    uint8_t initial[12];
    for (;;) {
        stun_request *req = receive(server.requests);
        bool match = fips_transport_addr_equal(&other, &req->source);
        if (match) memcpy(initial, req->request + 8, sizeof initial);
        free(req);
        if (match) break;
    }
    key = fips_identity_pubkey(unrelated); sodium_bin2hex(hex, sizeof hex, key.bytes, sizeof key.bytes);
    assert(fipsd_traversal_io_connect(n.driver.traversal, hex, false, NULL));
    assert(receive(idle_entered) == n.handlers);

    /* Deliver a bound notification on the other path (same tuple is fine).
     * The in-flight traversal on the first path must still answer a fresh
     * numbered probe, and the second path must send a new STUN transaction. */
    assert(!go_channel_try_send(fipsd_udp_bound(stun_path), stun_path));
    uint8_t wire[FIPSD_PUNCH_SIZE];
    const uint32_t sequence = UINT32_C(0xb16b00b5);
    fipsd_punch_build(false, sequence, offer.session_id, wire);
    assert(sendto(fd, (const char *)wire, sizeof wire, 0, (struct sockaddr *)&target, sizeof target) == sizeof wire);
    for (;;) {
        struct pollfd p = {.fd = fd, .events = FIXTURE_POLLIN};
        assert(fixture_poll(&p, 1, 3000) > 0);
        ssize_t nread = recv(fd, (char *)wire, sizeof wire, 0);
        fipsd_punch_packet packet;
        assert(nread == sizeof wire);
        assert(fipsd_punch_parse(wire, sizeof wire, &packet));
        if (packet.ack && packet.sequence == sequence) break;
    }
    for (;;) {
        stun_request *req = receive(server.requests);
        bool fresh = fips_transport_addr_equal(&other, &req->source) && memcmp(initial, req->request + 8, sizeof initial);
        free(req);
        if (fresh) break;
    }
    assert(!go_channel_try_send(idle_release, &n));
    fipsd_runtime_shutdown(rt); assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK); fipsd_runtime_destroy(rt);
    fipsd_test_traversal_idle_hook = NULL;
    fipsd_nostr_runtime_destroy(r); destroy_node(&n); fipsd_udp_destroy(second);
    void *p; while (!go_channel_try_receive(o.signals, &p)) free(p);
    go_channel_unref(o.live); go_channel_unref(o.signals);
    go_channel_unref(idle_entered); go_channel_unref(idle_release);
    fixture_socket_close(fd); fips_identity_destroy(remote); fips_identity_destroy(unrelated);
    fips_identity_destroy_secp(secp); stun_fixture_stop(&server); fixture_destroy(f);
    puts("dispatcher held before idle reply: matched punch ACK and fresh STUN transaction arrived before release");
}
#endif

int main(int argc,char **argv)
{
    (void)fipsd_test_tmpdir(NULL);assert(sodium_init()>=0);assert(argc==2);
    if(!strcmp(argv[1],"codecs"))codecs();else if(!strcmp(argv[1],"states"))states();
    else if(!strcmp(argv[1],"stun"))stun_io();else if(!strcmp(argv[1],"traverse"))traverse(false);
    else if(!strcmp(argv[1],"shared_nat"))traverse(true);
    else if(!strcmp(argv[1],"same_nat_targets"))same_nat_targets();
    else if(!strcmp(argv[1],"guards"))guards();else if(!strcmp(argv[1],"handoff"))handoff(true);
    else if(!strcmp(argv[1],"handoff_failed"))handoff(false);
#ifdef FIPSD_TEST_HOOKS
    else if(!strcmp(argv[1],"dispatcher_slow"))dispatcher_slow();
#endif
    else abort();
    return 0;
}
