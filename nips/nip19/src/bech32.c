#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdint.h>
#include "nostr/nip19/nip19.h"
#include "secure_buf.h" /* secure_wipe */

/* Spec: docs/nips/19.md (Bare keys and ids, lines 13–25)
 * Bech32 (not m) per BIP-0173. */

/* LN-05 (security review 2026-11-29): bound attacker-controlled text before
 * any allocation or checksum work. Generous versus real entities
 * (nsec/note ~63 chars; naddr with relay URLs stays well below this). */
#define NOSTR_B32_MAX_INPUT_LEN 4096

static const char *CHARSET = "qpzry9x8gf2tvdw0s3jn54khce6mua7l";

/* LN-06 (security review 2026-11-29): immutable symbol mapping. The old lazy
 * reverse table was published (inited=1) before being populated, so first
 * concurrent callers raced on partial/unsynchronized state. */
static int lookup_symbol(unsigned char c) {
    if (c == 0) return -1;
    const char *p = strchr(CHARSET, (char)c);
    return p ? (int)(p - CHARSET) : -1;
}

static uint32_t polymod(const uint8_t *values, size_t len) {
    uint32_t chk = 1;
    for (size_t i = 0; i < len; ++i) {
        uint8_t top = chk >> 25;
        chk = (chk & 0x1ffffff) << 5 ^ values[i];
        if (top & 1) chk ^= 0x3b6a57b2;
        if (top & 2) chk ^= 0x26508e6d;
        if (top & 4) chk ^= 0x1ea119fa;
        if (top & 8) chk ^= 0x3d4233dd;
        if (top & 16) chk ^= 0x2a1462b3;
    }
    return chk;
}

/* LN-05: returns -1 on overflow/allocation failure instead of
 * dereferencing unchecked allocations. */
static int hrp_expand(const char *hrp, uint8_t **out, size_t *out_len) {
    size_t hlen = strlen(hrp);
    if (hlen > (SIZE_MAX - 1) / 2) return -1;
    uint8_t *buf = (uint8_t *)calloc(hlen * 2 + 1, 1);
    if (!buf) return -1;
    for (size_t i = 0; i < hlen; ++i) buf[i] = (uint8_t)(tolower((unsigned char)hrp[i]) >> 5);
    buf[hlen] = 0;
    for (size_t i = 0; i < hlen; ++i) buf[hlen + 1 + i] = (uint8_t)(tolower((unsigned char)hrp[i]) & 31);
    *out = buf;
    *out_len = hlen * 2 + 1;
    return 0;
}

static int verify_checksum(const char *hrp, const uint8_t *data, size_t data_len) {
    uint8_t *exp = NULL; size_t exp_len = 0;
    if (hrp_expand(hrp, &exp, &exp_len) != 0) return -1;
    if (data_len > SIZE_MAX - exp_len) { free(exp); return -1; }
    size_t n = exp_len + data_len;
    uint8_t *vals = (uint8_t *)malloc(n);
    if (!vals) { free(exp); return -1; }
    memcpy(vals, exp, exp_len);
    memcpy(vals + exp_len, data, data_len);
    uint32_t pm = polymod(vals, n);
    free(exp);
    secure_wipe(vals, n); /* workspace may hold 5-bit secret material (nsec) */
    free(vals);
    return pm == 1 ? 0 : -1;
}

static int create_checksum(const char *hrp, const uint8_t *data, size_t data_len, uint8_t out[6]) {
    uint8_t *exp = NULL; size_t exp_len = 0;
    if (hrp_expand(hrp, &exp, &exp_len) != 0) return -1;
    if (data_len > SIZE_MAX - exp_len - 6) { free(exp); return -1; }
    size_t n = exp_len + data_len + 6;
    uint8_t *vals = (uint8_t *)malloc(n);
    if (!vals) { free(exp); return -1; }
    memcpy(vals, exp, exp_len);
    memcpy(vals + exp_len, data, data_len);
    memset(vals + exp_len + data_len, 0, 6);
    uint32_t pm = polymod(vals, n) ^ 1;
    free(exp);
    secure_wipe(vals, n);
    free(vals);
    for (int i = 0; i < 6; ++i) out[i] = (pm >> (5 * (5 - i))) & 31;
    return 0;
}

int nostr_b32_encode(const char *hrp, const uint8_t *data5, size_t data5_len, char **out_bech) {
    if (!hrp || !data5 || !out_bech) return -1;
    *out_bech = NULL;
    size_t hlen = strlen(hrp);
    if (hlen > NOSTR_B32_MAX_INPUT_LEN || data5_len > NOSTR_B32_MAX_INPUT_LEN) return -1;
    if (data5_len > SIZE_MAX - hlen - 8) return -1;
    size_t out_len = hlen + 1 + data5_len + 6; // hrp + '1' + data + checksum
    char *out = (char *)malloc(out_len + 1);
    if (!out) return -1;
    for (size_t i = 0; i < hlen; ++i) out[i] = (char)tolower((unsigned char)hrp[i]);
    out[hlen] = '1';
    uint8_t sum[6];
    if (create_checksum(hrp, data5, data5_len, sum) != 0) { free(out); return -1; }
    for (size_t i = 0; i < data5_len; ++i) {
        if (data5[i] > 31) { secure_wipe(out, out_len + 1); free(out); return -1; } /* LN-05: 5-bit range check */
        out[hlen + 1 + i] = CHARSET[data5[i]];
    }
    for (int i = 0; i < 6; ++i) out[hlen + 1 + data5_len + i] = CHARSET[sum[i]];
    out[out_len] = '\0';
    *out_bech = out;
    return 0;
}

