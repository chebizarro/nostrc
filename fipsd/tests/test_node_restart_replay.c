/* H1 (nostrc-f66sr.7): a captured earlier-epoch IK msg1 must not evict the live
 * link. Production node, dispatcher, workers and loopback transport; the wire
 * peer uses production IK/AEAD but controls restart, replay and confirmation. */
#include "handshake_fixture.h"
#include "node/settle/table.h"
#include "test_tmpdir.h"
#include <stdio.h>

static bool same_recv_key(const hf_state *a, const hf_state *b)
{ return !memcmp(a->keys.recv_cipher.key.bytes, b->keys.recv_cipher.key.bytes, sizeof a->keys.recv_cipher.key.bytes); }
/* Live-link invariants that no held, refused or forged restart may touch. */
static void incumbent_intact(const hf_state *live, const hf_state *s)
{
    assert(s->peers == 1 && s->peer == live->peer && s->promoted == live->promoted);
    assert(s->bindings == live->bindings && s->legs == live->legs && same_recv_key(live, s));
    assert(fips_transport_addr_equal(&s->info.addr, &live->info.addr) && s->info.link.value == live->info.link.value);
}
static void candidate_index(handshake_fixture *f, void *arg)
{
    peer_rec *r = hs_rec_find(f->h, &f->remote.node_addr);
    assert(r && r->restart.used);
    *(uint32_t *)arg = r->restart.index;
}
/* Hold deadlines are poll deadlines, not sleeps: drive the poll past them. */
static void expire(handshake_fixture *f, void *arg)
{
    (void)arg;
    peer_rec *rec = hs_rec_find(f->h, &f->remote.node_addr);
    const fips_settle_table *table = hs_settle_view(f->h);
    assert(rec && rec->restart.used && table);
    const fips_settle_leg *leg = fips_settle_leg_get(fips_settle_table_legs(table), rec->restart.link.value);
    assert(leg);
    fips_instant before = hs_now(f->h);
    assert(before.ops->compare(before, leg->deadline) < 0);
    (void)hs_legs_poll(f->h, before);
    assert(rec->restart.used); /* an early/stale wake cannot retire the leg */
    uint64_t link = leg->link;
    (void)hs_legs_poll(f->h, leg->deadline);
    assert(!rec->restart.used);
    assert(!fips_settle_leg_get(fips_settle_table_legs(table), link));
}
/* Every expired-candidate tombstone lapses now: the same msg1 may be challenged
 * again. The memory is the settlement core's (table.h, H1 memory). */
static void cooldown_lapsed(handshake_fixture *f, void *arg)
{
    (void)arg; handlers *h = f->h;
    fips_settle_table *t = (fips_settle_table *)hs_settle_view(h);
    fips_settle_retirements *m = &t->states[t->active].retired;
    for (size_t i = 0; i < FIPS_SETTLE_RETIRED_MAX; ++i)
        if (m->slots[i].active && m->slots[i].cooldown) m->slots[i].until = hs_now(h);
}
/* A real AEAD link message under the wire peer's current keys, addressed to an explicit index. */
static size_t seal_link(handshake_fixture *f, uint32_t index, const uint8_t *message, size_t mlen, uint8_t *wire, size_t capacity)
{
    uint8_t plain[32];
    fips_writer w; fips_writer_init(&w, plain, sizeof plain);
    assert(fips_fmp_prepend_inner_header(0, message, mlen, &w, NULL) == FIPS_OK);
    size_t plen = fips_writer_len(&w), len = 0, aad = FIPS_FRAMING_FMP_ESTABLISHED_HEADER_SIZE;
    uint64_t counter = fips_noise_session_current_send_counter(&f->live.session);
    fips_fmp_build_established_header((fips_session_index){index}, counter, 0, (uint16_t)plen, wire);
    assert(fips_noise_session_seal(&f->live.session, wire, aad, plain, plen, wire + aad, capacity - aad, &len) == FIPS_NOISE_OK);
    return aad + len;
}
static size_t seal_heartbeat(handshake_fixture *f, uint32_t index, uint8_t *wire, size_t capacity)
{ uint8_t hb = FIPS_LINK_Heartbeat; return seal_link(f, index, &hb, 1, wire, capacity); }
static void frame_at(handshake_fixture *f, fipsd_transport *from, uint32_t index)
{
    uint8_t wire[128];
    size_t len = seal_heartbeat(f, index, wire, sizeof wire);
    hf_open(f, from, wire, len);
}
/* Traffic continues on the live link: one more authenticated frame delivered. */
static void traffic(handshake_fixture *f, hf_state *live)
{
    hf_heartbeat(f);
    hf_state now; hf_snapshot(f, &now);
    assert(now.frames_in == live->frames_in + 1);
    incumbent_intact(live, &now);
    *live = now;
}
/* A stale msg1 the memory already refuses: byte-identical handler state. */
static void replay_refused(handshake_fixture *f, const hf_state *live, const fips_rekey_wire *stale)
{
    hf_send(f, f->client, stale->bytes, stale->len);
    hf_unchanged(&f->before, &f->after);
    incumbent_intact(live, &f->after);
    assert(f->after.restart_pending == f->before.restart_pending);
}
/* A restart msg1 that is held: msg2 answered, nothing of the incumbent moves. */
static void held(handshake_fixture *f, const hf_state *live, const fips_rekey_wire *msg1)
{
    /* The heard/restart dampener interval is 15 s. Age the real node's
     * interval clock, never its key state or the wire traffic. */
    hf_advance(f, 16000);
    hf_send(f, f->client, msg1->bytes, msg1->len);
    incumbent_intact(live, &f->after);
    assert(!memcmp(&f->after.keys, &f->before.keys, sizeof f->before.keys)); /* replay window included */
    assert(f->before.restart_pending == 0 && f->after.restart_pending == 1);
    assert(f->after.indices == f->before.indices + 1 && f->after.bindings == f->before.bindings);
    assert(f->after.sent == f->before.sent + 1 && f->after.next_link == f->before.next_link + 1);
}
/* Legitimate restart, first half: hold, identical msg2 for exact retransmits
 * from the same and from another endpoint, msg2 processed by the wire peer. */
