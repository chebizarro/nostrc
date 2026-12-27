#ifndef GH_RELAY_SCOPE_H
#define GH_RELAY_SCOPE_H

#include <glib.h>
#include <nostr-filter.h>

#include "gh-relay-auth.h"

G_BEGIN_DECLS

/*
 * NIP-42 in a scope: AUTH identity is chosen per URL by the caller
 * (gh_relay_scope_set_url_auth()); see gh-relay-auth.h for the policy.
 *
 *  - NONE, the default for every URL: nothing is signed. An AUTH challenge
 *    is reported as GH_RELAY_NOTICE_AUTH and a CLOSED "auth-required:" as
 *    GH_RELAY_NOTICE_CLOSED, exactly as without AUTH support.
 *  - EPHEMERAL: a throwaway key, new for each connection's AUTH and wiped
 *    after signing. For URLs that must not learn the account (discovery,
 *    other people's relays, MLS routing).
 *  - ACCOUNT: the scope's account signer (gh_relay_scope_set_account_signer(),
 *    bound to the scope's generation). Only for the account's own inbox and
 *    list relays and NIP-29 group relays; never for someone else's inbox.
 *
 * For a URL with EPHEMERAL or ACCOUNT, a CLOSED "auth-required:" on a
 * connection that has sent a challenge is held back while Groundhog signs,
 * verifies and sends one AUTH for that challenge; on the relay's OK true
 * for the AUTH event the REQ is re-issued once on the same connection (a
 * fresh EOSE boundary follows). If signing is refused, the signed event
 * fails local verification, the relay answers the AUTH with OK false, or the
 * retried REQ is refused again for the same challenge, the held CLOSED is
 * reported with the relay's reason; a refused EPHEMERAL AUTH is never
 * retried as the account. A CLOSED that arrives before any challenge is
 * reported at once, and a challenge that arrives later still triggers the
 * single authenticated retry. OKs for Groundhog's own AUTH events are never
 * reported. A lost connection, cancellation, signer revocation or a change
 * of the URL's identity choice drops a pending AUTH; nothing is ever signed
 * as the account for a stale generation. A new challenge while the AUTH is
 * being signed or awaits its OK replaces it: the held REQ is answered with
 * one AUTH for the new challenge. The state machine is libnostr's
 * transport-neutral NIP-42 session (nostr-auth-session.h), one per URL
 * connection, so every transport (GNostrRelay, libsoup/Tor) follows it.
 */

/*
 * Overflow (nostrc-5rfp). The GNostrRelay transport's subscriptions deliver
 * every event, up to a hard backlog ceiling far above any legitimate
 * backfill (GNostrSubscription:max-backlog-events). A relay that outpaces
 * the main loop past it ends that REQ with a CLOSED whose detail starts
 * with GH_RELAY_CLOSED_OVERFLOW_PREFIX, after every event received before
 * it. The scope reports that CLOSED like any other (the URL's backfill is
 * incomplete: no EOSE follows for that REQ), then re-issues the REQ once on
 * the same connection, from an idle, when the transport can resubscribe:
 * the answer starts again from the caller's filters (its durable cursor),
 * with a fresh EOSE boundary. A second overflow on the same connection is
 * only reported; the next connection may retry once again.
 */
#define GH_RELAY_CLOSED_OVERFLOW_PREFIX "overflow:"
#define GH_RELAY_SCOPE_OVERFLOW_RETRIES 1
#ifdef GH_RELAY_TEST_HOOKS
/* Process-local test override; zero restores the production limit. */
void gh_relay_scope_test_set_seen_limit(guint limit);
#endif

/*
 * Backfill paging (nostrc-cpwf; opt-in, gh_relay_scope_set_backfill_paging()).
 * Relays cap a REQ's stored answer (strfry 500, others 100) and answer newest
 * first, so after a long absence the oldest part of [since, now] -- for MLS
 * the Commits that open later epochs -- is simply not sent, and asking again
 * returns the same newest page. A paging scope, per URL and per filter that
 * has no limit of its own:
 *  - sends the live REQ with limit = the page limit;
 *  - at that REQ's EOSE, pages each filter whose answer may have been cut
 *    short backwards with one-shot REQs {filter, until = the oldest
 *    created_at received for it (inclusive; repeats are deduplicated by id),
 *    limit}, on a fresh connection to the same URL with the same AUTH
 *    identity and Tor isolation, one page at a time, while the live REQ stays
 *    open;
 *  - stops paging a filter when a page brings fewer than
 *    gh_relay_page_threshold(limit) events (so a relay whose own cap is below
 *    the limit is still paged), or its until would pass the filter's since;
 *    a page that got no older than its until is also short when it brings
 *    fewer than the most any answer of this round brought (the relay's cap
 *    is at least that, so that second holds no more); a page that did get
 *    older pages on whatever an earlier answer brought, since an answer can
 *    exceed the relay's real cap (a live event before EOSE, time caps);
 *  - reports the URL's EOSE only once paging has ended. Every event before
 *    it, live ones included, is flagged backfill, so a caller that moves a
 *    cursor at EOSE never passes an unfetched gap. The EOSE carries
 *    incomplete = TRUE when some older events could not be fetched: a page
 *    failed (CLOSED, error, disconnect), more than a page shared one second
 *    (that second is stepped over), or the page budget ran out. The caller
 *    must then not move a durable cursor past what it has; the next
 *    subscription asks again.
 * Paged events are EVENT notices of the URL like any other (backfill TRUE,
 * stored TRUE). Events of the live REQ after its own EOSE are live traffic
 * (stored FALSE) even while they are still flagged backfill.
 * A disconnect, an overflow retry or an authenticated retry restarts the
 * round with the new REQ's answer. Filters with their own limit ("only the
 * newest N") are never paged.
 */
