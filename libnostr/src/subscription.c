#include "nostr-envelope.h"
#include "nostr-filter.h"
#include "nostr-event.h"
#include "nostr-subscription.h"
#include "json.h"
#include "relay-private.h"
#include "nostr-relay.h"
#include "subscription-private.h"
#include "connection-private.h"
#include "nostr-relay.h"
#include "nostr/metrics.h"
#include "nostr_log.h"
#include "select.h"
#include <openssl/ssl.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
#include <time.h>
#include <sys/time.h>

static _Atomic long long g_sub_counter = 1;

static uint16_t seen_cursor_bucket(const char *id) {
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < 64; i++)
        hash = (hash ^ (unsigned char)id[i]) * 16777619u;
    return (uint16_t)(hash % SEEN_CURSOR_BUCKETS);
}

static bool seen_cursor_contains(const SeenCursorEvents *seen, const char *id) {
    if (!seen) return false;
    uint16_t index = seen->buckets[seen_cursor_bucket(id)];
    while (index) {
        const SeenCursorEvent *entry = &seen->entries[index - 1];
        if (strcmp(entry->id, id) == 0) return true;
        index = entry->next;
    }
    return false;
}

static void seen_cursor_add(SeenCursorEvents **seen_ptr, const char *id) {
    SeenCursorEvents *seen = *seen_ptr;
    if (!seen) {
        seen = calloc(1, sizeof(*seen));
        if (!seen) {
            /* Cache allocation failure may cause redelivery, never event loss. */
            nostr_metric_counter_add("sub_event_cursor_oom_untracked", 1);
            return;
        }
        *seen_ptr = seen;
    }

    uint16_t index;
    if (seen->count < SEEN_CURSOR_CAPACITY) {
        index = seen->count++;
    } else {
        index = seen->next_evict;
        uint16_t old_bucket = seen_cursor_bucket(seen->entries[index].id);
        uint16_t *link = &seen->buckets[old_bucket];
        while (*link && *link != index + 1)
            link = &seen->entries[*link - 1].next;
        if (*link) *link = seen->entries[index].next;
        nostr_metric_counter_add("sub_event_cursor_eviction", 1);
    }
    seen->next_evict = (uint16_t)((index + 1) % SEEN_CURSOR_CAPACITY);
    memcpy(seen->entries[index].id, id, 65);
    uint16_t bucket = seen_cursor_bucket(id);
    seen->entries[index].next = seen->buckets[bucket];
    seen->buckets[bucket] = index + 1;
}

/* ========================================================================
 * Adaptive Queue Capacity (nostrc-3g8)
 * ======================================================================== */

static AdaptiveCapacityState g_adaptive_state = {
    .suggested_capacity = NOSTR_QUEUE_CAPACITY_DEFAULT,
    .max_observed_peak = 0,
    .last_capacity_adjust_us = 0
};

AdaptiveCapacityState *nostr_subscription_get_adaptive_state(void) {
    return &g_adaptive_state;
}

uint32_t nostr_subscription_suggest_capacity(void) {
    uint32_t suggested = atomic_load(&g_adaptive_state.suggested_capacity);

    /* Check environment override - allows explicit override for testing
     * Only MAX is enforced to prevent extreme memory usage.
     * MIN is not enforced to support test scenarios with small capacities. */
    const char *env = getenv("NOSTR_SUB_EVENTS_CAP");
    if (env && *env) {
        int v = atoi(env);
        if (v > 0) {
            if (v > NOSTR_QUEUE_CAPACITY_MAX) v = NOSTR_QUEUE_CAPACITY_MAX;
            return (uint32_t)v;
        }
    }

    /* Ensure suggested is within bounds for production use */
    if (suggested < NOSTR_QUEUE_CAPACITY_MIN) suggested = NOSTR_QUEUE_CAPACITY_MIN;
    if (suggested > NOSTR_QUEUE_CAPACITY_MAX) suggested = NOSTR_QUEUE_CAPACITY_MAX;

    return suggested;
}

void nostr_subscription_report_peak_usage(uint32_t peak_depth, uint32_t capacity) {
    if (capacity == 0) return;

    /* Update max observed peak */
    uint32_t old_max = atomic_load(&g_adaptive_state.max_observed_peak);
    while (peak_depth > old_max) {
        if (atomic_compare_exchange_weak(&g_adaptive_state.max_observed_peak, &old_max, peak_depth)) {
            break;
        }
    }

    /* Calculate utilization percentage */
    uint32_t utilization = (peak_depth * 100) / capacity;

    /* If utilization exceeded grow threshold, suggest larger capacity for future subs */
    if (utilization >= NOSTR_QUEUE_GROW_THRESHOLD) {
        uint32_t new_suggested = capacity * 2;
        if (new_suggested > NOSTR_QUEUE_CAPACITY_MAX) {
            new_suggested = NOSTR_QUEUE_CAPACITY_MAX;
        }

        uint32_t old_suggested = atomic_load(&g_adaptive_state.suggested_capacity);
        if (new_suggested > old_suggested) {
            if (atomic_compare_exchange_strong(&g_adaptive_state.suggested_capacity,
                                               &old_suggested, new_suggested)) {
                nostr_rl_log(NLOG_INFO, "queue",
                    "Adaptive capacity increased: %u -> %u (peak=%u, cap=%u, util=%u%%)",
                    old_suggested, new_suggested, peak_depth, capacity, utilization);
                nostr_metric_counter_add("queue_capacity_increase", 1);
            }
        }
    }
}

static void ordered_wake_locked(NostrSubscription *sub);

/* Get current time in microseconds */
static inline int64_t get_time_us(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000000 + (int64_t)tv.tv_usec;
}

NostrSubscription *nostr_subscription_new(NostrRelay *relay, NostrFilters *filters) {
    NostrSubscription *sub = (NostrSubscription *)malloc(sizeof(NostrSubscription));
    if (!sub)
        return NULL;

    /* Hold a reference to prevent relay from being freed while subscription is active */
    sub->relay = nostr_relay_ref(relay);
    sub->filters = filters;
    sub->priv = (SubscriptionPrivate *)malloc(sizeof(SubscriptionPrivate));
    if (!sub->priv) {
        free(sub);
        return NULL;
    }

    sub->priv->count_result = NULL;

    /* Use adaptive capacity for events channel (nostrc-3g8)
     * The suggested capacity is based on historical peak usage across subscriptions.
     * Environment variable NOSTR_SUB_EVENTS_CAP can override. */
    uint32_t ev_cap = nostr_subscription_suggest_capacity();
    int eose_cap = 8, closed_cap = 8;

    /* Allow environment overrides for EOSE and CLOSED channels */
    const char *eose_cap_s = getenv("NOSTR_SUB_EOSE_CAP");
    if (eose_cap_s && *eose_cap_s) {
        int v = atoi(eose_cap_s);
        if (v > 0) eose_cap = v;
    }
    const char *closed_cap_s = getenv("NOSTR_SUB_CLOSED_CAP");
    if (closed_cap_s && *closed_cap_s) {
        int v = atoi(closed_cap_s);
        if (v > 0) closed_cap = v;
    }
    sub->events = go_channel_create((size_t)ev_cap);
    sub->end_of_stored_events = go_channel_create(eose_cap);
    sub->closed_reason = go_channel_create(closed_cap);
    sub->priv->live = false;
    sub->priv->eosed = false;
    sub->priv->closed = false;
    sub->priv->unsubbed = false;
    atomic_store(&sub->priv->registered, false);
    atomic_store(&sub->priv->events_channel_closed, false);
    atomic_store(&sub->priv->last_seen_created_at, 0);
    sub->priv->seen_events = NULL;
    sub->priv->deliver_duplicates = false;
    sub->priv->preserve_filters_on_recovery = false;
    sub->priv->recovery_window = 0;
    sub->priv->refired = false;
    sub->priv->queue_overflows = 0;
    sub->priv->overflow_since = INT64_MAX;
    sub->priv->owns_filters = false;

    /* Ordered delivery is opt-in, but ordinary shutdown also reads the wake
     * channel. Initialize the entire state before publishing to the watcher. */
    sub->priv->ordered_notify = NULL;
    sub->priv->ordered_drained = NULL;
    sub->priv->ordered_verified = NULL;
    sub->priv->ordered_waiting_for_drain = false;
    sub->priv->ordered_enqueued = 0;
    sub->priv->ordered_consumed = 0;
    sub->priv->ordered_generation = 0;
    sub->priv->ordered_generation_start = 0;
    sub->priv->ordered_eose_position = 0;
    sub->priv->ordered_eose_time = 0;
    sub->priv->ordered_eose_pending = false;
    sub->priv->ordered_closed_position = 0;
    sub->priv->ordered_closed_pending = false;

    // Initialize queue metrics (nostrc-sjv)
    QueueMetrics *m = &sub->priv->metrics;
    atomic_store(&m->events_enqueued, 0);
    atomic_store(&m->events_dequeued, 0);
    atomic_store(&m->events_dropped, 0);
    atomic_store(&m->current_depth, 0);
    atomic_store(&m->peak_depth, 0);
    m->queue_capacity = (uint32_t)ev_cap;
    int64_t now_us = get_time_us();
    atomic_store(&m->last_enqueue_time_us, 0);
    atomic_store(&m->last_dequeue_time_us, 0);
    atomic_store(&m->total_wait_time_us, 0);
    atomic_store(&m->created_time_us, now_us);

    nsync_mu_init(&sub->priv->sub_mutex);
    nsync_mu_init(&sub->priv->fire_mutex);
    // Initialize refcount to 1 (nostrc-nr96)
    atomic_store(&sub->priv->refcount, 1);
    // Initialize wait group for lifecycle thread
    go_wait_group_init(&sub->priv->wg);
    go_wait_group_add(&sub->priv->wg, 1);

    // Initialize identity and context so API works even if caller doesn't go through relay helper
    long long c = atomic_fetch_add(&g_sub_counter, 1);
    sub->priv->counter = (int)c;
    char idbuf[32];
    snprintf(idbuf, sizeof(idbuf), "%lld", c);
    sub->priv->id = strdup(idbuf);
    // Child context derived from relay's connection context if available, else background
    GoContext *parent = relay ? relay->priv->connection_context : go_context_background();
    CancelContextResult subctx = go_context_with_cancel(parent);
    sub->context = subctx.context;
    sub->priv->cancel = subctx.cancel;
    // Default match function
    sub->priv->match = nostr_filters_match;
    // Start lifecycle watcher
    if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
        fprintf(stderr, "[sub %s] create: starting lifecycle thread\n", sub->priv->id);
    }
    go_fiber_compat(nostr_subscription_start, sub);
    nostr_metric_counter_add("sub_created", 1);

    // LIFECYCLE: Log subscription creation
    if (getenv("NOSTR_DEBUG_LIFECYCLE")) {
        fprintf(stderr, "[SUB_LIFECYCLE] CREATE sid=%s counter=%d\n",
                sub->priv->id, sub->priv->counter);
    }

    return sub;
}

