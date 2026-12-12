#ifndef FIPSD_NODE_PEERING_PEERING_H
#define FIPSD_NODE_PEERING_PEERING_H
#include "node/status.h"
#include <fips/host.h>
#include <fips/identity/mod.h>
#include <fips/transport/types.h>
#include <stddef.h>

/* Peering reconciler, sans-IO core (nostrc-qtpj9.8). Mirrors upstream
 * jmcorgan/fips 6e44e88b7f89cceea36f8c02e9b4d1baa1882801
 * crates/fips/src/node/peering/{reconcile,retry,vet}.rs and the reflex
 * wrappers of driver.rs. It reads no clock and performs no I/O: time, the
 * live maps and the candidate pools enter as inputs, effects leave as actions.
 *
 * reconcile runs four layers in priority order:
 *  1. mandatory floor: the auto-connect peers (only when policy.floor, the
 *     startup peer-connect seam; not budget-gated), then the retry dial:
 *     drop expired entries, refuse to grow without admission, dial at most
 *     retry_per_tick due entries and hold each for the handshake window;
 *  2. overlay pool: Nostr open discovery enqueues due-now entries
 *     (OPEN_ADVERT, expiring) bounded by min(open_max_pending - pending open,
 *     handshake slots, peer slots); it never dials in its own call
 *     (two-phase: a later retry slot dials);
 *  3. opportunistic growth: transport-neighbour claims and held LAN
 *     candidates against the discovery budget, admission, the per-peer cap
 *     and the LAN in-flight cap;
 *  4. ceiling: enforced inline through the budget. Ceiling-only: nothing is
 *     ever shed.
 * The gate from the published node state makes the core inert before the
 * node runs; DRAINING clears the schedule and suppresses every reflex. No
 * layer dials a barred peer; a barred peer's retry entry waits, uncounted.
 *
 * The retry schedule lives here, not on a connection, because every redial
 * is a fresh connection and the backoff count must survive it. Entries keep
 * no addresses: a HELD entry is dialled at its configured addresses, an
 * OPEN_ADVERT entry at its cached advert's, vetted at dial time
 * (fipsd_peering_open_dial_admits). */

#define FIPSD_PEERING_RETRY_PER_TICK 16u      /* MAX_RETRY_CONNECTIONS_PER_TICK */
#define FIPSD_PEERING_DISCOVERY_PER_TICK 16u  /* MAX_DISCOVERY_CONNECTS_PER_TICK */
#define FIPSD_PEERING_PATHS_PER_PEER 4u       /* MAX_PARALLEL_PATH_CANDIDATES_PER_PEER */
#define FIPSD_PEERING_LAN_IN_FLIGHT 8u        /* MAX_LAN_DIALS_IN_FLIGHT */
#define FIPSD_PEERING_OPEN_LIFETIME_MULTIPLIER 2u /* × advert TTL: open entry expiry */

typedef enum fipsd_peering_gate {
    FIPSD_PEERING_NOT_RUNNING, FIPSD_PEERING_RECONCILING, FIPSD_PEERING_SUSPENDED
} fipsd_peering_gate;
/* READY/DEGRADED reconcile, DRAINING suspends, anything else is inert. */
fipsd_peering_gate fipsd_peering_gate_from_state(fipsd_node_state);

/* Where a dial's addresses came from (upstream vet::Provenance). */
typedef enum fipsd_peering_provenance { FIPSD_PEERING_HELD, FIPSD_PEERING_OPEN_ADVERT } fipsd_peering_provenance;
typedef struct fipsd_peering_retry {
    bool used, configured, reconnect, has_after, has_expires;
    fips_node_addr peer;
    uint32_t count;           /* failed dial rounds counted */
    fips_instant after;       /* !has_after: due now */
    fips_instant expires;
    fipsd_peering_provenance source;
} fipsd_peering_retry;

