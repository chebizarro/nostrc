#include "config/key_file.h"
#include "instr/recorder.h"
#include "instr/writer.h"
#include "node/perf_profile.h"
#include "node/context.h"
#include "config/config.h"
#include "peer/dispatcher.h"
#include "host_os.h"
#include "log.h"
#include "blocking_executor.h"
#include "select.h"
#include <libgo/fiber.h>
#include <sodium.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

struct fipsd_node_context {
    GoSwap *configs;
    GoRefPtr initial;
    fips_identity *identity;
    fips_secp *secp;
    uint8_t epoch[8];
    fips_instant started_at;
    fipsd_peer_dispatcher peers;
    fipsd_netmon *netmon;
    fipsd_worker_set *workers;
};
typedef struct transport_child {
    struct fipsd_node *node;
    fipsd_transport *transport;
} transport_child;
struct fipsd_node {
    fipsd_node_context context;
    fipsd_node_options options;
    fipsd_transport_registry registry;
    transport_child transports[FIPSD_TRANSPORT_MAX];
    fipsd_lifecycle *lifecycle;
    fipsd_runtime *runtime;
    CancelContextResult dispatcher_cancel;
    GoChannel *transport_events, *dispatch_stop, *dispatch_done, *workers_done;
    GoChannel *drain_begin, *peers_cleared; /* lifecycle drain seam -> dispatcher */
    size_t transport_offset, worker_child, netmon_child;
    bool attached;
};
const fips_identity *fipsd_node_identity(const fipsd_node_context *c) { return c->identity; }
const fips_secp *fipsd_node_secp(const fipsd_node_context *c) { return c->secp; }
const uint8_t *fipsd_node_startup_epoch(const fipsd_node_context *c) { return c->epoch; }
GoRefPtr fipsd_node_config(const fipsd_node_context *c) { return go_swap_load(c->configs); }
GoRefPtr fipsd_node_network(const fipsd_node_context *c) { return fipsd_netmon_snapshot(c->netmon); }
fipsd_netmon *fipsd_node_netmon(const fipsd_node_context *c) { return c->netmon; }
GoRefPtr fipsd_node_peers(const fipsd_node_context *c) { return fipsd_peer_table_snapshot_load(c->peers.table); }
GoChannel *fipsd_node_peer_commands(const fipsd_node_context *c) { return c->peers.inbox; }
int fipsd_node_dispatch_crypto(const fipsd_node_context *c, fipsd_crypto_job *j)
{ return fipsd_worker_set_dispatch(c->workers, j); }
int fipsd_node_run_crypto_inline(const fipsd_node_context *c, fipsd_crypto_job *j)
{ return fipsd_worker_set_run_inline(c->workers, j); }
_Static_assert(offsetof(struct fipsd_node, context) == 0, "context is the node's first member");
/* A few queued events are not a backlog (nostrc-u19cz.14). A receive batch
 * is queued at once, and the next native datagram is often already waiting
 * when the dispatcher wakes; demanding empty queues sent ~99% of the jobs at a
 * moderate rate to a worker, at a condvar wake plus a completion wake each,
 * several times the AEAD. Running a job here delays those few events by one
 * AEAD. A real backlog (saturation keeps these queues at 32 and more) still
 * hands jobs to workers, and a shard's first handoff keeps the rest of its
 * burst there: run_inline refuses while that worker has jobs in flight. */
