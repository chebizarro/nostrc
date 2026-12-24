#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <jansson.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "nostr/nip46/nip46_bunker.h"
#include "nostr/nip46/nip46_client.h"
#include "nostr/nip46/nip46_msg.h"
#include "nostr-keys.h"
#include "nostr-tag.h"

static const char client_sk[] = "1111111111111111111111111111111111111111111111111111111111111111";
static const char signer_sk[] = "2222222222222222222222222222222222222222222222222222222222222222";
static const char node[] = "npub1flm7qjj49h2uj72adtza5s5dytmu49c4mkfu4z4p9tewfcwhuy7s60nkut";

struct Delivery {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    char *json;
    int refused, cancelled, destroyed, notices, accepted;
};

static int enqueue(void *ctx, NostrNip46ReplySink *sink, char *json, size_t len,
                   NostrNip46CancelHandle *cancel) {
    struct Delivery *d = ctx;
    if (d->refused || nostr_nip46_reply_sink_is_cancelled(sink) ||
        nostr_nip46_cancel_handle_is_cancelled(cancel)) return -1;
    assert(strlen(json) == len);
    pthread_mutex_lock(&d->mutex);
    assert(!d->json);
    d->json = json;
    pthread_cond_broadcast(&d->cond);
    pthread_mutex_unlock(&d->mutex);
    return 0;
}
static void cancel_sink(void *ctx) { ((struct Delivery *)ctx)->cancelled++; }
static void destroy_sink(void *ctx) {
    struct Delivery *d = ctx;
    pthread_mutex_lock(&d->mutex);
    d->destroyed++;
    pthread_cond_broadcast(&d->cond);
    pthread_mutex_unlock(&d->mutex);
}
static const NostrNip46ReplySinkOps sink_ops = { enqueue, cancel_sink, destroy_sink, 2048 };

static void notify(int accepted, void *ctx) {
    struct Delivery *d = ctx;
    pthread_mutex_lock(&d->mutex);
    d->notices++;
    d->accepted = accepted;
    pthread_cond_broadcast(&d->cond);
    pthread_mutex_unlock(&d->mutex);
}

