/* nostrc-l0blp: nt_await_converged must wake for a view change that comes
 * with no notice, in a build without FIPSD_TEST_HOOKS (this one). Wave 39's
 * TCP farewell flake was such a change: a peer's tree announce, published on
 * B's next tick after B's last notice, and the helper slept to its deadline.
 * Here the change is made deterministic: the first time the predicate sees
 * the view without it, it has the node change and publish it with no notice
 * (a control connect whose dial is never answered adds a pending leg), after
 * the helper has read that view and before it waits. Before the fix the wait
 * ran to its deadline; now the node's publication wakes it. Nothing sleeps. */
#include "node_test.h"

static const char *yaml_a =
    "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true}, control: {enabled: false}}";
/* A valid npub no node here holds; its msg1 to loop:a is read by no one. */
static const char *npub_c = "npub1wk2wppsg8ey24a4r4g6zps6egmsmuux3q7r7t0ppp7jr8844whvszey6jt";

typedef struct seam { test_node *n; unsigned misses; } seam;
static bool one_leg(const fipsd_control_snapshot *s, const void *arg)
{
    seam *w = (seam *)arg;
    if (s->connections_count == 1) return true;
    if (w->misses++) return false;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    fipsd_control_request_context rc = {
        .deadline_ns = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec + NT_WAIT_MS * UINT64_C(1000000)};
    json_t *params = json_pack("{s:s,s:s,s:s}", "npub", npub_c, "address", "loop:a", "transport", "loopback");
    fipsd_control_provider provider = fipsd_node_handlers_provider(w->n->h);
    json_t *reply = provider.command(provider.user, "connect", params, &rc);
    assert(reply && !strcmp(json_string_value(json_object_get(reply, "status")), "ok"));
    json_decref(reply); json_decref(params);
    return false;
}
/* node_test.h helpers this test does not need. */
static void (*const unused_helpers[])(void) = {(void (*)(void))nt_query, (void (*)(void))nt_print_trace, (void (*)(void))nt_await};
int main(void)
{
    (void)unused_helpers;
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg);
    rcfg.workers = 2; rcfg.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    fipsd_loopback_network *net = fipsd_loopback_network_create(); assert(net);
    fipsd_node_handlers_config cfg; fipsd_node_handlers_config_default(&cfg);
    cfg.peer_capacity = 4; cfg.tree_peer_capacity = 4; cfg.session_capacity = 4;
    cfg.cache_entries = 64; cfg.notice_capacity = 256;
    test_node a;
    assert(nt_init(&a, net, "A", "loop:a", yaml_a, &cfg, 1));
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0);
    assert(fipsd_runtime_start(rt) == 0);
    nt_identity(&a);

    seam w = {.n = &a};
    uint64_t start = nt_ms();
    assert(nt_await_converged(&a, one_leg, &w, start + NT_WAIT_MS));
    /* Read without the leg once, then woken by the publication alone. */
    assert(w.misses == 1);
    printf("converged %llu ms after a notice-free publication\n", (unsigned long long)(nt_ms() - start));

    fipsd_runtime_shutdown(rt);
    assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    nt_drain(&a);
    fipsd_runtime_destroy(rt);
    nt_destroy(&a);
    fipsd_loopback_network_destroy(net);
    puts("convergence wait: woken by a publication with no notice, without test hooks: ok");
    return 0;
}
