#ifndef FIPS_PROTO_SETTLE_TABLE_H
#define FIPS_PROTO_SETTLE_TABLE_H
#include <fips/proto/settle/output.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct fips_settle_held {
    bool active, heard, has_last, has_setup, has_sending;
    fips_node_addr peer;
    uint64_t link;
    uint8_t epoch[8], setup[32];
    fips_settle_pair current, sending;
    fips_instant installed, last;
    /* Upstream's per-identity crossed/moved/adopted maps, which only a held
     * peer has entries in: the pending redial leg its peering crossed; the
     * own dial it was moved onto and until when a leg answered still counts
     * as crossing it; the held link whose session is an adopted redial of the
     * peer's. They survive a re-seat of the same peer, and go with it. */
    bool has_crossed, has_moved, has_adopted;
    uint64_t crossed, moved, adopted;
    fips_instant moved_until;
} fips_settle_held;
/* Table-owned records, private-by-contract. A metadata slot is keyed by link,
 * not by the physical slot where its leg happened to be placed. */
typedef struct fips_settle_meta {
    bool active, asked, answered, connecting, redial, pending_redial;
    bool replaces, sent, has_cap, has_held, restart;
    /* C-local: a restart-style leg staged by FIPS_SETTLE_IN_STAGE_REPLACE;
     * its proof swaps it in with cause Replacement, not Restart. */
    bool staged_replace;
    fips_node_addr peer;
    uint64_t link, held;
    uint32_t cap;
    uint8_t ephemeral[32], epoch[8], msg1[FIPS_SETTLE_MESSAGE_CAPACITY];
    size_t msg1_len;
    fips_instant armed;
} fips_settle_meta;
typedef struct fips_settle_table_storage {
    fips_settle_link *links;
    fips_settle_path *paths;
    fips_settle_leg *legs;
    fips_settle_meta *meta;
    fips_settle_held *held;
    fips_settle_memory *memory;
    fips_settle_output *outputs;
    fips_settle_pair *closes;
    size_t capacity, paths_per_link, gate_capacity, output_capacity, close_capacity;
} fips_settle_table_storage;
typedef struct fips_settle_table_state {
    fips_settle_table_storage storage;
    fips_settle_links links;
    fips_settle_legs legs;
    fips_settle_gates gates;
    size_t output_count, close_count;
} fips_settle_table_state;
typedef struct fips_settle_table {
    fips_node_addr me;
    fips_settle_params params;
    fips_settle_table_state states[2];
    unsigned active;
    /* A staged plan (fips_settle_table_stage) awaiting commit or abort: the
     * inactive arena holds it, and the input lease it would consume. */
    bool staged;
    fips_rekey_index_lease *staged_owner, staged_lease;
} fips_settle_table;
typedef struct fips_settle_outputs {
    fips_settle_output *items;
    size_t count;
    const fips_settle_pair *closes;
    size_t close_count;
} fips_settle_outputs;
/* Two disjoint caller-owned arenas implement a transaction: the inactive arena
 * is a disposable checkpoint, NOT another owner. No allocation, clock reads,
 * callbacks or global state. Both arenas have identical capacities; arrays
 * must cover those capacities (paths: capacity * paths_per_link). A zero-sized
 * array permits NULL. No storage, input or external output may alias.
 *
 * All successful mutations invalidate borrowed views and replace the output
 * list. A failure preserves the live state, live outputs and input lease.
 * Scratch/checkpoint contents are unspecified. Consume every Install/Free
 * lease before another mutation, or it is refused with FIPS_ERR_RANGE.
 * Drain the table before reinitializing it; do not copy/mutate owning state. */
FIPS_CORE_API fips_status fips_settle_table_init(fips_settle_table *t, fips_node_addr me,
    const fips_settle_params *p, const fips_settle_table_storage storage[2]);
FIPS_CORE_API fips_settle_outputs fips_settle_table_outputs(fips_settle_table *t);
FIPS_CORE_API const fips_settle_held *fips_settle_table_held(const fips_settle_table *t,
    const fips_node_addr *peer);
FIPS_CORE_API const fips_settle_links *fips_settle_table_links(const fips_settle_table *t);
FIPS_CORE_API const fips_settle_legs *fips_settle_table_legs(const fips_settle_table *t);
FIPS_CORE_API const fips_settle_gates *fips_settle_table_gates(const fips_settle_table *t);
FIPS_CORE_API bool fips_settle_table_redialing(const fips_settle_table *t,
    const fips_node_addr *peer, uint64_t *link);
FIPS_CORE_API bool fips_settle_table_next_wake(const fips_settle_table *t, fips_instant *out);
/* Diagnostic writers preserve the existing output list. */
FIPS_CORE_API bool fips_settle_table_count_refused(fips_settle_table *t,
    const fips_node_addr *peer, uint32_t *out);
