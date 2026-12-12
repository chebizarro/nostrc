#ifndef FIPSD_NODE_LIFECYCLE_LIFECYCLE_H
#define FIPSD_NODE_LIFECYCLE_LIFECYCLE_H
#include "node/lifecycle/supervisor.h"
#include "runtime.h"
#include <fips/host.h>

/* The lifecycle driver (upstream crates/fips/src/node/lifecycle/mod.rs
 * start/stop/enter_drain/finish_shutdown): one actor fiber owns the
 * supervisor, performs each action it names and publishes status snapshots.
 *
 * start: spawns the children in table order. A start that resolves FAILED
 * tears down whatever came up and fails the subsystem start, so the runtime
 * start fails (upstream NodeError::NoOperationalTransports, the daemon exits).
 * drain (runtime hook, graceful stop): DRAIN, then the drain seam below, then
 * a bounded wait until the node reports no peer left or the window closes.
 * The node keeps serving throughout; teardown waits for the runtime's
 * cancellation, so the other subsystems still run during the window.
 * stop: tears down in the supervisor's order (DRAIN_COMPLETE after a drain:
 * no second broadcast). */
typedef struct fipsd_node_child {
    const char *name;
    bool transport, required;
    /* On lifecycle fiber. Start must unwind partial failure. Stop may await
     * fiber/channel completion, never raw blocking I/O. Runtime grace bounds
     * the whole actor; identity/resources remain allocated until runtime join. */
    int (*start)(void *, fipsd_runtime *);
    void (*stop)(void *);
    void *user;
    bool (*absent)(void *);
    bool (*degraded)(void *); /* partial optional child: live handle, short health */
} fipsd_node_child;
/* Drain seam, on the lifecycle actor. window_ms bounds the wait
 * (node.drain_timeout_secs). begin performs BROADCAST_DISCONNECT and
 * EMPTY_PEERING: it starts the one shutdown Disconnect fan-out, gates peering
 * off and returns a channel the node closes once no peer is left, or NULL when
 * there is nothing to wait for. */
typedef struct fipsd_lifecycle_drain {
    uint64_t (*window_ms)(void *user);
    GoChannel *(*begin)(void *user);
    void *user;
} fipsd_lifecycle_drain;
typedef struct fipsd_lifecycle fipsd_lifecycle;
fipsd_lifecycle *fipsd_lifecycle_create(const fipsd_node_child *, size_t count);
/* Before start; without a seam the subsystem registers no runtime drain hook. */
void fipsd_lifecycle_set_drain(fipsd_lifecycle *, const fipsd_lifecycle_drain *);
fipsd_subsystem *fipsd_lifecycle_subsystem(fipsd_lifecycle *);
GoSwap *fipsd_lifecycle_status(fipsd_lifecycle *);
/* Holds a token (capacity 1, coalescing) whenever a status snapshot has been
 * published since the last receive: one consumer selects on it and then
 * loads fipsd_lifecycle_status, so it waits for changes instead of sampling. */
GoChannel *fipsd_lifecycle_status_changed(fipsd_lifecycle *);
/* Nonblocking bounded producer seam; on success takes malloc'd event. A full
 * queue refuses (caller retains); async producers may select inbox send against
 * root cancellation. One sole actor owns the reducer and publishes snapshots.
 * Only EXITED, ABSENT and PRESENT are accepted from producers. */
GoChannel *fipsd_lifecycle_inbox(fipsd_lifecycle *);
void fipsd_lifecycle_destroy(fipsd_lifecycle *); /* after runtime join */
#endif