static void restart_answered(handshake_fixture *f, const hf_state *live, uint8_t epoch)
{
    hf_start(f, epoch);
    fips_rekey_wire msg1 = f->msg1;
    held(f, live, &msg1);
    fipsd_transport *sources[] = {f->client, f->alternate};
    for (size_t i = 0; i < 2; ++i) {
        hf_send(f, sources[i], msg1.bytes, msg1.len); /* exact retransmit */
        incumbent_intact(live, &f->after);
        assert(f->after.restart_pending == 1 && f->after.indices == f->before.indices);
        assert(f->after.sent == f->before.sent + 1 && f->after.next_link == f->before.next_link);
    }
    fipsd_transport_event *first = hf_wire(f, 2);
    for (size_t i = 0; i < 2; ++i) {
        fipsd_transport_event *again = hf_wire(f, 2);
        assert(first->size == again->size && !memcmp(first->bytes, again->bytes, first->size));
        free(again);
    }
    fips_rekey_read read = {0};
    assert(fips_fmp_rekey_profile.reply(&f->hs, &f->local, first->bytes, first->size, &read));
    fips_rekey_completed_clear(&f->live); f->live = read.done;
    sodium_memzero(&read, sizeof read); free(first);
}
/* Second half: promotion happened exactly once, the old index was released and
 * every authenticated frame was delivered to the new link. */
static void confirmed(handshake_fixture *f, hf_state *live, uint64_t delivered)
{
    hf_state now; hf_snapshot(f, &now);
    assert(now.peers == 1 && now.promoted == live->promoted + 1 && now.restarts == live->restarts + 1);
    assert(now.restart_pending == 0 && now.indices == live->indices && now.bindings == live->bindings);
    assert(!same_recv_key(live, &now) && now.frames_in == delivered && now.legs == 0);
    assert(now.info.link.value != live->info.link.value);
    *live = now;
}
static void restart_confirmed(handshake_fixture *f, hf_state *live, uint8_t epoch)
{
    restart_answered(f, live, epoch);
    fips_transport_addr source = live->info.addr;
    hf_heartbeat(f); /* the first authenticated frame is the eviction gate */
    confirmed(f, live, 1);
    assert(fips_transport_addr_equal(&live->info.addr, &source));
}
/* Two frames in flight at the candidate index. The dispatcher's own state when
 * the second frame arrived fixes how many OPEN completions follow: a candidate
 * still held means both frames were opened under the candidate keys, whichever
 * result lands first confirms and the sibling overtaken by the promotion
 * re-enters the ordinary path (a third OPEN); a link already promoted means the
 * second frame was looked up as the new link's index directly. Both orderings
 * must deliver both frames and promote exactly once. Wait for exactly that many
 * completions: stopping once frames_in reads 2 could leave the trailing
 * completion's token behind to satisfy a later barrier before its own frame's
 * result, which is what made the following traffic() check flaky. */
