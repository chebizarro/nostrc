#include "node/perf_profile.h"
#include "instr/recorder.h"
#ifndef FIPSD_NODE_HANDLERS_INTERNAL_H
#define FIPSD_NODE_HANDLERS_INTERNAL_H
#include "node/handlers/handlers.h"
#include "peer/link.h"
#include "peer/table.h"
#include "peer/identities.h"
#include "host_os.h"
#include "node/dataplane/dataplane.h"
#include "log.h"
#include "node/acl.h"
#include "node/metrics.h"
#include "node/stats.h"
#include "node/diag.h"
#include "node/peering/peering.h"
#include <fips/proto/settle/output.h>
#include <fips/proto/fmp/mod.h>
#include <fips/proto/fmp/rekey.h>
#include <fips/proto/fsp/mod.h>
#include <fips/proto/fsp/rekey.h>
#include <fips/proto/stp/mod.h>
#include <fips/proto/bloom/mod.h>
#include <fips/proto/lookup/mod.h>
#include <fips/proto/routing/mod.h>
#include <fips/proto/mmp/mod.h>
#include <fips/proto/path/mod.h>
#include <fips/proto/probe/mod.h>
#include <fips/node/session.h>
#include <fips/node/rate_limit.h>
#include <fips/node/stats_history.h>
#include <fips/cache/coord_cache.h>
#include <fips/identity/key.h>
#include <fips/identity/node_addr.h>
#include <fips/identity/address.h>
#include <fips/identity/encoding.h>
#include "control/protocol.h"
#include "select.h"
#include <jansson.h>
#include <sodium.h>
#include <string.h>
#include <stdlib.h>

#define HMOD "node"
#define FIPSD_HANDLERS_WIRE 2048u
#define FIPSD_HANDLERS_PENDING_MAX 16u
#define FIPSD_HANDLERS_PEER_WAIT_MAX 16u
#define FIPSD_HANDLERS_COORD_ADDRS 80u
#define FIPSD_HANDLERS_PROBE_JOBS FIPS_PROBE_MAX_CONCURRENT_PROBES
#define FIPSD_HANDLERS_DATAGRAM_MAX 1400u

typedef struct fipsd_node_handlers handlers;
#ifdef FIPSD_TEST_HOOKS
extern void (*fipsd_test_peer_before_park)(void);
#endif
/* Outbound carrier transaction and IK credentials. Once connected, settle
 * owns the transcript, index lease and all handshake timers. */
typedef struct pending_leg {
    bool used, hs_live, has_ticket, configured, settled;
    bool beside; /* dialled beside a held link gone quiet (hs_dial_beside) */
    fipsd_dial_origin origin;
    enum {HS_DIAL_IDLE, HS_DIAL_RETIRED, HS_DIAL_SENT, HS_DIAL_UNSENT} feedback;
    fips_rekey_hs hs;
    fips_rekey_index_lease lease; /* owns only until DIAL commits */
    uint32_t index; /* nonowning receive selector after DIAL */
    fips_peer_identity expected;
    fips_transport_id transport;
    fips_transport_addr addr;
    fips_link_id link;
    fipsd_peer_ticket ticket;
    fips_instant started, connect_deadline;
} pending_leg;
/* H1: a known peer's authenticated msg1 in another startup epoch is held here
 * instead of evicting the live link. Host-only: never a peer-table member, a
 * published dataplane epoch or an index-map binding. One candidate per live
 * peer, hs_limiter.max_pending node-wide, released at the hold deadline. */
typedef struct restart_candidate {
    bool used, replace, redial;
    fips_rekey_completed done;   /* keys derived from our fresh msg2 ephemeral */
    uint32_t index; /* candidate index owned by settlement, not published */
    fips_rekey_wire msg1, msg2;  /* exact-retransmit match, resend and setup record */
    uint8_t ephemeral[32];
    fips_transport_id transport;
    fips_transport_addr addr;
    fips_link_id link;
} restart_candidate;
/* Host record beside each table member (dispatcher-only). */
/* What the node saw of a held peer's end-to-end session frames since its
 * promotion (upstream PeerData seen): read at a redial's proof, where the
 * core's split rule needs unreadable frames over the peer's own link. */