/* nostrc-val0v: claim the cancel function exactly once, under sub_mutex.
 * destroy/wait/unsubscribe/the async-cleanup worker all used to read, invoke
 * and clear sub->priv->cancel unsynchronized — the first claimant now
 * performs the cancel and later ones get NULL (go_context cancel itself is
 * idempotent, but the field access was a data race). */
static CancelFunc subscription_claim_cancel(NostrSubscription *sub) {
    nsync_mu_lock(&sub->priv->sub_mutex);
    CancelFunc cancel = sub->priv->cancel;
    sub->priv->cancel = NULL;
    nsync_mu_unlock(&sub->priv->sub_mutex);
    return cancel;
}

/* Internal: actual deallocation when refcount drops to 0 (nostrc-nr96) */
static void subscription_destroy(NostrSubscription *sub) {
    if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
        fprintf(stderr, "[sub %s] destroy: canceling context and closing channels before wait\n",
                sub->priv->id ? sub->priv->id : "null");
    }

    /* hq-hbvok: Cancel context BEFORE wait to unblock the lifecycle worker.
     * The lifecycle worker (nostr_subscription_start) blocks on
     * go_channel_receive(done) — that channel only unblocks when the
     * context is canceled.  Without this, go_wait_group_wait below hangs
     * forever if nobody else canceled the context first. */
    {
        CancelFunc cancel = subscription_claim_cancel(sub);
        if (cancel) cancel(sub->context);
    }

    /* Control channels are owned by destroy.  The events channel is closed by
     * the lifecycle worker after cancellation so there is a single owner for
     * event-stream close semantics. */
    if (sub->end_of_stored_events) {
        go_channel_close(sub->end_of_stored_events);
    }
    if (sub->closed_reason) {
        go_channel_close(sub->closed_reason);
    }

    // Now wait for the lifecycle worker — it can proceed since channels are closed
    go_wait_group_wait(&sub->priv->wg);

    // Drain any remaining events from the channel to prevent memory leaks
    // Events in the channel are owned by the subscription and must be freed
    // Safe to drain now since:
    // 1. Subscription removed from relay map (no new dispatches)
    // 2. Lifecycle worker exited (channel is closed)
    if (sub->events) {
        void *ev = NULL;
        while (go_channel_try_receive(sub->events, &ev) == 0) {
            if (ev) {
                nostr_event_free((NostrEvent *)ev);
                ev = NULL;
            }
        }
    }

    /* nostrc-xbso: a CLOSED reason (strdup'd by dispatch_closed) and a COUNT
     * result (malloc'd by the relay) nobody received are ours to free. Both
     * producers send only while the subscription is registered and alive;
     * the channels are closed and the lifecycle worker has exited. */
    if (sub->closed_reason) {
        void *reason = NULL;
        while (go_channel_try_receive(sub->closed_reason, &reason) == 0) {
            free(reason);
            reason = NULL;
        }
    }
    go_channel_free(sub->events);
    go_channel_free(sub->end_of_stored_events);
    go_channel_free(sub->closed_reason);
    if (sub->priv->count_result) {
        go_channel_close(sub->priv->count_result);
        void *count = NULL;
        while (go_channel_try_receive(sub->priv->count_result, &count) == 0) {
            free(count);
            count = NULL;
        }
        go_channel_free(sub->priv->count_result);
        sub->priv->count_result = NULL;
    }
    /* nostrc-jw23: the subscription's own context (go_context_with_cancel in
     * nostr_subscription_new) was canceled and never released. Nothing reads
     * it any more: the lifecycle worker has exited. */
    go_context_unref(sub->context);
    sub->context = NULL;
    /* Filters handed over with nostr_subscription_set_filters(). This is the
     * last reference, so no refire can still be reading them. */
    if (sub->priv->owns_filters && sub->filters) {
        nostr_filters_free(sub->filters);
        sub->filters = NULL;
    }
    free(sub->priv->id);
    free(sub->priv->seen_events);
    free(sub->priv->ordered_verified);
    if (sub->priv->ordered_notify) go_channel_unref(sub->priv->ordered_notify);
    if (sub->priv->ordered_drained) go_channel_unref(sub->priv->ordered_drained);
    go_wait_group_destroy(&sub->priv->wg);
    free(sub->priv);

    /* Release reference to relay (may trigger relay free if last reference) */
    if (sub->relay) {
        nostr_relay_unref(sub->relay);
        sub->relay = NULL;
    }

    free(sub);
    nostr_metric_counter_add("sub_freed", 1);
}

NostrSubscription *nostr_subscription_ref(NostrSubscription *sub) {
    if (!sub || !sub->priv) return sub;
    atomic_fetch_add(&sub->priv->refcount, 1);
    return sub;
}

void nostr_subscription_unref(NostrSubscription *sub) {
    if (!sub || !sub->priv) return;
    int prev = atomic_fetch_sub(&sub->priv->refcount, 1);
    if (prev <= 1) {
        subscription_destroy(sub);
    }
}

void nostr_subscription_free(NostrSubscription *sub) {
    if (!sub)
        return;

    // LIFECYCLE: Log subscription free
    if (getenv("NOSTR_DEBUG_LIFECYCLE")) {
        bool eosed = sub->priv ? atomic_load(&sub->priv->eosed) : false;
        bool unsubbed = sub->priv ? atomic_load(&sub->priv->unsubbed) : false;
        fprintf(stderr, "[SUB_LIFECYCLE] FREE sid=%s eosed=%d unsubbed=%d\n",
                sub->priv && sub->priv->id ? sub->priv->id : "null",
                eosed ? 1 : 0, unsubbed ? 1 : 0);
    }

    nostr_subscription_unsubscribe(sub);

    // IMPORTANT: Remove from relay map FIRST to prevent message_loop from
    // dispatching events to this subscription while we're freeing it.
    // nostrc-sub-uaf: Hold relay priv mutex while removing to serialise with
    // relay_get_subscription_ref() in message_loop (prevents use-after-free).
    if (sub->relay && sub->relay->subscriptions) {
        nsync_mu_lock(&sub->relay->priv->mutex);
        go_hash_map_remove_int(sub->relay->subscriptions, sub->priv->counter);
        nsync_mu_unlock(&sub->relay->priv->mutex);
    }

    // Decrement refcount — actual deallocation happens when it hits 0 (nostrc-nr96)
    nostr_subscription_unref(sub);
}

char *nostr_subscription_get_id(NostrSubscription *sub) {
    return sub->priv->id;
}

