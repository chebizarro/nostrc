/**
 * NIP-17 Test Suite
 *
 * Tests for gift-wrapped direct messages
 */

/* assert()s with side effects below: keep them in any build type. */
#undef NDEBUG

#include "nostr/nip17/nip17.h"
#include "nostr/nip44/nip44.h"
#include "nostr-utils.h"
#include "nostr-event.h"
#include "nostr-keys.h"
#include "nostr-kinds.h"
#include "nostr-tag.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Test keys - generated for testing only */
static const char *ALICE_SK = NULL;
static const char *ALICE_PK = NULL;
static const char *BOB_SK = NULL;
static const char *BOB_PK = NULL;

static void setup_keys(void) {
    /* Generate fresh keypairs for each test run */
    ALICE_SK = nostr_key_generate_private();
    assert(ALICE_SK != NULL);
    ALICE_PK = nostr_key_get_public(ALICE_SK);
    assert(ALICE_PK != NULL);

    BOB_SK = nostr_key_generate_private();
    assert(BOB_SK != NULL);
    BOB_PK = nostr_key_get_public(BOB_SK);
    assert(BOB_PK != NULL);

    printf("Test keys generated\n");
}

static void cleanup_keys(void) {
    free((void *)ALICE_SK);
    free((void *)ALICE_PK);
    free((void *)BOB_SK);
    free((void *)BOB_PK);
}

static void test_create_rumor(void) {
    printf("Testing rumor creation...\n");

    NostrEvent *rumor = nostr_nip17_create_rumor(ALICE_PK, BOB_PK,
                                                  "Hello Bob!", 0);
    assert(rumor != NULL);

    /* Check kind */
    assert(nostr_event_get_kind(rumor) == NOSTR_KIND_DIRECT_MESSAGE);

    /* Check pubkey */
    assert(strcmp(nostr_event_get_pubkey(rumor), ALICE_PK) == 0);

    /* Check content */
    assert(strcmp(nostr_event_get_content(rumor), "Hello Bob!") == 0);

    /* Rumor should NOT be signed */
    assert(nostr_event_get_sig(rumor) == NULL);

    nostr_event_free(rumor);
    printf("  OK: rumor created correctly\n");
}

/* SHA256 of the literal NIP-01 [0,pubkey,time,kind,tags,content] array,
 * independently generated with Python stdlib JSON/UTF-8 + hashlib. Includes
 * escaping and non-ASCII text so a self-consistent C-only roundtrip is not proof. */
static void test_rumor_canonical_vector(void) {
    const char *sender = "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798";
    const char *recipient = "c6047f9441ed7d6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5";
    const char *expected = "d922a259cc1853e89f58da35e906d5759d20ac7141c90d40b304f0d358803692";
    NostrEvent *rumor = nostr_nip17_create_rumor(sender, recipient,
        "quote:\" slash:\\ tab:\t line:\n snowman:☃", 1700000000);
    assert(rumor && !rumor->id && !rumor->sig);
    /* Public test-vector scalars only, never fixture/production key inputs. */
    const char *sender_sk = "0000000000000000000000000000000000000000000000000000000000000001";
    const char *recipient_sk = "0000000000000000000000000000000000000000000000000000000000000002";
    NostrEvent *seal = nostr_nip17_create_seal(rumor, sender_sk, recipient);
    assert(seal && !rumor->id); /* template ownership is unchanged */
    NostrEvent *opened = nostr_nip17_unwrap_seal(seal, recipient_sk);
    assert(opened && opened->id && strcmp(opened->id, expected) == 0 && !opened->sig);
    assert(nostr_event_validate_id(opened, NULL) == NOSTR_EVENT_VALIDATION_OK);
    char *wire = nostr_event_serialize_compact(opened);
    assert(wire && strstr(wire, expected) && !strstr(wire, "\"sig\""));
    free(wire);
    nostr_event_free(opened);
    nostr_event_free(seal);
    nostr_event_free(rumor);
    printf("  OK: independent canonical unsigned rumor vector\n");
}

