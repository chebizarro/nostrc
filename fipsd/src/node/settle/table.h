#ifndef FIPSD_NODE_SETTLE_TABLE_H
#define FIPSD_NODE_SETTLE_TABLE_H
#include <fips/proto/settle/table.h>

typedef struct fipsd_node_handlers handlers;
typedef struct hs_settlement hs_settlement;

/* Dispatcher only. The host validates/reserves everything needed for this
 * batch in prepare, without publishing effects. On false it must unwind
 * its own reservations; the runner aborts the core transaction.
 * The handler consumes Install's lease or returns it before returning. It
 * must defer input feedback (including send results) until the batch ends.
 * Free and connection closes are handled by the runner in output order. */
typedef struct hs_settle_plan {
    const fips_settle_output *items;
    size_t count;
    const fips_settle_pair *closes;
    size_t close_count;
} hs_settle_plan;

typedef struct hs_settle_effects {
    void *ctx;
    bool (*prepare)(void *, const fips_settle_table *, hs_settle_plan);
    void (*apply)(void *, const fips_settle_output *, fips_rekey_index_lease *);
} hs_settle_effects;

typedef enum hs_settle_result {
    HS_SETTLE_APPLIED,
    HS_SETTLE_REFUSED,  /* Nothing committed; caller still owns its inputs. */
    HS_SETTLE_BROKEN    /* Committed but an effect broke the lease contract. Fatal to the dispatcher. */
} hs_settle_result;

/* Msg1 inputs protect their named incumbent automatically. For Hello and
 * Sent on a candidate leg, pass its incumbent as protect. */
hs_settle_result hs_settle_run(handlers *, const fips_settle_input *, fips_instant,
    const fips_node_addr *protect, const hs_settle_effects *);
const fips_settle_table *hs_settle_view(const handlers *);
/* A rate-limit hint, never authentication: only a currently held,
 * attributed path may name the expected peer. */
bool hs_settle_expected(const handlers *, const fips_settle_pair *, fips_node_addr *);
bool hs_settle_on_link(const handlers *, const fips_settle_pair *, uint64_t link);
bool hs_settle_uses(const handlers *, const fips_settle_pair *, uint64_t except);
hs_settle_result hs_settle_poll(handlers *, fips_instant, const hs_settle_effects *);
hs_settle_result hs_settle_reap(handlers *, uint64_t link, fips_instant, const hs_settle_effects *);
hs_settle_result hs_settle_close(handlers *, fips_instant, const hs_settle_effects *);
/* Drain leases at dispatcher detach after the host peers close. */
void hs_settle_detach(handlers *);
bool hs_settle_feedback(handlers *, const fips_settle_input *);
void hs_settle_heard(handlers *, const fips_node_addr *, fips_settle_pair, uint8_t kind, fips_instant);
void hs_settle_destroy(handlers *);

#endif
