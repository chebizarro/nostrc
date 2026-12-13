#define _DARWIN_C_SOURCE 1
#define _POSIX_C_SOURCE 200809L
#include "node/netmon.h"
#include "transport/presence.h"
#include "select.h"
#include <arpa/inet.h>
#include <assert.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#if defined(_WIN32)
#include <process.h>
#endif

static fipsd_network_snapshot *sample(bool up, uint8_t ip)
{
    fipsd_network_snapshot *s = calloc(1, sizeof(*s)); assert(s);
    s->interface_count = 1; s->address_count = 1;
    s->interfaces[0] = (fipsd_interface){.name = "test0", .index = 42, .up = up};
    s->addresses[0] = (fipsd_interface_address){.index = 42, .ip = {.bytes = {10, 1, 1, ip}, .width = 4}, .prefix = 24};
    return s;
}
static fipsd_network_snapshot *injected_read(void *arg)
{ void *value; assert(go_channel_receive(arg, &value) == 0); return value; }
static unsigned round_events(fipsd_netmon *m, uint64_t generation, bool backstop)
{
    unsigned kinds = 0;
    for (;;) {
        void *value; assert(go_channel_receive(fipsd_netmon_events(m), &value) == 0);
        fipsd_netmon_event *e = value;
        assert(e->generation == generation && e->backstop == backstop);
        kinds |= 1u << e->kind; bool done = e->kind == FIPSD_NETWORK_REFRESH || e->kind == FIPSD_NETWORK_READ_FAILED;
        free(e); if (done) return kinds;
    }
}
static void injected(void)
{
    GoChannel *wake = go_channel_create(1), *reads = go_channel_create(8), *ticks = go_channel_create(1); assert(wake && reads && ticks);
    assert(go_channel_send(reads, sample(true, 1)) == 0);
    fipsd_netmon_source source = {.injected = true, .wake = wake, .read = injected_read, .user = reads, .ticks = ticks};
    fipsd_netmon *m = fipsd_netmon_create(&source); assert(m);
    fipsd_runtime_config cfg; fipsd_runtime_config_default(&cfg); cfg.workers = 2; cfg.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&cfg); assert(rt && fipsd_runtime_start(rt) == 0);
    assert(fipsd_netmon_start(m, rt, 1) == 0 && fipsd_netmon_fd(m) == -1 && !fipsd_netmon_native(m));
    assert(round_events(m, 1, false) == ((1u << FIPSD_INTERFACE_UP) | (1u << FIPSD_INTERFACE_ADDR_CHANGE) | (1u << FIPSD_NETWORK_REFRESH)));
    GoRefPtr retained = fipsd_netmon_snapshot(m); assert(retained.ptr);
    assert(((fipsd_network_snapshot *)retained.ptr)->onlink.count == 1);
    assert(go_channel_send(reads, sample(true, 2)) == 0); assert(go_channel_send(wake, m) == 0);
    assert(round_events(m, 2, false) == ((1u << FIPSD_INTERFACE_ADDR_CHANGE) | (1u << FIPSD_NETWORK_REFRESH)));
    assert(go_channel_send(reads, sample(false, 2)) == 0); assert(go_channel_send(wake, m) == 0);
    assert(round_events(m, 3, false) == ((1u << FIPSD_INTERFACE_DOWN) | (1u << FIPSD_NETWORK_REFRESH)));
    GoRefPtr now = fipsd_netmon_snapshot(m); assert(((fipsd_network_snapshot *)now.ptr)->onlink.count == 0);
    assert(((fipsd_network_snapshot *)retained.ptr)->onlink.count == 1); go_refptr_release(&now);
    fipsd_network_snapshot *bad = sample(true, 9); bad->failed = true;
    assert(go_channel_send(reads, bad) == 0); assert(go_channel_send(wake, m) == 0);
    assert(round_events(m, 4, false) == (1u << FIPSD_NETWORK_READ_FAILED));
    now = fipsd_netmon_snapshot(m); assert(((fipsd_network_snapshot *)now.ptr)->generation == 3);
    go_refptr_release(&now); go_refptr_release(&retained);
    /* Deterministic injected backstop; native smoke separately waits for the real Ticker. */
    assert(go_channel_send(reads, sample(true, 2)) == 0);
    assert(go_channel_send(ticks, m) == 0);
    assert(round_events(m, 4, true) == ((1u << FIPSD_INTERFACE_UP) | (1u << FIPSD_NETWORK_REFRESH)));
    fipsd_netmon_stop(m); fipsd_runtime_shutdown(rt); assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    fipsd_netmon_destroy(m); fipsd_runtime_destroy(rt); go_channel_unref(wake); go_channel_unref(reads); go_channel_unref(ticks);
}
#if defined(__APPLE__) || defined(__FreeBSD__)
static void ifconfig_check(const fipsd_network_snapshot *s)
{
    /* Independent native command cross-check: each reported IP and mask must
     * occur in read_system, including loopback. No interface modification. */
    FILE *f = popen("/sbin/ifconfig -a", "r"); assert(f);
    char line[1024], name[64] = ""; size_t matched = 0;
    while (fgets(line, sizeof(line), f)) {
        if (line[0] != '\t' && line[0] != ' ') {
            char *colon = strchr(line, ':');
            if (colon && (size_t)(colon - line) < sizeof(name)) { memcpy(name, line, (size_t)(colon - line)); name[colon - line] = 0; }
        }
        char ip[256]; unsigned prefix = 0; int family = 0;
        unsigned mask;
        if (sscanf(line, " inet %255s netmask 0x%x", ip, &mask) == 2) {
            family = AF_INET; prefix = (unsigned)__builtin_popcount(mask);
        } else if (sscanf(line, " inet6 %255s prefixlen %u", ip, &prefix) == 2) family = AF_INET6;
        if (!family) continue;
        char *scope = strchr(ip, '%'); if (scope) *scope = 0;
        uint8_t bytes[16] = {0}; assert(inet_pton(family, ip, bytes) == 1);
        uint32_t index = if_nametoindex(name); bool found = false;
        for (size_t i = 0; i < s->address_count; ++i) {
            const fipsd_interface_address *a = &s->addresses[i];
            if (a->index == index && a->ip.width == (family == AF_INET ? 4 : 16) &&
                a->prefix == prefix && !memcmp(a->ip.bytes, bytes, a->ip.width)) found = true;
        }
        if (!found) fprintf(stderr, "ifconfig mismatch: %s %s/%u\n", name, ip, prefix);
        assert(found); ++matched;
    }
    assert(pclose(f) == 0 && matched > 0);
    printf("ifconfig cross-check: %zu address/prefix matches\n", matched);
}
#endif
static void native(void)
{
    fipsd_network_snapshot *s = fipsd_onlink_read_system(); assert(s && !s->failed && !fips_onlink_read_failed(&s->onlink));
    bool loopback = false;
    for (size_t i = 0; i < s->interface_count; ++i) {
        const fipsd_interface *iface = &s->interfaces[i];
        printf("interface %s index=%u up=%d\n", iface->name, iface->index, iface->up);
        if (iface->loopback) loopback = true;
        for (size_t j = 0; j < s->address_count; ++j) if (s->addresses[j].index == iface->index) {
            char ip[INET6_ADDRSTRLEN]; const fipsd_interface_address *a = &s->addresses[j];
            assert(inet_ntop(a->ip.width == 4 ? AF_INET : AF_INET6, a->ip.bytes, ip, sizeof(ip)));
            printf("  %s/%u\n", ip, a->prefix);
        }
    }
    assert(loopback && s->address_count > 0);
#if defined(__APPLE__) || defined(__FreeBSD__)
    assert(if_nametoindex("lo0") && if_nametoindex("en0"));
    ifconfig_check(s);
#endif
    free(s);
    fipsd_netmon *m = fipsd_netmon_create(NULL); assert(m);
    fipsd_runtime_config cfg; fipsd_runtime_config_default(&cfg); cfg.workers = 2; cfg.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&cfg); assert(rt && fipsd_runtime_start(rt) == 0);
    const uint64_t period_secs = 5;
    uint64_t started = fipsd_transport_now_ms();
    assert(fipsd_netmon_start(m, rt, period_secs) == 0);
    assert(fipsd_netmon_native(m)); /* this smoke MUST exercise native backend */