static void test_rumor_identity_refusals(void) {
    for (int variant = 0; variant < 4; variant++) {
        NostrEvent *rumor = nostr_nip17_create_rumor(ALICE_PK, BOB_PK, "identity", 1700000000);
        assert(rumor && !rumor->id);
        rumor->id = nostr_event_get_id(rumor);
        assert(rumor->id);
        NostrEvent *seal = nostr_nip17_create_seal(rumor, ALICE_SK, BOB_PK);
        assert(seal);
        if (variant == 0) { free(rumor->id); rumor->id = NULL; }
        if (variant == 1) { free(rumor->id); rumor->id = strdup("0000000000000000000000000000000000000000000000000000000000000000"); }
        if (variant == 2) nostr_event_set_content(rumor, "tampered after hashing");
        if (variant == 3) assert(nostr_event_sign(rumor, ALICE_SK) == 0);
        if (variant == 0) {
            /* Caller templates keep their ownership, but emitted wire is complete. */
            NostrEvent *normalized = nostr_nip17_create_seal(rumor, ALICE_SK, BOB_PK);
            assert(normalized && !rumor->id);
            NostrEvent *valid = nostr_nip17_unwrap_seal(normalized, BOB_SK);
            assert(valid && valid->id && !valid->sig);
            assert(nostr_event_validate_id(valid, NULL) == NOSTR_EVENT_VALIDATION_OK);
            nostr_event_free(valid);
            nostr_event_free(normalized);
        } else {
            assert(nostr_nip17_create_seal(rumor, ALICE_SK, BOB_PK) == NULL);
        }
        /* A real authenticated seal cannot bless missing/zero/stale IDs or a
         * signed inner event. Construct the bad plaintext below the honest API. */
        char *json = nostr_event_serialize_compact(rumor);
        assert(json);
        uint8_t sender[32], recipient[32];
        assert(nostr_hex2bin(sender, ALICE_SK, sizeof(sender)));
        assert(nostr_hex2bin(recipient, BOB_PK, sizeof(recipient)));
        char *encrypted = NULL;
        assert(nostr_nip44_encrypt_v2(sender, recipient, (const uint8_t *)json,
                                     strlen(json), &encrypted) == 0 && encrypted);
        memset(sender, 0, sizeof(sender));
        nostr_event_set_content(seal, encrypted);
        assert(nostr_event_sign(seal, ALICE_SK) == 0);
        assert(nostr_nip17_unwrap_seal(seal, BOB_SK) == NULL);
        free(json);
        free(encrypted);
        nostr_event_free(rumor);
        nostr_event_free(seal);
    }
    printf("  OK: malformed rumor identities and signed rumors refused\n");
}

static void test_create_seal(void) {
    printf("Testing seal creation...\n");

    NostrEvent *rumor = nostr_nip17_create_rumor(ALICE_PK, BOB_PK,
                                                  "Secret message", 0);
    assert(rumor != NULL);

    NostrEvent *seal = nostr_nip17_create_seal(rumor, ALICE_SK, BOB_PK);
    assert(seal != NULL);

    /* Check kind */
    assert(nostr_event_get_kind(seal) == NOSTR_KIND_SEAL);

    /* Check pubkey is Alice's */
    assert(strcmp(nostr_event_get_pubkey(seal), ALICE_PK) == 0);

    /* Seal should be signed */
    assert(nostr_event_get_sig(seal) != NULL);

    /* Signature should verify */
    assert(nostr_event_check_signature(seal));

    /* Content should be encrypted (base64) */
    const char *content = nostr_event_get_content(seal);
    assert(content != NULL);
    assert(strlen(content) > 0);

    nostr_event_free(rumor);
    nostr_event_free(seal);
    printf("  OK: seal created and signed correctly\n");
}

static void test_create_gift_wrap(void) {
    printf("Testing gift wrap creation...\n");

    NostrEvent *rumor = nostr_nip17_create_rumor(ALICE_PK, BOB_PK,
                                                  "Wrapped message", 0);
    assert(rumor != NULL);

    NostrEvent *seal = nostr_nip17_create_seal(rumor, ALICE_SK, BOB_PK);
    assert(seal != NULL);

    NostrEvent *gift_wrap = nostr_nip17_create_gift_wrap(seal, BOB_PK);
    assert(gift_wrap != NULL);

    /* Check kind */
    assert(nostr_event_get_kind(gift_wrap) == NOSTR_KIND_GIFT_WRAP);

    /* Pubkey should be ephemeral (not Alice's) */
    assert(strcmp(nostr_event_get_pubkey(gift_wrap), ALICE_PK) != 0);

    /* Gift wrap should be signed */
    assert(nostr_event_get_sig(gift_wrap) != NULL);
    assert(nostr_event_check_signature(gift_wrap));

    /* Should validate */
    assert(nostr_nip17_validate_gift_wrap(gift_wrap));

    nostr_event_free(rumor);
    nostr_event_free(seal);
    nostr_event_free(gift_wrap);
    printf("  OK: gift wrap created with ephemeral key\n");
}

