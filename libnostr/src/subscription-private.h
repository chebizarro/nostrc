#ifndef NOSTR_SUBSCRIPTION_PRIVATE_H
#define NOSTR_SUBSCRIPTION_PRIVATE_H

#include "nostr-event.h"
#include "nostr-filter.h"
#include "go.h"
#include "nostr-relay.h"
#include <stdatomic.h>
#include <stdint.h>

/* ========================================================================
 * Queue Capacity Configuration (nostrc-3g8)
 * ======================================================================== */

#define NOSTR_QUEUE_CAPACITY_DEFAULT 4096   /* Default queue size */
#define NOSTR_QUEUE_CAPACITY_MIN     256    /* Minimum queue size */
#define NOSTR_QUEUE_CAPACITY_MAX     16384  /* Maximum queue size */
#define NOSTR_QUEUE_GROW_THRESHOLD   80     /* Grow when utilization exceeds 80% */
#define NOSTR_QUEUE_SHRINK_THRESHOLD 25     /* Shrink when utilization below 25% */
#define NOSTR_QUEUE_SHRINK_DELAY_SEC 30     /* Wait 30s before shrinking */

/* Global adaptive capacity state - tracks historical usage for new subscriptions */
typedef struct {
    _Atomic uint32_t suggested_capacity;     /* Capacity to use for new subscriptions */
    _Atomic uint32_t max_observed_peak;      /* Highest peak depth seen across all subs */
    _Atomic int64_t last_capacity_adjust_us; /* When capacity was last adjusted */
} AdaptiveCapacityState;

/* Get the global adaptive capacity state */
AdaptiveCapacityState *nostr_subscription_get_adaptive_state(void);

/* Suggest capacity for a new subscription based on historical usage */
uint32_t nostr_subscription_suggest_capacity(void);

/* Report peak usage to adaptive state (called periodically or on high utilization) */
void nostr_subscription_report_peak_usage(uint32_t peak_depth, uint32_t capacity);

/**
 * QueueMetrics - Per-subscription queue health instrumentation
 *
 * Tracks queue state to establish baseline before optimization.
 * All atomic fields are safe to read from any thread.
 */
typedef struct {
    _Atomic uint64_t events_enqueued;      // Total events added to queue
    _Atomic uint64_t events_dequeued;      // Total events processed (consumer-reported)
    _Atomic uint64_t events_dropped;       // Total events dropped (queue full)
    _Atomic uint32_t current_depth;        // Current queue size
    _Atomic uint32_t peak_depth;           // High water mark
    uint32_t queue_capacity;               // Max queue size (immutable after init)
    _Atomic int64_t last_enqueue_time_us;  // Timestamp of last enqueue (microseconds)
    _Atomic int64_t last_dequeue_time_us;  // Timestamp of last dequeue (microseconds)
    _Atomic uint64_t total_wait_time_us;   // Cumulative time events spent in queue
    _Atomic int64_t created_time_us;       // When subscription was created
} QueueMetrics;

/* nostrc-c8rjw: a reconnect REQ's `since` filters its live EVENTs too, not just
 * its stored ones. Reach back this far before the resume cursor so a publisher
 * whose clock runs behind ours is still delivered; replays are deduplicated by
 * event id. */
#define NOSTR_REFIRE_OVERLAP_SECONDS 60

/* Fixed-size FIFO hash cache. An evicted ID may be delivered again on replay,
 * but an unseen ID is never rejected by the dedup cache. */
#define SEEN_CURSOR_CAPACITY 1024
#define SEEN_CURSOR_BUCKETS 2048

typedef struct {
    char id[65];
    uint16_t next; /* index + 1; zero means end of chain */
} SeenCursorEvent;

typedef struct {
    SeenCursorEvent entries[SEEN_CURSOR_CAPACITY];
    uint16_t buckets[SEEN_CURSOR_BUCKETS];
    uint16_t count;
    uint16_t next_evict;
} SeenCursorEvents;