typedef struct hs_seen {
    uint32_t readable, unreadable, relayed;
    bool has_lastbad;
    fips_instant lastbad;
} hs_seen;
typedef struct peer_rec {
    bool used, path_live, tree_pending, filter_pending, heard, disconnecting;
    bool tree_mtu_warned;
    fips_node_addr addr;
    fipsd_active_peer *peer;
    restart_candidate restart;
    uint64_t confirmed_leg; /* worker generation if a leg was adopted on this link */
    fips_path_bundle *path;
    struct hs_path_listing *listing; /* path.c: what the intake feeds list; lazily allocated */
    fips_instant last_heard, last_tree_announce, established_at;
    uint64_t tree_sent, tree_received, frames_in, frames_out, bytes_in, bytes_out;
    uint64_t announce_sequence;
    uint64_t bloom_inflight; /* sequence awaiting seal/send completion; zero means none */
    bool has_announce_counter;
    uint64_t announce_counter;
    uint32_t rtt_ms;
    bool has_rtt;
    fipsd_peer_tokens coord_hints;
    hs_seen seen;
    /* nostrc-2fbim: this incarnation's link opens submitted and not yet
     * completed; a carrier loss read meanwhile, at the closed endpoint, waits
     * for the closed_wait of them submitted before it (hs_carrier_closed). */
    uint64_t serial;
    uint32_t link_opens, closed_wait;
    fips_transport_id closed_transport;
    fips_transport_addr closed_addr;
} peer_rec;
typedef struct index_entry { bool used; uint32_t index; fips_rekey_transport transport; fips_node_addr peer; } index_entry;
/* L4 (nostrc-f66sr.10) plaintext ownership. A user datagram is copied, never
 * shared, so each copy has one owner that wipes it (hs_wipe) at the end of its
 * own tenure and never earlier: the HCMD_SEND flexible payload until
 * command_free; a session_ext.pending or held[].items slot until it is
 * consumed, dropped as oldest, expired, closed with its session or freed at
 * teardown; the dispatcher scratch (send_data's body, h->session_plain) until
 * fipsd_dp_seal has copied it into a pooled packet; an inbound DataPacket is
 * copied from the packet into a fipsd_node_notice its consumer releases with
 * fipsd_node_notice_free. Borrowed, not ours: the pooled fipsd_dp_packet slab a
 * worker holds from submit until the dispatcher destroys the completed job
 * (only its recycle wipes it), which is also the plaintext handed to
 * hs_session_message. Slots at or beyond pending_len/len are always zero. */
typedef struct pending_datagram { uint16_t src_port, dst_port; size_t len; uint8_t bytes[FIPSD_HANDLERS_DATAGRAM_MAX]; } pending_datagram;
/* Which owner finished with its plaintext copy (test observation only). */
typedef enum fipsd_wipe_event {
    FIPSD_WIPE_PENDING_CONSUMED, FIPSD_WIPE_PENDING_DROPPED, FIPSD_WIPE_PENDING_CLOSED,
    FIPSD_WIPE_HELD_CONSUMED, FIPSD_WIPE_HELD_DROPPED, FIPSD_WIPE_HELD_EXPIRED,
    FIPSD_WIPE_SCRATCH, FIPSD_WIPE_COMMAND, FIPSD_WIPE_NOTICE, FIPSD_WIPE_TEARDOWN,
    FIPSD_WIPE_COUNT
} fipsd_wipe_event;
#ifdef FIPSD_TEST_HOOKS
/* Test seam, compiled only into a test's own copy of handlers.c/session.c:
 * observes each wipe after it happened and whether the bytes were non-zero.
 * `h` is NULL for owners released off the dispatcher (commands, notices). */
typedef void (*fipsd_wipe_hook)(void *user, handlers *h, fipsd_wipe_event ev, const uint8_t *bytes, size_t size, bool was_dirty);
extern fipsd_wipe_hook fipsd_test_wipe_hook;
extern void *fipsd_test_wipe_user;
/* Runs on the dispatcher at the start of each control command, in the
 * test-local provider.c copy: dispatcher state read without a race. */
typedef void (*fipsd_control_hook)(void *user, handlers *h, const char *name);
extern fipsd_control_hook fipsd_test_control_hook;
extern void *fipsd_test_control_user;
#endif
/* outputs_clear wipes items[0, count) and count. An empty list owns nothing;
 * this guard only skips the call on the dataplane's frequent empty lists. */
static inline void hs_outputs_clear(fips_rekey_outputs *out)
{ if (out->count) fips_rekey_outputs_clear(out); }
static inline void hs_wipe(handlers *h, fipsd_wipe_event ev, void *bytes, size_t size)
{
#ifdef FIPSD_TEST_HOOKS
    bool dirty = size && !sodium_is_zero(bytes, size);
#endif
    sodium_memzero(bytes, size);
#ifdef FIPSD_TEST_HOOKS
    if (fipsd_test_wipe_hook) fipsd_test_wipe_hook(fipsd_test_wipe_user, h, ev, bytes, size, dirty);
#else
    (void)h; (void)ev;
#endif
}
/* Host state beside each session table entry. */
typedef struct session_ext {
    bool used, established, mmp_live, has_dest_coords, is_initiator;
    fips_node_addr peer;
    fips_mmp_session_state mmp;
    fips_mmp_owd_sample owd[64];
    pending_datagram *pending;
    size_t pending_len, pending_capacity;
    fips_node_addr dest_coords[FIPSD_HANDLERS_COORD_ADDRS];
    size_t dest_count;
    fips_node_addr carrier; /* last authenticated arrival link peer */
    fips_instant created, last_data;
    uint64_t sent, received, rekeys;
} session_ext;
typedef struct configured_peer {
    bool used;
    fips_peer_identity identity;
    fips_transport_id transport;
    fips_transport_addr addr;
    bool auto_reconnect;
} configured_peer;
/* An open-discovery author's vetted advert endpoints, kept for its
 * OPEN_ADVERT retry entry (the core's entries keep no addresses). */
