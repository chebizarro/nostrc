#ifndef FIPSD_TEST_USTACK_HARNESS_H
#define FIPSD_TEST_USTACK_HARNESS_H
/* Two in-process nodes for the ustack tests (nostrc-n64iq.3/.5): each over the
 * loopback transport with its IPv6 shim on a packet pipe, one ustack serving
 * both pipes, registered as the assembly does (nodes, shim subsystems, ustack),
 * and a mesh link between them. Plus the applications' byte helpers. */
#include "ustack/ustack.h"
#include "ustack_app.h"
#include "ipv6/shim.h"
#include "ipv6/pipe.h"
#include "node/context.h"
#include "node/handlers/handlers.h"
#include "node/netmon.h"
#include "transport/loopback.h"
#include "config/config.h"
#include "select.h"
#include <fips/proto/framing.h>
#include <fips/identity/address.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#endif

#define WAIT_MS APP_WAIT_MS
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: check failed: %s (errno %d, socket errno %d)\n", __FILE__, __LINE__, #x, errno, app_errno()); abort(); } } while (0)

typedef struct tn {
    const char *name;
    fipsd_config *config; GoSwap *configs;
    fipsd_node_handlers *h; fipsd_node *node; fipsd_transport *transport;
    fipsd_netmon_source netmon; fips_peer_identity identity; const fips_transport_addr *addr;
    fipsd_ipv6_pipe *pipe; fipsd_ipv6_shim *shim; GoChannel *pass;
    fips_ipv6_address our;
} tn;
static const char *yaml_a = "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true}, control: {enabled: false}}";
static const char *yaml_b = "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222', persistent: true}, control: {enabled: false}}";
static fipsd_network_snapshot *network(void *arg) { (void)arg; fipsd_network_snapshot *s = calloc(1, sizeof *s); CHECK(s); return s; }

/* Queue sizing, set by a test or tool before world_init: each pipe's depth
 * per direction, each shim's host queue and each node's notice and command
 * channels. */
static size_t harness_pipe_depth = 1024, harness_host_queue = 1024, harness_notices = 256, harness_commands = 0;
static void init(tn *n, fipsd_loopback_network *net, const char *name, const char *address, const char *yaml,
                 const fipsd_node_handlers_config *hcfg)
{
    memset(n, 0, sizeof *n); n->name = name;
    n->config = fipsd_config_parse(yaml, strlen(yaml), NULL); CHECK(n->config);
    n->configs = go_swap_create(n->config, fipsd_config_free); CHECK(n->configs);
    n->h = fipsd_node_handlers_create(hcfg); CHECK(n->h);
    n->netmon = (fipsd_netmon_source){.read = network, .injected = true};
    fipsd_node_options options = {.workers = 2, .peer_capacity = hcfg->peer_capacity, .netmon_source = &n->netmon};
    fipsd_node_handlers_install(n->h, &options);
    n->node = fipsd_node_create(n->configs, &options); CHECK(n->node);
    n->transport = fipsd_loopback_transport_create(net, (fips_transport_id){1}, "loop", address, 1357); CHECK(n->transport);
    n->addr = fipsd_loopback_transport_address(n->transport);
    CHECK(fipsd_transport_register(fipsd_node_transports(n->node), n->transport) == 0);
    n->pipe = fipsd_ipv6_pipe_create(&(fipsd_ipv6_pipe_config){.depth = harness_pipe_depth}); CHECK(n->pipe);
    n->pass = go_channel_create(256); CHECK(n->pass);
    fipsd_ipv6_shim_config scfg = {.pipe = n->pipe, .node = n->node, .handlers = n->h, .passthrough = n->pass,
        .payload_limit = fips_framing_payload_limit(1357), .host_queue = harness_host_queue, .path_capacity = 8, .key_capacity = 8};
    n->shim = fipsd_ipv6_shim_create(&scfg); CHECK(n->shim);
}
static void identity(tn *n)
{
    const fipsd_node_context *c = fipsd_node_get_context(n->node);
    fips_xonly_pubkey key = fips_identity_pubkey(fipsd_node_identity(c));
    CHECK(fips_peer_identity_from_pubkey(fipsd_node_secp(c), &key, &n->identity) == FIPS_IDENTITY_OK);
    CHECK(fipsd_ipv6_pipe_address(n->pipe, &n->our));
    CHECK(!memcmp(n->our.bytes, fips_identity_address(fipsd_node_identity(c)).bytes, 16));
}
static void await(tn *n, fipsd_notice_kind kind, const fips_node_addr *peer)
{
    for (;;) {
        void *value = NULL;
        GoSelectCase cases[] = {{GO_SELECT_RECEIVE, n->pass, NULL, &value}};
        GoSelectResult r = go_select_timeout(cases, 1, WAIT_MS);
        if (r.selected_case != 0 || !value) { fprintf(stderr, "%s: no notice of kind %d\n", n->name, kind); abort(); }
        fipsd_node_notice *e = value;
        bool match = e->kind == kind && (!peer || !memcmp(peer->bytes, e->peer.bytes, 16));
        fipsd_node_notice_free(e);
        if (match) return;
    }
}
static void drain_notices(tn *n) { void *v; while (go_channel_try_receive(n->pass, &v) == 0) fipsd_node_notice_free(v); }