static void test_wrap_dm_convenience(void) {
    printf("Testing wrap_dm convenience function...\n");

    NostrEvent *gift_wrap = nostr_nip17_wrap_dm(ALICE_SK, BOB_PK,
                                                 "Convenient message");
    assert(gift_wrap != NULL);

    assert(nostr_event_get_kind(gift_wrap) == NOSTR_KIND_GIFT_WRAP);
    assert(nostr_event_check_signature(gift_wrap));
    assert(nostr_nip17_validate_gift_wrap(gift_wrap));

    nostr_event_free(gift_wrap);
    printf("  OK: wrap_dm creates valid gift wrap\n");
}

static void test_unwrap_gift_wrap(void) {
    printf("Testing gift wrap unwrapping...\n");

    NostrEvent *gift_wrap = nostr_nip17_wrap_dm(ALICE_SK, BOB_PK,
                                                 "Message to unwrap");
    assert(gift_wrap != NULL);

    /* Bob unwraps the gift wrap */
    NostrEvent *seal = nostr_nip17_unwrap_gift_wrap(gift_wrap, BOB_SK);
    assert(seal != NULL);

    /* Should be a seal */
    assert(nostr_event_get_kind(seal) == NOSTR_KIND_SEAL);

    /* Seal should be from Alice */
    assert(strcmp(nostr_event_get_pubkey(seal), ALICE_PK) == 0);

    /* Seal signature should verify */
    assert(nostr_event_check_signature(seal));

    nostr_event_free(gift_wrap);
    nostr_event_free(seal);
    printf("  OK: gift wrap unwrapped to seal\n");
}

static void test_unwrap_seal(void) {
    printf("Testing seal unwrapping...\n");

    NostrEvent *gift_wrap = nostr_nip17_wrap_dm(ALICE_SK, BOB_PK,
                                                 "Deep message");
    assert(gift_wrap != NULL);

    NostrEvent *seal = nostr_nip17_unwrap_gift_wrap(gift_wrap, BOB_SK);
    assert(seal != NULL);

    /* Bob unwraps the seal */
    NostrEvent *rumor = nostr_nip17_unwrap_seal(seal, BOB_SK);
    assert(rumor != NULL);

    /* Should be a DM rumor */
    assert(nostr_event_get_kind(rumor) == NOSTR_KIND_DIRECT_MESSAGE);

    /* Content should match */
    assert(strcmp(nostr_event_get_content(rumor), "Deep message") == 0);

    /* Pubkey should be Alice's */
    assert(strcmp(nostr_event_get_pubkey(rumor), ALICE_PK) == 0);

    nostr_event_free(gift_wrap);
    nostr_event_free(seal);
    nostr_event_free(rumor);
    printf("  OK: seal unwrapped to rumor\n");
}

static void test_decrypt_dm_roundtrip(void) {
    printf("Testing full decrypt_dm roundtrip...\n");

    const char *original_msg = "Hello Bob, this is a secret message from Alice!";

    /* Alice creates a DM for Bob */
    NostrEvent *gift_wrap = nostr_nip17_wrap_dm(ALICE_SK, BOB_PK, original_msg);
    assert(gift_wrap != NULL);

    /* Bob decrypts the DM */
    char *content = NULL;
    char *sender_pk = NULL;

    int rc = nostr_nip17_decrypt_dm(gift_wrap, BOB_SK, &content, &sender_pk);
    assert(rc == 0);
    assert(content != NULL);
    assert(sender_pk != NULL);

    /* Verify content matches */
    assert(strcmp(content, original_msg) == 0);

    /* Verify sender is Alice */
    assert(strcmp(sender_pk, ALICE_PK) == 0);

    free(content);
    free(sender_pk);
    nostr_event_free(gift_wrap);
    printf("  OK: full roundtrip successful\n");
}

static void test_decrypt_dm_ex_rumor_time(void) {
    printf("Testing decrypt_dm_ex returns the rumor's real created_at...\n");

    int64_t before = (int64_t)time(NULL);
    NostrEvent *gift_wrap = nostr_nip17_wrap_dm(ALICE_SK, BOB_PK, "timed");
    int64_t after = (int64_t)time(NULL);
    assert(gift_wrap != NULL);

    char *content = NULL;
    char *sender_pk = NULL;
    int64_t rumor_at = 0;
    int rc = nostr_nip17_decrypt_dm_ex(gift_wrap, BOB_SK, &content, &sender_pk,
                                       &rumor_at);
    assert(rc == 0);
    assert(strcmp(content, "timed") == 0);
    assert(strcmp(sender_pk, ALICE_PK) == 0);
    /* The outer created_at is randomized into the past; the rumor's is not. */
    assert(rumor_at >= before && rumor_at <= after);

    free(content);
    free(sender_pk);
    nostr_event_free(gift_wrap);
    printf("  OK: rumor created_at returned\n");
}

