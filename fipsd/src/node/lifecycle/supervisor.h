#ifndef FIPSD_NODE_LIFECYCLE_SUPERVISOR_H
#define FIPSD_NODE_LIFECYCLE_SUPERVISOR_H
#include "node/status.h"
#include <stddef.h>

/* Node lifecycle supervisor, sans-IO core. Mirrors upstream jmcorgan/fips
 * 6e44e88b7f89cceea36f8c02e9b4d1baa1882801
 * crates/fips/src/node/lifecycle/supervisor.rs (`SupervisorFsm`): a pure
 * step(event) -> actions machine over the node's ordered children that reads
 * no clock and performs no I/O. The driver (lifecycle.c) performs each action
 * and reports results back as events.
 *
 * Children are indexes into the driver's ordered child table; bits of the
 * status words name them. A child is a transport, a required substrate child
 * (C only: config, identity, registry, netmon, dispatcher), or an optional
 * child (the crypto worker pool).
 *
 * Bring-up spawns every configured child in table order. A child that fails
 * to start drains from pending, never joins the up set, and start-up goes on;
 * once a required child failed, the driver fails the rest unstarted. When
 * pending empties health resolves once:
 *   - no transport up, or a required child failed: FAILED (fatal; the driver
 *     tears down what came up and the start fails, upstream
 *     NodeError::NoOperationalTransports);
 *   - a transport up but an optional child failed, came up short, or a
 *     transport is absent: DEGRADED;
 *   - everything up and bound: READY (upstream Running/Full).
 * An absent transport still counts as up, so a node booted before its
 * interface waits rather than failing. ABSENT/PRESENT move a child in and out
 * of a reversible set and health is recomputed on every edge in both
 * directions; a duplicate edge is not an event. EXITED at runtime removes the
 * child from the up set (an exit supersedes an absence) and republishes; the
 * last transport out publishes FAILED as a health signal only, the node keeps
 * serving and nothing restarts.
 *
 * Teardown (STOP, or DRAIN_COMPLETE after a drain) runs the children in
 * reverse table order except that the transports go as one block in
 * ascending order (upstream: by ascending id). Unlike upstream, the worker
 * pool is torn down too: its queues must close so the dispatcher observes
 * completion EOF before the runtime joins.
 *
 * DRAIN from READY/DEGRADED enters DRAINING and emits, after publishing it,
 * the drain entry actions in upstream order: BROADCAST_DISCONNECT (once; the
 * drain teardown does not broadcast again), SET_DRAIN_TIMER, EMPTY_PEERING
 * (clear the retry schedule) and SUSPEND_REPLENISH. DRAIN is inert from any
 * other state. Unknown, duplicate and late events are inert. */

#define FIPSD_NODE_MAX_CHILDREN 40u
typedef enum fipsd_node_event_kind {
    FIPSD_NODE_START, FIPSD_NODE_UP, FIPSD_NODE_UP_DEGRADED, FIPSD_NODE_START_FAILED,
    FIPSD_NODE_EXITED, FIPSD_NODE_ABSENT, FIPSD_NODE_PRESENT,
    FIPSD_NODE_DRAIN, FIPSD_NODE_DRAIN_COMPLETE, FIPSD_NODE_STOP,
    FIPSD_NODE_CHILD_STOPPED
} fipsd_node_event_kind;
typedef struct fipsd_node_event {
    fipsd_node_event_kind kind;
    size_t child;
    uint64_t deadline_ms; /* DRAIN: absolute, on the driver's clock */
} fipsd_node_event;
typedef enum fipsd_node_action_kind {
    FIPSD_NODE_SPAWN, FIPSD_NODE_STOP_CHILD, FIPSD_NODE_PUBLISH,
    FIPSD_NODE_BROADCAST_DISCONNECT, FIPSD_NODE_SET_DRAIN_TIMER,
    FIPSD_NODE_EMPTY_PEERING, FIPSD_NODE_SUSPEND_REPLENISH
} fipsd_node_action_kind;
typedef struct fipsd_node_action {
    fipsd_node_action_kind kind;
    size_t child;
    uint64_t deadline_ms; /* SET_DRAIN_TIMER */
} fipsd_node_action;
typedef struct fipsd_node_actions {
    size_t count;
    fipsd_node_action items[FIPSD_NODE_MAX_CHILDREN + 5];
} fipsd_node_actions;
typedef struct fipsd_supervisor {
    fipsd_node_status status;
    uint64_t configured, transports, required, pending, owned, deadline_ms;
    size_t count;
} fipsd_supervisor;
int fipsd_supervisor_init(fipsd_supervisor *, size_t children,
                          uint64_t transports, uint64_t required);
void fipsd_supervisor_step(fipsd_supervisor *, fipsd_node_event, fipsd_node_actions *);
/* Every child contributing DEGRADED: the failed and the absent ones. */
static inline uint64_t fipsd_supervisor_degraded(const fipsd_supervisor *s)
{ return s->status.failed | s->status.absent; }
#endif
