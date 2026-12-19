#include "nostr/nip46/nip46_types.h"
#include "nostr/nip46/nip46_envelope.h"
#include "nostr-event.h"
#include "nostr-tag.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include "nip46_cancel_internal.h"
#include "nip46_reply_sink_internal.h"

NostrNip46EventStatus nostr_nip46_event_verify(const char *bytes, size_t len, NostrEvent **out_event) {
    if (!out_event) return NOSTR_NIP46_EVENT_INVALID;
    *out_event = NULL;
    if (!bytes || !len || len > 512u * 1024u || memchr(bytes, 0, len)) return NOSTR_NIP46_EVENT_INVALID;
    char *json = strndup(bytes, len);
    NostrEvent *event = json ? nostr_event_new() : NULL;
    NostrNip46EventStatus rc = NOSTR_NIP46_EVENT_INVALID;
    if (event && nostr_event_deserialize_signed(event, json, NULL) == NOSTR_EVENT_VALIDATION_OK) {
        if (nostr_event_get_kind(event) != NOSTR_EVENT_KIND_NIP46) rc = NOSTR_NIP46_EVENT_WRONG_KIND;
        else if (nostr_event_check_signature(event)) rc = NOSTR_NIP46_EVENT_VERIFIED;
    }
    free(json);
    if (rc == NOSTR_NIP46_EVENT_VERIFIED) *out_event = event;
    else nostr_event_free(event);
    return rc;
}

int nostr_nip46_event_matches_recipient(const NostrEvent *event, const char *recipient) {
    if (!event || !recipient) return 0;
    const NostrTags *tags = nostr_event_get_tags(event);
    for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
        NostrTag *tag = nostr_tags_get(tags, i);
        if (!tag || nostr_tag_size(tag) < 2) continue;
        const char *k = nostr_tag_get_key(tag), *v = nostr_tag_get_value(tag);
        if (k && v && !strcmp(k, "p") && !strcmp(v, recipient)) return 1;
    }
    return 0;
}

struct NostrNip46ReplySink {
    NostrNip46ReplySinkOps ops;
    void *ctx;
    void (*finish)(void *, int);
    int refs;
    pthread_mutex_t mutex;
    int started, submitting, terminal, cancelled, accepted;
    NostrNip46CancelHandle *cancel;
    Nip46CancelWatch *watch;
    NostrNip46PublishNotify notify;
    void *data;
};

NostrNip46ReplySink *nip46_reply_sink_new(const NostrNip46ReplySinkOps *ops, void *ctx,
    void (*finish)(void *, int)) {
    if (!ops || !ops->enqueue || !ops->cancel || !ops->destroy) return NULL;
    NostrNip46ReplySink *sink = calloc(1, sizeof(*sink));
    if (!sink) return NULL;
    if (pthread_mutex_init(&sink->mutex, NULL)) { free(sink); return NULL; }
    sink->refs = 1;
    sink->ops = *ops;
    sink->ctx = ctx;
    sink->finish = finish;
    return sink;
}

NostrNip46ReplySink *nostr_nip46_reply_sink_new(const NostrNip46ReplySinkOps *ops, void *ctx) {
    return nip46_reply_sink_new(ops, ctx, NULL);
}

void *nip46_reply_sink_live_context(NostrNip46ReplySink *sink, Nip46SinkEnqueue enqueue) {
    if (!sink || sink->ops.enqueue != enqueue) return NULL;
    pthread_mutex_lock(&sink->mutex);
    void *ctx = sink->terminal || nostr_nip46_cancel_handle_is_cancelled(sink->cancel) ? NULL : sink->ctx;
    pthread_mutex_unlock(&sink->mutex);
    return ctx;
}

NostrNip46ReplySink *nostr_nip46_reply_sink_ref(NostrNip46ReplySink *sink) {
    if (sink) __atomic_add_fetch(&sink->refs, 1, __ATOMIC_RELAXED);
    return sink;
}

/* Caller holds the mutex. The notification belongs to deliver until enqueue
 * returns: even an inline finish cannot notify for a refused submission. */
