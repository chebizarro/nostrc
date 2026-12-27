#include <nostr/facade.h>
#include <nostr/nip17/nip17.h>
#include "nostr-event.h"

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

static char *rumor_json(NostrEvent *rumor) {
    char id[65];
    if (nostr_event_compute_id(rumor, id) != NOSTR_EVENT_VALIDATION_OK) return NULL;
    NostrEvent wire = *rumor;
    wire.id = id;
    return nostr_event_serialize_compact(&wire);
}

int main(void) {
    NostrEvent *rumor = nostr_nip17_create_rumor(PK1, PK2, "message \xc3\xa9", 1);
    CHECK(rumor);
    NostrEvent *seal = nostr_nip17_create_seal(rumor, SK1, PK2);
    CHECK(seal);
    NostrEvent *wrap = nostr_nip17_create_gift_wrap(seal, PK2);
    CHECK(wrap);
    char *w = nostr_event_serialize_compact(wrap);
    char *s = nostr_event_serialize_compact(seal);
    char *r = rumor_json(rumor);
    CHECK(w && s && r);
    char *verified_seal = NULL, *out = NULL;
    CHECK(nf_nip59_verify_seal(w, PK2, s, &verified_seal) == NF_OK && verified_seal);
    CHECK(nf_nip59_verify_rumor(verified_seal, PK2, 14, r, &out) == NF_OK && out);
    CHECK(!strcmp(r, out));
    nf_free(out);

    CHECK(nf_nip59_verify_seal(w, PK1, s, &out) == NF_INVALID && !out);
    CHECK(nf_nip59_verify_seal(s, PK2, s, &out) == NF_INVALID && !out);
    CHECK(nf_nip59_verify_seal(w, PK2, w, &out) == NF_INVALID && !out);
    CHECK(nf_nip59_verify_rumor(verified_seal, PK2, 1451, r, &out) == NF_INVALID && !out);

    char *sig = strstr(s, nostr_event_get_sig(seal));
    CHECK(sig);
    char saved = *sig;
    *sig = saved == '0' ? '1' : '0';
    CHECK(nf_nip59_verify_seal(w, PK2, s, &out) == NF_INVALID && !out);
    CHECK(nf_nip59_verify_rumor(s, PK2, 14, r, &out) == NF_INVALID && !out);
    *sig = saved;
    char *id = strstr(s, seal->id);
    CHECK(id);
    *id = *id == '0' ? '1' : '0';
    CHECK(nf_nip59_verify_seal(w, PK2, s, &out) == NF_INVALID && !out);

    id = strstr(r, "\"id\":\"");
    CHECK(id);
    id += strlen("\"id\":\"");
    *id = *id == '0' ? '1' : '0';
    CHECK(nf_nip59_verify_rumor(verified_seal, PK2, 14, r, &out) == NF_INVALID && !out);

    NostrEvent *wrong_author = nostr_nip17_create_rumor(PK2, PK2, "message", 1);
    NostrEvent *wrong_recipient = nostr_nip17_create_rumor(PK1, PK1, "message", 1);
    CHECK(wrong_author && wrong_recipient);
    char *a = rumor_json(wrong_author);
    char *p = rumor_json(wrong_recipient);
    CHECK(a && p);
    CHECK(nf_nip59_verify_rumor(verified_seal, PK2, 14, a, &out) == NF_INVALID && !out);
    CHECK(nf_nip59_verify_rumor(verified_seal, PK2, 14, p, &out) == NF_INVALID && !out);

    free(a); free(p); free(r); free(s); free(w);
    nf_free(verified_seal);
    nostr_event_free(wrong_author);
    nostr_event_free(wrong_recipient);
    nostr_event_free(wrap);
    nostr_event_free(seal);
    nostr_event_free(rumor);
    puts("remote plaintext verification: PASS");
    return EXIT_SUCCESS;
}
