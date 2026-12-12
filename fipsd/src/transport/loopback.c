#include "transport/loopback.h"
#include "transport/transport.h"
#include "node/context.h"
#include "select.h"
#include <nsync.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* Each endpoint's sends join its own bounded backlog; one delivery fiber per
 * endpoint moves them into the destination node's events channel and is the
 * only party that ever waits on that channel (nostrc-gptnw). The sender, the
 * node's dispatcher, never parks on another node: two dispatchers each
 * parked on the other's full mailbox was a mutual deadlock under
 * bidirectional bursts. Originated traffic stays lossless: send_ready turns
 * false at OUTQ_HIGH, which holds the node's command mailbox (its producers
 * park on it), and the delivery fiber wakes the node at OUTQ_LOW. The room
 * above OUTQ_HIGH takes what the node is already committed to send (frames
 * sealing in the packet pool, replies to inbound) without loss; only a send
 * into a full backlog fails, counted like a full TCP lane. */
#define OUTQ_CAPACITY 1024u
#define OUTQ_HIGH 64u
#define OUTQ_LOW 32u
_Static_assert(OUTQ_LOW < OUTQ_HIGH && OUTQ_HIGH + 512u <= OUTQ_CAPACITY,
               "the backlog must hold a full packet pool above OUTQ_HIGH");

typedef struct endpoint {
    fipsd_transport transport;
    fipsd_loopback_network *network;
    fips_transport_addr address;
    char name[64];
    uint16_t mtu;
    /* Dispatcher-owned channel/context, borrowed while BOUND; protected by the
     * network mutex because another node's fiber reads them to deliver. */
    GoChannel *events;
    GoContext *root;
    /* Owned between start_async and the next start_async/destroy. outq holds
     * PACKET events whose destination address rides after the payload (see
     * send_frame); quit is closed by stop. own_root is this endpoint's
     * runtime context, kept past stop for the delivery fiber. */
    GoChannel *outq, *quit;
    GoContext *own_root;
    atomic_bool delivering; /* the delivery fiber has not returned */
    atomic_bool held;       /* send_ready answered false: a wake is owed */
    atomic_uint_fast64_t parked;
    fipsd_transport_shared shared;
} endpoint;
struct fipsd_loopback_network {
    nsync_mu mu;
    endpoint *items[FIPSD_LOOPBACK_MAX_ENDPOINTS];
    size_t count;
    fipsd_loopback_filter filter;
    void *filter_user;
};

fipsd_loopback_network *fipsd_loopback_network_create(void)
{
    fipsd_loopback_network *n = calloc(1, sizeof(*n));
    if (n) nsync_mu_init(&n->mu);
    return n;
}
void fipsd_loopback_network_destroy(fipsd_loopback_network *n) { free(n); }
void fipsd_loopback_network_set_filter(fipsd_loopback_network *n, fipsd_loopback_filter f, void *user)
{
    nsync_mu_lock(&n->mu);
    n->filter = f; n->filter_user = user;
    nsync_mu_unlock(&n->mu);
}
static void release_queues(endpoint *e)
{
    void *v = NULL;
    if (e->outq) while (go_channel_try_receive(e->outq, &v) == 0) free(v);
    if (e->outq) go_channel_free(e->outq);
    if (e->quit) go_channel_free(e->quit);
    e->outq = e->quit = NULL;
}
/* The owed SEND_READY into this endpoint's own node. Never parks: a full
 * mailbox already has events that wake the dispatcher to re-ask its gates,
 * and the wake stays owed so the next delivery retries it. */
static void wake(endpoint *e)
{
    nsync_mu_lock(&e->network->mu);
    GoChannel *events = e->events;
    nsync_mu_unlock(&e->network->mu);
    if (!events) return; /* stopped: nobody to wake */
    fipsd_transport_event *w = calloc(1, sizeof *w);
    if (!w) { atomic_store(&e->held, true); return; }
    w->kind = FIPSD_TRANSPORT_SEND_READY; w->id = e->transport.id;
    FIPSD_PERF_STAMP(w);
    if (go_channel_try_send(events, w) != 0) { free(w); atomic_store(&e->held, true); }
}
/* One queued frame into its destination's events channel, parking there if
 * it is full (and `park`): the destination's dispatcher drains it without
 * waiting on any send of its own, so this wait always ends (or either
 * endpoint's stop or root ends it). */
