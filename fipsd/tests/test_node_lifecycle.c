#include "node/lifecycle/lifecycle.h"
#include "select.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Pins upstream 6e44e88b node/lifecycle/supervisor.rs semantics
 * (nostrc-qtpj9.9) on the C reducer and driver. */
static void send_event(fipsd_supervisor *s, fipsd_node_event_kind kind, size_t child)
{
    fipsd_node_actions actions;
    fipsd_supervisor_step(s, (fipsd_node_event){.kind = kind, .child = child}, &actions);
}
static void table(void)
{
    /* Restart/escalation table: transport failures are fatal only at zero up;
     * workers optional; missing interfaces are reversible, never a restart. */
    for (unsigned failures = 0; failures < 8; ++failures) {
        fipsd_supervisor s;
        assert(fipsd_supervisor_init(&s, 3, 3, 0) == 0);
        send_event(&s, FIPSD_NODE_START, 0);
        for (size_t i = 0; i < 3; ++i)
            send_event(&s, failures & (1u << i) ? FIPSD_NODE_START_FAILED : FIPSD_NODE_UP, i);
        fipsd_node_state expected = (failures & 3) == 3 ? FIPSD_NODE_FAILED :
            failures ? FIPSD_NODE_DEGRADED : FIPSD_NODE_READY;
        assert(s.status.state == expected);
        uint64_t up = s.status.up;
        send_event(&s, FIPSD_NODE_UP, 2); /* no implicit restart */
        assert(s.status.up == up);
        send_event(&s, FIPSD_NODE_STOP, 0);
        for (size_t i = 0; i < 3; ++i) send_event(&s, FIPSD_NODE_CHILD_STOPPED, i);
        assert(s.status.state == FIPSD_NODE_STOPPED);
        send_event(&s, FIPSD_NODE_START, 0);
        assert(s.status.failed == 0 && s.status.absent == 0 && s.pending == 7);
    }
    fipsd_supervisor s;
    assert(fipsd_supervisor_init(&s, 3, 1, 2) == 0);
    send_event(&s, FIPSD_NODE_START, 0);
    send_event(&s, FIPSD_NODE_ABSENT, 0); /* a lone absent transport degrades, never fails */
    for (size_t i = 0; i < 3; ++i) send_event(&s, FIPSD_NODE_UP, i);
    assert(s.status.state == FIPSD_NODE_DEGRADED && s.status.ready && s.status.up == 7);
    fipsd_node_actions a;
    fipsd_supervisor_step(&s, (fipsd_node_event){.kind = FIPSD_NODE_ABSENT, .child = 0}, &a);
    assert(a.count == 0); /* a duplicate presence edge is not an event */
    send_event(&s, FIPSD_NODE_PRESENT, 0); assert(s.status.state == FIPSD_NODE_READY);
    send_event(&s, FIPSD_NODE_ABSENT, 0); assert(s.status.state == FIPSD_NODE_DEGRADED);
    send_event(&s, FIPSD_NODE_PRESENT, 0); assert(s.status.state == FIPSD_NODE_READY); /* a level */
    send_event(&s, FIPSD_NODE_EXITED, 2); assert(s.status.state == FIPSD_NODE_DEGRADED);
    send_event(&s, FIPSD_NODE_PRESENT, 2); assert(s.status.state == FIPSD_NODE_DEGRADED);
    send_event(&s, FIPSD_NODE_ABSENT, 0); send_event(&s, FIPSD_NODE_EXITED, 0);
    assert(s.status.state == FIPSD_NODE_FAILED && !(s.status.absent & 1)); /* exit supersedes absence */
    fipsd_supervisor_step(&s, (fipsd_node_event){.kind = FIPSD_NODE_ABSENT, .child = 1}, &a);
    assert(a.count == 0 && s.status.state == FIPSD_NODE_FAILED); /* inert outside Running */
    fipsd_supervisor_step(&s, (fipsd_node_event){.kind = FIPSD_NODE_DRAIN, .deadline_ms = 1}, &a);
    assert(a.count == 0); /* drain is inert from Failed */
    assert(s.owned == 7); /* exited handle still requires cleanup */
    send_event(&s, FIPSD_NODE_STOP, 0);
    for (size_t i = 0; i < 3; ++i) send_event(&s, FIPSD_NODE_CHILD_STOPPED, i);
    assert(s.status.state == FIPSD_NODE_STOPPED);

    assert(fipsd_supervisor_init(&s, 2, 1, 2) == 0);
    send_event(&s, FIPSD_NODE_START, 0); send_event(&s, FIPSD_NODE_UP, 0);
    send_event(&s, FIPSD_NODE_START_FAILED, 1); assert(s.status.state == FIPSD_NODE_FAILED);
    assert(fipsd_supervisor_init(&s, 0, 0, 0) == 0);
    send_event(&s, FIPSD_NODE_START, 0); assert(s.status.state == FIPSD_NODE_FAILED);
}
/* config, identity, t0, t1, t2, netmon, dispatcher, workers */
static void eight(fipsd_supervisor *s)
{
    assert(fipsd_supervisor_init(s, 8, 0x1c, 0x63) == 0);
    send_event(s, FIPSD_NODE_START, 0);
}
static size_t stops(const fipsd_node_actions *a, size_t *order)
{
    size_t n = 0;
    for (size_t i = 0; i < a->count; ++i) if (a->items[i].kind == FIPSD_NODE_STOP_CHILD) order[n++] = a->items[i].child;
    return n;
}
static void ordering_policy(void)
{
    fipsd_supervisor s; fipsd_node_actions a; size_t order[16];
    assert(fipsd_supervisor_init(&s, 8, 0x1c, 0x63) == 0);
    fipsd_supervisor_step(&s, (fipsd_node_event){.kind = FIPSD_NODE_START}, &a);
    assert(a.items[0].kind == FIPSD_NODE_PUBLISH && s.status.state == FIPSD_NODE_STARTING);
    for (size_t i = 0; i < 8; ++i) assert(a.items[1 + i].kind == FIPSD_NODE_SPAWN && a.items[1 + i].child == i);
    for (size_t i = 0; i < 8; ++i) send_event(&s, i == 7 ? FIPSD_NODE_UP_DEGRADED : FIPSD_NODE_UP, i);
    /* A pool that started short is DEGRADED, never FAILED, and still owned. */
    assert(s.status.state == FIPSD_NODE_DEGRADED && fipsd_supervisor_degraded(&s) == 0x80 && s.owned == 0xff);
    fipsd_supervisor_step(&s, (fipsd_node_event){.kind = FIPSD_NODE_STOP}, &a);
    /* Reverse order, the transports as one ascending block. */
    size_t want[] = {7, 6, 5, 2, 3, 4, 1, 0};
    assert(stops(&a, order) == 8 && !memcmp(order, want, sizeof want));
    for (size_t i = 0; i < 8; ++i) send_event(&s, FIPSD_NODE_CHILD_STOPPED, want[i]);
    assert(s.status.state == FIPSD_NODE_STOPPED);

    /* Only what came up is torn down; a failed transport is skipped. */
    eight(&s);
    for (size_t i = 0; i < 8; ++i) send_event(&s, i == 3 ? FIPSD_NODE_START_FAILED : FIPSD_NODE_UP, i);
    assert(s.status.state == FIPSD_NODE_DEGRADED);
    fipsd_supervisor_step(&s, (fipsd_node_event){.kind = FIPSD_NODE_STOP}, &a);
    size_t want_up[] = {7, 6, 5, 2, 4, 1, 0};
    assert(stops(&a, order) == 7 && !memcmp(order, want_up, sizeof want_up));

    /* A worker pool exit at runtime is DEGRADED, never FAILED. */
    eight(&s);
    for (size_t i = 0; i < 8; ++i) send_event(&s, FIPSD_NODE_UP, i);
    assert(s.status.state == FIPSD_NODE_READY);
    send_event(&s, FIPSD_NODE_EXITED, 7); assert(s.status.state == FIPSD_NODE_DEGRADED);
    send_event(&s, FIPSD_NODE_EXITED, 2); send_event(&s, FIPSD_NODE_EXITED, 3);
    assert(s.status.state == FIPSD_NODE_DEGRADED);
    send_event(&s, FIPSD_NODE_EXITED, 4); assert(s.status.state == FIPSD_NODE_FAILED);
}
static void drain_policy(void)
{
    fipsd_supervisor s, t; fipsd_node_actions a, b; size_t drained[16], stopped[16];
    eight(&s);
    fipsd_supervisor_step(&s, (fipsd_node_event){.kind = FIPSD_NODE_DRAIN, .deadline_ms = 9}, &a);
    assert(a.count == 0 && s.status.state == FIPSD_NODE_STARTING); /* inert before Running */
    fipsd_supervisor_step(&s, (fipsd_node_event){.kind = FIPSD_NODE_DRAIN_COMPLETE}, &a);
    assert(a.count == 0);
    for (size_t i = 0; i < 8; ++i) send_event(&s, FIPSD_NODE_UP, i);
    t = s;
    fipsd_supervisor_step(&s, (fipsd_node_event){.kind = FIPSD_NODE_DRAIN, .deadline_ms = 123}, &a);
    assert(s.status.state == FIPSD_NODE_DRAINING && !s.status.ready && s.deadline_ms == 123);
    /* Publish Draining, then upstream's drain entry in order. */
    fipsd_node_action_kind want[] = {FIPSD_NODE_PUBLISH, FIPSD_NODE_BROADCAST_DISCONNECT,
        FIPSD_NODE_SET_DRAIN_TIMER, FIPSD_NODE_EMPTY_PEERING, FIPSD_NODE_SUSPEND_REPLENISH};
    assert(a.count == 5);
    for (size_t i = 0; i < 5; ++i) assert(a.items[i].kind == want[i]);
    assert(a.items[2].deadline_ms == 123);
    /* No second drain entry, and presence/exit edges are inert while draining. */
    fipsd_supervisor_step(&s, (fipsd_node_event){.kind = FIPSD_NODE_DRAIN, .deadline_ms = 5}, &b);
    assert(b.count == 0 && s.deadline_ms == 123);
    fipsd_supervisor_step(&s, (fipsd_node_event){.kind = FIPSD_NODE_ABSENT, .child = 2}, &b);
    fipsd_supervisor_step(&s, (fipsd_node_event){.kind = FIPSD_NODE_EXITED, .child = 3}, &b);
    assert(b.count == 0 && !s.status.absent && s.status.up == 0xff);
    /* The drain's close authors exactly the immediate stop's teardown, and
     * neither broadcasts. */
    fipsd_supervisor_step(&s, (fipsd_node_event){.kind = FIPSD_NODE_DRAIN_COMPLETE}, &a);
    fipsd_supervisor_step(&t, (fipsd_node_event){.kind = FIPSD_NODE_STOP}, &b);
    size_t n = stops(&a, drained);
    assert(n == 8 && stops(&b, stopped) == n && !memcmp(drained, stopped, n * sizeof *drained));
    for (size_t i = 0; i < a.count; ++i) assert(a.items[i].kind != FIPSD_NODE_BROADCAST_DISCONNECT);
    assert(s.status.state == FIPSD_NODE_STOPPING);
}