/* ---- the applications ---- */
static void bound(gof_socket_t fd) { CHECK(app_bound(fd) == 0); }
static int write_all(gof_socket_t fd, const uint8_t *b, size_t n)
{
    while (n) {
        ssize_t w = app_send(fd, b, n);
        if (w < 0 && app_errno() == EINTR) continue;
        if (w <= 0) return w < 0 ? app_errno() : EIO;
        b += w; n -= (size_t)w;
    }
    return 0;
}
static uint8_t pattern(uint32_t seed, size_t i) { return (uint8_t)((uint32_t)(i + seed) * 2654435761u >> 13); }
typedef struct job { gof_socket_t fd; size_t bytes; uint32_t seed; int error; } job;

typedef struct world {
    fipsd_runtime *rt;
    fipsd_loopback_network *net;
    fipsd_node_handlers_config hcfg;
    tn a, b;
    fipsd_ustack *st;
} world;
/* The directory the tests, as the host, give the stack for Windows' AF_UNIX
 * pairs (nostrc-n64iq.13): the test's working directory (ctest's binary
 * directory). NULL elsewhere. */
static const char *test_socket_dir(void)
{
#if defined(_WIN32)
    static char dir[MAX_PATH];
    DWORD n = GetCurrentDirectoryA(sizeof dir, dir);
    CHECK(n && n < sizeof dir && n <= FIPSD_USTACK_SOCKET_DIR_MAX);
    return dir;
#else
    return NULL;
#endif
}
/* Everything built, both pipes attached; nothing registered or started.
 * config's socket_dir NULL: test_socket_dir(). */
static void world_init(world *w, const fipsd_ustack_config *config)
{
    fipsd_ustack_config cfg = config ? *config : (fipsd_ustack_config){0};
    if (!cfg.socket_dir) cfg.socket_dir = test_socket_dir();
    memset(w, 0, sizeof *w);
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg);
    rcfg.workers = 2; rcfg.handle_signals = false; rcfg.grace_ms = 20000;
    w->rt = fipsd_runtime_create(&rcfg); CHECK(w->rt);
    w->net = fipsd_loopback_network_create(); CHECK(w->net);
    fipsd_node_handlers_config *h = &w->hcfg;
    fipsd_node_handlers_config_default(h);
    h->peer_capacity = 4; h->tree_peer_capacity = 4; h->session_capacity = 4; h->cache_entries = 64;
    h->notice_capacity = harness_notices; h->command_capacity = harness_commands;
    h->tick_ms = 200; h->tree_announce_min_interval_ms = 100; h->bloom_debounce_ms = 100; h->link_dead_timeout_ms = 30000;
    init(&w->a, w->net, "A", "loop:a", yaml_a, h); init(&w->b, w->net, "B", "loop:b", yaml_b, h);
    w->st = fipsd_ustack_create(&cfg); CHECK(w->st);
    CHECK(fipsd_ustack_attach(w->st, w->a.pipe) == 0 && fipsd_ustack_attach(w->st, w->b.pipe) == 0);
}
/* Registered in the assembly's order, started, the link between A and B up. */
static void world_up(world *w)
{
    CHECK(fipsd_runtime_register(w->rt, fipsd_node_subsystem(w->a.node)) == 0);
    CHECK(fipsd_runtime_register(w->rt, fipsd_node_subsystem(w->b.node)) == 0);
    CHECK(fipsd_runtime_register(w->rt, fipsd_ipv6_shim_subsystem(w->a.shim)) == 0);
    CHECK(fipsd_runtime_register(w->rt, fipsd_ipv6_shim_subsystem(w->b.shim)) == 0);
    CHECK(fipsd_runtime_register(w->rt, fipsd_ustack_subsystem(w->st)) == 0);
    CHECK(fipsd_runtime_start(w->rt) == 0);
    identity(&w->a); identity(&w->b);
    CHECK(fipsd_node_handlers_connect(w->a.h, &w->b.identity, (fips_transport_id){1}, w->b.addr) == 0);
    await(&w->a, FIPSD_NOTICE_LINK_UP, &w->b.identity.node_addr); await(&w->b, FIPSD_NOTICE_LINK_UP, &w->a.identity.node_addr);
    await(&w->a, FIPSD_NOTICE_FILTER_ACCEPTED, &w->b.identity.node_addr);
    await(&w->b, FIPSD_NOTICE_FILTER_ACCEPTED, &w->a.identity.node_addr);
}
/* After fipsd_runtime_run() returned. */
static void world_destroy(world *w)
{
    drain_notices(&w->a); drain_notices(&w->b);
    fipsd_runtime_destroy(w->rt);
    fipsd_ustack_destroy(w->st);
    for (tn *x = &w->a; x; x = x == &w->a ? &w->b : NULL) {
        fipsd_ipv6_shim_destroy(x->shim); fipsd_ipv6_pipe_destroy(x->pipe);
        fipsd_node_destroy(x->node); fipsd_node_handlers_destroy(x->h);
        fipsd_loopback_transport_destroy(x->transport); go_swap_free(x->configs); go_channel_unref(x->pass);
    }
    fipsd_loopback_network_destroy(w->net);
}
#endif