void *nostr_subscription_start(void *arg) {
    NostrSubscription *sub = (NostrSubscription *)arg;

    if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
        fprintf(stderr, "[sub %s] start: waiting for cancel/close\n", sub->priv->id);
    }

    // Wait for context cancellation via its done channel; this is signaled/closed by go_context_cancel
    GoChannel *done = go_context_done(sub->context);
    (void)go_channel_receive(done, NULL); // success or closed+empty both indicate done

    // Once the context is canceled, unsubscribe the subscription
    if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
        fprintf(stderr, "[sub %s] start: context canceled -> unsubscribing\n", sub->priv->id);
    }
    nostr_subscription_unsubscribe(sub);

    // Lock the subscription to avoid race conditions
    nsync_mu_lock(&sub->priv->sub_mutex);

    // Close the events channel (lifecycle thread is the sole close owner)
    if (!atomic_exchange(&sub->priv->events_channel_closed, true)) {
        go_channel_close(sub->events);
    }
    if (sub->priv->ordered_notify)
        (void)go_channel_try_send(sub->priv->ordered_notify, NULL);

    // Unlock the mutex after the events channel is closed
    nsync_mu_unlock(&sub->priv->sub_mutex);

    if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
        fprintf(stderr, "[sub %s] start: exited lifecycle thread\n", sub->priv->id);
    }
    go_wait_group_done(&sub->priv->wg);
    return NULL;
}

void nostr_subscription_set_recovery_window(NostrSubscription *sub, unsigned seconds) {
    if (!sub) return;
    nsync_mu_lock(&sub->priv->sub_mutex);
    sub->priv->recovery_window = seconds;
    nsync_mu_unlock(&sub->priv->sub_mutex);
}

void nostr_subscription_set_duplicate_delivery(NostrSubscription *sub, bool enabled) {
    if (!sub) return;
    nsync_mu_lock(&sub->priv->sub_mutex);
    sub->priv->deliver_duplicates = enabled;
    nsync_mu_unlock(&sub->priv->sub_mutex);
}

static void subscription_invalidate_eose_locked(NostrSubscription *sub) {
    atomic_store(&sub->priv->eosed, false);
    sub->priv->ordered_eose_pending = false;
    sub->priv->ordered_eose_time = 0;
    while (go_channel_try_receive(sub->end_of_stored_events, NULL) == 0) {}
}

void nostr_subscription_invalidate_eose(NostrSubscription *sub) {
    nsync_mu_lock(&sub->priv->sub_mutex);
    subscription_invalidate_eose_locked(sub);
    nsync_mu_unlock(&sub->priv->sub_mutex);
}

uint64_t nostr_subscription_get_queue_overflows(const NostrSubscription *sub) {
    if (!sub || !sub->priv) return 0;
    nsync_mu_lock(&sub->priv->sub_mutex);
    uint64_t count = sub->priv->queue_overflows;
    nsync_mu_unlock(&sub->priv->sub_mutex);
    return count;
}

static bool subscription_dispatch_event(NostrSubscription *sub, NostrEvent *event,
                                        NostrConnection *conn, GoContext *relay_ctx,
                                        bool verified_wire) {
    if (!sub || !event)
        return false;

    bool overflow = false;
    bool tried_pause = false;
    bool paused = false;
    bool expired = false;

    QueueMetrics *m = &sub->priv->metrics;

    /* Keep the cursor and its IDs in the same critical section as enqueue.
     * The relay may replay the cursor second after a reconnect, including an
     * ID already delivered before the disconnect. */
retry_enqueue:
    nsync_mu_lock(&sub->priv->sub_mutex);
    if (tried_pause) sub->priv->ordered_waiting_for_drain = false;
    if (atomic_load(&sub->priv->live) && !atomic_load(&sub->priv->closed) &&
        (!tried_pause || (!go_context_is_canceled(sub->context) &&
                          !go_context_is_canceled(relay_ctx)))) {
        /* nostrc-hmp: Capture fields BEFORE the send. On successful
         * try_send, ownership transfers to the consumer, which may pop
         * and free the event on another thread immediately — touching
         * `event` after a successful send is a use-after-free. */
        int64_t ev_created_at = event->created_at;
        int64_t cursor = atomic_load(&sub->priv->last_seen_created_at);
        /* nostrc-c8rjw: created_at is the publisher's claim. An event dated
         * ahead of our clock is delivered but never moves the resume cursor:
         * as a reconnect REQ's `since` it would make the relay withhold every
         * live event until the wall clock caught up, with EOSE and no CLOSED. */
        bool ahead = ev_created_at > (int64_t)time(NULL);
        char event_id[65];
        bool has_id = event->id && strlen(event->id) == 64;
        bool track = !sub->priv->recovery_window && ev_created_at > 0;
        if (track) {
            if (!has_id && ev_created_at >= cursor) {
                nostr_event_free(event);
                atomic_fetch_add(&m->events_dropped, 1);
                nostr_metric_counter_add("sub_event_invalid_id_drop", 1);
                goto done;
            }
            if (has_id && !sub->priv->deliver_duplicates &&
                (sub->priv->refired || ev_created_at == cursor) &&
                seen_cursor_contains(sub->priv->seen_events, event->id)) {
                nostr_event_free(event);
                nostr_metric_counter_add("sub_event_duplicate", 1);
                goto done;
            }
            /* An overflow can pin recovery before the normal cursor overlap. */
            track = has_id;
            if (track) memcpy(event_id, event->id, sizeof(event_id));
        }
        if (expired || go_channel_try_send(sub->events, event) != 0) {
            if (!tried_pause && conn && relay_ctx && sub->priv->ordered_notify &&
                !go_channel_is_closed(sub->events)) {
                if (!sub->priv->ordered_drained)
                    sub->priv->ordered_drained = go_channel_create(1);
                GoChannel *drained = sub->priv->ordered_drained;
                if (drained) {
                    /* Only next_ordered knows when it has freed space. Arm the
                     * waiter under the producer lock, then release that lock
                     * before waiting so the pool drain can make progress. */
                    (void)go_channel_try_receive(drained, NULL);
                    bool low = go_channel_get_depth(sub->events) <= sub->events->capacity / 2;
                    sub->priv->ordered_waiting_for_drain = !low;
                    nsync_mu_unlock(&sub->priv->sub_mutex);
                    tried_pause = true;
                    if (!low) {
                        paused = nostr_connection_set_delivery_blocked(conn, true);
                        if (paused) {
                            GoSelectCase cases[] = {
                                { .op = GO_SELECT_RECEIVE, .chan = drained },
                                { .op = GO_SELECT_RECEIVE, .chan = go_context_done(sub->context) },
                                { .op = GO_SELECT_RECEIVE, .chan = go_context_done(relay_ctx) },
                            };
                            GoSelectResult res = go_select_timeout(cases, 3, NOSTR_RX_PAUSE_MS);
                            expired = res.selected_case != 0 || !res.ok;
                        } else {
                            expired = true;
                        }
                    }
                    goto retry_enqueue;
                }
            }
            overflow = !go_channel_is_closed(sub->events);
            if (overflow) {
                sub->priv->queue_overflows++;
                int64_t since = ev_created_at > 0 ? ev_created_at : 0;
                if (since < sub->priv->overflow_since)
                    sub->priv->overflow_since = since;
                subscription_invalidate_eose_locked(sub);
            }
            if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
                fprintf(stderr, "[sub %s] dispatch_event: dropped (queue full/closed)\n", sub->priv->id);
            }
            atomic_fetch_add(&m->events_dropped, 1);
            nostr_metric_counter_add("sub_event_drop", 1);
            nostr_rl_log(NLOG_WARN, "sub", "event drop: queue full sid=%s", sub->priv->id);
            nostr_event_free(event);
        } else {
            // Update queue metrics on successful enqueue
            int64_t now_us = get_time_us();
            atomic_fetch_add(&m->events_enqueued, 1);
            atomic_store(&m->last_enqueue_time_us, now_us);
            if (sub->priv->ordered_notify) {
                if (sub->priv->ordered_verified) {
                    size_t slot = sub->priv->ordered_enqueued % sub->events->capacity;
                    sub->priv->ordered_verified[slot] = verified_wire ? event : NULL;
                }
                sub->priv->ordered_enqueued++;
                ordered_wake_locked(sub);
            }

            if (track) {
                if (!ahead && ev_created_at > cursor)
                    atomic_store(&sub->priv->last_seen_created_at, ev_created_at);
                if (!seen_cursor_contains(sub->priv->seen_events, event_id))
                    seen_cursor_add(&sub->priv->seen_events, event_id);
            }

            /* Get actual channel depth for warnings (nostrc-dw3)
             * Note: m->current_depth was removed because consumers never called
             * nostr_subscription_mark_event_consumed(), making it grow unbounded.
             * Using the actual channel depth is more accurate. */
            uint32_t actual_depth = (uint32_t)go_channel_get_depth(sub->events);

            // Update peak depth if new high
            uint32_t old_peak = atomic_load(&m->peak_depth);
            while (actual_depth > old_peak) {
                if (atomic_compare_exchange_weak(&m->peak_depth, &old_peak, actual_depth)) {
                    break;
                }
            }

            /* Check utilization and report to adaptive capacity system (nostrc-3g8)
             * Only check periodically to avoid overhead on every enqueue */
            uint32_t capacity = m->queue_capacity;
            if (capacity > 0) {
                uint32_t utilization = (actual_depth * 100) / capacity;

                /* Log warning if approaching capacity */
                if (utilization >= 90) {
                    nostr_rl_log(NLOG_WARN, "queue",
                        "Queue near capacity: sid=%s depth=%u/%u util=%u%%",
                        sub->priv->id, actual_depth, capacity, utilization);
                    nostr_metric_counter_add("queue_near_capacity", 1);
                }

                /* Report to adaptive system if we hit the grow threshold */
                if (utilization >= NOSTR_QUEUE_GROW_THRESHOLD) {
                    nostr_subscription_report_peak_usage(actual_depth, capacity);
                }
            }

            nostr_metric_counter_add("sub_event_enqueued", 1);
        }
    } else {
        // Not live anymore; drop event to avoid blocking
        if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
            fprintf(stderr, "[sub %s] dispatch_event: dropped (not live)\n", sub->priv->id);
        }
        atomic_fetch_add(&m->events_dropped, 1);
        nostr_metric_counter_add("sub_event_drop_not_live", 1);
        nostr_rl_log(NLOG_INFO, "sub", "event drop: not live sid=%s", sub->priv->id);
        nostr_event_free(event);
    }