bool fipsd_node_dispatch_backlog(const fipsd_node_context *c)
{
    const fipsd_node *n = (const fipsd_node *)c;
    GoChannel *queues[] = {fipsd_worker_set_results(c->workers), n->transport_events, c->peers.inbox,
        n->options.command ? n->options.commands : NULL};
    size_t queued = 0;
    for (size_t i = 0; i < sizeof queues / sizeof *queues; ++i)
        if (queues[i] && (queued += go_channel_get_depth(queues[i])) > FIPSD_NODE_INLINE_BACKLOG) return true;
    return false;
}
static void noop(void *arg) { (void)arg; }
static int config_start(void *arg, fipsd_runtime *rt)
{
    fipsd_node *n = arg; n->runtime = rt;
    FIPSD_PERF_START();
    n->context.initial = go_swap_load(n->context.configs);
    return n->context.initial.ptr ? 0 : -1;
}
static void *identity_load(void *arg)
{
    fipsd_node *n = arg;
    fipsd_node_context *c = &n->context;
    fips_entropy entropy = fipsd_host_os_entropy();
    if (fips_identity_init_secp(entropy, &c->secp) != FIPS_IDENTITY_OK) return NULL;
    /* fips.key beside the loaded config, or the embedding host's key for a
     * configuration parsed from memory (config/key_file.h, nostrc-z5fxs). */
    if (fipsd_identity_resolve(c->initial.ptr, c->secp, entropy, &c->identity, NULL) != 0) return NULL;
    entropy.fill(entropy.ctx, c->epoch, sizeof(c->epoch));
    fips_clock clock = fipsd_host_os_clock(); c->started_at = clock.now(clock.ctx);
    return c;
}
static int identity_start(void *arg, fipsd_runtime *rt)
{
    (void)rt; fipsd_node *n = arg;
    if (!n->context.initial.ptr) return -1;
    return go_blocking_submit(identity_load, n) ? 0 : -1;
}
static int registry_start(void *arg, fipsd_runtime *rt)
{ (void)rt; fipsd_node *n = arg; n->registry.sealed = true; return 0; }
static int transport_start(void *arg, fipsd_runtime *rt)
{
    transport_child *c = arg;
    if (!c->node->context.identity) return -1;
    return c->transport->ops->start_async(c->transport, rt, &c->node->context,
                                         c->node->transport_events);
}
static bool transport_absent(void *arg)
{ transport_child *c = arg; return c->transport->ops->state(c->transport) == FIPSD_TRANSPORT_ABSENT; }
static void transport_stop(void *arg)
{ transport_child *c = arg; c->transport->ops->stop(c->transport); }
static int netmon_start(void *arg, fipsd_runtime *rt)
{
    fipsd_node *n = arg;
    uint64_t poll_interval_secs = fipsd_config_uint(fipsd_config_get(n->context.initial.ptr, "node.netmon.poll_interval_secs"));
    return fipsd_netmon_start(n->context.netmon, rt, poll_interval_secs);
}
static void netmon_stop(void *arg)
{ fipsd_node *n = arg; fipsd_netmon_stop(n->context.netmon); }
static bool effects(void *arg, fipsd_active_peer *peer, const fipsd_peer_actions *actions)
{
    (void)arg; (void)peer; (void)actions;
    FIPSD_ERROR("node", "peer protocol effects require the node handlers (node/handlers/handlers.h)");
    return false;
}
static void notify(fipsd_node *n, fipsd_node_event_kind kind, size_t child)
{
    fipsd_node_event *event = malloc(sizeof(*event));
    if (!event) { fipsd_runtime_shutdown(n->runtime); return; }
    *event = (fipsd_node_event){.kind = kind, .child = child};
    /* Never block the dispatcher on its own downstream supervision queue. */
    if (go_channel_try_send(fipsd_lifecycle_inbox(n->lifecycle), event) != 0) {
        free(event);
        if (!go_context_is_canceled(fipsd_runtime_context(n->runtime)))
            fipsd_runtime_shutdown(n->runtime);
    }
}
/* Events serviced per wake before timers and the publish step run once. */
#define FIPSD_DISPATCH_BATCH 64u
typedef struct dispatch_state {
    GoChannel *network, *results, *inbox, *commands, *drain;
    bool failed, draining;
} dispatch_state;
/* Drain entry on the dispatcher fiber: hand the live peer set to the drain
 * hook, which sends each the shutdown Disconnect. */
