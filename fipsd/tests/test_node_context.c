#include "node/context.h"
#include "config/config.h"
#include "peer/table.h"
#include "transport/presence.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct fake_transport {
    unsigned started, stopped;
    size_t accepted;
    const fipsd_node_context *context;
    GoChannel *events;
} fake_transport;
static int start_transport(fipsd_transport *t, fipsd_runtime *rt,
                            const fipsd_node_context *c, GoChannel *events)
{
    (void)rt; (void)events; fake_transport *f = t->user;
    assert(fipsd_node_identity(c));
    GoRefPtr cfg = fipsd_node_config(c); assert(cfg.ptr); go_refptr_release(&cfg);
    f->context = c; f->events = events;
    ++f->started; return 0; /* absent succeeds; binder may bind later */
}
static void stop_transport(fipsd_transport *t) { fake_transport *f = t->user; ++f->stopped; }
static fipsd_transport_state transport_state(const fipsd_transport *t)
{ (void)t; return FIPSD_TRANSPORT_ABSENT; }
static uint16_t mtu(const fipsd_transport *t, const fips_transport_addr *a)
{ (void)t; (void)a; return 1280; }
static int send_packet(fipsd_transport *t, const fips_transport_addr *a, const uint8_t *b, size_t n)
{ (void)t; (void)a; (void)b; (void)n; return -1; }
static const fipsd_transport_ops ops = {.start_async = start_transport, .stop = stop_transport,
    .state = transport_state, .mtu = mtu, .send = send_packet};
typedef struct cadence {
    GoChannel *reads;
    uint64_t second_read_ms;
    unsigned count;
} cadence;
static fipsd_network_snapshot *network(void *arg)
{
    cadence *c = arg;
    if (c && ++c->count == 2) {
        c->second_read_ms = fipsd_transport_now_ms();
        assert(go_channel_send(c->reads, c) == 0);
    }
    fipsd_network_snapshot *s = calloc(1, sizeof(*s)); assert(s); return s;
}
static bool fail_after_dispatch(void *arg, const fipsd_transport_event *event)
{
    (void)event; fake_transport *f = arg;
    uint8_t bytes[32] = {2}; fips_aead_key key;
    assert(fips_aead_key_init(&key, bytes) == FIPS_AEAD_OK);
    fips_cipher_state owner; fips_cipher_state_init(&owner, &key);
    for (size_t i = 0; i < 64; ++i) {
        fipsd_crypto_job *j = calloc(1, sizeof(*j)); assert(j);
        j->operation = FIPSD_CRYPTO_SEAL;
        assert(fips_cipher_state_take_counter(&owner, &j->counter) == FIPS_NOISE_OK);
        fips_cipher_state_init(&j->key, &key); j->output = malloc(16); j->capacity = 16;
        assert(j->output && fipsd_node_dispatch_crypto(f->context, j) == 0); ++f->accepted;
    }
    fips_cipher_state_destroy(&owner); fips_aead_key_destroy(&key);
    return false; /* shutdown must drain all 64 results even after this refusal */
}
/* The transport-event admission gate (nostrc-qxcu9): the handlers close it
 * while the packet pool lacks headroom to open an inbound frame. */
typedef struct gate_user {
    fake_transport fake;
    atomic_bool open;
    atomic_size_t delivered;
    GoChannel *packets, *served; /* one token per delivered event, per served command */
} gate_user;
static bool gate_ready(void *arg) { return atomic_load(&((gate_user *)arg)->open); }
static bool gate_packet(void *arg, const fipsd_transport_event *event)
{
    gate_user *g = arg;
    assert(event->kind == FIPSD_TRANSPORT_PACKET);
    atomic_fetch_add(&g->delivered, 1);
    return go_channel_send(g->packets, g) == 0;
}
static bool gate_command(void *arg, void *message)
{
    gate_user *g = arg;
    bool last = *(bool *)message; free(message);
    return !last || go_channel_send(g->served, g) == 0;
}
/* Two commands, the second acknowledged: the batch loop takes every admitted
 * transport event before a command, so whatever transport event the gate
 * admits has been delivered by the time the second is served. */