done:
    nsync_mu_unlock(&sub->priv->sub_mutex);
    /* On loss leave RX fenced; the relay reader retires this socket. */
    if (paused && !overflow) (void)nostr_connection_set_delivery_blocked(conn, false);
    return overflow;
}


bool nostr_subscription_dispatch_event(NostrSubscription *sub, NostrEvent *event) {
    return subscription_dispatch_event(sub, event, NULL, NULL, false);
}

bool nostr_subscription_dispatch_wire_event(NostrSubscription *sub, NostrEvent *event,
                                             NostrConnection *conn, GoContext *relay_ctx) {
    return subscription_dispatch_event(sub, event, conn, relay_ctx, true);
}

void nostr_subscription_preserve_filters_on_recovery(NostrSubscription *sub) {
    nsync_mu_lock(&sub->priv->sub_mutex);
    sub->priv->preserve_filters_on_recovery = true;
    nsync_mu_unlock(&sub->priv->sub_mutex);
}

int64_t nostr_subscription_prepare_refire(NostrSubscription *sub) {
    if (!sub || !sub->priv) return 0;
    nsync_mu_lock(&sub->priv->sub_mutex);
    int64_t cursor = 0;
    if (!sub->priv->preserve_filters_on_recovery) {
        cursor = sub->priv->recovery_window
            ? (int64_t)time(NULL) - sub->priv->recovery_window
            : atomic_load(&sub->priv->last_seen_created_at);
        if (!sub->priv->recovery_window && cursor > NOSTR_REFIRE_OVERLAP_SECONDS)
            cursor -= NOSTR_REFIRE_OVERLAP_SECONDS;
        if (sub->priv->overflow_since < cursor)
            cursor = sub->priv->overflow_since;
    }
    sub->priv->refired = true;
    atomic_store(&sub->priv->eosed, false);
    if (sub->priv->ordered_notify) {
        sub->priv->ordered_generation++;
        sub->priv->ordered_generation_start = sub->priv->ordered_enqueued;
        sub->priv->ordered_eose_pending = false;
        sub->priv->ordered_eose_time = 0;
        ordered_wake_locked(sub);
    }
    sub->priv->match = nostr_filters_match;
    nsync_mu_unlock(&sub->priv->sub_mutex);
    return cursor;
}

/* Wake only; the accepted-event counter and producer fences carry ordering.
 * A full wake channel is already ready. No event/control payload is discarded. */
static void ordered_wake_locked(NostrSubscription *sub) {
    if (sub->priv->ordered_notify)
        (void)go_channel_try_send(sub->priv->ordered_notify, NULL);
}

bool nostr_subscription_enable_ordered(NostrSubscription *sub, GoChannel *notify) {
    if (!sub || !sub->priv || !sub->events || !notify) return false;
    nsync_mu_lock(&sub->priv->sub_mutex);
    bool valid = !sub->priv->ordered_notify && !atomic_load(&sub->priv->live) &&
                 atomic_load(&sub->priv->metrics.events_enqueued) == 0;
    if (valid) {
        /* The private ordered consumer shares sub_mutex with dispatch. Keep
         * provenance alongside its FIFO positions without changing channel
         * payloads. On allocation failure the collector computes IDs as before. */
        sub->priv->ordered_verified = calloc(sub->events->capacity,
                                              sizeof(*sub->priv->ordered_verified));
        go_channel_ref(notify);
        sub->priv->ordered_notify = notify;
        sub->priv->ordered_generation = 1;
    }
    nsync_mu_unlock(&sub->priv->sub_mutex);
    return valid;
}

NostrOrderedKind nostr_subscription_next_ordered(NostrSubscription *sub,
                                                 NostrOrderedDelivery *out) {
    if (!sub || !sub->priv || !out) return NOSTR_ORDERED_NONE;
    memset(out, 0, sizeof(*out));
    SubscriptionPrivate *p = sub->priv;
    nsync_mu_lock(&p->sub_mutex);
    NostrOrderedKind kind = NOSTR_ORDERED_NONE;
    if (!p->ordered_notify) goto done;
    out->generation = p->ordered_generation;
    if (p->ordered_eose_pending && p->ordered_consumed >= p->ordered_eose_position) {
        p->ordered_eose_pending = false;
        /* The legacy signal may coalesce reconnect EOSEs; retire its finite
         * notification backlog, not any EVENTs, under the producer mutex. */
        while (go_channel_try_receive(sub->end_of_stored_events, NULL) == 0) {}
        out->live_since = p->ordered_eose_time;
        out->frame = p->ordered_eose_frame;
        kind = NOSTR_ORDERED_EOSE;
    } else if (p->ordered_closed_pending && p->ordered_consumed >= p->ordered_closed_position) {
        p->ordered_closed_pending = false;
        void *reason = NULL;
        (void)go_channel_try_receive(sub->closed_reason, &reason);
        out->reason = reason;
        out->frame = p->ordered_closed_frame;
        kind = NOSTR_ORDERED_CLOSED;
    } else {
        void *event = NULL;
        if (go_channel_try_receive(sub->events, &event) == 0 && event) {
            if (p->ordered_verified) {
                size_t slot = p->ordered_consumed % sub->events->capacity;
                out->verified_wire = p->ordered_verified[slot] == event;
                p->ordered_verified[slot] = NULL;
            }
            p->ordered_consumed++;
            if (p->ordered_waiting_for_drain &&
                go_channel_get_depth(sub->events) <= sub->events->capacity / 2)
                (void)go_channel_try_send(p->ordered_drained, NULL);
            out->event = event;
            if (p->ordered_consumed <= p->ordered_generation_start)
                out->generation = 0; /* accepted before this REQ refired */
            else if (p->ordered_eose_time > 0 &&
                     p->ordered_consumed > p->ordered_eose_position)
                out->live_since = p->ordered_eose_time;
            kind = NOSTR_ORDERED_EVENT;
        } else if (atomic_load(&p->events_channel_closed)) {
            kind = NOSTR_ORDERED_STOP;
        }
    }
done:
    nsync_mu_unlock(&p->sub_mutex);
    return kind;
}

int64_t nostr_subscription_ordered_live_since(NostrSubscription *sub,
                                              uint64_t generation, int64_t since) {
    if (!sub || !sub->priv || !generation || since <= 0) return 0;
    SubscriptionPrivate *p = sub->priv;
    nsync_mu_lock(&p->sub_mutex);
    bool current = generation == p->ordered_generation &&
        since == p->ordered_eose_time && atomic_load(&p->eosed) &&
        atomic_load(&p->live) && !atomic_load(&p->closed);
    nsync_mu_unlock(&p->sub_mutex);
    return current ? since : 0;
}

void nostr_subscription_dispatch_eose(NostrSubscription *sub) {
    nostr_subscription_dispatch_eose_info(sub, NULL);
}