#if !defined(_WIN32)
    assert(fipsd_netmon_fd(m) >= 0);
#endif
    bool tick = false;
    while (!tick) {
        void *value; assert(go_channel_receive(fipsd_netmon_events(m), &value) == 0);
        fipsd_netmon_event *e = value;
        tick = e->kind == FIPSD_NETWORK_REFRESH && e->backstop; free(e);
    }
    /* The configured period starts after the timestamp. The existing CTest
     * timeout bounds a missing tick; arbitrary native wakes are not ticks. */
    assert(fipsd_transport_now_ms() - started >= period_secs * 1000);
    fipsd_netmon_stop(m); fipsd_runtime_shutdown(rt); assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    fipsd_netmon_destroy(m); fipsd_runtime_destroy(rt);
    puts("native kernel source + default 5 s backstop: ok");
}
#if defined(_WIN32)
/* test_node_netmon_win32.c */
bool test_netmon_elevated(void);
uint32_t test_netmon_loopback_address(bool add, const uint8_t ip[16], uint32_t *index);
/* Await the address change by notification. The deadline is only a
 * failure watchdog, so the caller can remove the address even on failure. */
static bool notified_change(fipsd_netmon *m, uint32_t index, const uint8_t ip[16], bool added)
{
    uint64_t deadline = fipsd_transport_now_ms() + 10000;
    uint64_t now;
    while ((now = fipsd_transport_now_ms()) < deadline) {
        void *value = NULL;
        GoSelectCase event = {GO_SELECT_RECEIVE, fipsd_netmon_events(m), NULL, &value};
        GoSelectResult result = go_select_timeout(&event, 1, deadline - now);
        if (result.selected_case != 0 || !result.ok) return false;
        fipsd_netmon_event *e = value;
        bool found = e->kind == FIPSD_INTERFACE_ADDR_CHANGE && e->index == index, backstop = e->backstop;
        free(e);
        if (!found) continue;
        GoRefPtr ref = fipsd_netmon_snapshot(m);
        const fipsd_network_snapshot *snapshot = ref.ptr;
        assert(snapshot);
        bool present = false;
        for (size_t i = 0; i < snapshot->address_count; ++i) {
            const fipsd_interface_address *a = &snapshot->addresses[i];
            if (a->index == index && a->ip.width == 16 && !memcmp(a->ip.bytes, ip, 16)) {
                present = true; break;
            }
        }
        go_refptr_release(&ref);
        if (present == added) return !backstop;
    }
    return false;
}
/* nostrc-cz1sk: a real change wakes the monitor through IP Helper's
 * notifications, not the configured backstop. Elevated and opt-in, as
 * the other Windows privileged smokes: it adds and removes a 2001:db8::/32
 * documentation address on the loopback interface. */
