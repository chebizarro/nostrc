/* Gateway network setup tests (nostrc-iq1n9.3), from upstream
 * src/gateway/net.rs and tests/net.rs: proxy NDP is read from all/ or the
 * LAN interface, proxy NDP failures latch per direction with the address
 * taken out, and the `ip` commands run through an injected runner. */
#include "test_gateway.h"
#include "gateway/net.h"
#include "gateway/ndp.h"
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <errno.h>
#include <sys/stat.h>

static void write_file(const char *path, const char *text) { FILE *f = fopen(path, "w"); CHECK(f); fputs(text, f); fclose(f); }
static void proxy_ndp_is_on_when_all_or_the_lan_interface_sets_it(void)
{
    char conf[] = "/tmp/fipsgw-conf-XXXXXX"; CHECK(mkdtemp(conf));
    char all[128], lan[128], p[256];
    snprintf(all, sizeof all, "%s/all", conf); snprintf(lan, sizeof lan, "%s/lan0", conf);
    CHECKM(fipsd_gw_proxy_on(conf, "lan0") == -1, "neither file reads");
    CHECK(mkdir(all, 0755) == 0 && mkdir(lan, 0755) == 0);
    snprintf(p, sizeof p, "%s/proxy_ndp", all); write_file(p, "0\n");
    snprintf(p, sizeof p, "%s/proxy_ndp", lan); write_file(p, "0\n");
    CHECK(fipsd_gw_proxy_on(conf, "lan0") == 0);
    write_file(p, "1\n");
    CHECKM(fipsd_gw_proxy_on(conf, "lan0") == 1, "the interface's own setting");
    write_file(p, "0\n");
    snprintf(p, sizeof p, "%s/proxy_ndp", all); write_file(p, "1\n");
    CHECKM(fipsd_gw_proxy_on(conf, "lan0") == 1, "all/ covers every interface");
    CHECKM(fipsd_gw_proxy_on(conf, "missing0") == 1, "all/ alone");
    write_file(p, "0\n");
    CHECKM(fipsd_gw_proxy_on(conf, "missing0") == 0, "all/ off and the interface unknown");
    unlink(p); snprintf(p, sizeof p, "%s/proxy_ndp", lan); unlink(p); rmdir(all); rmdir(lan); rmdir(conf);
}
static void ipv6_forwarding_is_read_from_the_sysctl(void)
{
    char path[] = "/tmp/fipsgw-fwd-XXXXXX"; int fd = mkstemp(path); CHECK(fd >= 0); close(fd);
    write_file(path, "1\n"); CHECK(fipsd_gw_ipv6_forwarding(path) == 1);
    write_file(path, "0\n"); CHECK(fipsd_gw_ipv6_forwarding(path) == 0);
    unlink(path); CHECK(fipsd_gw_ipv6_forwarding(path) == -1);
}
static void proxy_ndp_failures_log_once_per_change_of_outcome(void)
{
    fipsd_gw_ndp_log log = {0};
    struct in6_addr a = gw_v6("fd01::1"), b = gw_v6("fd01::2");
    CHECK(fipsd_gw_ndp_observe(&log, true, &a, -1, "Failed to add proxy NDP: RTNETLINK answers: Operation not permitted for fd01::1") == FIPSD_GW_RETRY_FAILED);
    CHECKM(fipsd_gw_ndp_observe(&log, true, &b, -1, "Failed to add proxy NDP: RTNETLINK answers: Operation not permitted for fd01::2") == FIPSD_GW_RETRY_REPEATED,
           "an error naming its address counts as the same error for every address");
    CHECKM(fipsd_gw_ndp_observe(&log, false, &a, -1, "Failed to remove proxy NDP: x") == FIPSD_GW_RETRY_FAILED, "the directions latch apart");
    CHECK(fipsd_gw_ndp_observe(&log, true, &a, 0, NULL) == FIPSD_GW_RETRY_RECOVERED);
    CHECK(fipsd_gw_ndp_observe(&log, true, &a, 0, NULL) == FIPSD_GW_RETRY_CLEAN);
    CHECK(fipsd_gw_ndp_observe(&log, false, &a, -1, "Failed to remove proxy NDP: x") == FIPSD_GW_RETRY_REPEATED);
}

