/* nostrc-qtpj9.7: the redial-loop bar (upstream 96546e2a, a1ad22cd, 10f1f62d).
 * Production node, dispatcher, workers and loopback transports; the wire
 * peer redials with real IK and proves each redial with a real AEAD frame on
 * the fixture's interval clock. Both triggers end in the core's bar: the peer
 * is told Disconnect on the leg and on the held link, removed as an operator
 * disconnect removes it, and refused until the bar ends or is cleared. */
#include "handshake_fixture.h"
#include "node/settle/table.h"
#include "control/protocol.h"
#include <stdio.h>

enum { EPOCH = 0x53, BAR_SECS = 30 * 60 };

static void tuned(fipsd_node_handlers_config *h, const fipsd_config *config)
{
    /* Every swap's link is young: none reaches a periodic rekey. */
    fipsd_config_core_params(config, &h->core);
    h->has_core = true;
    h->core.link_rekey.after = fips_duration_from_millis(36000000);
    h->core.link_rekey.link_age = fips_duration_from_millis(60000);
}
static void drain(handshake_fixture *f)
{ void *p; while (go_channel_try_receive(f->wire, &p) == 0) free(p); }
static uint64_t metric(handshake_fixture *f, fipsd_metric m) { return fipsd_metrics_get(&f->h->metrics, m); }

typedef struct counts { uint64_t loops, split, alternating, barred, redials, proven; } counts;
static void read_counts(handshake_fixture *f, void *arg)
{
    *(counts *)arg = (counts){metric(f, FIPSD_METRIC_handshake_redial_loops), metric(f, FIPSD_METRIC_handshake_split_loops),
        metric(f, FIPSD_METRIC_handshake_alternating_loops), metric(f, FIPSD_METRIC_handshake_barred),
        metric(f, FIPSD_METRIC_handshake_redials), metric(f, FIPSD_METRIC_handshake_redials_proven)};
}

/* A link message under the wire peer's live keys, sent on from -> to. */
static void link_send(handshake_fixture *f, fipsd_transport *from, fipsd_transport *to, const uint8_t *message, size_t mlen)
{
    uint8_t plain[256], wire[320];
    fips_writer w; fips_writer_init(&w, plain, sizeof plain);
    assert(fips_fmp_prepend_inner_header(0, message, mlen, &w, NULL) == FIPS_OK);
    size_t plen = fips_writer_len(&w), len = 0, aad = FIPS_FRAMING_FMP_ESTABLISHED_HEADER_SIZE;
    uint64_t counter = fips_noise_session_current_send_counter(&f->live.session);
    fips_fmp_build_established_header((fips_session_index){f->live.theirs.value}, counter, 0, (uint16_t)plen, wire);
    assert(fips_noise_session_seal(&f->live.session, wire, aad, plain, plen, wire + aad, sizeof wire - aad, &len) == FIPS_NOISE_OK);
    void *stale = NULL;
    assert(go_channel_try_receive(f->completed, &stale) != 0);
    hf_send_to(f, from, to, wire, aad + len);
    hf_wait(f->completed);
}
/* An end-to-end session frame from the peer, over its own link, that no
 * session the node holds can read: the split rule's evidence. */
static void unreadable(handshake_fixture *f, fipsd_transport *from, fipsd_transport *to)
{
    uint8_t fsp[FIPS_FRAMING_FSP_HEADER_SIZE + 16 + FIPS_NOISE_TAG_SIZE];
    fips_fsp_build_header(7, 0, 16, fsp);
    memset(fsp + FIPS_FRAMING_FSP_HEADER_SIZE, 0xa5, sizeof fsp - FIPS_FRAMING_FSP_HEADER_SIZE);
    fips_session_datagram dg;
    fips_session_datagram_init(&dg, f->remote.node_addr, f->server_identity.node_addr, fsp, sizeof fsp);
    uint8_t message[160]; fips_writer w; fips_writer_init(&w, message, sizeof message);
    assert(fips_session_datagram_encode(&dg, &w, NULL) == FIPS_OK);
    link_send(f, from, to, message, fips_writer_len(&w));
}
static void seen_of(handshake_fixture *f, void *arg)
{
    peer_rec *r = hs_rec_find(f->h, &f->remote.node_addr);
    assert(r);
    *(hs_seen *)arg = r->seen;
}

