#ifndef NOSTR_NIP82_H
#define NOSTR_NIP82_H

#include <nostr/nip82/export.h>
#include <nostr-event.h>
#include <nostr-filter.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NOSTR_NIP82_OUT_OF_SPEC_MIME = 1u << 0,
    NOSTR_NIP82_UNKNOWN_TAG = 1u << 1,
    NOSTR_NIP82_LEGACY_1063 = 1u << 2,
    NOSTR_NIP82_MISSING_RECOMMENDED = 1u << 3
} NostrNip82Conformance;

typedef enum {
    NOSTR_NIP82_UNSUPPORTED,
    NOSTR_NIP82_FLATPAK_BUNDLE, NOSTR_NIP82_APPIMAGE, NOSTR_NIP82_ELF,
    NOSTR_NIP82_DEB, NOSTR_NIP82_ARCHIVE,
    NOSTR_NIP82_APK, NOSTR_NIP82_IPA, NOSTR_NIP82_DMG, NOSTR_NIP82_PKG,
    NOSTR_NIP82_MACH_O, NOSTR_NIP82_MSI, NOSTR_NIP82_PE,
    NOSTR_NIP82_OCI, NOSTR_NIP82_VSIX, NOSTR_NIP82_CRX,
    NOSTR_NIP82_XPI, NOSTR_NIP82_WASM, NOSTR_NIP82_WEB_BUNDLE
} NostrNip82InstallMethod;

/* Parsed values own their strings and tag lists. Lists retain whole tags,
 * including relay hints. Optional fields are NULL unless documented. For
 * building, callers can supply stack structs with borrowed values. */
typedef struct {
    char *d, *name, *description, *summary, *icon, *url, *repository, *license;
    NostrTags *images, *topics, *platforms, *repositories;
    unsigned conformance;
} NostrNip82App;

typedef struct {
    char *i, *d, *version, *channel, *notes;
    NostrTags *assets; /* e tags */
    unsigned conformance;
} NostrNip82Release;

typedef struct {
    char *i, *version, *mime, *sha256, *size, *filename, *variant, *commit;
    char *min_platform_version, *target_platform_version, *min_allowed_version;
    char *version_code, *min_allowed_version_code;
    NostrTags *urls, *platforms, *supported_nips, *certificates, *executables;
    unsigned conformance;
} NostrNip82Asset;

/* Structural parsing only; never use the result as signer authentication.
 * Returns NULL for wrong kind, invalid required/duplicate tags, or allocation
 * failure. A missing relay-recommended platform/channel is flagged; an absent
 * release channel reads as "main". Legacy assets have no required i. */
NOSTR_NIP82_API NostrNip82App *nostr_nip82_app_parse(const NostrEvent *event);
NOSTR_NIP82_API NostrNip82Release *nostr_nip82_release_parse(const NostrEvent *event);
NOSTR_NIP82_API NostrNip82Asset *nostr_nip82_asset_parse(const NostrEvent *event);
NOSTR_NIP82_API void nostr_nip82_app_free(NostrNip82App *app);
NOSTR_NIP82_API void nostr_nip82_release_free(NostrNip82Release *release);
NOSTR_NIP82_API void nostr_nip82_asset_free(NostrNip82Asset *asset);

/* Verify all three event IDs/signatures, same signer and signed links.
 * Does not authorize a publisher, MIME, URL, platform or install. Legacy
 * kind 1063 never passes this check. Attribution tags do not authorize links. */
NOSTR_NIP82_API bool nostr_nip82_validate_chain(const NostrEvent *app,
    const NostrEvent *release, const NostrEvent *asset);

/* Unsigned templates for external signing; the caller supplies release time.
 * Derives release d and defaults c to main. Requires recognized f tags on
 * app/asset for Zapstore publishing. Rejects out-of-spec MIME and read-only
 * asset extensions. Returns NULL for invalid input. */
NOSTR_NIP82_API NostrEvent *nostr_nip82_app_build(const NostrNip82App *app, int64_t created_at);
NOSTR_NIP82_API NostrEvent *nostr_nip82_release_build(const NostrNip82Release *release, int64_t created_at);
NOSTR_NIP82_API NostrEvent *nostr_nip82_asset_build(const NostrNip82Asset *asset, int64_t created_at);

/* Strict SemVer precedence only when both operands conform, otherwise the
 * Appendix D segment fallback. NULL is treated as an empty string. */
NOSTR_NIP82_API int nostr_nip82_version_compare(const char *a, const char *b);
/* Order-preserving dpkg upstream version for strict SemVer only (no revision
 * or epoch). Releases differing only in build metadata map to the same
 * Debian version, not an upgrade. Caller frees; NULL if unmappable.
 * Prerelease identifiers are encoded, not necessarily display strings. */
NOSTR_NIP82_API char *nostr_nip82_version_to_dpkg(const char *version);

/* Collision-free reversible identifiers for (full lowercase hex key, d).
 * d must be nonempty, <=80 bytes, with no ASCII control bytes. No truncation
 * or normalization. Debian name is also a safe single path segment. Free
 * with free(); NULL on invalid input or allocation failure. */
NOSTR_NIP82_API char *nostr_nip82_package_name(const char *pubkey, const char *d);
NOSTR_NIP82_API char *nostr_nip82_appstream_id(const char *pubkey, const char *d);

NOSTR_NIP82_API const char *nostr_nip82_host_platform(void);
NOSTR_NIP82_API NostrNip82InstallMethod nostr_nip82_install_method(const char *mime);
/* Exact f match when present, also constrained by the MIME's implied OS.
 * Does not check runtime availability or endorse an out-of-spec format. */
NOSTR_NIP82_API bool nostr_nip82_asset_matches_platform(const NostrNip82Asset *asset, const char *platform);

/* Each filter includes kinds and a relay-side selector. Missing optional
 * selectors are NULL; supplied selectors must be nonempty. Limit > 0
 * bounds backfill; callers may set since/until or use the filter for live REQ.
 * Search requires a NIP-50 relay. Asset lookup requires both an author
 * and exact IDs. Free results with nostr_filter_free(). */
NOSTR_NIP82_API NostrFilter *nostr_nip82_app_filter(const char *author,
    const char *d, const char *platform, const char *search, int limit);
NOSTR_NIP82_API NostrFilter *nostr_nip82_release_filter(const char *author,
    const char *app_id, const char *channel, int limit);
NOSTR_NIP82_API NostrFilter *nostr_nip82_asset_filter(const char *author,
    const char *const *ids, size_t count, bool legacy);

#ifdef __cplusplus
}
#endif
#endif
