#ifndef NOSTR_RELAY_H
#define NOSTR_RELAY_H

#include "nostr-gobject-export.h"
#include <glib-object.h>
#include <gio/gio.h>
#include "nostr-enums.h"
#include "nostr-error.h"

G_BEGIN_DECLS

/* Forward declarations - these types are defined in core libnostr headers.
 * We only forward-declare them here to avoid pulling in all of libnostr's
 * headers which can cause type conflicts. The actual struct definitions
 * come from nostr-relay.h, nostr-event.h, nostr-filter.h in libnostr. */

/* Core NostrRelay type (from libnostr/include/nostr-relay.h) */
#ifndef NOSTR_RELAY_FORWARD_DECLARED
#define NOSTR_RELAY_FORWARD_DECLARED
struct NostrRelay;
typedef struct NostrRelay NostrRelay;
#endif

/* Core NostrEvent type (from libnostr/include/nostr-event.h) */
#ifndef NOSTR_EVENT_FORWARD_DECLARED
#define NOSTR_EVENT_FORWARD_DECLARED
/* Note: Core uses struct _NostrEvent internally */
typedef struct _NostrEvent NostrEvent;
#endif

/* Core NostrFilter type (from libnostr/include/nostr-filter.h) */
#ifndef NOSTR_FILTER_FORWARD_DECLARED
#define NOSTR_FILTER_FORWARD_DECLARED
typedef struct NostrFilter NostrFilter;
#endif

/* Define GNostrRelay GObject */
/* GLib wrapper type is prefixed with G to avoid clashing with core NostrRelay */
#define GNOSTR_TYPE_RELAY (gnostr_relay_get_type())
NOSTR_GOBJECT_API G_DECLARE_FINAL_TYPE(GNostrRelay, gnostr_relay, GNOSTR, RELAY, GObject)

/**
 * GNostrRelay:
 *
 * A GObject wrapper for Nostr relay connections implementing NIP-01.
 * Provides property notifications and signals for connection state,
 * events, notices, and relay protocol messages.
 */

/* Signal indices */
enum {
    GNOSTR_RELAY_SIGNAL_STATE_CHANGED,
    GNOSTR_RELAY_SIGNAL_EVENT_RECEIVED,
    GNOSTR_RELAY_SIGNAL_NOTICE,
    GNOSTR_RELAY_SIGNAL_OK,
    GNOSTR_RELAY_SIGNAL_EOSE,
    GNOSTR_RELAY_SIGNAL_CLOSED,
    GNOSTR_RELAY_SIGNAL_ERROR,
    GNOSTR_RELAY_SIGNAL_NIP11_INFO,
    GNOSTR_RELAY_SIGNAL_AUTH_CHALLENGE,
    GNOSTR_RELAY_SIGNAL_AUTH_RESULT, /* nostrc-7i6w; appended */
    GNOSTR_RELAY_SIGNALS_COUNT
};

/* Legacy signal indices for backward compatibility */
enum {
    SIGNAL_CONNECTED = 0,
    SIGNAL_DISCONNECTED,
    SIGNAL_EVENT_RECEIVED,
    SIGNAL_ERROR,
    NOSTR_RELAY_SIGNALS_COUNT
};

/* GObject convenience API (prefixed with gnostr_ to avoid clashes with core
 * libnostr C API which uses nostr_relay_*). */

/**
 * gnostr_relay_new:
 * @url: the relay URL (e.g., "wss://nos.lol")
 *
 * Creates a new GNostrRelay with the given URL.
 * The URL is a construct-only property.
 *
 * Returns: (transfer full): a new #GNostrRelay
 */
NOSTR_GOBJECT_API GNostrRelay *gnostr_relay_new(const gchar *url);

/**
 * gnostr_relay_connect:
 * @self: a #GNostrRelay
 * @error: (nullable): return location for a #GError
 *
 * Synchronously connects to the relay.
 * Emits "state-changed" signal on state transitions.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
NOSTR_GOBJECT_API gboolean gnostr_relay_connect(GNostrRelay *self, GError **error);

/**
 * gnostr_relay_connect_async:
 * @self: a #GNostrRelay
 * @cancellable: (nullable): optional #GCancellable object
 * @callback: (scope async): callback to call when operation completes
 * @user_data: (closure): user data for @callback
 *
 * Asynchronously connects to the relay.
 * Emits "state-changed" signal on state transitions.
 */
