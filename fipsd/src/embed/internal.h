#ifndef FIPSD_EMBED_INTERNAL_H
#define FIPSD_EMBED_INTERNAL_H
/* libfipsnode's internals (nostrc-n64iq.7/.8): the public API in
 * include/fips/node.h on top of fipsd's node assembly with the userspace TCP
 * stack (assembly.h, ustack/ustack.h). */
#include <fips/node.h>
#include "assembly.h"
#include "log.h"
#include "mdns/mdns.h"
#include <fips/identity/mod.h>
#include "nostr/runtime.h"
#include "select.h"
#include <nsync.h>
#include <pthread.h>

/* ---- wake queues: a bounded FIFO with a descriptor that is readable while
 * the queue holds an item or is closed (wake.c) ---- */
typedef struct fipsnode_wake {
    nsync_mu mu;
    nsync_cv cv;               /* signalled on push and close */
    unsigned char *items;
    size_t item_size, cap, head, count;
    bool closed;
    gof_socket_t rd, wr;       /* the readable end and the end the queue writes */
    size_t outstanding;        /* bytes written and not read back */
    /* Overflow accounting for the event queue: dropped items are reported by
     * one item made by `overflow` (NULL: drops are silent). */
    uint32_t dropped;
    void (*overflow)(void *item, uint32_t dropped);
} fipsnode_wake;
/* 0 or an errno value. */
int fipsnode_wake_init(fipsnode_wake *q, size_t item_size, size_t cap, void (*overflow)(void *, uint32_t));
void fipsnode_wake_destroy(fipsnode_wake *q);
/* false (not queued) when full or closed; a queue with `overflow` counts it. */
bool fipsnode_wake_push(fipsnode_wake *q, const void *item);
/* 0, or EAGAIN (empty), or ECANCELED (empty and closed). */
int fipsnode_wake_pop(fipsnode_wake *q, void *item);
/* Waits up to timeout_ms (0: no bound): 0, ETIMEDOUT or ECANCELED. */
int fipsnode_wake_wait_pop(fipsnode_wake *q, void *item, unsigned timeout_ms);
/* Wakes every waiter; the descriptor stays readable. Items stay poppable. */
void fipsnode_wake_close(fipsnode_wake *q);

/* ---- the node ---- */
struct fips_node_config {
    char *yaml;
    size_t yaml_len;
    bool has_key;
    uint8_t key[32];
    char *state_dir;
    fips_log_fn log;
    void *log_ctx;
    fips_log_level log_level;
    int workers;
    unsigned quiesce_ms, grace_ms;
    bool lan_report_only;
#if defined(FIPSNODE_TEST_SEAMS)
    const fipsd_netmon_source *lan_source;
    const fipsd_mdns_io *lan_io;
#endif
};

typedef struct fipsnode_accepted {
    gof_socket_t fd;
    char npub[FIPS_NPUB_MAX];
    uint8_t ipv6[16];
} fipsnode_accepted;

struct fips_listener {
    fips_node *node;
    fipsd_ustack_listener *stack;
    uint16_t port;
    fipsnode_wake queue;       /* fipsnode_accepted, filled by the accept fiber */
    GoChannel *cancel;         /* closed by close: the accept fiber leaves */
    GoChannel *room;           /* a token whenever the host takes a connection */
    GoChannel *done;           /* closed by the accept fiber on exit */
    GoChannel *stopped;        /* the runtime's cancellation (borrowed) */
    bool pumping;              /* the accept fiber was spawned */
    int accepting;             /* hosts inside fips_stream_accept (guarded by the queue's mu) */
    fips_listener *next;       /* the node's list (guarded by node->mu) */
};

struct fips_node {
    nsync_mu mu;               /* lifecycle state below */
    nsync_cv cv;
    fips_node_state state;
    /* start_done: the start's outcome is final and, when the runtime thread
     * was made, `thread` and thread_created are published (fips_node_start
     * sets it under mu once thread_reported, the runtime thread's own
     * report, is in: nostrc-w66or). */
    bool started, start_done, thread_reported, thread_created, stopping, joined;
    /* Set by the runtime's teardown (events_stop) before it waits for its
     * fibers: no accept fiber is spawned after that, so every one of them
     * runs, and exits, on a live scheduler. */
    bool spawn_closed;
    int start_result;
    pthread_t thread;
    fips_listener *listeners;
    /* The rendezvous health last reported by FIPS_EVENT_RENDEZVOUS (ABI 5). */
    fips_rendezvous_state rendezvous_seen;
    bool advert_seen;

    fips_log_fn log_fn;
    void *log_ctx;
    fipsd_log *log;
    GoSwap *snapshots;         /* owns the configuration */
    const fipsd_config *config;
    fipsd_assembly *assembly;  /* NULL for a report-only browser */
    fipsd_mdns_service *lan;   /* owned by assembly or standalone */
    bool lan_changed_before_start; /* guarded by mu */
    fipsd_runtime *runtime;
    fipsd_runtime_config runtime_config;
    GoChannel *notices;        /* the shim's passthrough */
    fipsd_subsystem events_subsystem;
    fipsnode_wake events;      /* fips_event */

    fips_secp *secp;           /* npub decoding */
    nsync_mu identity_mu;
    bool identity_known;
    char npub[FIPS_NPUB_MAX];
    uint8_t ipv6[16];
    fips_node_addr *configured;
    size_t configured_count;
};

/* status.c: the handlers' published snapshot. The npub of the node whose
 * fd00::/8 address is `ipv6` (matched on the 15 bytes the address carries),
 * from the latest snapshot: the node itself, a linked peer, a learned identity
 * or a session; false when none names it. The handlers publish the snapshot
 * that reflects a state change before its notice, so a notice's or an
 * accepted connection's peer is named here. */
bool fipsnode_npub_of(fips_node *node, const uint8_t ipv6[16], char npub[FIPS_NPUB_MAX]);
/* The node's identity from its context once started (ephemeral keys). */
void fipsnode_learn_identity(fips_node *node);
/* stream.c: after the runtime stopped; frees every listener left. */
void fipsnode_listeners_free(fips_node *node);
fipsd_runtime *fipsnode_running_runtime(fips_node *node);
/* status.c: the Nostr rendezvous's health as the API names it (ABI 5);
 * FIPS_RENDEZVOUS_NONE, with *out zeroed, when the node has none. */
fips_rendezvous_state fipsnode_rendezvous(fips_node *node, fipsd_nostr_health *out);

/* Test seams, compiled into the seam test's own copy of these sources only
 * (FIPSNODE_TEST_SEAMS; never libfipsnode):
 *   after_thread_create  fips_node_start, once the runtime thread exists and
 *                        before the thread is published (no lock held)
 *   stop_waiting         fips_node_stop, under node->mu, before each wait
 *                        for a start in progress */
#if defined(FIPSNODE_TEST_SEAMS)
extern void (*fipsnode_seam_after_thread_create)(fips_node *node);
extern void (*fipsnode_seam_stop_waiting)(fips_node *node);
#define FIPSNODE_SEAM(name, node) do { if (fipsnode_seam_##name) fipsnode_seam_##name(node); } while (0)
#else
#define FIPSNODE_SEAM(name, node) ((void)0)
#endif
#endif
