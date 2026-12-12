#include "node/lifecycle/lifecycle.h"
#include "host_os.h"
#include "select.h"
#include "log.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct fipsd_lifecycle {
    fipsd_subsystem subsystem;
    fipsd_node_child children[FIPSD_NODE_MAX_CHILDREN];
    fipsd_supervisor supervisor;
    fipsd_lifecycle_drain drain;
    fipsd_runtime *runtime;
    GoChannel *inbox, *stop, *startup, *drain_request, *drained;
    GoChannel *cleared; /* the drain seam's, borrowed while draining */
    GoSwap *status;
    GoChannel *status_changed; /* capacity 1: a token after each publish, coalesced */
    fips_clock clock;
    fips_instant epoch;
    bool start_failed;
};
static uint64_t now_ms(const fipsd_lifecycle *l)
{
    fips_duration d = l->epoch.ops->saturating_duration_since(l->clock.now(l->clock.ctx), l->epoch);
    return d.secs > UINT64_MAX / 1000 ? UINT64_MAX : d.secs * 1000 + d.nanos / 1000000;
}
static bool publish(fipsd_lifecycle *l)
{
    fipsd_node_status *st = malloc(sizeof(*st));
    if (!st) return false;
    *st = l->supervisor.status;
    if (!go_swap_store(l->status, st)) { free(st); return false; }
    /* After the store: whoever takes the token loads this snapshot or a later one. */
    if (l->status_changed) (void)go_channel_try_send(l->status_changed, l);
    return true;
}
/* The children named by bits, comma separated, for the operator. */
static const char *names(const fipsd_lifecycle *l, uint64_t bits, char *out, size_t cap)
{
    size_t n = 0; out[0] = 0;
    for (size_t i = 0; i < l->supervisor.count && n + 1 < cap; ++i) {
        if (!(bits & UINT64_C(1) << i)) continue;
        int w = snprintf(out + n, cap - n, "%s%s", n ? ", " : "", l->children[i].name);
        if (w < 0) break;
        n += (size_t)w < cap - n ? (size_t)w : cap - n - 1;
    }
    return out;
}
static void step(fipsd_lifecycle *l, fipsd_node_event e)
{
    fipsd_node_actions actions;
    fipsd_supervisor_step(&l->supervisor, e, &actions);
    for (size_t i = 0; i < actions.count; ++i) {
        fipsd_node_action a = actions.items[i];
        fipsd_node_child *c = &l->children[a.child];
        switch (a.kind) {
        case FIPSD_NODE_SPAWN: {
            int rc = (l->supervisor.status.failed & l->supervisor.required) ? -1 :
                c->start(c->user, l->runtime);
            FIPSD_DEBUG("node", "start %s: %s", c->name, rc ? "failed" : "up");
            if (!rc && c->absent && c->absent(c->user))
                step(l, (fipsd_node_event){.kind = FIPSD_NODE_ABSENT, .child = a.child});
            step(l, (fipsd_node_event){.kind = rc ? FIPSD_NODE_START_FAILED :
                c->degraded && c->degraded(c->user) ? FIPSD_NODE_UP_DEGRADED : FIPSD_NODE_UP,
                .child = a.child}); break;
        }
        case FIPSD_NODE_STOP_CHILD:
            c->stop(c->user);
            step(l, (fipsd_node_event){.kind = FIPSD_NODE_CHILD_STOPPED, .child = a.child}); break;
        case FIPSD_NODE_PUBLISH:
            if (!publish(l)) fipsd_runtime_shutdown(l->runtime);
            break;
        case FIPSD_NODE_BROADCAST_DISCONNECT:
            /* The seam also performs EMPTY_PEERING: one call on the node. */
            l->cleared = l->drain.begin ? l->drain.begin(l->drain.user) : NULL;
            break;
        case FIPSD_NODE_SET_DRAIN_TIMER: /* the window below owns the wait */
        case FIPSD_NODE_EMPTY_PEERING:   /* done by the seam's begin */
        case FIPSD_NODE_SUSPEND_REPLENISH: /* peering reads the published DRAINING */
            break;
        }
    }
}
static void producer_event(fipsd_lifecycle *l, fipsd_node_event *e)
{
    if (e->kind == FIPSD_NODE_EXITED || e->kind == FIPSD_NODE_ABSENT ||
        e->kind == FIPSD_NODE_PRESENT) step(l, *e);
    free(e);
}
/* upstream enter_drain + the receive loop's bounded drain arm: the node keeps
 * serving until every peer has cleared or the window closes. */
