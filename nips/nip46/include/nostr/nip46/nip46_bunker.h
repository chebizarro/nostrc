#ifndef NOSTR_NIP46_BUNKER_H
#define NOSTR_NIP46_BUNKER_H

#include <nostr/nip46/export.h>

#include "nostr/nip46/nip46_types.h"
#include "nostr/nip46/nip46_envelope.h"
#include "nostr/nip46/nip46_uri.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*NostrNip46AuthorizeFn)(const char *client_pubkey_hex, const char *perms_csv, void *user_data);
typedef char *(*NostrNip46SignFn)(const char *event_json, void *user_data); /* return malloc'd json or NULL */

typedef struct {
    NostrNip46AuthorizeFn authorize_cb;
    NostrNip46SignFn sign_cb;
    void *user_data;
} NostrNip46BunkerCallbacks;

/* Opt-in deferred server API. Relay-delivered requests are decrypted and bound
 * to a signature-verified event author/recipient. Direct handle_cipher callers
 * must verify the outer event themselves (see below). Retain the borrowed
 * request before returning; complete/unref it on any thread. Completion is
 * once-only and is suppressed after stop. Result is a JSON token, not raw text.
 * Install handlers/transport before listen; stop before replacing handlers. */
typedef struct NostrNip46BunkerRequest NostrNip46BunkerRequest;
typedef void (*NostrNip46RequestHandler)(NostrNip46BunkerRequest *, void *);
typedef void (*NostrNip46BunkerRelayHandler)(const char *relay, const char *state, void *);
NOSTR_NIP46_API int nostr_nip46_bunker_get_transport_pubkey(const NostrNip46Session *, char **out_hex);
NOSTR_NIP46_API int nostr_nip46_bunker_set_transport_key(NostrNip46Session *, const unsigned char key[32]);
NOSTR_NIP46_API int nostr_nip46_bunker_set_request_handler(NostrNip46Session *, NostrNip46RequestHandler, void *);
NOSTR_NIP46_API int nostr_nip46_bunker_set_relay_handler(NostrNip46Session *, NostrNip46BunkerRelayHandler, void *);
NOSTR_NIP46_API void nostr_nip46_bunker_stop(NostrNip46Session *);
NOSTR_NIP46_API NostrNip46BunkerRequest *nostr_nip46_bunker_request_ref(NostrNip46BunkerRequest *);
NOSTR_NIP46_API void nostr_nip46_bunker_request_unref(NostrNip46BunkerRequest *);
/* Borrowed for the lifetime of the request. NULL for relay requests or NULL input. */
NOSTR_NIP46_API NostrNip46ReplySink *nostr_nip46_bunker_request_reply_sink(const NostrNip46BunkerRequest *);
NOSTR_NIP46_API const NostrNip46Request *nostr_nip46_bunker_request_rpc(const NostrNip46BunkerRequest *);
NOSTR_NIP46_API const char *nostr_nip46_bunker_request_client(const NostrNip46BunkerRequest *);
NOSTR_NIP46_API const char *nostr_nip46_bunker_request_event_id(const NostrNip46BunkerRequest *);
NOSTR_NIP46_API int64_t nostr_nip46_bunker_request_created_at(const NostrNip46BunkerRequest *);
NOSTR_NIP46_API int nostr_nip46_bunker_request_complete(NostrNip46BunkerRequest *, const char *result_json, const char *error);
/* Called once on a delivery/stopping thread; marshal thread-affine work.
 * Enqueue success transfers data to notify; failure does not. */
NOSTR_NIP46_API int nostr_nip46_bunker_request_complete_full(NostrNip46BunkerRequest *, const char *result_json,
    const char *error, NostrNip46CancelHandle *, NostrNip46PublishNotify, void *data);

NOSTR_NIP46_API NostrNip46Session *nostr_nip46_bunker_new(const NostrNip46BunkerCallbacks *cbs);
NOSTR_NIP46_API int nostr_nip46_bunker_listen(NostrNip46Session *s, const char *const *relays, size_t n_relays);
NOSTR_NIP46_API int nostr_nip46_bunker_issue_bunker_uri(NostrNip46Session *s, const char *remote_signer_pubkey_hex, const char *const *relays, size_t n_relays, const char *secret, char **out_uri);
/* Add a FIPS endpoint to the same offer (NULL endpoint = legacy builder).
 * Caller owns *out_uri; never log it. */