typedef struct hs_overlay_slot {
    bool used;
    fips_peer_identity identity;
    size_t count;
    fipsd_node_overlay_endpoint to[FIPSD_NODE_OVERLAY_ENDPOINTS];
} hs_overlay_slot;
/* The dispatcher's peering reconciler (node/handlers/peering.c). */
typedef struct hs_peering {
    fipsd_peering core;
    fipsd_peering_retry *entries;
    size_t capacity;                 /* peer_capacity + open_max_pending */
    fipsd_peering_policy policy;
    fipsd_peering_peer *peers;       /* peer_capacity: the auto-connect view */
    hs_overlay_slot *overlay;
    size_t overlay_capacity;         /* open_max_pending */
    size_t max_peers, max_links, max_connections; /* node.limits, 0 unlimited */
    fips_node_addr *connected, *connecting, *barred; /* observed scratch */
    fipsd_peering_leg *legs;
    fipsd_peering_action *actions;
    size_t action_capacity;
    fipsd_peering_gate gate;         /* last published state seen */
    uint64_t startup_max_age_secs;   /* node.rendezvous.nostr.startup_sweep_max_age_secs */
    bool reoffer_wanted;             /* a refusal asked for room again */
    fipsd_node_overlay_feedback reoffer;
    /* Declined traversals waiting for their peer's pending leg to end
     * (fipsd_node_handlers_traversal_idle, nostrc-ka1el): peer_capacity. */
    struct hs_idle_watch { bool used; fips_peer_identity peer; fipsd_node_idle_watch watch; } *idle;
    size_t idle_used;
} hs_peering;
typedef struct probe_job {
    bool used;
    uint64_t id;
    fips_node_addr target;
    fips_probe *probe; /* heap: ~4 MiB with path facts */
    fips_probe_snapshot *report;
    uint64_t finished_ms;
    /* probe.rs ProbeJob: the traffic baseline taken when the session this job
     * opened was established, and the host's refusal of the core's teardown
     * (reported as `session_left_intact`, never as a teardown that did not
     * happen). */
    bool has_baseline, teardown_refused;
    uint64_t sent_at_establish, received_at_establish;
    fips_instant last_data_at_establish;
    fips_probe_left_intact refused_reason;
    /* probe.rs ProbeJob lookup_outcome/lookup_fanout: what InitiateLookup did,
     * handed to the core by the next observation (taken once). Without it the
     * bloom stage of any non-direct target can only time out as no_response. */
    bool has_lookup_outcome, has_lookup_fanout;
    bool session_not_admitted;
    fips_probe_lookup_outcome_kind lookup_outcome;
    size_t lookup_fanout;
} probe_job;

typedef enum handler_command_kind {
    HCMD_CONNECT, HCMD_DISCONNECT, HCMD_SEND, HCMD_LEARN_IDENTITY, HCMD_DIAL_CONFIGURED,
    HCMD_PATH_INTAKE, HCMD_OVERLAY_ADVERT,
    HCMD_CONTROL, /* live control command with a shared execution ticket */
    HCMD_PEER_CONNECT, /* libfipsnode's connect: params and a ticket, answered with its outcome */
    HCMD_TRAVERSAL_IDLE, /* ordered behind any queued IK dial */
    HCMD_TRAVERSAL_HANDOFF /* dial and arm the watch together */
} handler_command_kind;
/* Shared by a queued handler command and its waiting fiber (handlers.c).
 * The dispatcher claims it before any state mutation; the waiter abandons it at
 * its execution deadline or shutdown. The ticket owns the JSON reply. */
typedef struct hs_control_ticket hs_control_ticket;
typedef struct handler_command {
    FIPSD_PERF_QUEUE_FIELD
    handler_command_kind kind;
    fips_peer_identity identity;
    fips_node_addr node;
    fips_transport_id transport;
    fips_transport_addr addr;
    uint16_t src_port, dst_port;
    fipsd_path_feed feed; /* HCMD_PATH_INTAKE */
    fipsd_dial_origin origin; /* HCMD_CONNECT */
    uint64_t created_at_secs; /* HCMD_OVERLAY_ADVERT; endpoints in payload */
    bool sweep;
    fipsd_node_overlay_feedback feedback;
    fipsd_node_idle_watch idle; /* HCMD_TRAVERSAL_IDLE; idle NULL: none */
    fipsd_node_idle_reply idle_reply;
    char name[32];
    json_t *params;
    hs_control_ticket *ticket; /* one of the ticket's two references, when present */
    size_t len;
    uint8_t payload[];
} handler_command;

/* Handler deadline cache (timeout.c, nostrc-w3tfz). Invariant while !stale:
 * due[k] is absent only when subsystem k arms nothing, and is never later than
 * its earliest armed deadline. Mutations either fold the touched entry's new
 * deadline in (hot paths: it can only move due earlier) or mark the cache
 * stale (rare structural changes); a fold that is missed is caught by the
 * Debug audit and, in Release, by the periodic exact rescan (timeout.c). */
typedef enum hs_timer_kind { HS_TIMER_LEGS, HS_TIMER_SESSIONS, HS_TIMER_PATHS, HS_TIMER_COUNT } hs_timer_kind;
typedef struct hs_timers {
    fips_instant due[HS_TIMER_COUNT];
    fips_instant verified; /* last exact rescan */
    bool stale;            /* rescan before the next use */
    bool touched;          /* an event ran since the last exact rescan */
} hs_timers;