/* A same-epoch msg1 off the held link, answered into a redial leg beside the
 * peering, then a frame under the leg's session from the msg1's own source. */
static void redial(handshake_fixture *f, fipsd_transport *from, fipsd_transport *to)
{
    drain(f);
    hf_start(f, EPOCH);
    hf_send_to(f, from, to, f->msg1.bytes, f->msg1.len);
    assert(f->after.restart_pending == 1 && f->after.peers == 1);
    hf_finish(f);
    hf_heartbeat_on(f, from, to);
}
static void establish(handshake_fixture *f)
{
    hf_start(f, EPOCH);
    hf_send(f, f->client, f->msg1.bytes, f->msg1.len);
    hf_finish(f); hf_heartbeat(f);
    hf_state s; hf_snapshot(f, &s);
    assert(s.peers == 1 && s.frames_in == 1);
}

/* A configured auto-reconnect slot for the wire peer (as peers.N would load). */
static void configure(handshake_fixture *f, void *arg)
{
    (void)arg; handlers *h = f->h;
    for (size_t i = 0; i < h->cfg.peer_capacity; ++i) if (!h->configured[i].used) {
        h->configured[i] = (configured_peer){.used = true, .identity = f->remote, .transport = f->client->id,
            .addr = *fipsd_loopback_transport_address(f->client), .auto_reconnect = true};
        return;
    }
    assert(!"no configured slot");
}
typedef struct bar_view {
    bool barred, entry, reconnect, held_back;
    uint32_t trips;
    uint64_t remaining_secs;
} bar_view;
static void view(handshake_fixture *f, void *arg)
{
    bar_view *v = arg; handlers *h = f->h;
    fips_instant now = hs_now(h);
    fips_settle_barring b = {0};
    v->barred = fips_settle_gate_barred(fips_settle_table_gates(hs_settle_view(h)), &f->remote.node_addr, now, &b);
    v->trips = b.trips; v->remaining_secs = b.remaining.secs;
    const fipsd_peering_retry *e = NULL;
    for (size_t i = 0; i < h->peering.capacity; ++i)
        if (h->peering.entries[i].used && !memcmp(h->peering.entries[i].peer.bytes, f->remote.node_addr.bytes, 16))
            e = &h->peering.entries[i];
    v->entry = e != NULL; v->reconnect = e && e->configured && e->reconnect;
    /* The retry's wake waits for the bar's end, never for less. */
    fips_instant next = hs_peering_next(h, now);
    fips_instant soon; assert(now.ops->checked_add(now, fips_duration_from_millis(60000), &soon) == FIPS_OK);
    v->held_back = !next.ops || next.ops->compare(next, soon) > 0;
}
static void published(handshake_fixture *f, void *arg)
{ (void)arg; hs_mark_dirty(f->h); hs_publish(f->h, hs_now(f->h)); }
static json_t *show_acl(handshake_fixture *f)
{
    hf_call(f, published, NULL);
    fipsd_control_provider p = fipsd_node_handlers_provider(f->h);
    GoRefPtr ref = p.acquire(p.user); assert(ref.ptr);
    json_t *out = fipsd_control_query(ref.ptr, "show_acl", NULL);
    go_refptr_release(&ref);
    assert(out && !strcmp(json_string_value(json_object_get(out, "status")), "ok"));
    return out;
}
typedef struct control_call { const char *name; json_t *params, *reply; } control_call;
static void control(handshake_fixture *f, void *arg)
{ control_call *c = arg; c->reply = hs_control_command(f->h, c->name, c->params); }
static json_t *command(handshake_fixture *f, const char *name, json_t *params)
{
    control_call c = {name, params, NULL};
    hf_call(f, control, &c);
    json_decref(params); assert(c.reply);
    return c.reply;
}
static const char *message_of(const json_t *r) { return json_string_value(json_object_get(r, "message")); }
static bool ok(const json_t *r) { return !strcmp(json_string_value(json_object_get(r, "status")), "ok"); }