static void drain_peers(fipsd_node *n)
{
    fipsd_peer_table *table = n->context.peers.table;
    size_t count = fipsd_peer_table_count(table);
    fips_node_addr *peers = count ? calloc(count, sizeof(*peers)) : NULL;
    if (count && !peers) { FIPSD_WARN("node", "drain: no memory for the peer set; detach disconnects"); return; }
    for (size_t i = 0; i < count; ++i)
        peers[i] = fipsd_active_peer_info(fipsd_peer_table_at(table, i))->identity.node_addr;
    n->options.drain(n->options.user, peers, count);
    free(peers);
}
static void dispatch_one(fipsd_node *n, dispatch_state *s, int selected, void *value);
/* Originated traffic also waits for every transport's send backlog
 * (nostrc-gptnw): sends never park the dispatcher on a peer's mailbox. */
static bool admits_commands(fipsd_node *n)
{
    for (size_t i = 0; i < n->registry.count; ++i)
        if (!fipsd_transport_send_ready(n->registry.items[i])) return false;
    return !n->options.command_ready || n->options.command_ready(n->options.user);
}
static bool admits_transport(fipsd_node *n)
{ return !n->options.transport_ready || n->options.transport_ready(n->options.user); }
static void dispatch(void *arg)
{
    gof_set_name("fipsd-dispatch"); /* FipsdNodeStackBudgetTest finds it by name */
    gof_set_role(FIPSD_ROLE_DISPATCH);
    fipsd_node *n = arg;
    fipsd_node_context *c = &n->context;
    dispatch_state s = {.network = fipsd_netmon_events(c->netmon), .results = fipsd_worker_set_results(c->workers),
        .inbox = c->peers.inbox, .commands = n->options.command ? n->options.commands : NULL,
        .drain = n->options.drain ? n->drain_begin : NULL};
    void *user = n->options.user;
    bool attached = n->attached;
    for (;;) {
        void *value = NULL, *cancel = NULL, *output = NULL;
        GoChannel *out = !s.failed && n->options.output_ready && n->options.output_sent ?
            n->options.output_ready(user, &output) : NULL;
        /* Gated mailboxes stay unread; crypto completions and available host
         * output wake this select. On failure, drain transport ownership
         * regardless of admission; no further frames enter the handlers. */
        GoSelectCase cases[] = {
            {GO_SELECT_RECEIVE, n->dispatch_stop, NULL, &cancel},
            {GO_SELECT_RECEIVE, (s.failed || admits_transport(n)) ? n->transport_events : NULL, NULL, &value},
            {GO_SELECT_RECEIVE, s.network, NULL, &value},
            {GO_SELECT_RECEIVE, s.results, NULL, &value},
            {GO_SELECT_RECEIVE, s.inbox, NULL, &value},
            {GO_SELECT_RECEIVE, admits_commands(n) ? s.commands : NULL, NULL, &value},
            {GO_SELECT_RECEIVE, s.drain, NULL, &cancel},
            {GO_SELECT_SEND, out, output, NULL},
            {GO_SELECT_RECEIVE, n->options.output_changed, NULL, &cancel}};
        fips_instant now = c->peers.clock.now(c->peers.clock.ctx);
        /* One select multiplexes every source with the nearest stored deadline:
         * peer machines/links and the handlers' timer wheel. A failed node
         * only drains owned work until lifecycle closes the inputs. */
        uint64_t timeout = s.failed ? UINT64_MAX : fipsd_peer_dispatcher_wait_ms(&c->peers, now);
        if (!s.failed && n->options.wait_ms) {
            uint64_t w = n->options.wait_ms(user, now);
            if (w < timeout) timeout = w;
        }
        int selected;
        if (timeout == UINT64_MAX) selected = go_select(cases, sizeof cases / sizeof *cases);
        else selected = go_select_timeout(cases, sizeof cases / sizeof *cases, timeout).selected_case;
        if (selected == 0) break;
        if (selected == 8) selected = -1; /* just re-evaluate output/admission */
        if (selected == 7) {
            n->options.output_sent(user);
            selected = -1;
        }
        if (selected == 6) {
            s.drain = NULL; s.draining = true; /* closed: once */
            if (!s.failed) drain_peers(n);
            selected = -1; /* service the timers and the cleared check below */
        }
        if (selected > 0 && !value) {
            /* Disabled closed channels must not create a busy select loop. */
            if (selected == 2) s.network = NULL;
            if (selected == 3) { s.results = NULL; go_channel_close(n->workers_done); }
            if (selected == 4) s.inbox = NULL;
            if (selected == 5) s.commands = NULL;
            continue;
        }
        if (selected >= 0) dispatch_one(n, &s, selected, value);
        /* Service the burst already queued, bounded, before timers and the
         * publish step: completions first so slabs return ahead of new
         * admissions, then packets, peer commands, and originated sends while
         * the pool has headroom. Closed sources fall through to the select. */
        for (unsigned left = FIPSD_DISPATCH_BATCH - 1; left && !s.failed; --left) {
            void *v = NULL; int source;
            if (s.results && go_channel_try_receive(s.results, &v) == 0 && v) source = 3;
            else if (admits_transport(n) && go_channel_try_receive(n->transport_events, &v) == 0 && v) source = 1;
            else if (s.inbox && go_channel_try_receive(s.inbox, &v) == 0 && v) source = 4;
            else if (s.commands && admits_commands(n) && go_channel_try_receive(s.commands, &v) == 0 && v) source = 5;
            else break;
            dispatch_one(n, &s, source, v);
        }
        FIPSD_INSTR_GATE(timer_on);
        FIPSD_INSTR_BEGIN(timer_on, timer_start);
        if (!s.failed && !fipsd_peer_dispatcher_service(&c->peers)) s.failed = true;
        FIPSD_INSTR_END(timer_on, timer_start, DRIVE_PEER_TIMERS);
        if (!s.failed && n->options.poll && !n->options.poll(user, c->peers.clock.now(c->peers.clock.ctx))) s.failed = true;
        /* upstream rx loop: "Drain complete: all peers cleared". Once. */
        if (s.draining && (s.failed || !fipsd_peer_table_count(c->peers.table))) {
            go_channel_close(n->peers_cleared); s.draining = false;
        }
        /* A ready select does not park this cooperative fiber. Give socket
         * readers/writers and other nodes a turn even under sustained input. */
        gof_yield();
        if (s.failed) {
            /* Keep draining owned work until lifecycle closes the inputs and
             * observes result EOF. A failed handler must not strand workers
             * behind a full completion queue during shutdown. */
            fipsd_runtime_shutdown(n->runtime);
        }
    }
    /* Close before drain so a racing producer either succeeds into the drain
     * or observes closed and keeps ownership. */
    go_channel_close(c->peers.inbox);
    void *left = NULL;
    while (go_channel_try_receive(c->peers.inbox, &left) == 0) fipsd_peer_command_discard(left);
    if (attached && n->options.detach) n->options.detach(user);
    go_channel_close(n->dispatch_done);
}
static void dispatch_one(fipsd_node *n, dispatch_state *s, int selected, void *value)
{
    fipsd_node_context *c = &n->context;
    void *user = n->options.user;
    bool failed = s->failed;
    if (selected == 1) {
        fipsd_transport_event *e = value;
        FIPSD_PERF_WAIT(e, TRANSPORT_QUEUE_WAIT);
        fipsd_transport *t = fipsd_transport_find(&n->registry, e->id);
        if (!t) failed = true;
        else if (e->kind == FIPSD_TRANSPORT_SEND_READY) {
            /* A wake only: the next select re-asks admits_commands. */
        } else if (e->kind == FIPSD_TRANSPORT_BECAME_ABSENT ||
                 e->kind == FIPSD_TRANSPORT_BECAME_PRESENT || e->kind == FIPSD_TRANSPORT_EXITED) {
            for (size_t i = 0; i < n->registry.count; ++i) if (n->registry.items[i] == t)
                notify(n, e->kind == FIPSD_TRANSPORT_EXITED ? FIPSD_NODE_EXITED :
                    e->kind == FIPSD_TRANSPORT_BECAME_ABSENT ? FIPSD_NODE_ABSENT : FIPSD_NODE_PRESENT,
                    n->transport_offset + i);
        } else if (e->kind != FIPSD_TRANSPORT_MEDIUM_CHANGED && !failed)
            failed = !n->options.transport_event || !n->options.transport_event(user, e);
        if (!failed && n->options.network_event &&
            (e->kind == FIPSD_TRANSPORT_BECAME_PRESENT || e->kind == FIPSD_TRANSPORT_BECAME_ABSENT ||
             e->kind == FIPSD_TRANSPORT_MEDIUM_CHANGED)) {
            fipsd_netmon_event facts = {.transport = e->id,
                .kind = e->kind == FIPSD_TRANSPORT_BECAME_PRESENT ? FIPSD_BINDING_UP :
                    e->kind == FIPSD_TRANSPORT_BECAME_ABSENT ? FIPSD_BINDING_DOWN : FIPSD_BINDING_MEDIUM_CHANGED};
            n->options.network_event(user, &facts);
        }
        free(e);
    } else if (selected == 2) {
        fipsd_netmon_event *e = value;
        if (e->kind == FIPSD_NETWORK_READ_FAILED) {
            FIPSD_WARN("netmon", "interface snapshot read failed");
            notify(n, FIPSD_NODE_ABSENT, n->netmon_child);
        } else if (e->kind == FIPSD_NETWORK_REFRESH) notify(n, FIPSD_NODE_PRESENT, n->netmon_child);
        for (size_t i = 0; i < n->registry.count; ++i) {
            fipsd_transport *t = n->registry.items[i];
            if (t->ops->network_changed) t->ops->network_changed(t, e);
        }
        if (!failed && n->options.network_event) n->options.network_event(user, e);
        free(e);
    } else if (selected == 3) {
        fipsd_crypto_job *j = value;
        if (!failed) failed = !n->options.crypto_result || !n->options.crypto_result(user, j);
        fipsd_crypto_job_destroy(j);
    } else if (selected == 4) {
        if (failed) fipsd_peer_command_discard(value);
        else if (!fipsd_peer_dispatcher_command(&c->peers, value)) failed = true;
    } else if (selected == 5) {
        if (!n->options.command(user, value)) failed = true;
    }
    s->failed = failed;
}
static int dispatcher_start(void *arg, fipsd_runtime *rt)
{
    fipsd_node *n = arg;
    fipsd_node_context *c = &n->context;
    const fipsd_config *cfg = c->initial.ptr;
    fipsd_peer_caps caps = {0};
    if (cfg) {
        caps.peers = (size_t)fipsd_config_uint(fipsd_config_get(cfg, "node.limits.max_peers"));
        caps.links = (size_t)fipsd_config_uint(fipsd_config_get(cfg, "node.limits.max_links"));
        caps.connections = (size_t)fipsd_config_uint(fipsd_config_get(cfg, "node.limits.max_connections"));
    }
    c->peers.table = fipsd_peer_table_create(n->options.peer_capacity, caps, NULL, 0);
    n->dispatcher_cancel = go_context_with_cancel(fipsd_runtime_context(rt));
    c->peers.context = n->dispatcher_cancel.context;
    if (!c->peers.table || !c->peers.context) return -1;
    c->peers.clock = n->options.clock.now ? n->options.clock : fipsd_host_os_clock();
    c->peers.effects = n->options.peer_effects ? n->options.peer_effects : effects;
    c->peers.result = n->options.peer_result; c->peers.user = n->options.user;
    if (!fipsd_peer_table_publish(c->peers.table)) return -1;
    /* Attach before the dispatcher fiber exists: still single-threaded here, so
     * the handlers' first snapshot is published when start returns. */
    if (n->options.attach) {
        fipsd_node_attach a = {.context = c, .peers = &c->peers, .registry = &n->registry,
            .runtime = rt, .cancel = c->peers.context};
        if (!n->options.attach(n->options.user, &a)) { FIPSD_ERROR("node", "handler attach failed"); return -1; }
        n->attached = true;
    }
    return fipsd_runtime_spawn(rt, dispatch, n);
}
static void dispatcher_stop(void *arg)
{
    fipsd_node *n = arg;
    go_channel_close(n->dispatch_stop);
    n->dispatcher_cancel.cancel(n->dispatcher_cancel.context);
    void *value;
    (void)go_channel_receive(n->dispatch_done, &value);
}
static uint64_t drain_window_ms(void *arg)
{
    fipsd_node *n = arg;
    GoRefPtr ref = go_swap_load(n->context.configs);
    uint64_t secs = ref.ptr ? fipsd_config_uint(fipsd_config_get(ref.ptr, "node.drain_timeout_secs")) : 2;
    go_refptr_release(&ref);
    return secs > UINT64_MAX / 1000 ? UINT64_MAX : secs * 1000;
}
static GoChannel *drain_begin(void *arg)
{
    fipsd_node *n = arg;
    go_channel_close(n->drain_begin);
    return n->peers_cleared;
}
static int workers_start(void *arg, fipsd_runtime *rt)
{
    fipsd_node *n = arg;
    size_t live = fipsd_worker_set_start(n->context.workers, rt);
    (void)live;
    return 0; /* short pool stays owned; initial health predicate degrades it */
}
static bool workers_degraded(void *arg)
{ fipsd_node *n = arg; return fipsd_worker_set_live(n->context.workers) < n->options.workers; }
static void workers_stop(void *arg)
{
    fipsd_node *n = arg; fipsd_worker_set_stop(n->context.workers);
    /* Completion EOF is observed by the still-live dispatcher, not stolen by
     * the shutdown actor. This barrier is event-driven and bounded by grace. */
    void *value;
    (void)go_channel_receive(n->workers_done, &value);
}
fipsd_node *fipsd_node_create(GoSwap *configs, const fipsd_node_options *options)
{
    if (!configs) return NULL;
    fipsd_node *n = calloc(1, sizeof(*n));
    if (!n) return NULL;
    if (options) n->options = *options;
    if (!n->options.workers) n->options.workers = 2;
    if (!n->options.queue_capacity) n->options.queue_capacity = 64;
    if (!n->options.peer_capacity) n->options.peer_capacity = 256;
    if (!n->options.crypto_queue_capacity) n->options.crypto_queue_capacity = n->options.queue_capacity;
    n->context.configs = configs;
    n->context.netmon = fipsd_netmon_create(n->options.netmon_source);
    n->context.peers.inbox = go_channel_create(n->options.queue_capacity);
    n->context.workers = fipsd_worker_set_create(n->options.workers, n->options.crypto_queue_capacity);
    n->transport_events = go_channel_create(n->options.queue_capacity);
    n->dispatch_done = go_channel_create(1);
    n->dispatch_stop = go_channel_create(1); n->workers_done = go_channel_create(1);
    n->drain_begin = go_channel_create(1); n->peers_cleared = go_channel_create(1);
    if (!n->context.netmon || !n->context.peers.inbox || !n->context.workers || !n->transport_events ||
        !n->dispatch_done || !n->dispatch_stop || !n->workers_done || !n->drain_begin || !n->peers_cleared) {
        fipsd_node_destroy(n); return NULL;
    }
    return n;
}
fipsd_transport_registry *fipsd_node_transports(fipsd_node *n) { return &n->registry; }
fipsd_subsystem *fipsd_node_subsystem(fipsd_node *n)
{
    if (n->lifecycle) return fipsd_lifecycle_subsystem(n->lifecycle);
    fipsd_node_child children[FIPSD_NODE_MAX_CHILDREN];
    size_t count = 0;
    children[count++] = (fipsd_node_child){.name = "config", .required = true, .start = config_start, .stop = noop, .user = n};
    children[count++] = (fipsd_node_child){.name = "identity", .required = true, .start = identity_start, .stop = noop, .user = n};
    children[count++] = (fipsd_node_child){.name = "registry", .required = true, .start = registry_start, .stop = noop, .user = n};
    n->transport_offset = count;
    for (size_t i = 0; i < n->registry.count; ++i) {
        n->transports[i] = (transport_child){n, n->registry.items[i]};
        children[count++] = (fipsd_node_child){.name = n->registry.items[i]->name, .transport = true,
            .start = transport_start, .stop = transport_stop, .user = &n->transports[i], .absent = transport_absent};
    }
    n->netmon_child = count;
    children[count++] = (fipsd_node_child){.name = "netmon", .required = true, .start = netmon_start, .stop = netmon_stop, .user = n};
    children[count++] = (fipsd_node_child){.name = "dispatcher", .required = true, .start = dispatcher_start, .stop = dispatcher_stop, .user = n};
    n->worker_child = count;
    children[count++] = (fipsd_node_child){.name = "workers", .start = workers_start, .stop = workers_stop, .user = n, .degraded = workers_degraded};
    n->registry.sealed = true;
    n->lifecycle = fipsd_lifecycle_create(children, count);
    if (n->lifecycle && n->options.drain)
        fipsd_lifecycle_set_drain(n->lifecycle, &(fipsd_lifecycle_drain){drain_window_ms, drain_begin, n});
    return n->lifecycle ? fipsd_lifecycle_subsystem(n->lifecycle) : NULL;
}
GoSwap *fipsd_node_status_slot(fipsd_node *n) { return n->lifecycle ? fipsd_lifecycle_status(n->lifecycle) : NULL; }
GoChannel *fipsd_node_status_changed(fipsd_node *n) { return n->lifecycle ? fipsd_lifecycle_status_changed(n->lifecycle) : NULL; }
GoSwap *fipsd_node_context_status(const fipsd_node_context *c)
{
    const fipsd_node *n = (const fipsd_node *)c; /* the context is the node's first member */
    return n->lifecycle ? fipsd_lifecycle_status(n->lifecycle) : NULL;
}
const fipsd_node_context *fipsd_node_get_context(const fipsd_node *n) { return &n->context; }
void fipsd_node_destroy(fipsd_node *n)
{
    if (!n) return;
    FIPSD_INSTR_SHUTDOWN();
    FIPSD_PERF_SHUTDOWN();
    fipsd_lifecycle_destroy(n->lifecycle);
    fipsd_worker_set_destroy(n->context.workers);
    fipsd_netmon_destroy(n->context.netmon);
    if (n->context.peers.table) (void)fipsd_peer_table_destroy(n->context.peers.table);
    if (n->dispatcher_cancel.context) go_context_unref(n->dispatcher_cancel.context);
    if (n->context.peers.inbox) go_channel_unref(n->context.peers.inbox);
    if (n->transport_events) {
        void *e; while (go_channel_try_receive(n->transport_events, &e) == 0) free(e);
        go_channel_unref(n->transport_events);
    }
    if (n->dispatch_done) go_channel_unref(n->dispatch_done);
    if (n->dispatch_stop) go_channel_unref(n->dispatch_stop);
    if (n->workers_done) go_channel_unref(n->workers_done);
    if (n->drain_begin) go_channel_unref(n->drain_begin);
    if (n->peers_cleared) go_channel_unref(n->peers_cleared);
    fips_identity_destroy(n->context.identity); fips_identity_destroy_secp(n->context.secp);
    go_refptr_release(&n->context.initial); sodium_memzero(n->context.epoch, sizeof(n->context.epoch)); free(n);
}
