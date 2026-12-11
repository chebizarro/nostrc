#include "peer/timing.h"
#include <math.h>

fipsd_peer_timing fipsd_peer_timing_default(void)
{ return (fipsd_peer_timing){1000, 30000, 10000, 5, 2.0}; }
bool fipsd_peer_timing_valid(fipsd_peer_timing p)
{
    return p.retransmit_ms && p.handshake_timeout_ms && p.heartbeat_ms &&
        isfinite(p.resend_backoff) && p.resend_backoff >= 1.0;
}