static void restart_confirmed_two_in_flight(handshake_fixture *f, hf_state *live, uint8_t epoch)
{
    restart_answered(f, live, epoch);
    uint8_t a[128], b[128];
    size_t alen = seal_heartbeat(f, f->live.theirs.value, a, sizeof a);
    size_t blen = seal_heartbeat(f, f->live.theirs.value, b, sizeof b);
    hf_send(f, f->client, a, alen); hf_send(f, f->client, b, blen);
    int completions = f->after.restart_pending ? 3 : 2; /* the hold was still pending when b arrived */
    for (int i = 0; i < completions; ++i) hf_wait(f->completed);
    confirmed(f, live, 2);
}
/* The node's own dial to the wire peer, left unanswered. Its handshake
 * timeout is the deployed one, so the fixture's 1 s window cannot end the leg
 * while the checks below run (hs_dial copies the timing into the leg). */
static void dial_remote(handshake_fixture *f, void *arg)
{
    (void)arg; handlers *h = f->h;
    uint64_t timeout = h->cfg.timing.handshake_timeout_ms;
    h->cfg.timing.handshake_timeout_ms = fipsd_peer_timing_default().handshake_timeout_ms;
    assert(hs_dial(h, &f->remote, (fips_transport_id){1}, fipsd_loopback_transport_address(f->client), false));
    h->cfg.timing.handshake_timeout_ms = timeout;
}
static void assert_candidate_owned(handshake_fixture *f, void *arg)
{
    const hf_state *live = arg;
    const fips_settle_table *t = hs_settle_view(f->h);
    assert(t);
    const fips_settle_held *incumbent = fips_settle_table_held(t, &f->remote.node_addr);
    assert(incumbent && incumbent->link == live->info.link.value);
    peer_rec *r = hs_rec_find(f->h, &f->remote.node_addr);
    uint64_t candidate;
    assert(fips_settle_table_redialing(t, &f->remote.node_addr, &candidate));
    assert(r && r->restart.used && r->restart.link.value == candidate);
    const fips_settle_leg *leg = fips_settle_leg_get(fips_settle_table_legs(t), candidate);
    assert(leg && leg->lease.live && leg->lease.index == r->restart.index);
}

static void long_history_timing(fipsd_node_handlers_config *h, const fipsd_config *config)
{
    /* This trace advances the interval clock over a thousand seconds to
     * exercise bounded history. Test candidate lease counts independently
     * of a concurrent timer-originated periodic rekey. */
    fipsd_config_core_params(config, &h->core);
    h->has_core = true;
    h->core.link_rekey.after = fips_duration_from_millis(3600000);
}

static void replacement_timing(fipsd_node_handlers_config *h, const fipsd_config *config)
{
    long_history_timing(h, config);
    /* Both real attempts must be before the normal rekey eligibility age,
     * even after aging past the 15-second settlement floor twice. */
    h->core.link_rekey.link_age = fips_duration_from_millis(60000);
}

static void same_epoch_replacement(void)
{
    handshake_fixture f;
    hf_init_with(&f, replacement_timing);
    hf_start(&f, 0x42);
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len);
    hf_finish(&f);
    hf_heartbeat(&f);
    hf_state live, after;
    hf_snapshot(&f, &live);
    assert(live.peers == 1 && live.frames_in == 1);
    const size_t incumbent_indices = live.indices;

    /* Real same-epoch IK on the held pair requests replacement before the
     * periodic rekey floor. Answering must not evict the working link. */
    fips_rekey_completed old = f.live;
    hf_start(&f, 0x42);
    held(&f, &live, &f.msg1);
    hf_call(&f, assert_candidate_owned, &live);
    hf_finish(&f);
    fips_rekey_completed candidate = f.live;
    f.live = old;
    traffic(&f, &live);
    old = f.live;

    /* A fresh proof after a deny reload must release only the candidate. */
    const char *tmp = fipsd_test_tmpdir(NULL);
    char path[4096];
    snprintf(path, sizeof path, "%s/same-epoch.deny", tmp);
    hf_policy(&f, true, path);
    f.live = candidate;
    hf_heartbeat(&f);
    hf_snapshot(&f, &after);
    assert(after.restart_pending == 0);
    assert(after.indices == incumbent_indices);
    assert(after.frames_in == live.frames_in);
    incumbent_intact(&live, &after);
    live = after;
    fips_rekey_completed_clear(&candidate);

    hf_policy(&f, false, path);
    f.live = old;
    traffic(&f, &live);
    old = f.live;
    hf_start(&f, 0x42);
    held(&f, &live, &f.msg1);
    hf_call(&f, assert_candidate_owned, &live);
    hf_finish(&f);
    candidate = f.live;
    f.live = old;
    traffic(&f, &live);
    assert(live.indices == incumbent_indices + 1);
    live.indices = incumbent_indices; /* confirmation releases the incumbent index */
    f.live = candidate;
    hf_heartbeat(&f);
    confirmed(&f, &live, 1);
    assert(live.peers == 1 && live.bindings == 1);
    fips_rekey_completed_clear(&old);
    fips_rekey_completed_clear(&candidate);
    hf_destroy(&f);
}

