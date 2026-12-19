#ifndef NOSTR_NIP46_URI_H
#define NOSTR_NIP46_URI_H

#include <nostr/nip46/export.h>

#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* bunker://<rs-pubkey>?relay=...&secret=... */
typedef struct {
    char *remote_signer_pubkey_hex; /* required */
    char **relays; size_t n_relays; /* optional */
    char *secret; /* optional connect authorization token, never a private key */
} NostrNip46BunkerURI;

/* Strict FIPS view, separate from the ABI-stable legacy relay parser. */
typedef struct {
    char node_npub[64];
    uint16_t port;
} NostrNip46FipsEndpoint;

typedef struct {
    char signer_hex[65];
    NostrNip46FipsEndpoint endpoint;
    char *addrs[4]; /* validated legacy hints, never dialed */
    size_t n_addrs;
    char *secret;
} NostrNip46FipsLink;

typedef enum {
    NOSTR_NIP46_FIPS_LINK_VALID = 0,
    NOSTR_NIP46_FIPS_LINK_BROKEN = -1,
    NOSTR_NIP46_FIPS_LINK_NOT_FIPS = 1
} NostrNip46FipsLinkStatus;

/* out may be NULL for classification only. Otherwise provide fresh storage;
 * VALID transfers owned fields, other results leave it zeroed. Never fall back
 * to a relay on BROKEN when selecting a route from a FIPS-aware consumer. */
NOSTR_NIP46_API NostrNip46FipsLinkStatus nostr_nip46_uri_parse_fips_link(
    const char *uri, NostrNip46FipsLink *out);
NOSTR_NIP46_API void nostr_nip46_uri_fips_link_clear(NostrNip46FipsLink *link);

/* nostrconnect://<client-pubkey>?relay=...&secret=...&perms=...&name=...&url=...&image=... */
typedef struct {
    char *client_pubkey_hex; /* required */
    char **relays; size_t n_relays; /* optional */
    char *secret; /* optional connect authorization token, never a private key */
    char *perms_csv; /* optional */
    char *name; char *url; char *image; /* optional */
} NostrNip46ConnectURI;

/* Both parsers return relays == NULL and n_relays == 0 when no relays are
 * present. Otherwise relays contains n_relays owned strings followed by NULL;
 * the terminator is not included in n_relays. Release with the matching free
 * function below. Caller-populated structs (including build_connect input)
 * need only provide n_relays entries, not a terminator. */
NOSTR_NIP46_API int nostr_nip46_uri_parse_bunker(const char *uri, NostrNip46BunkerURI *out);
NOSTR_NIP46_API int nostr_nip46_uri_parse_connect(const char *uri, NostrNip46ConnectURI *out);

/* nostrc-z1fb Phase 1: build a nostrconnect:// URI from a caller-populated
 * NostrNip46ConnectURI. Percent-encodes every value (relay URLs, secret,
 * perms, name, url, image); the client_pubkey_hex is emitted verbatim.
 *
 * Requires: in->client_pubkey_hex non-NULL and hex-valid. Any relay whose
 * pointer is NULL is skipped. The caller owns *out_uri (free() when done).
 * The URI is NEVER logged automatically because it embeds the connect
 * secret; treat it as sensitive at every callsite.
 * Returns 0 on success, -1 on error. */
NOSTR_NIP46_API int nostr_nip46_uri_build_connect(const NostrNip46ConnectURI *in, char **out_uri);

NOSTR_NIP46_API void nostr_nip46_uri_bunker_free(NostrNip46BunkerURI *u);
NOSTR_NIP46_API void nostr_nip46_uri_connect_free(NostrNip46ConnectURI *u);

#ifdef __cplusplus
}
#endif

#endif /* NOSTR_NIP46_URI_H */
