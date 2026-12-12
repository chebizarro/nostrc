#include <fips/proto/fmp/mod.h>
#include <fips/noise/aead.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #x); return 1; } } while (0)
static fips_node_addr addr(uint8_t n) { fips_node_addr a = {{0}}; a.bytes[0] = n; return a; }
#define ACTIONS fips_fmp_conn_action storage[8] = {0}; fips_fmp_action_list a = {storage, 0, 8}
#define MSG1 uint8_t noise[106] = {0}, bytes[115]; fips_writer w; \
    fips_writer_init(&w, bytes, sizeof(bytes)); \
    CHECK(fips_fmp_build_msg1((fips_session_index){0xabcdef01}, noise, sizeof(noise), &w, NULL) == FIPS_OK)
#define MSG2 uint8_t noise[57] = {0}, bytes[70]; fips_writer w; \
    fips_writer_init(&w, bytes, sizeof(bytes)); \
    CHECK(fips_fmp_build_msg2((fips_session_index){0x11223344}, (fips_session_index){0x55667788}, noise, sizeof(noise), &w, NULL) == FIPS_OK)

static int test_cross_connection_smaller_node_wins_outbound(void)
{
    fips_node_addr a = addr(1), b = addr(2);
    CHECK(fips_fmp_cross_connection_winner(&a, &b, true)); CHECK(!fips_fmp_cross_connection_winner(&a, &b, false));
    CHECK(!fips_fmp_cross_connection_winner(&b, &a, true)); CHECK(fips_fmp_cross_connection_winner(&b, &a, false)); return 0;
}
static int test_cross_connection_symmetric(void)
{
    fips_node_addr a = addr(1), b = addr(2);
    bool ao = fips_fmp_cross_connection_winner(&a, &b, true), bi = fips_fmp_cross_connection_winner(&b, &a, false);
    bool ai = fips_fmp_cross_connection_winner(&a, &b, false), bo = fips_fmp_cross_connection_winner(&b, &a, true);
    CHECK(ao == bi && ai == bo && ao != ai); return 0;
}