/* {dataplane.redial_unopened, dataplane authentication failures}. */
static void redial_counts(handshake_fixture *f, void *arg)
{
    uint64_t *out = arg;
    out[0] = fipsd_metrics_get(&f->h->metrics, FIPSD_METRIC_dataplane_redial_unopened);
    out[1] = f->h->dataplane->stats.authentication_failed;
}
static void same_epoch_redial(bool adopt, bool same_transport)
{
    handshake_fixture f;
    hf_init_two_carriers(&f, replacement_timing);
    hf_start(&f, 0x53);
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len);
    hf_finish(&f); hf_heartbeat(&f);
    hf_state live, after;
    hf_snapshot(&f, &live);
    assert(live.peers == 1 && live.frames_in == 1 && live.indices == 1);

    fips_rekey_completed old = f.live;
    hf_start(&f, 0x53);
    hf_send_to(&f, f.alternate, same_transport ? f.server : f.server2, f.msg1.bytes, f.msg1.len);
    hf_snapshot(&f, &after);
    incumbent_intact(&live, &after);
    assert(after.restart_pending == 1 && after.indices == 2 && f.closed == 0);
    hf_finish(&f);
    fips_rekey_completed candidate = f.live;
    f.live = old;
    traffic(&f, &live);
    /* A frame at the redial's index that does not open under its session
     * (sealed with the incumbent's keys) is redial_unopened only: nothing
     * changes and no peer is charged an authentication failure. */
    uint32_t pending = 0; hf_call(&f, candidate_index, &pending);
    uint64_t counts[2]; hf_call(&f, redial_counts, counts);
    frame_at(&f, f.client, pending);
    uint64_t again[2]; hf_call(&f, redial_counts, again);
    assert(again[0] == counts[0] + 1 && again[1] == counts[1]);
    hf_snapshot(&f, &after);
    incumbent_intact(&live, &after);
    assert(after.restart_pending == 1);
    traffic(&f, &live);
    fips_rekey_completed_clear(&old);

    f.live = candidate;
    fipsd_transport *from = adopt || same_transport ? f.client : f.alternate;
    fipsd_transport *to = adopt || same_transport ? f.server : f.server2;
    hf_heartbeat_on(&f, from, to);
    hf_snapshot(&f, &after);
    assert(after.peers == 1 && after.restart_pending == 0 && after.indices == 1);
    assert(fips_transport_id_equal(after.info.transport, to->id));
    assert(fips_transport_addr_equal(&after.info.addr, fipsd_loopback_transport_address(from)));
    if (same_transport) assert(f.closed == 0); /* proof selected the old connection */
    else assert(f.closed == 1 && fips_transport_id_equal(f.close_transport, adopt ? f.server2->id : f.server->id));
    if (adopt) {
        assert(after.peer == live.peer && after.info.link.value == live.info.link.value);
        assert(after.promoted == live.promoted && after.frames_in == live.frames_in + 1);
    } else {
        assert(after.info.link.value != live.info.link.value);
        assert(after.promoted == live.promoted + 1 && after.frames_in == 1);
    }
    uint64_t frames = after.frames_in;
    hf_heartbeat_on(&f, from, to);
    hf_snapshot(&f, &after);
    assert(after.frames_in == frames + 1);
    fips_rekey_completed_clear(&candidate);
    hf_destroy(&f);
}

static void crossing_timing(fipsd_node_handlers_config *h, const fipsd_config *config)
{
    replacement_timing(h, config);
    h->timing.handshake_timeout_ms = 60000;
}

