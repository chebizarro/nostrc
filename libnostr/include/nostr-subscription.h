#ifndef __NOSTR_SUBSCRIPTION_H__
#define __NOSTR_SUBSCRIPTION_H__

#include "nostr-export.h"

/* Canonical Nostr subscription API (GLib-friendly C interface). */

#include <stdbool.h>
#include <stdint.h>
#include "nostr-filter.h"
#include "nostr-relay.h"
#include "channel.h"  /* GoChannel */
#include "context.h"  /* GoContext */

#ifdef __cplusplus
extern "C" {
#endif

/* Canonical NostrSubscription type */
typedef struct _SubscriptionPrivate SubscriptionPrivate; /* private struct */
typedef struct NostrSubscription {
    SubscriptionPrivate *priv;
    NostrRelay *relay;
    NostrFilters *filters;
    GoChannel *events;
    GoChannel *end_of_stored_events;
    GoChannel *closed_reason;
    GoContext *context;
} NostrSubscription;


/* GI-facing API (stable symbol names) */
/* nostr_subscription_new: create a subscription on @relay. It is registered
 * for EVENT/EOSE/CLOSED dispatch the first time nostr_subscription_fire() runs
 * (nostr_relay_prepare_subscription() registers it immediately). */
/* @filters is borrowed. Keep it alive until unsubscribe/free/free_async returns
 * (free_async must return a handle); cleanup_abandon does not extend this borrow.
 * Do not mutate filters concurrently with fire/refire. set_filters transfers ownership. */
NOSTR_API NostrSubscription *nostr_subscription_new(NostrRelay *relay, NostrFilters *filters);
NOSTR_API void               nostr_subscription_free(NostrSubscription *sub);
/* Opt in before firing when the consumer owns deduplication and must reply to
 * redelivered RPC envelopes. Default false preserves cursor-boundary dedup. */
NOSTR_API void nostr_subscription_set_duplicate_delivery(NostrSubscription *sub, bool enabled);
/* Opt-in bounded recovery for RPC consumers which enforce freshness and own
 * durable deduplication. No received event advances a recovery watermark;
 * reconnect uses now-seconds instead. Set before firing; zero restores normal
 * enqueue-derived cursors. This does not filter delivery or alter admission. */
NOSTR_API void nostr_subscription_set_recovery_window(NostrSubscription *sub, unsigned seconds);

/**
 * nostr_subscription_ref:
 * @sub: subscription to reference
 *
 * Increments the subscription's reference count. Use this when holding a
 * pointer to a subscription that may be freed concurrently (e.g. during
 * relay reconnect refire). Caller must call nostr_subscription_unref()
 * when done.
 *
 * Returns: @sub (for convenience chaining)
 */
NOSTR_API NostrSubscription *nostr_subscription_ref(NostrSubscription *sub);

/**
 * nostr_subscription_unref:
 * @sub: subscription to unreference
 *
 * Decrements the subscription's reference count. When the count reaches
 * zero, the subscription is freed. This is the counterpart to
 * nostr_subscription_ref().
 */
NOSTR_API void               nostr_subscription_unref(NostrSubscription *sub);
/* Returns newly allocated copy of ID (caller frees). */
NOSTR_API char              *nostr_subscription_get_id(NostrSubscription *sub);
NOSTR_API void               nostr_subscription_unsubscribe(NostrSubscription *sub);
NOSTR_API void               nostr_subscription_close(NostrSubscription *sub, Error **err);
NOSTR_API void               nostr_subscription_wait(NostrSubscription *sub);
NOSTR_API bool               nostr_subscription_subscribe(NostrSubscription *sub, NostrFilters *filters, Error **err);
NOSTR_API bool               nostr_subscription_fire(NostrSubscription *sub, Error **err);

/* Async cleanup API - non-blocking subscription cleanup with timeout */
typedef struct AsyncCleanupHandle AsyncCleanupHandle;

/**
 * nostr_subscription_free_async:
 * @sub: subscription to cleanup
 * @timeout_ms: maximum time to wait for cleanup (0 = no timeout)
 *
 * Initiates async cleanup of subscription. Returns immediately with a handle.
 * Fire/refire is synchronously revoked before successful return; borrowed filters
 * may then be freed even if cleanup is still running or the handle is abandoned.
 * Physical cleanup runs in the background.
 *
 * Returns: (transfer full): handle to track cleanup progress, or NULL on error
 */
NOSTR_API AsyncCleanupHandle *nostr_subscription_free_async(NostrSubscription *sub, uint64_t timeout_ms);

/**
 * nostr_subscription_cleanup_wait:
 * @handle: cleanup handle from nostr_subscription_free_async
 * @timeout_ms: additional time to wait (0 = check status only)
 *
 * Wait for async cleanup to complete. Can be called multiple times.
 *
 * Returns: true if cleanup completed successfully, false if still in progress or timed out
 */
NOSTR_API bool nostr_subscription_cleanup_wait(AsyncCleanupHandle *handle, uint64_t timeout_ms);

/**
 * nostr_subscription_cleanup_abandon:
 * @handle: (transfer full): cleanup handle to abandon
 *
 * Abandon cleanup attempt and leak the subscription. Frees the handle.
 * Use when timeout has expired and you want to stop waiting.
 */
NOSTR_API void nostr_subscription_cleanup_abandon(AsyncCleanupHandle *handle);

/**
 * nostr_subscription_cleanup_is_complete:
 * @handle: cleanup handle
 *
 * Check if cleanup has completed (non-blocking).
 *
 * Returns: true if cleanup finished (success or timeout), false if still in progress
 */
NOSTR_API bool nostr_subscription_cleanup_is_complete(AsyncCleanupHandle *handle);

/**
 * nostr_subscription_cleanup_timed_out:
 * @handle: cleanup handle
 *
 * Check if cleanup timed out (subscription was leaked).
 *
 * Returns: true if cleanup timed out and subscription was leaked
 */
NOSTR_API bool nostr_subscription_cleanup_timed_out(AsyncCleanupHandle *handle);

/* Accessors for public fields/state (for future GObject properties) */

/* Identity */
/**
 * nostr_subscription_get_id_const:
 * @sub: (nullable): subscription
 *
 * Returns: (transfer none) (nullable): internal ID string
 */
NOSTR_API const char *nostr_subscription_get_id_const(const NostrSubscription *sub);

/* Associations */
/**
 * nostr_subscription_get_relay:
 * @sub: (nullable): subscription
 *
 * Returns: (transfer none) (nullable): associated relay
 */
NOSTR_API NostrRelay   *nostr_subscription_get_relay(const NostrSubscription *sub);
/**
 * nostr_subscription_get_filters:
 * @sub: (nullable): subscription
 *
 * Returns: (transfer none) (nullable): associated filters
 */
NOSTR_API NostrFilters *nostr_subscription_get_filters(const NostrSubscription *sub);
/**
 * nostr_subscription_set_filters:
 * @sub: (nullable): subscription (no-op if NULL)
 * @filters: (transfer full) (nullable): new filters; previous freed if different
 *
 * Ownership: takes full ownership of @filters.
 */
NOSTR_API void          nostr_subscription_set_filters(NostrSubscription *sub, NostrFilters *filters);

/* Channels (transfer none): producer owns them */
/**
 * nostr_subscription_get_events_channel:
 * @sub: (nullable): subscription
 *
 * Returns: (transfer none) (nullable): events channel owned by subscription
 */
NOSTR_API GoChannel    *nostr_subscription_get_events_channel(const NostrSubscription *sub);
/**
 * nostr_subscription_get_eose_channel:
 * @sub: (nullable): subscription
 *
 * A full channel coalesces later reconnect EOSE notifications rather than
 * blocking relay event processing. Drain promptly if observing each REQ phase.
 *
 * Returns: (transfer none) (nullable): EOSE notification channel
 */
NOSTR_API GoChannel    *nostr_subscription_get_eose_channel(const NostrSubscription *sub);
/**
 * nostr_subscription_get_closed_channel:
 * @sub: (nullable): subscription
 *
 * Returns: (transfer none) (nullable): CLOSED reason channel; carries (const char*)
 */
NOSTR_API GoChannel    *nostr_subscription_get_closed_channel(const NostrSubscription *sub);

/* Context */
/**
 * nostr_subscription_get_context:
 * @sub: (nullable): subscription
 *
 * Returns: (transfer none) (nullable): cancellation context for lifecycle
 */
NOSTR_API GoContext    *nostr_subscription_get_context(const NostrSubscription *sub);

/* Lifecycle flags */
/**
 * nostr_subscription_is_live:
 * @sub: (nullable): subscription
 *
 * Returns: whether subscription is currently live
 */
NOSTR_API bool          nostr_subscription_is_live(const NostrSubscription *sub);
/**
 * nostr_subscription_is_eosed:
 * @sub: (nullable): subscription
 *
 * Returns: whether EOSE has been observed for the current REQ; reconnect
 * resets this to false until that REQ's EOSE arrives.
 */
NOSTR_API bool          nostr_subscription_is_eosed(const NostrSubscription *sub);
/**
 * nostr_subscription_is_closed:
 * @sub: (nullable): subscription
 *
 * Returns: whether CLOSED was observed and emitted
 */
NOSTR_API bool          nostr_subscription_is_closed(const NostrSubscription *sub);

/**
 * nostr_subscription_get_last_seen_created_at:
 * @sub: (nullable): subscription
 *
 * Returns the highest event created_at timestamp successfully dispatched to
 * this subscription, excluding events dated ahead of the local clock when they
 * arrived. A reconnect resumes the REQ from shortly before it and suppresses
 * the already-delivered event ids it replays.
 *
 * Returns: Unix timestamp, or 0 if no event has been seen.
 */
NOSTR_API int64_t       nostr_subscription_get_last_seen_created_at(const NostrSubscription *sub);

/* Instrumentation: counters */
/**
 * nostr_subscription_events_enqueued:
 * Returns total number of events successfully enqueued into the subscription's event channel.
 */
NOSTR_API unsigned long long nostr_subscription_events_enqueued(const NostrSubscription *sub);
/**
 * nostr_subscription_events_dropped:
 * Returns total number of events dropped at dispatch due to queue full/closed or not-live.
 */
NOSTR_API unsigned long long nostr_subscription_events_dropped(const NostrSubscription *sub);

/* ========================================================================
 * Queue Health Metrics API (nostrc-sjv)
 * ======================================================================== */

/**
 * NostrQueueMetrics:
 *
 * Snapshot of queue health metrics for a subscription.
 * Use nostr_subscription_get_queue_metrics() to populate.
 */
typedef struct {
    uint64_t events_enqueued;      /**< Total events added to queue */
    uint64_t events_dequeued;      /**< Total events processed (consumer-reported) */
    uint64_t events_dropped;       /**< Total events dropped (queue full) */
    uint32_t current_depth;        /**< Current queue size */
    uint32_t peak_depth;           /**< High water mark */
    uint32_t queue_capacity;       /**< Max queue size */
    int64_t last_enqueue_time_us;  /**< Timestamp of last enqueue (microseconds since epoch) */
    int64_t last_dequeue_time_us;  /**< Timestamp of last dequeue (microseconds since epoch) */
    uint64_t total_wait_time_us;   /**< Cumulative time events spent in queue */
} NostrQueueMetrics;

/**
 * nostr_subscription_mark_event_consumed:
 * @sub: subscription
 * @enqueue_time_us: optional timestamp when event was enqueued (0 to skip latency tracking)
 *
 * Called by consumers after processing an event from the subscription channel.
 * Updates dequeue counters and latency metrics. The enqueue_time_us parameter
 * allows precise wait-time calculation if the caller tracks when events were queued.
 */
NOSTR_API void nostr_subscription_mark_event_consumed(NostrSubscription *sub, int64_t enqueue_time_us);

/**
 * nostr_subscription_get_queue_metrics:
 * @sub: subscription to query
 * @out: (out): metrics output structure
 *
 * Gets a snapshot of queue health metrics. All fields are atomic-safe reads.
 * If sub is NULL, out is zeroed.
 *
 * Derived metrics (calculate from snapshot):
 * - Drop rate: events_dropped / events_enqueued (target: < 0.1%)
 * - Queue utilization: current_depth / queue_capacity (target: < 80%)
 * - Avg latency: total_wait_time_us / events_dequeued (target: < 100ms)
 */
NOSTR_API void nostr_subscription_get_queue_metrics(const NostrSubscription *sub, NostrQueueMetrics *out);

/* Delivery queue saturation only (unlike events_dropped). A receive-queue
 * overflow has unknown subscription scope; see nostr_relay_get_queue_overflows. */
NOSTR_API uint64_t nostr_subscription_get_queue_overflows(const NostrSubscription *sub);

/* ========================================================================
 * Producer-side Rate Limiting (nostrc-7u2)
 * ======================================================================== */

/* NostrEventPriority is defined in nostr-event.h */

/**
 * nostr_subscription_get_queue_utilization:
 * @sub: subscription to query
 *
 * Returns queue utilization as percentage (0-100).
 * Utilization = current_depth * 100 / queue_capacity.
 *
 * Returns: utilization percentage, or 0 if sub is NULL
 */
NOSTR_API uint32_t nostr_subscription_get_queue_utilization(const NostrSubscription *sub);

/**
 * nostr_subscription_should_throttle:
 * @sub: subscription to query
 *
 * Checks if producer should throttle due to high queue utilization.
 * Returns true if utilization > 90%.
 *
 * Returns: true if producer should pause/slow down
 */
NOSTR_API bool nostr_subscription_should_throttle(const NostrSubscription *sub);

/**
 * nostr_subscription_get_throttle_delay_us:
 * @sub: subscription to query
 *
 * Returns recommended throttle delay in microseconds based on queue pressure.
 * - < 80% utilization: 0 (no delay)
 * - 80-90% utilization: 1000 us (1ms)
 * - 90-95% utilization: 10000 us (10ms)
 * - > 95% utilization: 50000 us (50ms)
 *
 * Returns: delay in microseconds, or 0 if no throttling needed
 */
NOSTR_API uint64_t nostr_subscription_get_throttle_delay_us(const NostrSubscription *sub);

#ifdef __cplusplus
}
#endif

#endif /* __NOSTR_SUBSCRIPTION_H__ */