NOSTR_NIP46_API int nostr_nip46_bunker_issue_bunker_uri_with_fips(
    NostrNip46Session *, const char *signer_hex, const char *const *relays,
    size_t n_relays, const char *secret, const NostrNip46FipsEndpoint *, char **out_uri);

/* Start only the request-aware ingress/reply worker, with no relay pool.
 * A relay-backed host uses bunker_listen instead; both enable ingest_event. */
NOSTR_NIP46_API int nostr_nip46_bunker_start_ingress(NostrNip46Session *);

typedef enum {
    NOSTR_NIP46_INGRESS_REJECTED = -1,
    NOSTR_NIP46_INGRESS_STOPPED = 0,
    NOSTR_NIP46_INGRESS_ADMITTED = 1
} NostrNip46IngressResult;

/* Borrowed bytes and per-event sink. Accepted requests take a sink ref.
 * Full envelope verification and NIP-44 v2 only; freshness/replay/policy are
 * the handler's responsibility. Admission does not report policy outcome.
 * Call concurrently during a stable run; the caller must fence/drain ingress
 * and cancel its outstanding sinks before stop/reconfigure/free. Handler
 * data must survive that drain. request_relay() is NULL for these requests. */
NOSTR_NIP46_API NostrNip46IngressResult nostr_nip46_bunker_ingest_event(
    NostrNip46Session *, const char *bytes, size_t len, NostrNip46ReplySink *);

NOSTR_NIP46_API int nostr_nip46_bunker_reply(NostrNip46Session *s, const NostrNip46Request *req, const char *result_or_json, const char *error_or_null);
/* Decrypt with the session-owned transport mode and dispatch. Legacy mode
 * returns an encrypted response (0); request-aware mode returns deferred (1)
 * with *out_cipher_reply == NULL. Direct callers MUST authenticate the outer
 * event signature, author and recipient before passing client_pubkey_hex.
 * Direct requests have no event ID; use relay delivery for replay-safe adapters. */
NOSTR_NIP46_API int nostr_nip46_bunker_handle_cipher(NostrNip46Session *s,
                                     const char *client_pubkey_hex,
                                     const char *ciphertext,
                                     char **out_cipher_reply);

/* nostrc-z1fb Phase 1: consume a `nostrconnect://` URI (the headless "phone
 * signer" side of QR login).
 *
 * Parses the URI (client_pubkey, relays, secret, perms), sets the bunker's
 * transport identity from the session's existing bunker secret, calls
 * `nostr_nip46_bunker_listen()` on the URI's relays (subscription BEFORE
 * publish, per C3), grants the client ACL for the requested perms, and
 * publishes a NIP-46 `connect` request event addressed to the client
 * pubkey. The event payload is
 *   {"id":"…","method":"connect","params":[<client_pk>,<secret>,<perms>]}
 * — the same shape a mobile signer emits when it scans the QR.
 *
 * After this returns 0 the bunker keeps listening; incoming `sign_event` /
 * `get_public_key` are handled by the existing `bunker_handle_cipher` path
 * with the ACL just granted (secret is never re-checked — the client
 * validates it on receipt of this event).
 *
 * With a request-aware handler installed, no ACL is granted and an explicit
 * transport key must already be installed. Admission remains the handler's job.
 * Returns 0 on success, -1 on error. */
NOSTR_NIP46_API int nostr_nip46_bunker_connect_to_client(NostrNip46Session *s, const char *nostrconnect_uri);
/* Relay URL of the authenticated delivery, NULL for direct-cipher callers. */
NOSTR_NIP46_API const char *nostr_nip46_bunker_request_relay(const NostrNip46BunkerRequest *request);
/* Queue the signer-initiated connect RESPONSE (result = client secret).
 * The worker checks cancellation before encryption and transport handoff. */
NOSTR_NIP46_API int nostr_nip46_bunker_connect_response(NostrNip46Session *s, const char *client_hex, const char *secret,
    const char *const *approved_relays, size_t n_relays, NostrNip46CancelHandle *cancel,
    NostrNip46PublishNotify notify, void *data);
/* Owner-thread, request-handler mode only. Preserve unchanged relay subscriptions
 * and in-flight requests. URLs must already have passed the embedding policy. */
NOSTR_NIP46_API int nostr_nip46_bunker_reconfigure_relays(NostrNip46Session *s, const char *const *relays, size_t n_relays);

#ifdef __cplusplus
}
#endif

#endif /* NOSTR_NIP46_BUNKER_H */