/* The Disconnect(ProtocolError) the node sealed under the leg's own session,
 * sent to the address the leg's msg1 came from. */
static bool leg_disconnect(handshake_fixture *f)
{
    void *value;
    while (go_channel_try_receive(f->wire, &value) == 0) {
        fipsd_transport_event *e = value;
        fips_fmp_encrypted_header hdr;
        bool found = false;
        if (fips_fmp_encrypted_header_parse(e->bytes, e->size, &hdr) && hdr.receiver_idx.value == f->index) {
            size_t aad = FIPS_FRAMING_FMP_ESTABLISHED_HEADER_SIZE, n = 0;
            uint8_t plain[64];
            if (fips_noise_session_open(&f->live.session, hdr.counter, e->bytes, aad, e->bytes + aad, e->size - aad,
                    plain, sizeof plain, &n) == FIPS_NOISE_OK) {
                uint32_t ts; const uint8_t *m; size_t mlen;
                assert(fips_fmp_strip_inner_header(plain, n, &ts, &m, &mlen) && mlen >= 2);
                fips_reader r; fips_reader_init(&r, m + 1, mlen - 1);
                fips_fmp_disconnect d;
                found = m[0] == FIPS_LINK_Disconnect && fips_fmp_disconnect_decode(&r, &d, NULL) == FIPS_OK &&
                    d.reason == FIPS_FMP_ProtocolError;
            }
        }
        free(e);
        if (found) return true;
    }
    return false;
}

/* After the bar: the peer is gone and refused, its leg was told, and
 * show_acl lists it with its trips; dials to it are refused with the remedy. */
static void barred(handshake_fixture *f, const char *npub, uint32_t trips)
{
    hf_state s; hf_snapshot(f, &s);
    assert(s.peers == 0 && s.restart_pending == 0 && s.legs == 0);
    assert(leg_disconnect(f));
    bar_view v; hf_call(f, view, &v);
    assert(v.barred && v.trips == trips && v.remaining_secs > BAR_SECS * trips - 60 && v.remaining_secs <= BAR_SECS * trips);
    /* The configured peer's reconnect is kept, held back until the bar ends. */
    assert(v.entry && v.reconnect && v.held_back);
    counts before, after; hf_call(f, read_counts, &before);
    hf_start(f, EPOCH);
    hf_send(f, f->client, f->msg1.bytes, f->msg1.len);
    assert(f->after.peers == 0 && f->after.restart_pending == 0);
    hf_call(f, read_counts, &after);
    assert(after.barred == before.barred + 1);
    json_t *r = command(f, "connect", json_pack("{s:s,s:s,s:s}", "npub", npub, "transport", "loop", "address", "loop:client"));
    char expected[400];
    snprintf(expected, sizeof expected, "peer %s barred after a redial loop for ", npub);
    assert(!ok(r) && strstr(message_of(r), expected) && strstr(message_of(r), "fipsctl acl unbar"));
    json_decref(r);
    hf_call(f, read_counts, &before);
    assert(before.barred == after.barred + 1); /* the dial was refused at the core's gate */
    json_t *acl = show_acl(f);
    json_t *rows = json_object_get(json_object_get(acl, "data"), "barred");
    assert(json_array_size(rows) == 1);
    json_t *row = json_array_get(rows, 0);
    char hex[33]; (void)fips_node_addr_format(&f->remote.node_addr, hex, sizeof hex);
    assert(!strcmp(json_string_value(json_object_get(row, "node_addr")), hex));
    assert(json_integer_value(json_object_get(row, "trips")) == trips);
    assert(json_integer_value(json_object_get(row, "remaining_secs")) > 0);
    json_t *who = json_object_get(row, "npub");
    assert(json_is_null(who) || !strcmp(json_string_value(who), npub));
    assert(json_is_string(json_object_get(row, "display_name")));
    json_decref(acl);
}

