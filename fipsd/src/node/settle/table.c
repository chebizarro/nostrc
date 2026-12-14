#include "node/handlers/internal.h"
#include "node/settle/table.h"

struct hs_settlement {
    fips_settle_table table;
    fips_settle_table_storage storage[2];
    bool executing;
    hs_settle_scratch scratch;
};
/* Claim the settlement for one run: its effects own the scratch, fresh as
 * the zeroed plan each run's caller used to build, until it is done. */
static void enter(hs_settlement *s)
{
    s->executing = true;
    memset(&s->scratch, 0, sizeof s->scratch);
}
static void leave(hs_settlement *s) { s->executing = false; }
hs_settle_scratch *hs_settle_scratch_of(handlers *h)
{ return h->settlement && h->settlement->executing ? &h->settlement->scratch : NULL; }

static void destroy(hs_settlement *s)
{
    for (size_t i = 0; i < 2; ++i) {
        fips_settle_table_storage *a = &s->storage[i];
        free(a->links); free(a->paths); free(a->legs); free(a->meta);
        free(a->held); free(a->memory); free(a->outputs); free(a->closes);
    }
    free(s);
}

static hs_settlement *create(const handlers *h)
{
    size_t peers = h->cfg.peer_capacity;
    size_t pending = h->hs_limiter.max_pending;
    /* Held peers and outbound/connecting legs are independently bounded by
     * host slots. One inbound answer/ask per pending slot, plus an input
     * which can temporarily allocate before retiring an incumbent leg. */
    if (pending == SIZE_MAX || peers > (SIZE_MAX - pending - 1) / 2) return NULL;
    size_t links = peers * 2 + pending + 1;
    size_t path_slots = FIPS_PATH_MAX_PER_PEER;
    if (links > (SIZE_MAX - 1) / (path_slots + 2)) return NULL;
    hs_settlement *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    for (size_t i = 0; i < 2; ++i) {
        fips_settle_table_storage *a = &s->storage[i];
        a->capacity = a->gate_capacity = links;
        a->paths_per_link = path_slots;
        /* Drain: at most Free and Retire per leg, Remove and Retire per
         * held peer, and one aggregate Close. Extra room covers a single
         * step's fixed outputs (replacement, swap, reject, feedback). */
        a->output_capacity = links * 4 + 1;
        a->close_capacity = links * (path_slots + 2) + 1;
        a->links = calloc(links, sizeof(*a->links));
        a->paths = calloc(links * path_slots, sizeof(*a->paths));
        a->legs = calloc(links, sizeof(*a->legs));
        a->meta = calloc(links, sizeof(*a->meta));
        a->held = calloc(links, sizeof(*a->held));
        a->memory = calloc(links, sizeof(*a->memory));
        a->outputs = calloc(a->output_capacity, sizeof(*a->outputs));
        a->closes = calloc(a->close_capacity, sizeof(*a->closes));
        if (!a->links || !a->paths || !a->legs || !a->meta || !a->held ||
            !a->memory || !a->outputs || !a->closes) {
            destroy(s);
            return NULL;
        }
    }
    fips_settle_params p = fips_settle_params_default();
    p.handshake = fips_duration_from_millis(h->cfg.timing.handshake_timeout_ms);
    /* Upstream settle_params: only the operator-configurable values move;
     * first/retry and the gate constants stay the core's. */
    p.resend = fips_duration_from_millis(h->cfg.timing.retransmit_ms);
    p.resends = h->cfg.timing.max_resends;
    memcpy(&p.backoff, &h->cfg.timing.resend_backoff, sizeof(p.backoff));
    p.peers = peers;
    GoRefPtr config = fipsd_node_config(h->ctx);
    if (config.ptr) {
        uint64_t limit = fipsd_config_uint(fipsd_config_get(config.ptr, "node.limits.max_peers"));
        if (limit && limit < peers) p.peers = (size_t)limit;
    }
    go_refptr_release(&config);
    p.pending = pending;
    if (fips_settle_table_init(&s->table, h->me, &p, s->storage) != FIPS_OK) {
        destroy(s);
        return NULL;
    }
    return s;
}

const fips_settle_table *hs_settle_view(const handlers *h)
{ return h->settlement ? &h->settlement->table : NULL; }

bool hs_settle_expected(const handlers *h, const fips_settle_pair *pair, fips_node_addr *peer)
{
    const fips_settle_table *t = hs_settle_view(h);
    if (!t) return false;
    const fips_settle_links *links = fips_settle_table_links(t);
    fips_settle_placement p = fips_settle_place(links, pair, UINT64_MAX, NULL, NULL);
    if (!p.has_expected) return false;
    const fips_settle_held *held = fips_settle_table_held(t, &p.expected);
    if (!held || !fips_settle_place(links, pair, held->link, NULL, NULL).on_link) return false;
    *peer = p.expected;
    return true;
}