void nostr_subscription_dispatch_eose_info(NostrSubscription *sub, const NostrRelayFrameInfo *frame) {
    if (!sub)
        return;

    // LIFECYCLE: Log EOSE dispatch
    if (getenv("NOSTR_DEBUG_LIFECYCLE")) {
        fprintf(stderr, "[SUB_LIFECYCLE] EOSE_DISPATCH sid=%s counter=%d\n",
                sub->priv && sub->priv->id ? sub->priv->id : "null",
                sub->priv ? sub->priv->counter : -1);
    }

    // Change the match behavior and signal the end of stored events.
    nsync_mu_lock(&sub->priv->sub_mutex);
    if (!atomic_load(&sub->priv->closed) && atomic_exchange(&sub->priv->eosed, true) == false) {
        sub->priv->overflow_since = INT64_MAX;
        if (sub->priv->ordered_notify) {
            sub->priv->ordered_eose_position = sub->priv->ordered_enqueued;
            sub->priv->ordered_eose_time = (int64_t)time(NULL);
            sub->priv->ordered_eose_pending = true;
            if (frame) sub->priv->ordered_eose_frame = *frame;
            else memset(&sub->priv->ordered_eose_frame, 0, sizeof(sub->priv->ordered_eose_frame));
        }
        sub->priv->match = nostr_filters_match_ignoring_timestamp;

        // nostrc-dkx: Log event count before EOSE for debugging relay response sizes
        uint64_t event_count = atomic_load(&sub->priv->metrics.events_enqueued);
        fprintf(stderr, "[RELAY_POOL] Subscription %s received %llu events before EOSE\n",
                sub->priv->id ? sub->priv->id : "unknown", (unsigned long long)event_count);

        /* One queued EOSE wakes consumers. If they have not drained earlier
         * reconnect signals, coalesce rather than blocking the relay reader
         * before it can process the next EVENT or reconnect. The first EOSE
         * still enqueues immediately on the empty channel. */
        if (go_channel_try_send(sub->end_of_stored_events, NULL) == 0) {
            nostr_metric_counter_add("sub_eose_signal", 1);
            if (getenv("NOSTR_DEBUG_EOSE")) {
                fprintf(stderr, "[EOSE_SIGNAL] sid=%s queued\n",
                        sub->priv->id ? sub->priv->id : "null");
            }
        } else if (!go_channel_is_closed(sub->end_of_stored_events)) {
            nostr_metric_counter_add("sub_eose_coalesced", 1);
            if (getenv("NOSTR_DEBUG_EOSE")) {
                fprintf(stderr, "[EOSE_SIGNAL] sid=%s coalesced\n",
                        sub->priv->id ? sub->priv->id : "null");
            }
        }
        ordered_wake_locked(sub);
        if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
            fprintf(stderr, "[sub %s] dispatch_eose: signaled EOSE\n", sub->priv->id);
        }
    } else {
        if (getenv("NOSTR_DEBUG_EOSE")) {
            fprintf(stderr, "[EOSE_DUP] sid=%s already eosed, ignoring\n", sub->priv->id ? sub->priv->id : "null");
        }
    }
    nsync_mu_unlock(&sub->priv->sub_mutex);
}

void nostr_subscription_dispatch_closed(NostrSubscription *sub, const char *reason) {
    nostr_subscription_dispatch_closed_info(sub, reason, NULL);
}

void nostr_subscription_dispatch_closed_info(NostrSubscription *sub, const char *reason,
                                             const NostrRelayFrameInfo *frame) {
    if (!sub || !reason)
        return;

    // Serialize this producer fence with EVENT/EOSE/refire publication.
    nsync_mu_lock(&sub->priv->sub_mutex);
    if (atomic_exchange(&sub->priv->closed, true) == false) {
        if (sub->priv->ordered_notify) {
            sub->priv->ordered_closed_position = sub->priv->ordered_enqueued;
            sub->priv->ordered_closed_pending = true;
            if (frame) sub->priv->ordered_closed_frame = *frame;
            else memset(&sub->priv->ordered_closed_frame, 0, sizeof(sub->priv->ordered_closed_frame));
            ordered_wake_locked(sub);
        }
        // Make a copy of the reason string to avoid use-after-free
        char *reason_copy = strdup(reason);
        if (!reason_copy) {
            // Out of memory - log but continue
            if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
                fprintf(stderr, "[sub %s] dispatch_closed: OOM copying reason\n", sub->priv->id);
            }
            nsync_mu_unlock(&sub->priv->sub_mutex);
            return;
        }
        
        // First CLOSED carries protocol-critical reason; use blocking send.
        if (go_channel_send(sub->closed_reason, (void *)reason_copy) != 0) {
            // Channel closed - log and free the copy
            if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
                fprintf(stderr, "[sub %s] dispatch_closed: channel closed, dropping reason\n", sub->priv->id);
            }
            free(reason_copy);  // Free the copy since we couldn't send it
        } else {
            nostr_metric_counter_add("sub_closed_signal", 1);
        }
        if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
            fprintf(stderr, "[sub %s] dispatch_closed: reason='%s'\n", sub->priv->id, reason ? reason : "");
        }
    }
    nsync_mu_unlock(&sub->priv->sub_mutex);
}

void nostr_subscription_unsubscribe(NostrSubscription *sub) {
    if (!sub)
        return;

    // LIFECYCLE: Log unsubscribe
    if (getenv("NOSTR_DEBUG_LIFECYCLE")) {
        bool already_unsubbed = sub->priv ? atomic_load(&sub->priv->unsubbed) : false;
        bool eosed = sub->priv ? atomic_load(&sub->priv->eosed) : false;
        fprintf(stderr, "[SUB_LIFECYCLE] UNSUBSCRIBE sid=%s already_unsubbed=%d eosed=%d\n",
                sub->priv && sub->priv->id ? sub->priv->id : "null",
                already_unsubbed ? 1 : 0, eosed ? 1 : 0);
    }

    /* Serialize retirement with filter serialization/refire. Once this returns,
     * no admitted fire can still read caller-owned filters. */
    nsync_mu_lock(&sub->priv->sub_mutex);
    if (atomic_exchange(&sub->priv->unsubbed, true)) {
        nsync_mu_unlock(&sub->priv->sub_mutex);
        return;
    }
    CancelFunc cancel = sub->priv->cancel;
    sub->priv->cancel = NULL;
    nsync_mu_unlock(&sub->priv->sub_mutex);
    if (cancel) cancel(sub->context);
    nostr_metric_counter_add("sub_unsubscribe", 1);

    // Mark as no longer live; CLOSE will be handled separately if needed
    atomic_exchange(&sub->priv->live, false);
    // Do NOT remove from relay map here. Keep it until final free so late EOSE/CLOSED
    // from the relay can still be routed to this subscription without noisy drops.
    if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
        fprintf(stderr, "[sub %s] unsub: context canceled; keeping in relay map until free\n", sub->priv->id);
    }
}

void nostr_subscription_close(NostrSubscription *sub, Error **err) {
    if (!sub || !sub->relay) {
        if (err) *err = new_error(1, "subscription or relay is NULL");
        return;
    }

    // LIFECYCLE: Log subscription close
    if (getenv("NOSTR_DEBUG_LIFECYCLE")) {
        bool eosed = sub->priv ? atomic_load(&sub->priv->eosed) : false;
        fprintf(stderr, "[SUB_LIFECYCLE] CLOSE sid=%s eosed=%d relay=%s\n",
                sub->priv && sub->priv->id ? sub->priv->id : "null",
                eosed ? 1 : 0,
                sub->relay && sub->relay->url ? sub->relay->url : "null");
    }

    if (nostr_relay_is_connected(sub->relay)) {
        // Create a NostrCloseEnvelope with the subscription ID
        // NIP-01: Client sends ["CLOSE", "<subscription_id>"] to close a subscription
        NostrCloseEnvelope *close_msg = (NostrCloseEnvelope *)malloc(sizeof(NostrCloseEnvelope));
        if (!close_msg) {
            if (err) *err = new_error(1, "failed to create close envelope");
            return;
        }
        close_msg->base.type = NOSTR_ENVELOPE_CLOSE;
        close_msg->message = strdup(sub->priv->id);

        // Serialize the close message and send it to the relay
        char *close_msg_str = nostr_envelope_serialize((NostrEnvelope *)close_msg);
        if (!close_msg_str) {
            if (err) *err = new_error(1, "failed to serialize close envelope");
            // free envelope before returning
            free(close_msg->message);
            free(close_msg);
            return;
        }
        // free temporary envelope after serialization to avoid leaks
        free(close_msg->message);
        free(close_msg);

        // Send the message through the relay
        GoChannel *write_channel = nostr_relay_write(sub->relay, close_msg_str);
        free(close_msg_str);

        /* Non-blocking check for immediate write failure only.
         * DO NOT block — close is called from GObject dispose on the GTK
         * main thread.  The CLOSE message is fire-and-forget; the relay
         * will stop sending events regardless of write confirmation. */
        {
            Error *write_err = NULL;
            GoSelectCase cases[1];
            cases[0].op = GO_SELECT_RECEIVE;
            cases[0].chan = write_channel;
            cases[0].recv_buf = (void **)&write_err;

            GoSelectResult result = go_select_timeout(cases, 1, 0);

            if (result.selected_case >= 0 && write_err) {
                /* nostrc-vpha R1: a caller passing no err (GNostrSubscription
                 * finalize) still owns the received Error. */
                if (err) *err = write_err;
                else free_error(write_err);
            }
            if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
                fprintf(stderr, "[sub %s] close: write queued (err=%p)\n",
                        sub->priv->id, (void *)write_err);
            }
            /* hq-e3ach: close to signal fire-and-forget; drop our reference
             * (the writer holds the other), freeing an answer sent after the
             * check above (nostrc-xbso). */
            nostr_relay_write_answer_release(write_channel);
        }
    }
}