typedef struct _SubscriptionPrivate {
    int counter;
    char *id;
    GoChannel *count_result;

    bool (*match)(NostrFilters*, NostrEvent*);
    _Atomic bool live;
    _Atomic bool eosed;
    _Atomic bool closed;
    _Atomic bool unsubbed;
    _Atomic bool events_channel_closed;
    /* Newest event that was not dated ahead of the local clock on receipt. */
    _Atomic int64_t last_seen_created_at;
    /* IDs a reconnect REQ could replay: guarded by sub_mutex */
    SeenCursorEvents *seen_events;
    bool deliver_duplicates; /* opt-in RPC response replay, guarded by sub_mutex */
    bool preserve_filters_on_recovery; /* guarded by sub_mutex */
    unsigned recovery_window; /* seconds; consumer owns admission/dedup, guarded by sub_mutex */
    uint64_t queue_overflows; /* guarded by sub_mutex */
    int64_t overflow_since; /* oldest missed timestamp, or INT64_MAX when clear */
    bool refired; /* the current REQ may replay delivered IDs, guarded by sub_mutex */
    CancelFunc cancel;

    /* Refcount for safe concurrent access (nostrc-nr96).
     * Starts at 1, incremented by ref(), decremented by unref().
     * Actual free happens when refcount drops to 0. */
    _Atomic int refcount;

    /* SimplePool's sole consumer uses producer positions, not queue depth.
     * Public EVENT/EOSE/CLOSED channels and their payload ownership are unchanged.
     * All fields below are guarded by sub_mutex. The retained wake channel holds
     * no pool pointer and may safely outlive the pool while a sub is retained. */
    GoChannel *ordered_notify;
    GoChannel *ordered_drained; /* coalesced low-water notification, lazy */
    NostrEvent **ordered_verified; /* non-owning markers, indexed by queue position */
    bool ordered_waiting_for_drain;
    uint64_t ordered_enqueued;
    uint64_t ordered_consumed;
    uint64_t ordered_generation;
    uint64_t ordered_generation_start;
    uint64_t ordered_eose_position;
    int64_t ordered_eose_time;
    bool ordered_eose_pending;
    uint64_t ordered_closed_position;
    bool ordered_closed_pending;
    /* nostrc-7i6w: wire-order stamps of the pending EOSE/CLOSED. */
    NostrRelayFrameInfo ordered_eose_frame;
    NostrRelayFrameInfo ordered_closed_frame;

    LongAdder *stored_event_counter;

    nsync_mu sub_mutex;
    nsync_mu fire_mutex; /* REQ ordering only; never acquired by dispatch/retirement */
    // Wait for lifecycle thread to exit before freeing
    GoWaitGroup wg;

    // Queue health metrics (nostrc-sjv)
    QueueMetrics metrics;

    /* nostrc-prqu.4: set once the subscription has been inserted into
     * relay->subscriptions (the map message_loop dispatches EVENT/EOSE/CLOSED
     * from). Registration is one-shot: once nostr_subscription_free() or the
     * async cleanup removes the entry, a late refire must not resurrect it. */
    _Atomic bool registered;

    /* nostrc-jw23: sub->filters came through nostr_subscription_set_filters()
     * ("takes full ownership") and are freed with the subscription. Filters
     * given to nostr_subscription_new() are borrowed. Guarded by sub_mutex. */
    bool owns_filters;
} SubscriptionPrivate;

struct NostrSubscription; /* forward */
struct NostrSubscription *nostr_subscription_new(NostrRelay *relay, NostrFilters *filters);
void *nostr_subscription_start(void *arg);
/* Consumes event; true means a full delivery queue broke continuity. */
bool nostr_subscription_dispatch_event(struct NostrSubscription *sub, NostrEvent *event);
struct _NostrConnection;
/* As above, but only for EVENTs that passed full wire validation. */
bool nostr_subscription_dispatch_wire_event(struct NostrSubscription *sub, NostrEvent *event,
                                             struct _NostrConnection *conn, GoContext *relay_ctx);
void nostr_subscription_invalidate_eose(struct NostrSubscription *sub);
void nostr_subscription_dispatch_eose(struct NostrSubscription *sub);

/* Internal ordered consumption for SimplePool only. One consumer per managed
 * subscription; direct channel users retain the existing public channel API. */
typedef enum {
    NOSTR_ORDERED_NONE, NOSTR_ORDERED_EVENT, NOSTR_ORDERED_EOSE,
    NOSTR_ORDERED_CLOSED, NOSTR_ORDERED_STOP
} NostrOrderedKind;
typedef struct {
    NostrEvent *event; /* transferred on EVENT */
    bool verified_wire; /* event->id is canonical for this delivery */
    char *reason;     /* transferred on CLOSED */
    uint64_t generation;
    int64_t live_since; /* producer EOSE time, zero for history/retired frames */
    NostrRelayFrameInfo frame; /* EOSE/CLOSED: the relay frame's stamp (nostrc-7i6w) */
} NostrOrderedDelivery;
bool nostr_subscription_enable_ordered(struct NostrSubscription *sub, GoChannel *notify);
NostrOrderedKind nostr_subscription_next_ordered(struct NostrSubscription *sub,
                                                NostrOrderedDelivery *delivery);
int64_t nostr_subscription_ordered_live_since(struct NostrSubscription *sub,
                                             uint64_t generation, int64_t since);
void nostr_subscription_preserve_filters_on_recovery(struct NostrSubscription *sub);
int64_t nostr_subscription_prepare_refire(struct NostrSubscription *sub);
void nostr_subscription_dispatch_closed(struct NostrSubscription *sub, const char *reason);
/* nostrc-7i6w: as above, carrying the relay frame's stamp (NULL: none). */
void nostr_subscription_dispatch_closed_info(struct NostrSubscription *sub, const char *reason,
                                             const NostrRelayFrameInfo *frame);
void nostr_subscription_dispatch_eose_info(struct NostrSubscription *sub,
                                           const NostrRelayFrameInfo *frame);
bool nostr_subscription_refire_since(struct NostrSubscription *sub, int64_t since, Error **err);
/* Insert @sub into its relay's dispatch map (idempotent, one-shot; takes the
 * relay priv mutex). Called by nostr_relay_prepare_subscription() and lazily
 * by nostr_subscription_fire() for subscriptions made with
 * nostr_subscription_new() (nostrc-prqu.4). */
void nostr_subscription_register_with_relay(struct NostrSubscription *sub);

#endif // NOSTR_SUBSCRIPTION_PRIVATE_H
