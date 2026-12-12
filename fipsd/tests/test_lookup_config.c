#include "node/handlers/internal.h"
#include "fakes/host.h"
#include <assert.h>

static void exercise(const char *yaml, uint64_t expiry, uint64_t base, uint64_t cap)
{
    fipsd_config *cfg = fipsd_config_parse(yaml, strlen(yaml), NULL);
    assert(cfg);
    GoSwap *configs = go_swap_create(cfg, fipsd_config_free);
    assert(configs);
    fipsd_node *node = fipsd_node_create(configs, NULL);
    assert(node);
    handlers *h = calloc(1, sizeof *h);
    assert(h);
    fipsd_node_handlers_config_default(&h->cfg);
    h->cfg.session_capacity = 4;
    h->ctx = fipsd_node_get_context(node);
    fips_lookup_backoff_entry backoff[4];
    fips_pending_lookup pending[4];
    fips_recent_request recent[FIPS_MIN_RECENT_PER_PEER * 2];
    fips_lookup_forward_entry forward[FIPS_MIN_RECENT_PER_PEER];
    h->backoff_entries = backoff; h->pending_lookups = pending;
    h->recent = recent; h->forward_entries = forward;
    fips_test_clock clock = {0};
    h->clock = fips_test_clock_adapter(&clock);
    h->origin = hs_now(h);
    assert(hs_lookup_init(h));
    assert(h->cfg.lookup_recent_expiry_ms == expiry);
    fips_lookup_backoff *b = &h->lookup.backoff;
    assert(b->base_ms == base && b->max_ms == cap);
    fips_node_addr target = {{2}}, from = {{3}};
    fips_lookup_backoff_record_failure(b, &target, hs_now_ms(h));
    assert(fips_lookup_backoff_failure_count(b, &target) == (base && cap ? 1u : 0u));
    if (base && cap) {
        uint64_t delay = base < cap ? base : cap;
        assert(fips_lookup_backoff_is_suppressed(b, &target, delay - 1));
        assert(!fips_lookup_backoff_is_suppressed(b, &target, delay));
    }
    assert(fips_lookup_record_recent(&h->lookup, 42, from, target, hs_now_ms(h)) == FIPS_OK);
    if (expiry != UINT64_MAX) {
        clock.millis = expiry;
        hs_lookup_tick(h, hs_now(h));
        assert(fips_lookup_recent(&h->lookup, 42));
        ++clock.millis;
        hs_lookup_tick(h, hs_now(h));
        assert(!fips_lookup_recent(&h->lookup, 42));
    }
    free(h);
    fipsd_node_destroy(node);
    go_swap_free(configs);
}

int main(void)
{
    exercise("{}", 10000, 0, 0);
    exercise("node: {lookup: {recent_expiry_secs: 2, backoff_base_secs: 4, backoff_max_secs: 3}}", 2000, 4000, 3000);
    exercise("node: {lookup: {recent_expiry_secs: 0, backoff_base_secs: 4}}", 0, 4000, 0);
    exercise("node: {lookup: {recent_expiry_secs: 18446744073709551615, backoff_base_secs: 18446744073709551615, backoff_max_secs: 18446744073709551615}}",
        UINT64_MAX, UINT64_MAX, UINT64_MAX);
    return 0;
}
