#ifndef FIPS_TEST_SETTLE_BESIDE_H
#define FIPS_TEST_SETTLE_BESIDE_H
/* Upstream tests/gates.rs `Beside`: production gates run beside the
 * independent model judge. Each msg1 the model classes as rule 1, 2 or 3.3,
 * and each restart found at a msg2, asks the gate the same source; the
 * refusal and the dampener's stamp while it still counts must agree. Shared
 * by the differential replay and the explorer. Returns NULL on agreement,
 * else what disagreed. */
#include <fips/proto/settle/gates.h>
#include <fips/proto/settle/model/judge.h>
#include "host.h"
#include <string.h>
typedef struct fips_test_settle_beside {
    fips_settle_gates gates;
    fips_settle_memory memory;
    bool has_held;
    fips_settle_liveness held;
} fips_test_settle_beside;
static inline void fips_test_settle_beside_init(fips_test_settle_beside *b)
{
    memset(b,0,sizeof(*b)); if (fips_settle_gates_init(&b->gates,&b->memory,1)!=FIPS_OK) abort();
}
/* Valid after fips_test_settle_beside_init; the gate slot pointer is fixed
 * up so the value can be copied (the explorer snapshots it). */
static inline void fips_test_settle_beside_copy(fips_test_settle_beside *to, const fips_test_settle_beside *from)
{ *to=*from; to->gates.slots=&to->memory; }
/* Returned when either side refuses outside the other's vocabulary: the gate
 * by replay, silence, redial memory, loop or bar; the model by its slot,
 * loop or bar rule. Upstream's gate histories reach none; the explorer
 * prunes a history there instead of failing. */
static const char fips_test_settle_beside_outside[]="the gate refused with a refusal the model has no name for";
#define BESIDE_CHECK(x) do { if (!(x)) return #x; } while (0)
static inline const char *fips_test_settle_beside_step(fips_test_settle_beside *b, const fips_settle_model_judge *j,
    fips_settle_model_event e, const fips_settle_model_step *step, bool stamped)
{
    fips_node_addr peer; memset(peer.bytes,2,16); fips_settle_params p=fips_settle_params_default(); fips_instant now=fips_test_instant(j->now);
    fips_settle_ask a={.has_held=b->has_held,.held=b->held,.has_epoch=true}; bool question=false, promote=false, own=false, leg=false;
    for (unsigned i=0;i<4;++i) { a.ephemeral[i]=(uint8_t)(e.hs>>(24-8*i)); a.epoch[i]=(uint8_t)(e.epoch>>(24-8*i)); }
    if (e.kind==FIPS_MODEL_MSG1 && step->has_class) {
        switch (step->class_) {
        case FIPS_MODEL_CLASS_NOT_HELD: a.source=FIPS_SETTLE_SOURCE_NOT_HELD; question=promote=true; break;
        /* A restart of a held peering is held beside it as a leg: judged
         * without a stamp, its ephemeral remembered, the peering left. */
        case FIPS_MODEL_CLASS_RESTART: a.source=FIPS_SETTLE_SOURCE_RESTART; question=true; leg=b->has_held; promote=!leg; break;
        case FIPS_MODEL_CLASS_REPLACEMENT: a.source=FIPS_SETTLE_SOURCE_REPLACEMENT; question=promote=true; break;
        default: break;
        }
        a.has_ephemeral=true;
    } else if (e.kind==FIPS_MODEL_MSG2 && step->has_change) {
        if (step->change==FIPS_MODEL_TRANSITION_PROMOTE) { b->has_held=true; b->held=(fips_settle_liveness){.heard=true,.installed=now}; }
        else if (step->change==FIPS_MODEL_TRANSITION_REPLACE) { BESIDE_CHECK(b->has_held); a.source=FIPS_SETTLE_SOURCE_OWN_MSG2; question=own=true; }
    } else if (e.kind==FIPS_MODEL_REKEY_CUTOVER && step->has_change && step->change==FIPS_MODEL_TRANSITION_RESTARTED) {
        BESIDE_CHECK(b->has_held); a.source=FIPS_SETTLE_SOURCE_REKEY_MSG2; memset(a.epoch,2,8); question=true;
    } else if (e.kind==FIPS_MODEL_FRAME && step->has_rule && step->rule==FIPS_MODEL_RULE_REDIAL_LOOP) {
        return fips_test_settle_beside_outside; /* the table's bar, not a gate question */
    } else if (e.kind==FIPS_MODEL_FRAME && step->has_rule && (step->rule==FIPS_MODEL_RULE_DAMPENER_STAMP
        || (step->rule==FIPS_MODEL_RULE_DEFERRED_REDIAL && step->has_change))) {
        /* A restart or redial leg's first frame replaces the peering, stamping
         * if it was heard; an adoption (Move) keeps it and stamps. */
        bool heard=(step->has_change && step->change==FIPS_MODEL_TRANSITION_MOVE) || (b->has_held && b->held.heard);
        BESIDE_CHECK(fips_settle_gate_swapped(&b->gates,peer,heard,now)==FIPS_OK);
        b->has_held=true; b->held=(fips_settle_liveness){.heard=true,.installed=now,.has_last=true,.last=now}; fips_settle_gate_heard(&b->gates,&peer);
    } else if (e.kind==FIPS_MODEL_FRAME) {
        if (b->has_held) { b->held.heard=true; b->held.has_last=true; b->held.last=now; }
        fips_settle_gate_heard(&b->gates,&peer);
    }
    /* The model's slot rule is the table's, and its loop/bar refusals the
     * table's redial-loop rule: no gate question names them. */
    if (question && step->has_refused && step->refused>FIPS_MODEL_GATE_DAMPENED) return fips_test_settle_beside_outside;
    if (question) {
        fips_settle_refusal refusal;
        BESIDE_CHECK((leg ? fips_settle_gate_admit_leg : fips_settle_gate)(&b->gates,peer,&a,now,&p,&refusal)==FIPS_OK);
        if (refusal==FIPS_SETTLE_GATE_ACCEPT) {
            BESIDE_CHECK(!step->has_refused);
            if (leg) BESIDE_CHECK(fips_settle_gate_redialed(&b->gates,peer,a.ephemeral,now,&p)==FIPS_OK);
            /* A restart leg that won the dial tie-break replaces the peering
             * at the msg2 and stamps as at its first frame. */
            if (own && stamped) BESIDE_CHECK(fips_settle_gate_swapped(&b->gates,peer,b->held.heard,now)==FIPS_OK);
            if (promote || own) { b->has_held=true; b->held=(fips_settle_liveness){.heard=own,.installed=now}; }
            if (promote) BESIDE_CHECK(fips_settle_gate_promoted(&b->gates,peer,a.ephemeral,now,NULL,&p)==FIPS_OK);
        } else {
            if (refusal>FIPS_SETTLE_GATE_DAMPENED) return fips_test_settle_beside_outside;
            BESIDE_CHECK(step->has_refused && (unsigned)refusal-1==(unsigned)step->refused);
        }
    }
    const fips_settle_memory *m=fips_settle_gate_get(&b->gates,&peer);
    uint64_t at=m && m->has_stamp ? m->stamp.opaque[0] : 0;
    bool core_stamp=m && m->has_stamp && (j->now>=at ? j->now-at : 0)<j->params.interval;
    bool model_stamp=j->has_stamp && (j->now>=j->stamp ? j->now-j->stamp : 0)<j->params.interval;
    BESIDE_CHECK(core_stamp==model_stamp && (!core_stamp || at==j->stamp));
    return NULL;
}
#undef BESIDE_CHECK
#endif
