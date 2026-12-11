#ifndef FIPSD_NODE_LIFECYCLE_DRAIN_H
#define FIPSD_NODE_LIFECYCLE_DRAIN_H
#include "node/context.h"

/* fipsd_node_options.drain over the protocol handlers (upstream
 * send_disconnect_to_all_peers at drain entry): each peer gets the handlers'
 * own disconnect command, which sends the shutdown Disconnect, removes the peer
 * and drops a configured peer's retry, so the table empties and the drain
 * window closes early. A full command queue leaves that peer to the detach at
 * teardown. user is the fipsd_node_handlers the options were installed from;
 * runs on the dispatcher fiber. */
void fipsd_lifecycle_drain_via_handlers(void *user, const fips_node_addr *peers, size_t count);
#endif