static void drain_window(fipsd_lifecycle *l)
{
    uint64_t window = l->drain.window_ms ? l->drain.window_ms(l->drain.user) : 0, start = now_ms(l);
    uint64_t deadline = window > UINT64_MAX - start ? UINT64_MAX : start + window;
    step(l, (fipsd_node_event){.kind = FIPSD_NODE_DRAIN, .deadline_ms = deadline});
    if (l->supervisor.status.state != FIPSD_NODE_DRAINING) return;
    FIPSD_INFO("node", "draining: shutdown Disconnect requested, waiting up to %" PRIu64 " ms for peers to clear", window);
    GoContext *ctx = fipsd_runtime_context(l->runtime);
    for (uint64_t now = start; l->cleared && now < deadline; now = now_ms(l)) {
        void *value = NULL, *token = NULL;
        GoSelectCase cases[] = {
            {GO_SELECT_RECEIVE, l->cleared, NULL, &token},
            {GO_SELECT_RECEIVE, l->stop, NULL, &token},
            {GO_SELECT_RECEIVE, go_context_done(ctx), NULL, &token},
            {GO_SELECT_RECEIVE, l->inbox, NULL, &value}};
        int selected = go_select_timeout(cases, 4, deadline - now).selected_case;
        if (selected == 3 && value) { producer_event(l, value); continue; }
        if (selected == 0) FIPSD_INFO("node", "drain complete: all peers cleared");
        break;
    }
}
static void actor(void *arg)
{
    fipsd_lifecycle *l = arg;
    char list[256];
    step(l, (fipsd_node_event){.kind = FIPSD_NODE_START});
    fipsd_supervisor *s = &l->supervisor;
    l->start_failed = s->status.state == FIPSD_NODE_FAILED;
    if (l->start_failed) {
        FIPSD_ERROR("node", "start failed: %s; tearing down the children that came up",
            s->status.failed & s->required ? names(l, s->status.failed & s->required, list, sizeof list) :
            "no operational transport came up");
        step(l, (fipsd_node_event){.kind = FIPSD_NODE_STOP});
    } else if (s->status.state == FIPSD_NODE_DEGRADED) {
        FIPSD_WARN("node", "started DEGRADED: %s", names(l, fipsd_supervisor_degraded(s), list, sizeof list));
    }
    (void)go_channel_send(l->startup, l);
    GoChannel *drain_request = l->drain_request;
    while (!l->start_failed && !go_context_is_canceled(fipsd_runtime_context(l->runtime))) {
        void *value = NULL, *token = NULL;
        GoSelectCase cases[] = {
            {GO_SELECT_RECEIVE, l->stop, NULL, &token},
            {GO_SELECT_RECEIVE, go_context_done(fipsd_runtime_context(l->runtime)), NULL, &token},
            {GO_SELECT_RECEIVE, l->inbox, NULL, &value},
            {GO_SELECT_RECEIVE, drain_request, NULL, &token}};
        int selected = go_select(cases, 4);
        if (selected == 3) {
            drain_request = NULL; /* closed: once per run */
            drain_window(l);
            go_channel_close(l->drained);
            continue;
        }
        if (selected != 2 || !value) break;
        producer_event(l, value);
    }
    go_channel_close(l->inbox);
    void *value;
    while (go_channel_try_receive(l->inbox, &value) == 0) free(value);
    /* upstream finish_shutdown: a drained node closes the window, which tears
     * down without broadcasting again; otherwise the immediate stop. A failed
     * start was torn down above. */
    if (!l->start_failed)
        step(l, (fipsd_node_event){.kind = s->status.state == FIPSD_NODE_DRAINING ?
            FIPSD_NODE_DRAIN_COMPLETE : FIPSD_NODE_STOP});
}
static void drain(fipsd_subsystem *self, fipsd_runtime *rt);
static int start(fipsd_subsystem *self, fipsd_runtime *rt)
{
    fipsd_lifecycle *l = self->user; l->runtime = rt;
    if (l->drain.begin && fipsd_runtime_set_drain(rt, self, drain) != 0) return -1;
    if (fipsd_runtime_spawn(rt, actor, l) != 0) return -1;
    void *token;
    if (go_channel_receive(l->startup, &token) != 0) return -1;
    return l->start_failed ? -1 : 0;
}
static void stop(fipsd_subsystem *self, fipsd_runtime *rt)
{ (void)rt; fipsd_lifecycle *l = self->user; go_channel_close(l->stop); }
static void drain(fipsd_subsystem *self, fipsd_runtime *rt)
{
    fipsd_lifecycle *l = self->user;
    go_channel_close(l->drain_request);
    void *token;
    GoSelectCase cases[] = {
        {GO_SELECT_RECEIVE, l->drained, NULL, &token},
        {GO_SELECT_RECEIVE, go_context_done(fipsd_runtime_context(rt)), NULL, &token}};
    (void)go_select(cases, 2);
}
fipsd_lifecycle *fipsd_lifecycle_create(const fipsd_node_child *children, size_t count)
{
    if (count > FIPSD_NODE_MAX_CHILDREN || (count && !children)) return NULL;
    uint64_t transports = 0, required = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!children[i].start || !children[i].stop || !children[i].name) return NULL;
        if (children[i].transport) transports |= UINT64_C(1) << i;
        if (children[i].required) required |= UINT64_C(1) << i;
    }
    fipsd_lifecycle *l = calloc(1, sizeof(*l));
    if (!l) return NULL;
    (void)fipsd_supervisor_init(&l->supervisor, count, transports, required);
    if (count) memcpy(l->children, children, count * sizeof(*children));
    l->subsystem = (fipsd_subsystem){"node", start, stop, l};
    l->clock = fipsd_host_os_clock(); l->epoch = l->clock.now(l->clock.ctx);
    l->inbox = go_channel_create(64); l->stop = go_channel_create(1); l->startup = go_channel_create(1);
    l->drain_request = go_channel_create(1); l->drained = go_channel_create(1);
    l->status = go_swap_create(NULL, free); l->status_changed = go_channel_create(1);
    if (!l->inbox || !l->stop || !l->startup || !l->drain_request || !l->drained || !l->status ||
        !l->status_changed || !publish(l)) {
        fipsd_lifecycle_destroy(l); return NULL;
    }
    return l;
}
void fipsd_lifecycle_set_drain(fipsd_lifecycle *l, const fipsd_lifecycle_drain *d)
{
    l->drain = d ? *d : (fipsd_lifecycle_drain){0};
}
fipsd_subsystem *fipsd_lifecycle_subsystem(fipsd_lifecycle *l) { return &l->subsystem; }
GoSwap *fipsd_lifecycle_status(fipsd_lifecycle *l) { return l->status; }
GoChannel *fipsd_lifecycle_status_changed(fipsd_lifecycle *l) { return l->status_changed; }
GoChannel *fipsd_lifecycle_inbox(fipsd_lifecycle *l) { return l->inbox; }
void fipsd_lifecycle_destroy(fipsd_lifecycle *l)
{
    if (!l) return;
    GoChannel *channels[] = {l->inbox, l->stop, l->startup, l->drain_request, l->drained, l->status_changed};
    for (size_t i = 0; i < sizeof channels / sizeof *channels; ++i)
        if (channels[i]) go_channel_unref(channels[i]);
    go_swap_free(l->status); free(l);
}