static void sink_contract(void) {
    for (int i = 0; i < 5; i++) {
        struct Delivery d = { .mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
        NostrNip46ReplySink *sink = nostr_nip46_reply_sink_new(&sink_ops, &d);
        assert(sink);
        NostrNip46CancelHandle *cancel = nostr_nip46_cancel_handle_new();
        assert(cancel);
        if (i == 0) nostr_nip46_reply_sink_cancel(sink);
        d.refused = i == 1;
        assert(nostr_nip46_reply_sink_deliver(sink, strdup("{}"), cancel, notify, &d) == (i < 2 ? -1 : 0));
        assert(nostr_nip46_reply_sink_deliver(sink, strdup("{}"), NULL, notify, &d) == -1);
        assert(!d.notices);
        if (i == 2) nostr_nip46_reply_sink_cancel(sink);
        if (i == 3) nostr_nip46_cancel_handle_cancel(cancel);
        nostr_nip46_reply_sink_finish(sink, 1);
        nostr_nip46_reply_sink_finish(sink, 0);
        assert(d.notices == (i >= 2));
        if (i >= 2) assert(d.accepted == (i == 4));
        nostr_nip46_reply_sink_unref(sink);
        assert(d.destroyed == 1 && d.cancelled == (i == 0 || i == 2 || i == 3));
        nostr_nip46_cancel_handle_unref(cancel);
        free(d.json);
        pthread_cond_destroy(&d.cond);
        pthread_mutex_destroy(&d.mutex);
    }
}

static void shared_sink_cancel(void) {
    struct Delivery a = { .mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    struct Delivery b = { .mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    NostrNip46ReplySink *x = nostr_nip46_reply_sink_new(&sink_ops, &a);
    NostrNip46ReplySink *y = nostr_nip46_reply_sink_new(&sink_ops, &b);
    NostrNip46CancelHandle *cancel = nostr_nip46_cancel_handle_new();
    assert(x && y && cancel);
    assert(!nostr_nip46_reply_sink_deliver(x, strdup("{}"), cancel, notify, &a));
    assert(!nostr_nip46_reply_sink_deliver(y, strdup("{}"), cancel, notify, &b));
    assert(!a.notices && !b.notices);
    nostr_nip46_cancel_handle_cancel(cancel);
    assert(a.notices == 1 && b.notices == 1 && !a.accepted && !b.accepted);
    nostr_nip46_reply_sink_finish(x, 1);
    nostr_nip46_reply_sink_finish(y, 1);
    assert(a.notices == 1 && b.notices == 1);
    nostr_nip46_reply_sink_unref(x);
    nostr_nip46_reply_sink_unref(y);
    assert(a.destroyed == 1 && b.destroyed == 1);
    nostr_nip46_cancel_handle_unref(cancel);
    free(a.json);
    free(b.json);
    pthread_cond_destroy(&a.cond);
    pthread_cond_destroy(&b.cond);
    pthread_mutex_destroy(&a.mutex);
    pthread_mutex_destroy(&b.mutex);
}

struct Route {
    NostrNip46Session *bunker;
    char *signer;
    const char *id, *reply;
    const char *client;
    char *event_id; /* Owned copy for the current exchange. */
    int64_t created_at;
    struct Delivery *delivery;
    NostrNip46ReplySink *sink;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int calls, stops, destroyed, entered, wake, completed, block, transport_error;
};

static void bunker_handler(NostrNip46BunkerRequest *request, void *ctx) {
    struct Route *r = ctx;
    const NostrNip46Request *rpc = nostr_nip46_bunker_request_rpc(request);
    assert(!strcmp(rpc->id, r->id) && strlen(rpc->id) == 32);
    assert(!strcmp(nostr_nip46_bunker_request_client(request), r->client));
    assert(!strcmp(nostr_nip46_bunker_request_event_id(request), r->event_id));
    assert(nostr_nip46_bunker_request_created_at(request) == r->created_at);
    assert(!nostr_nip46_bunker_request_relay(request));
    NostrNip46BunkerRequest *retained = nostr_nip46_bunker_request_ref(request);
    assert(nostr_nip46_bunker_request_reply_sink(retained) == r->sink);
    nostr_nip46_bunker_request_unref(retained);
    if (!strcmp(rpc->method, "connect")) {
        assert(rpc->n_params == 2 && !strcmp(rpc->params[0], r->signer));
        assert(!strcmp(rpc->params[1], "pair+token"));
    }
    assert(!nostr_nip46_bunker_request_complete_full(request, r->reply, NULL, NULL, notify, r->delivery));
    assert(nostr_nip46_bunker_request_complete(request, "\"second\"", NULL) == -1);
}

static char *make_event(const char *sk, const char *recipient, int kind, const char *cipher) {
    NostrEvent *event = nostr_event_new();
    assert(event);
    nostr_event_set_content(event, cipher);
    nostr_event_set_kind(event, kind);
    nostr_event_set_created_at(event, 1700000000);
    nostr_event_set_tags(event, nostr_tags_new(1, nostr_tag_new("p", recipient, NULL)));
    assert(!nostr_event_sign(event, sk));
    char *json = nostr_event_serialize_compact(event);
    nostr_event_free(event);
    assert(json);
    return json;
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void route_wake(void *ctx) {
    struct Route *r = ctx;
    pthread_mutex_lock(&r->mutex);
    r->wake = 1;
    pthread_cond_broadcast(&r->cond);
    pthread_mutex_unlock(&r->mutex);
}

static NostrNip46RpcError exchange(void *ctx, const char *address, uint16_t port,
    const char *json, size_t len, int64_t deadline, NostrNip46CancelHandle *cancel,
    const NostrNip46CancelHandle *run_cancel, NostrNip46ResponseConsumer consume, void *data) {
    struct Route *r = ctx;
    assert(!strcmp(address, node) && port == 4846 && strlen(json) == len);
    assert(deadline > now_ms());
    r->calls++;
    if (r->transport_error) return NOSTR_NIP46_RPC_ERR_TRANSPORT;
    NostrEvent *event;
    assert(nostr_nip46_event_verify(json, len, &event) == NOSTR_NIP46_EVENT_VERIFIED);
    assert(nostr_nip46_event_matches_recipient(event, r->signer));
    r->client = nostr_event_get_pubkey(event);
    r->event_id = nostr_event_get_id(event);
    r->created_at = nostr_event_get_created_at(event);
    char *request = NULL;
    assert(!nostr_nip46_transport_decrypt(r->bunker, r->client, nostr_event_get_content(event), &request));
    NostrNip46Request rpc;
    assert(!nostr_nip46_request_parse(request, &rpc));
    r->id = rpc.id;
    free(request);

    struct Delivery d = { .mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    r->delivery = &d;
    NostrNip46ReplySink *sink = nostr_nip46_reply_sink_new(&sink_ops, &d);
    assert(sink);
    assert(!nostr_nip46_bunker_request_reply_sink(NULL));
    r->sink = sink;
    char *bad = make_event(client_sk, r->client, 24133, "abc?iv=def");
    NostrEvent *foreign;
    assert(nostr_nip46_event_verify(bad, strlen(bad), &foreign) == NOSTR_NIP46_EVENT_VERIFIED);
    assert(!nostr_nip46_event_matches_recipient(foreign, r->signer));
    nostr_event_free(foreign);
    assert(nostr_nip46_bunker_ingest_event(r->bunker, bad, strlen(bad), sink) == NOSTR_NIP46_INGRESS_REJECTED);
    assert(!consume(data, bad, strlen(bad)));
    free(bad);
    bad = make_event(client_sk, r->signer, 24133, "abc?iv=def");
    assert(nostr_nip46_bunker_ingest_event(r->bunker, bad, strlen(bad), sink) == NOSTR_NIP46_INGRESS_REJECTED);
    free(bad);
    bad = make_event(signer_sk, r->client, 1, "not nip46");
    assert(nostr_nip46_event_verify(bad, strlen(bad), &foreign) == NOSTR_NIP46_EVENT_WRONG_KIND);
    free(bad);

    char malformed[64];
    snprintf(malformed, sizeof(malformed), "{\"id\":\"%s\"}", rpc.id);
    char *tokens[] = { "{\"id\":\"not-ours\",\"result\":\"ack\"}", NULL, malformed };
    tokens[1] = nostr_nip46_response_build_ok(rpc.id, "\"auth_url\"");
    for (int i = 0; i < 3; i++) {
        char *cipher = NULL;
        assert(!nostr_nip46_transport_encrypt(r->bunker, r->client, tokens[i], &cipher));
        bad = make_event(signer_sk, r->client, 24133, cipher);
        assert(!consume(data, bad, strlen(bad)));
        free(cipher);
        free(bad);
    }
    free(tokens[1]);
    bad = make_event(signer_sk, r->client, 24133, "abc?iv=def");
    assert(!consume(data, bad, strlen(bad)));
    free(bad);

    assert(nostr_nip46_bunker_ingest_event(r->bunker, json, len, sink) == NOSTR_NIP46_INGRESS_ADMITTED);
    pthread_mutex_lock(&d.mutex);
    while (!d.json) pthread_cond_wait(&d.cond, &d.mutex);
    pthread_mutex_unlock(&d.mutex);
    assert(!d.notices);
    json_t *obj = json_loads(d.json, 0, NULL);
    assert(obj);
    const char *signed_cipher = json_string_value(json_object_get(obj, "content"));
    bad = make_event(signer_sk, r->signer, 24133, signed_cipher);
    assert(!consume(data, bad, strlen(bad)));
    free(bad);
    bad = make_event(client_sk, r->client, 24133, signed_cipher);
    assert(!consume(data, bad, strlen(bad)));
    free(bad);
    assert(!json_object_set_new(obj, "content", json_string("tampered")));
    bad = json_dumps(obj, JSON_COMPACT);
    assert(nostr_nip46_event_verify(bad, strlen(bad), &foreign) == NOSTR_NIP46_EVENT_INVALID);
    free(bad);
    json_decref(obj);
    obj = json_loads(d.json, 0, NULL);
    assert(obj);
    assert(!json_object_set_new(obj, "sig", json_string(
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000")));
    bad = json_dumps(obj, JSON_COMPACT);
    assert(nostr_nip46_event_verify(bad, strlen(bad), &foreign) == NOSTR_NIP46_EVENT_INVALID);
    free(bad);
    json_decref(obj);

    if (r->block) {
        if (cancel) assert(!nostr_nip46_cancel_handle_set_wake(cancel, route_wake, r));
        pthread_mutex_lock(&r->mutex);
        r->entered = 1;
        pthread_cond_broadcast(&r->cond);
        while (!r->wake) pthread_cond_wait(&r->cond, &r->mutex);
        pthread_mutex_unlock(&r->mutex);
        nostr_nip46_cancel_handle_clear_wake(cancel);
        assert(nostr_nip46_cancel_handle_is_cancelled(cancel) ||
               nostr_nip46_cancel_handle_is_cancelled(run_cancel));
    }
    int consumed = consume(data, d.json, strlen(d.json));
    assert(consumed == !r->block);
    nostr_nip46_reply_sink_finish(sink, consumed);
    pthread_mutex_lock(&d.mutex);
    while (!d.notices) pthread_cond_wait(&d.cond, &d.mutex);
    assert(d.notices == 1 && d.accepted == consumed);
    pthread_mutex_unlock(&d.mutex);
    nostr_nip46_reply_sink_unref(sink);
    /* The bunker worker might still hold the final delivery reference. */
    pthread_mutex_lock(&d.mutex);
    while (!d.destroyed) pthread_cond_wait(&d.cond, &d.mutex);
    pthread_mutex_unlock(&d.mutex);
    free(d.json);
    pthread_cond_destroy(&d.cond);
    pthread_mutex_destroy(&d.mutex);
    nostr_nip46_request_free(&rpc);
    free(r->event_id);
    r->event_id = NULL;
    nostr_event_free(event);
    return consumed ? NOSTR_NIP46_RPC_OK : NOSTR_NIP46_RPC_ERR_TRANSPORT;
}

static void stop_route(void *ctx) {
    struct Route *r = ctx;
    r->stops++;
    route_wake(r);
}
static void destroy_route(void *ctx) {
    struct Route *r = ctx;
    pthread_mutex_lock(&r->mutex);
    r->destroyed = 1;
    pthread_cond_broadcast(&r->cond);
    pthread_mutex_unlock(&r->mutex);
}

static void async_failed(NostrNip46Session *s, const char *result, const char *error, void *ctx) {
    (void)s;
    struct Route *r = ctx;
    assert(!result && error);
    if (r->block == 1) assert(!strcmp(error, "cancelled"));
    free((void *)error); /* Async callbacks own the delivered strings. */
    pthread_mutex_lock(&r->mutex);
    r->completed = 1;
    pthread_cond_broadcast(&r->cond);
    pthread_mutex_unlock(&r->mutex);
}

static void wait_for(struct Route *r, const int *condition) {
    pthread_mutex_lock(&r->mutex);
    while (!*condition) pthread_cond_wait(&r->cond, &r->mutex);
    pthread_mutex_unlock(&r->mutex);
}

int main(void) {
    sink_contract();
    shared_sink_cancel();
    struct Route r = { .mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    unsigned char bunker_key[32];
    memset(bunker_key, 0x22, sizeof(bunker_key));
    r.bunker = nostr_nip46_bunker_new(NULL);
    assert(r.bunker && !nostr_nip46_bunker_set_transport_key(r.bunker, bunker_key));
    assert(!nostr_nip46_bunker_get_transport_pubkey(r.bunker, &r.signer));
    assert(!nostr_nip46_bunker_set_request_handler(r.bunker, bunker_handler, &r));
    assert(!nostr_nip46_bunker_start_ingress(r.bunker));

    char uri[256];
    snprintf(uri, sizeof(uri), "  bunker:%s?%%66IPS=%s&fips_port=4846&secret=pair%%2Btoken  ", r.signer, node);
    NostrNip46Session *client = nostr_nip46_client_new();
    assert(client && !nostr_nip46_client_set_secret(client, client_sk));
    const NostrNip46ClientExchangeOps ops = { exchange, stop_route, destroy_route };
    assert(!nostr_nip46_client_set_exchange(client, &ops, &r));
    assert(nostr_nip46_client_set_exchange(client, &ops, &r) == -1);
    assert(nostr_nip46_client_connect(client, "nostrconnect://unsupported", NULL) == -1);
    assert(nostr_nip46_client_connect(client, "bunker://x?FIPS_PORT=0&relay=wss://unused.example", NULL) == -1);
    assert(!nostr_nip46_client_connect(client, uri, NULL));
    assert(nostr_nip46_client_connect(client, uri, NULL) == -1);
    assert(nostr_nip46_session_set_transport_mode(client, NOSTR_NIP46_TRANSPORT_NIP04_LEGACY) == -1);
    char *result = NULL;
    assert(nostr_nip46_client_connect_rpc(client, NULL, "ignored", &result) == -1 && !r.calls);
    assert(!nostr_nip46_client_start(client) && nostr_nip46_client_is_running(client));
    nostr_nip46_client_set_rate_limit(client, 1, 1);
    r.reply = "\"not-an-ack\"";
    assert(nostr_nip46_client_connect_rpc(client, NULL, "ignored", &result) == -1 && !result);
    r.reply = "\"ack\"";
    assert(!nostr_nip46_client_connect_rpc(client, NULL, "ignored", &result) && !strcmp(result, "ack"));
    free(result);
    r.reply = "\"pair+token\"";
    assert(!nostr_nip46_client_connect_rpc(client, NULL, "ignored", &result) && !strcmp(result, "pair+token"));
    free(result);

    /* The diagnostic API still uses the attached exchange, without
     * manufacturing relay outcomes for the unrelayed identity request. */
    NostrNip46IdentityDiagnostic diagnostic;
    char identity_reply[67];
    snprintf(identity_reply, sizeof(identity_reply), "\"%s\"", r.signer);
    r.reply = identity_reply;
    assert(!nostr_nip46_client_get_public_key_rpc_diagnostic(client, NULL, &result, &diagnostic));
    assert(!strcmp(result, r.signer));
    assert(diagnostic.outcome == NOSTR_NIP46_IDENTITY_OK && !diagnostic.relay_count &&
           !diagnostic.relays_truncated && !diagnostic.signer_error[0]);
    free(result);
    r.reply = "\"pair+token\"";

    int calls = r.calls;
    char *huge = malloc(65537);
    assert(huge);
    memset(huge, 'a', 65536);
    huge[65536] = 0;
    NostrNip46RpcError err;
    assert(nostr_nip46_client_nip44_encrypt_rpc_ex(client, r.signer, huge, &result, &err) == -1);
    assert(err == NOSTR_NIP46_RPC_ERR_PROTOCOL && r.calls == calls);
    free(huge);
    r.transport_error = 1;
    assert(nostr_nip46_client_nip44_encrypt_rpc_ex(client, r.signer, "msg", &result, &err) == -1);
    assert(err == NOSTR_NIP46_RPC_ERR_TRANSPORT && r.calls == calls + 1);
    r.transport_error = 0;

    NostrNip46CancelHandle *cancel = nostr_nip46_cancel_handle_new();
    NostrNip46RequestOptions opts = { .cancel_handle = cancel };
    r.block = 1;
    nostr_nip46_client_connect_rpc_async_opts(client, NULL, NULL, &opts, async_failed, &r);
    wait_for(&r, &r.entered);
    calls = r.calls;
    NostrNip46RequestOptions soon = { .deadline_ms = now_ms() + 20 };
    assert(nostr_nip46_client_connect_rpc_opts(client, NULL, NULL, &soon, &result) == -1);
    assert(r.calls == calls); /* deadline expired in the occupied gate */
    nostr_nip46_cancel_handle_cancel(cancel);
    wait_for(&r, &r.completed);
    nostr_nip46_cancel_handle_unref(cancel);

    /* Session-wide cancellation also wakes work with no caller handle, and
     * the same run stays usable afterwards. */
    r.entered = r.completed = r.wake = 0;
    nostr_nip46_client_connect_rpc_async_opts(client, NULL, NULL, NULL, async_failed, &r);
    wait_for(&r, &r.entered);
    nostr_nip46_client_cancel_all(client);
    wait_for(&r, &r.completed);
    assert(nostr_nip46_client_is_running(client) && !r.stops);
    r.block = 0;
    assert(!nostr_nip46_client_connect_rpc(client, NULL, NULL, &result));
    free(result);

    r.block = 2;
    r.entered = r.completed = r.wake = 0;
    nostr_nip46_client_connect_rpc_async_opts(client, NULL, NULL, NULL, async_failed, &r);
    wait_for(&r, &r.entered);
    nostr_nip46_client_stop(client);
    wait_for(&r, &r.completed);
    assert(!nostr_nip46_client_is_running(client) && r.stops == 1);
    r.block = 0;
    assert(!nostr_nip46_client_start(client));
    assert(!nostr_nip46_client_connect_rpc(client, NULL, NULL, &result));
    free(result);
    nostr_nip46_session_free(client);
    wait_for(&r, &r.destroyed);
    assert(r.stops == 2);
    nostr_nip46_bunker_stop(r.bunker);
    struct Delivery d = { .mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    NostrNip46ReplySink *sink = nostr_nip46_reply_sink_new(&sink_ops, &d);
    assert(nostr_nip46_bunker_ingest_event(r.bunker, "{}", 2, sink) == NOSTR_NIP46_INGRESS_STOPPED);
    nostr_nip46_reply_sink_unref(sink);
    pthread_cond_destroy(&d.cond);
    pthread_mutex_destroy(&d.mutex);
    nostr_nip46_session_free(r.bunker);
    free(r.signer);
    pthread_cond_destroy(&r.cond);
    pthread_mutex_destroy(&r.mutex);
    puts("in-process exchange, signed envelope, per-request sink and lifecycle passed");
    return 0;
}
