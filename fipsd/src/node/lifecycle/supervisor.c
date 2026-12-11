#include "node/lifecycle/supervisor.h"
#include <string.h>

static uint64_t bit(size_t child) { return UINT64_C(1) << child; }
static void action(fipsd_node_actions *a, fipsd_node_action_kind kind, size_t child)
{ a->items[a->count++] = (fipsd_node_action){kind, child, 0}; }
/* upstream classify_health: recomputed on every transition in both
 * directions, which is what makes DEGRADED a level rather than a latch. */
static void classify(fipsd_supervisor *s, fipsd_node_actions *a)
{
    fipsd_node_status *st = &s->status;
    if (!(st->up & s->transports) || (st->failed & s->required)) {
        st->state = FIPSD_NODE_FAILED; st->ready = false;
    } else {
        st->state = st->failed || st->absent ? FIPSD_NODE_DEGRADED : FIPSD_NODE_READY;
        st->ready = true;
    }
    action(a, FIPSD_NODE_PUBLISH, 0);
}
int fipsd_supervisor_init(fipsd_supervisor *s, size_t count, uint64_t transports, uint64_t required)
{
    if (count > FIPSD_NODE_MAX_CHILDREN) return -1;
    uint64_t configured = (UINT64_C(1) << count) - 1;
    if ((transports | required) & ~configured) return -1;
    *s = (fipsd_supervisor){.count = count, .configured = configured,
        .transports = transports, .required = required};
    return 0;
}
/* upstream begin_stopping: the one teardown author shared by STOP and the
 * drain's close, so the order is defined once. */
static void stopping(fipsd_supervisor *s, fipsd_node_actions *a)
{
    s->status.state = FIPSD_NODE_STOPPING; s->status.ready = false;
    s->pending = s->owned;
    action(a, FIPSD_NODE_PUBLISH, 0);
    bool transports_done = false;
    for (size_t i = s->count; i > 0; --i) {
        size_t c = i - 1;
        if (s->transports & bit(c)) {
            if (transports_done) continue;
            for (size_t t = 0; t < s->count; ++t)
                if (s->transports & s->pending & bit(t)) action(a, FIPSD_NODE_STOP_CHILD, t);
            transports_done = true;
        } else if (s->pending & bit(c)) action(a, FIPSD_NODE_STOP_CHILD, c);
    }
    if (!s->pending) { s->status.state = FIPSD_NODE_STOPPED; action(a, FIPSD_NODE_PUBLISH, 0); }
}
static void draining(fipsd_supervisor *s, uint64_t deadline_ms, fipsd_node_actions *a)
{
    s->status.state = FIPSD_NODE_DRAINING; s->status.ready = false; s->deadline_ms = deadline_ms;
    action(a, FIPSD_NODE_PUBLISH, 0);
    action(a, FIPSD_NODE_BROADCAST_DISCONNECT, 0);
    action(a, FIPSD_NODE_SET_DRAIN_TIMER, 0);
    a->items[a->count - 1].deadline_ms = deadline_ms;
    action(a, FIPSD_NODE_EMPTY_PEERING, 0);
    action(a, FIPSD_NODE_SUSPEND_REPLENISH, 0);
}
void fipsd_supervisor_step(fipsd_supervisor *s, fipsd_node_event e, fipsd_node_actions *a)
{
    memset(a, 0, sizeof(*a));
    fipsd_node_status *st = &s->status;
    if (e.kind == FIPSD_NODE_START) {
        if (st->state != FIPSD_NODE_CREATED && st->state != FIPSD_NODE_STOPPED) return;
        *st = (fipsd_node_status){.state = FIPSD_NODE_STARTING};
        s->owned = 0; s->pending = s->configured;
        action(a, FIPSD_NODE_PUBLISH, 0);
        for (size_t i = 0; i < s->count; ++i) action(a, FIPSD_NODE_SPAWN, i);
        if (!s->pending) classify(s, a);
        return;
    }
    if (e.kind == FIPSD_NODE_STOP) {
        if (st->state != FIPSD_NODE_STOPPING && st->state != FIPSD_NODE_STOPPED &&
            st->state != FIPSD_NODE_CREATED) stopping(s, a);
        return;
    }
    if (e.kind == FIPSD_NODE_DRAIN) {
        if (st->ready) draining(s, e.deadline_ms, a);
        return;
    }
    if (e.kind == FIPSD_NODE_DRAIN_COMPLETE) {
        if (st->state == FIPSD_NODE_DRAINING) stopping(s, a);
        return;
    }
    if (e.child >= s->count) return;
    uint64_t b = bit(e.child);
    if (st->state == FIPSD_NODE_STARTING) {
        /* A boot race is recorded silently: the first publish already says
         * DEGRADED rather than READY corrected a moment later. */
        if (e.kind == FIPSD_NODE_ABSENT) { st->absent |= b; return; }
        if (e.kind == FIPSD_NODE_PRESENT) { st->absent &= ~b; return; }
        if (!(s->pending & b)) return;
        if (e.kind == FIPSD_NODE_UP || e.kind == FIPSD_NODE_UP_DEGRADED) {
            st->up |= b; s->owned |= b;
            if (e.kind == FIPSD_NODE_UP_DEGRADED) st->failed |= b;
        }
        else if (e.kind == FIPSD_NODE_START_FAILED) st->failed |= b;
        else return;
        s->pending &= ~b;
        if (!s->pending) classify(s, a);
    } else if (st->state == FIPSD_NODE_STOPPING && e.kind == FIPSD_NODE_CHILD_STOPPED) {
        if (!(s->pending & b)) return;
        s->pending &= ~b; s->owned &= ~b; st->up &= ~b; st->absent &= ~b;
        if (!s->pending) { st->state = FIPSD_NODE_STOPPED; action(a, FIPSD_NODE_PUBLISH, 0); }
    } else if (st->state == FIPSD_NODE_READY || st->state == FIPSD_NODE_DEGRADED) {
        /* upstream on_child_exited/absent/present: Running only. After the
         * last transport exits (FAILED) further edges are inert. */
        if (!(st->up & b)) return;
        if (e.kind == FIPSD_NODE_EXITED) { st->up &= ~b; st->absent &= ~b; st->failed |= b; }
        else if (e.kind == FIPSD_NODE_ABSENT && !(st->absent & b)) st->absent |= b;
        else if (e.kind == FIPSD_NODE_PRESENT && (st->absent & b)) st->absent &= ~b;
        else return;
        classify(s, a);
    }
}
