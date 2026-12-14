/* nostrc-n8pt0: a farewell goes only on the connection it was sealed for.
 * The node seals Disconnect as a link's removal begins and closes the link's
 * connection in that same dispatcher step, so the sealed farewell reaches the
 * send after the close; upstream sends it before the close. A transport that
 * connects on a miss (BLE, as upstream send_lane) would dial the address the
 * node had just closed, so the dispatcher sends a farewell only while the
 * transport still holds a connection at its address. The fixture's server
 * stands in for a connection-oriented transport: it reports the address
 * connected (while the connection is held, or until the node closes it), and
 * counts the sends that reach it once the node has closed the address. */
#include "handshake_fixture.h"
#include <stdatomic.h>
#include <stdio.h>

static handshake_fixture *fx;
static fipsd_transport_ops loop_ops; /* the fixture's server ops, wrapped below */
static atomic_bool keeps_connection, closed;
static atomic_uint after_close;
static void close_wrapped(fipsd_transport *t, const fips_transport_addr *a)
{ loop_ops.close_connection(t, a); atomic_store(&closed, true); }
static fipsd_transport_connection state_of(fipsd_transport *t, const fips_transport_addr *a)
{
    (void)t; (void)a;
    return atomic_load(&keeps_connection) || !atomic_load(&closed) ? FIPSD_TRANSPORT_CONN_CONNECTED : FIPSD_TRANSPORT_CONN_NONE;
}
static int send_wrapped(fipsd_transport *t, const fips_transport_addr *to, const uint8_t *bytes, size_t n)
{
    if (atomic_load(&closed) && fips_transport_addr_equal(to, fipsd_loopback_transport_address(fx->client)))
        atomic_fetch_add(&after_close, 1);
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
static void farewell(bool held)
{
    handshake_fixture f; hf_init(&f); fx = &f;
    atomic_store(&keeps_connection, held); atomic_store(&closed, false); atomic_store(&after_close, 0);
    loop_ops = f.server_ops;
    f.server_ops.close_connection = close_wrapped; f.server_ops.connection_state = state_of; f.server_ops.send = send_wrapped;
    hf_start(&f, 0x42);
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len);
    hf_finish(&f);
    hf_heartbeat(&f);
    hf_state s; hf_snapshot(&f, &s); assert(s.peers == 1);
    uint64_t failed_before = 0; hf_call(&f, read_send_failed, &failed_before);
    f.sealed = go_channel_create(256); assert(f.sealed);
    hf_call(&f, disconnect, NULL);
    assert(f.closed == 1 && atomic_load(&closed)); /* the close ran in the disconnect's own step */
    if (held) {
        /* The transport still holds the connection: the farewell goes on it. */
        for (;;) {
            fipsd_transport_event *e = hf_wire(&f, FIPS_FMP_PHASE_ESTABLISHED);
            bool found = is_farewell(&f, e); free(e);
            if (found) break;
        }
        assert(atomic_load(&after_close) >= 1);
    } else {
        /* Every seal result after the close is a wake; the farewell's is the
         * one that leaves it unsent. It never reaches the transport. */
        uint64_t failed = failed_before;
        while (failed == failed_before && !atomic_load(&after_close)) {
            hf_wait(f.sealed);
            hf_call(&f, read_send_failed, &failed);
        }
        assert(!atomic_load(&after_close) && failed == failed_before + 1);
        void *v; while (go_channel_try_receive(f.wire, &v) == 0) { assert(!is_farewell(&f, v)); free(v); }
    }
    hf_snapshot(&f, &s); assert(s.peers == 0);
    GoChannel *sealed = f.sealed;
    hf_destroy(&f); fx = NULL;
    go_channel_unref(sealed);
}
int main(void)
{
    farewell(true);
    puts("farewell: sealed after the close, sent on the connection the transport still holds: ok");
    farewell(false);
    puts("farewell: the transport closed the connection, so the farewell is not sent and nothing is dialled for it: ok");
    return 0;
}
