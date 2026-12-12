#include "handshake_fixture.h"

static void tree_declaration(handlers *h, fips_node_addr peer, bool shared_root, uint64_t sequence)
{
    fips_tree_coordinate *c = calloc(1, sizeof *c); assert(c);
    c->len = shared_root ? 2 : 1;
    c->entries[0].node_addr = peer;
    if (shared_root) c->entries[1].node_addr = h->me;
    fips_parent_declaration d = fips_parent_declaration_new(peer, shared_root ? h->me : peer, sequence, 1);
    bool updated = false;
    assert(fips_tree_state_update_peer(h->tree, &d, c, &updated) == FIPS_OK && updated);
    free(c);
}

static void admission(handshake_fixture *f, void *arg)
{
    (void)arg;
    handlers *h = f->h;
    fips_session_table *table = &h->sessions;
    assert(table->capacity == 4 && table->count == 0);
    const fips_node_addr dest = f->remote.node_addr;
    /* Reserve both opening slots with initiator legs, no responder
     * candidates. The remaining total capacity must not admit a third. */
    for (size_t i = 0; i < table->capacity / 2; ++i) {
        fips_session_entry *e = &table->entries[i];
        e->occupied = true; e->peer.bytes[0] = (uint8_t)(i + 1);
        e->machine.live = true; e->machine.cycle.kind = FIPS_REKEY_Init;
        ++table->count;
    }
    size_t lookups = h->lookup.pending_len;
    uint64_t initiated = h->counters.lookup_req_initiated;
    assert(!hs_session_send(h, &dest, 4242, 4243, (const uint8_t *)"x", 1));
    assert(table->count == 2 && h->lookup.pending_len == lookups && h->counters.lookup_req_initiated == initiated);
    for (size_t i = 0; i < table->capacity; ++i) assert(!h->held[i].used);
    assert(fipsd_metrics_get(&h->metrics, FIPSD_METRIC_native_drop_not_admitted) == 1);
    assert(fipsd_metrics_get(&h->metrics, FIPSD_METRIC_session_half_open_full) == 1);
    bool refused = false;
    assert(!hs_session_open(h, &dest, &refused) && refused);
    assert(fipsd_metrics_get(&h->metrics, FIPSD_METRIC_session_half_open_full) == 2);

    for (size_t i = 2; i < table->capacity; ++i) {
        table->entries[i].occupied = true;
        table->entries[i].peer.bytes[0] = (uint8_t)(i + 1);
        ++table->count;
    }
    assert(!hs_session_open(h, &dest, &refused) && refused);
    assert(fipsd_metrics_get(&h->metrics, FIPSD_METRIC_session_table_full) == 1);
    assert(fipsd_metrics_get(&h->metrics, FIPSD_METRIC_session_half_open_full) == 2);

    /* Replacing an incumbent does not need a new total slot, but must
     * leave that incumbent alone if the opening reservation is unavailable. */
    fips_session_entry *incumbent = &table->entries[2];
    fips_node_addr dummy = incumbent->peer;
    incumbent->peer = dest; incumbent->machine.live = true; incumbent->machine.cur.present = true;
    assert(!hs_session_redial(h, &dest));
    assert(fips_session_table_by_peer(table, dest) == incumbent && incumbent->machine.cur.present);
    assert(fipsd_metrics_get(&h->metrics, FIPSD_METRIC_session_half_open_full) == 3);
    incumbent->peer = dummy; memset(&incumbent->machine, 0, sizeof incumbent->machine);

    tree_declaration(h, dest, true, 1);
    json_t *start = hs_probe_start(h, &f->remote);
    uint64_t id = (uint64_t)json_integer_value(json_object_get(json_object_get(start, "data"), "probe_id"));
    assert(id); json_decref(start);
    /* A poll after OpenSession supplies the dispatcher's refusal to the core. */
    json_t *poll = hs_probe_poll(h, id);
    const json_t *data = json_object_get(poll, "data");
    const json_t *session = json_object_get(json_object_get(data, "report"), "session");
    const char *detail = json_string_value(json_object_get(session, "detail"));
    assert(detail && strstr(detail, "session not admitted"));
    assert(!strcmp(json_string_value(json_object_get(data, "state")), "done"));
    json_decref(poll);
    assert(fipsd_metrics_get(&h->metrics, FIPSD_METRIC_session_table_full) == 2);

    tree_declaration(h, dest, false, 2);
    size_t distance = 0;
    assert(fips_tree_state_distance_to_peer(h->tree, dest, &distance) && distance == SIZE_MAX);
    /* Vacate the fixture records before actually starting XK on the live
     * peer. The real session owner must allocate a slot after pressure lifts. */
    fips_session_table_init(table, table->entries, table->capacity);
    assert(hs_session_open(h, &dest, &refused) && !refused);
    fips_session_entry *e = fips_session_table_by_peer(table, dest);
    assert(e && table->count == 1 && fips_rekey_get_view(&e->machine).cycle == FIPS_REKEY_Init);
    hs_publish(h, hs_now(h));
    fipsd_control_provider provider = fipsd_node_handlers_provider(h);
    GoRefPtr snap = provider.acquire(provider.user);
    const fipsd_control_snapshot *s = snap.ptr;
    assert(s && json_is_null(json_object_get(json_array_get(s->tree.peers, 0), "distance_to_us")));
    go_refptr_release(&snap);
}

int main(void)
{
    handshake_fixture f;
    hf_init(&f);
    hf_start(&f, 0x53);
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len);
    hf_finish(&f);
    hf_heartbeat(&f);
    hf_call(&f, admission, NULL);
    hf_destroy(&f);
    return 0;
}