bool hs_settle_on_link(const handlers *h, const fips_settle_pair *pair, uint64_t link)
{
    const fips_settle_table *t = hs_settle_view(h);
    return t && fips_settle_place(fips_settle_table_links(t), pair, link, NULL, NULL).on_link;
}

bool hs_settle_uses(const handlers *h, const fips_settle_pair *pair, uint64_t except)
{
    const fips_settle_table *t = hs_settle_view(h);
    return t && fips_settle_link_in_use(fips_settle_table_links(t), pair, except);
}

void hs_settle_heard(handlers *h, const fips_node_addr *peer, fips_settle_pair from, uint8_t kind, fips_instant now)
{
    hs_settlement *s = h->settlement;
    if (!s || s->executing) return;
    fips_settle_input in = {.kind = FIPS_SETTLE_IN_HEARD, .data.heard = {*peer, from, kind}};
    /* HEARD is the core's output-free, no-checkpoint authenticated hot path. */
    if (fips_settle_table_step(&s->table, &in, now) != FIPS_OK)
        FIPSD_ERROR(HMOD, "settlement heard update refused");
}

static bool release(handlers *h, fips_rekey_index_lease *lease)
{
    uint32_t index;
    return fips_rekey_index_lease_release(lease, &index) &&
        fips_index_allocator_free(&h->indices, (fips_session_index){index}) == FIPS_INDEX_OK;
}

static void close_pair(handlers *h, const fips_settle_pair *pair, uint64_t except)
{
    if (hs_settle_uses(h, pair, except)) return;
    fipsd_transport *t = hs_transport(h, pair->transport);
    if (t && t->ops->close_connection) t->ops->close_connection(t, &pair->addr);
}

/* Initial unauthenticated candidate plans must not mutate an incumbent even
 * if the core sets out a remove followed by an ask. Check both the final
 * held record and effects: remove-and-reinstall-on-the-same-link is unsafe. */
static bool protected_plan(const fips_settle_table *t, const fips_node_addr *peer, fips_settle_outputs out)
{
    if (!peer) return true;
    const fips_settle_held *before = fips_settle_table_held(t, peer);
    if (!before) return true;
    const fips_settle_held *after = fips_settle_table_staged_held(t, peer);
    if (!after || after->link != before->link) return false;
    for (size_t i = 0; i < out.count; ++i) {
        const fips_settle_output *o = &out.items[i];
        if ((o->kind == FIPS_SETTLE_OUT_REMOVE || o->kind == FIPS_SETTLE_OUT_INSTALL ||
            o->kind == FIPS_SETTLE_OUT_RESET || o->kind == FIPS_SETTLE_OUT_SWAPPED) &&
            o->has_peer && !memcmp(o->peer.bytes, peer->bytes, sizeof(peer->bytes))) return false;
        if ((o->kind == FIPS_SETTLE_OUT_RETIRE || o->kind == FIPS_SETTLE_OUT_RELEASE) &&
            o->link == before->link) return false;
    }
    return true;
}

static bool range_ok(fips_settle_outputs out)
{
    for (size_t i = 0; i < out.count; ++i) {
        const fips_settle_output *o = &out.items[i];
        if (o->close_offset > out.close_count || o->close_count > out.close_count - o->close_offset ||
            o->length > sizeof(o->bytes)) return false;
    }
    return true;
}

static hs_settle_result execute(handlers *h, fips_settle_outputs out, const hs_settle_effects *effects)
{
    bool ok = true;
    for (size_t i = 0; i < out.count; ++i) {
        fips_settle_output *o = &out.items[i];
        if (o->kind == FIPS_SETTLE_OUT_FREE) {
            if (!release(h, &o->lease)) ok = false;
            continue;
        }
        if (o->kind != FIPS_SETTLE_OUT_CLOSE) effects->apply(effects->ctx, o, o->kind == FIPS_SETTLE_OUT_INSTALL ? &o->lease : NULL);
        if (o->lease.live) {
            /* An Install handler must take its lease. Refuse future use of
             * this batch as a success, but do not strand ownership. */
            (void)release(h, &o->lease);
            ok = false;
        }
        for (size_t j = 0; j < o->close_count; ++j) {
            const fips_settle_pair *p = &out.closes[o->close_offset + j];
            /* Close names no link. Release may refer to a surviving link,
             * whose other paths still count unless core released them. */
            /* Proof can land on a different address than the leg's setup.
             * Its final live send pair owns the carrier before the ordered
             * Install effect creates the host peer or Bundle. */
            bool installing_here = false;
            for (size_t k = i + 1; k < out.count; ++k) {
                const fips_settle_output *next = &out.items[k];
                if (next->kind == FIPS_SETTLE_OUT_INSTALL && fips_settle_pair_equal(p, &next->pair)) {
                    const fips_settle_held *held = fips_settle_table_held(hs_settle_view(h), &next->peer);
                    if (held && held->link == next->link) { installing_here = true; break; }
                }
            }
            if (!installing_here) close_pair(h, p, UINT64_MAX);
        }
    }
    return ok ? HS_SETTLE_APPLIED : HS_SETTLE_BROKEN;
}