/* A runner that records argv lines and answers from a script: a line the
 * script names gets its status and output, any other the defaults. */
typedef struct scripted { const char *line; int status; const char *output; } scripted;
typedef struct runner {
    char lines[64][256]; size_t n; int status; const char *stderr_text; int spawn_errno;
    scripted script[8]; size_t nscript;
} runner;
static int run(void *user, const char *const *argv, char *err, size_t cap)
{
    runner *r = user;
    CHECK(r->n < 64);
    size_t at = 0;
    for (const char *const *a = argv; *a; ++a) at += (size_t)snprintf(r->lines[r->n] + at, sizeof r->lines[0] - at, "%s%s", a == argv ? "" : " ", *a);
    const char *line = r->lines[r->n++];
    if (r->spawn_errno) { errno = r->spawn_errno; return -1; }
    for (size_t i = 0; i < r->nscript; ++i)
        if (!strcmp(r->script[i].line, line)) { snprintf(err, cap, "%s", r->script[i].output); return r->script[i].status; }
    snprintf(err, cap, "%s", r->stderr_text ? r->stderr_text : "");
    return r->status;
}
static void the_ip_commands_are_upstreams_and_benign_failures_pass(void)
{
    runner r = {.n = 0};
    fipsd_gw_net net; fipsd_gw_net_init(&net, "br-lan", "fd01::/112", run, &r);
    char err[512];
    struct in6_addr a = gw_v6("fd01::5");
    CHECK(fipsd_gw_net_add_pool_route(&net, err, sizeof err) == 0 && net.route_added);
    CHECK(fipsd_gw_net_add_proxy_ndp(&net, &a, err, sizeof err) == 0 && net.nproxy == 1);
    CHECK(!strcmp(r.lines[0], "ip -6 route add local fd01::/112 dev lo"));
    CHECK(!strcmp(r.lines[1], "ip -6 neigh add proxy fd01::5 dev br-lan"));
    /* An existing entry is not an error and not ours to remove. An existing
     * pool route, left by a run that did not clean up, is taken over so this
     * run's cleanup removes it (upstream 61e94307). */
    r.status = 2; r.stderr_text = "RTNETLINK answers: File exists\n";
    fipsd_gw_net other; fipsd_gw_net_init(&other, "br-lan", "fd01::/112", run, &r);
    CHECK(fipsd_gw_net_add_pool_route(&other, err, sizeof err) == 0 && other.route_added);
    CHECK(fipsd_gw_net_add_proxy_ndp(&other, &a, err, sizeof err) == 0 && other.nproxy == 0);
    other.route_added = false;
    /* A real failure is reported with its stderr. */
    r.stderr_text = "RTNETLINK answers: Operation not permitted\n";
    CHECK(fipsd_gw_net_add_proxy_ndp(&other, &a, err, sizeof err) != 0);
    CHECKM(!strcmp(err, "Failed to add proxy NDP: RTNETLINK answers: Operation not permitted"), "%s", err);
    CHECK(fipsd_gw_net_add_pool_route(&other, err, sizeof err) != 0 && !strcmp(err, "Failed to add pool route: RTNETLINK answers: Operation not permitted"));
    /* An entry already gone is a removal. */
    r.stderr_text = "RTNETLINK answers: No such file or directory\n";
    CHECK(fipsd_gw_net_remove_proxy_ndp(&net, &a, err, sizeof err) == 0 && net.nproxy == 0);
    r.stderr_text = "RTNETLINK answers: Operation not permitted\n";
    CHECK(fipsd_gw_net_remove_proxy_ndp(&net, &a, err, sizeof err) != 0 && !strcmp(err, "Failed to remove proxy NDP: RTNETLINK answers: Operation not permitted"));
    /* An `ip` that cannot run at all. */
    r.spawn_errno = ENOENT;
    CHECK(fipsd_gw_net_add_proxy_ndp(&other, &a, err, sizeof err) != 0 && strstr(err, strerror(ENOENT)));
    fipsd_gw_net_clear(&net); fipsd_gw_net_clear(&other);
}
#define SHOW_PROXY "ip -6 neigh show proxy dev br-lan"
static void cleanup_removes_this_runs_entries_the_pools_leftovers_and_the_route(void)
{
    runner r = {.n = 0};
    fipsd_gw_net net; fipsd_gw_net_init(&net, "br-lan", "fd01::/112", run, &r);
    char err[512];
    struct in6_addr a = gw_v6("fd01::5"), b = gw_v6("fd01::6");
    CHECK(fipsd_gw_net_add_pool_route(&net, err, sizeof err) == 0);
    CHECK(fipsd_gw_net_add_proxy_ndp(&net, &a, err, sizeof err) == 0 && fipsd_gw_net_add_proxy_ndp(&net, &b, err, sizeof err) == 0);
    r.n = 0;
    /* After this run's own removals the listing still holds a leftover in
     * the pool and an entry outside it. */
    r.script[r.nscript++] = (scripted){SHOW_PROXY, 0, "fd01::9 proxy\nfd02::7 proxy\n"};
    fipsd_gw_net_cleanup(&net);
    CHECKM(r.n == 5, "%zu", r.n);
    CHECK(!strcmp(r.lines[0], "ip -6 neigh del proxy fd01::6 dev br-lan") && !strcmp(r.lines[1], "ip -6 neigh del proxy fd01::5 dev br-lan"));
    CHECK(!strcmp(r.lines[2], SHOW_PROXY) && !strcmp(r.lines[3], "ip -6 neigh del proxy fd01::9 dev br-lan"));
    CHECK(!strcmp(r.lines[4], "ip -6 route del local fd01::/112 dev lo"));
    CHECK(!net.route_added && net.nproxy == 0);
    r.n = 0; r.script[0].output = "";
    fipsd_gw_net_cleanup(&net);
    CHECKM(r.n == 1 && !strcmp(r.lines[0], SHOW_PROXY), "a second cleanup only lists");
    fipsd_gw_net_clear(&net);
}
/* Upstream sweep_proxy: every proxy entry inside the pool goes, whoever
 * added it; entries outside the pool, lines that are not entries and a
 * listing that cannot be read leave things alone. */