void nostr_subscription_wait(NostrSubscription *sub) {
    if (!sub || !sub->priv) {
        return;
    }

    {
        CancelFunc cancel = subscription_claim_cancel(sub);
        if (cancel) cancel(sub->context);
    }

    go_wait_group_wait(&sub->priv->wg);
}

bool nostr_subscription_subscribe(NostrSubscription *sub, NostrFilters *filters, Error **err) {
    if (!sub) {
        if (err) *err = new_error(1, "subscription is NULL");
        return false;
    }

    // Set the filters for the subscription (borrowed, as in _new())
    nsync_mu_lock(&sub->priv->sub_mutex);
    NostrFilters *owned = sub->priv->owns_filters && sub->filters != filters ? sub->filters : NULL;
    sub->filters = filters;
    sub->priv->owns_filters = false;
    nsync_mu_unlock(&sub->priv->sub_mutex);
    if (owned) nostr_filters_free(owned);

    // Fire the subscription (send the "REQ" command to the relay)
    bool ok = nostr_subscription_fire(sub, err);
    if (!ok) {
        // If nostr_subscription_fire fails, handle the error
        if (err && *err == NULL) *err = new_error(1, "failed to fire subscription");
        return false;
    }
    return true;
}

void nostr_subscription_register_with_relay(NostrSubscription *sub) {
    if (!sub || !sub->priv || !sub->relay || !sub->relay->subscriptions)
        return;
    bool expected = false;
    if (!atomic_compare_exchange_strong(&sub->priv->registered, &expected, true))
        return; /* already registered (or registered then removed): never re-insert */
    /* Same lock relay_get_subscription_ref() and the map-remove in teardown use. */
    nsync_mu_lock(&sub->relay->priv->mutex);
    go_hash_map_insert_int(sub->relay->subscriptions, sub->priv->counter, sub);
    nsync_mu_unlock(&sub->relay->priv->mutex);
}

static char *subscription_prepare_fire_locked(NostrSubscription *subscription, bool *was_live, Error **err) {
    if (atomic_load(&subscription->priv->unsubbed) || go_context_is_canceled(subscription->context)) {
        if (err) *err = new_error(1, "subscription is canceled");
        return NULL;
    }
    if (!subscription || !subscription->relay) {
        if (err) *err = new_error(1, "subscription or connection is NULL");
        return NULL;
    }
    /* Reconnect publishes/replaces this pointer under the relay mutex.
     * We only need its presence here; nostr_relay_write owns the write path
     * and handles a connection closing after this check (nostrc-coh0m). */
    nsync_mu_lock(&subscription->relay->priv->mutex);
    bool has_connection = subscription->relay->connection != NULL;
    nsync_mu_unlock(&subscription->relay->priv->mutex);
    if (!has_connection) {
        if (err) *err = new_error(1, "subscription or connection is NULL");
        return NULL;
    }

    /* nostrc-prqu.4: subscriptions created directly with nostr_subscription_new()
     * were never inserted into relay->subscriptions, so message_loop could not
     * route the relay's EVENT/EOSE/CLOSED frames to them. Register before the
     * REQ goes out so no reply can arrive ahead of the map entry. No-op for
     * subscriptions from nostr_relay_prepare_subscription(). */
    nostr_subscription_register_with_relay(subscription);

    /* Retirement shares sub_mutex: borrowed filter data cannot be released
     * until this serialization is complete. No filter pointer leaves it. */
    NostrFilters *filters = subscription->filters;
    if (!filters) {
        if (err) *err = new_error(1, "filters are NULL");
        return NULL;
    }

    // Build the subscription message. Operation is REQ by default, or COUNT if count_result channel is set.
    // For a single filter: ["OP","<id>",<filter>]
    // For multiple filters: ["OP","<id>",<filter1>,<filter2>,...]
    if (!subscription->priv->id) {
        if (err) *err = new_error(1, "subscription id is NULL");
        return NULL;
    }

    size_t count = filters->count;
    int use_empty_filter = 0;
    if (count == 0 || !filters->filters) {
        // NIP-01 permits an empty filter {}; use that to mean "match-all".
        use_empty_filter = 1;
        count = 1;
    }

    // Serialize each filter
    char **filter_strs = (char **)calloc(count, sizeof(char *));
    if (!filter_strs) {
        if (err) *err = new_error(1, "oom for filter strings");
        return NULL;
    }
    size_t filters_total_len = 0;
    for (size_t i = 0; i < count; ++i) {
        char *s = NULL;
        if (use_empty_filter) {
            s = strdup("{}");
        } else {
            const NostrFilter *f = &filters->filters[i];
            s = nostr_filter_serialize(f);
        }
        if (!s) {
            // TEST mode fallback for robustness
            const char *test_env = getenv("NOSTR_TEST_MODE");
            int test_mode = (test_env && *test_env && strcmp(test_env, "0") != 0) ? 1 : 0;
            if (test_mode) {
                s = strdup("{}");
            } else {
                for (size_t j = 0; j < i; ++j) free(filter_strs[j]);
                free(filter_strs);
                if (err) *err = new_error(1, "failed to serialize filter");
                return NULL;
            }
        }
        filter_strs[i] = s;
        filters_total_len += strlen(s);
        if (i + 1 < count) filters_total_len += 1; // comma between filters
    }

    // Compute total size: ["OP","id", + filters + closing ] and commas/quotes
    const char *op = (subscription->priv->count_result != NULL) ? "COUNT" : "REQ";
    size_t prefix_len = strlen(op) + strlen(subscription->priv->id) + 7; // [" "," ", ] and commas/quotes
    size_t needed = prefix_len + filters_total_len + 1; // +1 for closing ']'
    char *sub_msg = (char *)malloc(needed + 1);
    if (!sub_msg) {
        for (size_t i = 0; i < count; ++i) free(filter_strs[i]);
        free(filter_strs);
        if (err) *err = new_error(1, "oom for subscription message");
        return NULL;
    }
    // Write prefix with OP
    int wrote = snprintf(sub_msg, needed + 1, "[\"%s\",\"%s\",", op, subscription->priv->id);
    size_t offset = (wrote > 0) ? (size_t)wrote : 0;
    // Append filters
    for (size_t i = 0; i < count; ++i) {
        size_t len = strlen(filter_strs[i]);
        memcpy(sub_msg + offset, filter_strs[i], len);
        offset += len;
        if (i + 1 < count) sub_msg[offset++] = ',';
    }
    // Closing bracket and NUL
    sub_msg[offset++] = ']';
    sub_msg[offset] = '\0';

    for (size_t i = 0; i < count; ++i) free(filter_strs[i]);
    free(filter_strs);
    /* Publish live before enqueue so an immediate relay EVENT is deliverable.
     * Retirement shares this mutex and will never wait for queue capacity. */
    *was_live = atomic_exchange(&subscription->priv->live, true);
    return sub_msg;
}

/* Own @sub for the entire enqueue and cancellation reconciliation. Only the
 * serialized frame crosses the lock boundary, never borrowed filter data. */
static bool subscription_enqueue_prepared(NostrSubscription *sub, char *msg, bool was_live, Error **err) {
    nostr_rl_log(NLOG_DEBUG, "sub", "sending: %s", msg);
    GoChannel *answer = nostr_relay_write(sub->relay, msg);
    free(msg);
    Error *write_err = NULL;
    if (answer) {
        /* Do not wait for the writer's reply. Queue admission itself may
         * block, but never while holding sub_mutex. */
        GoSelectCase cases[1] = {{.op = GO_SELECT_RECEIVE, .chan = answer,
                                 .recv_buf = (void **)&write_err}};
        (void)go_select_timeout(cases, 1, 0);
        nostr_relay_write_answer_release(answer);
    } else {
        write_err = new_error(1, "failed to enqueue subscription");
    }
    nsync_mu_lock(&sub->priv->sub_mutex);
    bool retired = atomic_load(&sub->priv->unsubbed) || go_context_is_canceled(sub->context);
    if (retired) atomic_store(&sub->priv->live, false);
    else if (write_err) atomic_store(&sub->priv->live, was_live);
    nsync_mu_unlock(&sub->priv->sub_mutex);
    if (retired) {
        /* Retirement can finish while enqueue waits for space. This CLOSE
         * follows the raced REQ on the same queue, without blocking teardown
         * or resurrecting a subscription whose borrowed filters were freed. */
        nostr_subscription_close(sub, NULL);
        if (!write_err) write_err = new_error(1, "subscription is canceled");
    }
    if (write_err) {
        if (err) *err = write_err;
        else free_error(write_err);
        return false;
    }
    return true;
}

bool nostr_subscription_fire(NostrSubscription *sub, Error **err) {
    if (!sub || !sub->priv) {
        if (err) *err = new_error(1, "subscription is NULL");
        return false;
    }
    nostr_subscription_ref(sub);
    /* Preserve concurrent REQ/refire order and write-failure rollback, but
     * do not exclude EVENT delivery, unsubscribe or free while enqueue waits. */
    nsync_mu_lock(&sub->priv->fire_mutex);
    nsync_mu_lock(&sub->priv->sub_mutex);
    bool was_live = false;
    char *msg = subscription_prepare_fire_locked(sub, &was_live, err);
    nsync_mu_unlock(&sub->priv->sub_mutex);
    bool ok = msg && subscription_enqueue_prepared(sub, msg, was_live, err);
    nsync_mu_unlock(&sub->priv->fire_mutex);
    nostr_subscription_unref(sub);
    return ok;
}

