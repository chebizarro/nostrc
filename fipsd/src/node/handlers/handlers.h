#include "node/perf_profile.h"
#ifndef FIPSD_NODE_HANDLERS_H
#define FIPSD_NODE_HANDLERS_H
#include "node/context.h"
#include "control/snapshot.h"
#include "config/config.h"
#include "peer/timing.h"
#include <fips/identity/peer.h>

/* Node protocol handlers (nostrc-9keoz.6), mirroring upstream src/node/handlers:
 * handshake, session, tree, bloom, lookup, mmp, rekey, path, probe, timeout,
 * native/host_link/netmon seams, plus the control provider projection. All
 * state is owned by the node's single dispatcher fiber (node/context.c). Every
 * inbound frame is decoded by libfips-core gates, fed to the sans-IO machine
 * with the current instant, and the returned action list is executed in order:
 * transport sends, timer deadlines, table updates, control-visible status.
 * Nothing here blocks: channels, select and the dispatcher's deadline only. */
typedef struct fipsd_node_handlers fipsd_node_handlers;
typedef struct fipsd_node_handlers_config {
    fips_clock clock;     /* now == NULL: host monotonic clock */
    fips_entropy entropy; /* fill == NULL: host libsodium entropy */
    size_t peer_capacity, tree_peer_capacity, session_capacity, cache_entries;
    size_t notice_capacity, command_capacity, pending_per_destination;
    uint64_t tick_ms, tree_announce_min_interval_ms, tree_reeval_ms, bloom_debounce_ms;
    uint64_t link_dead_timeout_ms, session_idle_timeout_ms, lookup_recent_expiry_ms;
    /* Zero count uses the startup config (or shipped fallback). */
    uint64_t lookup_attempt_timeouts_secs[UINT8_MAX];
    size_t lookup_attempt_count;
    /* Core parameters (rekey, rate limits, cache, MMP). has_core false: derived
     * from the node configuration at attach (fipsd_config_core_params). */
    bool has_core;
    fipsd_config_core core;
    fipsd_peer_timing timing; /* pending handshake legs */
    bool path_enabled, leaf_only;
    double parent_hysteresis;
    /* How long after the node gains its first peer a host datagram whose
     * route is lost keeps waiting even when no lookup can run (upstream's
     * BLOOM_CONVERGENCE_HOLD); with no peers it always waits. 0: 30 s. */
    uint64_t routing_hold_ms;
    /* Optional: after each control snapshot it publishes, the dispatcher
     * try-sends the handlers here (a capacity-one channel coalesces; it never
     * blocks). The view can change without a notice, e.g. on a peer's tree
     * announce, so a host or test waiting on the view wakes here as well as
     * on notices (nostrc-l0blp). Not owned; it outlives the handlers. */
    GoChannel *published;
} fipsd_node_handlers_config;
void fipsd_node_handlers_config_default(fipsd_node_handlers_config *cfg);
fipsd_node_handlers *fipsd_node_handlers_create(const fipsd_node_handlers_config *cfg);
/* After the node that attached them was destroyed. */
void fipsd_node_handlers_destroy(fipsd_node_handlers *h);
/* Installs the dispatcher callbacks and user pointer into the node options. */
void fipsd_node_handlers_install(fipsd_node_handlers *h, fipsd_node_options *options);
/* Control provider: retained immutable snapshots published by the dispatcher
 * after state changes and on every tick; live commands enqueue to it. */
fipsd_control_provider fipsd_node_handlers_provider(fipsd_node_handlers *h);

/* Observable node events for hosts and tests: owned malloc'd notices on a
 * bounded channel; a full channel drops the notice and counts it. Never
 * block the dispatcher on an observer. */