typedef struct fipsd_peering_peer { /* a configured auto-connect peer */
    fips_node_addr addr;
    bool auto_reconnect;
} fipsd_peering_peer;
typedef struct fipsd_peering_policy {
    const fipsd_peering_peer *peers; size_t peer_count;
    bool floor; /* run the config floor: the startup peer-connect seam only */
    uint64_t retry_base_ms, retry_cap_ms, handshake_timeout_ms;
    uint32_t max_retries;
    bool open_discovery;      /* nostr enabled && policy == open */
    size_t open_max_pending;
    uint64_t open_expires_ms; /* advert TTL × FIPSD_PEERING_OPEN_LIFETIME_MULTIPLIER */
} fipsd_peering_policy;
typedef struct fipsd_peering_budget {
    size_t handshake_slots, link_slots, peer_slots;
    bool admission_ok;
    size_t discovery_per_tick, retry_per_tick, per_peer_cap;
} fipsd_peering_budget;
/* max == 0 is unlimited, as node.limits. */
fipsd_peering_budget fipsd_peering_budget_from(size_t max_peers, size_t peers, size_t max_links, size_t links,
    size_t max_connections, size_t connections, size_t pending_connects);

typedef struct fipsd_peering_count { fips_node_addr peer; size_t count; } fipsd_peering_count;
typedef struct fipsd_peering_observed {
    const fips_node_addr *connected; size_t connected_count;
    const fips_node_addr *connecting; size_t connecting_count; /* outbound legs, claim dials left out */
    const fips_node_addr *barred; size_t barred_count;
    const fipsd_peering_count *in_flight; size_t in_flight_count;     /* LAN per-peer cap */
    const fipsd_peering_count *claims_in_flight; size_t claims_count; /* neighbour claims */
    size_t lan_in_flight; /* unconfigured LAN dials still connecting */
} fipsd_peering_observed;

typedef struct fipsd_peering_candidate {
    fips_transport_id transport;
    fips_transport_addr addr;
    bool has_identity; /* false: anonymous first contact, never dialled from here */
    fips_node_addr peer;
    bool active_refresh;
} fipsd_peering_candidate;
typedef struct fipsd_peering_overlay_row { /* one cached advert */
    fips_node_addr peer;
    bool valid;        /* the author key parsed */
    bool configured;   /* the author is a configured peer */
    bool cooldown;     /* the author is in overlay cooldown */
    size_t addresses;  /* usable endpoints the advert gave */
    uint64_t created_at_secs;
} fipsd_peering_overlay_row;
typedef struct fipsd_peering_pools {
    const fipsd_peering_overlay_row *overlay; size_t overlay_count;
    const fipsd_peering_candidate *neighbors; size_t neighbor_count;
    const fipsd_peering_candidate *lan; size_t lan_count;
    const fips_node_addr *lan_configured; size_t lan_configured_count;
    bool startup_sweep; uint64_t startup_max_age_secs;
} fipsd_peering_pools;
typedef struct fipsd_peering_tally { /* overlay sweep observability */
    bool budget_zero;
    size_t enqueued, skipped_age, skipped_configured, skipped_connected, skipped_retry_pending,
        skipped_connecting, skipped_no_endpoints, skipped_invalid, skipped_cooldown, skipped_barred,
        refused_full;
} fipsd_peering_tally;

typedef enum fipsd_peering_action_kind { FIPSD_PEERING_CONNECT, FIPSD_PEERING_SCHEDULE_RETRY } fipsd_peering_action_kind;
typedef struct fipsd_peering_action {
    fipsd_peering_action_kind kind;
    fipsd_peering_candidate candidate; /* CONNECT; a peer-level dial has only the identity */
    fipsd_peering_provenance source;   /* CONNECT from the retry dial */
    fips_node_addr peer;               /* SCHEDULE_RETRY */
    uint64_t backoff_ms;
} fipsd_peering_action;
/* Caller storage. A full list drops further actions and counts them. */
typedef struct fipsd_peering_actions {
    fipsd_peering_action *items;
    size_t count, capacity, dropped;
} fipsd_peering_actions;

/* The reconciler; entries is caller storage of capacity slots. A schedule
 * that is full refuses a new entry (an existing one is always updated). */
typedef struct fipsd_peering {
    fipsd_peering_retry *entries;
    size_t capacity;
} fipsd_peering;
void fipsd_peering_init(fipsd_peering *, fipsd_peering_retry *entries, size_t capacity);
void fipsd_peering_clear(fipsd_peering *); /* the drain gate's EMPTY_PEERING */
size_t fipsd_peering_pending(const fipsd_peering *);
const fipsd_peering_retry *fipsd_peering_find(const fipsd_peering *, const fips_node_addr *);
/* retry_pending.remove: a promotion (either direction) or an admin removal
 * drops the peer's entry, and its backoff with it. Returns whether one was held. */
