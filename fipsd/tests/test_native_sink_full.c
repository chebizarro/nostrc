/* A datagram the dispatcher cannot hand to the native API's full sink is
 * native.drop_sink_full, not a flow's drop_flow_queue_full (nostrc-u19cz.23,
 * the wave 30 placement design's B2): the two overflow at different stages,
 * the shared receive fiber versus one slow client. */
#include "handshake_fixture.h"
#include "native/protocol.h"

static uint64_t metric(handlers *h, fipsd_metric m) { return fipsd_metrics_get(&h->metrics, m); }

static void sink_full(handshake_fixture *f, void *arg)
{
    (void)arg;
    handlers *h = f->h;
    GoChannel *previous = atomic_load(&h->native_sink);
    GoChannel *sink = go_channel_create(2);
    assert(sink);
    fipsd_node_handlers_set_native_sink(h, sink);
    const uint64_t queue = metric(h, FIPSD_METRIC_native_drop_flow_queue_full);
    const uint64_t full = metric(h, FIPSD_METRIC_native_drop_sink_full);
    const uint64_t received = metric(h, FIPSD_METRIC_native_received_datagrams);
    const uint16_t port = FIPSD_NATIVE_PORT_STANDARD_MAX + 1;
    for (int i = 0; i < 3; ++i) hs_native_deliver(h, &h->me, port, port, (const uint8_t *)"x", 1);
    assert(go_channel_get_depth(sink) == 2);
    assert(metric(h, FIPSD_METRIC_native_drop_sink_full) == full + 1);
    assert(metric(h, FIPSD_METRIC_native_drop_flow_queue_full) == queue);
    /* The standard-service tier never reaches the sink. */
    hs_native_deliver(h, &h->me, port, FIPSD_NATIVE_PORT_STANDARD_MAX, (const uint8_t *)"x", 1);
    assert(metric(h, FIPSD_METRIC_native_drop_sink_full) == full + 1);
    assert(metric(h, FIPSD_METRIC_native_received_datagrams) == received + 1);
    void *v;
    while (go_channel_try_receive(sink, &v) == 0) fipsd_node_notice_free(v);
    fipsd_node_handlers_set_native_sink(h, previous);
    go_channel_free(sink);
}

int main(void)
{
    handshake_fixture f;
    hf_init(&f);
    hf_call(&f, sink_full, NULL);
    hf_destroy(&f);
    return 0;
}
