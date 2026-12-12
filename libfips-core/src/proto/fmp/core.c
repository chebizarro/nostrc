#include <fips/proto/fmp/core.h>
#include <sodium.h>
#include <string.h>

uint64_t fips_fmp_elapsed_ms(fips_instant now, fips_instant earlier)
{
    fips_duration d = now.ops->saturating_duration_since(now, earlier);
    uint64_t ms = d.nanos / 1000000;
    if (d.secs > (UINT64_MAX - ms) / 1000) return UINT64_MAX;
    return d.secs * 1000 + ms;
}
bool fips_fmp_epochs_differ(fips_fmp_epoch a, fips_fmp_epoch b)
{ return a.present && b.present && memcmp(a.bytes, b.bytes, sizeof(a.bytes)) != 0; }
void fips_fmp_msg1_digest_of(const uint8_t *wire, size_t len, fips_fmp_msg1_digest *out)
{
    crypto_hash_sha256_state state;
    crypto_hash_sha256_init(&state);
    if (len) crypto_hash_sha256_update(&state, wire, len);
    crypto_hash_sha256_final(&state, out->bytes);
}
void fips_fmp_msg1_digest_prefix(const fips_fmp_msg1_digest *d, uint8_t out[4])
{ memcpy(out, d->bytes, 4); }
bool fips_fmp_ephemeral_digest_of_noise_msg1(const uint8_t *noise, size_t len, fips_fmp_ephemeral_digest *out)
{
    if (len < FIPS_FRAMING_NOISE_PUBKEY_SIZE) return false;
    crypto_hash_sha256(out->bytes, noise, FIPS_FRAMING_NOISE_PUBKEY_SIZE);
    return true;
}
bool fips_fmp_cross_connection_winner(const fips_node_addr *ours, const fips_node_addr *theirs, bool outbound)
{ return memcmp(ours->bytes, theirs->bytes, sizeof(ours->bytes)) < 0 ? outbound : !outbound; }
fips_status fips_fmp_receive(fips_link_id link, const uint8_t *frame, size_t len, fips_fmp_action_list *a)
{
    if (a->len == a->capacity) return FIPS_ERR_RANGE;
    fips_fmp_conn_action action = {.link = link};
    if (fips_fmp_validate_frame(frame, len, &action.error) != FIPS_OK) {
        action.kind = FIPS_FMP_DropFrame;
    } else {
        action.bytes = (fips_fmp_bytes){frame, len};
        switch (frame[0]) {
        case FIPS_FMP_PHASE_MSG1: action.kind = FIPS_FMP_ReceiveMsg1; break;
        case FIPS_FMP_PHASE_MSG2: action.kind = FIPS_FMP_ReceiveMsg2; break;
        default: action.kind = FIPS_FMP_ReceiveEncrypted; break;
        }
    }
    a->items[a->len++] = action;
    return FIPS_OK;
}

fips_status fips_fmp_receive_plaintext(fips_link_id link, const uint8_t *plaintext, size_t len, fips_fmp_action_list *a)
{
    if (a->len == a->capacity) return FIPS_ERR_RANGE;
    fips_fmp_conn_action action = {.link = link};
    if (!fips_fmp_strip_inner_header(plaintext, len, &action.timestamp_ms, &action.bytes.data, &action.bytes.len)) {
        action.kind = FIPS_FMP_DropFrame;
        action.error = (fips_proto_error){.variant = FIPS_PROTO_MessageTooShort,
            .as.message_too_short = {FIPS_FRAMING_FMP_INNER_HEADER_SIZE, len}};
    } else {
        action.kind = FIPS_FMP_DeliverLinkMessage;
    }
    a->items[a->len++] = action;
    return FIPS_OK;
}