static void dial_while_unknown(handshake_fixture *f, void *arg)
{
    (void)arg;
    assert(hs_dial(f->h, &f->remote, f->server->id, fipsd_loopback_transport_address(f->client), false));
}
static void crossed_restart_proof(void)
{
    handshake_fixture f; hf_init_two_carriers(&f, crossing_timing);
    hf_call(&f, dial_while_unknown, NULL);
    fipsd_transport_event *own = hf_wire(&f, 1);

    hf_start(&f, 0x71);
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len);
    hf_finish(&f); hf_heartbeat(&f);
    hf_advance(&f, 16000);
    hf_state live, after;
    hf_snapshot(&f, &live);
    assert(live.peers == 1 && live.legs == 1);

    hf_start(&f, 0x72);
    hf_send_to(&f, f.alternate, f.server2, f.msg1.bytes, f.msg1.len);
    hf_snapshot(&f, &after);
    incumbent_intact(&live, &after);
    assert(after.restart_pending == 1 && after.legs == 1);
    hf_finish(&f);

    fips_fmp_ik_msg1 msg1 = {0};
    fips_rekey_completed done = {0};
    fips_rekey_wire msg2 = {0};
    assert(fips_fmp_rekey_read_msg1(&f.local, own->bytes, own->size, &msg1));
    assert(fips_fmp_rekey_profile.msg1_answer(&msg1, &f.local, (fips_rekey_index){101, true}, &done, &msg2));
    free(own);
    hf_send(&f, f.client, msg2.bytes, msg2.len);
    bool own_wins = memcmp(f.server_identity.node_addr.bytes, f.remote.node_addr.bytes, 16) < 0;
    hf_snapshot(&f, &after);
    assert(after.peers == 1 && after.legs == 0 && after.promoted == live.promoted + 1);
    assert(fips_transport_id_equal(after.info.transport, own_wins ? f.server->id : f.server2->id));
    if (own_wins) {
        assert(after.indices == 2 && after.restart_pending == 1);
        live = after;
        hf_heartbeat_on(&f, f.alternate, f.server2);
        hf_snapshot(&f, &after);
        incumbent_intact(&live, &after);
        fips_rekey_completed_clear(&f.live);
        f.live = done;
    }
    assert(after.indices == 1 && !after.restart_pending);
    hf_heartbeat_on(&f, own_wins ? f.client : f.alternate, own_wins ? f.server : f.server2);
    hf_snapshot(&f, &after);
    assert(after.frames_in == 1);
    fips_fmp_rekey_msg1_clear(&msg1); fips_rekey_completed_clear(&done);
    hf_destroy(&f);
}

static void poll_outbound(handshake_fixture *f, void *arg)
{
    const bool reap = arg != NULL;
    handlers *h = f->h;
    const fips_settle_table *table = hs_settle_view(h);
    pending_leg *p = &h->legs[0];
    assert(p->used && p->hs_live && table);
    uint64_t link = p->link.value;
    const fips_settle_leg *leg = fips_settle_leg_get(fips_settle_table_legs(table), link);
    assert(leg && !leg->answer && leg->lease.live);
    if (reap) {
        assert(leg->sent == 1);
        (void)hs_legs_poll(h, leg->deadline);
        assert(!p->used && fips_index_allocator_count(&h->indices) == 0);
        assert(!fips_settle_leg_get(fips_settle_table_legs(table), link));
    } else {
        assert(leg->sent == 0 && leg->has_next);
        fips_instant now = hs_now(h), next = leg->next;
        assert(now.ops->compare(now, next) < 0);
        (void)hs_legs_poll(h, now);
        leg = fips_settle_leg_get(fips_settle_table_legs(table), link);
        assert(leg && leg->sent == 0);
        (void)hs_legs_poll(h, next);
        leg = fips_settle_leg_get(fips_settle_table_legs(table), link);
        assert(leg && leg->sent == 1);
    }
}

static void outbound_deadline(void)
{
    handshake_fixture f; hf_init_with(&f, crossing_timing);
    hf_call(&f, dial_while_unknown, NULL);
    fipsd_transport_event *first = hf_wire(&f, 1);
    hf_call(&f, poll_outbound, NULL);
    fipsd_transport_event *again = hf_wire(&f, 1);
    assert(first->size == again->size && !memcmp(first->bytes, again->bytes, first->size));
    free(first); free(again);
    hf_call(&f, poll_outbound, &f);
    assert(f.closed == 1 && fips_transport_addr_equal(&f.last_closed, fipsd_loopback_transport_address(f.client)));
    hf_destroy(&f);
}

/* Link-dead is a settlement removal (Dead): the core's plan removes the held
 * peer, retires its link and closes the carrier, as for every other cause. */
static void link_dead(handshake_fixture *f, void *arg)
{
    (void)arg; handlers *h = f->h;
    const fips_settle_table *t = hs_settle_view(h);
    const fips_settle_held *held = fips_settle_table_held(t, &f->remote.node_addr);
    peer_rec *rec = hs_rec_find(h, &f->remote.node_addr);
    assert(held && rec);
    uint64_t link = held->link, dead = h->counters.links_dead;
    fips_instant since = rec->last_heard.ops ? rec->last_heard : rec->established_at;
    hs_mmp_tick(h, fips_deadline(since, fips_duration_from_millis(h->cfg.link_dead_timeout_ms)));
    assert(hs_rec_find(h, &f->remote.node_addr) && h->counters.links_dead == dead); /* not yet past it */
    hs_mmp_tick(h, fips_deadline(since, fips_duration_from_millis(h->cfg.link_dead_timeout_ms + 1)));
    assert(!hs_rec_find(h, &f->remote.node_addr) && h->counters.links_dead == dead + 1);
    assert(!fips_settle_table_held(t, &f->remote.node_addr));
    const fips_settle_links *links = fips_settle_table_links(t);
    for (size_t i = 0; i < links->capacity; ++i)
        assert(!links->slots[i].active || links->slots[i].number != link);
    assert(fips_index_allocator_count(&h->indices) == 0);
}