/* Check if character is valid bech32 data character (lowercase only checked post-HRP) */
static int is_bech32_data_char(char c) {
    /* Valid bech32 chars: a-z excluding b,i,o and 0-9 excluding 1 */
    if (c >= 'a' && c <= 'z' && c != 'b' && c != 'i' && c != 'o') return 1;
    if (c >= 'A' && c <= 'Z' && c != 'B' && c != 'I' && c != 'O') return 1;
    if (c >= '0' && c <= '9' && c != '1') return 1;
    return 0;
}

int nostr_b32_decode(const char *bech, char **out_hrp, uint8_t **out_data5, size_t *out_data5_len) {
    if (!bech || !out_hrp || !out_data5) return -1;
    *out_hrp = NULL; *out_data5 = NULL; if (out_data5_len) *out_data5_len = 0;

    /* Find effective length by stopping at first non-bech32 character after data portion.
     * HRP can be any printable ASCII (33-126), followed by '1', then bech32 data chars. */
    size_t full_len = strlen(bech);
    if (full_len > NOSTR_B32_MAX_INPUT_LEN) return -1; /* LN-05: bound before any work */

    /* First find the last '1' separator (HRP cannot contain it) */
    ssize_t pos1 = -1;
    for (size_t i = 0; i < full_len; ++i) {
        if (bech[i] == '1') pos1 = (ssize_t)i;
    }
    if (pos1 < 1) return -1; /* No valid separator found */

    /* Now find effective length: scan from after '1' until first invalid bech32 data char */
    size_t len = (size_t)pos1 + 1; /* Start after '1' */
    while (len < full_len && is_bech32_data_char(bech[len])) {
        len++;
    }

    if (len < 8) return -1; // hrp(1)+'1'+data(1)+checksum(6)
    // Check case rules and find separator
    int has_lower = 0, has_upper = 0;
    pos1 = -1; /* Reset and find again within effective length */
    for (size_t i = 0; i < len; ++i) {
        char c = bech[i];
        if (c >= 'a' && c <= 'z') has_lower = 1;
        else if (c >= 'A' && c <= 'Z') has_upper = 1;
        if (c == '1') pos1 = (ssize_t)i;
    }
    if (has_lower && has_upper) return -1;
    if (pos1 < 1 || (size_t)pos1 + 7 > len) return -1;
    // HRP
    size_t hlen = (size_t)pos1;
    char *hrp = (char *)malloc(hlen + 1);
    if (!hrp) return -1;
    for (size_t i = 0; i < hlen; ++i) {
        char c = bech[i];
        if (c < 33 || c > 126) { free(hrp); return -1; }
        hrp[i] = (char)tolower((unsigned char)c);
    }
    hrp[hlen] = '\0';
    // Data+checksum
    size_t dlen = len - hlen - 1;
    if (dlen < 6) { free(hrp); return -1; }
    size_t datalen = dlen - 6;
    uint8_t *data = (uint8_t *)malloc(dlen);
    if (!data) { free(hrp); return -1; }
    for (size_t i = 0; i < dlen; ++i) {
        int v = lookup_symbol((unsigned char)bech[hlen + 1 + i]);
        if (v < 0) { free(hrp); free(data); return -1; }
        data[i] = (uint8_t)v;
    }
    if (verify_checksum(hrp, data, dlen) != 0) { free(hrp); secure_wipe(data, dlen); free(data); return -1; }
    uint8_t *payload = NULL;
    if (datalen > 0) {
        payload = (uint8_t *)malloc(datalen);
        if (!payload) { free(hrp); secure_wipe(data, dlen); free(data); return -1; }
        memcpy(payload, data, datalen);
    }
    secure_wipe(data, dlen);
    free(data);
    *out_hrp = hrp; *out_data5 = payload; if (out_data5_len) *out_data5_len = datalen;
    return 0;
}

int nostr_b32_to_5bit(const uint8_t *in8, size_t in8_len, uint8_t **out5, size_t *out5_len) {
    if (!in8 || !out5) return -1; *out5 = NULL; if (out5_len) *out5_len = 0;
    if (in8_len > (SIZE_MAX - 4) / 8) return -1; /* LN-05: overflow check */
    size_t outcap = (in8_len * 8 + 4) / 5;
    uint8_t *out = (uint8_t *)malloc(outcap);
    if (!out) return -1;
    size_t outn = 0; uint32_t acc = 0; int bits = 0;
    for (size_t i = 0; i < in8_len; ++i) {
        acc = (acc << 8) | (uint32_t)in8[i]; bits += 8;
        while (bits >= 5) {
            out[outn++] = (uint8_t)((acc >> (bits - 5)) & 31u); bits -= 5;
        }
    }
    if (bits > 0) out[outn++] = (uint8_t)((acc << (5 - bits)) & 31u); // pad
    *out5 = out; if (out5_len) *out5_len = outn;
    return 0;
}

int nostr_b32_to_8bit(const uint8_t *in5, size_t in5_len, uint8_t **out8, size_t *out8_len) {
    if (!in5 || !out8) return -1; *out8 = NULL; if (out8_len) *out8_len = 0;
    if (in5_len > SIZE_MAX / 5) return -1; /* LN-05: overflow check */
    size_t outcap = (in5_len * 5) / 8 + 1;
    uint8_t *out = (uint8_t *)malloc(outcap);
    if (!out) return -1;
    size_t outn = 0; uint32_t acc = 0; int bits = 0;
    for (size_t i = 0; i < in5_len; ++i) {
        if (in5[i] >> 5) { free(out); return -1; }
        acc = (acc << 5) | (uint32_t)in5[i]; bits += 5;
        if (bits >= 8) {
            out[outn++] = (uint8_t)((acc >> (bits - 8)) & 0xffu); bits -= 8;
        }
    }
    *out8 = out; if (out8_len) *out8_len = outn;
    return 0;
}