static void deliver(endpoint *e, fipsd_transport_event *ev, bool park)
{
    fipsd_loopback_network *n = e->network;
    fips_transport_addr to;
    memcpy(&to, ev->bytes + ev->size, sizeof to);
    GoChannel *events = NULL, *their_quit = NULL; GoContext *root = NULL; endpoint *destination = NULL;
    nsync_mu_lock(&n->mu);
    for (size_t i = 0; i < n->count; ++i)
        if (fips_transport_addr_equal(&n->items[i]->address, &to)) {
            destination = n->items[i];
            events = destination->events; root = destination->root; ev->id = destination->transport.id;
            their_quit = destination->quit;
        }
    nsync_mu_unlock(&n->mu);
    size_t len = ev->size;
    int rc = -1;
    if (events && root && !go_context_is_canceled(root)) {
        FIPSD_PERF_STAMP(ev);
        rc = go_channel_try_send(events, ev);
        if (rc != 0 && park) {
            atomic_fetch_add(&e->parked, 1);
            void *v = NULL;
            GoSelectCase cases[] = {{GO_SELECT_RECEIVE, go_context_done(e->own_root), NULL, &v},
                {GO_SELECT_RECEIVE, e->quit, NULL, &v}, {GO_SELECT_RECEIVE, go_context_done(root), NULL, &v},
                {GO_SELECT_RECEIVE, their_quit, NULL, &v}, {GO_SELECT_SEND, events, ev, NULL}};
            rc = go_select(cases, 5) == 4 ? 0 : -1;
        }
    }
    if (rc != 0) { free(ev); fipsd_transport_stats_error(&e->shared.stats, true); return; }
    fipsd_transport_stats_recv(&destination->shared.stats, len);
}
static void delivery(void *arg)
{
    endpoint *e = arg;
    for (;;) {
        /* The backlog first: frames sent before stop (a drain's Disconnect)
         * are not lost to a select that happens to pick quit. */
        void *v = NULL;
        if (go_channel_try_receive(e->outq, &v) != 0) {
            GoSelectCase cases[] = {{GO_SELECT_RECEIVE, go_context_done(e->own_root), NULL, &v},
                {GO_SELECT_RECEIVE, e->quit, NULL, &v}, {GO_SELECT_RECEIVE, e->outq, NULL, &v}};
            if (go_select(cases, 3) != 2 || !v) break;
        }
        deliver(e, v, true);
        if (atomic_load(&e->held) && go_channel_get_depth(e->outq) <= OUTQ_LOW &&
            atomic_exchange(&e->held, false))
            wake(e);
    }
    /* Stopped: what is still queued leaves only where there is room now,
     * as a closing socket's send buffer would, without waiting. */
    void *v = NULL;
    while (go_channel_try_receive(e->outq, &v) == 0) deliver(e, v, false);
    atomic_store(&e->delivering, false);
}
static int start_async(fipsd_transport *t, fipsd_runtime *rt, const fipsd_node_context *c, GoChannel *events)
{
    (void)c;
    endpoint *e = t->user;
    if (atomic_load(&e->delivering)) return -1;
    release_queues(e);
    e->outq = go_channel_create(OUTQ_CAPACITY); e->quit = go_channel_create(1);
    e->own_root = fipsd_runtime_context(rt);
    atomic_store(&e->held, false);
    atomic_store(&e->delivering, true);
    if (!e->outq || !e->quit || fipsd_runtime_spawn(rt, delivery, e) != 0) {
        atomic_store(&e->delivering, false);
        release_queues(e);
        return -1;
    }
    nsync_mu_lock(&e->network->mu);
    e->events = events; e->root = e->own_root;
    nsync_mu_unlock(&e->network->mu);
    fipsd_presence_facts facts = {.valid = true, .exists = true, .up = true, .medium = FIPS_PATH_Unknown};
    fipsd_presence_bound(&e->shared.presence, facts, fipsd_transport_now_ms());
    atomic_store(&e->shared.started, true);
    atomic_store(&e->shared.state, FIPSD_TRANSPORT_BOUND);
    return 0;
}
static void stop(fipsd_transport *t)
{
    endpoint *e = t->user;
    atomic_store(&e->shared.state, FIPSD_TRANSPORT_STOPPED);
    fipsd_presence_transition(&e->shared.presence, FIPSD_ABSENT, fipsd_transport_now_ms());
    nsync_mu_lock(&e->network->mu);
    e->events = NULL; e->root = NULL;
    nsync_mu_unlock(&e->network->mu);
    if (e->quit && !go_channel_is_closed(e->quit)) go_channel_close(e->quit);
}
static fipsd_transport_state state(const fipsd_transport *t)
{ const endpoint *e = t->user; return (fipsd_transport_state)atomic_load(&e->shared.state); }
static uint16_t mtu(const fipsd_transport *t, const fips_transport_addr *a)
{ (void)a; const endpoint *e = t->user; return e->mtu; }
/* Dispatcher-only (no send_concurrent). Never parks: the frame joins this
 * endpoint's backlog and the delivery fiber does any waiting. */
