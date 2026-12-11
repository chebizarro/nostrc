#include "peer_test.h"

/* An established peer's liveness: the heartbeat is due one interval after
 * creation or the last authenticated frame, and a due one moves on. */
static bool same(fips_instant a, fips_instant b) { return a.ops && a.ops->compare(a, b) == 0; }
int peer_active_tests(void)
{
    fipsd_peer_timing t = fipsd_peer_timing_default();
    CHECK(fipsd_peer_timing_valid(t) && t.heartbeat_ms == 10000);
    t.resend_backoff = 0.5; CHECK(!fipsd_peer_timing_valid(t));
    t = fipsd_peer_timing_default(); t.heartbeat_ms = 0; CHECK(!fipsd_peer_timing_valid(t));

    fipsd_active_peer *p = new_peer(1, 1, 1); CHECK(p);
    const fipsd_peer_info *info = fipsd_active_peer_info(p);
    CHECK(info->data.heard && !info->data.frame_heard); /* outbound: heard, no frame yet */
    CHECK(same(fipsd_active_peer_next_wake(p), fips_test_instant(10000)));
    CHECK(!fipsd_active_peer_heartbeat_due(p, fips_test_instant(9999)));
    CHECK(fipsd_active_peer_heartbeat_due(p, fips_test_instant(10000)));
    CHECK(same(fipsd_active_peer_next_wake(p), fips_test_instant(20000)));
    CHECK(!fipsd_active_peer_heartbeat_due(p, fips_test_instant(10000)));

    fipsd_active_peer_heard(p, fips_test_instant(15000), 120, 5678);
    CHECK(info->data.heard && info->data.frame_heard && info->data.last_seen == 5678);
    CHECK(info->data.link_stats.packets_recv == 1 && info->data.link_stats.bytes_recv == 120);
    CHECK(same(fipsd_active_peer_next_wake(p), fips_test_instant(25000)));
    CHECK(!fipsd_active_peer_heartbeat_due(p, fips_test_instant(20000)));
    CHECK(fipsd_active_peer_heartbeat_due(p, fips_test_instant(25000)));
    CHECK(fipsd_active_peer_destroy(p));
    return 0;
}