static int a_msg1_too_short_to_carry_an_ephemeral_has_no_ephemeral_digest(void)
{ const uint8_t b[32] = {0}; fips_fmp_ephemeral_digest d; CHECK(!fips_fmp_ephemeral_digest_of_noise_msg1(b, sizeof(b), &d)); return 0; }
static int test_handshake_message_type_roundtrip(void)
{
    for (unsigned i = 1; i <= 2; ++i) { fips_fmp_handshake_message_type t; CHECK(fips_fmp_handshake_message_type_from_byte((uint8_t)i, &t) && (unsigned)t == i); }
    CHECK(!strcmp(fips_fmp_handshake_message_type_name(FIPS_FMP_NoiseIKMsg1), "NoiseIKMsg1"));
    CHECK(!strcmp(fips_fmp_handshake_message_type_name(FIPS_FMP_NoiseIKMsg2), "NoiseIKMsg2")); return 0;
}
static int test_handshake_message_type_invalid(void)
{
    for (unsigned i = 0; i < 256; ++i) {
        fips_fmp_handshake_message_type t = FIPS_FMP_NoiseIKMsg1;
        CHECK(fips_fmp_handshake_message_type_from_byte((uint8_t)i, &t) == (i == 1 || i == 2));
        if (i != 1 && i != 2) CHECK(t == FIPS_FMP_NoiseIKMsg1);
    } return 0;
}
static int test_handshake_message_type_is_handshake(void)
{ CHECK(fips_fmp_is_handshake(1) && fips_fmp_is_handshake(2) && !fips_fmp_is_handshake(0) && !fips_fmp_is_handshake(16)); return 0; }
static int test_disconnect_reason_roundtrip(void)
{
    const uint8_t reasons[] = {0,1,2,3,4,5,6,7,255};
    for (size_t i = 0; i < sizeof(reasons); ++i) {
        fips_fmp_disconnect_reason r; CHECK(fips_fmp_disconnect_reason_from_byte(reasons[i], &r) && (unsigned)r == reasons[i]);
        CHECK(strcmp(fips_fmp_disconnect_reason_name(r), "Unknown"));
    } return 0;
}
static int test_disconnect_reason_unknown_byte(void)
{
    for (unsigned i = 8; i < 255; ++i) { fips_fmp_disconnect_reason r = FIPS_FMP_Shutdown; CHECK(!fips_fmp_disconnect_reason_from_byte((uint8_t)i, &r) && r == FIPS_FMP_Shutdown); } return 0;
}
static int test_disconnect_encode_decode(void)
{
    fips_fmp_disconnect d = {FIPS_FMP_Shutdown}, out; uint8_t b[2]; fips_writer w; fips_reader r;
    fips_writer_init(&w, b, sizeof(b)); CHECK(fips_fmp_disconnect_encode(&d, &w, NULL) == FIPS_OK && w.pos == 2 && b[0] == 0x50 && b[1] == 0);
    fips_reader_init(&r, b + 1, 1); CHECK(fips_fmp_disconnect_decode(&r, &out, NULL) == FIPS_OK && out.reason == d.reason); return 0;
}
static int test_disconnect_all_reasons(void)
{
    for (unsigned i = 0; i < 256; ++i) {
        fips_fmp_disconnect d, out; if (!fips_fmp_disconnect_reason_from_byte((uint8_t)i, &d.reason)) continue;
        uint8_t b[2]; fips_writer w; fips_reader r; fips_writer_init(&w, b, sizeof(b));
        CHECK(fips_fmp_disconnect_encode(&d, &w, NULL) == FIPS_OK);
        fips_reader_init(&r, b + 1, 1); CHECK(fips_fmp_disconnect_decode(&r, &out, NULL) == FIPS_OK && out.reason == d.reason);
    } return 0;
}
static int test_disconnect_decode_empty_payload(void)
{
    fips_reader r; fips_fmp_disconnect d = {FIPS_FMP_Restart}; fips_proto_error e;
    fips_reader_init(&r, NULL, 0); CHECK(fips_fmp_disconnect_decode(&r, &d, &e) == FIPS_ERR_RANGE);
    CHECK(e.variant == FIPS_PROTO_MessageTooShort && e.as.message_too_short.expected == 1 && e.as.message_too_short.got == 0 && r.pos == 0 && d.reason == FIPS_FMP_Restart); return 0;
}
static int test_disconnect_decode_unknown_reason(void)
{
    const uint8_t b = 0x80; fips_reader r; fips_fmp_disconnect d; fips_reader_init(&r, &b, 1);
    CHECK(fips_fmp_disconnect_decode(&r, &d, NULL) == FIPS_OK && d.reason == FIPS_FMP_Other); return 0;
}
static int the_frame_overhead_is_the_header_the_timestamp_and_the_tag(void)
{
    CHECK(FIPS_FRAMING_FMP_FRAME_OVERHEAD == 36);
    CHECK(FIPS_FRAMING_FMP_FRAME_OVERHEAD == FIPS_FRAMING_FMP_ENCRYPTED_MIN_SIZE + FIPS_FRAMING_FMP_INNER_HEADER_SIZE - 1);
    CHECK(FIPS_FRAMING_FMP_FRAME_OVERHEAD == FIPS_FRAMING_FMP_ESTABLISHED_HEADER_SIZE + 4 + FIPS_NOISE_TAG_SIZE); return 0;
}
static int test_common_prefix_parse(void)
{
    const uint8_t b[] = {0,4,32,0}; fips_fmp_common_prefix p;
    CHECK(fips_fmp_common_prefix_parse(b, sizeof(b), &p)); CHECK(p.version == 0 && p.phase == 0 && p.flags == 4 && p.payload_len == 32); return 0;
}
static int test_common_prefix_too_short(void)
{ const uint8_t b[3] = {0}; fips_fmp_common_prefix p; CHECK(!fips_fmp_common_prefix_parse(b, sizeof(b), &p)); return 0; }
static int test_encrypted_header_parse(void)
{
    uint8_t h[16], cipher[48], bytes[64]; memset(cipher, 0xaa, sizeof(cipher));
    fips_fmp_build_established_header((fips_session_index){0x12345678}, 42, 0, 32, h);
    fips_writer w; fips_writer_init(&w, bytes, sizeof(bytes));
    CHECK(fips_fmp_build_encrypted(h, cipher, sizeof(cipher), &w, NULL) == FIPS_OK && w.pos == 64 && bytes[0] == 0);
    fips_fmp_encrypted_header p; CHECK(fips_fmp_encrypted_header_parse(bytes, w.pos, &p));
    CHECK(p.receiver_idx.value == 0x12345678 && p.counter == 42 && p.flags == 0 && p.payload_len == 32);
    CHECK(!memcmp(h, p.header_bytes, 16) && !memcmp(bytes + 16, cipher, 48)); return 0;
}
static int test_encrypted_header_too_short(void)
{ uint8_t b[31] = {0}; fips_fmp_encrypted_header p; CHECK(!fips_fmp_encrypted_header_parse(b, sizeof(b), &p)); return 0; }
static int test_encrypted_header_wrong_phase(void)
{ uint8_t b[32] = {1}; fips_fmp_encrypted_header p; CHECK(!fips_fmp_encrypted_header_parse(b, sizeof(b), &p)); return 0; }
static int test_encrypted_header_wrong_version(void)
{ uint8_t b[32] = {16}; fips_fmp_encrypted_header p; CHECK(!fips_fmp_encrypted_header_parse(b, sizeof(b), &p)); return 0; }
static int test_msg1_header_parse(void)
{
    MSG1; fips_fmp_msg1_header h; CHECK(w.pos == 114 && bytes[0] == 1 && fips_fmp_msg1_header_parse(bytes, w.pos, &h));
    CHECK(h.sender_idx.value == 0xabcdef01 && h.noise_msg1_offset == 8 && !memcmp(bytes + h.noise_msg1_offset, noise, sizeof(noise))); return 0;
}
static int test_msg1_header_wrong_size(void)
{ MSG1; fips_fmp_msg1_header h; CHECK(!fips_fmp_msg1_header_parse(bytes, 113, &h) && !fips_fmp_msg1_header_parse(bytes, 115, &h)); return 0; }
static int test_msg1_header_wrong_phase(void)
{ MSG1; bytes[0] = 2; fips_fmp_msg1_header h; CHECK(!fips_fmp_msg1_header_parse(bytes, w.pos, &h)); return 0; }
static int test_msg1_header_nonzero_flags(void)
{ MSG1; bytes[1] = 1; fips_fmp_msg1_header h; CHECK(!fips_fmp_msg1_header_parse(bytes, w.pos, &h)); return 0; }
static int test_msg2_header_parse(void)
{
    MSG2; fips_fmp_msg2_header h; CHECK(w.pos == 69 && bytes[0] == 2 && fips_fmp_msg2_header_parse(bytes, w.pos, &h));
    CHECK(h.sender_idx.value == 0x11223344 && h.receiver_idx.value == 0x55667788 && h.noise_msg2_offset == 12);
    CHECK(!memcmp(bytes + h.noise_msg2_offset, noise, sizeof(noise))); return 0;
}
static int test_msg2_header_wrong_size(void)
{ MSG2; fips_fmp_msg2_header h; CHECK(!fips_fmp_msg2_header_parse(bytes, 68, &h) && !fips_fmp_msg2_header_parse(bytes, 70, &h)); return 0; }
static int test_msg2_header_wrong_phase(void)
{ MSG2; bytes[0] = 0; fips_fmp_msg2_header h; CHECK(!fips_fmp_msg2_header_parse(bytes, w.pos, &h)); return 0; }
static int test_wire_sizes(void)
{
    CHECK(FIPS_FRAMING_FMP_MSG1_WIRE_SIZE == 114 && FIPS_FRAMING_FMP_MSG2_WIRE_SIZE == 69 && FIPS_FRAMING_FMP_ENCRYPTED_MIN_SIZE == 32);
    CHECK(FIPS_FRAMING_FMP_COMMON_PREFIX_SIZE == 4 && FIPS_FRAMING_FMP_ESTABLISHED_HEADER_SIZE == 16 && FIPS_FRAMING_FMP_INNER_HEADER_SIZE == 5); return 0;
}
static int test_roundtrip_indices(void)
{
    MSG1; fips_writer_init(&w, bytes, sizeof(bytes));
    CHECK(fips_fmp_build_msg1((fips_session_index){0xdeadbeef}, noise, sizeof(noise), &w, NULL) == FIPS_OK);
    fips_fmp_msg1_header h; CHECK(fips_fmp_msg1_header_parse(bytes, w.pos, &h) && h.sender_idx.value == 0xdeadbeef);
    CHECK(bytes[4] == 0xef && bytes[5] == 0xbe && bytes[6] == 0xad && bytes[7] == 0xde); return 0;
}
static int test_inner_header_prepend_strip(void)
{
    const uint8_t b[] = {0x10,0xaa,0xbb}; uint8_t out[7]; fips_writer w; fips_writer_init(&w, out, sizeof(out));
    CHECK(fips_fmp_prepend_inner_header(12345, b, sizeof(b), &w, NULL) == FIPS_OK && w.pos == 7);
    uint32_t ts; const uint8_t *rest; size_t len; CHECK(fips_fmp_strip_inner_header(out, w.pos, &ts, &rest, &len));
    CHECK(ts == 12345 && len == sizeof(b) && !memcmp(rest, b, len)); return 0;
}
static int test_inner_header_too_short(void)
{ uint8_t b[4] = {0}; uint32_t ts; const uint8_t *p; size_t n; CHECK(!fips_fmp_strip_inner_header(b, 4, &ts, &p, &n)); return 0; }
static int test_flags_byte(void)
{
    uint8_t bytes[32] = {0}; fips_fmp_build_established_header((fips_session_index){1}, 0, FIPS_FMP_FLAG_KEY_EPOCH | FIPS_FMP_FLAG_SP, 100, bytes);
    fips_fmp_encrypted_header h; CHECK(bytes[1] == 5 && fips_fmp_encrypted_header_parse(bytes, sizeof(bytes), &h));
    CHECK((h.flags & FIPS_FMP_FLAG_KEY_EPOCH) && !(h.flags & FIPS_FMP_FLAG_CE) && (h.flags & FIPS_FMP_FLAG_SP));
    /* Rust parser is structural; ingress validation separately rejects this mismatch. */
    CHECK(fips_fmp_validate_frame(bytes, sizeof(bytes), NULL) == FIPS_ERR_RANGE); return 0;
}
static int test_payload_len_in_msg1(void)
{ MSG1; fips_fmp_common_prefix p; CHECK(fips_fmp_common_prefix_parse(bytes, w.pos, &p) && p.payload_len == 110); return 0; }
static int test_payload_len_in_msg2(void)
{ MSG2; fips_fmp_common_prefix p; CHECK(fips_fmp_common_prefix_parse(bytes, w.pos, &p) && p.payload_len == 65); return 0; }
static int expected_payload_len_for_an_established_frame_excludes_header_and_tag(void)
{
    uint8_t h[16], c[56] = {0}, bytes[72]; fips_fmp_build_established_header((fips_session_index){7}, 0, 0, 40, h);
    fips_writer w; fips_writer_init(&w, bytes, sizeof(bytes)); CHECK(fips_fmp_build_encrypted(h, c, sizeof(c), &w, NULL) == FIPS_OK && w.pos == 72);
    uint16_t n; CHECK(fips_fmp_expected_payload_len(0, w.pos, &n) && n == 40); return 0;
}
static int expected_payload_len_matches_what_build_msg1_and_build_msg2_actually_emit(void)
{
    uint8_t noise1[106] = {0}, noise2[57] = {0}, bytes[114]; fips_writer w; fips_fmp_common_prefix p; uint16_t n;
    fips_writer_init(&w, bytes, sizeof(bytes)); CHECK(fips_fmp_build_msg1((fips_session_index){1}, noise1, 106, &w, NULL) == FIPS_OK);
    CHECK(fips_fmp_common_prefix_parse(bytes, w.pos, &p) && fips_fmp_expected_payload_len(1, w.pos, &n) && n == p.payload_len);
    fips_writer_init(&w, bytes, sizeof(bytes)); CHECK(fips_fmp_build_msg2((fips_session_index){1}, (fips_session_index){2}, noise2, 57, &w, NULL) == FIPS_OK);
    CHECK(fips_fmp_common_prefix_parse(bytes, w.pos, &p) && fips_fmp_expected_payload_len(2, w.pos, &n) && n == p.payload_len); return 0;
}
static int test_backoff_exponential(void)
{ for (uint32_t n = 0; n < 5; ++n) CHECK(fips_fmp_backoff_ms(n, 5000, 300000) == (UINT64_C(5000) << n)); return 0; }
static int test_backoff_cap(void) { CHECK(fips_fmp_backoff_ms(20, 5000, 300000) == 300000); return 0; }
static int test_backoff_zero_base(void) { CHECK(fips_fmp_backoff_ms(3, 0, 300000) == 0); return 0; }