static void the_sweep_removes_only_entries_inside_the_pool(void)
{
    runner r = {.n = 0};
    fipsd_gw_net net; fipsd_gw_net_init(&net, "br-lan", "fd01::/112", run, &r);
    r.script[r.nscript++] = (scripted){SHOW_PROXY, 0,
        "fd01::1 proxy\nfd01::ffff proxy\nfd01::1:0 proxy\nfd00::1 proxy\n2001:db8::1 proxy\nnot-an-address proxy\n\nFD01::2A  proxy\n"};
    CHECK(fipsd_gw_net_sweep_proxy(&net) == 3);
    CHECKM(r.n == 4, "%zu", r.n);
    CHECK(!strcmp(r.lines[1], "ip -6 neigh del proxy fd01::1 dev br-lan"));
    CHECK(!strcmp(r.lines[2], "ip -6 neigh del proxy fd01::ffff dev br-lan"));
    CHECK(!strcmp(r.lines[3], "ip -6 neigh del proxy fd01::2a dev br-lan"));
    /* A removal that fails is counted out; the rest still go. */
    r.n = 0; r.nscript = 0;
    r.script[r.nscript++] = (scripted){SHOW_PROXY, 0, "fd01::3 proxy\nfd01::4 proxy\n"};
    r.script[r.nscript++] = (scripted){"ip -6 neigh del proxy fd01::3 dev br-lan", 2, "RTNETLINK answers: Operation not permitted\n"};
    CHECK(fipsd_gw_net_sweep_proxy(&net) == 1 && r.n == 3);
    /* An unreadable listing removes nothing. */
    r.n = 0; r.nscript = 0;
    r.script[r.nscript++] = (scripted){SHOW_PROXY, 1, "Cannot find device \"br-lan\"\n"};
    CHECK(fipsd_gw_net_sweep_proxy(&net) == 0 && r.n == 1);
    r.n = 0; r.nscript = 0; r.spawn_errno = ENOENT;
    CHECK(fipsd_gw_net_sweep_proxy(&net) == 0 && r.n == 1);
    /* A pool that does not parse holds nothing. */
    r.spawn_errno = 0; r.n = 0;
    fipsd_gw_net bad; fipsd_gw_net_init(&bad, "br-lan", "fd01::", run, &r);
    r.script[r.nscript++] = (scripted){SHOW_PROXY, 0, "fd01::1 proxy\n"};
    CHECK(fipsd_gw_net_sweep_proxy(&bad) == 0 && r.n == 1);
    struct in6_addr in = gw_v6("fd01::1"), out = gw_v6("fd01::1:0");
    CHECK(fipsd_gw_in_cidr(&in, "fd01::/112") && !fipsd_gw_in_cidr(&out, "fd01::/112"));
    CHECK(fipsd_gw_in_cidr(&out, "::/0") && fipsd_gw_in_cidr(&in, "fd01::1/128") && !fipsd_gw_in_cidr(&out, "fd01::1/128"));
    CHECK(!fipsd_gw_in_cidr(&in, "fd01::/129") && !fipsd_gw_in_cidr(&in, "fd01::/") && !fipsd_gw_in_cidr(&in, "fd01::/1x"));
    fipsd_gw_net_clear(&net); fipsd_gw_net_clear(&bad);
}
/* A listing longer than one read: its cut last line is not read, and the
 * sweep lists again once the entries it named are gone. */
