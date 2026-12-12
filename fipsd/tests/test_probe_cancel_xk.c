#include "handshake_fixture.h"

typedef struct probe_case { uint64_t id, originated; bool crossing; } probe_case;

static void start_probe(handshake_fixture *f, void *arg)
{
    probe_case *p = arg;
    handlers *h = f->h;
    fips_node_addr remote = f->remote.node_addr;
    fips_tree_coordinate *c = calloc(1, sizeof *c); assert(c);
    c->len = 2; c->entries[0].node_addr = remote; c->entries[1].node_addr = h->me;
    fips_parent_declaration d = fips_parent_declaration_new(remote, h->me, 1, 1);
    bool updated = false;
    assert(fips_tree_state_update_peer(h->tree, &d, c, &updated) == FIPS_OK && updated);
    free(c);
    json_t *r = hs_probe_start(h, &f->remote);
    p->id = (uint64_t)json_integer_value(json_object_get(json_object_get(r, "data"), "probe_id"));
    assert(p->id); json_decref(r);
    fips_session_entry *e = fips_session_table_by_peer(&h->sessions, remote);
    assert(e && fips_rekey_get_view(&e->machine).cycle == FIPS_REKEY_Init);
    fipsd_dp_mtu_set(h->dataplane, &remote, 950);
}

/* Receive a real FSP frame from the daemon, through the live encrypted FMP
 * link. The scripted peer stops at msg2, holding its authenticated XK msg3. */
static void wait_phase(handshake_fixture *f, uint8_t phase, fips_rekey_hs *hs, fips_rekey_read *reply)
{
    for (size_t count = 0; count < 64; ++count) {
        void *p = NULL;
        GoSelectCase which[] = {{GO_SELECT_RECEIVE, f->wire, NULL, &p}};
        GoSelectResult got = go_select_timeout(which, 1, 5000);
        assert(got.selected_case == 0 && p);
        fipsd_transport_event *e = p;
        fips_fmp_encrypted_header hdr;
        uint8_t plain[1536]; size_t n = 0;
        const size_t aad = FIPS_FRAMING_FMP_ESTABLISHED_HEADER_SIZE;
        bool open = fips_fmp_encrypted_header_parse(e->bytes, e->size, &hdr) &&
            hdr.receiver_idx.value == f->index &&
            fips_noise_session_open(&f->live.session, hdr.counter, e->bytes, aad,
                e->bytes + aad, e->size - aad, plain, sizeof plain, &n) == FIPS_NOISE_OK;
        free(e);
        if (!open) continue;
        const uint8_t *body; size_t len; uint32_t ts;
        assert(fips_fmp_strip_inner_header(plain, n, &ts, &body, &len));
        if (!len || body[0] != FIPS_LINK_SessionDatagram) continue;
        fips_reader r; fips_reader_init(&r, body + 1, len - 1);
        fips_session_datagram dg;
        assert(fips_session_datagram_decode(&r, &dg, NULL) == FIPS_OK);
        fips_fsp_common_prefix prefix;
        if (!fips_fsp_common_prefix_parse(dg.payload, dg.payload_len, &prefix) || prefix.phase != phase) continue;
        if (reply) {
            fips_reader_init(&r, dg.payload + FIPS_FRAMING_FSP_COMMON_PREFIX_SIZE,
                dg.payload_len - FIPS_FRAMING_FSP_COMMON_PREFIX_SIZE);
            fips_fsp_session_ack ack;
            assert(fips_fsp_session_ack_decode(&r, &ack, NULL) == FIPS_OK);
            assert(fips_fsp_rekey_profile.reply(hs, &f->local, ack.handshake_payload.data, ack.handshake_payload.len, reply));
            assert(reply->has_fin);
        }
        return;
    }
    assert(!"FSP phase did not arrive on the wire");
}

static void send_fsp(handshake_fixture *f, const uint8_t *frame, size_t len)
{
    uint8_t dg_bytes[768], plain[800], wire[832];
    fips_session_datagram dg;
    fips_session_datagram_init(&dg, f->remote.node_addr, f->server_identity.node_addr, frame, len);
    fips_writer w; fips_writer_init(&w, dg_bytes, sizeof dg_bytes);
    assert(fips_session_datagram_encode(&dg, &w, NULL) == FIPS_OK);
    size_t dg_len = fips_writer_len(&w);
    fips_writer_init(&w, plain, sizeof plain);
    assert(fips_fmp_prepend_inner_header(0, dg_bytes, dg_len, &w, NULL) == FIPS_OK);
    size_t plen = fips_writer_len(&w), sealed = 0;
    size_t aad = FIPS_FRAMING_FMP_ESTABLISHED_HEADER_SIZE;
    uint64_t counter = fips_noise_session_current_send_counter(&f->live.session);
    fips_fmp_build_established_header((fips_session_index){f->live.theirs.value}, counter, 0, (uint16_t)plen, wire);
    assert(fips_noise_session_seal(&f->live.session, wire, aad, plain, plen, wire + aad, sizeof wire - aad, &sealed) == FIPS_NOISE_OK);
    hf_open(f, f->client, wire, aad + sealed);
}