static void test_wrong_recipient_fails(void) {
    printf("Testing wrong recipient cannot decrypt...\n");

    /* Alice sends to Bob */
    NostrEvent *gift_wrap = nostr_nip17_wrap_dm(ALICE_SK, BOB_PK,
                                                 "Only for Bob");
    assert(gift_wrap != NULL);

    /* Alice (wrong recipient) tries to decrypt */
    char *content = NULL;
    int rc = nostr_nip17_decrypt_dm(gift_wrap, ALICE_SK, &content, NULL);

    /* Should fail */
    assert(rc != 0);
    assert(content == NULL);

    nostr_event_free(gift_wrap);
    printf("  OK: wrong recipient cannot decrypt\n");
}

static void test_rumor_recipient_binding(void) {
    for (int matches = 0; matches <= 1; matches++) {
        NostrEvent *rumor = nostr_nip17_create_rumor(ALICE_PK, ALICE_PK, "Group DM", 0);
        assert(rumor);
        if (matches) {
            NostrTags *tags = nostr_tags_new(2, nostr_tag_new("p", ALICE_PK, NULL),
                                               nostr_tag_new("p", BOB_PK, NULL));
            assert(tags);
            nostr_event_set_tags(rumor, tags);
        }
        /* Both envelopes really are encrypted to Bob, even when his tag is absent. */
        NostrEvent *seal = nostr_nip17_create_seal(rumor, ALICE_SK, BOB_PK);
        assert(seal);
        NostrEvent *wrap = nostr_nip17_create_gift_wrap(seal, BOB_PK);
        assert(wrap);
        char *content = NULL, *author = NULL;
        int rc = nostr_nip17_decrypt_dm(wrap, BOB_SK, &content, &author);
        if (matches) {
            assert(rc == 0 && !strcmp(content, "Group DM") && !strcmp(author, ALICE_PK));
        } else {
            assert(rc != 0 && !content && !author);
        }
        free(content);
        free(author);
        nostr_event_free(wrap);
        nostr_event_free(seal);
        nostr_event_free(rumor);
    }
}

static void test_validate_gift_wrap(void) {
    printf("Testing gift wrap validation...\n");

    NostrEvent *gift_wrap = nostr_nip17_wrap_dm(ALICE_SK, BOB_PK, "Test");
    assert(gift_wrap != NULL);

    assert(nostr_nip17_validate_gift_wrap(gift_wrap));

    /* Invalid: wrong kind */
    nostr_event_set_kind(gift_wrap, NOSTR_KIND_TEXT_NOTE);
    assert(!nostr_nip17_validate_gift_wrap(gift_wrap));

    nostr_event_free(gift_wrap);
    printf("  OK: validation works correctly\n");
}

static void test_validate_seal(void) {
    printf("Testing seal validation...\n");

    NostrEvent *rumor = nostr_nip17_create_rumor(ALICE_PK, BOB_PK, "Test", 0);
    assert(rumor != NULL);

    NostrEvent *seal = nostr_nip17_create_seal(rumor, ALICE_SK, BOB_PK);
    assert(seal != NULL);

    /* Valid seal */
    assert(nostr_nip17_validate_seal(seal, NULL));

    /* Valid seal with matching rumor */
    assert(nostr_nip17_validate_seal(seal, rumor));

    /* Invalid: mismatched pubkey */
    NostrEvent *bad_rumor = nostr_nip17_create_rumor(BOB_PK, ALICE_PK, "Test", 0);
    assert(!nostr_nip17_validate_seal(seal, bad_rumor));

    nostr_event_free(rumor);
    nostr_event_free(seal);
    nostr_event_free(bad_rumor);
    printf("  OK: seal validation works correctly\n");
}

/* ---- DM Relay Preferences Tests ---- */

