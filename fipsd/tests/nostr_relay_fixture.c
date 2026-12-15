/* Grotto bunker_test_relay's main-context/Soup NIP-01 fixture, adapted to the
 * FIPS gate's existing Jansson dependency. Testing/mock_relay_server instead
 * uses startup sleeps/volatile polling; neither those nor JSON-GLib are needed
 * here. All server state and all socket operations have one context owner. */
#define _POSIX_C_SOURCE 200809L
#include "nostr_relay_fixture.h"
#include <libsoup/soup.h>
#if !defined(_WIN32)
#include <glib-unix.h>
#include <unistd.h>
#endif
#include <jansson.h>
#include <nostr-event.h>
#include <json.h>
#include <nostr-filter.h>
#include <nostr-kinds.h>
#include <channel.h>
#include <select.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
typedef struct relay relay;
typedef struct { relay *owner; SoupWebsocketConnection *socket; json_t *subscriptions; } client;
struct relay {
    SoupServer *server;
    GPtrArray *clients;
    json_t *events;
    GoChannel *refetch_req, *req_fanout, *req_refused;
    json_t *armed; /* ARM_ON_REQ */
    char refuse[128]; /* REFUSE_REQ */
    char *url;
    bool hold_eose, reject_publish, nip11_unsupported, subs_stated;
    int reject_kind, reject_remaining, nip11_failures, max_filters, max_subs;
    char reject_reason[128];
    size_t rejected, nip11_requests, reqs, over_cap, subs_refused;
};
struct fixture {
    GMainContext *context; GMainLoop *loop; pthread_t thread; GoChannel *ready;
#if !defined(_WIN32)
    GoChannel *requests; int wake[2];
#endif
    relay relays[2];
};
static void send_frame(client *c, json_t *frame)
{
    char *text = json_dumps(frame, JSON_COMPACT); CHECK(text); json_decref(frame);
    if (soup_websocket_connection_get_state(c->socket) == SOUP_WEBSOCKET_STATE_OPEN)
        soup_websocket_connection_send_text(c->socket, text);
    free(text);
}
static NostrEvent *parse_event(json_t *object)
{
    char *raw = json_dumps(object, JSON_COMPACT); CHECK(raw);
    NostrEvent *e = nostr_event_new(); CHECK(e && nostr_event_deserialize(e, raw) == 0); free(raw); return e;
}
static bool matches(json_t *filter, NostrEvent *e)
{
    char *raw = json_dumps(filter, JSON_COMPACT); CHECK(raw);
    NostrFilter *f = nostr_filter_new(); CHECK(f && nostr_filter_deserialize(f, raw) == 0); free(raw);
    bool match = nostr_filter_matches(f, e); nostr_filter_free(f); return match;
}
static void deliver(client *c, const char *id, json_t *event)
{ send_frame(c, json_pack("[sso]", "EVENT", id, json_incref(event))); }
static void eose(client *c, const char *id) { send_frame(c, json_pack("[ss]", "EOSE", id)); }
/* Every open REQ (hostile), those whose filters match, or (stray) the rest. */
typedef enum { TO_MATCHING, TO_ALL, TO_STRAY } audience;
static size_t broadcast(relay *r, json_t *event, audience to)
{
    NostrEvent *e = parse_event(event); size_t delivered = 0;
    for (guint i = 0; i < r->clients->len; ++i) {
        client *c = g_ptr_array_index(r->clients, i); const char *id; json_t *request;
        json_object_foreach(c->subscriptions, id, request) {
            bool match = false;
            for (size_t j = 2; !match && j < json_array_size(request); ++j) match = matches(json_array_get(request, j), e);
            if (to == TO_ALL || match == (to == TO_MATCHING)) { deliver(c, id, event); ++delivered; }
        }
    }
    nostr_event_free(e); return delivered;
}
static void backfill(client *c, const char *id, json_t *request)
{
    GHashTable *sent = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (size_t f = 2; f < json_array_size(request); ++f) {
        json_t *filter = json_array_get(request, f), *limit = json_object_get(filter, "limit"), *best = NULL;
        if (json_is_integer(limit) && json_integer_value(limit) == 0) continue;
        for (size_t i = 0; i < json_array_size(c->owner->events); ++i) {
            json_t *event = json_array_get(c->owner->events, i); NostrEvent *e = parse_event(event);
            bool match = matches(filter, e); nostr_event_free(e);
            if (!match) continue;
            if (json_integer_value(limit) == 1) {
                if (!best || json_integer_value(json_object_get(event, "created_at")) > json_integer_value(json_object_get(best, "created_at"))) best = event;
            } else {
                const char *key = json_string_value(json_object_get(event, "id"));
                if (!g_hash_table_contains(sent, key)) { deliver(c, id, event); g_hash_table_add(sent, g_strdup(key)); }
            }
        }
        if (best) deliver(c, id, best);
    }
    g_hash_table_unref(sent);
    if (!c->owner->hold_eose) eose(c, id);
}
static bool auth_tag(const NostrEvent *e, const char *key, const char *value)
{
    for (size_t i = 0; i < nostr_tags_size(e->tags); ++i) {
        NostrTag *tag = nostr_tags_get(e->tags, i);
        if (!g_strcmp0(nostr_tag_get_key(tag), key) && !g_strcmp0(nostr_tag_get_value(tag), value)) return true;
    }
    return false;
}
static void message_received(SoupWebsocketConnection *socket, SoupWebsocketDataType type, GBytes *bytes, gpointer user)
{
    (void)socket; CHECK(type == SOUP_WEBSOCKET_DATA_TEXT); client *c = user; relay *r = c->owner;
    gsize len; const char *text = g_bytes_get_data(bytes, &len); json_t *frame = json_loadb(text, len, 0, NULL); CHECK(frame);
    const char *verb = json_string_value(json_array_get(frame, 0)); CHECK(verb);
    if (!strcmp(verb, "REQ")) {
        const char *id = json_string_value(json_array_get(frame, 1)); CHECK(id);
        ++r->reqs;
        if (json_array_size(frame) - 2 > (size_t)r->max_filters) {
            ++r->over_cap; send_frame(c, json_pack("[sss]", "CLOSED", id, "error: too many filters"));
            json_decref(frame); return;
        }
        if (!json_object_get(c->subscriptions, id) && json_object_size(c->subscriptions) >= (size_t)r->max_subs) {
            ++r->subs_refused; send_frame(c, json_pack("[sss]", "CLOSED", id, "error: too many subscriptions"));
            json_decref(frame); return;
        }
        size_t open = 0;
        for (guint j = 0; j < r->clients->len; ++j)
            open += json_object_size(((client *)g_ptr_array_index(r->clients, j))->subscriptions);
        if (r->refuse[0]) {
            send_frame(c, json_pack("[sss]", "CLOSED", id, r->refuse)); r->refuse[0] = 0;
            CHECK(go_channel_try_send(r->req_refused, (void *)(uintptr_t)(open + 1)) == 0);
            json_decref(frame); return;
        }
        if (r->armed) {
            size_t *fanout = malloc(2 * sizeof *fanout); CHECK(fanout);
            fanout[0] = broadcast(r, r->armed, TO_MATCHING); fanout[1] = open;
            json_decref(r->armed); r->armed = NULL;
            CHECK(go_channel_try_send(r->req_fanout, fanout) == 0);
        }
        CHECK(json_object_set(c->subscriptions, id, frame) == 0); backfill(c, id, frame);
        if (json_integer_value(json_object_get(json_array_get(frame, 2), "limit")) == 1)
            (void)go_channel_try_send(r->refetch_req, NULL);
    } else if (!strcmp(verb, "CLOSE")) {
        json_object_del(c->subscriptions, json_string_value(json_array_get(frame, 1)));
    } else if (!strcmp(verb, "EVENT") || !strcmp(verb, "AUTH")) {
        json_t *object = json_array_get(frame, 1); NostrEvent *e = parse_event(object);
        bool valid = nostr_event_validate(e, NULL) == NOSTR_EVENT_VALIDATION_OK;
        bool auth = !strcmp(verb, "AUTH");
        if (auth) valid = valid && e->kind == NOSTR_KIND_CLIENT_AUTHENTICATION &&
            auth_tag(e, "challenge", "test-challenge") && auth_tag(e, "relay", r->url);
        bool scripted = valid && !auth && r->reject_remaining && e->kind == r->reject_kind;
        if (scripted) { ++r->rejected; if (r->reject_remaining > 0) --r->reject_remaining; }
        bool accepted = valid && (auth || !r->reject_publish) && !scripted;
        send_frame(c, json_pack("[ssbs]", "OK", e->id, accepted,
            accepted ? "" : scripted ? r->reject_reason : "blocked: test fixture"));
        if (accepted && !auth) {
            if (!nostr_kind_is_ephemeral(e->kind)) CHECK(json_array_append(r->events, object) == 0);
            broadcast(r, object, TO_MATCHING);
        }
        nostr_event_free(e);
    } else CHECK(false);
    json_decref(frame);
}
static void client_free(gpointer user)
{
    client *c = user; g_signal_handlers_disconnect_by_data(c->socket, c);
    if (soup_websocket_connection_get_state(c->socket) == SOUP_WEBSOCKET_STATE_OPEN)
        soup_websocket_connection_close(c->socket, SOUP_WEBSOCKET_CLOSE_GOING_AWAY, NULL);
    g_object_unref(c->socket); json_decref(c->subscriptions); free(c);
}
static void connected(SoupServer *server, SoupServerMessage *message, const char *path, SoupWebsocketConnection *socket, gpointer user)
{
    (void)server; (void)message; (void)path; relay *r = user; client *c = calloc(1, sizeof(*c)); CHECK(c);
    c->owner = r; c->socket = g_object_ref(socket); c->subscriptions = json_object(); CHECK(c->subscriptions);
    g_ptr_array_add(r->clients, c); g_signal_connect(socket, "message", G_CALLBACK(message_received), c);
}
static void nip11(SoupServer *server, SoupServerMessage *message, const char *path, GHashTable *query, gpointer user)
{
    (void)server; (void)path; (void)query; relay *r = user;
    const char *accept = soup_message_headers_get_one(soup_server_message_get_request_headers(message), "Accept");
    if (g_strcmp0(accept, "application/nostr+json")) return;
    ++r->nip11_requests;
    if (r->nip11_failures > 0) {
        --r->nip11_failures; soup_server_message_set_status(message, SOUP_STATUS_SERVICE_UNAVAILABLE, NULL); return;
    }
    char doc[160];
    if (r->nip11_unsupported) snprintf(doc, sizeof doc, "{\"supported_nips\":[1,11,42]}");
    else if (!r->subs_stated) snprintf(doc, sizeof doc, "{\"supported_nips\":[1,11,40,42],\"limitation\":{\"max_filters\":%d}}", r->max_filters);
    else snprintf(doc, sizeof doc, "{\"supported_nips\":[1,11,40,42],\"limitation\":{\"max_filters\":%d,\"max_subscriptions\":%d}}",
                  r->max_filters, r->max_subs);
    soup_server_message_set_status(message, SOUP_STATUS_OK, NULL);
    soup_server_message_set_response(message, "application/nostr+json", SOUP_MEMORY_COPY, doc, strlen(doc));
}
#if !defined(_WIN32)
static gboolean receive_request(gint fd, GIOCondition condition, gpointer user);
#endif
static void *serve(void *user)
{
    fixture *f = user; g_main_context_push_thread_default(f->context);
    for (size_t i = 0; i < 2; ++i) {
        relay *r = &f->relays[i]; r->server = soup_server_new(NULL, NULL); r->events = json_array();
        r->clients = g_ptr_array_new_with_free_func(client_free);
        soup_server_add_handler(r->server, "/", nip11, r, NULL);
        soup_server_add_websocket_handler(r->server, "/", NULL, NULL, connected, r, NULL);
        CHECK(soup_server_listen_local(r->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, NULL));
        GSList *uris = soup_server_get_uris(r->server); CHECK(uris);
        r->url = g_strdup_printf("ws://127.0.0.1:%d/", g_uri_get_port(uris->data));
        g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
    }
#if !defined(_WIN32)
    GSource *requests = g_unix_fd_source_new(f->wake[0], G_IO_IN);
    g_source_set_callback(requests, G_SOURCE_FUNC(receive_request), f, NULL);
    g_source_attach(requests, f->context);
#endif
    CHECK(go_channel_send(f->ready, f) == 0); g_main_loop_run(f->loop);
#if !defined(_WIN32)
    g_source_destroy(requests); g_source_unref(requests);
#endif
    for (size_t i = 0; i < 2; ++i) {
        relay *r = &f->relays[i]; soup_server_disconnect(r->server); g_ptr_array_unref(r->clients);
        g_object_unref(r->server); json_decref(r->events); json_decref(r->armed); g_free(r->url);
    }
    g_main_context_pop_thread_default(f->context); return NULL;
}
typedef struct {
    fixture *f; operation op; int relay_index; const char *json; GoChannel *done;
    int kind; const char *author; size_t count; char *latest; /* QUERY */
    int number; bool flag; size_t rejected, nip11, reqs, over_cap, subs_refused; /* REJECT_KIND, NIP11_MODE, COUNTS, MAX_FILTERS, REQ_COUNTS, MAX_SUBS */
} request;
static gboolean on_server(gpointer user)
{
    request *q = user;
    for (int i = 0; i < 2; ++i) if (q->relay_index < 0 || i == q->relay_index) {
        relay *r = &q->f->relays[i];
        switch (q->op) {
        case INJECT: case SEED: case SEED_FORGED: {
            json_t *e = json_loads(q->json, 0, NULL); CHECK(e); NostrEvent *parsed = parse_event(e);
            CHECK(nostr_event_check_signature(parsed) == (q->op != SEED_FORGED)); nostr_event_free(parsed);
            CHECK(json_array_append(r->events, e) == 0);
            if (q->op == INJECT) broadcast(r, e, TO_ALL);
            json_decref(e); break;
        }
        case INJECT_MATCHING: case INJECT_STRAY: {
            json_t *e = json_loads(q->json, 0, NULL); CHECK(e);
            broadcast(r, e, q->op == INJECT_STRAY ? TO_STRAY : TO_MATCHING); json_decref(e); break;
        }
        case CLEAR: json_decref(r->events); r->events = json_array(); break;
        case REJECT_PUBLISH: r->reject_publish = true; break;
        case REJECT_KIND:
            r->reject_kind = q->kind; r->reject_remaining = q->number;
            snprintf(r->reject_reason, sizeof r->reject_reason, "%s", q->json); break;
        case NIP11_MODE: r->nip11_failures = q->number; r->nip11_unsupported = q->flag; break;
        case COUNTS: q->rejected = r->rejected; q->nip11 = r->nip11_requests; break;
        case MAX_FILTERS: r->max_filters = q->number; break;
        case REQ_COUNTS: q->reqs = r->reqs; q->over_cap = r->over_cap; q->subs_refused = r->subs_refused; break;
        case MAX_SUBS: r->max_subs = q->number; r->subs_stated = q->flag; break;
        case ARM_ON_REQ:
            CHECK(!r->armed); r->armed = json_loads(q->json, 0, NULL); CHECK(r->armed); break;
        case REFUSE_REQ: CHECK(!r->refuse[0]); snprintf(r->refuse, sizeof r->refuse, "%s", q->json); break;
        case HOLD_EOSE: r->hold_eose = true; break;
        case STOP: g_main_loop_quit(q->f->loop); break;
        case QUERY:
            for (size_t k = 0; k < json_array_size(r->events); ++k) {
                json_t *event = json_array_get(r->events, k);
                if (json_integer_value(json_object_get(event, "kind")) != q->kind ||
                    g_strcmp0(json_string_value(json_object_get(event, "pubkey")), q->author)) continue;
                ++q->count; free(q->latest); q->latest = json_dumps(event, JSON_COMPACT); CHECK(q->latest);
            }
            break;
        default:
            for (guint j = 0; j < r->clients->len; ++j) {
                client *c = g_ptr_array_index(r->clients, j);
                if (q->op == CHALLENGE || q->op == AUTH_CLOSED) send_frame(c, json_pack("[ss]", "AUTH", "test-challenge"));
                if (q->op == DISCONNECT) soup_websocket_connection_close(c->socket, SOUP_WEBSOCKET_CLOSE_SERVER_ERROR, "network reconnect test");
                const char *id; json_t *sub;
                json_object_foreach(c->subscriptions, id, sub) {
                    (void)sub;
                    if (q->op == RELEASE_EOSE) eose(c, id);
                    if (q->op == CLOSE_SUBS || q->op == AUTH_CLOSED)
                        send_frame(c, json_pack("[sss]", "CLOSED", id, "auth-required: authenticate first"));
                }
                if (q->op == CLOSE_SUBS || q->op == AUTH_CLOSED) json_object_clear(c->subscriptions);
            }
            if (q->op == RELEASE_EOSE) r->hold_eose = false;
            break;
        }
    }
    CHECK(go_channel_send(q->done, q) == 0); return G_SOURCE_REMOVE;
}
#if !defined(_WIN32)
/* Only the server thread touches the live GMainContext, including its source
 * list during shutdown. The channel owns request publication; the pipe wakes
 * the owner without invoking GLib from a second thread. */
