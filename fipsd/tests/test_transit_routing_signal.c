#include "handshake_fixture.h"

static void check_drop(handshake_fixture *f, void *arg)
{
    const bool mtu = *(const bool *)arg;
    handlers *h = f->h;
    const fips_node_addr from = f->remote.node_addr;
    const fips_node_addr dest = {{0, 7}};
    assert(!hs_rec_find(h, &dest));
    assert(hs_rec_find(h, &from));
    const fips_node_addr src = {{0, 8}};
    peer_rec *next = NULL;
    peer_rec saved;
    if (mtu) {
        /* A fixture next hop on the same test carrier. Only the return
         * link sends; the next hop must fail its MTU check before sealing. */
        for (size_t i = 0; i < h->cfg.peer_capacity; ++i)
            if (!h->recs[i].used) { next = &h->recs[i]; break; }
        assert(next);
        saved = *next;
        *next = *hs_rec_find(h, &from);
        next->addr = dest;
        h->dataplane->needs_publish = true;
        fipsd_dp_mtu_set(h->dataplane, &dest, 64);
    }
    uint8_t payload[64] = {0};
    fips_writer w;
    fips_writer_init(&w, payload, sizeof payload);
    fips_coords_required signal = fips_coords_required_new(src, from);
    assert(fips_coords_required_encode(&signal, &w, NULL) == FIPS_OK);
    fips_session_datagram dg;
    fips_session_datagram_init(&dg, src, dest, payload, fips_writer_len(&w));
    assert(dg.ttl > 1);
    fipsd_dp_reject why = mtu ? FIPSD_DP_MTU : FIPSD_DP_NO_ROUTE;
    uint64_t drops = h->dataplane->stats.rejects[why], sent = h->dataplane->stats.errors_sent;
    uint64_t signals = fipsd_metrics_get(&h->metrics, FIPSD_METRIC_errors_signal_undeliverable);
    assert(!fipsd_dp_route(h, &dg, &from, false, NULL));
    assert(h->dataplane->stats.rejects[why] == drops + 1);
    assert(h->dataplane->stats.errors_sent == sent);
    assert(fipsd_metrics_get(&h->metrics, FIPSD_METRIC_errors_signal_undeliverable) == signals + 1);
    /* Same destination and clock: the signal must not spend the limiter. */
    fips_fsp_build_header(0, 0, (uint16_t)(sizeof payload - FIPS_FRAMING_FSP_HEADER_SIZE), payload);
    dg.payload_len = sizeof payload;
    assert(!fipsd_dp_route(h, &dg, &from, false, NULL));
    assert(h->dataplane->stats.rejects[why] == drops + 2);
    assert(h->dataplane->stats.errors_sent == sent + 1);
    assert(fipsd_metrics_get(&h->metrics, FIPSD_METRIC_errors_signal_undeliverable) == signals + 1);
    if (next) {
        *next = saved;
        h->dataplane->needs_publish = true;
        fipsd_dp_mtu_release(h->dataplane, &dest);
    }
}

int main(void)
{
    handshake_fixture f;
    hf_init(&f);
    hf_start(&f, 0x53);
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len);
    hf_finish(&f);
    hf_heartbeat(&f);
    bool mtu = false;
    hf_call(&f, check_drop, &mtu);
    hf_advance(&f, 1000);
    mtu = true;
    hf_call(&f, check_drop, &mtu);
    hf_destroy(&f);
    return 0;
}
