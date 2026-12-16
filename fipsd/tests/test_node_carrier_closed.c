/* nostrc-2fbim, nostrc-qi3vl: a transport's DISCONNECTED for the endpoint a
 * peer sends on. A peer sends its Disconnect and then closes (nostrc-zx71h),
 * so the frame is read before the end of the connection, but it is opened
 * off the dispatcher and the end can reach the dispatcher first. The seam
 * delivers the DISCONNECTED on the dispatcher between a frame's open and its
 * result, the narrow window the race needs:
 *  - the frame is a Disconnect: the peer is removed as the Disconnect says
 *    (close Disconnect, the sender's reason), as upstream 6e44e88b, whose
 *    connection end removes nothing; not as a lost carrier;
 *  - the frame is a heartbeat: the carrier loss takes effect once it opened;
 *  - the transport already holds a newer connection at the address: the event
 *    is stale and the peer carries on (an event names an endpoint, not a
 *    connection); a dial in progress does not replace the old carrier;
 *  - no open in flight: the loss takes effect at once, as before. */
#include "handshake_fixture.h"
#include <stdatomic.h>
#include <stdio.h>

static fipsd_transport_connection state;
static fipsd_transport_connection state_of(fipsd_transport *t, const fips_transport_addr *a)
{ (void)t; (void)a; return state; }
static bool armed;

/* The server's DISCONNECTED for the client's address, on the dispatcher. */
static void end_of_connection(handshake_fixture *f, void *user)
{
    fipsd_transport_event *e = calloc(1, sizeof *e); assert(e);
    e->kind = FIPSD_TRANSPORT_DISCONNECTED; e->id = f->server->id;
    e->address = *fipsd_loopback_transport_address(f->client);
    (void)f->on_event(user, e);
    free(e);
}
static void before_open(handshake_fixture *f, void *user, const fipsd_crypto_job *j)
{
    (void)j;
    if (!armed) return;
    armed = false;
    end_of_connection(f, user);
}
static void deliver_end(handshake_fixture *f, void *arg) { (void)arg; end_of_connection(f, f->h); }

/* A link message sealed under the client's live session. */
static size_t seal(handshake_fixture *f, const uint8_t *message, size_t n, uint8_t *wire, size_t capacity)
{
    uint8_t plain[64];
    fips_writer w; fips_writer_init(&w, plain, sizeof plain);
    assert(fips_fmp_prepend_inner_header(0, message, n, &w, NULL) == FIPS_OK);
    size_t plen = fips_writer_len(&w), len = 0, aad = FIPS_FRAMING_FMP_ESTABLISHED_HEADER_SIZE;
    uint64_t counter = fips_noise_session_current_send_counter(&f->live.session);
    fips_fmp_build_established_header((fips_session_index){f->live.theirs.value}, counter, 0, (uint16_t)plen, wire);
    assert(fips_noise_session_seal(&f->live.session, wire, aad, plain, plen, wire + aad, capacity - aad, &len) == FIPS_NOISE_OK);
    return aad + len;
}
static void establish(handshake_fixture *f)
{
    hf_init(f);
    f->server_ops.connection_state = state_of;
    state = FIPSD_TRANSPORT_CONN_CONNECTED;
    hf_start(f, 0x42);
    hf_send(f, f->client, f->msg1.bytes, f->msg1.len);
    hf_finish(f);
    hf_heartbeat(f);
    hf_state s; hf_snapshot(f, &s); assert(s.peers == 1);
}
/* The client's LINK_DOWN notice, if any is queued (every one the steps above
 * caused is queued before their barriers return). */
static fipsd_node_notice *link_down(handshake_fixture *f)
{
    void *value = NULL;
    while (go_channel_try_receive(fipsd_node_handlers_notices(f->h), &value) == 0) {
        fipsd_node_notice *e = value;
        if (e->kind == FIPSD_NOTICE_LINK_DOWN && !memcmp(e->peer.bytes, f->remote.node_addr.bytes, 16)) return e;
        free(e);
    }
    return NULL;
}
static void expect_removed(handshake_fixture *f, fips_rekey_close close, fips_fmp_disconnect_reason reason, const char *how)
{
    hf_state s; hf_snapshot(f, &s);
    fipsd_node_notice *e = link_down(f); assert(e);
    printf("%s: LINK_DOWN close %s, reason %s\n", how,
        e->depth == FIPS_REKEY_CLOSE_Disconnect ? "Disconnect" : e->depth == FIPS_REKEY_CLOSE_LinkDead ? "LinkDead" : "other",
        fips_fmp_disconnect_reason_name((fips_fmp_disconnect_reason)e->value));
    fflush(stdout);
    assert(s.peers == 0 && e->depth == (uint32_t)close && e->value == (uint64_t)reason);
    free(e);
}
/* One frame from the client; the connection's end lands while it opens. */
static void frame_then_end(handshake_fixture *f, const uint8_t *message, size_t n, fipsd_transport_connection now)
{
    uint8_t wire[128];
    size_t len = seal(f, message, n, wire, sizeof wire);
    state = now; armed = true; f->before_open = before_open;
    hf_open(f, f->client, wire, len);
    assert(!armed);
    f->before_open = NULL;
}

int main(void)
{
    handshake_fixture f;
    uint8_t heartbeat = FIPS_LINK_Heartbeat, bye[2];
    fips_writer w; fips_writer_init(&w, bye, sizeof bye);
    assert(fips_fmp_disconnect_encode(&(fips_fmp_disconnect){FIPS_FMP_ConfigurationChange}, &w, NULL) == FIPS_OK);

    establish(&f);
    frame_then_end(&f, bye, sizeof bye, FIPSD_TRANSPORT_CONN_NONE);
    expect_removed(&f, FIPS_REKEY_CLOSE_Disconnect, FIPS_FMP_ConfigurationChange, "Disconnect, then the end, opened after it");
    hf_destroy(&f);

    establish(&f);
    frame_then_end(&f, &heartbeat, 1, FIPSD_TRANSPORT_CONN_NONE);
    expect_removed(&f, FIPS_REKEY_CLOSE_LinkDead, FIPS_FMP_TransportFailure, "heartbeat, then the end");
    hf_destroy(&f);

    establish(&f);
    frame_then_end(&f, &heartbeat, 1, FIPSD_TRANSPORT_CONN_CONNECTED);
    hf_state s; hf_snapshot(&f, &s); assert(s.peers == 1 && !link_down(&f));
    puts("an end of a connection the transport has replaced is stale: the peer stays");
    state = FIPSD_TRANSPORT_CONN_NONE;
    hf_call(&f, deliver_end, NULL);
    expect_removed(&f, FIPS_REKEY_CLOSE_LinkDead, FIPS_FMP_TransportFailure, "the end with no open in flight");
    hf_destroy(&f);

    establish(&f);
    frame_then_end(&f, &heartbeat, 1, FIPSD_TRANSPORT_CONN_CONNECTING);
    expect_removed(&f, FIPS_REKEY_CLOSE_LinkDead, FIPS_FMP_TransportFailure,
        "the established carrier ended while its replacement was still dialing");
    hf_destroy(&f);

    puts("carrier closed: a Disconnect read before the end takes effect; the end waits for opens and ignores a replaced connection: ok");
    return 0;
}
