#ifndef FIPS_PROTO_SETTLE_INPUT_H
#define FIPS_PROTO_SETTLE_INPUT_H
#include <fips/proto/settle/gates.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct fips_settle_bytes { const uint8_t *bytes; size_t length; } fips_settle_bytes;
typedef struct fips_settle_read {
    fips_node_addr peer;
    fips_settle_pair from;
    fips_settle_bytes bytes;
    uint8_t ephemeral[32], epoch[8];
} fips_settle_read;
typedef struct fips_settle_dial {
    fips_node_addr peer;
    fips_settle_pair to;
    fips_settle_bytes msg1;
    fips_rekey_index_lease *lease;
    bool has_cap, has_link;
    uint32_t cap;
    uint64_t link;
} fips_settle_dial;
typedef enum fips_settle_input_kind {
    FIPS_SETTLE_IN_DIAL, FIPS_SETTLE_IN_CONNECTING, FIPS_SETTLE_IN_PUNCHED,
    FIPS_SETTLE_IN_CONNECT_FAILED, FIPS_SETTLE_IN_ARRIVED, FIPS_SETTLE_IN_MSG1,
    FIPS_SETTLE_IN_REPLACE, FIPS_SETTLE_IN_REDIAL, FIPS_SETTLE_IN_LEG_HEARD,
    FIPS_SETTLE_IN_HELLO, FIPS_SETTLE_IN_ABANDON, FIPS_SETTLE_IN_MSG2,
    FIPS_SETTLE_IN_RESTARTED, FIPS_SETTLE_IN_PEER_EPOCH, FIPS_SETTLE_IN_ENDED,
    FIPS_SETTLE_IN_ORPHANED, FIPS_SETTLE_IN_HEARD, FIPS_SETTLE_IN_DISCONNECT,
    FIPS_SETTLE_IN_DEAD, FIPS_SETTLE_IN_ADMIN, FIPS_SETTLE_IN_SENT,
    FIPS_SETTLE_IN_SEND_FAILED, FIPS_SETTLE_IN_UNSENDABLE, FIPS_SETTLE_IN_MOVED,
    FIPS_SETTLE_IN_SWITCHED, FIPS_SETTLE_IN_RELEASED, FIPS_SETTLE_IN_CAPABLE,
    FIPS_SETTLE_IN_STATE,
    /* The operator cleared the peer's redial-loop bar. */
    FIPS_SETTLE_IN_UNBAR,
    /* A frame of the held peer authenticated under the session its rekey
     * machine answered into on the msg1's own connection, the link's own
     * having gone (FRC-1201 Section 5.7): the peer set the link up now. */
    FIPS_SETTLE_IN_ADOPTED,
    /* C-local extension, not upstream (no oracle vector names it): the
     * proof-required form of Replace. The same cap, full, slot and gate
     * floors as Replace (source Replacement, through admit_leg, so nothing
     * stamps at the msg1), but the incumbent is NOT removed: the candidate is
     * asked for and held beside it as a leg, as upstream holds a restart,
     * and only its LegHeard (the shell's fresh AEAD proof, after its ACL
     * recheck) swaps it in, with cause Replacement, through the gates' swap
     * rule (a heard incumbent stamps the dampener and the redial memory is
     * cleared; plain Replace stamps nothing). A denial retires only
     * the candidate: Abandon at the ask (no lease drawn yet), Unsendable
     * after the answer (its lease freed), or its handshake deadline at poll
     * (its lease freed); a late LegHeard for it evicts no one. Upstream's
     * Replace still removes before Ask and is kept for parity. Data: read.
     * Its candidate's handshake-deadline reap starts an H1 expiry cooldown
     * for its msg1 ephemeral, as a restart or redial leg's does (table.h). */
    FIPS_SETTLE_IN_STAGE_REPLACE
} fips_settle_input_kind;
/* C-local H1 memory (table.h, below fips_settle_table_step): a Msg1 of a
 * held peer at an epoch it was proven to have left, or with an unproven
 * candidate's ephemeral within one handshake window of its reap, is refused
 * (Reject, Gate RETIRED/COOLING) before classification. LegHeard and Msg2
 * that change the held epoch and the reap of a candidate leg feed it. */
/* Input spans are borrowed for one step. A Dial/Punched/Hello lease moves only
 * on success, including a protocol refusal returned as ordered outputs. */
typedef struct fips_settle_input {
    fips_settle_input_kind kind;
    union {
        fips_settle_dial dial;
        struct { fips_node_addr peer; fips_settle_pair to; bool has_cap; uint32_t cap; } connecting;
        struct { fips_settle_pair from; fips_settle_bytes bytes; } arrived;
        struct { fips_settle_read read; bool reachable; } msg1;
        fips_settle_read read; /* Replace, Redial, StageReplace */
        /* seen: the held peer's end-to-end traffic since its last promotion,
         * as the shell measured it (all zero: no evidence, never split). */
        struct { uint64_t link; fips_settle_pair from; fips_settle_seen seen; } leg_heard;
        struct { uint64_t link; fips_settle_bytes msg2; fips_rekey_index_lease *lease; } hello;
        struct { uint64_t link; bool authorized; } abandon;
        struct { uint64_t link; uint8_t epoch[8]; fips_settle_pair from; } msg2;
        struct { fips_node_addr peer; uint8_t epoch[8]; } epoch; /* Restarted, PeerEpoch */
        struct { fips_node_addr peer; fips_settle_pair from; uint8_t kind; } heard;
        struct { uint64_t link; fips_settle_pair from, to; bool roam; } moved;
        struct { uint64_t link; fips_settle_pair to; fips_settle_proven proven; } switched;
        struct { uint64_t link; fips_settle_pair pair; bool keep; } released;
        struct { uint64_t link; fips_settle_pair pair; fips_settle_proven proven; } state;
        uint64_t link; /* ConnectFailed, Sent, SendFailed, Unsendable, Capable */
        fips_node_addr peer; /* Ended, Orphaned, Disconnect, Dead, Admin, Unbar, Adopted */
    } data;
} fips_settle_input;
#ifdef __cplusplus
}
#endif
#endif