static gboolean receive_request(gint fd, GIOCondition condition, gpointer user)
{
    (void)condition; fixture *f = user; char byte; void *q = NULL;
    CHECK(read(fd, &byte, 1) == 1);
    CHECK(go_channel_try_receive(f->requests, &q) == 0 && q);
    (void)on_server(q); return G_SOURCE_CONTINUE;
}
#endif
static void dispatch(fixture *f, request *q)
{
#if defined(_WIN32)
    /* Attaching (unlike invoking) never runs the request on its caller. */
    GSource *source = g_idle_source_new();
    g_source_set_callback(source, on_server, q, NULL);
    CHECK(g_source_attach(source, f->context));
    g_source_unref(source);
#else
    CHECK(go_channel_send(f->requests, q) == 0);
    CHECK(write(f->wake[1], "x", 1) == 1);
#endif
    void *done; CHECK(go_channel_receive(q->done, &done) == 0 && done == q);
}
void fixture_call(fixture *f, operation op, int relay_index, const char *json)
{
    request q = {.f = f, .op = op, .relay_index = relay_index, .json = json, .done = go_channel_create(1)}; CHECK(q.done);
    dispatch(f, &q); go_channel_unref(q.done);
}
fixture *fixture_start(void)
{
    fixture *f = calloc(1, sizeof(*f)); CHECK(f); f->context = g_main_context_new(); f->ready = go_channel_create(1);
    for (size_t i = 0; i < 2; ++i) {
        f->relays[i].refetch_req = go_channel_create(1); f->relays[i].req_fanout = go_channel_create(1);
        f->relays[i].req_refused = go_channel_create(1); f->relays[i].max_filters = 2;
        f->relays[i].max_subs = 8; f->relays[i].subs_stated = true;
        CHECK(f->relays[i].refetch_req && f->relays[i].req_fanout && f->relays[i].req_refused);
    }
#if !defined(_WIN32)
    f->requests = go_channel_create(16); CHECK(f->requests && pipe(f->wake) == 0);
#endif
    f->loop = g_main_loop_new(f->context, FALSE); CHECK(pthread_create(&f->thread, NULL, serve, f) == 0);
    void *ready; CHECK(go_channel_receive(f->ready, &ready) == 0 && ready == f); return f;
}
const char *fixture_url(fixture *f, size_t i) { CHECK(i < 2); return f->relays[i].url; }
char *fixture_latest(fixture *f, size_t index, int kind, const char *author, size_t *count)
{
    CHECK(index < 2 && author && count);
    request q = {.f = f, .op = QUERY, .relay_index = (int)index, .done = go_channel_create(1), .kind = kind, .author = author};
    CHECK(q.done);
    dispatch(f, &q); go_channel_unref(q.done);
    *count = q.count; return q.latest;
}
static void call(request *q)
{
    q->done = go_channel_create(1); CHECK(q->done);
    dispatch(q->f, q);
    go_channel_unref(q->done);
}
void fixture_reject(fixture *f, size_t index, int kind, int count, const char *reason)
{
    CHECK(index < 2 && reason && strlen(reason) < 128);
    request q = {.f = f, .op = REJECT_KIND, .relay_index = (int)index, .json = reason, .kind = kind, .number = count}; call(&q);
}
void fixture_nip11(fixture *f, size_t index, int failures, bool unsupported)
{
    CHECK(index < 2);
    request q = {.f = f, .op = NIP11_MODE, .relay_index = (int)index, .number = failures, .flag = unsupported}; call(&q);
}
void fixture_counts(fixture *f, size_t index, size_t *rejected, size_t *nip11)
{
    CHECK(index < 2);
    request q = {.f = f, .op = COUNTS, .relay_index = (int)index}; call(&q);
    if (rejected) *rejected = q.rejected;
    if (nip11) *nip11 = q.nip11;
}
void fixture_wait_refetch_req(fixture *f, size_t index)
{
    CHECK(index < 2);
    GoSelectCase req = {.op = GO_SELECT_RECEIVE, .chan = f->relays[index].refetch_req};
    CHECK(go_select_timeout(&req, 1, 5000).selected_case == 0);
}
void fixture_destroy(fixture *f)
{
    fixture_call(f, STOP, 0, NULL); CHECK(pthread_join(f->thread, NULL) == 0);
#if !defined(_WIN32)
    close(f->wake[0]); close(f->wake[1]); go_channel_unref(f->requests);
#endif
    for (size_t i = 0; i < 2; ++i) { go_channel_unref(f->relays[i].refetch_req); go_channel_unref(f->relays[i].req_fanout); go_channel_unref(f->relays[i].req_refused); }
    g_main_loop_unref(f->loop); g_main_context_unref(f->context); go_channel_unref(f->ready); free(f);
}
void fixture_arm_on_req(fixture *f, size_t index, const char *json)
{
    CHECK(index < 2 && json);
    request q = {.f = f, .op = ARM_ON_REQ, .relay_index = (int)index, .json = json}; call(&q);
}
void fixture_wait_req_fanout(fixture *f, size_t index, size_t *reached, size_t *open)
{
    CHECK(index < 2); void *p = NULL;
    GoSelectCase c = {.op = GO_SELECT_RECEIVE, .chan = f->relays[index].req_fanout, .recv_buf = &p};
    CHECK(go_select_timeout(&c, 1, 15000).selected_case == 0 && p);
    size_t *fanout = p; *reached = fanout[0]; *open = fanout[1]; free(fanout);
}
void fixture_refuse_req(fixture *f, size_t index, const char *reason)
{
    CHECK(index < 2 && reason && strlen(reason) < 128);
    request q = {.f = f, .op = REFUSE_REQ, .relay_index = (int)index, .json = reason}; call(&q);
}
size_t fixture_wait_req_refused(fixture *f, size_t index)
{
    CHECK(index < 2); void *p = NULL;
    GoSelectCase c = {.op = GO_SELECT_RECEIVE, .chan = f->relays[index].req_refused, .recv_buf = &p};
    CHECK(go_select_timeout(&c, 1, 15000).selected_case == 0 && p);
    return (size_t)(uintptr_t)p - 1;
}
void fixture_max_filters(fixture *f, size_t index, int max)
{
    CHECK(index < 2 && max > 0);
    request q = {.f = f, .op = MAX_FILTERS, .relay_index = (int)index, .number = max}; call(&q);
}
void fixture_req_counts(fixture *f, size_t index, size_t *reqs, size_t *over_cap)
{
    CHECK(index < 2);
    request q = {.f = f, .op = REQ_COUNTS, .relay_index = (int)index}; call(&q);
    if (reqs) *reqs = q.reqs;
    if (over_cap) *over_cap = q.over_cap;
}
void fixture_max_subscriptions(fixture *f, size_t index, int max, bool stated)
{
    CHECK(index < 2 && max > 0);
    request q = {.f = f, .op = MAX_SUBS, .relay_index = (int)index, .number = max, .flag = stated}; call(&q);
}
size_t fixture_subs_refused(fixture *f, size_t index)
{
    CHECK(index < 2);
    request q = {.f = f, .op = REQ_COUNTS, .relay_index = (int)index}; call(&q);
    return q.subs_refused;
}