#define GH_RELAY_PAGE_MIN_CAP 20
/* A page that delivers more than this many times its limit (per filter)
 * ignores the limit: it ends as a failed page (incomplete). */
#define GH_RELAY_PAGE_OVERRUN 2
/* An answer (or page) of at least this many events for one filter may have
 * been cut short by the relay: page further. */
static inline guint
gh_relay_page_threshold(guint limit)
{
  return limit ? MIN(limit, GH_RELAY_PAGE_MIN_CAP) : GH_RELAY_PAGE_MIN_CAP;
}

typedef struct _GhRelayScope GhRelayScope;
/* Credential-only NIP-46 transport. Internal: set only by GhNip46Session,
 * before start; never inferred from AUTH mode or relay URL. */
void gh_relay_scope_set_signer_control(GhRelayScope *scope);
gboolean gh_relay_scope_is_signer_control(const GhRelayScope *scope);

typedef enum {
  GH_RELAY_NOTICE_EVENT,
  GH_RELAY_NOTICE_EOSE,
  GH_RELAY_NOTICE_CLOSED,
  GH_RELAY_NOTICE_AUTH,
  GH_RELAY_NOTICE_OK,
  GH_RELAY_NOTICE_DISCONNECTED,
  GH_RELAY_NOTICE_ERROR,
  GH_RELAY_NOTICE_AUTH_REFUSED, /* first matched terminal AUTH OK false on this connection */
  GH_RELAY_NOTICE_RELAY_NOTICE /* untrusted connection-level NOTICE, never logged */
} GhRelayNotice;

typedef struct {
  GhRelayNotice notice;
  const gchar *url;
  const gchar *event_json; /* EVENT only; valid only during callback */
  const gchar *event_id;   /* EVENT, OK or AUTH_REFUSED; valid only during callback */
  const gchar *detail;     /* CLOSED, AUTH, OK, ERROR, AUTH_REFUSED or relay NOTICE;
                            * nullable, valid only during callback */
  gboolean auth_retry_pending; /* CLOSED before the challenge; may still retry */
  gboolean authenticated;  /* EVENT/EOSE after matched AUTH OK on this connection */
  gboolean accepted;       /* relay-local OK, never upstream delivery */
  gboolean backfill;       /* EVENT received before this URL's EOSE */
  gboolean stored;         /* EVENT of a stored answer: the live REQ's before its own
                            * EOSE, or an older page's; FALSE for live traffic, which
                            * can still be backfill while older pages come (iihf) */
  gboolean incomplete;     /* EOSE of a paging scope: older events are missing */
} GhRelayUpdate;

typedef void (*GhRelayScopeFunc)(GhRelayScope *scope,
                                 const GhRelayUpdate *update,
                                 gpointer user_data);

/* Internal transport seam. open must issue a REQ only to url; close must stop
 * callbacks before returning. A scope never hands it URLs outside its set. */
typedef struct {
  gpointer (*open)(GhRelayScope *scope, const gchar *url,
                   const NostrFilters *filters, gpointer user_data,
                   GError **error);
  void (*close)(gpointer handle, gpointer user_data);
} GhRelayTransport;

/* Optional NIP-42 half of the transport seam, on the same handles and
 * user_data. send_auth writes ["AUTH",signed_event_json] on the handle's
 * current connection and reports a later write failure as
 * GH_RELAY_NOTICE_ERROR; resubscribe replaces the handle's REQ with a new one
 * on the same connection. gh_relay_scope_new() installs the GNostrRelay one;
 * a scope with neither never authenticates. */
typedef struct {
  gboolean (*send_auth)(gpointer handle, const gchar *signed_event_json,
                        gpointer user_data, GError **error);
  void (*resubscribe)(gpointer handle, gpointer user_data);
} GhRelayAuthTransport;