static int change(void)
{
    const char *opt = getenv("FIPSD_TUN_PRIVILEGED_SMOKE");
    if (!test_netmon_elevated() || !opt || strcmp(opt, "1")) {
        puts("SKIP: adding a loopback address needs an elevated token and FIPSD_TUN_PRIVILEGED_SMOKE=1");
        return 77;
    }
    fipsd_netmon *m = fipsd_netmon_create(NULL); assert(m);
    fipsd_runtime_config cfg; fipsd_runtime_config_default(&cfg); cfg.workers = 2; cfg.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&cfg); assert(rt && fipsd_runtime_start(rt) == 0);
    /* Longer than the 30 s CTest bound: a timer refresh cannot pass this
     * smoke. The native scenario exercises the backstop separately. */
    assert(fipsd_netmon_start(m, rt, 60) == 0 && fipsd_netmon_native(m));
    /* Finish the initial read before mutating the interface: baseline
     * discovery of the loopback interface is not an IP Helper notification. */
    assert(round_events(m, 1, false) & (1u << FIPSD_NETWORK_REFRESH));
    uint32_t pid = (uint32_t)_getpid();
    uint8_t ip[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0xf1, 0x95, 0, 0, 0, 0,
                      (uint8_t)(pid >> 24), (uint8_t)(pid >> 16), (uint8_t)(pid >> 8), (uint8_t)pid};
    uint32_t index = 0;
    uint32_t code = test_netmon_loopback_address(true, ip, &index);
    if (code) { fprintf(stderr, "CreateUnicastIpAddressEntry: %u\n", (unsigned)code); abort(); }
    bool added = notified_change(m, index, ip, true);
    code = test_netmon_loopback_address(false, ip, &index);
    if (code) { fprintf(stderr, "DeleteUnicastIpAddressEntry: %u\n", (unsigned)code); abort(); }
    bool removed = notified_change(m, index, ip, false);
    assert(added && removed);
    fipsd_netmon_stop(m); fipsd_runtime_shutdown(rt); assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    fipsd_netmon_destroy(m); fipsd_runtime_destroy(rt);
    puts("loopback address change woke the monitor by notification: ok");
    return 0;
}
#endif
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "native")) native();
#if defined(_WIN32)
    else if (argc > 1 && !strcmp(argv[1], "change")) return change();
#endif
    else if (argc > 1) return 2;
    else injected();
    return 0;
}