static void link_dead_removal(void)
{
    handshake_fixture f; hf_init(&f);
    hf_start(&f, 0xa1);
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len); hf_finish(&f); hf_heartbeat(&f);
    size_t closed = f.closed;
    hf_call(&f, link_dead, NULL);
    hf_state s; hf_snapshot(&f, &s);
    assert(s.peers == 0 && s.indices == 0 && s.bindings == 0 && f.closed == closed + 1);
    assert(fips_transport_addr_equal(&f.last_closed, fipsd_loopback_transport_address(f.client)));
    puts("link-dead: settlement Dead removes the held peer, retires its link and closes the carrier at the exact timeout");
    hf_destroy(&f);
}

/* nostrc-qtpj9.12: the settlement core is the single H1 authority. The node
 * keeps no restart history: the memory consulted is the core's, a refusal is
 * the core's Msg1 Reject, and with the core's memory cleared a retired
 * recording is challenged again (and still never promoted). */
typedef struct h1_census { uint8_t epoch; bool retired, clear; size_t epochs, cooling; uint64_t rejected; } h1_census;
static void h1_core(handshake_fixture *f, void *arg)
{
    h1_census *c = arg; handlers *h = f->h;
    fips_settle_table *t = (fips_settle_table *)hs_settle_view(h);
    assert(t);
    fips_settle_retirements *r = &t->states[t->active].retired;
    assert(r == fips_settle_table_retirements(t));
    c->epochs = c->cooling = 0; c->retired = false; c->rejected = h->counters.hs_rejected;
    uint8_t e[8]; memset(e, c->epoch, sizeof e);
    for (size_t i = 0; i < FIPS_SETTLE_RETIRED_MAX; ++i) {
        fips_settle_retired *slot = &r->slots[i];
        if (!slot->active || memcmp(slot->peer.bytes, f->remote.node_addr.bytes, 16)) continue;
        if (slot->cooldown) ++c->cooling;
        else { ++c->epochs; c->retired |= !memcmp(slot->value, e, sizeof e); }
        if (c->clear) memset(slot, 0, sizeof *slot);
    }
}
static void h1_through_the_core(void)
{
    handshake_fixture f; hf_init_with(&f, long_history_timing);
    hf_state live, s; h1_census c = {.epoch = 0xa1};
    hf_start(&f, 0xa1); fips_rekey_wire stale_a = f.msg1;
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len); hf_finish(&f); hf_heartbeat(&f);
    hf_snapshot(&f, &live);
    hf_call(&f, h1_core, &c); assert(!c.epochs && !c.cooling);
    restart_confirmed(&f, &live, 0xb2); /* A -> B proven: the core retires A */
    hf_call(&f, h1_core, &c); assert(c.epochs == 1 && c.retired && !c.cooling);
    uint64_t rejected = c.rejected;
    replay_refused(&f, &live, &stale_a); /* the core's Reject, counted once */
    hf_call(&f, h1_core, &c); assert(c.rejected == rejected + 1 && c.epochs == 1 && c.retired);
    traffic(&f, &live);
    /* An unproven candidate expires at its core deadline: the core cools it. */
    hf_start(&f, 0xc3); fips_rekey_wire cooled = f.msg1;
    held(&f, &live, &cooled); free(hf_wire(&f, 2));
    hf_call(&f, expire, NULL);
    hf_call(&f, h1_core, &c); assert(c.cooling == 1 && c.epochs == 1);
    hf_snapshot(&f, &s); incumbent_intact(&live, &s); live = s;
    rejected = c.rejected;
    replay_refused(&f, &live, &cooled);
    hf_call(&f, h1_core, &c); assert(c.rejected == rejected + 1);
    traffic(&f, &live);
    /* No host guard remains: with the core's memory cleared, the retired
     * recording is held as a candidate again, and still cannot confirm. */
    c.clear = true; hf_call(&f, h1_core, &c); c.clear = false;
    hf_call(&f, h1_core, &c); assert(!c.epochs && !c.cooling);
    held(&f, &live, &stale_a); free(hf_wire(&f, 2));
    hf_call(&f, expire, NULL);
    hf_snapshot(&f, &s); incumbent_intact(&live, &s); assert(s.restart_pending == 0);
    live = s; traffic(&f, &live);
    hf_destroy(&f);
    puts("H1 through the core: the core retires A and cools an expired candidate; the node refuses on the core's Reject; "
         "with the core memory cleared A is challenged again, never promoted");
}

