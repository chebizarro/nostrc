#ifndef FIPSD_NOSTR_RUNTIME_H
#define FIPSD_NOSTR_RUNTIME_H
#include "nostr/driver.h"
#include "nostr/failure_state.h"
#include "runtime.h"
#include <nostr/nip11/nip11.h>
typedef struct fipsd_nostr_runtime fipsd_nostr_runtime;
/* Identity is borrowed through join. If NULL, resolved from node at start
 * (after node subsystem startup). All config strings/lists are copied. */
fipsd_nostr_runtime *fipsd_nostr_runtime_create(const fipsd_config *, const fips_identity *,
    const fipsd_node_context *, fipsd_rendezvous_driver);
fipsd_subsystem *fipsd_nostr_runtime_subsystem(fipsd_nostr_runtime *);
void fipsd_nostr_runtime_destroy(fipsd_nostr_runtime *); /* after runtime join */
/* Embedded host only, before start: retain a short, bounded window of
 * authenticated offers while the application's separate admission is in flight. */
void fipsd_nostr_runtime_defer_early_offers(fipsd_nostr_runtime *);
bool fipsd_nostr_runtime_peer_admitted(fipsd_nostr_runtime *, const uint8_t pubkey[32]);
/* Nonblocking owned-command entrypoints; false means refused/full. */
bool fipsd_nostr_runtime_track_peer(fipsd_nostr_runtime *, const char *pubkey_hex);
bool fipsd_nostr_runtime_refetch(fipsd_nostr_runtime *, const char *pubkey_hex);
bool fipsd_nostr_runtime_send_signal(fipsd_nostr_runtime *, const char *pubkey_hex, const fipsd_nostr_traversal *);
bool fipsd_nostr_runtime_refresh_advert(fipsd_nostr_runtime *);
/* Peers the host names at run time (libfipsnode's fips_node_peer_add and
 * fips_node_peer_remove, nostrc-5ectc), from any thread. An added peer is
 * held as a configured `via_nostr: true` peer is: its advert is tracked and
 * dialled as given, and its traversal offers are admitted under every policy
 * (upstream's offer peer set after Node::update_peers). The admission change
 * is in effect when the call returns; the tracking follows on the actor, in
 * call order. Removing stops admitting its offers and untracks it (its
 * cached advert is dropped; a configured peer stays tracked); it does not
 * touch a link or a traversal already admitted. Both are idempotent.
 * 0, or ENOSPC (the runtime peer set is full: advert_cache_max_entries less
 * the configured peers), EAGAIN (the actor's command queue is full; nothing
 * changed), ENOMEM. */
int fipsd_nostr_runtime_add_peer(fipsd_nostr_runtime *, const uint8_t pubkey[32]);
int fipsd_nostr_runtime_remove_peer(fipsd_nostr_runtime *, const uint8_t pubkey[32]);
/* Rendezvous thread only (from a driver callback): whether author_hex is a
 * configured or tracked peer, whose advert is dialled as given (upstream
 * vet::Provenance::Held); any other author was found by open discovery. */
bool fipsd_nostr_runtime_author_held(const fipsd_nostr_runtime *, const char *author_hex);
/* The rendezvous's health for a host (libfipsnode's fips_node_status and
 * FIPS_EVENT_RENDEZVOUS, nostrc-edu77). The actor recomputes it after every
 * event it handles (a NIP-11 document or failed fetch, an EOSE, CLOSED, OK
 * or disconnect), never on a timer, and puts a token on `changed` (capacity
 * 1, never closed) whenever it differs from the last one published.
 *   CONNECTING  no relay is live yet or now, and one may become so: its
 *               NIP-11 document is being fetched (or re-fetched after a
 *               failure), it is connecting or reconnecting, or a REQ on it
 *               awaits EOSE. The state before start.
 *   UP          live: an advert relay and a signal relay (each kind that is
 *               configured) are connected with every REQ past EOSE.
 *   FAILED      not for this run: no configured relay is capable (every
 *               NIP-11 document fetched refuses it, none left to re-probe),
 *               or the actor could not start or stopped on an error. */
typedef enum { FIPSD_NOSTR_HEALTH_CONNECTING = 1, FIPSD_NOSTR_HEALTH_UP = 2,
    FIPSD_NOSTR_HEALTH_FAILED = 3 } fipsd_nostr_health_state;
typedef struct {
    fipsd_nostr_health_state state;
    unsigned relays;   /* configured relay URLs (advert and signal, each once) */
    unsigned usable;   /* ... whose NIP-11 document passed fipsd_nostr_relay_capable */
    unsigned live;     /* ... usable, connected, every REQ past EOSE */
    bool advert;       /* a relay accepted (OK true) the current local advert */
} fipsd_nostr_health;
void fipsd_nostr_runtime_health(fipsd_nostr_runtime *, fipsd_nostr_health *out);
GoChannel *fipsd_nostr_runtime_health_changed(fipsd_nostr_runtime *);
bool fipsd_nostr_runtime_resend_signal(fipsd_nostr_runtime *, const char *, const fipsd_nostr_traversal *);
bool fipsd_nostr_runtime_session_finished(fipsd_nostr_runtime *, const char *session_id);
bool fipsd_nostr_runtime_peer_result(fipsd_nostr_runtime *, const char *pubkey_hex, bool success, bool mismatch);
/* The node's answer to an open-discovery advert (fipsd_node_overlay_feedback)
 * or the traversal actor's to a held advert's NAT CONNECT, by event id: only
 * accepted marks the cached advert delivered. reoffer: the node's overlay
 * has room for limit more authors; offer undelivered adverts again.
 * reconsider (nostrc-ka1el): an IK leg toward the author ended with no link,
 * after the traversal actor declined event_id for it or, failed_handoff,
 * after event_id's own traversal handed that leg off (then recorded as a
 * traversal failure first). Offers that advert again if it is still the
 * author's cached one. Nonblocking, any thread. */
bool fipsd_nostr_runtime_overlay_result(fipsd_nostr_runtime *, const char *pubkey_hex, const char *event_id, bool accepted, const char *reason);
bool fipsd_nostr_runtime_reoffer(fipsd_nostr_runtime *, size_t limit);
bool fipsd_nostr_runtime_reconsider(fipsd_nostr_runtime *, const char *pubkey_hex, const char *event_id, bool failed_handoff);
/* Pure B6 decision: failed/incomplete fetch, foreign/invalid result, cache full
 * => Skipped; successful empty => Evicted; <= cached => SameAdvert. */
fipsd_nostr_refetch_outcome fipsd_nostr_refetch_decide(bool complete, bool any,
    bool matching_author, bool valid, bool cache_room, bool cached,
    uint64_t cached_created, uint64_t relay_created);
/* NIP-11 refusal is based on affirmative incompatibility: missing required
 * NIP-01/40 (and NIP-42 when authentication is required), payment/PoW, insufficient filter budget,
 * or a stated max_subscriptions below the REQs the relay must carry at once
 * (nostrc-iyyk8): 1 for a signal relay, 2 for an advert relay (the advert
 * REQ and the refetch), 3 for both.
 * No document is unknown, not compatible: this returns false, and the actor
 * re-probes a relay whose fetch failed on its backoff ladder (never admitting
 * it unverified) while a fetched incompatible document refuses it for the run. */
bool fipsd_nostr_relay_capable(const RelayInformationDocument *, bool adverts, bool signals);
#endif
