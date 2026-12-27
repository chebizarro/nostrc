#include "internal.h"

#include "nostr-filter.h"
#include "nostr-relay.h"
#include "nostr-simple-pool.h"
#include "nostr-tag.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* Refcounted separately from the facade handle: a relay worker may have
 * acquired a core callback slot just before unregister. Clearing callback
 * under lock drains managed invocations; the native slot can retire later. */
typedef struct {
    atomic_uint refs;
    pthread_mutex_t mutex;
    NfRelayCallback callback;
    void *context;
} CallbackSink;

struct NfRelay {
    NostrSimplePool *pool;
    NostrRelay *relay; /* owned here until registered with the pool */
    NostrPoolSubscription *sub;
    CallbackSink *sink;
    bool started;
};

static void sink_unref(void *data) {
    CallbackSink *sink = data;
    if (atomic_fetch_sub(&sink->refs, 1) != 1) return;
    pthread_mutex_destroy(&sink->mutex);
    free(sink);
}

static void deliver(CallbackSink *sink, uint32_t frame, const char *id, bool accepted,
                    const char *text, uint64_t generation) {
    pthread_mutex_lock(&sink->mutex);
    if (sink->callback) sink->callback(sink->context, frame, id, accepted, text, generation);
    pthread_mutex_unlock(&sink->mutex);
}

static void event_cb(NostrPoolSubscription *sub, NostrIncomingEvent *incoming, void *data) {
    (void)sub;
    /* The relay was created with verification enabled, before it joined
     * the pool. The subscription owns dedupe and filter admission. */
    char *json = nostr_event_serialize_compact(incoming->event);
    if (json) deliver(data, NF_EVENT, NULL, false, json, 0);
    free(json);
    nostr_event_free(incoming->event);
}

static void subscription_cb(NostrPoolSubscription *sub, NostrRelay *relay, const char *state,
                            const char *reason, const NostrPoolCallbackInfo *info, void *data) {
    (void)sub;
    if (info->frame.connection_generation != nostr_relay_get_connection_generation(relay))
        return;
    if (!strcmp(state, "EOSE")) deliver(data, NF_EOSE, NULL, false, NULL, 0);
    else if (!strcmp(state, "CLOSED")) deliver(data, NF_CLOSED, NULL, false, reason, 0);
}

static void ok_cb(const char *id, bool accepted, const char *reason, void *data) {
    deliver(data, NF_OK_FRAME, id, accepted, reason, 0);
}

static void auth_cb(NostrRelay *relay, const char *challenge, void *data) {
    NostrRelayFrameInfo frame;
    if (nostr_relay_get_callback_frame(relay, &frame) && frame.auth_generation)
        deliver(data, NF_AUTH, NULL, false, challenge, frame.auth_generation);
}

int32_t NOSTR_FACADE_CALL nf_relay_new(const char *url, NfRelayCallback callback, void *context,
                                      NfRelay **out) {
    if (out) *out = NULL;
    if (!nf_relay_url(url) || !callback || !out)
        return nf_status(NF_INVALID, "Expected WebSocket URL, callback and output");
    NfRelay *r = calloc(1, sizeof(*r));
    CallbackSink *sink = calloc(1, sizeof(*sink));
    if (!r || !sink || pthread_mutex_init(&sink->mutex, NULL)) {
        free(sink);
        free(r);
        return nf_status(NF_NO_MEMORY, "Could not allocate relay handle");
    }
    atomic_init(&sink->refs, 1);
    sink->callback = callback;
    sink->context = context;
    r->sink = sink;
    NostrRelay *relay = nostr_relay_new(NULL, url, NULL);
    if (!relay) {
        nf_relay_free(r);
        return nf_status(NF_FAILED, "Could not create relay");
    }
    r->relay = relay;
    atomic_fetch_add(&sink->refs, 1);
    nostr_relay_set_ok_callback_full(relay, ok_cb, sink, sink_unref);
    atomic_fetch_add(&sink->refs, 1);
    nostr_relay_set_auth_callback_full(relay, auth_cb, sink, sink_unref);
    *out = r;
    return nf_status(NF_OK, NULL);
}