static void test_create_dm_relay_list(void) {
    printf("Testing DM relay list creation...\n");

    const char *relays[] = {
        "wss://relay1.example.com",
        "wss://relay2.example.com",
        "wss://relay3.example.com",
        NULL
    };

    NostrEvent *event = nostr_nip17_create_dm_relay_list(relays, ALICE_SK);
    assert(event != NULL);

    /* Check kind is 10050 */
    assert(nostr_event_get_kind(event) == 10050);

    /* Check pubkey is Alice's */
    assert(strcmp(nostr_event_get_pubkey(event), ALICE_PK) == 0);

    /* Check signature */
    assert(nostr_event_check_signature(event));

    /* Content should be empty */
    const char *content = nostr_event_get_content(event);
    assert(content != NULL && strlen(content) == 0);

    nostr_event_free(event);
    printf("  OK: DM relay list event created correctly\n");
}

static void test_unsigned_dm_relay_list(void) {
    const char *relays[] = {"wss://nos.lol", "wss://relay.nostr.band", "wss://nos.lol", NULL};
    NostrEvent *signed_event = nostr_nip17_create_dm_relay_list(relays, ALICE_SK);
    assert(signed_event);
    NostrEvent *event = nostr_nip17_build_dm_relay_list_unsigned(
        relays, ALICE_PK, nostr_event_get_created_at(signed_event));
    assert(event && !nostr_event_get_sig(event));
    char before[65], after[65];
    assert(nostr_event_compute_id(event, before) == NOSTR_EVENT_VALIDATION_OK);
    assert(nostr_event_compute_id(signed_event, after) == NOSTR_EVENT_VALIDATION_OK);
    assert(!strcmp(before, after));
    /* External-signer fake: only the caller sees the secret. */
    assert(!nostr_event_sign(event, ALICE_SK));
    assert(nostr_event_check_signature(event));
    assert(nostr_event_compute_id(event, after) == NOSTR_EVENT_VALIDATION_OK);
    assert(!strcmp(before, after));
    NostrDmRelayList *parsed = nostr_nip17_parse_dm_relay_list(event);
    assert(parsed && parsed->count == 3);
    for (size_t i = 0; i < parsed->count; i++) assert(!strcmp(parsed->relays[i], relays[i]));
    nostr_nip17_free_dm_relay_list(parsed);
    nostr_event_free(event);
    nostr_event_free(signed_event);
    const char *empty[] = {NULL}, *bad[] = {"", NULL};
    assert(!nostr_nip17_build_dm_relay_list_unsigned(NULL, ALICE_PK, 0));
    assert(!nostr_nip17_build_dm_relay_list_unsigned(empty, ALICE_PK, 0));
    assert(!nostr_nip17_build_dm_relay_list_unsigned(bad, ALICE_PK, 0));
    assert(!nostr_nip17_build_dm_relay_list_unsigned(relays, NULL, 0));
    assert(!nostr_nip17_build_dm_relay_list_unsigned(relays, "bad", 0));
    assert(!nostr_nip17_build_dm_relay_list_unsigned(relays, ALICE_PK, -1));
    assert(!nostr_nip17_create_dm_relay_list(relays, NULL));
    event = nostr_nip17_build_dm_relay_list_unsigned(relays, ALICE_PK, 0);
    assert(event);
    nostr_event_set_kind(event, 1);
    assert(!nostr_nip17_parse_dm_relay_list(event));
    nostr_event_set_kind(event, NOSTR_KIND_DM_RELAY_LIST);
    nostr_event_set_tags(event, nostr_tags_new(0));
    nostr_tags_append(nostr_event_get_tags(event), nostr_tag_new("relay", NULL));
    assert(!nostr_nip17_parse_dm_relay_list(event));
    nostr_event_free(event);
}

static void test_parse_dm_relay_list(void) {
    printf("Testing DM relay list parsing...\n");

    const char *relays[] = {
        "wss://dm.relay1.com",
        "wss://dm.relay2.com",
        NULL
    };

    NostrEvent *event = nostr_nip17_create_dm_relay_list(relays, ALICE_SK);
    assert(event != NULL);

    NostrDmRelayList *list = nostr_nip17_parse_dm_relay_list(event);
    assert(list != NULL);

    /* Check count */
    assert(list->count == 2);

    /* Check relay URLs */
    assert(strcmp(list->relays[0], "wss://dm.relay1.com") == 0);
    assert(strcmp(list->relays[1], "wss://dm.relay2.com") == 0);
    assert(list->relays[2] == NULL);  /* NULL terminated */

    nostr_nip17_free_dm_relay_list(list);
    nostr_event_free(event);
    printf("  OK: DM relay list parsed correctly\n");
}