static int malformed_at_every_byte_and_pending_short_drop(void)
{
    /* November 12 pending-session regression: authenticated inner plaintext
     * of length 0..4 is dropped, even though its outer frame/tag are complete. */
    const uint8_t inner[5] = {1,2,3,4,0x51};
    for (size_t len = 0; len <= sizeof(inner); ++len) {
        ACTIONS;
        CHECK(fips_fmp_receive_plaintext((fips_link_id){7}, len ? inner : NULL, len, &a) == FIPS_OK && a.len == 1);
        if (len < 5) {
            CHECK(storage[0].kind == FIPS_FMP_DropFrame && storage[0].bytes.len == 0);
            CHECK(storage[0].error.variant == FIPS_PROTO_MessageTooShort);
            CHECK(storage[0].error.as.message_too_short.expected == 5 && storage[0].error.as.message_too_short.got == len);
        } else {
            CHECK(storage[0].kind == FIPS_FMP_DeliverLinkMessage && storage[0].timestamp_ms == 0x04030201);
            CHECK(storage[0].bytes.data == inner + 4 && storage[0].bytes.len == 1);
        }
    }
    uint8_t noise[106] = {0}, valid[3][115] = {{0}}; size_t sizes[] = {32,114,69};
    fips_fmp_build_established_header((fips_session_index){7}, UINT64_MAX, 7, 0, valid[0]);
    fips_writer w; fips_writer_init(&w, valid[1], sizeof(valid[1]));
    CHECK(fips_fmp_build_msg1((fips_session_index){7}, noise, 106, &w, NULL) == FIPS_OK);
    fips_writer_init(&w, valid[2], sizeof(valid[2]));
    CHECK(fips_fmp_build_msg2((fips_session_index){7}, (fips_session_index){9}, noise, 57, &w, NULL) == FIPS_OK);
    for (size_t kind = 0; kind < 3; ++kind) {
        for (size_t n = 0; n < sizes[kind]; ++n) {
            ACTIONS; fips_proto_error e;
            CHECK(fips_fmp_validate_frame(n ? valid[kind] : NULL, n, &e) == FIPS_ERR_RANGE);
            CHECK(e.variant == FIPS_PROTO_MessageTooShort && e.as.message_too_short.got == n);
            CHECK(e.as.message_too_short.expected == (n < 4 ? 4 : sizes[kind]));
            CHECK(fips_fmp_receive((fips_link_id){3}, n ? valid[kind] : NULL, n, &a) == FIPS_OK && a.len == 1);
            CHECK(storage[0].kind == FIPS_FMP_DropFrame && storage[0].bytes.len == 0);
        }
        for (size_t offset = 0; offset < sizes[kind]; ++offset) {
            uint8_t b[115]; memcpy(b, valid[kind], sizes[kind]); b[offset] ^= 0x80;
            fips_proto_error e = {.variant = FIPS_PROTO_InvalidSignature};
            fips_status st = fips_fmp_validate_frame(b, sizes[kind], &e);
            bool bad = offset == 0 || offset == 2 || offset == 3 || (kind && offset == 1);
            CHECK((st != FIPS_OK) == bad);
            if (offset == 0) CHECK(e.variant == FIPS_PROTO_UnsupportedVersion && e.as.unsupported_version == 8);
            else if (bad) CHECK(e.variant == FIPS_PROTO_Malformed);
            else CHECK(e.variant == FIPS_PROTO_InvalidSignature); /* opaque bytes, not authenticated */
        }
        ACTIONS; CHECK(fips_fmp_receive((fips_link_id){3}, valid[kind], sizes[kind], &a) == FIPS_OK);
        CHECK(storage[0].kind == (kind == 0 ? FIPS_FMP_ReceiveEncrypted : kind == 1 ? FIPS_FMP_ReceiveMsg1 : FIPS_FMP_ReceiveMsg2));
    }
    for (unsigned phase = 3; phase < 16; ++phase) {
        valid[0][0] = (uint8_t)phase; fips_proto_error e;
        CHECK(fips_fmp_validate_frame(valid[0], 32, &e) == FIPS_ERR_RANGE && e.variant == FIPS_PROTO_InvalidMessageType && e.as.invalid_message_type == phase);
    }
    for (size_t i = 1; i < 3; ++i) { fips_proto_error e;
        CHECK(fips_fmp_validate_frame(valid[i], sizes[i] + 1, &e) == FIPS_ERR_RANGE && e.variant == FIPS_PROTO_MessageTooLong);
    }
    uint16_t n = 77;
    CHECK(!fips_fmp_expected_payload_len(0, 31, &n) && n == 77);
    CHECK(fips_fmp_expected_payload_len(0, (size_t)UINT16_MAX + 32, &n) && n == UINT16_MAX);
    CHECK(!fips_fmp_expected_payload_len(0, (size_t)UINT16_MAX + 33, &n));
    CHECK(!fips_fmp_expected_payload_len(15, 32, &n)); return 0;
}
static int writer_bounds_and_atomic_outputs(void)
{
    uint8_t noise[107] = {0}, buf[120], header[16], tag[16] = {0};
    fips_fmp_build_established_header((fips_session_index){0}, 0, 0, 0, header);
    for (size_t kind = 0; kind < 5; ++kind) {
        size_t total = kind == 0 ? 114 : kind == 1 ? 69 : kind == 2 ? 32 : kind == 3 ? 5 : 2;
        for (size_t cap = 0; cap < total; ++cap) {
            memset(buf, 0xcc, sizeof(buf)); fips_writer w; fips_writer_init(&w, buf, cap);
            fips_proto_error e; fips_status st; fips_fmp_disconnect d = {FIPS_FMP_Restart};
            if (kind == 0) st = fips_fmp_build_msg1((fips_session_index){1}, noise, 106, &w, &e);
            else if (kind == 1) st = fips_fmp_build_msg2((fips_session_index){1}, (fips_session_index){2}, noise, 57, &w, &e);
            else if (kind == 2) st = fips_fmp_build_encrypted(header, tag, sizeof(tag), &w, &e);
            else if (kind == 3) st = fips_fmp_prepend_inner_header(1, noise, 1, &w, &e);
            else st = fips_fmp_disconnect_encode(&d, &w, &e);
            CHECK(st == FIPS_ERR_RANGE && e.variant == FIPS_PROTO_MessageTooLong && w.pos == 0);
            CHECK(e.as.message_too_long.max == cap && e.as.message_too_long.got == total);
            for (size_t i = 0; i < sizeof(buf); ++i) CHECK(buf[i] == 0xcc);
        }
    }
    fips_writer w; fips_writer_init(&w, buf, sizeof(buf)); fips_proto_error e;
    CHECK(fips_fmp_build_msg1((fips_session_index){0}, noise, 105, &w, &e) == FIPS_ERR_RANGE && e.variant == FIPS_PROTO_MessageTooShort);
    CHECK(fips_fmp_build_msg1((fips_session_index){0}, noise, 107, &w, &e) == FIPS_ERR_RANGE && e.variant == FIPS_PROTO_MessageTooLong);
    CHECK(fips_fmp_build_msg2((fips_session_index){0}, (fips_session_index){0}, noise, 56, &w, &e) == FIPS_ERR_RANGE && e.variant == FIPS_PROTO_MessageTooShort);
    CHECK(fips_fmp_build_msg2((fips_session_index){0}, (fips_session_index){0}, noise, 58, &w, &e) == FIPS_ERR_RANGE && e.variant == FIPS_PROTO_MessageTooLong);
    CHECK(fips_fmp_build_encrypted(header, tag, 15, &w, &e) == FIPS_ERR_RANGE && e.variant == FIPS_PROTO_MessageTooShort);
    CHECK(fips_fmp_build_encrypted(header, tag, SIZE_MAX, &w, &e) == FIPS_ERR_RANGE);
    CHECK(fips_fmp_prepend_inner_header(0, noise, SIZE_MAX, &w, &e) == FIPS_ERR_RANGE && w.pos == 0);
    fips_fmp_msg1_header one = {{7}, 99}, before = one;
    CHECK(!fips_fmp_msg1_header_parse(NULL, 0, &one) && !memcmp(&one, &before, sizeof(one)));
    fips_fmp_msg2_header two = {{7}, {8}, 99}, before2 = two;
    CHECK(!fips_fmp_msg2_header_parse(NULL, 0, &two) && !memcmp(&two, &before2, sizeof(two)));
    fips_fmp_encrypted_header enc = {.counter = 99}, before3 = enc;
    CHECK(!fips_fmp_encrypted_header_parse(NULL, 0, &enc) && !memcmp(&enc, &before3, sizeof(enc)));
    return 0;
}
static int ingress_capacity_and_setup_digests(void)
{
    ACTIONS; a.capacity = a.len;
    CHECK(fips_fmp_receive((fips_link_id){0}, NULL, 0, &a) == FIPS_ERR_RANGE && a.len == 0);
    CHECK(fips_fmp_receive_plaintext((fips_link_id){0}, NULL, 0, &a) == FIPS_ERR_RANGE && a.len == 0);
    uint8_t msg1[49] = {0};
    fips_fmp_ephemeral_digest first, next;
    CHECK(fips_fmp_ephemeral_digest_of_noise_msg1(msg1, sizeof(msg1), &first));
    msg1[33] = 1;
    CHECK(fips_fmp_ephemeral_digest_of_noise_msg1(msg1, sizeof(msg1), &next));
    CHECK(!memcmp(first.bytes, next.bytes, sizeof(first.bytes)));
    msg1[0] = 1;
    CHECK(fips_fmp_ephemeral_digest_of_noise_msg1(msg1, sizeof(msg1), &next));
    CHECK(memcmp(first.bytes, next.bytes, sizeof(first.bytes)) != 0);
    fips_fmp_msg1_digest d; fips_fmp_msg1_digest_of((const uint8_t *)"abc", 3, &d);
    const uint8_t sha[] = {0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad};
    CHECK(!memcmp(d.bytes, sha, sizeof(sha))); uint8_t prefix[4]; fips_fmp_msg1_digest_prefix(&d, prefix); CHECK(!memcmp(prefix, sha, 4));
    return 0;
}