struct fipsd_node_handlers {
    fipsd_node_handlers_config cfg;
    /* Attached (dispatcher fiber) */
    bool attached, running;
    const fipsd_node_context *ctx;
    fipsd_peer_dispatcher *peers;
    const fipsd_transport_registry *registry;
    fipsd_runtime *runtime;
    GoContext *cancel;
    fips_clock clock;
    fips_entropy entropy;
    const fips_identity *identity;
    fips_secp *secp;
    fips_node_addr me;
    fips_peer_key my_key;
    uint8_t epoch[8];
    char npub[FIPS_NIP19_CAPACITY];
    fips_rekey_node_keys local;
    fips_rekey_tag_source tags;
    fips_index_allocator indices;
    uint32_t *index_storage;
    fips_rekey_params link_params, session_params;
    fips_instant origin, started_at, next_tick;
    fips_instant publish_allowed; /* hs_poll coalesces dirty-driven snapshot builds until here */
    hs_timers timers;
    uint64_t wall_offset_ms; /* wall clock at origin */
    uint64_t next_link_id;
    struct hs_settlement *settlement;    /* dispatcher-owned, created on first input */
    /* Distinct buffers per nesting level: the inbound frame (decrypted in place),
     * the executor's wire assembly for links and sessions, datagram wrapping,
     * link sealing, router output and the rekey Env scratch. */
    uint8_t in_wire[FIPSD_HANDLERS_WIRE], link_exec_wire[FIPSD_HANDLERS_WIRE], session_exec_wire[FIPSD_HANDLERS_WIRE];
    uint8_t dg_buf[FIPSD_HANDLERS_WIRE], link_plain[FIPSD_HANDLERS_WIRE], link_wire[FIPSD_HANDLERS_WIRE];
    uint8_t route_buf[FIPSD_HANDLERS_WIRE], scratch[FIPSD_HANDLERS_WIRE], msg_buf[FIPSD_HANDLERS_WIRE];
    uint8_t tx_msg[FIPSD_HANDLERS_WIRE], session_frame[FIPSD_HANDLERS_WIRE], session_plain[FIPSD_HANDLERS_WIRE];
    uint8_t session_wire[FIPSD_HANDLERS_WIRE], lookup_bytes[FIPSD_HANDLERS_WIRE];
    fips_bloom_action *bloom_actions;    /* peer_capacity + 1 */
    fips_path_output *path_outputs;      /* FIPS_PATH_OUTPUTS_MAX */
    fips_probe_path_facts *probe_facts;
    /* Output lists: a machine's outputs are executed to completion before any
     * nested machine step; deliveries are deferred past the execute call. */
    fips_rekey_outputs link_out, session_out, step_out;
    /* A closed session's carry, which nothing reads: session.c close_entry's,
     * wiped as soon as the removal returns (a ~8.5 KB stack local on the
     * tick's idle purge before nostrc-ulogl). */
    fips_rekey_carry session_discard;
    /* Peers and pending legs */
    peer_rec *recs;
    pending_leg *legs;
    index_entry *index_map;
    size_t index_map_capacity;
    configured_peer *configured;
    hs_peering peering;
    fips_handshake_rate_limiter hs_limiter;
    fips_fmp_silent_sessions silent;
    fips_fmp_silent_record *silent_storage;
    /* Held restart candidates. The supplementary restart memory (retired
     * epochs, expired candidates' cooldowns) is the settlement core's. */
    size_t restart_pending;
    /* Tree */
    fips_tree_state *tree;
    fips_stp_peer *tree_peers;
    fips_instant last_reeval;
    fips_node_addr my_coord_addrs[FIPSD_HANDLERS_COORD_ADDRS];
    size_t my_coord_count;
    fips_tree_announce *announce_scratch;
    fips_tree_coordinate *coord_scratch;
    /* Bloom */
    fips_bloom_state bloom;
    fips_bloom_peer *bloom_peers;
    fips_node_addr *leaves;
    uint64_t bloom_floor;
    fips_bloom_filter filter_scratch;
    /* Lookup, coordinate and identity caches */
    fips_lookup lookup;
    fips_recent_request *recent;
    fips_pending_lookup *pending_lookups;
    fips_lookup_backoff_entry *backoff_entries;
    fips_lookup_forward_entry *forward_entries;
    fips_lookup_sign_limiter sign_limiter;
    fips_sign_entry *sign_entries;
    fips_lookup_request *request_scratch;
    fips_lookup_response *response_scratch;
    fips_coord_cache cache;
    fips_coord_slot *cache_slots;
    uint32_t *cache_index;
    fipsd_identity_cache identities;
    fipsd_identity_entry *identity_entries;
    fips_router router;
    /* Sessions */
    fips_session_table sessions;
    fips_session_entry *session_entries;
    session_ext *session_ext;
    fips_session_setup_limiter setup_limiter;
    fips_setup_entry *setup_entries;
    struct hs_held {
        bool used, retrying;
        fips_node_addr dest;
        pending_datagram *items;
        size_t len;
        fips_instant since;
        uint64_t attempt;
    } *held;
    uint64_t next_host_attempt;
    size_t host_attempt_full; /* full FIFOs that a terminal completion can free */
    size_t held_used;          /* held[] slots in use: the hot paths skip the scan at 0 */
    bool peers_seen;           /* routing hold (upstream RoutingHold): peers since peers_since */
    fips_instant peers_since;
    /* Probes */
    probe_job probes[FIPSD_HANDLERS_PROBE_JOBS];
    uint64_t next_probe_id;
    uint64_t rec_serial; /* peer_rec.serial of the last record allocated */
    /* Diagnostics */
    handler_counters counters;
    uint64_t drop_log[FIPSD_DROP_LOG_COUNT]; /* fipsd_drop_log_due thresholds, stats tick only */
    fipsd_metrics metrics;
    fipsd_diag_budget diag;
    fipsd_dataplane *dataplane; /* .7: bounded jobs + immutable routing/epoch tables */
    fips_stats_history *history;
    fips_peer_stats *history_peers;
    fips_peer_snapshot *history_samples;
    fipsd_stats_views stats_views; /* immutable history views for snapshots */
    /* Control */
    GoSwap *snapshot;
    nsync_mu peer_wait_mu;
    GoChannel *peer_waiters[FIPSD_HANDLERS_PEER_WAIT_MAX]; /* guarded by peer_wait_mu */
    bool dirty;
    GoChannel *commands, *notices;
    struct host_notice *host_notice_head, *host_notice_tail;
    _Atomic bool host_notices_active;
    GoChannel *host_notices_changed;
    uint64_t snapshot_generation;
    struct cache_view *cache_view; /* provider.c: the coordinate-cache section snapshots share */
    /* Native datagram API sink (handlers.h); loaded on every delivery. */
    _Atomic(GoChannel *) native_sink;
};

