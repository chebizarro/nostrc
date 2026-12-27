#ifndef GH_NIP11_H
#define GH_NIP11_H

#include "gh-net-http.h"

#include <gio/gio.h>

G_BEGIN_DECLS

/*
 * The NIP-11 relay key of a NIP-29 group relay (privacy charter §8.2 G20a,
 * qp24.12.2): the "self" field of the relay information document. NIP-29
 * group metadata (39000-39003) is only trusted when signed by that key.
 * NIP-11's "pubkey" is the administrator's contact key, not the relay's: it
 * is never used, so a relay without "self" has no key (GH_NIP11_ERROR_NO_KEY,
 * GH_NIP29_RELAY_KEY_UNAVAILABLE: its group state stays unverified) rather
 * than letting a person speak for its groups.
 *
 * Why NIP-11 and not trust-on-first-use of a 39000 author: a 39000 carries no
 * proof that its signer is the relay; on a relay that stores foreign 39000s,
 * whoever published first would be pinned. The document comes from the relay
 * itself, over TLS for a wss:// relay (the certificate is validated for the
 * relay's host), so it is as trustworthy as the relay connection that NIP-29
 * already trusts to enforce the group. The key is pinned per group once
 * fetched and fetched again only when a snapshot arrives signed by another
 * key (rotation builds a new group state; nothing signed by the old key
 * survives).
 *
 * Privacy and bounds: one GET through GhNetHttp (gh-net-http.h, the app's
 * one HTTP client: the network-mode setting, no redirect, cookie, cache,
 * User-Agent or Referer, a size cap) of the relay's own URL with wss mapped
 * to https (same host, port and path) and "Accept: application/nostr+json".
 * A ws:// relay's document is not fetched: there is no plaintext fallback, so
 * such a relay has no verified key (GH_NIP11_ERROR_PLAINTEXT) and its group
 * state stays unverified. Only loopback ws:// addresses (the test relays) and
 * .onion relays map to http: an onion service is authenticated by its
 * address, and GhNetHttp reaches it only in Tor mode (through the proxy, like
 * every NIP-11 fetch in that mode). The service fetches only
 * for a group the user joined or opened, never for others.
 */

#define GH_NIP11_ERROR gh_nip11_error_quark()
GQuark gh_nip11_error_quark(void);

typedef enum {
  GH_NIP11_ERROR_INVALID_URL,  /* not a ws(s) relay URL with a host */
  GH_NIP11_ERROR_PLAINTEXT,    /* a ws:// relay off loopback: nothing is fetched */
  GH_NIP11_ERROR_MALFORMED,    /* not JSON, or not a JSON object */
  GH_NIP11_ERROR_NO_KEY        /* "self" is missing or not a hex key */
} GhNip11Error;

#define GH_NIP11_MAX_RESPONSE (64 * 1024)

/* The document URL of relay_url (wss -> https, loopback or .onion ws ->
 * http); NULL with GH_NIP11_ERROR_INVALID_URL for anything but a ws(s) URL
 * with a host and without credentials, GH_NIP11_ERROR_PLAINTEXT for any
 * other ws://. */
gchar *gh_nip11_document_url(const gchar *relay_url, GError **error);
/* The 64 lowercase hex key of a NIP-11 document's "self". */
gchar *gh_nip11_parse_relay_key(const gchar *document, gssize length, GError **error);

/* Fetches relay_url's document through http and returns its key (see
 * above). GhNetHttp's errors (G_IO_ERROR: a redirect or other status, a
 * response over GH_NIP11_MAX_RESPONSE, a network mode without a connection
 * path) are passed on. Main context only. */
void gh_nip11_fetch_relay_key_async(GhNetHttp *http, const gchar *relay_url,
                                    GCancellable *cancellable, GAsyncReadyCallback callback,
                                    gpointer user_data);
gchar *gh_nip11_fetch_relay_key_finish(GAsyncResult *result, GError **error);

typedef struct _GhNip11Document GhNip11Document;

/* Optional fields are NULL/zero/false when absent or invalid, except a
 * malformed requires_nip_fi is treated as true. Arrays and
 * strings are borrowed, immutable and valid until the document is freed. */
GhNip11Document *gh_nip11_parse_document(const gchar *json, gssize length, GError **error);
void gh_nip11_document_free(GhNip11Document *document);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(GhNip11Document, gh_nip11_document_free)
const gchar *gh_nip11_document_get_self(const GhNip11Document *document);
const gchar *gh_nip11_document_get_name(const GhNip11Document *document);
const gchar *gh_nip11_document_get_software(const GhNip11Document *document);
const gchar *gh_nip11_document_get_icon(const GhNip11Document *document);
const guint *gh_nip11_document_get_supported_nips(const GhNip11Document *document, gsize *length);
const gchar * const *gh_nip11_document_get_supported_extensions(const GhNip11Document *document);
gboolean gh_nip11_document_get_auth_required(const GhNip11Document *document);
gboolean gh_nip11_document_get_restricted_writes(const GhNip11Document *document);
guint gh_nip11_document_get_max_limit(const GhNip11Document *document);
gboolean gh_nip11_document_has_federated_identity(const GhNip11Document *document);
gboolean gh_nip11_document_get_requires_nip_fi(const GhNip11Document *document);

/* The pinned v1 shape only. An unknown or malformed descriptor is absent.
 * base_path is untrusted relay data, not a validated HTTP destination. */
typedef struct {
  const gchar *base_path;
  guint version, retention_seconds, max_channels, max_intents;
  const guint *eligible_kinds;
  gsize n_eligible_kinds;
} GhNip11BuzzV1;
const GhNip11BuzzV1 *gh_nip11_document_get_buzz_v1(const GhNip11Document *document);

/* Owned result, even without self. Non-redirecting; private addresses require
 * the local-network setting and cannot be used in Tor mode. */
void gh_nip11_fetch_document_async(GhNetHttp *http, const gchar *relay_url,
                                  GCancellable *cancellable, GAsyncReadyCallback callback,
                                  gpointer user_data);
GhNip11Document *gh_nip11_fetch_document_finish(GAsyncResult *result, GError **error);
/* gh_nip11_fetch_relay_key_async()'s result as the whole document, whose
 * "self" is the key (the same errors, including GH_NIP11_ERROR_NO_KEY). */
GhNip11Document *gh_nip11_fetch_relay_key_document_finish(GAsyncResult *result,
                                                          GError **error);

G_END_DECLS
#endif
