/* libfipsnode: configuration, lifecycle, logging and events
 * (nostrc-n64iq.7/.8). The node is fipsd's assembly with the userspace TCP
 * stack (assembly.h) in a runtime of its own, run on a library thread. */
#define _POSIX_C_SOURCE 200809L
#include "embed/internal.h"
#include "fipsnode-version.h"
#include "host_os.h"
#include "node/acl.h"
#include "node/status.h"
#include "nostr/runtime.h"
#include <fips/identity/local.h>
#include <fips/identity/peer.h>
#include <fips/transport/types.h>
#include <errno.h>
#include <signal.h>
#include <sodium.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <winsock2.h>
#endif

#define MODULE "fipsnode"
#define EVENT_QUEUE 1024u
#define NOTICE_QUEUE 1024u

/* One node per process: the scheduler and the userspace stack are process-wide. */
static _Atomic(fips_node *) the_node;

unsigned fips_node_abi_version(void) { return FIPS_NODE_ABI_VERSION; }
const char *fips_node_version(void) { return FIPSNODE_VERSION; }

/* ---- configuration ---- */

int fips_node_config_new(fips_node_config **out)
{
    if (!out) return EINVAL;
    fips_node_config *c = calloc(1, sizeof *c);
    if (!c) return ENOMEM;
    c->log_level = FIPS_LOG_INFO;
    *out = c;
    return 0;
}

void fips_node_config_free(fips_node_config *c)
{
    if (!c) return;
    if (c->yaml) { sodium_memzero(c->yaml, c->yaml_len); free(c->yaml); }
    sodium_memzero(c->key, sizeof c->key);
    free(c->state_dir);
    free(c);
}

int fips_node_config_set_yaml(fips_node_config *c, const char *yaml, size_t len)
{
    if (!c || !yaml) return EINVAL;
    if (!len) len = strlen(yaml);
    char *copy = malloc(len + 1);
    if (!copy) return ENOMEM;
    memcpy(copy, yaml, len); copy[len] = 0;
    if (c->yaml) { sodium_memzero(c->yaml, c->yaml_len); free(c->yaml); }
    c->yaml = copy; c->yaml_len = len;
    return 0;
}

int fips_node_config_set_secret_key(fips_node_config *c, const uint8_t key[32])
{
    if (!c || !key) return EINVAL;
    memcpy(c->key, key, sizeof c->key);
    c->has_key = true;
    return 0;
}

int fips_node_config_set_state_dir(fips_node_config *c, const char *path)
{
    if (!c) return EINVAL;
    char *copy = NULL;
    if (path && !(copy = strdup(path))) return ENOMEM;
    free(c->state_dir);
    c->state_dir = copy;
    return 0;
}

int fips_node_config_set_log(fips_node_config *c, fips_log_fn fn, void *ctx, fips_log_level max_level)
{
    if (!c || (unsigned)max_level > FIPS_LOG_TRACE) return EINVAL;
    c->log = fn; c->log_ctx = ctx; c->log_level = max_level;
    return 0;
}

int fips_node_config_set_workers(fips_node_config *c, int workers)
{
    if (!c || workers < 0 || workers > 64) return EINVAL;
    c->workers = workers;
    return 0;
}

int fips_node_config_set_stop_bounds(fips_node_config *c, unsigned quiesce_ms, unsigned grace_ms)
{
    if (!c) return EINVAL;
    c->quiesce_ms = quiesce_ms; c->grace_ms = grace_ms;
    return 0;
}

int fips_node_config_set_lan_report_only(fips_node_config *c, bool enabled)
{
    if (!c) return EINVAL;
    c->lan_report_only = enabled;
    return 0;
}

/* ---- logging: fipsd's logger with a sink that hands records to the host ---- */