/* settle/maps.c */
peer_rec *hs_rec_find(handlers *h, const fips_node_addr *addr);
bool hs_dial_pending(const handlers *h, const fips_node_addr *peer);
peer_rec *hs_rec_by_peer(handlers *h, const fipsd_active_peer *peer);
peer_rec *hs_rec_alloc(handlers *h, fipsd_active_peer *peer);
void hs_rec_free(handlers *h, peer_rec *rec);
configured_peer *hs_configured_find(handlers *h, const fips_node_addr *addr);
void hs_index_bind(handlers *h, const fips_node_addr *peer, fips_rekey_transport transport, uint32_t index);
void hs_index_unbind(handlers *h, fips_rekey_transport transport, uint32_t index);
peer_rec *hs_index_lookup(handlers *h, fips_rekey_transport transport, uint32_t index);
/* A multipath-enabled Bundle resolves receive indices from any ingress transport. */
static inline bool hs_rec_multipath(const peer_rec *rec)
{ return rec && rec->path_live && rec->path->params.cfg.enabled; }
void hs_index_forget_peer(handlers *h, const fips_node_addr *peer);

/* settle/exec/install.c: the caller retains cleanup responsibility for a
 * ticket/lease not consumed by the install. Settlement effects only: facts
 * (completed in place) and the closing carry are the run's scratch. */
bool hs_import_link(handlers *, fipsd_active_peer *, fips_rekey_completed *,
    fips_rekey_index_lease *, fips_rekey_index, fips_rekey_setup_facts *facts);
peer_rec *hs_install_prepared_peer(handlers *h, fipsd_active_peer *peer, fipsd_transport *t,
    fips_rekey_completed *done, fips_rekey_index_lease *lease, fips_rekey_index theirs,
    fips_rekey_setup_facts *facts, fipsd_peer_ticket *ticket);
/* handlers.c */
fips_instant hs_now(handlers *h);
uint64_t hs_now_ms(handlers *h);     /* monotonic millis since origin */
uint64_t hs_wall_ms(handlers *h);    /* wall clock millis */
uint64_t hs_wall_secs(handlers *h);
uint64_t hs_elapsed_ms(fips_instant now, fips_instant earlier);
uint64_t hs_until_ms(fips_instant at, fips_instant now); /* UINT64_MAX absent */
uint64_t hs_min_wait(uint64_t a, fips_instant at, fips_instant now);
void hs_notice(handlers *h, fipsd_notice_kind kind, const fips_node_addr *peer, const uint8_t *payload, size_t len);
void hs_notice_full(handlers *h, const fipsd_node_notice *notice, const uint8_t *payload, size_t len);
fipsd_transport *hs_transport(handlers *h, fips_transport_id id);
bool hs_peer_identity(handlers *h, const fips_peer_key *key, fips_peer_identity *out);
void hs_mark_dirty(handlers *h);
bool hs_acl_authorize(handlers *, const fips_peer_identity *, const char *context);
/* handshake.c */
bool hs_handshake_frame(handlers *h, fipsd_transport *t, const fips_transport_addr *from, uint8_t *frame, size_t len, int phase);
bool hs_dial(handlers *h, const fips_peer_identity *peer, fips_transport_id transport, const fips_transport_addr *addr, bool configured);
/* hs_dial, recording where the dial came from on its leg; hs_dial is this
 * with FIPSD_DIAL_ADDRESSED (upstream initiate_connection_from). */
bool hs_dial_from(handlers *h, const fips_peer_identity *peer, fips_transport_id transport, const fips_transport_addr *addr,
                  bool configured, fipsd_dial_origin origin);
/* Upstream try_active_peer_alternative_addresses' dial (nostrc-fz3ea): a
 * held peer whose link is not live is dialled at `addr` beside that link,
 * as an operator dial (not configured). False when refused (ACL, admission,
 * a bar, the transport); true with *started when this call began the dial,
 * without it when one to the peer is already under way (one leg per peer). */
