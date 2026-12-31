/* Real control connections and loopback node publication. A channel barrier
 * forces the first publication into the check-to-park window, without sleeps. */
#include "node_test.h"
#include "control/control.h"
#include "test_tmpdir.h"
#include <errno.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define NODE_YAML(key) "node: {identity: {nsec: '" key "', persistent: true}, control: {enabled: false}}"
static const char *yaml_a = NODE_YAML("1111111111111111111111111111111111111111111111111111111111111111");
static const char *yaml_b = NODE_YAML("2222222222222222222222222222222222222222222222222222222222222222");
static GoChannel *entered, *release_first;
static atomic_bool gate_first = true;

static void before_park(void)
{
    bool first = atomic_exchange(&gate_first, false);
    assert(go_channel_send(entered, entered) == 0);
    if (first) {
        void *token = NULL;
        assert(go_channel_receive(release_first, &token) == 0);
    }
}

static void await_waiter(void)
{
    void *token = NULL;
    GoSelectCase c = {GO_SELECT_RECEIVE, entered, NULL, &token};
    assert(go_select_timeout(&c, 1, 3000).selected_case == 0);
}

static int send_request(const char *path, const char *line)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0);
    const struct timeval timeout = {.tv_sec = 7};
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    assert(strlen(path) < sizeof addr.sun_path);
    strcpy(addr.sun_path, path);
    assert(connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0);
    for (size_t sent = 0, len = strlen(line); sent < len;) {
        ssize_t n = write(fd, line + sent, len - sent);
        assert(n > 0);
        sent += (size_t)n;
    }
    return fd;
}

static int start_wait(const char *path, const char *npub, unsigned ms)
{
    char line[256];
    int len = snprintf(line, sizeof line,
        "{\"command\":\"wait_peer\",\"params\":{\"npub\":\"%s\",\"timeout_ms\":%u}}\n", npub, ms);
    assert(len > 0 && (size_t)len < sizeof line);
    return send_request(path, line);
}

#define REPLY_MAX 256u
static void read_reply(int fd, char reply[REPLY_MAX])
{
    size_t used = 0;
    for (;;) {
        ssize_t n = read(fd, reply + used, REPLY_MAX - used - 1);
        if (n < 0 && errno == EINTR) continue;
        assert(n >= 0);
        if (!n) break;
        used += (size_t)n;
        assert(used < REPLY_MAX - 1);
    }
    reply[used] = '\0';
    assert(close(fd) == 0);
}
static void expect_reply(int fd, const char *expected)
{
    char reply[REPLY_MAX];
    read_reply(fd, reply);
    if (strcmp(reply, expected)) fprintf(stderr, "expected %s, got %s\n", expected, reply);
    assert(!strcmp(reply, expected));
}

static const char *ready = "{\"status\":\"ok\",\"data\":{\"last_state\":\"ready\",\"ready\":true,\"timed_out\":false}}\n";
static const char *not_found = "{\"status\":\"ok\",\"data\":{\"last_state\":\"not_found\",\"ready\":false,\"timed_out\":true}}\n";

static void borrow_snapshot(void *ptr) { (void)ptr; }
static void projection_cases(fips_secp *secp, const char *npub)
{
    /* Session-only and incomplete peer snapshots are difficult to arrange on
     * a single-hop test link. Feed those immutable rows to the real provider. */
    handlers *h = calloc(1, sizeof *h);
    assert(h);
    h->attached = true;
    h->secp = secp;
    nsync_mu_init(&h->peer_wait_mu);
    fipsd_control_provider p = fipsd_node_handlers_provider(h);
    json_t *sessions = json_pack("[{s:s,s:s}]", "npub", npub, "state", "established");
    json_t *no_link = json_pack("[{s:s,s:s}]", "npub", npub, "connectivity", "connected");
    json_t *no_connectivity = json_pack("[{s:s,s:s,s:i}]", "npub", npub, "connectivity", "disconnected", "link_id", 1);
    assert(sessions && no_link && no_connectivity);
    fipsd_control_snapshot views[] = {{.sessions = sessions}, {.peers = no_link}, {.peers = no_connectivity}};
    json_t *req = json_pack("{s:s,s:{s:s,s:i}}", "command", "wait_peer", "params", "npub", npub, "timeout_ms", 0);
    assert(req);
    for (size_t i = 0; i < sizeof views / sizeof *views; ++i) {
        h->snapshot = go_swap_create(&views[i], borrow_snapshot);
        assert(h->snapshot);
        json_t *out = fipsd_control_dispatch(&p, req);
        assert(out && !strcmp(json_string_value(json_object_get(out, "status")), "ok"));
        const json_t *data = json_object_get(out, "data");
        assert(json_is_false(json_object_get(data, "ready")));
        assert(json_is_true(json_object_get(data, "timed_out")));
        assert(!strcmp(json_string_value(json_object_get(data, "last_state")), "converging"));
        json_decref(out);
        go_swap_free(h->snapshot);
    }
    json_decref(req);
    json_decref(no_connectivity);
    json_decref(no_link);
    json_decref(sessions);
    free(h);
}