static NostrNip46PublishNotify take_notify(NostrNip46ReplySink *sink) {
    if (!sink->terminal || sink->submitting) return NULL;
    NostrNip46PublishNotify notify = sink->notify;
    sink->notify = NULL;
    return notify;
}

static void settle_sink(NostrNip46ReplySink *sink, int accepted, int cancel) {
    if (!sink) return;
    pthread_mutex_lock(&sink->mutex);
    if (sink->terminal || (!sink->started && !cancel)) {
        pthread_mutex_unlock(&sink->mutex);
        return;
    }
    sink->terminal = 1;
    sink->cancelled = cancel;
    sink->accepted = accepted && !nostr_nip46_cancel_handle_is_cancelled(sink->cancel);
    NostrNip46PublishNotify notify = take_notify(sink);
    void *data = sink->data;
    accepted = sink->accepted;
    Nip46CancelWatch *watch = sink->watch;
    sink->watch = NULL;
    pthread_mutex_unlock(&sink->mutex);
    nip46_cancel_unwatch(sink->cancel, watch);
    if (cancel) sink->ops.cancel(sink->ctx);
    else if (sink->finish) sink->finish(sink->ctx, accepted);
    if (notify) notify(accepted, data);
}

void nostr_nip46_reply_sink_cancel(NostrNip46ReplySink *sink) { settle_sink(sink, 0, 1); }
void nostr_nip46_reply_sink_finish(NostrNip46ReplySink *sink, int accepted) { settle_sink(sink, accepted, 0); }

int nostr_nip46_reply_sink_is_cancelled(NostrNip46ReplySink *sink) {
    if (!sink) return 1;
    pthread_mutex_lock(&sink->mutex);
    int cancelled = sink->cancelled || nostr_nip46_cancel_handle_is_cancelled(sink->cancel);
    pthread_mutex_unlock(&sink->mutex);
    return cancelled;
}

size_t nostr_nip46_reply_sink_max_event_bytes(const NostrNip46ReplySink *sink) {
    return sink ? sink->ops.max_event_bytes : 0;
}

void nostr_nip46_reply_sink_unref(NostrNip46ReplySink *sink) {
    if (!sink || __atomic_sub_fetch(&sink->refs, 1, __ATOMIC_ACQ_REL)) return;
    nostr_nip46_reply_sink_finish(sink, 0);
    sink->ops.destroy(sink->ctx);
    nostr_nip46_cancel_handle_unref(sink->cancel);
    pthread_mutex_destroy(&sink->mutex);
    free(sink);
}

static void sink_watch_cancel(void *data) { nostr_nip46_reply_sink_cancel(data); }
static void sink_watch_destroy(void *data) { nostr_nip46_reply_sink_unref(data); }

int nostr_nip46_reply_sink_deliver(NostrNip46ReplySink *sink, char *json,
    NostrNip46CancelHandle *cancel, NostrNip46PublishNotify notify, void *data) {
    if (!sink || !json) { free(json); return -1; }
    const size_t len = strlen(json);
    if (sink->ops.max_event_bytes && len > sink->ops.max_event_bytes) { free(json); return -1; }
    pthread_mutex_lock(&sink->mutex);
    if (sink->started || sink->terminal || nostr_nip46_cancel_handle_is_cancelled(cancel)) {
        pthread_mutex_unlock(&sink->mutex);
        free(json);
        return -1;
    }
    if (cancel) {
        nostr_nip46_reply_sink_ref(sink);
        sink->watch = nip46_cancel_watch(cancel, sink_watch_cancel, sink_watch_destroy, sink);
        if (!sink->watch) {
            pthread_mutex_unlock(&sink->mutex);
            nostr_nip46_reply_sink_unref(sink);
            free(json);
            return -1;
        }
    }
    sink->started = sink->submitting = 1;
    sink->notify = notify;
    sink->data = data;
    sink->cancel = nostr_nip46_cancel_handle_ref(cancel);
    pthread_mutex_unlock(&sink->mutex);

    int rc = sink->ops.enqueue(sink->ctx, sink, json, len, cancel);
    pthread_mutex_lock(&sink->mutex);
    sink->submitting = 0;
    Nip46CancelWatch *watch = NULL;
    int refused = rc && !sink->terminal;
    if (rc) {
        sink->terminal = 1;
        sink->notify = NULL;
        watch = sink->watch;
        sink->watch = NULL;
    }
    notify = take_notify(sink);
    int accepted = sink->accepted && !nostr_nip46_cancel_handle_is_cancelled(cancel);
    pthread_mutex_unlock(&sink->mutex);
    nip46_cancel_unwatch(cancel, watch);
    if (refused && sink->finish) sink->finish(sink->ctx, 0);
    if (rc) free(json);
    if (notify) notify(accepted, data);
    return rc ? -1 : 0;
}