bool hs_dial_beside(handlers *h, const fips_peer_identity *peer, fips_transport_id transport,
                    const fips_transport_addr *addr, bool *started);
bool hs_disconnect(handlers *h, const fips_node_addr *peer, fips_fmp_disconnect_reason reason, bool notify_peer);
/* Clear a redial-loop bar (fipsctl acl unbar): false when none is running. */
bool hs_unbar(handlers *h, const fips_node_addr *peer);
/* Count one end-to-end session frame from the held peer src that arrived over
 * link_peer's link (upstream note_session). */
void hs_session_seen(handlers *h, const fips_node_addr *src, const fips_node_addr *link_peer, bool readable);
void hs_leg_transport_event(handlers *, pending_leg *, bool connected);
bool hs_peer_effects(handlers *h, fipsd_active_peer *peer, const fipsd_peer_actions *actions);
/* exact: earliest leg, restart-hold and peering deadline. now is the scan's
 * one instant: a bar or hold read at a later clock than the cache it is
 * audited against would look expired. */
fips_instant hs_legs_next(handlers *h, fips_instant now);
bool hs_legs_poll(handlers *h, fips_instant now);
void hs_carrier_lost(handlers *, peer_rec *, bool orphaned);
void hs_carrier_closed(handlers *, peer_rec *, fips_transport_id, const fips_transport_addr *);
void hs_link_open_done(handlers *, const fips_node_addr *carrier, uint64_t serial);
void hs_remove_peer(handlers *h, peer_rec *rec, fips_rekey_close why, bool notify_peer, fips_fmp_disconnect_reason reason);
void hs_close_all(handlers *h);
bool hs_dial_configured(handlers *h);
/* peering.c */
bool hs_peering_init(handlers *h);
void hs_peering_free(handlers *h);
void hs_peering_observe(handlers *h);
void hs_peering_poll(handlers *h, fips_instant now);
void hs_peering_startup(handlers *h);
fips_instant hs_peering_next(handlers *h, fips_instant now);
void hs_peering_dial_failed(handlers *h, const fips_node_addr *peer, const fips_link_id *ending);
void hs_peering_removed(handlers *h, const fips_node_addr *peer, fips_settle_why why, bool replaced);
void hs_peering_forget(handlers *h, const fips_node_addr *peer);
void hs_peering_barred(handlers *h, const fips_node_addr *peer);
void hs_peering_overlay(handlers *h, const fips_peer_identity *peer, uint64_t created_at_secs, bool sweep,
    const fipsd_node_overlay_endpoint *to, size_t count, const fipsd_node_overlay_feedback *feedback);
void hs_peering_reoffer(handlers *h);
/* HCMD_TRAVERSAL_IDLE's read: whether the peer has neither link nor pending
 * leg; when only its leg is pending, keeps `watch` for hs_peering_idle. */
bool hs_peering_traversal_idle(handlers *h, const fips_peer_identity *peer, const fipsd_node_idle_watch *watch);
/* Each dispatcher pass: run the kept watches whose peer went idle unlinked. */
void hs_peering_idle(handlers *h);
/* H1 eviction gate: candidate frames use the ordinary worker pool under a
 * clone of the candidate's keys, never the live link's; the result on the
 * dispatcher is the only place the incumbent is closed for a restart. */