static void cancel_probe(handshake_fixture *f, void *arg)
{
    probe_case *p = arg;
    handlers *h = f->h;
    fips_node_addr remote = f->remote.node_addr;
    fips_session_entry *e = fips_session_table_by_peer(&h->sessions, remote);
    assert(e);
    fips_rekey_view before = fips_rekey_get_view(&e->machine);
    assert(!before.current.present && before.cycle == FIPS_REKEY_Init && before.candidates == (size_t)p->crossing);
    json_t *r = hs_probe_cancel(h, p->id); assert(r); json_decref(r);
    r = hs_probe_poll(h, p->id); assert(r);
    const json_t *data = json_object_get(r, "data");
    const json_t *cleanup = json_object_get(json_object_get(data, "report"), "cleanup");
    assert(cleanup);
    if (p->crossing) {
        assert(fips_session_table_by_peer(&h->sessions, remote) == e);
        fips_rekey_view after = fips_rekey_get_view(&e->machine);
        assert(after.candidates == 1 && after.cycle == FIPS_REKEY_Idle && !after.current.present);
        assert(fipsd_dp_mtu_get_held(h->dataplane, &remote) == 950);
        assert(json_is_false(json_object_get(cleanup, "session_created_and_torn_down")));
        const char *reason = json_string_value(json_object_get(cleanup, "left_intact_reason"));
        assert(reason && !strcmp(reason, "replaced"));
    } else {
        assert(!fips_session_table_by_peer(&h->sessions, remote));
        assert(!fipsd_dp_mtu_get(h->dataplane, &remote));
        assert(json_is_true(json_object_get(cleanup, "session_created_and_torn_down")));
        p->originated = h->counters.fwd_originated_packets;
    }
    json_decref(r);
}

static void no_retry(handshake_fixture *f, void *arg)
{
    const probe_case *p = arg;
    hs_session_tick(f->h, hs_now(f->h));
    assert(f->h->sessions.count == 0 && f->h->counters.fwd_originated_packets == p->originated);
}

static void peer_data(handshake_fixture *f, fips_noise_session *session)
{
    uint8_t data[8], plain[64], frame[128];
    fips_writer w; fips_writer_init(&w, data, sizeof data);
    assert(fips_fsp_port_header_encode((fips_fsp_port_header){4242, 4243}, &w, NULL) == FIPS_OK);
    assert(fips_writer_write_bytes(&w, (const uint8_t *)"hi", 2, NULL) == FIPS_OK);
    size_t data_len = fips_writer_len(&w);
    fips_writer_init(&w, plain, sizeof plain);
    assert(fips_fsp_prepend_inner_header(0, FIPS_SESSION_DataPacket, 0, data, data_len, &w, NULL) == FIPS_OK);
    size_t n = fips_writer_len(&w), sealed = 0, aad = FIPS_FRAMING_FSP_HEADER_SIZE;
    fips_fsp_build_header(fips_noise_session_current_send_counter(session), 0, (uint16_t)n, frame);
    assert(fips_noise_session_seal(session, frame, aad, plain, n, frame + aad, sizeof frame - aad, &sealed) == FIPS_NOISE_OK);
    send_fsp(f, frame, aad + sealed);
    GoChannel *notices = fipsd_node_handlers_notices(f->h);
    for (size_t i = 0; i < 64; ++i) {
        void *value = NULL;
        GoSelectCase cases[] = {{GO_SELECT_RECEIVE, notices, NULL, &value}};
        GoSelectResult got = go_select_timeout(cases, 1, 5000);
        assert(got.selected_case == 0 && value);
        fipsd_node_notice *notice = value;
        bool received = notice->kind == FIPSD_NOTICE_DATAGRAM && notice->src_port == 4242 &&
            notice->dst_port == 4243 && notice->len == 2 && !memcmp(notice->payload, "hi", 2);
        fipsd_node_notice_free(notice);
        if (received) return;
    }
    assert(!"peer application datagram did not arrive");
}

static void single_session(fipsd_node_handlers_config *cfg, const fipsd_config *startup)
{
    (void)startup;
    cfg->session_capacity = 1;
}
static void exercise(bool crossing)
{
    handshake_fixture f;
    hf_init_with(&f, single_session);
    hf_start(&f, 0x53);
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len);
    hf_finish(&f);
    hf_heartbeat(&f);
    probe_case p = {.crossing = crossing};
    hf_call(&f, start_probe, &p);
    wait_phase(&f, FIPS_FSP_PHASE_MSG1, NULL, NULL);
    if (crossing) {
        fips_rekey_hs hs = {0}; fips_rekey_wire msg1;
        fips_peer_key key = fips_peer_key_from_xonly(&f.server_identity.pubkey);
        assert(fips_fsp_rekey_profile.initiate(&f.local, &key, (fips_rekey_index){0}, &hs, &msg1));
        fips_node_addr coords[] = {f.remote.node_addr, f.server_identity.node_addr};
        fips_fsp_session_setup setup = {.src_coords = {coords[0].bytes, 2}, .dest_coords = {coords[1].bytes, 1},
            .handshake_payload = {msg1.bytes, msg1.len}};
        uint8_t bytes[512]; fips_writer w; fips_writer_init(&w, bytes, sizeof bytes);
        assert(fips_fsp_session_setup_encode(&setup, &w, NULL) == FIPS_OK);
        send_fsp(&f, bytes, fips_writer_len(&w));
        fips_rekey_read reply = {0};
        wait_phase(&f, FIPS_FSP_PHASE_MSG2, &hs, &reply);
        hf_call(&f, cancel_probe, &p);
        fips_fsp_session_msg3 msg3 = {.handshake_payload = {reply.fin.bytes, reply.fin.len}};
        fips_writer_init(&w, bytes, sizeof bytes);
        assert(fips_fsp_session_msg3_encode(&msg3, &w, NULL) == FIPS_OK);
        send_fsp(&f, bytes, fips_writer_len(&w));
        peer_data(&f, &reply.done.session);
        fips_rekey_hs_clear(&hs); fips_rekey_completed_clear(&reply.done);
    } else {
        hf_call(&f, cancel_probe, &p);
        hf_advance(&f, 6000);
        hf_call(&f, no_retry, &p);
    }
    hf_destroy(&f);
}
int main(void) { exercise(false); exercise(true); return 0; }