typedef enum fipsd_notice_kind {
    /* LINK_DOWN: depth, the removal's fips_rekey_close; value, its
     * fips_fmp_disconnect_reason (a received Disconnect's own reason). */
    FIPSD_NOTICE_LINK_UP, FIPSD_NOTICE_LINK_DOWN, FIPSD_NOTICE_HANDSHAKE_FAILED,
    FIPSD_NOTICE_TREE_CHANGED, FIPSD_NOTICE_FILTER_ACCEPTED, FIPSD_NOTICE_FILTER_SENT,
    FIPSD_NOTICE_SESSION_UP, FIPSD_NOTICE_SESSION_DOWN, FIPSD_NOTICE_DATAGRAM,
    FIPSD_NOTICE_LINK_REKEYED, FIPSD_NOTICE_SESSION_REKEYED, FIPSD_NOTICE_SEND_FAILED,
    FIPSD_NOTICE_LOOKUP_RESOLVED, FIPSD_NOTICE_LOOKUP_FAILED, FIPSD_NOTICE_PATH_EVENT,
    FIPSD_NOTICE_PATH_MTU, /* a per-destination path MTU changed: value, 0 when released */
    /* A host datagram on a reserved port (the IPv6 adapter's) that the node
     * will not send (nostrc-3231q): value, a fipsd_host_refusal; depth, the
     * payload limit for TOO_BIG; the ports and the datagram as sent. One per
     * datagram, in the order the host sent them; the host answers each
     * (ICMPv6). Owned plaintext, wiped by fipsd_node_notice_free. */
    FIPSD_NOTICE_HOST_REFUSED
} fipsd_notice_kind;
typedef enum fipsd_host_refusal { FIPSD_HOST_REFUSED_NO_ROUTE, FIPSD_HOST_REFUSED_TOO_BIG } fipsd_host_refusal;
typedef struct fipsd_node_notice {
    FIPSD_PERF_QUEUE_FIELD
    fipsd_notice_kind kind;
    fips_node_addr peer, root; /* root: TREE_CHANGED; LOOKUP: target */
    bool k, is_root;
    uint64_t depth, value;
    uint16_t src_port, dst_port;
    /* DATAGRAM: the peer's authenticated x-only key when the dispatcher can
     * name it (peer table, learned identities). The node address above is a
     * truncated hash and does not invert; the native API names peers by key. */
    bool has_pubkey;
    fips_xonly_pubkey pubkey;
    size_t len;
    uint8_t payload[];
} fipsd_node_notice;
GoChannel *fipsd_node_handlers_notices(fipsd_node_handlers *h);
/* Opt in only while the IPv6 shim is consuming the built-in notice channel. */
void fipsd_node_handlers_host_notices(fipsd_node_handlers *h, bool active);
/* Release a notice taken from that channel. The consumer owns the plaintext of
 * a FIPSD_NOTICE_DATAGRAM payload; this wipes it before freeing the storage. */
void fipsd_node_notice_free(fipsd_node_notice *n);

/* Commands from any thread or fiber: owned, nonblocking enqueue to the
 * dispatcher (-1 when full or not attached). Results arrive as notices. */
int fipsd_node_handlers_connect(fipsd_node_handlers *h, const fips_peer_identity *peer,
                                fips_transport_id transport, const fips_transport_addr *addr);
/* Where a dial came from (upstream DialOrigin, peer/handshake.rs), carried by
 * its leg for the whole dial. ADDRESSED: the address was held for the peer
 * (configuration, an operator connect, a retry, an overlay advert, a LAN
 * advert for a configured peer). MDNS_ADVERT: an mDNS advert named the address
 * for a node this node is not configured to dial. NEIGHBOUR_CLAIM: a transport
 * neighbour (a BLE or Ethernet beacon) claimed the peer's key. A dial that
 * times out beside its peer's live link keeps its address as a path candidate
 * by its origin (hs_path_hold_lost_dial). */
typedef enum fipsd_dial_origin {
    FIPSD_DIAL_ADDRESSED, FIPSD_DIAL_MDNS_ADVERT, FIPSD_DIAL_NEIGHBOUR_CLAIM
} fipsd_dial_origin;
/* fipsd_node_handlers_connect, recording where the dial came from; that call
 * is this one with FIPSD_DIAL_ADDRESSED. */
int fipsd_node_handlers_connect_from(fipsd_node_handlers *h, const fips_peer_identity *peer,
                                     fips_transport_id transport, const fips_transport_addr *addr,
                                     fipsd_dial_origin origin);
/* Before initiating NAT traversal: true only if no link or outbound leg
 * exists for this peer. The dispatcher reads after earlier queued handoffs,
 * not from a possibly older control snapshot. Waits for the read or cancel;
 * false also on enqueue failure or shutdown. Never from the dispatcher.
 *
 * watch (may be NULL; copied): when the answer is false because an outbound
 * leg is pending and the peer holds no link, the dispatcher keeps it, one per
 * peer (a later one replaces it, keeping handed_off if either set it), and
 * runs idle on the first pass after that leg, and any leg that followed it,
 * ended with the peer still unlinked: the IK attempt failed (nostrc-ka1el).
 * A link coming up drops it unrun. idle runs on the dispatcher fiber, must
 * only enqueue, and returns false when it could not (it runs again on a later
 * pass). No timer: every leg's end is followed by a dispatcher pass. */
typedef struct fipsd_node_idle_watch {
    void *user;
    bool (*idle)(void *user, const fips_peer_identity *peer, const char *event_id, bool handed_off);
    char event_id[65]; /* the advert the attempt came from */
    bool handed_off;   /* armed by the caller's own handoff: the ended leg was its IK */
    uint64_t order;    /* advert's original CONNECT order, unchanged by a recheck */
} fipsd_node_idle_watch;
/* Ordered after earlier dials. On success the dispatcher owns message and
 * returns it once onto replies (caller reserves room), or frees it if the
 * channel closed. resolve fills in the result and must not block. On failure
 * the caller still owns message. No caller/actor lifetime is borrowed by a reply. */
