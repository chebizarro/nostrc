#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <jansson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nostr/nip46/nip46_bunker.h"

static const char *field(json_t *obj, const char *key) {
    return json_string_value(json_object_get(obj, key));
}

int main(int argc, char **argv) {
    assert(argc == 2);
    json_t *root = json_load_file(argv[1], JSON_REJECT_DUPLICATES, NULL);
    assert(root);
    const char *categories[] = { "valid", "broken", "not_fips" };
    const NostrNip46FipsLinkStatus statuses[] = { NOSTR_NIP46_FIPS_LINK_VALID,
        NOSTR_NIP46_FIPS_LINK_BROKEN, NOSTR_NIP46_FIPS_LINK_NOT_FIPS };
    const size_t counts[] = { 14, 45, 6 };
    for (size_t j = 0; j < 3; j++) {
        json_t *array = json_object_get(root, categories[j]);
        assert(json_array_size(array) == counts[j]);
        size_t i;
        json_t *entry;
        json_array_foreach(array, i, entry) {
            const char *uri = j == 2 ? json_string_value(entry) : field(entry, "uri");
            assert(uri);
            NostrNip46FipsLink link;
            if (nostr_nip46_uri_parse_fips_link(uri, &link) != statuses[j]) {
                fprintf(stderr, "unexpected link classification: %s[%zu]\n", categories[j], i);
                return 1;
            }
            if (j == 0) {
                assert(!strcmp(link.signer_hex, field(entry, "signer")));
                assert(!strcmp(link.endpoint.node_npub, field(entry, "node")));
                assert(link.endpoint.port == json_integer_value(json_object_get(entry, "port")));
                const char *secret = field(entry, "secret");
                assert(secret ? link.secret && !strcmp(link.secret, secret) : !link.secret);
                json_t *addrs = json_object_get(entry, "addrs");
                assert(link.n_addrs == json_array_size(addrs));
                for (size_t k = 0; k < link.n_addrs; k++)
                    assert(!strcmp(link.addrs[k], json_string_value(json_array_get(addrs, k))));
            }
            nostr_nip46_uri_fips_link_clear(&link);
        }
    }
    NostrNip46FipsLink link;
    json_t *first = json_array_get(json_object_get(root, "valid"), 0);
    assert(nostr_nip46_uri_parse_fips_link(field(first, "uri"), &link) == NOSTR_NIP46_FIPS_LINK_VALID);
    const char *relays[] = { "wss://relay.example/path?x=1&y=2" };
    const char *secret = "abc+%&9";
    char *uri = NULL;
    assert(!nostr_nip46_bunker_issue_bunker_uri_with_fips(NULL, link.signer_hex,
        relays, 1, secret, &link.endpoint, &uri));
    NostrNip46FipsLink roundtrip;
    assert(nostr_nip46_uri_parse_fips_link(uri, &roundtrip) == NOSTR_NIP46_FIPS_LINK_VALID);
    assert(!strcmp(link.signer_hex, roundtrip.signer_hex));
    assert(!strcmp(link.endpoint.node_npub, roundtrip.endpoint.node_npub));
    assert(link.endpoint.port == roundtrip.endpoint.port);
    assert(roundtrip.n_addrs == 0 && !strcmp(secret, roundtrip.secret));
    NostrNip46BunkerURI legacy;
    assert(!nostr_nip46_uri_parse_bunker(uri, &legacy));
    assert(legacy.n_relays == 1 && !strcmp(legacy.relays[0], relays[0]) && !strcmp(secret, legacy.secret));
    nostr_nip46_uri_bunker_free(&legacy);
    free(uri);

    char buf[256];
    snprintf(buf, sizeof(buf), "bunker:%s?%%66IPS=%s&FIPS%%5fPort=4846&%%53ecret=a%%2Bb",
             link.signer_hex, link.endpoint.node_npub);
    nostr_nip46_uri_fips_link_clear(&roundtrip);
    assert(nostr_nip46_uri_parse_fips_link(buf, &roundtrip) == NOSTR_NIP46_FIPS_LINK_VALID);
    assert(!strcmp(roundtrip.secret, "a+b") && roundtrip.endpoint.port == 4846);
    snprintf(buf, sizeof(buf), "bunker://%s?unknown=%%zz&fips=%s&fips_port=80",
             link.signer_hex, link.endpoint.node_npub);
    assert(nostr_nip46_uri_parse_fips_link(buf, NULL) == NOSTR_NIP46_FIPS_LINK_BROKEN);
    assert(!nostr_nip46_uri_parse_bunker(buf, &legacy));
    nostr_nip46_uri_bunker_free(&legacy);
    link.endpoint.port = 0;
    assert(nostr_nip46_bunker_issue_bunker_uri_with_fips(NULL, link.signer_hex,
        relays, 1, secret, &link.endpoint, &uri) == -1 && !uri);
    nostr_nip46_uri_fips_link_clear(&roundtrip);
    nostr_nip46_uri_fips_link_clear(&link);
    json_decref(root);
    puts("14 valid, 45 broken, 6 not-FIPS; dual-link round trip passed");
    return 0;
}