static void test_dm_relay_list_roundtrip(void) {
    printf("Testing DM relay list roundtrip...\n");

    const char *original_relays[] = {
        "wss://inbox.nostr.example",
        "wss://dm-only.relay.io",
        "wss://private.messages.net",
        NULL
    };

    /* Create and parse */
    NostrEvent *event = nostr_nip17_create_dm_relay_list(original_relays, BOB_SK);
    assert(event != NULL);

    NostrDmRelayList *list = nostr_nip17_parse_dm_relay_list(event);
    assert(list != NULL);
    assert(list->count == 3);

    /* Verify all relays match */
    for (size_t i = 0; i < 3; i++) {
        assert(strcmp(list->relays[i], original_relays[i]) == 0);
    }

    nostr_nip17_free_dm_relay_list(list);
    nostr_event_free(event);
    printf("  OK: DM relay list roundtrip successful\n");
}

static void test_get_dm_relays_defaults(void) {
    printf("Testing DM relay fallback to defaults...\n");

    const char *defaults[] = {
        "wss://default1.relay.com",
        "wss://default2.relay.com",
        NULL
    };

    /* With NULL event, should return defaults */
    NostrDmRelayList *list = nostr_nip17_get_dm_relays_from_event(NULL, defaults);
    assert(list != NULL);
    assert(list->count == 2);
    assert(strcmp(list->relays[0], "wss://default1.relay.com") == 0);
    assert(strcmp(list->relays[1], "wss://default2.relay.com") == 0);

    nostr_nip17_free_dm_relay_list(list);

    /* With NULL event and NULL defaults, should return NULL */
    list = nostr_nip17_get_dm_relays_from_event(NULL, NULL);
    assert(list == NULL);

    printf("  OK: DM relay defaults work correctly\n");
}

/* nostrc-ehyf: seal and wrap times came from uninitialised stack bytes.
 * Over many DMs both layers are inside [now - 2d, now), are not at the send
 * time, and spread over the window. */
static void test_timestamps_randomized(void) {
    printf("Testing seal/gift wrap timestamps are randomized...\n");

    enum { DMS = 100 };
    const int64_t two_days = 2 * 24 * 60 * 60;
    int64_t lo[2] = { INT64_MAX, INT64_MAX }, hi[2] = { INT64_MIN, INT64_MIN };
    int recent = 0;

    for (int i = 0; i < DMS; i++) {
        int64_t before = (int64_t)time(NULL);
        NostrEvent *wrap = nostr_nip17_wrap_dm(ALICE_SK, BOB_PK, "when?");
        int64_t after = (int64_t)time(NULL);
        assert(wrap != NULL);
        NostrEvent *seal = nostr_nip17_unwrap_gift_wrap(wrap, BOB_SK);
        assert(seal != NULL);

        int64_t t[2] = { nostr_event_get_created_at(wrap), nostr_event_get_created_at(seal) };
        for (int k = 0; k < 2; k++) {
            assert(t[k] < after);
            assert(t[k] >= before - two_days);
            if (t[k] >= before - 60) recent++;
            if (t[k] < lo[k]) lo[k] = t[k];
            if (t[k] > hi[k]) hi[k] = t[k];
        }
        nostr_event_free(seal);
        nostr_event_free(wrap);
    }

    /* Expect 200 * 60/172800 = 0.07 within a minute of sending. */
    assert(recent <= 2);
    assert(hi[0] - lo[0] > two_days / 2);
    assert(hi[1] - lo[1] > two_days / 2);
    printf("  OK: %d seals and wraps randomized across the window\n", DMS);
}

int main(void) {
    printf("NIP-17 Test Suite\n");
    printf("=================\n\n");

    setup_keys();

    /* Gift wrap tests */
    test_create_rumor();
    test_rumor_canonical_vector();
    test_rumor_identity_refusals();
    test_create_seal();
    test_create_gift_wrap();
    test_wrap_dm_convenience();
    test_unwrap_gift_wrap();
    test_unwrap_seal();
    test_decrypt_dm_roundtrip();
    test_decrypt_dm_ex_rumor_time();
    test_wrong_recipient_fails();
    test_rumor_recipient_binding();
    test_validate_gift_wrap();
    test_validate_seal();
    test_timestamps_randomized();

    /* DM relay preferences tests */
    test_create_dm_relay_list();
    test_unsigned_dm_relay_list();
    test_parse_dm_relay_list();
    test_dm_relay_list_roundtrip();
    test_get_dm_relays_defaults();

    cleanup_keys();

    printf("\n=================\n");
    printf("All tests passed!\n");
    return 0;
}