static size_t long_rounds;
static int long_listing(void *user, const char *const *argv, char *out, size_t cap)
{
    (void)user;
    if (strcmp(argv[3], "show")) { if (cap) out[0] = 0; return 0; }
    size_t at = 0;
    if (long_rounds++ == 0) {
        /* Entries until the buffer is full, the last one cut mid-address. */
        for (unsigned i = 1; at + 1 < cap; ++i) {
            int w = snprintf(out + at, cap - at, "fd01::%x proxy\n", i);
            if (w < 0 || at + (size_t)w >= cap) { at = cap - 1; break; }
            at += (size_t)w;
        }
        out[cap - 1] = 0;
        return 0;
    }
    snprintf(out, cap, "fd01::ffff proxy\n");
    return 0;
}
static void a_cut_listing_is_swept_again(void)
{
    fipsd_gw_net net; fipsd_gw_net_init(&net, "br-lan", "fd01::/112", long_listing, NULL);
    long_rounds = 0;
    size_t removed = fipsd_gw_net_sweep_proxy(&net);
    CHECKM(long_rounds == 2 && removed > 1000, "rounds=%zu removed=%zu", long_rounds, removed);
    fipsd_gw_net_clear(&net);
}
/* Upstream 381f1f8d: a forward whose target `ip -6 route get` sends out of
 * the daemon's TUN is warned about, once per forward; one routed out of the
 * LAN, or whose lookup fails or names no device, is not. */