FIPS_CORE_API uint32_t fips_settle_table_take_refused(fips_settle_table *t,
    const fips_node_addr *peer);
/* Incumbent retention (the node executor's contract; tests/test_settle_contract.c).
 * A held peer's changed-epoch Msg1, a Redial and a StageReplace never remove
 * the incumbent at Ask, Hello or Sent: the candidate is a leg beside it, and
 * held() keeps returning the incumbent link. Only the candidate's LegHeard
 * (fresh AEAD proof under its answer, after the shell's ACL recheck) emits
 * Remove(incumbent, Restart|Replacement), Install(candidate, Fresh, its lease)
 * and Reset(Replace) in one plan.
 * Abandon (at the ask), Unsendable (after the answer) and the handshake
 * deadline retire only the candidate and Free only its lease; LegHeard for a
 * retired leg is a no-op. Replace (upstream parity) removes the incumbent
 * before its Ask; a host that requires proof stages it (below), sees the
 * Remove in the plan, aborts, and steps StageReplace instead. Every step
 * publishes its outputs once, atomically; a failed step changes nothing. */
FIPS_CORE_API fips_status fips_settle_table_step(fips_settle_table *t,
    const fips_settle_input *input, fips_instant now);
/* Staged plans (C-local executor extension; upstream has none).
 *
 * stage runs `input` exactly as step would, into the inactive arena, and
 * stops before publishing: the live table, its outputs (and their bytes and
 * owners) and the input lease are untouched, and the host still owns that
 * lease. The plan is read through staged_outputs/staged_held; its owners
 * (Install/Free leases) are NOT the host's until commit and must not be
 * released or moved before it. commit publishes the plan once: the staged
 * outputs become the live outputs, and a consumed input lease is moved
 * (zeroed in the host's object, which must stay valid until commit or
 * abort). abort discards the plan, leaving everything as before stage.
 * As for step, the live outputs' Install/Free leases must be consumed first.
 * stage fails transactionally as step does and then leaves nothing staged.
 * While a plan is staged every other mutation (step, stage, poll, close,
 * reap_leg, the shell adapters, the test hooks and the diagnostic writers,
 * which then return false/0) is refused with FIPS_ERR_RANGE; reads see the
 * live table. commit/abort with nothing staged return FIPS_ERR_RANGE. */
FIPS_CORE_API fips_status fips_settle_table_stage(fips_settle_table *t,
    const fips_settle_input *input, fips_instant now);
FIPS_CORE_API fips_settle_outputs fips_settle_table_staged_outputs(const fips_settle_table *t);
FIPS_CORE_API const fips_settle_held *fips_settle_table_staged_held(const fips_settle_table *t,
    const fips_node_addr *peer);
FIPS_CORE_API fips_status fips_settle_table_commit(fips_settle_table *t);
FIPS_CORE_API fips_status fips_settle_table_abort(fips_settle_table *t);
FIPS_CORE_API fips_status fips_settle_table_poll(fips_settle_table *t, fips_instant now);
FIPS_CORE_API fips_status fips_settle_table_reap_leg(fips_settle_table *t,
    uint64_t link, fips_instant now);
FIPS_CORE_API fips_status fips_settle_table_close(fips_settle_table *t, fips_instant now);
/* Shell adapters for links/legs whose lifetime is managed outside step. */
FIPS_CORE_API fips_status fips_settle_table_open_link(fips_settle_table *t,
    const fips_settle_pair *setup, fips_link_direction direction, uint64_t *link);
FIPS_CORE_API fips_status fips_settle_table_drop_leg(fips_settle_table *t,
    uint64_t link, bool *found, fips_rekey_index_lease *lease);
#ifdef FIPS_TEST_HOOKS
/* Upstream's Ops::hold_answer / Ops::move_answer, which only a handshake flow
 * reaches (none in C does): take the responder leg on `link` with its answer
 * and keep `peer` on its held link with that session, or move `peer` onto the
 * leg's link. A peer not held frees the lease. FIPS_ERR_RANGE with no leg. */
FIPS_CORE_API fips_status fips_settle_table_hold_answer(fips_settle_table *t, fips_node_addr peer,
    uint64_t link, const fips_settle_pair *pair, const uint8_t epoch[8], const uint8_t ephemeral[32], fips_instant now);
FIPS_CORE_API fips_status fips_settle_table_move_answer(fips_settle_table *t, fips_node_addr peer,
    uint64_t link, const fips_settle_pair *pair, const uint8_t epoch[8], const uint8_t ephemeral[32], fips_instant now);
#endif
/* Stops holding `peer` (the link record stays for the shell). Upstream keeps
 * the peer's crossed/moved/adopted entries past it; C drops them with it. */
FIPS_CORE_API fips_status fips_settle_table_unadopt(fips_settle_table *t,
    const fips_node_addr *peer, bool *found, fips_settle_held *out);
#ifdef __cplusplus
}
#endif
#endif