static int encrypted_aad_authentication_boundary(void)
{
    uint8_t key_bytes[32] = {0}, header[16], inner[5] = {1,2,3,4,0x51}, cipher[21], wire[37], opened[5];
    fips_aead_key key; CHECK(fips_aead_key_init(&key, key_bytes) == FIPS_AEAD_OK);
    fips_fmp_build_established_header((fips_session_index){42}, 7, 5, sizeof(inner), header);
    size_t n; CHECK(fips_aead_seal(&key, 7, header, sizeof(header), inner, sizeof(inner), cipher, sizeof(cipher), &n) == FIPS_AEAD_OK);
    fips_writer w; fips_writer_init(&w, wire, sizeof(wire));
    CHECK(fips_fmp_build_encrypted(header, cipher, n, &w, NULL) == FIPS_OK);
    fips_fmp_encrypted_header parsed; CHECK(fips_fmp_encrypted_header_parse(wire, w.pos, &parsed));
    CHECK(fips_aead_open(&key, parsed.counter, parsed.header_bytes, 16, wire + 16, w.pos - 16, opened, sizeof(opened), &n) == FIPS_AEAD_OK);
    CHECK(n == sizeof(inner) && !memcmp(opened, inner, n));
    for (size_t i = 0; i < sizeof(wire); ++i) {
        wire[i] ^= 0x80;
        CHECK(fips_aead_open(&key, 7, wire, 16, wire + 16, sizeof(wire) - 16, opened, sizeof(opened), &n) == FIPS_AEAD_ERR_AUTH);
        wire[i] ^= 0x80;
    }
    /* A valid tag does not imply enough plaintext for the inner header. */
    for (size_t len = 0; len < FIPS_FRAMING_FMP_INNER_HEADER_SIZE; ++len) {
        uint64_t counter = 8 + len; /* Never reuse the earlier nonce. */
        fips_fmp_build_established_header((fips_session_index){42}, counter, 5, (uint16_t)len, header);
        CHECK(fips_aead_seal(&key, counter, header, 16, inner, len, cipher, sizeof(cipher), &n) == FIPS_AEAD_OK);
        fips_writer_init(&w, wire, sizeof(wire));
        CHECK(fips_fmp_build_encrypted(header, cipher, n, &w, NULL) == FIPS_OK);
        CHECK(fips_fmp_validate_frame(wire, w.pos, NULL) == FIPS_OK);
        CHECK(fips_aead_open(&key, counter, wire, 16, wire + 16, w.pos - 16, opened, sizeof(opened), &n) == FIPS_AEAD_OK);
        ACTIONS; CHECK(fips_fmp_receive_plaintext((fips_link_id){42}, opened, n, &a) == FIPS_OK);
        CHECK(storage[0].kind == FIPS_FMP_DropFrame && storage[0].error.as.message_too_short.got == len);
    }
    fips_aead_key_destroy(&key); return 0;
}