/* An unrelated identity is not touched by the bar: it handshakes and holds a link. */
static void unrelated(handshake_fixture *f)
{
    fips_identity *mine = f->id; fips_peer_identity remote = f->remote; fips_rekey_completed live = f->live;
    uint8_t secret[32]; memset(secret, 0x44, sizeof secret);
    fips_identity *other = NULL;
    assert(fips_identity_from_secret_bytes(f->secp, fipsd_host_os_entropy(), secret, &other) == FIPS_IDENTITY_OK);
    fips_xonly_pubkey pub = fips_identity_pubkey(other);
    assert(fips_peer_identity_from_pubkey(f->secp, &pub, &f->remote) == FIPS_IDENTITY_OK);
    f->id = other; f->local.keypair = other; f->live = (fips_rekey_completed){0};
    drain(f);
    hf_start(f, 0x61);
    hf_send(f, f->alternate, f->msg1.bytes, f->msg1.len);
    hf_finish(f); hf_heartbeat_on(f, f->alternate, f->server);
    hf_state s; hf_snapshot(f, &s);
    assert(s.peers == 1 && s.frames_in == 1);
    bar_view v; hf_call(f, view, &v);
    assert(!v.barred);
    json_t *acl = show_acl(f);
    assert(json_array_size(json_object_get(json_object_get(acl, "data"), "barred")) == 1);
    json_decref(acl);
    char npub[FIPS_NIP19_CAPACITY]; assert(fips_peer_identity_npub(&f->remote, npub, sizeof npub) == FIPS_IDENTITY_OK);
    json_t *r = command(f, "disconnect", json_pack("{s:s}", "npub", npub)); assert(ok(r)); json_decref(r);
    r = command(f, "unbar", json_pack("{s:s}", "npub", npub));
    char expected[200]; snprintf(expected, sizeof expected, "peer not barred: %s", npub);
    assert(!ok(r) && !strcmp(message_of(r), expected)); json_decref(r);
    fips_rekey_completed_clear(&f->live);
    f->id = mine; f->local.keypair = mine; f->remote = remote; f->live = live;
    fips_identity_destroy(other);
}

/* Split-session rule: four redial swaps at one epoch, each after unreadable
 * end-to-end frames over the peer's own link and none readable. The fourth
 * proof trips; then the bar ends by itself and the peer may connect again. */
static void split_trip(void)
{
    handshake_fixture f; hf_init_two_carriers(&f, tuned);
    char npub[FIPS_NIP19_CAPACITY]; assert(fips_peer_identity_npub(&f.remote, npub, sizeof npub) == FIPS_IDENTITY_OK);
    hf_call(&f, configure, NULL);
    establish(&f);
    fipsd_transport *held = f.client, *other = f.alternate;
    counts c0; hf_call(&f, read_counts, &c0);
    for (int round = 1; round <= 4; ++round) {
        hf_advance(&f, 6000); /* past the split grace after the promotion */
        unreadable(&f, held, f.server);
        hs_seen seen; hf_call(&f, seen_of, &seen);
        assert(seen.readable == 0 && seen.unreadable == 1 && seen.has_lastbad && seen.relayed == 0);
        hf_advance(&f, 10000); /* past the 15 s restart dampener */
        hf_state before; hf_snapshot(&f, &before);
        redial(&f, other, f.server);
        hf_state after; hf_snapshot(&f, &after);
        if (round < 4) {
            assert(after.peers == 1 && after.promoted == before.promoted + 1);
            fipsd_transport *t = held; held = other; other = t;
        }
    }
    counts c; hf_call(&f, read_counts, &c);
    assert(c.loops == c0.loops + 1 && c.split == c0.split + 1 && c.alternating == c0.alternating);
    assert(c.redials == c0.redials + 4 && c.proven == c0.proven + 3);
    barred(&f, npub, 1);
    unrelated(&f);
    /* Expiry: the bar ends by itself, and the peer's msg1 is answered again. */
    hf_advance(&f, (BAR_SECS + 60) * 1000ull);
    json_t *acl = show_acl(&f);
    assert(json_array_size(json_object_get(json_object_get(acl, "data"), "barred")) == 0);
    json_decref(acl);
    bar_view v; hf_call(&f, view, &v); assert(!v.barred);
    drain(&f);
    hf_start(&f, EPOCH);
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len);
    hf_finish(&f); hf_heartbeat(&f);
    hf_state s; hf_snapshot(&f, &s); assert(s.peers == 1);
    hf_destroy(&f);
    puts("split-session bar: 4 unreadable redial swaps barred the peer; leg told; refused; expired");
}