/* Optional write half of the transport seam, on the same handles and
 * user_data (nostrc relogin-signer-groups): send_event writes
 * ["EVENT",signed_event_json] on the handle's CURRENT connection, the one
 * carrying the scope's REQ, and fails (G_IO_ERROR_NOT_CONNECTED) while there
 * is none; it never dials. The relay's OK comes back as GH_RELAY_NOTICE_OK
 * and a lost connection as GH_RELAY_NOTICE_DISCONNECTED, so a caller that
 * needs an answer per request (the NIP-46 client) keeps one connection per
 * relay for its whole session instead of one per request. Only for events
 * of the scope's own identity: a write shares the REQ's connection, its AUTH
 * identity and its Tor isolation. */
typedef struct {
  gboolean (*send_event)(gpointer handle, const gchar *signed_event_json,
                         gpointer user_data, GError **error);
} GhRelayWriteTransport;

GhRelayScope *gh_relay_scope_new(guint64 account_generation,
                                 NostrFilters *filters,
                                 GhRelayScopeFunc callback,
                                 gpointer user_data);
GhRelayScope *gh_relay_scope_new_with_transport(guint64 account_generation,
                                                NostrFilters *filters,
                                                const GhRelayTransport *transport,
                                                gpointer transport_data,
                                                GhRelayScopeFunc callback,
                                                gpointer user_data);
GhRelayScope *gh_relay_scope_ref(GhRelayScope *scope);
void gh_relay_scope_unref(GhRelayScope *scope);
/* Whether a CLOSED detail reports a subscription ended by its backlog
 * ceiling (see "Overflow" above), not by the relay. */
gboolean gh_relay_closed_is_overflow(const gchar *detail);
/* The relay URL rule shared by scopes and publishes: ws or wss, a non-empty
 * host, no userinfo. Sets G_IO_ERROR_INVALID_ARGUMENT otherwise. */
gboolean gh_relay_url_validate(const gchar *url, GError **error);
/* At most 16 distinct ws(s) URLs. A URL added after start receives its own
 * live REQ and independent EOSE boundary. */
gboolean gh_relay_scope_add_url(GhRelayScope *scope, const gchar *url,
                                GError **error);
void gh_relay_scope_start(GhRelayScope *scope);
/* Drop EVENT before the in-connection dedupe/paging state unless a matched
 * AUTH OK was received. EOSE still reports whether it was authenticated. */
void gh_relay_scope_require_authenticated_events(GhRelayScope *scope);
/* For non-paging live-only subscriptions, before start: ignore pre-EOSE
 * events and report every CLOSED, including one held during AUTH retry.
 * A CLOSED REQ cannot produce another eligible EOSE until it is replaced. */
void gh_relay_scope_set_live_only(GhRelayScope *scope);
/* Before start: page each URL's backfill (see "Backfill paging" above) with
 * REQ limit @limit (>= 1) and at most @max_pages older pages per URL and
 * round (>= 1). Filters without a limit of their own get @limit on the live
 * REQ too. */
void gh_relay_scope_set_backfill_paging(GhRelayScope *scope, guint limit, guint max_pages);
/* A paging scope's caller gives up on url's backfill round (e.g. it keeps
 * no more, review B4): the page in flight is cancelled, no EOSE is reported
 * for this round (the caller treats it as incomplete itself), and later
 * events of the connection are live (backfill FALSE). The next connection's
 * REQ starts a new round. Safe from inside the scope's callback. */
void gh_relay_scope_end_backfill(GhRelayScope *scope, const gchar *url);
/* Revoke generation before closing transports; no later callback is admitted. */
void gh_relay_scope_cancel(GhRelayScope *scope);
guint64 gh_relay_scope_get_generation(const GhRelayScope *scope);
/* The account signer used by ACCOUNT URLs only. Before start. Refuses
 * (G_IO_ERROR_PERMISSION_DENIED) a signer bound to another account
 * generation or already revoked; NULL clears (refused while a URL is set to
 * ACCOUNT). Setting it enables account AUTH on no URL by itself. */
gboolean gh_relay_scope_set_account_signer(GhRelayScope *scope,
                                           GhRelayAuthSigner *signer,
                                           GError **error);
/* The AUTH identity for one URL already added to the scope; may change at
 * any time, dropping an AUTH in flight. ACCOUNT requires the account signer
 * (G_IO_ERROR_PERMISSION_DENIED); an unknown URL is G_IO_ERROR_NOT_FOUND. */
gboolean gh_relay_scope_set_url_auth(GhRelayScope *scope, const gchar *url,
                                     GhRelayAuthMode mode, GError **error);