static int send_frame(fipsd_transport *t, const fips_transport_addr *to, const uint8_t *bytes, size_t len)
{
    endpoint *e = t->user;
    fipsd_loopback_network *n = e->network;
    if (len > e->mtu) { atomic_fetch_add(&e->shared.stats.mtu_exceeded, 1); return -1; }
    if (atomic_load(&e->shared.state) != FIPSD_TRANSPORT_BOUND || !to) { fipsd_transport_stats_error(&e->shared.stats, true); return -1; }
    bool bound = false;
    fipsd_loopback_filter filter; void *user;
    nsync_mu_lock(&n->mu);
    for (size_t i = 0; i < n->count; ++i)
        if (fips_transport_addr_equal(&n->items[i]->address, to))
            bound = n->items[i]->events && n->items[i]->root;
    filter = n->filter; user = n->filter_user;
    nsync_mu_unlock(&n->mu);
    if (!bound) { fipsd_transport_stats_error(&e->shared.stats, true); return -1; }
    if (filter && !filter(user, &e->address, to, bytes, len)) {
        atomic_fetch_add(&e->shared.diagnostics.dropped, 1);
        fipsd_transport_stats_sent(&e->shared.stats, len);
        return 0; /* A dropped datagram is a successful send, as on a lossy wire. */
    }
    /* The destination rides after the payload; size excludes it, so the
     * receiving node never sees it. */
    fipsd_transport_event *ev = malloc(sizeof *ev + len + sizeof *to);
    if (!ev) { fipsd_transport_stats_error(&e->shared.stats, true); return -1; }
    memset(ev, 0, sizeof *ev);
    ev->kind = FIPSD_TRANSPORT_PACKET; ev->address = e->address; ev->size = len;
    if (len) memcpy(ev->bytes, bytes, len);
    memcpy(ev->bytes + len, to, sizeof *to);
    if (go_channel_try_send(e->outq, ev) != 0) {
        free(ev);
        fipsd_transport_stats_error(&e->shared.stats, true);
        atomic_fetch_add(&e->shared.diagnostics.data_dropped, 1);
        return -1;
    }
    fipsd_transport_stats_sent(&e->shared.stats, len);
    return 0;
}
static bool send_ready(fipsd_transport *t)
{
    endpoint *e = t->user;
    if (atomic_load(&e->shared.state) != FIPSD_TRANSPORT_BOUND || !e->outq ||
        go_channel_get_depth(e->outq) < OUTQ_HIGH) return true;
    /* Owe the wake before the re-check, so a delivery draining to OUTQ_LOW
     * between the two cannot miss it. */
    atomic_store(&e->held, true);
    return go_channel_get_depth(e->outq) < OUTQ_HIGH;
}
static int discover(fipsd_transport *t)
{
    endpoint *e = t->user;
    fipsd_loopback_network *n = e->network;
    nsync_mu_lock(&n->mu);
    GoChannel *events = e->events; GoContext *root = e->root;
    fips_transport_addr others[FIPSD_LOOPBACK_MAX_ENDPOINTS]; size_t count = 0;
    for (size_t i = 0; i < n->count; ++i) if (n->items[i] != e) others[count++] = n->items[i]->address;
    nsync_mu_unlock(&n->mu);
    if (!events || !root) return -1;
    for (size_t i = 0; i < count; ++i) {
        if (fipsd_transport_emit(events, root, NULL, FIPSD_TRANSPORT_DISCOVERED,
                                 t->id, &others[i], NULL, 0) != 0) return -1;
    }
    return 0;
}
static void network_changed(fipsd_transport *t, const struct fipsd_netmon_event *e) { (void)t; (void)e; }
static const fipsd_transport_ops ops = {.start_async = start_async, .stop = stop, .state = state,
    .mtu = mtu, .send = send_frame, .discover = discover, .network_changed = network_changed,
    .send_ready = send_ready};