/* Alternating-transport rule: six redial swaps, each onto the other
 * transport, with readable traffic between. The sixth proof trips; an
 * operator unbar clears it at once. */
static void alternating_trip(void)
{
    handshake_fixture f; hf_init_two_carriers(&f, tuned);
    char npub[FIPS_NIP19_CAPACITY]; assert(fips_peer_identity_npub(&f.remote, npub, sizeof npub) == FIPS_IDENTITY_OK);
    hf_call(&f, configure, NULL);
    establish(&f);
    bool on_first = true;
    counts c0; hf_call(&f, read_counts, &c0);
    for (int round = 1; round <= 6; ++round) {
        hf_advance(&f, 16000);
        hf_state before; hf_snapshot(&f, &before);
        if (on_first) redial(&f, f.alternate, f.server2); else redial(&f, f.client, f.server);
        hf_state after; hf_snapshot(&f, &after);
        if (round < 6) {
            assert(after.peers == 1 && after.promoted == before.promoted + 1);
            assert(fips_transport_id_equal(after.info.transport, on_first ? f.server2->id : f.server->id));
            on_first = !on_first;
        }
    }
    counts c; hf_call(&f, read_counts, &c);
    assert(c.loops == c0.loops + 1 && c.alternating == c0.alternating + 1 && c.split == c0.split);
    assert(c.redials == c0.redials + 6 && c.proven == c0.proven + 5);
    barred(&f, npub, 1);
    /* Clear: the operator's unbar, then a second unbar finds none. */
    json_t *r = command(&f, "unbar", json_pack("{s:s}", "npub", npub));
    assert(ok(r));
    json_t *data = json_object_get(r, "data");
    assert(!strcmp(json_string_value(json_object_get(data, "npub")), npub) && json_is_true(json_object_get(data, "unbarred")));
    json_decref(r);
    r = command(&f, "unbar", json_pack("{s:s}", "npub", npub));
    char expected[200]; snprintf(expected, sizeof expected, "peer not barred: %s", npub);
    assert(!ok(r) && !strcmp(message_of(r), expected)); json_decref(r);
    r = command(&f, "unbar", json_pack("{s:s}", "npub", "npub1bogus"));
    assert(!ok(r) && !strcmp(message_of(r), "invalid npub 'npub1bogus': bech32 decoding error: parsing failed"));
    json_decref(r);
    bar_view v; hf_call(&f, view, &v);
    assert(!v.barred && v.entry && !v.held_back); /* the held-back reconnect is due now */
    json_t *acl = show_acl(&f);
    assert(json_array_size(json_object_get(json_object_get(acl, "data"), "barred")) == 0);
    json_decref(acl);
    drain(&f);
    hf_start(&f, EPOCH);
    hf_send(&f, f.alternate, f.msg1.bytes, f.msg1.len);
    hf_finish(&f); hf_heartbeat_on(&f, f.alternate, f.server);
    hf_state s; hf_snapshot(&f, &s); assert(s.peers == 1);
    hf_destroy(&f);
    puts("alternating-transport bar: 6 cross-transport redial swaps barred the peer; unbar cleared it");
}

int main(void)
{
    split_trip();
    alternating_trip();
    return 0;
}
