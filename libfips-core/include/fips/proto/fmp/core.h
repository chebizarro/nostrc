#ifndef FIPS_PROTO_FMP_CORE_H
#define FIPS_PROTO_FMP_CORE_H
#include <fips/proto/fmp/silent.h>
#include <fips/proto/fmp/wire.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The rekey adapter still consumes an explicit inbound handoff. */
typedef enum fips_fmp_inbound_reject {
    FIPS_FMP_AtMaxPeers, FIPS_FMP_SilentBackoff
} fips_fmp_inbound_reject;
typedef enum fips_fmp_inbound_kind {
    FIPS_FMP_IN_Promote, FIPS_FMP_IN_ReplaceThenPromote,
    FIPS_FMP_IN_RestartThenPromote, FIPS_FMP_IN_Rekey, FIPS_FMP_IN_Reject
} fips_fmp_inbound_kind;
typedef struct fips_fmp_inbound_decision {
    fips_fmp_inbound_kind kind;
    fips_node_addr peer;
    fips_fmp_inbound_reject reason;
} fips_fmp_inbound_decision;

/* Retained for the host crossing-dials integration test. Production
 * arbitration is owned by settlement. */
FIPS_CORE_API bool fips_fmp_cross_connection_winner(const fips_node_addr *ours, const fips_node_addr *theirs, bool outbound);

typedef enum fips_fmp_conn_action_kind {
    /* C ingress adapter: still unauthenticated, never a promotion or heard(). */
    FIPS_FMP_ReceiveMsg1, FIPS_FMP_ReceiveMsg2, FIPS_FMP_ReceiveEncrypted,
    FIPS_FMP_DropFrame, FIPS_FMP_DeliverLinkMessage
} fips_fmp_conn_action_kind;
typedef struct fips_fmp_conn_action {
    fips_fmp_conn_action_kind kind;
    fips_link_id link;
    fips_fmp_bytes bytes;
    uint32_t timestamp_ms; /* DeliverLinkMessage only */
    fips_proto_error error; /* DropFrame only */
} fips_fmp_conn_action;
/* Caller-owned bounded ingress action list: len <= capacity, and items
 * holds capacity entries. Bytes borrow the input. */
typedef struct fips_fmp_action_list {
    fips_fmp_conn_action *items;
    size_t len, capacity;
} fips_fmp_action_list;
/* Both established and pending-session ingress MUST use this gate. Invalid
 * frames yield DropFrame without any decrypt/dispatch action; capacity errors
 * are local errors, not dropped peer input. Time is consumed on lifecycle
 * events, not on unauthenticated receipt. */
FIPS_CORE_API fips_status fips_fmp_receive(fips_link_id link, const uint8_t *frame, size_t len, fips_fmp_action_list *actions);
/* Post-AEAD event for current, previous AND pending sessions. The caller must
 * have authenticated the plaintext. This gate implements the short-plaintext
 * drop: fewer than INNER_HEADER_SIZE bytes emit only DropFrame, not delivery.
 * On success DeliverLinkMessage borrows the message starting at its type byte.
 * No promotion, rekey cutover, silent-record update or replay commit occurs
 * here; the future rekey profile owns its authenticated-frame effects. It must
 * preserve this gate on its pending-session delivery path as upstream does. */
FIPS_CORE_API fips_status fips_fmp_receive_plaintext(fips_link_id link, const uint8_t *plaintext, size_t len, fips_fmp_action_list *actions);
#ifdef __cplusplus
}
#endif
#endif