bool nostr_subscription_refire_since(NostrSubscription *sub, int64_t since, Error **err) {
    if (!sub || !sub->priv || since <= 0) {
        return nostr_subscription_fire(sub, err);
    }

    nostr_subscription_ref(sub);
    /* Preserve concurrent REQ/refire order and write-failure rollback, but
     * do not exclude EVENT delivery, unsubscribe or free while enqueue waits. */
    nsync_mu_lock(&sub->priv->fire_mutex);
    /* nostrc-hmp: Serialize the read-copy/swap/serialize/restore sequence.
     * Concurrent refires (stale + new message_loop threads for a flapping
     * relay) otherwise free each other's temporary filters mid-iteration
     * (heap-use-after-free) and corrupt sub->filters. */
    nsync_mu_lock(&sub->priv->sub_mutex);
    if (atomic_load(&sub->priv->unsubbed) || go_context_is_canceled(sub->context)) {
        nsync_mu_unlock(&sub->priv->sub_mutex);
        nsync_mu_unlock(&sub->priv->fire_mutex);
        nostr_subscription_unref(sub);
        if (err) *err = new_error(1, "subscription is canceled");
        return false;
    }

    if (!sub->filters) {
        nsync_mu_unlock(&sub->priv->sub_mutex);
        nsync_mu_unlock(&sub->priv->fire_mutex);
        nostr_subscription_unref(sub);
        if (err) *err = new_error(1, "filters are NULL");
        return false;
    }

    NostrFilters *copy = nostr_filters_new();
    if (!copy) {
        nsync_mu_unlock(&sub->priv->sub_mutex);
        nsync_mu_unlock(&sub->priv->fire_mutex);
        nostr_subscription_unref(sub);
        if (err) *err = new_error(1, "failed to allocate refire filters");
        return false;
    }

    for (size_t i = 0; i < sub->filters->count; i++) {
        NostrFilter *dup = nostr_filter_copy(&sub->filters->filters[i]);
        if (!dup) {
            nostr_filters_free(copy);
            nsync_mu_unlock(&sub->priv->sub_mutex);
            nsync_mu_unlock(&sub->priv->fire_mutex);
            nostr_subscription_unref(sub);
            if (err) *err = new_error(1, "failed to copy refire filter");
            return false;
        }
        if (dup->since == 0 || dup->since < since) {
            dup->since = since;
        }
        NostrFilter tmp = *dup;
        free(dup);
        if (!nostr_filters_add(copy, &tmp)) {
            nostr_filter_clear(&tmp);
            nostr_filters_free(copy);
            nsync_mu_unlock(&sub->priv->sub_mutex);
            nsync_mu_unlock(&sub->priv->fire_mutex);
            nostr_subscription_unref(sub);
            if (err) *err = new_error(1, "failed to append refire filter");
            return false;
        }
    }

    NostrFilters *orig = sub->filters;
    sub->filters = copy;
    bool was_live = false;
    char *msg = subscription_prepare_fire_locked(sub, &was_live, err);
    sub->filters = orig;
    nostr_filters_free(copy);
    nsync_mu_unlock(&sub->priv->sub_mutex);
    bool ok = msg && subscription_enqueue_prepared(sub, msg, was_live, err);
    nsync_mu_unlock(&sub->priv->fire_mutex);
    nostr_subscription_unref(sub);
    return ok;
}

/* Accessors (formerly in wrapper) */

const char *nostr_subscription_get_id_const(const NostrSubscription *sub) {
    if (!sub || !sub->priv) return NULL;
    return sub->priv->id;
}

NostrRelay *nostr_subscription_get_relay(const NostrSubscription *sub) {
    return sub ? sub->relay : NULL;
}

NostrFilters *nostr_subscription_get_filters(const NostrSubscription *sub) {
    return sub ? sub->filters : NULL;
}

void nostr_subscription_set_filters(NostrSubscription *sub, NostrFilters *filters) {
    if (!sub || !sub->priv) return;
    /* Takes full ownership of @filters (nostr-subscription.h), including of
     * the filters the subscription already borrows: they are now freed with
     * it. Before nostrc-jw23 set filters were never freed at all. */
    nsync_mu_lock(&sub->priv->sub_mutex);
    NostrFilters *old = sub->filters != filters ? sub->filters : NULL;
    sub->filters = filters;
    sub->priv->owns_filters = filters != NULL;
    nsync_mu_unlock(&sub->priv->sub_mutex);
    if (old) nostr_filters_free(old);
}

GoChannel *nostr_subscription_get_events_channel(const NostrSubscription *sub) {
    return sub ? sub->events : NULL;
}

GoChannel *nostr_subscription_get_eose_channel(const NostrSubscription *sub) {
    return sub ? sub->end_of_stored_events : NULL;
}

GoChannel *nostr_subscription_get_closed_channel(const NostrSubscription *sub) {
    return sub ? sub->closed_reason : NULL;
}

GoContext *nostr_subscription_get_context(const NostrSubscription *sub) {
    return sub ? sub->context : NULL;
}

bool nostr_subscription_is_live(const NostrSubscription *sub) {
    if (!sub || !sub->priv) return false;
    return atomic_load(&sub->priv->live);
}

bool nostr_subscription_is_eosed(const NostrSubscription *sub) {
    if (!sub || !sub->priv) return false;
    return atomic_load(&sub->priv->eosed);
}

bool nostr_subscription_is_closed(const NostrSubscription *sub) {
    if (!sub || !sub->priv) return false;
    return atomic_load(&sub->priv->closed);
}

int64_t nostr_subscription_get_last_seen_created_at(const NostrSubscription *sub) {
    if (!sub || !sub->priv) return 0;
    return atomic_load(&sub->priv->last_seen_created_at);
}

unsigned long long nostr_subscription_events_enqueued(const NostrSubscription *sub) {
    if (!sub || !sub->priv) return 0;
    return atomic_load(&sub->priv->metrics.events_enqueued);
}

unsigned long long nostr_subscription_events_dropped(const NostrSubscription *sub) {
    if (!sub || !sub->priv) return 0;
    return atomic_load(&sub->priv->metrics.events_dropped);
}

/* Queue metrics API (nostrc-sjv) */

void nostr_subscription_mark_event_consumed(NostrSubscription *sub, int64_t enqueue_time_us) {
    if (!sub || !sub->priv) return;

    QueueMetrics *m = &sub->priv->metrics;
    int64_t now_us = get_time_us();

    atomic_fetch_add(&m->events_dequeued, 1);
    /* Note: current_depth no longer tracked here - use go_channel_get_depth() instead (nostrc-dw3) */
    atomic_store(&m->last_dequeue_time_us, now_us);

    // If caller provided enqueue time, calculate wait time
    if (enqueue_time_us > 0 && now_us > enqueue_time_us) {
        atomic_fetch_add(&m->total_wait_time_us, (uint64_t)(now_us - enqueue_time_us));
    }

    nostr_metric_counter_add("sub_event_dequeued", 1);
}

void nostr_subscription_get_queue_metrics(const NostrSubscription *sub, NostrQueueMetrics *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!sub || !sub->priv) return;

    const QueueMetrics *m = &sub->priv->metrics;

    out->events_enqueued = atomic_load(&m->events_enqueued);
    out->events_dequeued = atomic_load(&m->events_dequeued);
    out->events_dropped = atomic_load(&m->events_dropped);
    /* Use actual channel depth instead of broken metric (nostrc-dw3) */
    out->current_depth = (uint32_t)go_channel_get_depth(sub->events);
    out->peak_depth = atomic_load(&m->peak_depth);
    out->queue_capacity = m->queue_capacity;
    out->last_enqueue_time_us = atomic_load(&m->last_enqueue_time_us);
    out->last_dequeue_time_us = atomic_load(&m->last_dequeue_time_us);
    out->total_wait_time_us = atomic_load(&m->total_wait_time_us);
}

/* ========================================================================
 * Producer-side Rate Limiting (nostrc-7u2)
 * ======================================================================== */

uint32_t nostr_subscription_get_queue_utilization(const NostrSubscription *sub) {
    if (!sub || !sub->priv) return 0;

    const QueueMetrics *m = &sub->priv->metrics;
    /* Use actual channel depth instead of broken metric (nostrc-dw3) */
    uint32_t depth = (uint32_t)go_channel_get_depth(sub->events);
    uint32_t capacity = m->queue_capacity;

    if (capacity == 0) return 0;
    return (depth * 100) / capacity;
}

bool nostr_subscription_should_throttle(const NostrSubscription *sub) {
    return nostr_subscription_get_queue_utilization(sub) > 90;
}