static fips_log_level level_of(const char *name, size_t len)
{
    static const char *const names[] = {"ERROR", "WARN", "INFO", "DEBUG", "TRACE"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i)
        if (strlen(names[i]) == len && !memcmp(names[i], name, len)) return (fips_log_level)i;
    return FIPS_LOG_INFO;
}
/* A line is "<timestamp> <LEVEL> <module>: <message>\n" (log.h). */
static int log_write(void *ctx, const char *line, size_t len)
{
    fips_node *node = ctx;
    if (!node->log_fn) return 0;
    char buf[FIPSD_LOG_LINE_MAX + 1];
    if (len > FIPSD_LOG_LINE_MAX) len = FIPSD_LOG_LINE_MAX;
    memcpy(buf, line, len); buf[len] = 0;
    while (len && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) buf[--len] = 0;
    char *p = strchr(buf, ' ');
    if (!p) { node->log_fn(node->log_ctx, FIPS_LOG_INFO, "fipsd", buf); return 0; }
    while (*p == ' ') ++p;
    char *level = p;
    while (*p && *p != ' ') ++p;
    fips_log_level lv = level_of(level, (size_t)(p - level));
    while (*p == ' ') ++p;
    char *module = p, *sep = strstr(p, ": ");
    const char *message = p;
    if (sep) { *sep = 0; message = sep + 2; } else module = "fipsd";
    node->log_fn(node->log_ctx, lv, module, message);
    return 0;
}

/* ---- events ---- */

static void overflow_event(void *item, uint32_t dropped)
{
    fips_event *e = item;
    memset(e, 0, sizeof *e);
    e->kind = FIPS_EVENT_OVERFLOW; e->value = dropped;
}

static void post(fips_node *node, fips_event_kind kind, uint32_t value)
{
    fips_event e = {.kind = kind, .value = value};
    (void)fipsnode_wake_push(&node->events, &e);
}

static void lan_changed(void *user)
{
    fips_node *node = user;
    nsync_mu_lock(&node->mu);
    if (node->state == FIPS_NODE_STARTING) node->lan_changed_before_start = true;
    else if (node->state == FIPS_NODE_RUNNING || node->state == FIPS_NODE_DEGRADED)
        post(node, FIPS_EVENT_LAN_CHANGED, 0);
    nsync_mu_unlock(&node->mu);
}

static void post_peer(fips_node *node, fips_event_kind kind, const fips_node_addr *peer, uint32_t value)
{
    fips_event e = {.kind = kind, .value = value};
    fips_ipv6_address a = fipsd_ipv6_peer_address(peer);
    memcpy(e.ipv6, a.bytes, 16);
    (void)fipsnode_npub_of(node, e.ipv6, e.npub);
    (void)fipsnode_wake_push(&node->events, &e);
}

/* The running node's state from the supervisor's latest snapshot: READY is
 * RUNNING; DEGRADED, or every transport gone (FAILED while running), is
 * DEGRADED; any other phase (starting, draining, stopping) leaves `current`.
 * A failed Nostr rendezvous (ABI 5) makes a READY node DEGRADED too. */
static fips_node_state running_state(fips_node *node, fips_node_state current, fips_rendezvous_state rendezvous)
{
    GoRefPtr ref = fipsd_node_status_load(fipsd_node_status_slot(fipsd_assembly_node(node->assembly)));
    const fipsd_node_status *st = ref.ptr;
    fips_node_state state = current;
    if (st && st->state == FIPSD_NODE_READY) state = FIPS_NODE_RUNNING;
    else if (st && (st->state == FIPSD_NODE_DEGRADED || st->state == FIPSD_NODE_FAILED)) state = FIPS_NODE_DEGRADED;
    go_refptr_release(&ref);
    if (state == FIPS_NODE_RUNNING && rendezvous == FIPS_RENDEZVOUS_FAILED) state = FIPS_NODE_DEGRADED;
    return state;
}

/* Under node->mu, while the node runs: the rendezvous's health, read once
 * for both the report and the state (each change is published before its
 * token, so a later one brings the notice fiber back); one the host has not
 * been told of becomes FIPS_EVENT_RENDEZVOUS. */
static fips_rendezvous_state report_rendezvous(fips_node *node)
{
    fipsd_nostr_health h;
    fips_rendezvous_state now = fipsnode_rendezvous(node, &h);
    if (now != node->rendezvous_seen || h.advert != node->advert_seen) {
        node->rendezvous_seen = now; node->advert_seen = h.advert;
        post(node, FIPS_EVENT_RENDEZVOUS, (uint32_t)now);
    }
    return now;
}

/* A status snapshot was published: a running node follows it, and a change
 * between RUNNING and DEGRADED becomes FIPS_EVENT_STATE. Before the start
 * path has set RUNNING/DEGRADED, and once a stop has begun, nothing changes. */
