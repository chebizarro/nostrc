#include "handshake_fixture.h"
#include "node/settle/table.h"

typedef struct census {
    handlers *h;
    fips_instant now;
    fips_settle_input *input;
    fips_settle_output_kind order[16];
    size_t count;
    uint64_t ask, opened;
    fips_rekey_index_lease installed;
    bool refuse, observed_stage, recurse;
} census;

static bool prepare(void *ctx, const fips_settle_table *t, hs_settle_plan out)
{
    census *c = ctx;
    assert(t == hs_settle_view(c->h));
    assert(out.items == fips_settle_table_staged_outputs(t).items);
    c->observed_stage = true;
    return !c->refuse;
}
static void apply(void *ctx, const fips_settle_output *o, fips_rekey_index_lease *lease)
{
    census *c = ctx;
    assert(c->count < sizeof(c->order) / sizeof(c->order[0]));
    c->order[c->count++] = o->kind;
    if (o->kind == FIPS_SETTLE_OUT_ASK) c->ask = o->link;
    if (o->kind == FIPS_SETTLE_OUT_OPENED) c->opened = o->link;
    if (o->kind == FIPS_SETTLE_OUT_INSTALL) {
        assert(!c->installed.live && lease && lease->live);
        c->installed = *lease;
        *lease = (fips_rekey_index_lease){0};
    }
    if (o->kind == FIPS_SETTLE_OUT_REMOVE) {
        uint32_t index;
        assert(fips_rekey_index_lease_release(&c->installed, &index));
        assert(fips_index_allocator_free(&c->h->indices, (fips_session_index){index}) == FIPS_INDEX_OK);
    }
    if (c->recurse) {
        const hs_settle_effects fx = {c, prepare, apply};
        assert(hs_settle_run(c->h, c->input, c->now, NULL, &fx) == HS_SETTLE_REFUSED);
    }
}

static fips_settle_pair endpoint(unsigned transport, uint8_t address)
{
    fips_settle_pair p = {.transport = {transport}};
    assert(fips_transport_addr_new(&address, 1, &p.addr) == FIPS_OK);
    return p;
}

static fips_rekey_index_lease index_for(handlers *h)
{
    fips_rekey_index_lease lease = {0};
    fips_rekey_env env;
    hs_env(h, &env, 1);
    assert(fips_rekey_allocate(env.indices, &lease));
    return lease;
}