typedef struct fipsd_node_idle_reply {
    GoChannel *channel;
    void *message;
    void (*resolve)(void *, bool);
} fipsd_node_idle_reply;
bool fipsd_node_handlers_traversal_idle(fipsd_node_handlers *h, const fips_peer_identity *peer,
    const fipsd_node_idle_watch *watch, fipsd_node_idle_reply reply);
/* A traversal handoff learns the identity, dials and arms the watch in one
 * dispatcher command. The result is sampled after the dial. */
bool fipsd_node_handlers_traversal_handoff(fipsd_node_handlers *h, const fips_peer_identity *peer,
    fips_transport_id transport, const fips_transport_addr *addr,
    const fipsd_node_idle_watch *watch, fipsd_node_idle_reply reply);
#ifdef FIPSD_TEST_HOOKS
extern void (*fipsd_test_traversal_idle_hook)(fipsd_node_handlers *);
#endif
int fipsd_node_handlers_disconnect(fipsd_node_handlers *h, const fips_node_addr *peer);
/* The control `connect` command's decision (upstream Node::api_connect): an
 * ephemeral dial, not persisted and not redialled; for a peer whose link is
 * live, no dial, and under multipath the address is held as a path candidate. */
typedef enum fipsd_peer_connect_outcome {
    FIPSD_PEER_CONNECT_DIALING,   /* a dial started, or one to the peer is under way */
    FIPSD_PEER_CONNECT_HELD,      /* held, its link not live: not dialled (no path to dial,
                                     or a dial to the peer is already under way) */
    FIPSD_PEER_CONNECT_REFRESHED, /* held, its link not live: dialled on the address beside it */
    FIPSD_PEER_CONNECT_LIVE,      /* the link is live: not dialled */
    FIPSD_PEER_CONNECT_CANDIDATE, /* live; the address is held as a new path candidate */
    FIPSD_PEER_CONNECT_BAD_PEER,  /* not a peer npub (or the node's own) */
    FIPSD_PEER_CONNECT_NO_TRANSPORT, /* no transport of that name, type or id */
    FIPSD_PEER_CONNECT_BAD_ADDRESS,  /* the transport does not take that address */
    FIPSD_PEER_CONNECT_BARRED,    /* barred after a redial loop */
    FIPSD_PEER_CONNECT_REFUSED    /* refused by admission (ACL, capacity, transport) */
} fipsd_peer_connect_outcome;
/* That command for (npub, transport, addr) from any thread: queued to the
 * dispatcher and waited for until it ran, without a deadline of its own, or
 * until `shutdown` is done. 0 with *outcome; EAGAIN (the mailbox is full or
 * not attached: nothing queued), ECANCELED (shutdown, or the dispatcher
 * dropped it unexecuted: nothing changed), ENOMEM. Never from the dispatcher. */
int fipsd_node_handlers_peer_connect(fipsd_node_handlers *h, const char *npub, const char *transport,
    const char *addr, GoContext *shutdown, fipsd_peer_connect_outcome *outcome);
/* Native seam (Tier B4 host_link/native owners): originate an application
 * datagram. Session setup, lookup and queueing happen on the dispatcher. */
int fipsd_node_handlers_send(fipsd_node_handlers *h, const fips_node_addr *dest,
                             uint16_t src_port, uint16_t dst_port, const uint8_t *payload, size_t len);
/* The same, but a full mailbox parks the caller (fiber or thread) until the
 * dispatcher takes the datagram or `cancel` (a done channel, may be NULL)
 * closes: back-pressure for owners that must not drop, such as the native
 * API's flow readers. -1 only when cancelled, closed or oversize. */
int fipsd_node_handlers_send_wait(fipsd_node_handlers *h, const fips_node_addr *dest, uint16_t src_port,
                                  uint16_t dst_port, const uint8_t *payload, size_t len, GoChannel *cancel);
/* Seed the identity cache (configured peers, rendezvous, native API). */
int fipsd_node_handlers_learn_identity(fipsd_node_handlers *h, const fips_peer_identity *peer);
/* Path candidate intake (upstream path_intake.rs, multipath v1 draft Section
 * 5.4 note): a source says the LINKED peer `peer` may be reachable at
 * (transport, addr). Only upstream's Feed::Mdns is ported: an mDNS advert,
 * one address at a time, reported to the peer's Bundle as a Discovery
 * candidate. Nothing is listed or stepped with multipath disabled or for a
 * peer the dispatcher does not hold; an unlinked peer is the dial path's. */