static void forwards_routed_into_the_mesh_are_warned_about(void)
{
    runner r = {.n = 0};
    fipsd_gw_net net; fipsd_gw_net_init(&net, "br-lan", "fd01::/112", run, &r);
    char dev[32], err[256];
    struct in6_addr t = gw_v6("fd00::1");
    r.script[r.nscript++] = (scripted){"ip -6 route get fd00::1", 0, "fd00::1 from :: dev fips0 proto kernel src fd00::2 metric 256 pref medium\n"};
    r.script[r.nscript++] = (scripted){"ip -6 route get fd12::5", 0, "fd12::5 from :: dev br-lan proto kernel metric 256 pref medium\n"};
    r.script[r.nscript++] = (scripted){"ip -6 route get fd00::9", 2, "RTNETLINK answers: Network is unreachable\n"};
    r.script[r.nscript++] = (scripted){"ip -6 route get fd00::a", 0, "unreachable fd00::a\n"};
    CHECK(fipsd_gw_net_route_dev(&net, &t, dev, sizeof dev, err, sizeof err) == 1 && !strcmp(dev, "fips0"));
    t = gw_v6("fd00::9");
    CHECK(fipsd_gw_net_route_dev(&net, &t, dev, sizeof dev, err, sizeof err) == -1 && strstr(err, "Network is unreachable"));
    t = gw_v6("fd00::a");
    CHECK(fipsd_gw_net_route_dev(&net, &t, dev, sizeof dev, err, sizeof err) == 0);
    fipsd_gw_port_forward f[] = {
        {.listen_port = 8080, .proto = FIPSD_GW_PROTO_TCP, .target = gw_v6("fd00::1"), .target_port = 80},
        {.listen_port = 8081, .proto = FIPSD_GW_PROTO_TCP, .target = gw_v6("fd12::5"), .target_port = 80},
        {.listen_port = 5353, .proto = FIPSD_GW_PROTO_UDP, .target = gw_v6("fd00::1"), .target_port = 53},
        {.listen_port = 9000, .proto = FIPSD_GW_PROTO_TCP, .target = gw_v6("fd00::9"), .target_port = 90},
        {.listen_port = 9001, .proto = FIPSD_GW_PROTO_TCP, .target = gw_v6("fd00::a"), .target_port = 90},
    };
    r.n = 0;
    CHECK(fipsd_gw_net_warn_mesh_forwards(&net, f, 5, "fips0") == 2 && r.n == 5);
    CHECK(fipsd_gw_net_warn_mesh_forwards(&net, f, 5, "tun-other") == 0);
    CHECK(fipsd_gw_net_warn_mesh_forwards(&net, f, 0, "fips0") == 0);
    fipsd_gw_net_clear(&net);
}
/* Upstream 381f1f8d/cf3eade6: gateway.conntrack loads, is ignored, is never
 * written back, and each key set is named for the start warning. */