static void follow_state(fips_node *node)
{
    nsync_mu_lock(&node->mu);
    if (node->state == FIPS_NODE_RUNNING || node->state == FIPS_NODE_DEGRADED) {
        fips_node_state now = running_state(node, node->state, report_rendezvous(node));
        if (now != node->state) {
            node->state = now;
            post(node, FIPS_EVENT_STATE, (uint32_t)now);
        }
    }
    nsync_mu_unlock(&node->mu);
}

static void on_notice(fips_node *node, const fipsd_node_notice *n)
{
    switch (n->kind) {
    case FIPSD_NOTICE_LINK_UP: post_peer(node, FIPS_EVENT_PEER_UP, &n->peer, 0); break;
    case FIPSD_NOTICE_LINK_DOWN: post_peer(node, FIPS_EVENT_PEER_DOWN, &n->peer, 0); break;
    case FIPSD_NOTICE_SESSION_UP: post_peer(node, FIPS_EVENT_SESSION_UP, &n->peer, 0); break;
    case FIPSD_NOTICE_SESSION_DOWN: post_peer(node, FIPS_EVENT_SESSION_DOWN, &n->peer, 0); break;
    case FIPSD_NOTICE_HANDSHAKE_FAILED: post_peer(node, FIPS_EVENT_HANDSHAKE_FAILED, &n->peer, 0); break;
    case FIPSD_NOTICE_PATH_MTU:
        post_peer(node, FIPS_EVENT_PATH_MTU, &n->peer, n->value > UINT32_MAX ? UINT32_MAX : (uint32_t)n->value);
        break;
    default: break;
    }
}

/* The shim passes the node's notices through to this fiber, which turns the
 * ones a host cares about into events; the lifecycle's status publications
 * and the rendezvous's health changes drive the node's state (follow_state).
 * It parks on those channels and the runtime's cancellation; it never polls. */
static void notice_fiber(void *arg)
{
    fips_node *node = arg;
    GoChannel *done = go_context_done(fipsd_runtime_context(node->runtime));
    GoChannel *changed = fipsd_node_status_changed(fipsd_assembly_node(node->assembly));
    GoChannel *health = fipsd_nostr_runtime_health_changed(fipsd_assembly_rendezvous(node->assembly));
    const fipsd_ipv6_shim *shim = fipsd_assembly_shim(node->assembly);
    uint64_t lost = 0;
    for (;;) {
        void *v = NULL, *d = NULL, *token = NULL;
        GoSelectCase cases[] = {{GO_SELECT_RECEIVE, node->notices, NULL, &v}, {GO_SELECT_RECEIVE, done, NULL, &d},
                                {GO_SELECT_RECEIVE, changed, NULL, &token}, {GO_SELECT_RECEIVE, health, NULL, &token}};
        int i = go_select(cases, health ? 4 : changed ? 3 : 2);
        if (i == 2 || i == 3) { follow_state(node); continue; }
        if (i == 0 && v) {
            /* The shim drops notices only while this channel is full, so the
             * notices still queued then bring the fiber back here to report
             * the loss: the host re-reads the status it can no longer track. */
            uint64_t now = shim ? fipsd_ipv6_shim_counters_read(shim).passthrough_drops : 0;
            if (now > lost) {
                post(node, FIPS_EVENT_OVERFLOW, now - lost > UINT32_MAX ? UINT32_MAX : (uint32_t)(now - lost));
                lost = now;
            }
            on_notice(node, v);
            fipsd_node_notice_free(v);
            continue;
        }
        if (i != 0 || go_channel_is_closed(node->notices)) break;
    }
}

static int events_start(fipsd_subsystem *self, fipsd_runtime *rt)
{
    return fipsd_runtime_spawn(rt, notice_fiber, self->user);
}
static void events_stop(fipsd_subsystem *self, fipsd_runtime *rt)
{
    (void)rt;
    fips_node *node = self->user;
    nsync_mu_lock(&node->mu);
    node->spawn_closed = true;
    nsync_mu_unlock(&node->mu);
}

/* ---- lifecycle ---- */

static void set_error(char *error, size_t len, const char *fmt, const char *detail)
{
    if (error && len) snprintf(error, len, fmt, detail ? detail : "");
}

/* The configured peers' node addresses, for fips_peer_status.configured. */
static void load_configured(fips_node *node)
{
    const fipsd_config_value *peers = fipsd_config_get(node->config, "peers");
    size_t n = fipsd_config_count(peers);
    node->configured = n ? calloc(n, sizeof *node->configured) : NULL;
    if (!node->configured) return;
    for (size_t i = 0; i < n; ++i) {
        const char *npub = fipsd_config_string(fipsd_config_member(fipsd_config_at(peers, i), "npub"));
        fips_peer_identity id;
        if (npub && fips_peer_identity_from_npub(node->secp, npub, strlen(npub), &id) == FIPS_IDENTITY_OK)
            node->configured[node->configured_count++] = id.node_addr;
    }
}