bool hs_restart_frame(handlers *, fipsd_transport *, const fips_transport_addr *, const uint8_t *, size_t, const fips_fmp_encrypted_header *);
bool hs_restart_result(handlers *, const fipsd_crypto_job *);
/* rekey.c */
typedef struct link_exec_result { bool teardown, replace, redial, restart, delivered; size_t begin, end; uint64_t counter, epoch; } link_exec_result;
void hs_env(handlers *h, fips_rekey_env *env, fips_rekey_transport transport);
void hs_release_outputs(handlers *h, const fips_node_addr *peer, fips_rekey_outputs *out);
bool hs_link_execute(handlers *h, peer_rec *rec, const fips_transport_addr *arrival, uint8_t *input, size_t len, link_exec_result *result);
bool hs_link_step(handlers *h, peer_rec *rec, fips_rekey_input input, const fips_transport_addr *arrival, uint8_t *frame, size_t len, link_exec_result *result);
bool hs_link_send(handlers *h, peer_rec *rec, const uint8_t *message, size_t len);
bool hs_link_send_to(handlers *h, peer_rec *rec, fips_transport_id transport, const fips_transport_addr *to, const uint8_t *message, size_t len);
bool hs_link_frame(handlers *h, peer_rec *rec, fipsd_transport *t, const fips_transport_addr *from, uint8_t *frame, size_t len);
bool hs_session_execute(handlers *h, fips_session_entry *entry, const uint8_t *input, size_t len);
void hs_link_message(handlers *h, peer_rec *rec, fipsd_transport *t, const fips_transport_addr *from, uint64_t epoch, const uint8_t *message, size_t len);
/* tree.c */
bool hs_tree_init(handlers *h);
void hs_tree_peer_added(handlers *h, peer_rec *rec);
void hs_tree_peer_removed(handlers *h, peer_rec *rec);
void hs_tree_announce_received(handlers *h, peer_rec *rec, const uint8_t *body, size_t len);
bool hs_tree_send_announce(handlers *h, peer_rec *rec, bool force);
void hs_tree_tick(handlers *h, fips_instant now);
bool hs_tree_is_parent(handlers *h, const fips_node_addr *peer);
bool hs_tree_is_child(handlers *h, const fips_node_addr *peer);
const fips_tree_coordinate *hs_tree_peer_coords(handlers *h, const fips_node_addr *peer);
void hs_tree_refresh_my_addrs(handlers *h);
void hs_tree_ranking(handlers *h, fips_stp_peer_cost *costs, size_t capacity, fips_stp_ranking *out);
/* bloom.c */
bool hs_bloom_init(handlers *h);
void hs_bloom_peer_added(handlers *h, peer_rec *rec);
void hs_bloom_peer_removed(handlers *h, peer_rec *rec);
void hs_bloom_filter_received(handlers *h, peer_rec *rec, const uint8_t *body, size_t len);
void hs_bloom_roles(handlers *h);
void hs_bloom_refresh(handlers *h, fips_instant now, bool force_all);
void hs_bloom_complete(handlers *, peer_rec *, const fips_bloom_action *, bool sent, uint64_t epoch, uint64_t counter);
void hs_bloom_rr(handlers *h, peer_rec *rec);
const fips_bloom_filter *hs_bloom_peer_filter(handlers *h, const fips_node_addr *peer);
bool hs_bloom_may_reach(handlers *h, const fips_node_addr *peer, const fips_node_addr *target);
/* lookup.c */
bool hs_lookup_init(handlers *h);
void hs_lookup_request_received(handlers *h, peer_rec *rec, const uint8_t *body, size_t len);
void hs_lookup_response_received(handlers *h, peer_rec *rec, const uint8_t *body, size_t len);
void fipsd_dp_hint(handlers *h, peer_rec *from, const fips_node_addr *key, fips_fsp_coords coords);
void fipsd_dp_warm(handlers *h, peer_rec *from, const fips_session_datagram *dg);
void fipsd_dp_stated(handlers *h, const fips_node_addr *peer, fips_fsp_coords coords);
bool hs_lookup_initiate(handlers *h, const fips_node_addr *target);
fips_probe_lookup_outcome_kind hs_lookup_initiate_outcome(handlers *h, const fips_node_addr *target, size_t *fanout);
void hs_lookup_tick(handlers *h, fips_instant now);
/* capacity 0 (addrs may be NULL): whether dest is cached, nothing copied. */
bool hs_cache_lookup(handlers *h, const fips_node_addr *dest, fips_node_addr *addrs, size_t capacity, size_t *count, uint16_t *path_mtu);
const fips_tree_coordinate *hs_cache_coords(void *ctx, const fips_node_addr *dest, fips_instant now);
/* session.c */
bool hs_session_init(handlers *h);
void hs_session_poll(handlers *h, fips_instant now);
bool hs_session_open(handlers *h, const fips_node_addr *dest, bool *not_admitted);
bool hs_session_send_message(handlers *h, fips_session_entry *entry, session_ext *ext, uint8_t msg_type, const uint8_t *body, size_t len);
void hs_session_datagram_received(handlers *h, peer_rec *rec, const uint8_t *body, size_t len);
bool hs_session_send(handlers *h, const fips_node_addr *dest, uint16_t src_port, uint16_t dst_port, const uint8_t *payload, size_t len);
void hs_session_tick(handlers *h, fips_instant now);
fips_instant hs_session_next(handlers *h); /* exact: earliest session machine wake */
void hs_session_close_all(handlers *h);
void hs_session_peer_removed(handlers *h, const fips_node_addr *peer);
bool hs_session_redial(handlers *, const fips_node_addr *); /* whether the session opened again */
void hs_session_coords_resolved(handlers *h, const fips_node_addr *dest);
void hs_host_complete(handlers *h, const fips_node_addr *dest, uint64_t attempt, bool sent);
session_ext *hs_session_ext(handlers *h, const fips_session_entry *entry);
bool hs_route_datagram(handlers *h, const fips_session_datagram *dg, const fips_node_addr *exclude, bool incoming_ce);
void hs_session_message(handlers *h, fips_session_entry *entry, uint64_t epoch, uint64_t counter, const uint8_t *plaintext, size_t len);
void hs_routing_signal(handlers *h, peer_rec *rec, const fips_node_addr *src, const uint8_t *frame, size_t len);
/* mmp.c */
void hs_mmp_peer_added(handlers *h, peer_rec *rec);
static inline bool hs_mmp_current_epoch(const fips_rekey *m, uint64_t epoch)
{
    uint64_t current;
    return m && fips_rekey_tag(m, FIPS_REKEY_Current, &current) && current == epoch;
}
bool hs_mmp_link_evidence(const peer_rec *rec, fips_mmp_link_evidence *out);
void hs_mmp_link_unsent(handlers *h, peer_rec *rec, uint64_t epoch, uint64_t counter);
void hs_mmp_session_unsent(handlers *h, const fips_node_addr *dest, uint64_t epoch, uint64_t counter);
void hs_mmp_frame_received(handlers *h, peer_rec *rec, uint64_t epoch, uint64_t counter, uint32_t sender_ts, size_t bytes, bool ce);
void hs_mmp_frame_sent(handlers *h, peer_rec *rec, uint64_t counter, uint32_t timestamp, size_t bytes);
void hs_mmp_report_received(handlers *h, peer_rec *rec, uint64_t epoch, fips_link_message_type type, const uint8_t *body, size_t len);
void hs_mmp_tick(handlers *h, fips_instant now);
bool hs_mmp_srtt(handlers *h, const peer_rec *rec, double *out);
double hs_mmp_link_cost(handlers *h, const peer_rec *rec);
void hs_mmp_session_message(handlers *h, fips_session_entry *entry, session_ext *ext, uint64_t epoch, uint8_t msg_type, const uint8_t *body, size_t len);
void hs_mmp_session_tick(handlers *h, fips_instant now);
/* path.c */
void hs_path_peer_added(handlers *h, peer_rec *rec);
void hs_path_peer_renew(handlers *, peer_rec *);
void hs_path_peer_removed(handlers *h, peer_rec *rec);
void hs_path_message(handlers *h, peer_rec *rec, fipsd_transport *t, const fips_transport_addr *from, fips_link_message_type type, const uint8_t *body, size_t len);
void hs_path_account(handlers *h, peer_rec *rec, fipsd_transport *t, const fips_transport_addr *from, size_t len, uint8_t msg_type);
fips_instant hs_path_next(handlers *h); /* exact: earliest path Bundle wake */
void hs_path_poll(handlers *h, fips_instant now);
void hs_path_network_event(handlers *h, const fipsd_netmon_event *e);
void hs_path_intake(handlers *h, const fips_node_addr *peer, fipsd_path_feed feed,
                    fips_transport_id transport, const fips_transport_addr *addr);