static int set_p_tag(NostrEvent *ev, const char *receiver_pubkey_hex) {
    if (!receiver_pubkey_hex) return -1;
    NostrTag *ptag = nostr_tag_new("p", receiver_pubkey_hex, NULL);
    if (!ptag) return -1;
    NostrTags *tags = nostr_tags_new(1, ptag);
    if (!tags) { nostr_tag_free(ptag); return -1; }
    nostr_event_set_tags(ev, tags);
    return 0;
}

static int common_init(NostrEvent **out_event,
                       const char *sender_pubkey_hex,
                       const char *receiver_pubkey_hex,
                       const char *payload_json) {
    if (!out_event || !sender_pubkey_hex || !receiver_pubkey_hex || !payload_json)
        return -1;
    *out_event = NULL;
    NostrEvent *ev = nostr_event_new();
    if (!ev) return -1;
    nostr_event_set_kind(ev, NOSTR_EVENT_KIND_NIP46);
    nostr_event_set_pubkey(ev, sender_pubkey_hex);
    nostr_event_set_content(ev, payload_json);
    /* created_at now for reasonable defaults */
    nostr_event_set_created_at(ev, (int64_t)time(NULL));
    if (set_p_tag(ev, receiver_pubkey_hex) != 0) {
        nostr_event_free(ev);
        return -1;
    }
    *out_event = ev;
    return 0;
}

int nostr_nip46_build_request_event(const char *sender_pubkey_hex,
                                    const char *receiver_pubkey_hex,
                                    const char *request_json,
                                    NostrEvent **out_event) {
    return common_init(out_event, sender_pubkey_hex, receiver_pubkey_hex, request_json);
}

int nostr_nip46_build_response_event(const char *sender_pubkey_hex,
                                     const char *receiver_pubkey_hex,
                                     const char *response_json,
                                     NostrEvent **out_event) {
    return common_init(out_event, sender_pubkey_hex, receiver_pubkey_hex, response_json);
}

static int build_encrypted_event(NostrNip46Session *session,
                                 const char *sender_pubkey_hex,
                                 const char *receiver_pubkey_hex,
                                 const char *plaintext_json,
                                 NostrEvent **out_event) {
    if (!session || !out_event) return -1;
    *out_event = NULL;

    char *ciphertext = NULL;
    if (nostr_nip46_transport_encrypt(session, receiver_pubkey_hex,
                                      plaintext_json, &ciphertext) != 0 ||
        !ciphertext) {
        return -1;
    }
    const int rc = common_init(out_event, sender_pubkey_hex,
                               receiver_pubkey_hex, ciphertext);
    free(ciphertext);
    return rc;
}

int nostr_nip46_build_encrypted_request_event(
    NostrNip46Session *session,
    const char *sender_pubkey_hex,
    const char *receiver_pubkey_hex,
    const char *request_json,
    NostrEvent **out_event) {
    return build_encrypted_event(session, sender_pubkey_hex,
                                 receiver_pubkey_hex, request_json, out_event);
}

int nostr_nip46_build_encrypted_response_event(
    NostrNip46Session *session,
    const char *sender_pubkey_hex,
    const char *receiver_pubkey_hex,
    const char *response_json,
    NostrEvent **out_event) {
    return build_encrypted_event(session, sender_pubkey_hex,
                                 receiver_pubkey_hex, response_json, out_event);
}
