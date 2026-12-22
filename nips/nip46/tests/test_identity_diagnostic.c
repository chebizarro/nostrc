#include "nostr/nip46/nip46_bunker.h"
#include "nostr/nip46/nip46_client.h"
#include "nostr-keys.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static void refuse(NostrNip46BunkerRequest *request, void *unused) {
    (void)unused;
    nostr_nip46_bunker_request_complete(request, NULL, "denied:\nfixture");
}

int main(int argc, char **argv) {
    CHECK(argc == 3);
    const char *client_key = "0000000000000000000000000000000000000000000000000000000000000002";
    const char *remote_key = "0000000000000000000000000000000000000000000000000000000000000003";
    char *remote = nostr_key_get_public(remote_key);
    CHECK(remote);
    const struct {
        const char *path;
        NostrNip46IdentityOutcome outcome;
        NostrNip46RelayOutcome relay;
        const char *reason;
    } cases[] = {
        {"unavailable", NOSTR_NIP46_IDENTITY_TRANSPORT, NOSTR_NIP46_RELAY_NOT_REACHED, "WebSocket"},
        {"diag-ok", NOSTR_NIP46_IDENTITY_UNANSWERED, NOSTR_NIP46_RELAY_ACCEPTED, ""},
        {"diag-auth", NOSTR_NIP46_IDENTITY_REJECTED, NOSTR_NIP46_RELAY_REJECTED, "auth-required:"},
        {"diag-silent", NOSTR_NIP46_IDENTITY_NO_OK, NOSTR_NIP46_RELAY_NO_OK, "relay OK"},
        {"diag-signer", NOSTR_NIP46_IDENTITY_SIGNER_ERROR, NOSTR_NIP46_RELAY_ACCEPTED, ""},
    };
    for (size_t i = 0; i < sizeof(cases)/sizeof(*cases); i++) {
        char url[256];
        snprintf(url, sizeof(url), "%s/%s", argv[1], cases[i].path);
        const char *relays[] = {url};
        NostrNip46Session *bunker = NULL;
        if (cases[i].outcome == NOSTR_NIP46_IDENTITY_SIGNER_ERROR) {
            unsigned char sk[32] = {0};
            sk[31] = 3;
            bunker = nostr_nip46_bunker_new(NULL);
            CHECK(bunker && !nostr_nip46_bunker_set_transport_key(bunker, sk));
            CHECK(!nostr_nip46_bunker_set_request_handler(bunker, refuse, NULL));
            CHECK(!nostr_nip46_bunker_listen(bunker, relays, 1));
        }
        NostrNip46Session *client = nostr_nip46_client_new();
        CHECK(client && !nostr_nip46_client_set_secret(client, client_key));
        CHECK(!nostr_nip46_client_set_signer_pubkey(client, remote));
        CHECK(!nostr_nip46_session_set_relays(client, relays, 1));
        nostr_nip46_client_set_timeout(client, 4500);
        NostrNip46IdentityDiagnostic d;
        char *key = NULL;
        CHECK(nostr_nip46_client_get_public_key_rpc_diagnostic(client, NULL, &key, &d) != 0 && !key);
        fprintf(stderr, "%s: %d %s\n", cases[i].path, (int)d.outcome, d.relays[0].reason);
        CHECK(d.outcome == cases[i].outcome && d.relay_count == 1 && !d.relays_truncated);
        CHECK(d.relays[0].outcome == cases[i].relay && !strcmp(d.relays[0].origin, argv[1]));
        CHECK(strstr(d.relays[0].reason, cases[i].reason));
        if (bunker) {
            CHECK(!strcmp(d.signer_error, "denied:?fixture"));
            nostr_nip46_bunker_stop(bunker);
            nostr_nip46_session_free(bunker);
        } else {
            CHECK(!d.signer_error[0]);
        }
        nostr_nip46_session_free(client);
    }
    const char *tls_relays[] = {argv[2]};
    NostrNip46Session *tls = nostr_nip46_client_new();
    CHECK(tls && !nostr_nip46_client_set_secret(tls, client_key));
    CHECK(!nostr_nip46_client_set_signer_pubkey(tls, remote));
    CHECK(!nostr_nip46_session_set_relays(tls, tls_relays, 1));
    nostr_nip46_client_set_timeout(tls, 3500);
    NostrNip46IdentityDiagnostic d;
    char *key = NULL;
    CHECK(nostr_nip46_client_get_public_key_rpc_diagnostic(tls, NULL, &key, &d) != 0 && !key);
    CHECK(d.outcome == NOSTR_NIP46_IDENTITY_TRANSPORT && d.relay_count == 1);
    CHECK(!strcmp(d.relays[0].origin, argv[2]));
    fprintf(stderr, "TLS: %s\n", d.relays[0].reason);
    CHECK(strstr(d.relays[0].reason, "SSL") || strstr(d.relays[0].reason, "TLS"));
    nostr_nip46_session_free(tls);
    free(remote);
    return 0;
}