/* The identity the configuration names, before start. */
static void load_identity(fips_node *node)
{
    const char *secret = fipsd_config_string(fipsd_config_get(node->config, "node.identity.nsec"));
    fips_identity *id = NULL;
    if (!secret || fips_identity_from_secret_str(node->secp, fipsd_host_os_entropy(), secret, strlen(secret), &id) != FIPS_IDENTITY_OK)
        return;
    fips_ipv6_address a = fips_identity_address(id);
    if (fips_identity_npub(id, node->npub, sizeof node->npub) == FIPS_IDENTITY_OK) {
        memcpy(node->ipv6, a.bytes, 16);
        node->identity_known = true;
    }
    fips_identity_destroy(id);
}

void fipsnode_learn_identity(fips_node *node)
{
    nsync_mu_lock(&node->identity_mu);
    if (node->assembly && !node->identity_known) {
        const fipsd_node_context *c = fipsd_node_get_context(fipsd_assembly_node(node->assembly));
        const fips_identity *id = c ? fipsd_node_identity(c) : NULL;
        if (id && fips_identity_npub(id, node->npub, sizeof node->npub) == FIPS_IDENTITY_OK) {
            fips_ipv6_address a = fips_identity_address(id);
            memcpy(node->ipv6, a.bytes, 16);
            node->identity_known = true;
        }
    }
    nsync_mu_unlock(&node->identity_mu);
}

static void node_free(fips_node *node)
{
    fipsd_runtime_destroy(node->runtime);
    fipsnode_listeners_free(node);
    if (!node->assembly) fipsd_mdns_service_destroy(node->lan);
    fipsd_assembly_destroy(node->assembly);
    if (node->notices) {
        void *v;
        while (go_channel_try_receive(node->notices, &v) == 0) fipsd_node_notice_free(v);
        go_channel_unref(node->notices);
    }
    if (node->snapshots) go_swap_free(node->snapshots);
    fipsnode_wake_destroy(&node->events);
    if (node->secp) fips_identity_destroy_secp(node->secp);
    free(node->configured);
    if (node->log) {
        if (fipsd_log_default() == node->log) fipsd_log_set_default(NULL);
        fipsd_log_destroy(node->log);
    }
#if defined(_WIN32)
    WSACleanup();
#endif
    fips_node *self = node;
    (void)atomic_compare_exchange_strong(&the_node, &self, NULL);
    sodium_memzero(node, sizeof *node);
    free(node);
}

/* The host's YAML, then the library's own layer: the host's secret key. */
static fipsd_config *parse_config(const fips_node_config *c, fipsd_config_log *held)
{
    /* The library's own layer, over the host's: the native API is a socket
     * on the filesystem (the embedding rules: no control socket, no files),
     * and the host's secret key wins over any nsec in the YAML. */
    char override[192] = "node: {native_api: {enabled: false}}\n";
    if (!c->lan_report_only && c->has_key) {
        char hex[65];
        sodium_bin2hex(hex, sizeof hex, c->key, sizeof c->key);
        snprintf(override, sizeof override,
                 "node: {native_api: {enabled: false}, identity: {nsec: '%s', persistent: true}}\n", hex);
        sodium_memzero(hex, sizeof hex);
    }
    const char *layers[2] = {c->yaml ? c->yaml : "", override};
    size_t lens[2] = {c->yaml ? c->yaml_len : 0, strlen(override)};
    fipsd_config *config = fipsd_config_parse_layers(layers, lens, 2, held);
    sodium_memzero(override, sizeof override);
    return config;
}