bool fipsd_peering_forget(fipsd_peering *, const fips_node_addr *);

/* The four layers (the retry slot). */
void fipsd_peering_reconcile(fipsd_peering *, const fipsd_peering_policy *, const fipsd_peering_observed *,
    const fipsd_peering_budget *, const fipsd_peering_pools *, fips_instant now, uint64_t wall_ms,
    fipsd_peering_gate, fipsd_peering_actions *);
/* Only the overlay enqueue (the Nostr slot), or only opportunistic growth
 * (the transport and LAN discovery slots): neither re-fires the retry dial,
 * and neither clears the schedule when suspended. */
void fipsd_peering_reconcile_overlay(fipsd_peering *, const fipsd_peering_policy *, const fipsd_peering_observed *,
    const fipsd_peering_budget *, const fipsd_peering_pools *, fips_instant now, uint64_t wall_ms,
    fipsd_peering_gate, fipsd_peering_actions *, fipsd_peering_tally *);
void fipsd_peering_reconcile_opportunistic(const fipsd_peering *, const fipsd_peering_observed *,
    const fipsd_peering_budget *, const fipsd_peering_pools *, fipsd_peering_gate, fipsd_peering_actions *);

/* Reflexes (on_handshake_timeout, on_link_dead, on_barred). Each returns
 * whether it scheduled; SUSPENDED is a no-op. A handshake timeout counts one
 * failed dial round: an entry's count rises and its backoff with it; a
 * non-reconnect entry past max_retries is dropped; the first failure of an
 * auto-connect peer starts at 1 (reconnecting iff auto_reconnect). A link
 * death keeps the backoff an entry already accumulated; a fresh one starts at
 * 0. A bar keeps a configured auto-reconnect peer's entry, due the moment the
 * bar ends. */
bool fipsd_peering_on_handshake_timeout(fipsd_peering *, const fips_node_addr *, fips_instant now,
    const fipsd_peering_policy *, fipsd_peering_gate);
bool fipsd_peering_on_link_dead(fipsd_peering *, const fips_node_addr *, fips_instant now,
    const fipsd_peering_policy *, fipsd_peering_gate);
bool fipsd_peering_on_barred(fipsd_peering *, const fips_node_addr *, fips_instant now,
    const fipsd_peering_policy *, fipsd_peering_gate);

/* Once-per-round loss (driver.rs note_dial_failure): a dial round dials up to
 * FIPSD_PEERING_PATHS_PER_PEER addresses together, so a failed leg counts only
 * when it ends the round, i.e. no other outbound leg or pending connect toward
 * the peer remains. ending is the failed leg's own link while it is still
 * registered (NULL once removed). A connected peer's failure is not counted. */
typedef struct fipsd_peering_leg {
    fips_link_id link;
    fips_node_addr peer; /* the expected identity */
    bool outbound, pending_connect;
} fipsd_peering_leg;
bool fipsd_peering_round_open(const fipsd_peering_leg *legs, size_t count, const fips_node_addr *peer,
    const fips_link_id *ending);
bool fipsd_peering_note_dial_failure(fipsd_peering *, const fips_node_addr *peer, const fips_link_id *ending,
    const fipsd_peering_leg *legs, size_t leg_count, bool connected, fips_instant now,
    const fipsd_peering_policy *, fipsd_peering_gate);

/* Endpoint vetting (vet.rs admits / nostr adverts is_unroutable_direct_advert_ip):
 * whether an open-discovery candidate may be dialled at this numeric address.
 * family is AF_INET (4 bytes used) or AF_INET6. IPv4-mapped, -compatible,
 * -translated and NAT64 forms are judged by the IPv4 address they carry. */
bool fipsd_peering_unroutable_ip(int family, const uint8_t ip[16]);
/* An OPEN_ADVERT endpoint text "ip:port" / "[ip6]:port": admitted only as an
 * IP literal the rule accepts (C resolves no host name on the rendezvous
 * thread; upstream resolves for at most 250 ms and dials the numeric result). */
bool fipsd_peering_open_dial_admits(const char *endpoint);
struct addrinfo;
/* Copy the first admitted answer into a numeric transport address. */
bool fipsd_peering_open_dial_select(const struct addrinfo *, int family, uint16_t port, fips_transport_addr *);
#endif