static void conntrack_keys_load_and_are_named(void)
{
    static const char yaml[] = "gateway: {enabled: true, pool: 'fd01::/112', lan_interface: br-lan,"
                               " conntrack: {tcp_established: 100, icmp_timeout: 7}}";
    fipsd_config *c = fipsd_config_parse(yaml, strlen(yaml), NULL);
    CHECK(c);
    char keys[256];
    CHECK(fipsd_gw_conntrack_keys(c, keys, sizeof keys) == 2);
    CHECKM(!strcmp(keys, "gateway.conntrack.tcp_established, gateway.conntrack.icmp_timeout"), "%s", keys);
    CHECK(!fipsd_config_get(c, "gateway.conntrack.udp_timeout"));
    fipsd_config_free(c);
    static const char none[] = "gateway: {enabled: true, pool: 'fd01::/112', lan_interface: br-lan}";
    c = fipsd_config_parse(none, strlen(none), NULL);
    CHECK(c && fipsd_gw_conntrack_keys(c, keys, sizeof keys) == 0 && !keys[0]);
    CHECKM(!fipsd_config_get(c, "gateway.conntrack.tcp_established"), "an unset key has no default to write back");
    fipsd_config_free(c);
}
static void the_spawn_runner_reports_status_and_stderr(void)
{
    const char *ok[] = {"sh", "-c", "exit 0", NULL}, *bad[] = {"sh", "-c", "echo oops >&2; exit 3", NULL}, *none[] = {"/nonexistent/fips-ip", NULL};
    const char *listing[] = {"sh", "-c", "echo 'fd01::1 proxy'", NULL};
    char err[128];
    CHECK(fipsd_gw_cmd_spawn(NULL, ok, err, sizeof err) == 0);
    CHECKM(fipsd_gw_cmd_spawn(NULL, listing, err, sizeof err) == 0 && !strcmp(err, "fd01::1 proxy\n"), "stdout is captured too: %s", err);
    CHECK(fipsd_gw_cmd_spawn(NULL, bad, err, sizeof err) == 3 && !strcmp(err, "oops\n"));
    CHECK(fipsd_gw_cmd_spawn(NULL, none, err, sizeof err) == -1 || fipsd_gw_cmd_spawn(NULL, none, err, sizeof err) == 127);
}
static void the_interface_wait_returns_at_once_for_an_existing_link(void)
{
#ifdef __APPLE__
    const char *lo = "lo0";
#else
    const char *lo = "lo";
#endif
    CHECK(fipsd_gw_iface_index(lo) != 0);
    CHECK(fipsd_gw_wait_interface(lo, 1000, -1) == 0);
    CHECK(fipsd_gw_iface_index("fipsgw-absent9") == 0);
#ifdef __linux__
    /* A cancel descriptor already readable ends the wait for a missing link. */
    int p[2]; CHECK(pipe(p) == 0); CHECK(write(p[1], "x", 1) == 1);
    CHECK(fipsd_gw_wait_interface("fipsgw-absent9", 10000, p[0]) == ECANCELED);
    close(p[0]); close(p[1]);
#endif
}

/* Use real task concurrency with a gate in the fake ip runner. Holding every
 * add until all eight slots have entered proves parallel admission without
 * using command timing as evidence. */
