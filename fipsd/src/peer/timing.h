#ifndef FIPSD_PEER_TIMING_H
#define FIPSD_PEER_TIMING_H
#include <stdbool.h>
#include <stdint.h>

/* Host link timing: the handshake window and msg1 resend schedule the
 * settlement core runs (node/settle/table.c), pending legs' connect window,
 * and an established peer's heartbeat interval (peer/active.c). */
typedef struct fipsd_peer_timing {
    uint64_t retransmit_ms, handshake_timeout_ms, heartbeat_ms;
    uint32_t max_resends;
    double resend_backoff;
} fipsd_peer_timing;
fipsd_peer_timing fipsd_peer_timing_default(void);
bool fipsd_peer_timing_valid(fipsd_peer_timing timing);
#endif