NOSTR_GOBJECT_API void gnostr_relay_connect_async(GNostrRelay *self,
                                 GCancellable *cancellable,
                                 GAsyncReadyCallback callback,
                                 gpointer user_data);

/**
 * gnostr_relay_connect_finish:
 * @self: a #GNostrRelay
 * @result: a #GAsyncResult
 * @error: (nullable): return location for a #GError
 *
 * Finishes an asynchronous connection operation.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
NOSTR_GOBJECT_API gboolean gnostr_relay_connect_finish(GNostrRelay *self,
                                      GAsyncResult *result,
                                      GError **error);

/**
 * gnostr_relay_disconnect:
 * @self: a #GNostrRelay
 *
 * Disconnects from the relay. State signals are dispatched on the global
 * default main context. When called on that context, disconnect also fences
 * older queued state notifications. From another context a notification
 * already being dispatched on the default context may still run.
 */
NOSTR_GOBJECT_API void gnostr_relay_disconnect(GNostrRelay *self);

/**
 * gnostr_relay_publish:
 * @self: a #GNostrRelay
 * @event: a #NostrEvent to publish
 * @error: (nullable): return location for a #GError
 *
 * Publishes an event to the relay.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
NOSTR_GOBJECT_API gboolean gnostr_relay_publish(GNostrRelay *self, NostrEvent *event, GError **error);

/**
 * gnostr_relay_query_sync:
 * @self: a #GNostrRelay
 * @filter: a #NostrFilter
 * @error: (nullable): return location for a #GError
 *
 * Synchronously queries events from the relay.
 * Deprecated: Use subscription-based API instead.
 *
 * Returns: (element-type NostrEvent) (transfer full) (nullable): array of events
 */
NOSTR_GOBJECT_API GPtrArray *gnostr_relay_query_sync(GNostrRelay *self, NostrFilter *filter, GError **error);

/* Property accessors */

/**
 * gnostr_relay_get_url:
 * @self: a #GNostrRelay
 *
 * Gets the relay URL.
 *
 * Returns: (transfer none) (nullable): the relay URL
 */
NOSTR_GOBJECT_API const gchar *gnostr_relay_get_url(GNostrRelay *self);

/**
 * gnostr_relay_get_state:
 * @self: a #GNostrRelay
 *
 * Gets the current connection state.
 *
 * Returns: the current #GNostrRelayState
 */
NOSTR_GOBJECT_API GNostrRelayState gnostr_relay_get_state(GNostrRelay *self);

/**
 * gnostr_relay_get_connected:
 * @self: a #GNostrRelay
 *
 * Gets whether the relay is currently connected.
 * This is a derived property (state == NOSTR_RELAY_STATE_CONNECTED).
 *
 * Returns: %TRUE if connected, %FALSE otherwise
 */
NOSTR_GOBJECT_API gboolean gnostr_relay_get_connected(GNostrRelay *self);

/**
 * gnostr_relay_get_core_relay:
 * @self: a #GNostrRelay
 *
 * Gets the underlying core NostrRelay pointer.
 * For advanced use cases requiring direct libnostr API access.
 *
 * Returns: (transfer none) (nullable): the core NostrRelay pointer
 */
NOSTR_GOBJECT_API NostrRelay *gnostr_relay_get_core_relay(GNostrRelay *self);

/* ---- NIP-11 Relay Information (nostrc-20) ---- */

/* Opaque NIP-11 info type - actually RelayInformationDocument* from nip11.h */
typedef struct RelayInformationDocument GNostrRelayNip11Info;

/**
 * gnostr_relay_get_nip11_info:
 * @self: a #GNostrRelay
 *
 * Gets the cached NIP-11 relay information document, if available.
 * The info is fetched automatically when the relay connects.
 *
 * Returns: (transfer none) (nullable): the NIP-11 info, or %NULL if not yet fetched
 */
NOSTR_GOBJECT_API const GNostrRelayNip11Info *gnostr_relay_get_nip11_info(GNostrRelay *self);

/**
 * gnostr_relay_supports_nip:
 * @self: a #GNostrRelay
 * @nip: the NIP number to check (e.g. 11, 42, 50)
 *
 * Checks if the relay advertises support for a given NIP.
 * Returns %FALSE if NIP-11 info has not been fetched yet.
 *
 * Returns: %TRUE if the relay supports the given NIP
 */
