/* nostrc-zx71h (was nostrc-n8pt0): a link's Disconnect farewell reaches the
 * transport before the node closes the link's connection, as upstream
 * 6e44e88b sends it before admin_removal closes the pair. The node seals it
 * inline as the removal begins; the close that follows in the same dispatcher
 * step drains it (TCP, BLE). It goes only on a connection the transport still
 * holds: a transport that connects on a miss (BLE send_lane) must not dial
 * the address the node is closing for a farewell nobody can hear. The
 * fixture's server stands in for a connection-oriented transport: it reports
 * the address connected (until the node closes it, or never when the
 * connection was already lost), and counts the sends that reach it once the
 * node has closed the address. */
#include "handshake_fixture.h"
#include <stdatomic.h>
#include <stdio.h>

static handshake_fixture *fx;
static fipsd_transport_ops loop_ops; /* the fixture's server ops, wrapped below */
static atomic_bool lost, closed;
static atomic_uint after_close, to_client;
static void close_wrapped(fipsd_transport *t, const fips_transport_addr *a)
{ loop_ops.close_connection(t, a); atomic_store(&closed, true); }
static fipsd_transport_connection state_of(fipsd_transport *t, const fips_transport_addr *a)
{
    (void)t; (void)a;
    return !atomic_load(&lost) && !atomic_load(&closed) ? FIPSD_TRANSPORT_CONN_CONNECTED : FIPSD_TRANSPORT_CONN_NONE;
}
static int send_wrapped(fipsd_transport *t, const fips_transport_addr *to, const uint8_t *bytes, size_t n)
{
    if (fips_transport_addr_equal(to, fipsd_loopback_transport_address(fx->client))) {
        atomic_fetch_add(&to_client, 1);
        if (atomic_load(&closed)) atomic_fetch_add(&after_close, 1);
    }
    return loop_ops.send(t, to, bytes, n);
}
static void read_send_failed(handshake_fixture *f, void *arg) { *(uint64_t *)arg = f->h->counters.send_failed; }
static void disconnect(handshake_fixture *f, void *arg)
{ (void)arg; assert(hs_disconnect(f->h, &f->remote.node_addr, FIPS_FMP_Shutdown, true)); }
/* An established frame on the wire that opens under the live session as Disconnect(Shutdown). */
static bool is_farewell(handshake_fixture *f, const fipsd_transport_event *e)
{
    fips_fmp_encrypted_header hdr;
    if (!fips_fmp_encrypted_header_parse(e->bytes, e->size, &hdr)) return false;
    size_t aad = FIPS_FRAMING_FMP_ESTABLISHED_HEADER_SIZE, n = 0;
    uint8_t plain[64];
    if (fips_noise_session_open(&f->live.session, hdr.counter, e->bytes, aad, e->bytes + aad, e->size - aad,
            plain, sizeof plain, &n) != FIPS_NOISE_OK) return false;
    uint32_t ts; const uint8_t *m; size_t mlen;
    if (!fips_fmp_strip_inner_header(plain, n, &ts, &m, &mlen) || mlen < 2 || m[0] != FIPS_LINK_Disconnect) return false;
    fips_reader r; fips_reader_init(&r, m + 1, mlen - 1);
    fips_fmp_disconnect d;
    return fips_fmp_disconnect_decode(&r, &d, NULL) == FIPS_OK && d.reason == FIPS_FMP_Shutdown;
}
static void farewell(bool connection_lost)
{
    handshake_fixture f; hf_init(&f); fx = &f;
    atomic_store(&lost, false); atomic_store(&closed, false);
    atomic_store(&after_close, 0); atomic_store(&to_client, 0);
    loop_ops = f.server_ops;
    f.server_ops.close_connection = close_wrapped; f.server_ops.connection_state = state_of; f.server_ops.send = send_wrapped;
    hf_start(&f, 0x42);
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len);
    hf_finish(&f);
    hf_heartbeat(&f);
    hf_state s; hf_snapshot(&f, &s); assert(s.peers == 1);
    uint64_t failed_before = 0; hf_call(&f, read_send_failed, &failed_before);
    atomic_store(&lost, connection_lost);
    unsigned sends_before = atomic_load(&to_client);
    hf_call(&f, disconnect, NULL);
    /* The close ran in the disconnect's own step, and the farewell's send
     * (or its refusal) before it: nothing reached the address afterwards. */
    assert(f.closed == 1 && atomic_load(&closed) && !atomic_load(&after_close));
    uint64_t failed = 0; hf_call(&f, read_send_failed, &failed);
    if (!connection_lost) {
        assert(atomic_load(&to_client) == sends_before + 1 && failed == failed_before);
        for (;;) {
            fipsd_transport_event *e = hf_wire(&f, FIPS_FMP_PHASE_ESTABLISHED);
            bool found = is_farewell(&f, e); free(e);
            if (found) break;
        }
    } else {
        /* Unsent and accounted so; the transport never saw it. */
        assert(atomic_load(&to_client) == sends_before && failed == failed_before + 1);
        void *v; while (go_channel_try_receive(f.wire, &v) == 0) { assert(!is_farewell(&f, v)); free(v); }
    }
    hf_snapshot(&f, &s); assert(s.peers == 0);
    hf_destroy(&f); fx = NULL;
}
int main(void)
{
    farewell(false);
    puts("farewell: sealed and sent on the held connection before the node closed it: ok");
    farewell(true);
    puts("farewell: the connection was already lost, so it is not sent and nothing is dialled for it: ok");
    return 0;
}
