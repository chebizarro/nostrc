#include "node/lifecycle/drain.h"
#include "node/handlers/handlers.h"
#include "log.h"

void fipsd_lifecycle_drain_via_handlers(void *user, const fips_node_addr *peers, size_t count)
{
    size_t sent = 0;
    for (size_t i = 0; i < count; ++i) sent += fipsd_node_handlers_disconnect(user, &peers[i]) == 0;
    FIPSD_INFO("node", "draining: shutdown Disconnect queued for %zu of %zu peer(s)", sent, count);
}