static void serve_two_commands(GoChannel *commands, gate_user *g)
{
    for (int i = 0; i < 2; ++i) {
        bool *last = malloc(sizeof *last); assert(last); *last = i == 1;
        assert(go_channel_send(commands, last) == 0);
    }
    void *v; assert(go_channel_receive(g->served, &v) == 0);
}
static int gate_case(void)
{
    enum { CAPACITY = 8 };
    const char *yaml = "node: {identity: {persistent: false}}";
    fipsd_config *cfg = fipsd_config_parse(yaml, strlen(yaml), NULL); assert(cfg);
    GoSwap *configs = go_swap_create(cfg, fipsd_config_free); assert(configs);
    fipsd_netmon_source source = {.read = network, .injected = true};
    gate_user g = {.packets = go_channel_create(CAPACITY), .served = go_channel_create(1)};
    GoChannel *commands = go_channel_create(4); assert(g.packets && g.served && commands);
    atomic_init(&g.open, false); atomic_init(&g.delivered, 0);
    fipsd_node_options options = {.workers = 2, .queue_capacity = CAPACITY, .netmon_source = &source,
        .transport_event = gate_packet, .commands = commands, .command = gate_command,
        .transport_ready = gate_ready, .user = &g};
    fipsd_node *node = fipsd_node_create(configs, &options); assert(node);
    fipsd_transport transport = {.ops = &ops, .id = {7}, .type = "test", .name = "test-gate", .user = &g.fake};
    assert(fipsd_transport_register(fipsd_node_transports(node), &transport) == 0);
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg); rcfg.workers = 2; rcfg.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(node)) == 0 && fipsd_runtime_start(rt) == 0);
    /* Closed: the mailbox fills and stays full, and the dispatcher, serving
     * commands meanwhile, leaves every event in it. */
    for (int i = 0; i < CAPACITY; ++i) {
        fipsd_transport_event *event = calloc(1, sizeof(*event)); assert(event);
        event->id = transport.id; event->kind = FIPSD_TRANSPORT_PACKET;
        assert(go_channel_try_send(g.fake.events, event) == 0);
    }
    serve_two_commands(commands, &g);
    assert(atomic_load(&g.delivered) == 0 && go_channel_get_depth(g.fake.events) == CAPACITY);
    /* Open: the next event the dispatcher serves re-asks the gate, and every
     * held event is delivered, once each. */
    atomic_store(&g.open, true);
    serve_two_commands(commands, &g);
    for (int i = 0; i < CAPACITY; ++i) { void *v; assert(go_channel_receive(g.packets, &v) == 0); }
    assert(atomic_load(&g.delivered) == CAPACITY && go_channel_get_depth(g.fake.events) == 0);
    fipsd_runtime_shutdown(rt);
    assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    fipsd_runtime_destroy(rt); fipsd_node_destroy(node); go_swap_free(configs);
    void *v; while (go_channel_try_receive(commands, &v) == 0) free(v);
    go_channel_unref(commands); go_channel_unref(g.packets); go_channel_unref(g.served);
    puts("transport-event gate: a closed gate leaves the mailbox full while commands are served; opened, every event once: ok");
    return 0;
}
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "gate")) return gate_case();
    bool failed_identity = argc > 1 && !strcmp(argv[1], "failure");
    bool fail_handler = argc > 1 && !strcmp(argv[1], "handler");
    const char *yaml = failed_identity ? "node: {identity: {persistent: true}}" :
        "node: {identity: {persistent: false}, netmon: {poll_interval_secs: 2}}";
    fipsd_config *cfg = fipsd_config_parse(yaml, strlen(yaml), NULL); assert(cfg);
    GoSwap *configs = go_swap_create(cfg, fipsd_config_free); assert(configs);
    cadence c = {.reads = go_channel_create(1)}; assert(c.reads);
    /* No native wakes or injected ticks: the second read is the real
     * backstop, with the period taken from the node's startup config. */
    fipsd_netmon_source source = {.read = network, .injected = true,
        .user = !failed_identity && !fail_handler ? &c : NULL};
    fake_transport fake = {0};
    fipsd_node_options options = {.workers = 2, .netmon_source = &source,
        .transport_event = fail_handler ? fail_after_dispatch : NULL, .user = &fake};
    fipsd_node *node = fipsd_node_create(configs, &options); assert(node);
    fipsd_transport transport = {.ops = &ops, .id = {7}, .type = "test", .name = "test-absent", .user = &fake};
    fipsd_transport_registry *registry = fipsd_node_transports(node);
    assert(fipsd_transport_register(registry, &transport) == 0);
    assert(fipsd_transport_register(registry, &transport) == -1);
    fipsd_subsystem *subsystem = fipsd_node_subsystem(node); assert(subsystem);
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg); rcfg.workers = 2; rcfg.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    /* A required child that fails makes the start fatal (nostrc-qtpj9.9):
     * what came up is torn down and the runtime start fails. */
    uint64_t started = fipsd_transport_now_ms();
    assert(fipsd_runtime_register(rt, subsystem) == 0 && fipsd_runtime_start(rt) == (failed_identity ? -1 : 0));
    GoRefPtr status = fipsd_node_status_load(fipsd_node_status_slot(node)); assert(status.ptr);
    fipsd_node_status *st = status.ptr;
    assert(st->state == (failed_identity ? FIPSD_NODE_STOPPED : FIPSD_NODE_DEGRADED));
    assert(st->ready == !failed_identity);
    go_refptr_release(&status);
    assert(fipsd_transport_register(registry, &transport) == -1);
    if (!failed_identity) {
        const fipsd_node_context *context = fipsd_node_get_context(node);
        assert(fipsd_node_identity(context) && fipsd_node_peer_commands(context));
        GoRefPtr peers = fipsd_node_peers(context); assert(peers.ptr);
        assert(((fipsd_peer_table_snapshot *)peers.ptr)->count == 0); go_refptr_release(&peers);
    }
    if (fail_handler) {
        fipsd_transport_event *event = calloc(1, sizeof(*event)); assert(event);
        event->id = transport.id; event->kind = FIPSD_TRANSPORT_PACKET;
        assert(go_channel_send(fake.events, event) == 0);
    } else {
        if (!failed_identity) {
            void *read = NULL; assert(go_channel_receive(c.reads, &read) == 0 && read == &c);
            uint64_t elapsed = c.second_read_ms - started;
            assert(elapsed >= 2000 && elapsed < 4500); /* neither the old 1 s nor the default 5 s */
        }
        fipsd_runtime_shutdown(rt);
    }
    assert(fipsd_runtime_run(rt) == (failed_identity ? -1 : FIPSD_RUN_OK));
    assert(!fail_handler || fake.accepted == 64);
    assert(fake.started == (failed_identity ? 0u : 1u) && fake.stopped == fake.started);
    status = fipsd_node_status_load(fipsd_node_status_slot(node));
    assert(((fipsd_node_status *)status.ptr)->state == FIPSD_NODE_STOPPED); go_refptr_release(&status);
    fipsd_runtime_destroy(rt); fipsd_node_destroy(node); go_swap_free(configs);
    go_channel_unref(c.reads);
    puts("real node lifecycle, context, transport registration and configured backstop: ok"); return 0;
}
