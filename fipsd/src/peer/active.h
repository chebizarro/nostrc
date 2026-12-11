#ifndef FIPSD_ACTIVE_PEER_H
#define FIPSD_ACTIVE_PEER_H
#include "peer/data.h"
#include "peer/timing.h"
#include "refptr.h"
#include <fips/identity/peer.h>
#include <fips/proto/mmp/state.h>
#include <stddef.h>

typedef struct fipsd_active_peer fipsd_active_peer;
/* What a due established peer asks of its host: a heartbeat when it has
 * been silent for the heartbeat interval, and its link machine's poll. Every
 * handshake and removal decision is the settlement core's (node/settle). */
typedef enum fipsd_peer_action_kind { FIPSD_PEER_SEND_HEARTBEAT, FIPSD_PEER_POLL_LINK } fipsd_peer_action_kind;
typedef struct fipsd_peer_action { fipsd_peer_action_kind kind; } fipsd_peer_action;
#define FIPSD_PEER_ACTIONS_MAX 2u
typedef struct fipsd_peer_actions {
    fipsd_peer_action items[FIPSD_PEER_ACTIONS_MAX];
    size_t count;
} fipsd_peer_actions;
typedef struct fipsd_peer_info {
    fips_peer_identity identity;
    fips_transport_id transport;
    fips_transport_addr addr;
    fips_link_id link;
    fips_link_direction direction;
    fipsd_peer_data data;
    bool has_mmp;
    fips_mmp_metrics metrics;
} fipsd_peer_info;
/* Opaque, immovable owner. Dispatcher only, except snapshot_load which is
 * thread-safe. A snapshot contains public metadata, never keys or slots. */
fipsd_active_peer *fipsd_active_peer_create(const fips_peer_identity *identity,
    fips_transport_id transport, const fips_transport_addr *addr, fips_link_id link,
    fips_link_direction direction, uint64_t wall_ms, fips_instant now,
    fipsd_peer_timing timing);
/* Refuses live rekey state: close it and execute its outputs before destroy. */
bool fipsd_active_peer_destroy(fipsd_active_peer *peer);
const fipsd_peer_info *fipsd_active_peer_info(const fipsd_active_peer *peer);
fipsd_peer_data *fipsd_active_peer_data(fipsd_active_peer *peer);
/* An authenticated frame from the peer (authenticated_bytes is the trusted
 * receive size, not raw ingress): its data marks it heard, and its next
 * heartbeat is one interval from now. */
void fipsd_active_peer_heard(fipsd_active_peer *peer, fips_instant now,
    size_t authenticated_bytes, uint64_t wall_ms);
/* The heartbeat deadline. heartbeat_due reports a due one and moves it one
 * interval on. */
fips_instant fipsd_active_peer_next_wake(const fipsd_active_peer *peer);
bool fipsd_active_peer_heartbeat_due(fipsd_active_peer *peer, fips_instant now);
/* MMP mutable access is dispatcher-only; snapshots copy only pointer-free metrics. */
bool fipsd_active_peer_mmp_init(fipsd_active_peer *peer, fips_mmp_mode mode);
fips_mmp_peer_state *fipsd_active_peer_mmp(fipsd_active_peer *peer);
bool fipsd_active_peer_publish(fipsd_active_peer *peer);
GoRefPtr fipsd_active_peer_snapshot_load(fipsd_active_peer *peer);
/* Rebinding a table member MUST go through table_rebind (both index and cap).
 * The table uses this setter only after its transactional preflight. */
void fipsd_active_peer_set_endpoint(fipsd_active_peer *peer, fips_transport_id transport,
    const fips_transport_addr *addr);
#endif