uint64_t nostr_subscription_get_throttle_delay_us(const NostrSubscription *sub) {
    uint32_t util = nostr_subscription_get_queue_utilization(sub);

    /* nostrc-kw9r: Slash throttle delays.  The previous 10–50 ms sleeps in
     * message_loop blocked recv_channel drain long enough for the LWS
     * service thread to hit the channel-full drop path (the "recv_channel
     * full after retries" spam).  The recv_channel increase to 2048 and
     * the MAX_EVENTS_PER_TICK bump to 50 on the GTK side make aggressive
     * throttling unnecessary — light back-pressure is still useful. */
    if (util <= 80) {
        return 0;       // No throttling needed
    } else if (util <= 90) {
        return 100;     // 100µs - light yield
    } else if (util <= 95) {
        return 500;     // 500µs - moderate
    } else {
        return 2000;    // 2ms - heavy (was 50ms — that's what killed us)
    }
}

/* ========================================================================
 * ASYNC CLEANUP API - Non-blocking subscription cleanup with timeout
 * ======================================================================== */

struct AsyncCleanupHandle {
    NostrSubscription *sub;
    GoChannel *done;         // Signals when cleanup completes (closed on completion)
    _Atomic bool completed;  // True when cleanup finished
    _Atomic bool timed_out;  // True if cleanup timed out (subscription leaked)
    /* nostrc-xbso: the caller's and the worker's references; the last one
     * frees the handle. (An 'abandoned' flag the worker checked once, after
     * finishing, leaked the handle and its done channel for good whenever
     * the caller abandoned it after that check: a worker faster than the
     * caller's own abandon.) */
    _Atomic int refs;
    uint64_t timeout_ms;
    pthread_t cleanup_thread;
};

static void async_cleanup_handle_unref(AsyncCleanupHandle *handle) {
    if (atomic_fetch_sub(&handle->refs, 1) != 1) return;
    go_channel_free(handle->done);
    free(handle);
}

/* nostrc-xbso: cleanups still running. The process waits for them at exit
 * (bounded), so a subscription handed to nostr_subscription_free_async()
 * just before exit is freed rather than abandoned to a detached thread that
 * may not even have started. */
#define ASYNC_CLEANUP_EXIT_WAIT_S 5
static pthread_mutex_t g_async_cleanup_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_async_cleanup_cv = PTHREAD_COND_INITIALIZER;
static int g_async_cleanups_running = 0;
static pthread_once_t g_async_cleanup_exit_once = PTHREAD_ONCE_INIT;

static void async_cleanup_wait_at_exit(void) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += ASYNC_CLEANUP_EXIT_WAIT_S;
    pthread_mutex_lock(&g_async_cleanup_mu);
    while (g_async_cleanups_running > 0) {
        if (pthread_cond_timedwait(&g_async_cleanup_cv, &g_async_cleanup_mu, &deadline) != 0)
            break; /* timed out: exit anyway */
    }
    pthread_mutex_unlock(&g_async_cleanup_mu);
}

static void async_cleanup_register_exit_wait(void) {
    (void)atexit(async_cleanup_wait_at_exit);
}

static void async_cleanup_running_add(int delta) {
    pthread_mutex_lock(&g_async_cleanup_mu);
    g_async_cleanups_running += delta;
    if (g_async_cleanups_running == 0) pthread_cond_broadcast(&g_async_cleanup_cv);
    pthread_mutex_unlock(&g_async_cleanup_mu);
}

/* Background cleanup worker thread */
static void *async_cleanup_worker(void *arg) {
    AsyncCleanupHandle *handle = (AsyncCleanupHandle *)arg;
    NostrSubscription *sub = handle->sub;
    uint64_t timeout_ms = handle->timeout_ms;
    
    if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
        fprintf(stderr, "[sub %s] async_cleanup: starting (timeout=%lums)\n", 
                sub->priv->id, (unsigned long)timeout_ms);
    }
    
    /* IMPORTANT: Remove from relay map FIRST to prevent message_loop from
     * dispatching events to this subscription while we're freeing it.
     * nostrc-sub-uaf: Hold relay priv mutex while removing to serialise with
     * relay_get_subscription_ref() in message_loop (prevents use-after-free). */
    if (sub->relay && sub->relay->subscriptions) {
        nsync_mu_lock(&sub->relay->priv->mutex);
        go_hash_map_remove_int(sub->relay->subscriptions, sub->priv->counter);
        nsync_mu_unlock(&sub->relay->priv->mutex);
    }
    
    bool success = true;
    struct timeval start_tv;
    gettimeofday(&start_tv, NULL);
    uint64_t start_us = (uint64_t)start_tv.tv_sec * 1000000 + (uint64_t)start_tv.tv_usec;
    
    /* Step 1: Cancel context (non-blocking; first claimant wins,
     * nostrc-val0v) */
    {
        CancelFunc cancel = subscription_claim_cancel(sub);
        if (cancel) cancel(sub->context);
    }
    
    /* Step 2: Wait for the lifecycle worker to exit.
     * The context was cancelled in step 1, which unblocks the worker's
     * go_channel_receive(done). The wait group signals when the worker
     * thread returns. This is a proper blocking wait — no polling. */
    go_wait_group_wait(&sub->priv->wg);
    
    if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
        struct timeval now_tv;
        gettimeofday(&now_tv, NULL);
        uint64_t now_us = (uint64_t)now_tv.tv_sec * 1000000 + (uint64_t)now_tv.tv_usec;
        uint64_t elapsed_ms = (now_us - start_us) / 1000;
        fprintf(stderr, "[sub %s] async_cleanup: wait_group done after %lums\n",
                sub->priv->id, (unsigned long)elapsed_ms);
    }
    
    /* If we got here without timeout, do the actual cleanup via unref (nostrc-nr96) */
    if (success) {
        nostr_subscription_unref(sub);

        if (getenv("NOSTR_DEBUG_SHUTDOWN")) {
            fprintf(stderr, "[sub] async_cleanup: SUCCESS\n");
        }
        nostr_metric_counter_add("sub_cleanup_success", 1);
    }
    
    atomic_store(&handle->completed, true);
    go_channel_close(handle->done);
    async_cleanup_handle_unref(handle); /* the caller may hold the other */
    async_cleanup_running_add(-1);
    return NULL;
}

AsyncCleanupHandle *nostr_subscription_free_async(NostrSubscription *sub, uint64_t timeout_ms) {
    if (!sub) return NULL;
    
    AsyncCleanupHandle *handle = (AsyncCleanupHandle *)malloc(sizeof(AsyncCleanupHandle));
    if (!handle) return NULL;
    
    handle->sub = sub;
    handle->done = go_channel_create(1);
    atomic_store(&handle->completed, false);
    atomic_store(&handle->timed_out, false);
    atomic_store(&handle->refs, 2); /* the caller's and the worker's */
    handle->timeout_ms = timeout_ms;

    /* Revoke fire/refire before handing cleanup to another thread. The caller
     * can release borrowed filters as soon as this API returns successfully. */
    nostr_subscription_unsubscribe(sub);
    (void)pthread_once(&g_async_cleanup_exit_once, async_cleanup_register_exit_wait);
    async_cleanup_running_add(1);
    /* Start cleanup thread */
    if (pthread_create(&handle->cleanup_thread, NULL, async_cleanup_worker, handle) != 0) {
        async_cleanup_running_add(-1);
        go_channel_free(handle->done);
        free(handle);
        return NULL;
    }
    
    pthread_detach(handle->cleanup_thread);
    return handle;
}

bool nostr_subscription_cleanup_wait(AsyncCleanupHandle *handle, uint64_t timeout_ms) {
    if (!handle) return false;
    
    /* Check if already completed */
    if (atomic_load(&handle->completed)) {
        return !atomic_load(&handle->timed_out);
    }
    
    /* Wait for completion with timeout */
    if (timeout_ms == 0) {
        /* Just check status */
        return false;
    }
    
    GoSelectCase cases[] = {
        { .op = GO_SELECT_RECEIVE, .chan = handle->done, .recv_buf = NULL }
    };
    GoSelectResult result = go_select_timeout(cases, 1, timeout_ms);
    
    if (result.selected_case == -1) {
        /* Timeout */
        return false;
    }
    
    /* Completed */
    return !atomic_load(&handle->timed_out);
}

void nostr_subscription_cleanup_abandon(AsyncCleanupHandle *handle) {
    if (!handle) return;

    /* Drops the caller's reference. The background thread holds its own and
     * frees the handle when it finishes; if it already has, this frees it. */
    async_cleanup_handle_unref(handle);
}

bool nostr_subscription_cleanup_is_complete(AsyncCleanupHandle *handle) {
    if (!handle) return true;
    return atomic_load(&handle->completed);
}

bool nostr_subscription_cleanup_timed_out(AsyncCleanupHandle *handle) {
    if (!handle) return false;
    return atomic_load(&handle->timed_out);
}
