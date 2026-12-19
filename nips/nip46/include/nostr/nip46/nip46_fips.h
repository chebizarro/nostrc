#ifndef NOSTR_NIP46_FIPS_H
#define NOSTR_NIP46_FIPS_H

#include <fips/node.h>
#include <nostr/nip46/nip46_client.h>
#include <nostr/nip46/nip46_envelope.h>

#if !defined(FIPS_NODE_ABI_VERSION) || FIPS_NODE_ABI_VERSION < 6
#error "nostr_nip46_fips requires libfipsnode header ABI >= 6"
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NostrNip46FipsListener NostrNip46FipsListener;

typedef enum {
    NOSTR_NIP46_FIPS_NOT_FOR_US = 0, /* Also used for requests not admitted. */
    NOSTR_NIP46_FIPS_ADMITTED_PAIRED,
    /* An admitted unpaired connect whose pairing decision is still pending
     * at classification time. The bounded pending-pairing hold ends when
     * this request's sink settles (delivered, failed or cancelled). */
    NOSTR_NIP46_FIPS_ADMITTED_UNPAIRED,
    /* Addressed to this signer; route the sink reply to matching connections
     * that proved the author's key, including through the held-reply buffer.
     * This neither proves a paired client nor uses a pending-pairing slot:
     * it does not extend the prove deadline or keep a first-event reserved slot. */
    NOSTR_NIP46_FIPS_ADMITTED_REPLY_ONLY,
    /* Reply routing as above, with no paired or pending status until classified.
     * A reserved first EVENT may wait only within the original prove deadline. */
    NOSTR_NIP46_FIPS_ADMITTED_DEFERRED
} NostrNip46FipsAdmission;

/* Invoked on a connection worker, concurrently with other workers, after
 * writing OK true. JSON, peer and sink are borrowed for the call. Ref the
 * sink to deliver asynchronously. The verified mesh npub is never the
 * signing principal. The host verifies recipient, checks its own replay and
 * policy. Return the final classification if decided synchronously (e.g.
 * a connect paired inside ingress returns NOSTR_NIP46_FIPS_ADMITTED_PAIRED).
 * Do not wait for approval or synchronously invoke the stopping owner.
 * Size replies using nostr_nip46_reply_sink_max_event_bytes(). Hosts building
 * their own replies must replace oversized ones with a signed bounded error;
 * the transport has neither the signer key nor the plaintext RPC id. */
typedef NostrNip46FipsAdmission (*NostrNip46FipsIngress)(
    const char *event_json, size_t len, const char *peer_npub,
    NostrNip46ReplySink *sink, void *user_data);

/* Classify a deferred request once, from any thread, before completing the
 * reply. Pass PAIRED, UNPAIRED (pending connect only), or REPLY_ONLY. A call
 * racing ingress return takes effect only if ingress returns DEFERRED.
 * Until then the original prove deadline applies. Only a paired final
 * decision retains a reserved slot. NULL, other transports, duplicate calls,
 * terminal sinks and detached/expired sources are harmless no-ops. The caller
 * must keep the sink (or its owning bunker request) alive during the call. */
void nostr_nip46_fips_classify(NostrNip46ReplySink *sink, NostrNip46FipsAdmission admission);

/* Positive errno on failure. Both entry points check runtime ABI >= 6.
 * Borrow the running node through listener stop / client session drain.
 * Attach locally, before configuring or starting a fresh client session.
 * The adapter never stops the node, adds peers, or selects a relay. */
int nostr_nip46_fips_client_attach(NostrNip46Session *session, fips_node *running_node);
int nostr_nip46_fips_listener_start(fips_node *running_node, uint16_t port,
    NostrNip46FipsIngress ingress, void *user_data, NostrNip46FipsListener **out_listener);

/* Serialize lifecycle calls on the owner; do not stop/free from ingress or
 * delivery notification. Stop is idempotent and drains ingress before return.
 * Keep user_data alive until then. Retained sinks become terminal and may be
 * released after stop/free. Delivery callbacks run outside transport locks;
 * accepted means fully written, not read by peer. */
void nostr_nip46_fips_listener_stop(NostrNip46FipsListener *listener);
void nostr_nip46_fips_listener_free(NostrNip46FipsListener *listener);

#ifdef __cplusplus
}
#endif
#endif