/* Control connect for a live peer; new_path selects the candidate reply. */
bool hs_path_connect_live(handlers *h, const fips_node_addr *peer, fips_transport_id transport,
                          const fips_transport_addr *addr, bool *new_path);
/* A dial of `origin` to `peer` at (transport, addr) was reaped at its
 * handshake deadline (upstream hold_lost_dial). */
void hs_path_hold_lost_dial(handlers *h, const fips_node_addr *peer, fips_transport_id transport,
                            const fips_transport_addr *addr, fipsd_dial_origin origin);
json_t *hs_path_show(handlers *h, const fips_node_addr *peer, const char *npub);
json_t *hs_path_refuse(handlers *h, const fips_node_addr *peer, const char *npub);
json_t *hs_path_pin(handlers *h, const fips_node_addr *peer, const char *npub, fips_transport_id transport,
    const fips_transport_addr *addr, bool has_addr, bool pin);
/* probe.c */
json_t *hs_probe_start(handlers *h, const fips_peer_identity *target);
json_t *hs_probe_poll(handlers *h, uint64_t id);
json_t *hs_probe_cancel(handlers *h, uint64_t id);
void hs_probe_tick(handlers *h, fips_instant now);
void hs_probe_close_all(handlers *h);
/* timeout.c */
uint64_t hs_wait_ms(handlers *h, fips_instant now);
bool hs_poll(handlers *h, fips_instant now);
void hs_tick(handlers *h, fips_instant now);
/* Deadline cache (hs_timers). Fold after a hot-path mutation of one entry;
 * invalidate after anything structural. Both are O(1). */
static inline fips_instant hs_instant_min(fips_instant a, fips_instant b)
{ return !a.ops ? b : !b.ops ? a : a.ops->compare(a, b) <= 0 ? a : b; }
static inline void hs_timers_fold(handlers *h, hs_timer_kind k, fips_instant at)
{ if (at.ops) h->timers.due[k] = hs_instant_min(h->timers.due[k], at); }
static inline void hs_timers_invalidate(handlers *h) { h->timers.stale = true; }
static inline void hs_timers_touch(handlers *h) { h->timers.touched = true; }
void hs_timers_fold_session(handlers *h, const fips_session_entry *entry);
void hs_timers_fold_path(handlers *h, const peer_rec *rec);
bool hs_timers_due(handlers *h, hs_timer_kind k, fips_instant now); /* may fire: rescans when stale */
/* native.c / netmon.c (Tier B4 seams) */
void hs_native_deliver(handlers *h, const fips_node_addr *src, uint16_t src_port, uint16_t dst_port, const uint8_t *payload, size_t len);
void hs_host_link_mtu_changed(handlers *h, uint16_t mtu);
void hs_netmon_event(handlers *h, const fipsd_netmon_event *e);
/* provider.c */
bool hs_provider_init(handlers *h);
void hs_provider_free(handlers *h);
void hs_provider_cache_reset(handlers *h); /* after the coordinate cache is re-initialized */
void hs_publish(handlers *h, fips_instant now);
json_t *hs_control_command(handlers *h, const char *name, const json_t *params);
/* The control `connect` command (upstream Node::api_connect) for params
 * {npub, transport, addr|address}, shared with libfipsnode's
 * fips_node_peer_connect. *barred is set for FIPSD_PEER_CONNECT_BARRED. */
fipsd_peer_connect_outcome hs_connect(handlers *h, const json_t *params, fips_settle_barring *barred);
#endif