static void expect_shutdown(int fd)
{
    /* The deadline fiber may close the socket before the shutdown reply. */
    char reply[128];
    size_t used = 0;
    for (;;) {
        ssize_t n = read(fd, reply + used, sizeof reply - used - 1);
        if (n < 0 && errno == EINTR) continue;
        if (n == 0 || (n < 0 && errno == ECONNRESET)) break;
        assert(n > 0);
        used += (size_t)n;
        assert(used < sizeof reply - 1);
    }
    reply[used] = '\0';
    const char *error = "{\"status\":\"error\",\"message\":\"node shutting down\"}\n";
    assert(strncmp(reply, error, used) == 0);
    assert(close(fd) == 0);
}

int main(void)
{
    const char *dir = fipsd_test_tmpdir("/control.sock");
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)], yaml[256];
    snprintf(path, sizeof path, "%s/control.sock", dir);
    snprintf(yaml, sizeof yaml, "node: {control: {enabled: true, socket_path: '%s'}}", path);
    fipsd_config_log log = {0};
    fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), &log);
    fipsd_config_log_clear(&log);
    assert(config);
    GoSwap *configs = go_swap_create(config, fipsd_config_free);
    assert(configs);

    fipsd_runtime_config rcfg;
    fipsd_runtime_config_default(&rcfg);
    rcfg.workers = 2;
    rcfg.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg);
    fipsd_loopback_network *net = fipsd_loopback_network_create();
    assert(rt && net);
    fipsd_node_handlers_config cfg;
    fipsd_node_handlers_config_default(&cfg);
    cfg.peer_capacity = 4; cfg.tree_peer_capacity = 4; cfg.session_capacity = 4;
    cfg.cache_entries = 64; cfg.notice_capacity = 256;
    test_node a, b;
    assert(nt_init(&a, net, "A", "loop:a", yaml_a, &cfg, 1));
    assert(nt_init(&b, net, "B", "loop:b", yaml_b, &cfg, 1));
    fipsd_control_provider provider = fipsd_node_handlers_provider(a.h);
    fipsd_control_service service;
    fipsd_control_service_init(&service, configs, &provider);
    entered = go_channel_create(FIPSD_HANDLERS_PEER_WAIT_MAX);
    release_first = go_channel_create(1);
    assert(entered && release_first);
    fipsd_test_peer_before_park = before_park;
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0);
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(b.node)) == 0);
    assert(fipsd_runtime_register(rt, &service.subsystem) == 0);
    assert(fipsd_runtime_start(rt) == 0);
    nt_identity(&a); nt_identity(&b);
    char npub[FIPS_NIP19_CAPACITY], wrong[FIPS_NIP19_CAPACITY];
    assert(fips_peer_identity_npub(&b.identity, npub, sizeof npub) == FIPS_IDENTITY_OK);
    assert(fips_peer_identity_npub(&a.identity, wrong, sizeof wrong) == FIPS_IDENTITY_OK);
    projection_cases(a.h->secp, npub);
    expect_reply(start_wait(path, npub, 0), not_found);
    /* Upstream's texts, as probe_start and probe_poll answer them. */
    expect_reply(start_wait(path, "npub106246s", 0),
        "{\"status\":\"error\",\"message\":\"invalid peer npub: invalid npub: expected 32 bytes, got 0\"}\n");
    char nul_line[256];
    snprintf(nul_line, sizeof nul_line,
        "{\"command\":\"wait_peer\",\"params\":{\"npub\":\"%s\\u0000\",\"timeout_ms\":0}}\n", npub);
    /* The request parser refuses \u0000 for every command, before dispatch. */
    static const char nul_prefix[] = "{\"status\":\"error\",\"message\":\"invalid request: ";
    char nul_reply[REPLY_MAX];
    read_reply(send_request(path, nul_line), nul_reply);
    assert(!strncmp(nul_reply, nul_prefix, sizeof nul_prefix - 1));
    expect_reply(send_request(path, "{\"command\":\"wait_peer\"}\n"),
        "{\"status\":\"error\",\"message\":\"missing params for wait_peer\"}\n");
    expect_reply(send_request(path, "{\"command\":\"wait_peer\",\"params\":{\"timeout_ms\":0}}\n"),
        "{\"status\":\"error\",\"message\":\"missing 'npub' parameter\"}\n");
    const char *bad_times[] = {"null", "-1", "1.5", "\"10\""};
    for (size_t i = 0; i < sizeof bad_times / sizeof *bad_times; ++i) {
        char line[256];
        snprintf(line, sizeof line,
            "{\"command\":\"wait_peer\",\"params\":{\"npub\":\"%s\",\"timeout_ms\":%s}}\n", npub, bad_times[i]);
        expect_reply(send_request(path, line),
            "{\"status\":\"error\",\"message\":\"missing 'timeout_ms' parameter\"}\n");
    }

    int clients[FIPSD_HANDLERS_PEER_WAIT_MAX];
    /* The wrong peer sees the same pulses but must not become ready. An
     * overlong timeout must produce normal expiry, not a query timeout. */
    uint64_t wait_start = nt_ms();
    for (size_t i = 0; i < FIPSD_HANDLERS_PEER_WAIT_MAX; ++i) {
        clients[i] = start_wait(path, i == 1 ? wrong : npub, 60000);
        await_waiter();
    }
    expect_reply(start_wait(path, npub, 1000),
        "{\"status\":\"error\",\"message\":\"too many waits in flight\"}\n");
    char dial[256];
    snprintf(dial, sizeof dial,
        "{\"command\":\"connect\",\"params\":{\"npub\":\"%s\",\"address\":\"loop:b\",\"transport\":\"loopback\"}}\n", npub);
    char dial_reply[256];
    snprintf(dial_reply, sizeof dial_reply,
        "{\"status\":\"ok\",\"data\":{\"address\":\"loop:b\",\"npub\":\"%s\",\"refreshed\":false,\"transport\":\"loopback\"}}\n", npub);
    expect_reply(send_request(path, dial), dial_reply);
    for (size_t i = 2; i < FIPSD_HANDLERS_PEER_WAIT_MAX; ++i) expect_reply(clients[i], ready);
    fipsd_node_notice *up = nt_await(&a, FIPSD_NOTICE_LINK_UP, &b.identity.node_addr, 3000);
    assert(up);
    free(up);
    expect_reply(start_wait(path, npub, 1000), ready); /* No registered wait needed. */
    void *unexpected = NULL;
    assert(go_channel_try_receive(entered, &unexpected) != 0);
    assert(go_channel_send(release_first, &a) == 0);
    expect_reply(clients[0], ready);
    expect_reply(clients[1], not_found);
    assert(nt_ms() - wait_start >= 4000);

    int pending = start_wait(path, wrong, 4500);
    await_waiter();
    uint64_t shutdown_start = nt_ms();
    fipsd_runtime_shutdown(rt);
    assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    assert(nt_ms() - shutdown_start < 4000); /* Joined before the wait's deadline. */
    expect_shutdown(pending);
    for (size_t i = 0; i < FIPSD_HANDLERS_PEER_WAIT_MAX; ++i) assert(!a.h->peer_waiters[i]);
    nt_drain(&a); nt_drain(&b);
    nt_print_trace("control peer readiness");
    fipsd_runtime_destroy(rt);
    fipsd_control_service_clear(&service);
    nt_destroy(&a); nt_destroy(&b);
    fipsd_loopback_network_destroy(net);
    go_swap_free(configs);
    go_channel_free(entered);
    go_channel_free(release_first);
    return 0;
}