int32_t NOSTR_FACADE_CALL nf_relay_connect(NfRelay *r, uint32_t timeout) {
    if (!r || !timeout) return nf_status(NF_INVALID, "Expected relay and timeout");
    if (!r->started) {
        if (!nostr_relay_connect(r->relay, NULL))
            return nf_status(NF_TRANSPORT, "Relay connect failed");
        r->pool = nostr_simple_pool_new();
        if (!r->pool) return nf_status(NF_NO_MEMORY, "Could not allocate relay pool");
        nostr_simple_pool_add_relay(r->pool, r->relay);
        if (!r->pool->relay_count) {
            nostr_simple_pool_free(r->pool);
            r->pool = NULL;
            return nf_status(NF_NO_MEMORY, "Could not register relay");
        }
        nostr_simple_pool_start(r->pool);
        r->started = true;
    }
    return nostr_relay_wait_established(r->relay, timeout, NULL)
        ? nf_status(NF_OK, NULL) : nf_status(NF_TRANSPORT, "Relay is not established");
}

int32_t NOSTR_FACADE_CALL nf_relay_subscribe(NfRelay *r, const char *json) {
    if (!r || !r->started || r->sub || !json)
        return nf_status(NF_INVALID, "Expected a connected relay with no subscription and a filter");
    NostrFilter f = {0};
    NostrFilters *filters = nostr_filters_new();
    if (!filters) return nf_status(NF_NO_MEMORY, "Could not allocate relay filter");
    int32_t status;
    if (nostr_filter_deserialize_compact(&f, json, NULL) != 0 ||
        !f.kinds.size || !(f.authors.size || f.ids.size || (f.tags && nostr_tags_size(f.tags)))) {
        status = nf_status(NF_INVALID, "Expected a filter with kinds and authors, ids or tags");
    } else if (!nostr_filters_add(filters, &f)) {
        status = nf_status(NF_NO_MEMORY, "Could not add relay filter");
    } else {
        const char *url = nostr_relay_get_url_const(r->relay);
        r->sub = nostr_simple_pool_subscription_open(r->pool, &url, 1, filters, true,
                                                    event_cb, subscription_cb, r->sink);
        status = r->sub ? nf_status(NF_OK, NULL) : nf_status(NF_FAILED, "Could not open subscription");
    }
    nostr_filter_clear(&f);
    nostr_filters_free(filters);
    return status;
}

void NOSTR_FACADE_CALL nf_relay_unsubscribe(NfRelay *r) {
    if (!r || !r->sub) return;
    nostr_pool_subscription_free(r->sub);
    r->sub = NULL;
}

int32_t NOSTR_FACADE_CALL nf_relay_publish(NfRelay *r, const char *json, uint32_t timeout) {
    if (!r || !r->started || !timeout) return nf_status(NF_INVALID, "Expected connected relay and timeout");
    NostrEvent *event = nf_parse_event(json, true);
    if (!event) return nf_status(NF_INVALID, "Invalid signed event");
    bool ok = nostr_relay_publish_and_wait(r->relay, event, timeout, NULL);
    nostr_event_free(event);
    return ok ? nf_status(NF_OK, NULL) : nf_status(NF_TRANSPORT, "Relay did not accept event");
}

int32_t NOSTR_FACADE_CALL nf_relay_auth(NfRelay *r, const char *json, uint64_t generation) {
    if (!r || !r->started || !generation)
        return nf_status(NF_INVALID, "Expected connected relay and AUTH generation");
    NostrEvent *event = nf_parse_event(json, true);
    if (!event) return nf_status(NF_INVALID, "Invalid signed AUTH event");
    bool queued = nostr_relay_send_auth(r->relay, event, generation, NULL);
    nostr_event_free(event);
    return queued ? nf_status(NF_OK, NULL) : nf_status(NF_TRANSPORT, "Could not queue AUTH");
}

void NOSTR_FACADE_CALL nf_relay_free(NfRelay *r) {
    if (!r) return;
    pthread_mutex_lock(&r->sink->mutex);
    r->sink->callback = NULL;
    pthread_mutex_unlock(&r->sink->mutex);
    nf_relay_unsubscribe(r);
    if (r->relay) {
        nostr_relay_set_ok_callback(r->relay, NULL, NULL);
        nostr_relay_set_auth_callback(r->relay, NULL, NULL);
    }
    if (r->pool) nostr_simple_pool_free(r->pool);
    else if (r->relay) nostr_relay_free(r->relay);
    sink_unref(r->sink);
    free(r);
}