fipsd_transport *fipsd_loopback_transport_create(fipsd_loopback_network *n, fips_transport_id id,
                                                 const char *name, const char *address, uint16_t mtu_bytes)
{
    if (!n || !name || !address || strlen(name) >= sizeof(((endpoint *)0)->name)) return NULL;
    endpoint *e = calloc(1, sizeof(*e));
    if (!e) return NULL;
    if (fips_transport_addr_from_string(address, strlen(address), &e->address) != FIPS_OK) { free(e); return NULL; }
    strcpy(e->name, name);
    e->network = n; e->mtu = mtu_bytes ? mtu_bytes : 1280;
    e->transport = (fipsd_transport){.ops = &ops, .id = id, .type = "loopback", .name = e->name,
        .auto_connect = true, .accept_connections = true, .user = e};
    fipsd_transport_shared_init(&e->transport, &e->shared, false);
    atomic_init(&e->delivering, false); atomic_init(&e->held, false); atomic_init(&e->parked, 0);
    nsync_mu_lock(&n->mu);
    bool ok = n->count < FIPSD_LOOPBACK_MAX_ENDPOINTS;
    for (size_t i = 0; ok && i < n->count; ++i)
        if (fips_transport_addr_equal(&n->items[i]->address, &e->address)) ok = false;
    if (ok) n->items[n->count++] = e;
    nsync_mu_unlock(&n->mu);
    if (!ok) { free(e); return NULL; }
    return &e->transport;
}
void fipsd_loopback_transport_destroy(fipsd_transport *t)
{
    if (!t) return;
    endpoint *e = t->user;
    fipsd_loopback_network *n = e->network;
    nsync_mu_lock(&n->mu);
    for (size_t i = 0; i < n->count; ++i) if (n->items[i] == e) {
        n->items[i] = n->items[--n->count]; break;
    }
    nsync_mu_unlock(&n->mu);
    release_queues(e);
    free(e);
}
const fips_transport_addr *fipsd_loopback_transport_address(const fipsd_transport *t)
{ return &((const endpoint *)t->user)->address; }
uint64_t fipsd_loopback_transport_sent(const fipsd_transport *t)
{ return atomic_load(&((const endpoint *)t->user)->shared.stats.packets_sent); }
uint64_t fipsd_loopback_transport_dropped(const fipsd_transport *t)
{ return atomic_load(&((const endpoint *)t->user)->shared.diagnostics.dropped); }
uint64_t fipsd_loopback_transport_parked(const fipsd_transport *t)
{ return atomic_load(&((const endpoint *)t->user)->parked); }