typedef enum fipsd_path_feed { FIPSD_PATH_FEED_MDNS } fipsd_path_feed;
int fipsd_node_handlers_path_intake(fipsd_node_handlers *h, const fips_node_addr *peer, fipsd_path_feed feed,
                                    fips_transport_id transport, const fips_transport_addr *addr);
/* Native datagram API sink (nostrc-9nxwk.4). With a sink installed, an
 * authenticated inbound datagram for an application port (above 1023) is
 * handed to it as an owned FIPSD_NOTICE_DATAGRAM (release it with
 * fipsd_node_notice_free) instead of the notice channel, and the sink's owner
 * counts the `native` received/drop outcomes exactly as upstream's rx_loop
 * does. Datagrams for the protocol and standard-service tiers (port 256, the
 * IPv6 shim, among them) and every other notice keep the notice channel. A
 * full sink drops the datagram and counts `drop_sink_full`. Install
 * before the sink's consumer starts; NULL uninstalls (after its consumer has
 * joined). Callable from any thread. */
void fipsd_node_handlers_set_native_sink(fipsd_node_handlers *h, GoChannel *sink);
/* The node's counter registry (relaxed atomics) for owners that count off
 * the dispatcher, such as the native API's own fibers. */
struct fipsd_metrics;
struct fipsd_metrics *fipsd_node_handlers_metrics(fipsd_node_handlers *h);
/* Multiple handler sets per process are fine; this is the configured peer list
 * seam: the startup peer-connect, which runs the peering floor (each
 * auto-connect peer not already linked or dialling) once the node runs. */
int fipsd_node_handlers_dial_configured(fipsd_node_handlers *h);
/* Nostr open discovery (upstream run_open_discovery_sweep, two-phase): an
 * open-discovery author's cached advert, its endpoints already vetted. The
 * dispatcher enqueues the author into the peering retry schedule (OPEN_ADVERT,
 * due now, expiring at twice the advert TTL) within the overlay budget, and a
 * later retry slot dials it; nothing dials in this call. An advert from a
 * configured peer only expedites that peer's pending retry. sweep: a catch-up
 * delivery (the startup sweep), held to startup_sweep_max_age_secs.
 *
 * The outcome goes back through feedback (may be NULL), on the dispatcher
 * fiber, without blocking: only an accepted outcome means the advert was
 * taken. A refusal for budget, or one before the node runs, also asks for a
 * re-offer: once the overlay has room again under a running node, reoffer
 * runs with that room (false: not taken, asked again on a later pass). Any
 * thread. */
#define FIPSD_NODE_OVERLAY_ENDPOINTS 4 /* FIPSD_PEERING_PATHS_PER_PEER */
typedef struct fipsd_node_overlay_endpoint {
    fips_transport_id transport;
    fips_transport_addr addr;
    /* NAT endpoint instead of a direct transport address. Borrowed context
     * lives through dispatcher shutdown; callback only enqueues, never blocks. */
    bool (*traverse)(void *, const fips_peer_identity *);
    void *traverse_user;
} fipsd_node_overlay_endpoint;
typedef enum fipsd_node_overlay_outcome {
    FIPSD_OVERLAY_ENQUEUED,         /* queued for the next retry slot */
    FIPSD_OVERLAY_PENDING,          /* already scheduled or dialling */
    FIPSD_OVERLAY_CONFIGURED,       /* a configured peer: its pending retry expedited */
    FIPSD_OVERLAY_REFUSED_BUDGET,   /* overlay, handshake or peer budget, or endpoint store, full */
    FIPSD_OVERLAY_REFUSED_NOT_RUNNING,
    FIPSD_OVERLAY_REFUSED_DRAINING,
    FIPSD_OVERLAY_REFUSED_STALE,    /* older than startup_sweep_max_age_secs at a catch-up */
    FIPSD_OVERLAY_REFUSED_CONNECTED,
    FIPSD_OVERLAY_REFUSED_INELIGIBLE, /* self, cooldown, barred or no endpoint */
    FIPSD_OVERLAY_REFUSED_DISABLED  /* open discovery is off */
} fipsd_node_overlay_outcome;
bool fipsd_node_overlay_accepted(fipsd_node_overlay_outcome);
const char *fipsd_node_overlay_outcome_name(fipsd_node_overlay_outcome);
typedef struct fipsd_node_overlay_feedback {
    void *user;
    void (*outcome)(void *, const fips_peer_identity *author, const char *event_id, fipsd_node_overlay_outcome);
    bool (*reoffer)(void *, size_t room);
    char event_id[65]; /* copied with this advert command */
} fipsd_node_overlay_feedback;
int fipsd_node_handlers_overlay_advert(fipsd_node_handlers *h, const fips_peer_identity *peer,
    uint64_t created_at_secs, bool sweep, const fipsd_node_overlay_endpoint *endpoints, size_t count,
    const fipsd_node_overlay_feedback *feedback);
#endif