int main(void)
{
    handshake_fixture f; hf_init_with(&f, long_history_timing);
    hf_state live;
    fips_rekey_wire stale_a, stale_b;

    /* A crossing (nostrc-8rtmi): the node's own dial to the peer is pending
     * when the peer's msg1 promotes the link inbound. That msg1 is IK-authentic
     * but replayable, so neither the promotion nor a replay of it ends the leg,
     * and nor does the link's first AEAD frame (only the leg's own msg2 settles
     * the tie-break, as upstream). A forged Disconnect ends nothing; the peer's
     * authenticated Disconnect ends the link and the leg with it. */
    hf_call(&f, dial_remote, NULL);
    free(hf_wire(&f, 1)); /* the node's msg1, never answered */
    hf_start(&f, 0xa1);
    fips_rekey_wire crossing = f.msg1;
    hf_send(&f, f.client, crossing.bytes, crossing.len);
    assert(f.before.legs == 1 && f.after.peers == 1 && f.after.legs == 1);
    hf_send(&f, f.client, crossing.bytes, crossing.len); /* replayed: answered from the held msg2 */
    assert(f.after.peers == 1 && f.after.legs == 1 && f.after.promoted == f.before.promoted);
    hf_finish(&f); free(hf_wire(&f, 2));
    hf_heartbeat(&f);
    hf_state crossed; hf_snapshot(&f, &crossed);
    assert(crossed.peers == 1 && crossed.frames_in == 1 && crossed.legs == 1);
    uint8_t bye[8], wire[128];
    fips_writer bw; fips_writer_init(&bw, bye, sizeof bye);
    assert(fips_fmp_disconnect_encode(&(fips_fmp_disconnect){FIPS_FMP_Shutdown}, &bw, NULL) == FIPS_OK);
    size_t wlen = seal_link(&f, f.live.theirs.value, bye, fips_writer_len(&bw), wire, sizeof wire);
    wire[wlen - 1] ^= 1; /* the tag no longer authenticates */
    hf_open(&f, f.client, wire, wlen);
    hf_state ended; hf_snapshot(&f, &ended);
    assert(ended.peers == 1 && ended.legs == 1 && ended.frames_in == crossed.frames_in);
    wlen = seal_link(&f, f.live.theirs.value, bye, fips_writer_len(&bw), wire, sizeof wire);
    hf_open(&f, f.client, wire, wlen);
    hf_snapshot(&f, &ended);
    assert(ended.peers == 0 && ended.legs == 0 && ended.indices == 0);
    puts("crossing: a pending dial survives an inbound promotion, its msg1 replayed, an AEAD frame and a forged Disconnect; "
         "the authenticated Disconnect ends link and leg");

    /* Epoch A established and carrying traffic. */
    hf_start(&f, 0xa1); stale_a = f.msg1;
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len); hf_finish(&f); hf_heartbeat(&f);
    hf_snapshot(&f, &live);
    assert(live.peers == 1 && live.promoted == crossed.promoted + 1 && live.frames_in == 1 && live.restart_pending == 0);

    /* Restart into B: eviction waits for B's first authenticated frame. */
    restart_confirmed(&f, &live, 0xb2);
    puts("H1 restart A->B: incumbent untouched until a frame authenticates under msg2 keys; no duplicate promotion");

    /* The captured epoch-A msg1 replayed against B. */
    replay_refused(&f, &live, &stale_a);
    traffic(&f, &live);
    puts("H1 replayed epoch-A msg1: B's peer/index/binding/endpoint/key/replay/send state byte-identical; traffic continues");

    /* Restart into C with two frames racing at the candidate index, then
     * alternate the two retired recordings. */
    hf_start(&f, 0xb2); stale_b = f.msg1; /* a second recording of epoch B, never answered */
    restart_confirmed_two_in_flight(&f, &live, 0xc3);
    for (int i = 0; i < 3; ++i) { replay_refused(&f, &live, &stale_a); replay_refused(&f, &live, &stale_b); }
    traffic(&f, &live);
    puts("H1 alternating A/B replays against C: refused without a DH, index or send");

    /* Saturate the memory with real expired candidates: 64 distinct stale msg1
     * each held once (msg2 answered, never confirmed) and released by deadline. */
    for (unsigned i = 0; i < FIPS_SETTLE_RETIRED_MAX; ++i) {
        hf_start(&f, (uint8_t)(0x10 + (i % 0x70))); /* fresh ephemeral and a non-live epoch each time */
        held(&f, &live, &f.msg1);
        free(hf_wire(&f, 2));
        hf_call(&f, expire, NULL);
        hf_state s; hf_snapshot(&f, &s);
        assert(s.restart_pending == 0 && s.indices == live.indices);
        incumbent_intact(&live, &s);
        traffic(&f, &live);
    }
    traffic(&f, &live);
    /* Forgotten by memory, A is held again but can never confirm. */
    size_t bound = live.indices; /* the live link's own index count, without a candidate */
    held(&f, &live, &stale_a);
    free(hf_wire(&f, 2));
    traffic(&f, &live);
    replay_refused(&f, &live, &stale_b); /* one candidate per peer while held */
    uint32_t index = 0; hf_call(&f, candidate_index, &index);
    frame_at(&f, f.client, index); /* forged frame at the candidate index: wrong keys */
    hf_state s; hf_snapshot(&f, &s);
    assert(s.restart_pending == 1 && s.promoted == live.promoted && s.restarts == live.restarts);
    incumbent_intact(&live, &s);
    traffic(&f, &live);
    hf_call(&f, expire, NULL); hf_snapshot(&f, &s);
    assert(s.restart_pending == 0 && s.indices == bound);
    incumbent_intact(&live, &s);
    live = s;
    replay_refused(&f, &live, &stale_a); /* expired candidate remembered */
    puts("H1 after history saturation: A held once, forged frame refused, second msg1 waits, hold expires, A refused again; C intact throughout");

    /* The tombstone is a bounded cooldown: afterwards A is challenged afresh,
     * still never promoted, and remembered again when that hold lapses. */
    hf_call(&f, cooldown_lapsed, NULL);
    held(&f, &live, &stale_a);
    free(hf_wire(&f, 2));
    hf_call(&f, expire, NULL); hf_snapshot(&f, &s);
    assert(s.restart_pending == 0 && s.indices == bound);
    incumbent_intact(&live, &s);
    live = s;
    replay_refused(&f, &live, &stale_a);
    puts("H1 expired-candidate memory is a cooldown: re-challenged once it lapses, never promoted");

    /* Legitimate restart still promotes after all of the above, here with the
     * confirming frame arriving from another endpoint: authenticated first, the
     * address then judged by the ordinary link policy rather than refused. */
    restart_answered(&f, &live, 0xd4);
    frame_at(&f, f.alternate, f.live.theirs.value);
    confirmed(&f, &live, 1);
    assert(fips_transport_addr_equal(&live.info.addr, fipsd_loopback_transport_address(f.client)) ||
        fips_transport_addr_equal(&live.info.addr, fipsd_loopback_transport_address(f.alternate)));
    hf_heartbeat(&f); hf_snapshot(&f, &live); /* settle the endpoint under the ordinary policy */
    assert(live.peers == 1 && live.frames_in == 2);
    puts("H1 legitimate restart C->D promotes on a confirmation from another endpoint");

    /* A1 x H1: allow at msg1, deny before the confirming frame. */
    const char *tmp = fipsd_test_tmpdir(NULL);
    char path[4096]; snprintf(path, sizeof path, "%s/restart.deny", tmp);
    hf_policy(&f, false, path);
    fips_rekey_completed keep = f.live; /* D's keys */
    hf_start(&f, 0xe5);
    held(&f, &live, &f.msg1);
    hf_policy(&f, true, path);
    hf_finish(&f); hf_heartbeat(&f); /* E's confirmation under a now-denied identity */
    hf_snapshot(&f, &s);
    assert(s.restart_pending == 0 && s.indices == live.indices);
    incumbent_intact(&live, &s);
    hf_policy(&f, false, path);
    f.live = keep;
    traffic(&f, &live);
    puts("H1 deny reload between msg1 and confirmation: candidate dropped, D intact, traffic continues");

    /* Teardown now has to return the established and staged owners without
     * ever publishing the candidate's binding. hf_destroy checks the census
     * after the production dispatcher drains. */
    hf_start(&f, 0xf6);
    held(&f, &live, &f.msg1);
    free(hf_wire(&f, 2));
    hf_destroy(&f);
    same_epoch_replacement();
    same_epoch_redial(true, false);
    same_epoch_redial(false, false);
    same_epoch_redial(false, true);
    crossed_restart_proof();
    outbound_deadline();
    link_dead_removal();
    h1_through_the_core();
    return 0;
}
