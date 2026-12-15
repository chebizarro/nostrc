/* Upstream's refusal of an npub, word for word (nostrc-jck95). libfips-core's
 * decoder already accepts exactly what upstream accepts, and tells apart
 * every IdentityError but two details its status cannot carry: the parse
 * versus checksum half of a bech32 error, and the human-readable part or
 * byte count it names. Those are read here, in bech32 0.12's order:
 * UncheckedHrpstring::new (characters, separator, human-readable part), the
 * bech32m-or-bech32 checksum, then fips-core's prefix and length checks. */
#include "control/npub.h"
#include <fips/identity/encoding.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const char alphabet[] = "qpzry9x8gf2tvdw0s3jn54khce6mua7l";
static unsigned char fold(unsigned char c) { return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c; }
static int fe32(unsigned char c)
{
    const char *at = c ? strchr(alphabet, fold(c)) : NULL;
    return at ? (int)(at - alphabet) : -1;
}
static uint32_t step(uint32_t chk, uint8_t v)
{
    static const uint32_t gen[5] = {0x3b6a57b2, 0x26508e6d, 0x1ea119fa, 0x3d4233dd, 0x2a1462b3};
    uint32_t top = chk >> 25;
    chk = ((chk & 0x1ffffff) << 5) ^ v;
    for (unsigned i = 0; i < 5; ++i) if ((top >> i) & 1) chk ^= gen[i];
    return chk;
}
/* bech32 0.12 DecodeError's Display with std: the top message only. */
static bool refuse(char *reason, size_t capacity, const char *why)
{
    if (capacity) snprintf(reason, capacity, "%s", why);
    return false;
}
#define PARSE_FAILED "bech32 decoding error: parsing failed"
#define NO_CHECKSUM "bech32 decoding error: no valid bech32 or bech32m checksum"

bool fipsd_control_npub_parse(const fips_secp *secp, const char *npub, size_t len, fips_peer_identity *out,
                              char *reason, size_t capacity)
{
    size_t sep = len;
    for (size_t i = len; i-- > 0;) if (npub[i] == '1') { sep = i; break; }
    /* check_characters: everything after the last separator (everything, if
     * there is none) is a bech32 character; then the separator itself. */
    for (size_t i = sep == len ? 0 : sep + 1; i < len; ++i)
        if (fe32((unsigned char)npub[i]) < 0) return refuse(reason, capacity, PARSE_FAILED);
    if (sep == len) return refuse(reason, capacity, PARSE_FAILED);
    /* Hrp::parse: 1..=83 bytes of printable ASCII. */
    if (!sep || sep > 83) return refuse(reason, capacity, PARSE_FAILED);
    for (size_t i = 0; i < sep; ++i)
        if ((unsigned char)npub[i] < 33 || (unsigned char)npub[i] > 126) return refuse(reason, capacity, PARSE_FAILED);
    /* validate_checksum: the code length, the checksum length, the residue. */
    if (len > 1023 || len - sep - 1 < 6) return refuse(reason, capacity, NO_CHECKSUM);
    uint32_t chk = 1;
    for (size_t i = 0; i < sep; ++i) chk = step(chk, (uint8_t)(fold((unsigned char)npub[i]) >> 5));
    chk = step(chk, 0);
    for (size_t i = 0; i < sep; ++i) chk = step(chk, fold((unsigned char)npub[i]) & 31);
    for (size_t i = sep + 1; i < len; ++i) chk = step(chk, (uint8_t)fe32((unsigned char)npub[i]));
    if (chk != 1 && chk != 0x2bc830a3) return refuse(reason, capacity, NO_CHECKSUM);
    /* fips-core decode_npub. */
    bool npub_hrp = sep == 4;
    for (size_t i = 0; npub_hrp && i < 4; ++i) npub_hrp = fold((unsigned char)npub[i]) == (unsigned char)"npub"[i];
    if (!npub_hrp) {
        if (capacity) {
            char hrp[84];
            for (size_t i = 0; i < sep; ++i) hrp[i] = (char)fold((unsigned char)npub[i]);
            hrp[sep] = '\0';
            snprintf(reason, capacity, "invalid npub: expected 'npub' prefix, got '%s'", hrp);
        }
        return false;
    }
    size_t bytes = (len - sep - 7) * 5 / 8;
    if (bytes != 32) {
        if (capacity) snprintf(reason, capacity, "invalid npub: expected 32 bytes, got %zu", bytes);
        return false;
    }
    fips_identity_status st = fips_peer_identity_from_npub(secp, npub, len, out);
    switch (st) {
    case FIPS_IDENTITY_OK: return true;
    /* XOnlyPublicKey::from_slice, under IdentityError::InvalidSecretKey. */
    case FIPS_IDENTITY_InvalidSecretKey: return refuse(reason, capacity, "invalid secret key: malformed public key");
    case FIPS_IDENTITY_NonCanonicalNpub:
        return refuse(reason, capacity, "invalid npub: not the NIP-19 form (bech32 checksum, zero padding bits)");
    default: return refuse(reason, capacity, fips_identity_error_name(st));
    }
}