int main(void)
{
    const struct { const char *name; int (*run)(void); } tests[] = {
        {"test_cross_connection_smaller_node_wins_outbound", test_cross_connection_smaller_node_wins_outbound},
        {"test_cross_connection_symmetric", test_cross_connection_symmetric},
        {"a_msg1_too_short_to_carry_an_ephemeral_has_no_ephemeral_digest", a_msg1_too_short_to_carry_an_ephemeral_has_no_ephemeral_digest},
        {"test_handshake_message_type_roundtrip", test_handshake_message_type_roundtrip},
        {"test_handshake_message_type_invalid", test_handshake_message_type_invalid},
        {"test_handshake_message_type_is_handshake", test_handshake_message_type_is_handshake},
        {"test_disconnect_reason_roundtrip", test_disconnect_reason_roundtrip},
        {"test_disconnect_reason_unknown_byte", test_disconnect_reason_unknown_byte},
        {"test_disconnect_encode_decode", test_disconnect_encode_decode},
        {"test_disconnect_all_reasons", test_disconnect_all_reasons},
        {"test_disconnect_decode_empty_payload", test_disconnect_decode_empty_payload},
        {"test_disconnect_decode_unknown_reason", test_disconnect_decode_unknown_reason},
        {"the_frame_overhead_is_the_header_the_timestamp_and_the_tag", the_frame_overhead_is_the_header_the_timestamp_and_the_tag},
        {"test_common_prefix_parse", test_common_prefix_parse},
        {"test_common_prefix_too_short", test_common_prefix_too_short},
        {"test_encrypted_header_parse", test_encrypted_header_parse},
        {"test_encrypted_header_too_short", test_encrypted_header_too_short},
        {"test_encrypted_header_wrong_phase", test_encrypted_header_wrong_phase},
        {"test_encrypted_header_wrong_version", test_encrypted_header_wrong_version},
        {"test_msg1_header_parse", test_msg1_header_parse},
        {"test_msg1_header_wrong_size", test_msg1_header_wrong_size},
        {"test_msg1_header_wrong_phase", test_msg1_header_wrong_phase},
        {"test_msg1_header_nonzero_flags", test_msg1_header_nonzero_flags},
        {"test_msg2_header_parse", test_msg2_header_parse},
        {"test_msg2_header_wrong_size", test_msg2_header_wrong_size},
        {"test_msg2_header_wrong_phase", test_msg2_header_wrong_phase},
        {"test_wire_sizes", test_wire_sizes},
        {"test_roundtrip_indices", test_roundtrip_indices},
        {"test_inner_header_prepend_strip", test_inner_header_prepend_strip},
        {"test_inner_header_too_short", test_inner_header_too_short},
        {"test_flags_byte", test_flags_byte},
        {"test_payload_len_in_msg1", test_payload_len_in_msg1},
        {"test_payload_len_in_msg2", test_payload_len_in_msg2},
        {"expected_payload_len_for_an_established_frame_excludes_header_and_tag", expected_payload_len_for_an_established_frame_excludes_header_and_tag},
        {"expected_payload_len_matches_what_build_msg1_and_build_msg2_actually_emit", expected_payload_len_matches_what_build_msg1_and_build_msg2_actually_emit},
        {"test_backoff_exponential", test_backoff_exponential},
        {"test_backoff_cap", test_backoff_cap},
        {"test_backoff_zero_base", test_backoff_zero_base},
        {"malformed_at_every_byte_and_pending_short_drop", malformed_at_every_byte_and_pending_short_drop},
        {"writer_bounds_and_atomic_outputs", writer_bounds_and_atomic_outputs},
        {"ingress_capacity_and_setup_digests", ingress_capacity_and_setup_digests},
        {"encrypted_aad_authentication_boundary", encrypted_aad_authentication_boundary},
    };
    size_t failures = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        if (tests[i].run()) { ++failures; fprintf(stderr, "FAIL %s\n", tests[i].name); }
    }
    printf("FMP: %zu tests, %zu failures\n", sizeof(tests) / sizeof(tests[0]), failures);
    return failures ? 1 : 0;
}