int fips_node_create(const fips_node_config *c, fips_node **out, char *error, size_t error_len)
{
    if (error && error_len) error[0] = 0;
    if (!c || !out) { set_error(error, error_len, "%s", "no configuration"); return EINVAL; }
    if (sodium_init() < 0) return EIO;
    fips_node *node = calloc(1, sizeof *node);
    if (!node) return ENOMEM;
    fips_node *none = NULL;
    if (!atomic_compare_exchange_strong(&the_node, &none, node)) {
        free(node);
        set_error(error, error_len, "%s", "another node exists in this process");
        return EBUSY;
    }
#if defined(_WIN32)
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { atomic_store(&the_node, NULL); free(node); return EIO; }
#endif
    node->state = FIPS_NODE_CREATED;
    node->events.rd = node->events.wr = GOF_INVALID_SOCKET;
    node->log_fn = c->log; node->log_ctx = c->log_ctx;
    fipsd_log_sink sink = {.write = log_write, .ctx = node};
    node->log = fipsd_log_create((fipsd_log_level)c->log_level, &sink);
    int r = node->log ? fipsnode_wake_init(&node->events, sizeof(fips_event), EVENT_QUEUE, overflow_event) : ENOMEM;
    if (r) { node_free(node); return r; }
    /* The library's records go to the host from here on (one node per process). */
    fipsd_log_set_default(node->log);
    if (fips_identity_init_secp(fipsd_host_os_entropy(), &node->secp) != FIPS_IDENTITY_OK) { node_free(node); return ENOMEM; }

    fipsd_config_log held = {0};
    fipsd_config *config = parse_config(c, &held);
    fipsd_config_log_replay(&held, node->log);
    if (!config) {
        set_error(error, error_len, "%s", held.error[0] ? held.error : "invalid configuration");
        fipsd_config_log_clear(&held);
        node_free(node);
        return EINVAL;
    }
    fipsd_config_log_clear(&held);
    if (!c->lan_report_only && c->state_dir) {
        size_t n = strlen(c->state_dir) + 16;
        char *allow = malloc(n), *deny = malloc(n), *hosts = malloc(n);
        bool ok = allow && deny && hosts;
        if (ok) {
            snprintf(allow, n, "%s/peers.allow", c->state_dir);
            snprintf(deny, n, "%s/peers.deny", c->state_dir);
            snprintf(hosts, n, "%s/hosts", c->state_dir);
            ok = fipsd_config_enable_acl(config, &(fipsd_acl_paths){.allow = allow, .deny = deny, .hosts = hosts});
        }
        free(allow); free(deny); free(hosts);
        if (!ok) { fipsd_config_free(config); node_free(node); return ENOMEM; }
    }
    node->config = config;
    node->snapshots = go_swap_create(config, fipsd_config_free);
    if (!node->snapshots) { fipsd_config_free(config); node_free(node); return ENOMEM; }
    if (c->lan_report_only) {
        const fipsd_netmon_source *source = NULL;
#if defined(FIPSNODE_TEST_SEAMS)
        source = c->lan_source;
#endif
        node->lan = fipsd_mdns_report_create(node->snapshots, node->secp, source);
        if (!node->lan) {
            r = errno;
            set_error(error, error_len, "%s", "could not create the report-only mDNS browser");
            node_free(node);
            return r;
        }
    } else {
        load_identity(node);
        load_configured(node);

        node->notices = go_channel_create(NOTICE_QUEUE);
        if (!node->notices) { node_free(node); return ENOMEM; }
        fipsd_assembly_options options = {.userspace_stack = true, .quiesce_ms = c->quiesce_ms, .notices = node->notices};
        node->assembly = fipsd_assembly_create_with(config, node->snapshots, &options);
        if (!node->assembly) { node_free(node); return ENOMEM; }
        if (!fipsd_assembly_handlers(node->assembly) || !fipsd_assembly_ustack(node->assembly)) {
            set_error(error, error_len, "%s", "the node or its userspace TCP stack could not be built");
            node_free(node);
            return EIO;
        }
        fipsd_nostr_runtime *rendezvous = fipsd_assembly_rendezvous(node->assembly);
        fipsd_nostr_runtime_defer_early_offers(rendezvous);
        node->rendezvous_seen = rendezvous ? FIPS_RENDEZVOUS_CONNECTING : FIPS_RENDEZVOUS_NONE;
        node->events_subsystem = (fipsd_subsystem){.name = "fipsnode-events", .start = events_start,
                                                   .stop = events_stop, .user = node};
        node->lan = fipsd_assembly_mdns(node->assembly);
    }
    if (node->lan) {
        r = fipsd_mdns_enable_snapshot(node->lan, lan_changed, node);
        if (r) { node_free(node); return r; }
#if defined(FIPSNODE_TEST_SEAMS)
        if (c->lan_io) fipsd_mdns_service_set_io(node->lan, c->lan_io);
#endif
    }
    fipsd_runtime_config_default(&node->runtime_config);
    node->runtime_config.workers = c->workers;
    node->runtime_config.grace_ms = c->grace_ms;
    node->runtime_config.handle_signals = false;
    node->runtime_config.ignore_worker_env = true;
    *out = node;
    return 0;
}