hs_settle_result hs_settle_run(handlers *h, const fips_settle_input *in, fips_instant now,
    const fips_node_addr *protect, const hs_settle_effects *effects)
{
    if (!effects || !effects->prepare || !effects->apply) return HS_SETTLE_REFUSED;
    if (!h->settlement) h->settlement = create(h);
    if (!h->settlement || h->settlement->executing) return HS_SETTLE_REFUSED;
    hs_settlement *s = h->settlement;
    enter(s);
    /* All msg1 variants are unproven even when the caller forgets to
     * supply a guard. HELLO/SENT use the caller's owning peer association. */
    const fips_node_addr *msg1_peer = NULL;
    switch (in->kind) {
    case FIPS_SETTLE_IN_MSG1: msg1_peer = &in->data.msg1.read.peer; break;
    case FIPS_SETTLE_IN_REPLACE:
    case FIPS_SETTLE_IN_STAGE_REPLACE:
    case FIPS_SETTLE_IN_REDIAL: msg1_peer = &in->data.read.peer; break;
    default: break;
    }
    hs_settle_result status = HS_SETTLE_REFUSED;
    if (fips_settle_table_stage(&s->table, in, now) == FIPS_OK) {
        fips_settle_outputs plan = fips_settle_table_staged_outputs(&s->table);
        hs_settle_plan view = {plan.items, plan.count, plan.closes, plan.close_count};
        if (!range_ok(plan) || !protected_plan(&s->table, msg1_peer, plan) ||
            (protect != msg1_peer && !protected_plan(&s->table, protect, plan)) ||
            !effects->prepare(effects->ctx, &s->table, view)) {
            (void)fips_settle_table_abort(&s->table);
        } else if (fips_settle_table_commit(&s->table) == FIPS_OK) {
            status = execute(h, fips_settle_table_outputs(&s->table), effects);
            switch (in->kind) {
            case FIPS_SETTLE_IN_DIAL: case FIPS_SETTLE_IN_PUNCHED: case FIPS_SETTLE_IN_HELLO:
            case FIPS_SETTLE_IN_SENT: case FIPS_SETTLE_IN_SEND_FAILED:
                hs_timers_invalidate(h);
                break;
            default: break;
            }
        } else {
            status = HS_SETTLE_BROKEN;
        }
    }
    leave(s);
    return status;
}

hs_settle_result hs_settle_poll(handlers *h, fips_instant now, const hs_settle_effects *effects)
{
    hs_settlement *s = h->settlement;
    if (!s || s->executing || !effects || !effects->apply) return HS_SETTLE_REFUSED;
    enter(s);
    hs_settle_result status = HS_SETTLE_REFUSED;
    if (fips_settle_table_poll(&s->table, now) == FIPS_OK)
        status = execute(h, fips_settle_table_outputs(&s->table), effects);
    leave(s);
    return status;
}

hs_settle_result hs_settle_reap(handlers *h, uint64_t link, fips_instant now, const hs_settle_effects *effects)
{
    hs_settlement *s = h->settlement;
    if (!s || s->executing || !effects || !effects->apply) return HS_SETTLE_REFUSED;
    enter(s);
    hs_settle_result status = HS_SETTLE_REFUSED;
    /* The core commits expiry itself. Only terminal Free/Retire effects
     * follow, with no fallible allocation or new key/budget installation. */
    if (fips_settle_table_reap_leg(&s->table, link, now) == FIPS_OK)
        status = execute(h, fips_settle_table_outputs(&s->table), effects);
    leave(s);
    return status;
}

hs_settle_result hs_settle_close(handlers *h, fips_instant now, const hs_settle_effects *effects)
{
    hs_settlement *s = h->settlement;
    if (!s) return HS_SETTLE_APPLIED;
    if (s->executing || !effects || !effects->apply) return HS_SETTLE_REFUSED;
    enter(s);
    hs_settle_result status = HS_SETTLE_REFUSED;
    if (fips_settle_table_close(&s->table, now) == FIPS_OK)
        status = execute(h, fips_settle_table_outputs(&s->table), effects);
    leave(s);
    return status;
}

/* Legacy host peers are already gone at detach. Drain any leases still in
 * unpromoted table legs before destroying the allocator's storage. */
static void detached_effect(void *ctx, const fips_settle_output *o, fips_rekey_index_lease *lease)
{ (void)ctx; (void)o; (void)lease; }

void hs_settle_detach(handlers *h)
{
    if (!h->settlement) return;
    const hs_settle_effects effects = {.apply = detached_effect};
    if (hs_settle_close(h, hs_now(h), &effects) != HS_SETTLE_APPLIED)
        FIPSD_ERROR(HMOD, "settlement drain refused");
}

void hs_settle_destroy(handlers *h)
{
    if (!h->settlement) return;
    destroy(h->settlement);
    h->settlement = NULL;
}