typedef struct ndp_fixture {
    nsync_mu mu; nsync_cv cv;
    pthread_t threads[16];
    size_t nthreads, started, running, peak, removed;
    bool release, one_added;
} ndp_fixture;
typedef struct ndp_thread { void (*fn)(void *); void *arg; } ndp_thread;
static void *ndp_thread_run(void *arg)
{
    ndp_thread task = *(ndp_thread *)arg;
    free(arg);
    task.fn(task.arg);
    return NULL;
}
static int ndp_spawn(void *user, void (*fn)(void *), void *arg)
{
    ndp_fixture *f = user;
    CHECK(f->nthreads < sizeof f->threads / sizeof *f->threads);
    ndp_thread *task = malloc(sizeof *task);
    CHECK(task);
    *task = (ndp_thread){fn, arg};
    CHECK(pthread_create(&f->threads[f->nthreads++], NULL, ndp_thread_run, task) == 0);
    return 0;
}
static void ndp_join(const ndp_fixture *f)
{
    for (size_t i = 0; i < f->nthreads; ++i) CHECK(pthread_join(f->threads[i], NULL) == 0);
}
static int ndp_runner(void *user, const char *const *argv, char *out, size_t cap)
{
    ndp_fixture *f = user;
    if (cap) out[0] = 0;
    nsync_mu_lock(&f->mu);
    if (!strcmp(argv[3], "add")) {
        f->started++;
        if (++f->running > f->peak) f->peak = f->running;
        nsync_cv_broadcast(&f->cv);
        while (!f->release) nsync_cv_wait(&f->cv, &f->mu);
        if (!strcmp(argv[5], "fd01::1")) f->one_added = true;
        --f->running;
    } else {
        CHECK(!strcmp(argv[3], "del") && !strcmp(argv[5], "fd01::1") && f->one_added);
        ++f->removed;
    }
    nsync_mu_unlock(&f->mu);
    return 0;
}
static fipsd_gw_pool_event ndp_add(unsigned offset)
{
    fipsd_gw_pool_event add = {.kind = FIPSD_GW_EVENT_MAPPING_CREATED, .virtual_ip = gw_v6("fd01::"),
                             .rules = fipsd_gw_rules_new()};
    CHECK(add.rules && offset <= 255);
    add.virtual_ip.s6_addr[15] = (uint8_t)offset;
    return add;
}
static void ndp_parallelizes_independent_addresses_but_orders_a_removal(void)
{
    ndp_fixture f = {0}; nsync_mu_init(&f.mu); nsync_cv_init(&f.cv);
    fipsd_gw_net net; fipsd_gw_net_init(&net, "lan0", "fd01::/112", ndp_runner, &f);
    fipsd_gw_ndp ndp; CHECK(fipsd_gw_ndp_init(&ndp, &net) == 0);
    fipsd_gw_pool_event first = ndp_add(1);
    CHECK(fipsd_gw_ndp_submit(&ndp, &first, ndp_spawn, &f) == 0);
    fipsd_gw_pool_event remove = {.kind = FIPSD_GW_EVENT_MAPPING_REMOVED, .virtual_ip = first.virtual_ip};
    CHECK(fipsd_gw_ndp_submit(&ndp, &remove, ndp_spawn, &f) == 0);
    fipsd_gw_rules_nat_ready(first.rules);
    for (unsigned i = 2; i <= FIPSD_GW_NDP_CONCURRENCY + 2; ++i) {
        fipsd_gw_pool_event add = ndp_add(i);
        fipsd_gw_rules_nat_ready(add.rules);
        CHECK(fipsd_gw_ndp_submit(&ndp, &add, ndp_spawn, &f) == 0);
        fipsd_gw_rules_unref(add.rules);
    }
    nsync_time deadline = nsync_time_add(nsync_time_now(), nsync_time_ms(5000));
    nsync_mu_lock(&f.mu);
    while (f.started < FIPSD_GW_NDP_CONCURRENCY)
        CHECK(nsync_cv_wait_with_deadline(&f.cv, &f.mu, deadline, NULL) == 0);
    CHECK(f.running == FIPSD_GW_NDP_CONCURRENCY && f.removed == 0);
    fipsd_gw_pool_event evicted = ndp_add(FIPSD_GW_NDP_CONCURRENCY + 3);
    fipsd_gw_rules_nat_ready(evicted.rules);
    CHECK(fipsd_gw_ndp_submit(&ndp, &evicted, ndp_spawn, &f) == 0);
    fipsd_gw_rules_fail(evicted.rules);
    fipsd_gw_rules_unref(evicted.rules);
    f.release = true; nsync_cv_broadcast(&f.cv);
    nsync_mu_unlock(&f.mu);
    CHECK(fipsd_gw_rules_wait(first.rules, NULL, 5000));
    ndp_join(&f);
    CHECK(f.started == FIPSD_GW_NDP_CONCURRENCY + 2 && f.peak == FIPSD_GW_NDP_CONCURRENCY && f.removed == 1);
    CHECK(net.nproxy == FIPSD_GW_NDP_CONCURRENCY + 1);
    fipsd_gw_rules_unref(first.rules);
    fipsd_gw_ndp_stop(&ndp, nsync_time_now());
    fipsd_gw_ndp_clear(&ndp); fipsd_gw_net_clear(&net);
}
static void ndp_abort_reaps_ip_before_cleanup(void)
{
    const char *tmp = getenv("TMPDIR"); if (!tmp) tmp = ".";
    char dir[1024], ip[1100], pid_fifo[1100], gate[1100], path[4096];
    CHECK(snprintf(dir, sizeof dir, "%s/fips-ndp-XXXXXX", tmp) < (int)sizeof dir && mkdtemp(dir));
    snprintf(ip, sizeof ip, "%s/ip", dir);
    snprintf(pid_fifo, sizeof pid_fifo, "%s/pid", dir);
    snprintf(gate, sizeof gate, "%s/gate", dir);
    CHECK(mkfifo(pid_fifo, 0600) == 0 && mkfifo(gate, 0600) == 0);
    int fd = open(pid_fifo, O_RDWR | O_CLOEXEC); CHECK(fd >= 0);
    write_file(ip, "#!/bin/sh\n"
                   "case $3 in\n"
                   " add) printf '%s\\n' \"$$\" > \"$FIPS_NDP_PID\"; read -r unused < \"$FIPS_NDP_GATE\";;\n"
                   "esac\n");
    CHECK(chmod(ip, 0700) == 0);
    const char *env_path = getenv("PATH");
    char *old_path = env_path ? strdup(env_path) : NULL;
    CHECK(snprintf(path, sizeof path, "%s:%s", dir, old_path ? old_path : "/usr/bin:/bin") < (int)sizeof path);
    CHECK(setenv("PATH", path, 1) == 0 && setenv("FIPS_NDP_PID", pid_fifo, 1) == 0 && setenv("FIPS_NDP_GATE", gate, 1) == 0);
    ndp_fixture f = {0};
    fipsd_gw_net net; fipsd_gw_net_init(&net, "lan0", "fd01::/112", NULL, NULL);
    fipsd_gw_ndp ndp; CHECK(fipsd_gw_ndp_init(&ndp, &net) == 0);
    fipsd_gw_pool_event running = ndp_add(1), queued = ndp_add(2);
    fipsd_gw_rules_nat_ready(running.rules);
    CHECK(fipsd_gw_ndp_submit(&ndp, &running, ndp_spawn, &f) == 0);
    CHECK(fipsd_gw_ndp_submit(&ndp, &queued, ndp_spawn, &f) == 0);
    struct pollfd p = {.fd = fd, .events = POLLIN};
    CHECK(poll(&p, 1, 5000) == 1 && (p.revents & POLLIN));
    char pid_text[32] = {0};
    CHECK(read(fd, pid_text, sizeof pid_text - 1) > 0);
    pid_t pid = (pid_t)strtol(pid_text, NULL, 10); CHECK(pid > 1);
    fipsd_gw_ndp_stop(&ndp, nsync_time_now());
    ndp_join(&f);
    CHECK(kill(pid, 0) != 0 && errno == ESRCH);
    CHECK(!fipsd_gw_rules_wait(running.rules, NULL, 0) && !fipsd_gw_rules_wait(queued.rules, NULL, 0));
    fipsd_gw_rules_unref(running.rules); fipsd_gw_rules_unref(queued.rules);
    fipsd_gw_ndp_clear(&ndp);
    fipsd_gw_net_cleanup(&net);
    fipsd_gw_net_clear(&net);
    CHECK((old_path ? setenv("PATH", old_path, 1) : unsetenv("PATH")) == 0);
    free(old_path);
    unsetenv("FIPS_NDP_PID"); unsetenv("FIPS_NDP_GATE");
    close(fd); unlink(ip); unlink(pid_fifo); unlink(gate); CHECK(rmdir(dir) == 0);
}
int gw_suite_net(void)
{
    RUN(ndp_parallelizes_independent_addresses_but_orders_a_removal);
    RUN(ndp_abort_reaps_ip_before_cleanup);
    RUN(proxy_ndp_is_on_when_all_or_the_lan_interface_sets_it);
    RUN(ipv6_forwarding_is_read_from_the_sysctl);
    RUN(proxy_ndp_failures_log_once_per_change_of_outcome);
    RUN(the_ip_commands_are_upstreams_and_benign_failures_pass);
    RUN(cleanup_removes_this_runs_entries_the_pools_leftovers_and_the_route);
    RUN(the_sweep_removes_only_entries_inside_the_pool);
    RUN(a_cut_listing_is_swept_again);
    RUN(forwards_routed_into_the_mesh_are_warned_about);
    RUN(conntrack_keys_load_and_are_named);
    RUN(the_spawn_runner_reports_status_and_stderr);
    RUN(the_interface_wait_returns_at_once_for_an_existing_link);
    return 0;
}