/* The runtime thread: starts the runtime (so the scheduler's workers inherit
 * this thread's signal mask), reports the outcome to fips_node_start() with
 * its event already queued, runs until a stop, and reports the end. */
static void *runtime_thread(void *arg)
{
    fips_node *node = arg;
#if !defined(_WIN32)
    sigset_t all;
    sigfillset(&all);
    /* Synchronous faults must still reach their handlers. */
    sigdelset(&all, SIGSEGV); sigdelset(&all, SIGBUS); sigdelset(&all, SIGFPE); sigdelset(&all, SIGILL);
    (void)pthread_sigmask(SIG_BLOCK, &all, NULL);
#endif
    int started = fipsd_runtime_start(node->runtime);
    if (started == 0 && node->assembly) {
        fipsd_assembly_started(node->assembly);
        fipsnode_learn_identity(node);
    }
    /* The state and STARTED come from the supervisor's snapshot read under
     * node->mu, the lock follow_state() takes: a change published meanwhile
     * is either in this read or followed afterwards, never lost. */
    nsync_mu_lock(&node->mu);
    node->thread_reported = true;
    node->start_result = started == 0 ? 0 : EIO;
    if (started == 0) {
        /* STARTED first; a rendezvous health change the notice fiber saw
         * before RUNNING is told right after it. */
        fipsd_nostr_health h;
        node->state = node->assembly ? running_state(node, FIPS_NODE_RUNNING, fipsnode_rendezvous(node, &h)) : FIPS_NODE_RUNNING;
        post(node, FIPS_EVENT_STARTED, node->state == FIPS_NODE_DEGRADED ? 1u : 0u);
        if (node->lan_changed_before_start) post(node, FIPS_EVENT_LAN_CHANGED, 0);
        if (report_rendezvous(node) == FIPS_RENDEZVOUS_FAILED && node->state == FIPS_NODE_RUNNING) {
            node->state = FIPS_NODE_DEGRADED;
            post(node, FIPS_EVENT_STATE, (uint32_t)node->state);
        }
    } else {
        node->state = FIPS_NODE_FAILED;
        post(node, FIPS_EVENT_STOPPED, EIO);
    }
    bool degraded = node->state == FIPS_NODE_DEGRADED;
    nsync_cv_broadcast(&node->cv);
    nsync_mu_unlock(&node->mu);
    if (started != 0) { FIPSD_ERROR(MODULE, "start-up failed"); return NULL; }
    if (node->assembly) FIPSD_INFO(MODULE, "node %s running%s", node->npub, degraded ? " (degraded)" : "");
    int status = fipsd_runtime_run(node->runtime);
    if (status != FIPSD_RUN_OK) FIPSD_WARN(MODULE, "the stop did not complete within the grace period");
    nsync_mu_lock(&node->mu);
    node->state = FIPS_NODE_STOPPED;
    nsync_cv_broadcast(&node->cv);
    nsync_mu_unlock(&node->mu);
    post(node, FIPS_EVENT_STOPPED, 0);
    return NULL;
}

int fips_node_start(fips_node *node)
{
    if (!node) return EINVAL;
    nsync_mu_lock(&node->mu);
    if (node->started) { nsync_mu_unlock(&node->mu); return EALREADY; }
    node->started = true;
    node->state = FIPS_NODE_STARTING;
    nsync_mu_unlock(&node->mu);
    fipsd_subsystem *after_host[] = {&node->events_subsystem};
    node->runtime = fipsd_runtime_create(&node->runtime_config);
    pthread_t thread;
    memset(&thread, 0, sizeof thread);
    int r = 0;
    if (!node->runtime) {
        r = ENOMEM;
    } else if ((node->assembly ? fipsd_assembly_register(node->assembly, node->runtime, after_host, 1) :
                fipsd_runtime_register(node->runtime, fipsd_mdns_service_subsystem(node->lan))) != 0) {
        FIPSD_ERROR(MODULE, "start-up failed: a configured piece is missing");
        r = EIO;
    } else if ((r = pthread_create(&thread, NULL, runtime_thread, node)) != 0 && r != ENOMEM) {
        r = EAGAIN; /* EPERM, EINVAL: the documented "no runtime thread" */
    }
    if (r) post(node, FIPS_EVENT_STOPPED, EIO);
    else FIPSNODE_SEAM(after_thread_create, node);
    /* The thread is published, and the start done, under node->mu (nostrc-w66or):
     * a stop waits for start_done, so it never sees a runtime the thread
     * reported running without the thread it must join. */
    nsync_mu_lock(&node->mu);
    if (r) {
        node->start_result = r;
        node->state = FIPS_NODE_FAILED;
    } else {
        node->thread = thread;
        node->thread_created = true;
        while (!node->thread_reported) nsync_cv_wait(&node->cv, &node->mu);
        r = node->start_result;
    }
    node->start_done = true;
    nsync_cv_broadcast(&node->cv);
    nsync_mu_unlock(&node->mu);
    return r;
}