NOSTR_GOBJECT_API gboolean gnostr_relay_supports_nip(GNostrRelay *self, gint nip);

/**
 * gnostr_relay_fetch_nip11_async:
 * @self: a #GNostrRelay
 *
 * Manually triggers a NIP-11 info fetch. Normally this happens
 * automatically on connect, but can be called to refresh.
 * Emits "nip11-info-fetched" signal when complete.
 */
NOSTR_GOBJECT_API void gnostr_relay_fetch_nip11_async(GNostrRelay *self);

/* ---- NIP-42 Relay Authentication (nostrc-7og) ---- */

/**
 * GNostrRelayAuthSignFunc:
 * @event: (transfer none): the unsigned kind 22242 auth event to sign
 * @error: (out) (optional): return location for a signing error
 * @user_data: user data
 *
 * Callback used to sign a NIP-42 authentication event.
 * The implementation should sign the event in place (setting id/pubkey/sig).
 */
typedef void (*GNostrRelayAuthSignFunc)(NostrEvent *event,
                                        GError **error,
                                        gpointer user_data);

/**
 * gnostr_relay_set_auth_handler:
 * @self: a #GNostrRelay
 * @sign_func: (nullable) (scope notified): signing callback, or %NULL to clear
 * @user_data: (closure): user data for @sign_func
 * @destroy: (nullable): destroy notify for @user_data
 *
 * Sets the NIP-42 authentication handler. When an AUTH challenge is
 * received from the relay, the signing function will be called
 * automatically to produce a signed kind 22242 event response. It is sent
 * as ["AUTH",event] through the core relay's NIP-42 session
 * (nostr_relay_send_auth()): its OK is correlated by event id, reported by
 * #GNostrRelay::auth-result, and only an accepted AUTH sets
 * gnostr_relay_get_authenticated().
 *
 * If no handler is set, AUTH challenges are still emitted via the
 * "auth-challenge" signal but no automatic response is sent.
 *
 * @destroy runs when the handler is replaced or the relay finalized, or,
 * if gnostr_relay_authenticate() is signing with it on another thread at
 * that moment, when that call returns (on that thread).
 *
 * Deprecated: 3.1: @sign_func signs synchronously on the main loop and
 * answers every challenge of every connection with the same identity. Use
 * nostr_relay_set_auth_signer_full() on gnostr_relay_get_core_relay(): an
 * asynchronous, cancellable signer chosen per connection, with on-demand
 * policy and generation binding (nostrc-7i6w).
 */
NOSTR_GOBJECT_API void gnostr_relay_set_auth_handler(GNostrRelay *self,
                                    GNostrRelayAuthSignFunc sign_func,
                                    gpointer user_data,
                                    GDestroyNotify destroy);

/**
 * gnostr_relay_authenticate:
 * @self: a #GNostrRelay
 * @error: (nullable): return location for a #GError
 *
 * Manually triggers NIP-42 authentication using the stored challenge
 * and the previously configured auth handler.
 *
 * Returns: %TRUE if the AUTH event was sent (its result follows as
 * #GNostrRelay::auth-result), %FALSE on error
 */
NOSTR_GOBJECT_API gboolean gnostr_relay_authenticate(GNostrRelay *self, GError **error);

/**
 * gnostr_relay_get_authenticated:
 * @self: a #GNostrRelay
 *
 * Returns: %TRUE once the relay answered this connection's AUTH with OK
 *   true (nostrc-7i6w: no longer as soon as the AUTH was sent)
 */
NOSTR_GOBJECT_API gboolean gnostr_relay_get_authenticated(GNostrRelay *self);

/* Terminal process-wide drain, called from the UI/context-owner thread while
 * callback owners are still alive, not from a relay callback or worker. Cancels
 * every wrapper, dispatches captured contexts until GTask callbacks retire,
 * and joins its transport/cleanup workers. The shared LWS engine stops after
 * non-GObject core owners drain, through its own terminal/atexit shutdown.
 * This drain also runs at normal exit as a backstop. No new relay work is allowed afterward;
 * ordinary pool release must not call this. Dependency calls already executing
 * are drained without freeing their inputs; the contexts remain responsive. */
NOSTR_GOBJECT_API void gnostr_relay_workers_shutdown(void);

G_END_DECLS

#endif /* NOSTR_RELAY_H */