static void exercise(handshake_fixture *f, void *arg)
{
    (void)arg;
    handlers *h = f->h;
    fips_settle_pair incumbent = endpoint(1, 1), candidate = endpoint(2, 1);
    fips_node_addr remote = f->remote.node_addr;
    uint8_t msg1 = 1, msg2 = 2;
    fips_rekey_index_lease lease = index_for(h);
    const uint32_t original_index = lease.index;
    fips_settle_input in = {.kind = FIPS_SETTLE_IN_DIAL, .data.dial = {
        .peer = remote, .to = incumbent, .msg1 = {&msg1, 1}, .lease = &lease}};
    census c = {.h = h, .now = hs_now(h), .input = &in, .refuse = true};
    const hs_settle_effects effects = {&c, prepare, apply};
    assert(hs_settle_run(h, &in, c.now, NULL, &effects) == HS_SETTLE_REFUSED);
    assert(c.observed_stage && !c.count && lease.live && lease.index == original_index);
    assert(!hs_settle_uses(h, &incumbent, UINT64_MAX));
    c.refuse = false;
    c.recurse = true;
    assert(hs_settle_run(h, &in, c.now, NULL, &effects) == HS_SETTLE_APPLIED);
    c.recurse = false;
    assert(!lease.live && c.count == 1 && c.order[0] == FIPS_SETTLE_OUT_OPENED);
    const uint64_t held_link = c.opened;
    assert(hs_settle_uses(h, &incumbent, UINT64_MAX) && !hs_settle_uses(h, &incumbent, held_link));
    in = (fips_settle_input){.kind = FIPS_SETTLE_IN_MSG2,
        .data.msg2 = {.link = held_link, .from = incumbent, .epoch = {1}}};
    assert(hs_settle_run(h, &in, c.now, NULL, &effects) == HS_SETTLE_APPLIED);
    assert(c.installed.live && c.installed.index == original_index);

    const fips_settle_table *table = hs_settle_view(h);
    fips_settle_read read = {.peer = remote, .from = candidate, .bytes = {&msg1, 1},
                            .epoch = {1}, .ephemeral = {2}};
    c.now = fips_deadline(c.now, fips_duration_from_millis(120000));
    in = (fips_settle_input){.kind = FIPS_SETTLE_IN_REPLACE, .data.read = read};
    /* Old remove-before-Ask policy is still available in the core. The host
     * refuses that entire batch before either the removal or Ask can run. */
    c.count = 0;
    c.observed_stage = false;
    assert(hs_settle_run(h, &in, c.now, NULL, &effects) == HS_SETTLE_REFUSED);
    assert(c.count == 0 && !c.observed_stage && c.installed.index == original_index);
    assert(fips_settle_table_held(table, &remote)->link == held_link);

    in.kind = FIPS_SETTLE_IN_STAGE_REPLACE;
    assert(hs_settle_run(h, &in, c.now, &remote, &effects) == HS_SETTLE_APPLIED);
    assert(c.count == 1 && c.order[0] == FIPS_SETTLE_OUT_ASK);
    const uint64_t candidate_link = c.ask;
    assert(candidate_link != held_link && hs_settle_uses(h, &candidate, UINT64_MAX));
    fips_rekey_index_lease answer = index_for(h);
    const uint32_t answer_index = answer.index;
    in = (fips_settle_input){.kind = FIPS_SETTLE_IN_HELLO,
        .data.hello = {.link = candidate_link, .msg2 = {&msg2, 1}, .lease = &answer}};
    c.refuse = true;
    size_t previous = c.count;
    assert(hs_settle_run(h, &in, c.now, &remote, &effects) == HS_SETTLE_REFUSED);
    assert(c.count == previous && answer.live && answer.index == answer_index);
    c.refuse = false;
    assert(hs_settle_run(h, &in, c.now, &remote, &effects) == HS_SETTLE_APPLIED);
    assert(!answer.live && c.order[previous] == FIPS_SETTLE_OUT_ANSWER);
    in = (fips_settle_input){.kind = FIPS_SETTLE_IN_SENT, .data.link = candidate_link};
    assert(hs_settle_run(h, &in, c.now, &remote, &effects) == HS_SETTLE_APPLIED);
    assert(fips_settle_table_held(table, &remote)->link == held_link);
    assert(c.installed.index == original_index);

    in = (fips_settle_input){.kind = FIPS_SETTLE_IN_LEG_HEARD,
        .data.leg_heard = {.link = candidate_link, .from = candidate}};
    c.count = 0;
    assert(hs_settle_run(h, &in, c.now, NULL, &effects) == HS_SETTLE_APPLIED);
    size_t removed = SIZE_MAX, installed = SIZE_MAX, reset = SIZE_MAX;
    for (size_t i = 0; i < c.count; ++i) {
        if (c.order[i] == FIPS_SETTLE_OUT_REMOVE) removed = i;
        if (c.order[i] == FIPS_SETTLE_OUT_INSTALL) installed = i;
        if (c.order[i] == FIPS_SETTLE_OUT_RESET) reset = i;
    }
    assert(removed < installed && installed < reset && reset < c.count);
    assert(c.installed.live && c.installed.index == answer_index);
    assert(fips_settle_table_held(table, &remote)->link == candidate_link);
    assert(!hs_settle_uses(h, &incumbent, UINT64_MAX) && hs_settle_uses(h, &candidate, UINT64_MAX));
    assert(hs_settle_close(h, c.now, &effects) == HS_SETTLE_APPLIED);
    assert(!c.installed.live && !hs_settle_uses(h, &candidate, UINT64_MAX));
    assert(fips_index_allocator_count(&h->indices) == 0);

    /* Two connecting legs can name one pair. Retiring the first must not
     * make that pair unused while the second still owns it. */
    fips_node_addr other = {{9}};
    in = (fips_settle_input){.kind = FIPS_SETTLE_IN_CONNECTING,
        .data.connecting = {.peer = remote, .to = candidate}};
    assert(hs_settle_run(h, &in, c.now, NULL, &effects) == HS_SETTLE_APPLIED);
    uint64_t first = c.opened;
    in.data.connecting.peer = other;
    assert(hs_settle_run(h, &in, c.now, NULL, &effects) == HS_SETTLE_APPLIED);
    const uint64_t last = c.opened;
    assert(first != last);
    in = (fips_settle_input){.kind = FIPS_SETTLE_IN_CONNECT_FAILED, .data.link = first};
    assert(hs_settle_run(h, &in, c.now, NULL, &effects) == HS_SETTLE_APPLIED);
    assert(hs_settle_uses(h, &candidate, UINT64_MAX));
    assert(!hs_settle_uses(h, &candidate, last));

    /* Leave the last dial's lease in the table; hf_destroy observes that the
     * actual node detach returns it before handler storage is destroyed. */
    lease = index_for(h);
    in = (fips_settle_input){.kind = FIPS_SETTLE_IN_DIAL, .data.dial = {
        .peer = other, .to = candidate, .msg1 = {&msg1, 1}, .has_link = true,
        .link = last, .lease = &lease}};
    assert(hs_settle_run(h, &in, c.now, NULL, &effects) == HS_SETTLE_APPLIED);
    assert(!lease.live && fips_index_allocator_count(&h->indices) == 1);
}

int main(void)
{
    handshake_fixture f;
    hf_init(&f);
    hf_call(&f, exercise, NULL);
    hf_destroy(&f);
    return 0;
}