fipsd_runtime *fipsnode_running_runtime(fips_node *node)
{
    nsync_mu_lock(&node->mu);
    bool running = node->state == FIPS_NODE_RUNNING || node->state == FIPS_NODE_DEGRADED;
    nsync_mu_unlock(&node->mu);
    return running ? node->runtime : NULL;
}

int fips_node_stop(fips_node *node, unsigned flags)
{
    if (!node || flags > FIPS_NODE_STOP_IMMEDIATE) return EINVAL;
    nsync_mu_lock(&node->mu);
    while (node->started && !node->start_done) {
        FIPSNODE_SEAM(stop_waiting, node);
        nsync_cv_wait(&node->cv, &node->mu);
    }
    /* One caller stops and joins; any other waits for it. A runtime that
     * ended by itself, or a thread whose start failed, is joined all the same. */
    while (node->stopping) nsync_cv_wait(&node->cv, &node->mu);
    bool join = node->thread_created && !node->joined;
    bool stop = join && (node->state == FIPS_NODE_RUNNING || node->state == FIPS_NODE_DEGRADED);
    if (stop) node->state = FIPS_NODE_STOPPING;
    if (join) node->stopping = true;
    nsync_mu_unlock(&node->mu);
    if (!join) return 0;
    if (stop && flags == FIPS_NODE_STOP_IMMEDIATE) fipsd_runtime_shutdown(node->runtime);
    else if (stop) fipsd_runtime_drain(node->runtime);
    (void)pthread_join(node->thread, NULL);
    nsync_mu_lock(&node->mu);
    node->joined = true; node->stopping = false;
    if (node->state == FIPS_NODE_STOPPING) node->state = FIPS_NODE_STOPPED;
    nsync_cv_broadcast(&node->cv);
    nsync_mu_unlock(&node->mu);
    return 0;
}

void fips_node_destroy(fips_node *node)
{
    if (!node) return;
    (void)fips_node_stop(node, FIPS_NODE_STOP_GRACEFUL);
    node_free(node);
}

/* ---- runtime peers (nostrc-5ectc): the rendezvous runtime holds them ---- */

/* The peer's x-only key; false for an npub that does not decode. */
static bool peer_key(fips_node *node, const char *npub, fips_peer_identity *id)
{
    return npub && fips_peer_identity_from_npub(node->secp, npub, strlen(npub), id) == FIPS_IDENTITY_OK;
}

int fips_node_peer_add(fips_node *node, const char *npub, unsigned flags)
{
    fips_peer_identity id;
    if (!node || flags || !peer_key(node, npub, &id)) return EINVAL;
    nsync_mu_lock(&node->identity_mu);
    bool self = node->identity_known && !memcmp(node->ipv6, id.address.bytes, 16);
    nsync_mu_unlock(&node->identity_mu);
    if (self) return EINVAL;
    fipsd_nostr_runtime *rendezvous = fipsd_assembly_rendezvous(node->assembly);
    if (!rendezvous) return ENOTSUP;
    /* Under node->mu: an add either precedes a stop or is refused by it. A
     * failed rendezvous (ABI 5) has no actor to follow the peer. */
    fipsd_nostr_health h;
    nsync_mu_lock(&node->mu);
    int r = ENETDOWN;
    if (!node->stopping && node->state != FIPS_NODE_STOPPING && node->state != FIPS_NODE_STOPPED &&
        node->state != FIPS_NODE_FAILED && fipsnode_rendezvous(node, &h) != FIPS_RENDEZVOUS_FAILED)
        r = fipsd_nostr_runtime_add_peer(rendezvous, id.pubkey.bytes);
    nsync_mu_unlock(&node->mu);
    return r;
}

