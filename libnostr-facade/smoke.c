#include <nostr/facade.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "line %d: %s: %s\n", __LINE__, #c, nf_last_error()); \
    return EXIT_FAILURE; \
} } while (0)

#define PK1 "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798"
#define PK2 "c6047f9441ed7d6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5"
#define SK1 "0000000000000000000000000000000000000000000000000000000000000001"
#define SK2 "0000000000000000000000000000000000000000000000000000000000000002"

static void NOSTR_FACADE_CALL on_frame(void *ctx, uint32_t frame, const char *id,
                                    uint32_t ok, const char *text, uint64_t generation) {
    (void)ctx; (void)frame; (void)id; (void)ok; (void)text; (void)generation;
    abort(); /* This smoke does not dial a relay. */
}

int main(void) {
    CHECK(nf_abi_version() == 2);
    NfUri *uri = NULL;
    char *field = NULL;
    CHECK(nf_uri_parse("invalid", &uri) == NF_INVALID && !uri && *nf_last_error());
    CHECK(nf_uri_parse("bunker://" PK1 "?relay=wss%3A%2F%2Frelay.example&secret=token", &uri) == NF_OK);
    CHECK(!*nf_last_error() && nf_uri_kind(uri) == NF_URI_BUNKER && nf_uri_relay_count(uri) == 1);
    CHECK(nf_uri_get(uri, NF_URI_RELAY, 0, &field) == NF_OK && !strcmp(field, "wss://relay.example"));
    nf_free(field);
    CHECK(nf_uri_get(uri, NF_URI_PUBKEY, 0, &field) == NF_OK && !strcmp(field, PK1));
    nf_free(field);
    nf_uri_free(uri);

    NfSigner *signer = NULL;
    CHECK(nf_signer_bunker("bunker://" PK1 "?relay=wss%3A%2F%2Frelay.example",
                           SK2, 1000, &signer) == NF_OK);
    CHECK(signer);
    nf_signer_free(signer);
    signer = NULL;
    char *invite = NULL;
    const char *relays[] = {"wss://relay.example"};
    CHECK(nf_signer_invite(relays, 1, "sign_event:1", "Fixture", &signer, &invite) == NF_OK);
    CHECK(signer && invite && nf_uri_parse(invite, &uri) == NF_OK);
    CHECK(nf_uri_kind(uri) == NF_URI_NOSTRCONNECT && nf_uri_relay_count(uri) == 1);
    CHECK(nf_uri_get(uri, NF_URI_NAME, 0, &field) == NF_OK && !strcmp(field, "Fixture"));
    nf_free(field);
    nf_uri_free(uri);

    uint8_t *blob = NULL, *again = NULL;
    uint32_t blob_len = 0, again_len = 0;
    CHECK(nf_signer_invite_export(signer, &blob, &blob_len) == NF_OK && blob_len > 1);
    nf_signer_free(signer);
    char *restored = NULL;
    CHECK(nf_signer_invite_import(blob, blob_len - 1, &signer, &restored) == NF_INVALID &&
          !signer && !restored);
    blob[3] ^= 0x80; /* Unknown format version. */
    CHECK(nf_signer_invite_import(blob, blob_len, &signer, &restored) == NF_INVALID &&
          !signer && !restored);
    blob[3] ^= 0x80;
    CHECK(nf_signer_invite_import(blob, blob_len, &signer, &restored) == NF_OK && signer && restored);
    CHECK(!strcmp(invite, restored)); /* Includes requested permissions and name. */
    CHECK(nf_signer_invite_export(signer, &again, &again_len) == NF_OK &&
          again_len == blob_len && !memcmp(again, blob, blob_len));
    nf_secret_free(blob, blob_len);
    nf_secret_free(again, again_len);
    nf_secret_free(invite, (uint32_t)strlen(invite));
    nf_secret_free(restored, (uint32_t)strlen(restored));
    nf_signer_free(signer);

    const char *duplicates[] = {relays[0], relays[0]};
    CHECK(nf_signer_invite(duplicates, 2, NULL, NULL, &signer, &invite) == NF_OK);
    CHECK(nf_signer_invite_export(signer, &blob, &blob_len) == NF_INVALID && !blob && !blob_len);
    nf_secret_free(invite, (uint32_t)strlen(invite));
    nf_signer_free(signer);

    const uint8_t bytes[] = {1, 0, 255};
    uint8_t *plain = NULL;
    uint32_t len = 0;
    char *cipher = NULL;
    CHECK(nf_nip44_encrypt(SK1, PK2, bytes, sizeof(bytes), &cipher) == NF_OK);
    CHECK(nf_nip44_decrypt(SK2, PK1, cipher, &plain, &len) == NF_OK);
    CHECK(len == sizeof(bytes) && !memcmp(plain, bytes, len));
    nf_free(plain);
    nf_free(cipher);

    char *dm = NULL, *outer = NULL, *inner = NULL, *text = NULL, *sender = NULL;
    CHECK(nf_nip17_wrap(SK1, PK2, "hello \xc3\xa9", &dm) == NF_OK);
    CHECK(nf_nip59_wrap(dm, PK2, &outer) == NF_OK);
    CHECK(nf_nip59_unwrap(outer, SK2, &inner) == NF_OK);
    CHECK(nf_nip17_unwrap(inner, SK1, &text, &sender) != NF_OK && !text && !sender);
    CHECK(nf_nip17_unwrap(inner, SK2, &text, &sender) == NF_OK);
    CHECK(!strcmp(text, "hello \xc3\xa9") && !strcmp(sender, PK1));
    nf_free(sender);
    nf_free(text);
    nf_free(inner);
    nf_free(outer);
    nf_free(dm);

    NfRelay *relay = NULL;
    CHECK(nf_relay_new("https://relay.example", on_frame, NULL, &relay) == NF_INVALID && !relay);
    CHECK(nf_relay_new("wss://relay.example", on_frame, NULL, &relay) == NF_OK);
    CHECK(nf_relay_subscribe(relay, "{}") == NF_INVALID);
    nf_relay_free(relay);
    puts("nostr-facade ABI 2 and ABI 1 entrypoints smoke: PASS");
    return EXIT_SUCCESS;
}