typedef struct fake {
    GoChannel *trace;
    size_t index;
    bool fail;
} fake;
static int child_start(void *arg, fipsd_runtime *rt)
{
    (void)rt; fake *f = arg;
    assert(go_channel_send(f->trace, (void *)(f->index + 1)) == 0);
    return f->fail ? -1 : 0;
}
static void child_stop(void *arg)
{
    fake *f = arg;
    assert(go_channel_send(f->trace, (void *)(f->index + 101)) == 0);
}
typedef struct drain_fake {
    GoChannel *trace, *cleared;
    fipsd_lifecycle *lifecycle;
    uint64_t window;
    bool clear_at_once;
    int begins;
} drain_fake;
static uint64_t fake_window(void *arg) { return ((drain_fake *)arg)->window; }
static GoChannel *fake_begin(void *arg)
{
    drain_fake *d = arg; ++d->begins;
    GoRefPtr st = fipsd_node_status_load(fipsd_lifecycle_status(d->lifecycle));
    assert(((fipsd_node_status *)st.ptr)->state == FIPSD_NODE_DRAINING); /* published first */
    go_refptr_release(&st);
    assert(go_channel_send(d->trace, (void *)(uintptr_t)1000) == 0);
    if (d->clear_at_once) go_channel_close(d->cleared);
    return d->cleared;
}
typedef enum { RUN_STOP, RUN_DRAIN_CLEARED, RUN_DRAIN_WINDOW } run_mode;
/* config, identity(required), transport, netmon, dispatcher, workers */
static void driver(size_t failing, run_mode mode)
{
    GoChannel *trace = go_channel_create(32);
    fake f[6]; fipsd_node_child children[6];
    const char *names[] = {"config", "identity", "transport", "netmon", "dispatcher", "workers"};
    for (size_t i = 0; i < 6; ++i) {
        f[i] = (fake){trace, i, i == failing};
        children[i] = (fipsd_node_child){.name = names[i], .required = i == 0 || i == 1,
            .transport = i == 2, .start = child_start, .stop = child_stop, .user = &f[i]};
    }
    fipsd_lifecycle *l = fipsd_lifecycle_create(children, 6); assert(l);
    drain_fake d = {.trace = trace, .cleared = go_channel_create(1), .lifecycle = l,
        .window = mode == RUN_DRAIN_WINDOW ? 50 : 60000, .clear_at_once = mode == RUN_DRAIN_CLEARED};
    if (mode != RUN_STOP) fipsd_lifecycle_set_drain(l, &(fipsd_lifecycle_drain){fake_window, fake_begin, &d});
    fipsd_runtime_config cfg; fipsd_runtime_config_default(&cfg); cfg.workers = 2; cfg.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&cfg); assert(rt);
    assert(fipsd_runtime_register(rt, fipsd_lifecycle_subsystem(l)) == 0);
    bool fatal = failing == 2 || failing <= 1;
    assert(fipsd_runtime_start(rt) == (fatal ? -1 : 0));
    /* Bring-up in table order; after a required failure the rest are never
     * started. */
    size_t started = failing <= 1 ? failing + 1 : 6;
    for (size_t i = 0; i < started; ++i) { void *e; assert(go_channel_receive(trace, &e) == 0 && (size_t)e == i + 1); }
    GoRefPtr status = fipsd_node_status_load(fipsd_lifecycle_status(l));
    fipsd_node_state state = ((fipsd_node_status *)status.ptr)->state;
    go_refptr_release(&status);
    if (fatal) {
        /* No transport (or a required child) is fatal: what came up is torn
         * down at once and the start fails. */
        assert(state == FIPSD_NODE_STOPPED);
    } else {
        assert(state == (failing < 6 ? FIPSD_NODE_DEGRADED : FIPSD_NODE_READY));
        if (mode == RUN_STOP) fipsd_runtime_shutdown(rt); else fipsd_runtime_drain(rt);
        assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
        if (mode != RUN_STOP) {
            void *e; assert(go_channel_receive(trace, &e) == 0 && (uintptr_t)e == 1000 && d.begins == 1);
        }
    }
    for (size_t i = 6; i > 0; --i) {
        if (f[i - 1].fail || i > started) continue;
        void *e; assert(go_channel_receive(trace, &e) == 0 && (size_t)e == i + 100);
    }
    void *extra;
    assert(go_channel_try_receive(trace, &extra) != 0);
    status = fipsd_node_status_load(fipsd_lifecycle_status(l));
    assert(((fipsd_node_status *)status.ptr)->state == FIPSD_NODE_STOPPED);
    go_refptr_release(&status);
    fipsd_runtime_destroy(rt); fipsd_lifecycle_destroy(l); go_channel_unref(trace); go_channel_unref(d.cleared);
}
int main(int argc, char **argv)
{
    table(); ordering_policy(); drain_policy();
    if (argc > 1 && !strcmp(argv[1], "failure")) {
        driver(3, RUN_STOP);  /* optional child failed: DEGRADED, serves */
        driver(2, RUN_STOP);  /* the only transport failed: fatal */
        driver(1, RUN_STOP);  /* a required child failed: fatal */
    } else if (argc > 1 && !strcmp(argv[1], "drain")) {
        driver(6, RUN_DRAIN_CLEARED); /* peers cleared: the window closes early */
        driver(6, RUN_DRAIN_WINDOW);  /* peers stay: the bounded window closes it */
        driver(3, RUN_DRAIN_CLEARED);
    } else driver(6, RUN_STOP);
    puts("node lifecycle/supervisor: ok"); return 0;
}