int fips_node_peer_remove(fips_node *node, const char *npub)
{
    fips_peer_identity id;
    if (!node || !peer_key(node, npub, &id)) return EINVAL;
    fipsd_nostr_runtime *rendezvous = fipsd_assembly_rendezvous(node->assembly);
    if (!rendezvous) return ENOTSUP;
    fipsd_nostr_health h;
    nsync_mu_lock(&node->mu);
    int r = 0;
    if (!node->stopping && node->state != FIPS_NODE_STOPPING && node->state != FIPS_NODE_STOPPED &&
        node->state != FIPS_NODE_FAILED && fipsnode_rendezvous(node, &h) != FIPS_RENDEZVOUS_FAILED)
        r = fipsd_nostr_runtime_remove_peer(rendezvous, id.pubkey.bytes);
    nsync_mu_unlock(&node->mu);
    return r;
}

/* ---- connecting to an address (nostrc-zgxad): the control `connect` ---- */

int fips_node_peer_connect(fips_node *node, const char *npub, const char *transport,
                           const char *addr, unsigned flags, fips_connect_outcome *outcome)
{
    fips_peer_identity id;
    fips_transport_addr text;
    /* Transport names and addresses are bounded UTF-8 (as every transport
     * address is): anything else names nothing, whatever the transport. */
    if (!node || flags || !transport || !*transport || !addr || !*addr || !peer_key(node, npub, &id) ||
        fips_transport_addr_from_string(transport, strlen(transport), &text) != FIPS_OK ||
        fips_transport_addr_from_string(addr, strlen(addr), &text) != FIPS_OK) return EINVAL;
    if (!node->assembly) return ENOTSUP;
    nsync_mu_lock(&node->identity_mu);
    bool self = node->identity_known && !memcmp(node->ipv6, id.address.bytes, 16);
    nsync_mu_unlock(&node->identity_mu);
    if (self) return EINVAL;
    /* The runtime outlives a stop until fips_node_destroy(); its context
     * ends with the stop, which releases the wait below. */
    fipsd_runtime *rt = fipsnode_running_runtime(node);
    if (!rt) return ENETDOWN;
    fipsd_peer_connect_outcome o;
    int r = fipsd_node_handlers_peer_connect(fipsd_assembly_handlers(node->assembly), npub, transport, addr,
        fipsd_runtime_context(rt), &o);
    if (r) return r;
    fips_connect_outcome done;
    switch (o) {
    case FIPSD_PEER_CONNECT_DIALING: case FIPSD_PEER_CONNECT_REFRESHED: done = FIPS_CONNECT_DIALING; break;
    case FIPSD_PEER_CONNECT_HELD: done = FIPS_CONNECT_HELD; break;
    case FIPSD_PEER_CONNECT_LIVE: done = FIPS_CONNECT_PEER_LIVE; break;
    case FIPSD_PEER_CONNECT_CANDIDATE: done = FIPS_CONNECT_PATH_CANDIDATE; break;
    case FIPSD_PEER_CONNECT_NO_TRANSPORT: return ENODEV;
    case FIPSD_PEER_CONNECT_BAD_PEER: case FIPSD_PEER_CONNECT_BAD_ADDRESS: return EINVAL;
    case FIPSD_PEER_CONNECT_BARRED: return EPERM;
    default: return ECONNREFUSED;
    }
    if (outcome) *outcome = done;
    return 0;
}

int fips_node_lan_snapshot(fips_node *node, fips_lan_snapshot *out)
{
    if (!node || !out) return EINVAL;
    nsync_mu_lock(&node->mu);
    bool running = node->state == FIPS_NODE_RUNNING || node->state == FIPS_NODE_DEGRADED;
    int r = running ? fipsd_mdns_snapshot(node->lan, out) : ENETDOWN;
    nsync_mu_unlock(&node->mu);
    return r;
}

int fips_node_event_fd(fips_node *node, fips_socket_t *out)
{
    if (!node || !out) return EINVAL;
    *out = (fips_socket_t)node->events.rd;
    return 0;
}

int fips_node_next_event(fips_node *node, fips_event *out)
{
    if (!node || !out) return EINVAL;
    int r = fipsnode_wake_pop(&node->events, out);
    return r == ECANCELED ? EAGAIN : r;
}