/* Internal, before start; both functions or NULL. */
void gh_relay_scope_set_auth_transport(GhRelayScope *scope,
                                       const GhRelayAuthTransport *auth);

/* Before or after start: the write half (NULL: none). gh_relay_scope_new()
 * installs the default one (gh_relay_scope_set_default_write_transport()). */
void gh_relay_scope_set_write_transport(GhRelayScope *scope,
                                        const GhRelayWriteTransport *write);
/* Writes a signed event on url's current connection (see
 * GhRelayWriteTransport). FALSE with G_IO_ERROR_NOT_SUPPORTED without a
 * write half, G_IO_ERROR_NOT_FOUND for a URL not in the scope (or not
 * opened), G_IO_ERROR_NOT_CONNECTED while url has no live connection. */
gboolean gh_relay_scope_send_event(GhRelayScope *scope, const gchar *url,
                                   const gchar *signed_event_json, GError **error);
/* The write half gh_relay_scope_new() gives every scope; reset to the
 * GNostrRelay one by gh_relay_scope_set_default_transport(), so an
 * installer sets it after the transport. NULL: scopes get none. */
void gh_relay_scope_set_default_write_transport(const GhRelayWriteTransport *write);
extern const GhRelayWriteTransport gh_relay_gnostr_write_transport;

/* The GNostrRelay (libnostr/libwebsockets) transport: direct connections
 * only, with local DNS. */
extern const GhRelayTransport gh_relay_gnostr_transport;
extern const GhRelayAuthTransport gh_relay_gnostr_auth_transport;

/* The transport gh_relay_scope_new() gives every scope. Until an app-wide
 * default is installed it is the GNostrRelay one; the network session
 * (src/net/gh-relay-net.h, G09) installs its network-mode dispatcher, which
 * sends Tor mode through SOCKS5 and never falls back to a direct connection.
 * transport NULL restores GNostrRelay. auth is optional. Install before any
 * scope is made; thread-safe. */
void gh_relay_scope_set_default_transport(const GhRelayTransport *transport,
                                          const GhRelayAuthTransport *auth,
                                          gpointer transport_data);

/* Tor stream isolation (privacy charter §4.3, PD-6, NT-6): a label shared by
 * all of this scope's connections, and only by them. A transport that
 * proxies derives its SOCKS credentials from it and the generation, so each
 * scope gets its own Tor circuits while its reconnects keep them. The
 * default is a random label made with the scope; a caller may set a stable
 * one (e.g. "inbox") before start. Never a URL or key: it only needs to be
 * distinct. */
/* A purpose label for the same account and group relay, without raw identifiers. */
gchar *gh_relay_group_isolation(const gchar *account, const gchar *url);
void gh_relay_scope_set_isolation(GhRelayScope *scope, const gchar *isolation);
const gchar *gh_relay_scope_get_isolation(const GhRelayScope *scope);

/* Transport-to-scope delivery. Unknown URLs and cancelled generations are
 * discarded. EVENT validates signed NIP-01 JSON and deduplicates 4096 IDs. */
void gh_relay_scope_event(GhRelayScope *scope, const gchar *url,
                          const gchar *event_json);
/* Only for the private GNostr subscription's event callback: libnostr
 * verifies network EVENTs before GNostr queues them for main-thread delivery.
 * Other transports must use gh_relay_scope_event(). */
void gh_relay_scope_event_from_gnostr(GhRelayScope *scope, const gchar *url,
                                      const gchar *event_json);
void gh_relay_scope_eose(GhRelayScope *scope, const gchar *url);
void gh_relay_scope_notice(GhRelayScope *scope, const gchar *url,
                           GhRelayNotice notice, const gchar *event_id,
                           gboolean accepted, const gchar *detail);
/* A NIP-42 challenge on url's current connection: reported as
 * GH_RELAY_NOTICE_AUTH and remembered for a later auth-required CLOSED. A
 * DISCONNECTED notice forgets it. */
void gh_relay_scope_auth_challenge(GhRelayScope *scope, const gchar *url,
                                   const gchar *challenge);

/* Address provenance is independent of AUTH identity. Unknown destinations
 * are public-only in direct mode; explicitly account-owned URLs may be local.
 * Set before connecting. Paging/reconnects retain the choice. */
gboolean gh_relay_scope_set_url_address_trusted(GhRelayScope *self, const gchar *url,
                                                  gboolean trusted, GError **error);
gboolean gh_relay_scope_url_address_trusted(const GhRelayScope *self, const gchar *url);
/* Unlike address_trusted, local access follows allow-local-network. */
gboolean gh_relay_scope_set_url_address_user_selected(GhRelayScope *self, const gchar *url,
                                              gboolean selected, GError **error);
gboolean gh_relay_scope_url_address_user_selected(const GhRelayScope *self, const gchar *url);

G_END_DECLS
#endif
