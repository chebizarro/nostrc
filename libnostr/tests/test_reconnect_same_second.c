/* Loopback regression: a reconnect REQ overlaps the resume cursor, but an
 * already delivered ID must not be delivered again, and an event dated ahead of
 * the local clock must never become the REQ's `since` (nostrc-c8rjw). */
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <libwebsockets.h>
#include <nsync_mu_wait.h>
/* libwebsockets < 4.3 (e.g. Debian bookworm) lacks this terminator macro. */
#ifndef LWS_PROTOCOL_LIST_TERM
#define LWS_PROTOCOL_LIST_TERM { .name = NULL, .callback = NULL }
#endif

#include "error.h"
#include "json.h"
#include "nostr-event.h"
#include "nostr-filter.h"
#include "nostr-keys.h"
#include "nostr-relay.h"
#include "nostr-subscription.h"
#include "select.h"
#include "../src/subscription-private.h"
#include "../src/connection-private.h"
#include "../src/relay-private.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
    abort(); \
} } while (0)

typedef enum {
    FIXTURE_ORDERED,
    FIXTURE_NEWEST_FIRST,
    FIXTURE_EOSE_PRESSURE,
    FIXTURE_HOSTILE,
    FIXTURE_AHEAD,
    FIXTURE_SUB_OVERFLOW,
    FIXTURE_RECV_OVERFLOW,
    FIXTURE_SUB_BACKPRESSURE,
    FIXTURE_RECV_BACKPRESSURE
} FixtureMode;

typedef struct {
    struct lws_context *ctx;
    pthread_t thread;
    atomic_bool running;
    atomic_int req_count;
    atomic_bool bad_cursor;
    int port;
    int64_t created_at;
    FixtureMode mode;
    char *events[4];
    char **stream_events;
    char **stream_ids;
    size_t stream_count;
    GoChannel *reader_parked;
    GoChannel *reader_resume;
    GoChannel *peer_progress;
    GoChannel *socket_closed;
    GoChannel *overflow_notice;
    GoChannel *replay_requested;
    GoChannel *replay_allowed;
} Fixture;

typedef struct {
    char *queue[6];
    size_t count;
    bool close_after_queue;
    bool stream_active;
    size_t stream_index;
    char sid[128];
    int sid_len;
} FixtureConn;

static Fixture fx;

static void enqueue(FixtureConn *c, const char *type, const char *sid,
                    int sid_len, const char *event_json) {
    size_t need = strlen(type) + (size_t)sid_len +
                  (event_json ? strlen(event_json) : 0) + 16;
    char *msg = malloc(need);
    CHECK(msg && c->count < 6);
    if (event_json)
        snprintf(msg, need, "[\"%s\",\"%.*s\",%s]", type, sid_len, sid, event_json);
    else
        snprintf(msg, need, "[\"%s\",\"%.*s\"]", type, sid_len, sid);
    c->queue[c->count++] = msg;
}

static void *receive(GoChannel *channel);

static bool park_reader(const char *msg) {
    CHECK(strcmp(msg, "park-reader") == 0);
    CHECK(go_channel_try_send(fx.reader_parked, NULL) == 0);
    (void)receive(fx.reader_resume);
    return true;
}

static bool peer_progress(const char *msg) {
    CHECK(strcmp(msg, "peer-progress") == 0);
    CHECK(go_channel_try_send(fx.peer_progress, NULL) == 0);
    return true;
}

static bool backpressure_case(void) {
    return fx.mode == FIXTURE_SUB_BACKPRESSURE || fx.mode == FIXTURE_RECV_BACKPRESSURE;
}

static void overflow_state(NostrRelay *relay, NostrRelayConnectionState old_state,
                           NostrRelayConnectionState state, void *data) {
    (void)old_state;
    (void)data;
    if (state == NOSTR_RELAY_STATE_DISCONNECTED && nostr_relay_get_queue_overflows(relay)) {
        CHECK(nostr_relay_get_queue_overflows(relay) == 1);
        CHECK(!nostr_relay_is_connected(relay));
        CHECK(go_channel_try_send(fx.overflow_notice, NULL) == 0);
    }
}

static int callback(struct lws *wsi, enum lws_callback_reasons reason,
                    void *user, void *in, size_t len) {
    FixtureConn *c = user;
    switch (reason) {
    case LWS_CALLBACK_ESTABLISHED:
        memset(c, 0, sizeof(*c));
        break;
    case LWS_CALLBACK_RECEIVE: {
        const char fill[] = "[\"TEST-FILL\"]";
        const char peer[] = "[\"TEST-PEER\"]";
        if (backpressure_case() && len == sizeof(peer) - 1 && memcmp(in, peer, len) == 0) {
            CHECK(c->count == 0);
            c->queue[c->count++] = strdup("peer-progress");
            CHECK(c->queue[0]);
            lws_callback_on_writable(wsi);
            break;
        }
        if (backpressure_case() && len == sizeof(fill) - 1 && memcmp(in, fill, len) == 0) {
            c->stream_active = true;
            lws_callback_on_writable(wsi);
            break;
        }
        if (fx.mode == FIXTURE_RECV_OVERFLOW && len == sizeof(fill) - 1 &&
            memcmp(in, fill, len) == 0) {
            enqueue(c, "EOSE", c->sid, c->sid_len, NULL); /* fills capacity 1 */
            enqueue(c, "EVENT", c->sid, c->sid_len, fx.events[1]);
            lws_callback_on_writable(wsi);
            break;
        }
        const char prefix[] = "[\"REQ\",\"";
        if (len <= sizeof(prefix) - 1 ||
            memcmp(in, prefix, sizeof(prefix) - 1) != 0) break;
        char *request = strndup(in, len);
        CHECK(request);
        const char *sid = request + sizeof(prefix) - 1;
        const char *end = strchr(sid, '"');
        CHECK(end);
        int sid_len = (int)(end - sid);
        CHECK(sid_len > 0 && sid_len < (int)sizeof(c->sid));
        memcpy(c->sid, sid, (size_t)sid_len);
        c->sid[sid_len] = '\0';
        c->sid_len = sid_len;
        int round = atomic_fetch_add(&fx.req_count, 1);
        if (backpressure_case()) {
            CHECK(round == 0); /* ephemeral relay deliberately serves no replay */
            enqueue(c, "EOSE", sid, sid_len, NULL);
            if (fx.mode == FIXTURE_RECV_BACKPRESSURE) {
                c->queue[c->count++] = strdup("park-reader");
                CHECK(c->queue[c->count - 1]);
            }
        } else if (fx.mode == FIXTURE_SUB_OVERFLOW || fx.mode == FIXTURE_RECV_OVERFLOW) {
            if (round == 0) {
                if (fx.mode == FIXTURE_SUB_OVERFLOW) {
                    enqueue(c, "EOSE", sid, sid_len, NULL);
                    enqueue(c, "EVENT", sid, sid_len, fx.events[0]);
                    enqueue(c, "EVENT", sid, sid_len, fx.events[1]);
                } else {
                    enqueue(c, "EVENT", sid, sid_len, fx.events[0]);
                    enqueue(c, "EOSE", sid, sid_len, NULL);
                    c->queue[c->count++] = strdup("park-reader");
                    CHECK(c->queue[c->count - 1]);
                }
            } else {
                CHECK(round == 1);
                const char *since = strstr(end, "\"since\":");
                long long cursor = -1;
                CHECK(since && sscanf(since, "\"since\":%lld", &cursor) == 1);
                int64_t expected = fx.created_at - NOSTR_REFIRE_OVERLAP_SECONDS;
                if (fx.mode == FIXTURE_SUB_OVERFLOW) expected--; /* missed an older EVENT */
                CHECK(cursor == expected);
                CHECK(go_channel_try_send(fx.replay_requested, NULL) == 0);
                (void)receive(fx.replay_allowed);
                enqueue(c, "EVENT", sid, sid_len, fx.events[0]); /* overlap */
                enqueue(c, "EVENT", sid, sid_len, fx.events[1]); /* missed */
                enqueue(c, "EVENT", sid, sid_len, fx.events[1]); /* replay duplicate */
                enqueue(c, "EOSE", sid, sid_len, NULL);
            }
        } else if (fx.mode == FIXTURE_EOSE_PRESSURE) {
            if (round < 9) {
                enqueue(c, "EOSE", sid, sid_len, NULL);
                c->close_after_queue = true;
            } else if (round == 9) {
                enqueue(c, "EOSE", sid, sid_len, NULL);
                enqueue(c, "EVENT", sid, sid_len, fx.events[2]);
            }
        } else if (round == 0) {
            enqueue(c, "EVENT", sid, sid_len, fx.events[0]);
            if (fx.mode == FIXTURE_AHEAD)
                enqueue(c, "EVENT", sid, sid_len, fx.events[1]);
            enqueue(c, "EOSE", sid, sid_len, NULL);
            c->close_after_queue = true;
        } else if (round == 1 && fx.mode == FIXTURE_AHEAD) {
            /* A relay applies `since` to live events as well: events[2] comes
             * from a publisher whose clock runs 5 s behind events[0]'s. */
            const char *since = strstr(end, "\"since\":");
            long long cursor = -1;
            if (!since || sscanf(since, "\"since\":%lld", &cursor) != 1 ||
                cursor > fx.created_at - 5)
                atomic_store(&fx.bad_cursor, true);
            enqueue(c, "EVENT", sid, sid_len, fx.events[1]);
            enqueue(c, "EVENT", sid, sid_len, fx.events[0]);
            enqueue(c, "EOSE", sid, sid_len, NULL);
            if (cursor <= fx.created_at - 5)
                enqueue(c, "EVENT", sid, sid_len, fx.events[2]);
            if (cursor <= fx.created_at + 1)
                enqueue(c, "EVENT", sid, sid_len, fx.events[3]);
        } else if (round == 1) {
            const char *since = strstr(end, "\"since\":");
            long long cursor = -1;
            if (fx.mode == FIXTURE_HOSTILE) {
                /* Every event so far is dated ahead of the local clock. */
                if (since) atomic_store(&fx.bad_cursor, true);
            } else if (!since || sscanf(since, "\"since\":%lld", &cursor) != 1 ||
                cursor != fx.created_at - NOSTR_REFIRE_OVERLAP_SECONDS)
                atomic_store(&fx.bad_cursor, true);
            if (fx.mode == FIXTURE_HOSTILE) {
                /* The first replayed boundary ID is retained and suppressed.
                 * More than a cache's worth of distinct signed IDs follow. */
                enqueue(c, "EVENT", sid, sid_len, fx.events[0]);
                c->stream_active = true;
                c->stream_index = 0;
            } else if (fx.mode == FIXTURE_ORDERED) {
                if (cursor <= fx.created_at) {
                    enqueue(c, "EVENT", sid, sid_len, fx.events[0]);
                    enqueue(c, "EVENT", sid, sid_len, fx.events[1]);
                }
                enqueue(c, "EOSE", sid, sid_len, NULL);
                enqueue(c, "EVENT", sid, sid_len, fx.events[0]); /* live duplicate */
                enqueue(c, "EVENT", sid, sid_len, fx.events[2]); /* barrier */
            } else {
                /* Stored events newest-first: advancing to T+1 must not
                 * forget the already delivered boundary ID at T. */
                enqueue(c, "EVENT", sid, sid_len, fx.events[2]);
                if (cursor <= fx.created_at) {
                    enqueue(c, "EVENT", sid, sid_len, fx.events[1]);
                    enqueue(c, "EVENT", sid, sid_len, fx.events[0]);
                }
                enqueue(c, "EOSE", sid, sid_len, NULL);
                enqueue(c, "EVENT", sid, sid_len, fx.events[0]); /* live replay */
                enqueue(c, "EVENT", sid, sid_len, fx.events[3]); /* barrier */
            }
        }
        free(request);
        if (c->count) lws_callback_on_writable(wsi);
        break;
    }
    case LWS_CALLBACK_SERVER_WRITEABLE:
        if (!c->count && c->stream_active) {
            /* The subscription ID is saved from the request for streaming. */
            const char *sid = c->sid;
            int sid_len = c->sid_len;
            if (c->stream_index < fx.stream_count) {
                enqueue(c, "EVENT", sid, sid_len,
                        fx.stream_events[c->stream_index++]);
            } else if (backpressure_case()) {
                enqueue(c, "CLOSED", sid, sid_len, "\"test-complete\"");
                c->stream_active = false;
            } else {
                enqueue(c, "EVENT", sid, sid_len,
                        fx.stream_events[fx.stream_count - 1]); /* retained duplicate */
                enqueue(c, "EOSE", sid, sid_len, NULL);
                enqueue(c, "EVENT", sid, sid_len, fx.events[0]); /* evicted replay */
                enqueue(c, "EVENT", sid, sid_len, fx.events[1]); /* unseen */
                enqueue(c, "EVENT", sid, sid_len, fx.events[2]); /* barrier */
                c->stream_active = false;
            }
        }
        if (c->count) {
            char *msg = c->queue[0];
            memmove(&c->queue[0], &c->queue[1],
                    sizeof(c->queue[0]) * (c->count - 1));
            c->count--;
            size_t n = strlen(msg);
            unsigned char *buf = malloc(LWS_PRE + n);
            CHECK(buf);
            memcpy(buf + LWS_PRE, msg, n);
            int written = lws_write(wsi, buf + LWS_PRE, n, LWS_WRITE_TEXT);
            free(buf);
            free(msg);
            if (written != (int)n) return -1;
            if (c->count || c->stream_active) lws_callback_on_writable(wsi);
            else if (c->close_after_queue) return -1;
        }
        break;
    case LWS_CALLBACK_CLOSED:
        if (fx.mode == FIXTURE_RECV_OVERFLOW && atomic_load(&fx.req_count) == 1)
            CHECK(go_channel_try_send(fx.socket_closed, NULL) == 0);
        for (size_t i = 0; i < c->count; i++) free(c->queue[i]);
        c->count = 0;
        break;
    default:
        break;
    }
    return 0;
}

static const struct lws_protocols protocols[] = {
    { "wss", callback, sizeof(FixtureConn), 128 * 1024, 0, NULL, 0 },
    LWS_PROTOCOL_LIST_TERM
};

static void *service(void *unused) {
    (void)unused;
    while (atomic_load(&fx.running)) lws_service(fx.ctx, 50);
    return NULL;
}

static int free_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    CHECK(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    close(fd);
    return ntohs(addr.sin_port);
}

static void fixture_start(void) {
    fx.port = free_port();
    struct lws_context_creation_info info = {0};
    info.port = fx.port;
    info.iface = "127.0.0.1";
    info.protocols = protocols;
    info.gid = -1;
    info.uid = -1;
    fx.ctx = lws_create_context(&info);
    CHECK(fx.ctx);
    atomic_store(&fx.running, true);
    CHECK(pthread_create(&fx.thread, NULL, service, NULL) == 0);
}

static void fixture_stop(void) {
    atomic_store(&fx.running, false);
    lws_cancel_service(fx.ctx);
    pthread_join(fx.thread, NULL);
    lws_context_destroy(fx.ctx);
}

static char *signed_event_for_kind(const char *sk, int64_t created_at,
                                   const char *content, char **id, int kind) {
    NostrEvent *ev = nostr_event_new();
    CHECK(ev);
    nostr_event_set_kind(ev, kind);
    nostr_event_set_created_at(ev, created_at);
    nostr_event_set_content(ev, content);
    CHECK(nostr_event_sign(ev, sk) == 0);
    *id = nostr_event_get_id(ev);
    char *json = nostr_event_serialize(ev);
    CHECK(*id && json);
    nostr_event_free(ev);
    return json;
}

static char *signed_event(const char *sk, int64_t created_at,
                          const char *content, char **id) {
    return signed_event_for_kind(sk, created_at, content, id, 1);
}

static void *receive_for(GoChannel *channel, uint64_t timeout_ms) {
    void *value = NULL;
    GoSelectCase c = { .op = GO_SELECT_RECEIVE, .chan = channel,
                       .recv_buf = &value };
    GoSelectResult result = go_select_timeout(&c, 1, timeout_ms);
    if (result.selected_case != 0)
        fprintf(stderr, "receive timeout: requests=%d bad_cursor=%d\n",
                atomic_load(&fx.req_count), atomic_load(&fx.bad_cursor));
    CHECK(result.selected_case == 0);
    CHECK(!go_channel_is_closed(channel));
    return value;
}

static void *receive(GoChannel *channel) {
    return receive_for(channel, 10000);
}

static void expect_event_for(GoChannel *channel, const char *id,
                             uint64_t timeout_ms) {
    NostrEvent *ev = receive_for(channel, timeout_ms);
    CHECK(ev);
    CHECK(ev->id && strcmp(ev->id, id) == 0);
    nostr_event_free(ev);
}

static void expect_event(GoChannel *channel, const char *id) {
    expect_event_for(channel, id, 10000);
}

static void run_case(FixtureMode mode, char *ids[4]) {
    bool overflow_case = mode == FIXTURE_SUB_OVERFLOW || mode == FIXTURE_RECV_OVERFLOW;
    GoChannel **gates[] = { &fx.reader_parked, &fx.reader_resume, &fx.socket_closed,
                           &fx.overflow_notice, &fx.replay_requested, &fx.replay_allowed };
    if (overflow_case) {
        for (size_t i = 0; i < sizeof(gates) / sizeof(*gates); i++) {
            *gates[i] = go_channel_create(1);
            CHECK(*gates[i]);
        }
    }
    fx.mode = mode;
    atomic_store(&fx.req_count, 0);
    atomic_store(&fx.bad_cursor, false);
    fixture_start();

    char url[64];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%d", fx.port);
    Error *err = NULL;
    NostrRelay *relay = nostr_relay_new(NULL, url, &err);
    CHECK(relay && !err);
    if (overflow_case)
        nostr_relay_set_state_callback_full(relay, overflow_state, NULL, NULL);
    if (mode == FIXTURE_RECV_OVERFLOW) nostr_relay_set_custom_handler(relay, park_reader);
    CHECK(nostr_relay_connect(relay, &err));
    CHECK(nostr_relay_wait_established(relay, 10000, &err));
    CHECK(!err);
    NostrFilters *filters = nostr_filters_new();
    NostrFilter *filter = nostr_filter_new();
    int kind = 1;
    nostr_filter_set_kinds(filter, &kind, 1);
    CHECK(nostr_filters_add(filters, filter));
    nostr_filter_free(filter);
    if (mode == FIXTURE_SUB_OVERFLOW) CHECK(setenv("NOSTR_SUB_EVENTS_CAP", "1", 1) == 0);
    NostrSubscription *sub = nostr_relay_prepare_subscription(relay, NULL, filters);
    if (mode == FIXTURE_SUB_OVERFLOW) unsetenv("NOSTR_SUB_EVENTS_CAP");
    CHECK(sub);
    GoChannel *ordered = NULL;
    if (mode == FIXTURE_SUB_OVERFLOW) {
        ordered = go_channel_create(1);
        CHECK(ordered && nostr_subscription_enable_ordered(sub, ordered));
        CHECK(sub->events->capacity == 1);
    }
    CHECK(nostr_subscription_fire(sub, &err));
    CHECK(!err);

    if (overflow_case) {
        if (mode == FIXTURE_RECV_OVERFLOW) {
            (void)receive(fx.reader_parked);
            (void)receive(sub->end_of_stored_events);
            /* The reader is in the custom callback, not borrowing the queue.
             * The fixture cannot send more until the explicit fill command. */
            NostrConnection *conn = relay->connection;
            nsync_mu_lock(&conn->priv->mutex);
            GoChannel *old = conn->recv_channel;
            CHECK(go_channel_get_depth(old) == 0);
            conn->recv_channel = go_channel_create(1);
            CHECK(conn->recv_channel);
            nsync_mu_unlock(&conn->priv->mutex);
            go_channel_free(old);
            GoChannel *answer = nostr_relay_write(relay, "[\"TEST-FILL\"]");
            CHECK(answer);
            nostr_relay_write_answer_release(answer);
            (void)receive(fx.socket_closed);
            CHECK(!nostr_relay_is_connected(relay));
            CHECK(go_channel_try_send(fx.reader_resume, NULL) == 0);
        }
        (void)receive(fx.overflow_notice);
        CHECK(!nostr_subscription_is_eosed(sub));
        (void)receive(fx.replay_requested);
        CHECK(go_channel_try_receive(sub->end_of_stored_events, NULL) != 0);
        CHECK(nostr_relay_get_queue_overflows(relay) == 1);
        NostrQueueMetrics metrics;
        nostr_subscription_get_queue_metrics(sub, &metrics);
        uint64_t sub_overflows = mode == FIXTURE_SUB_OVERFLOW ? 1 : 0;
        CHECK(metrics.events_dropped == sub_overflows);
        CHECK(nostr_subscription_get_queue_overflows(sub) == sub_overflows);
        if (ordered) {
            NostrOrderedDelivery out;
            CHECK(nostr_subscription_next_ordered(sub, &out) == NOSTR_ORDERED_EVENT);
            CHECK(out.generation == 0 && !strcmp(out.event->id, ids[0]));
            nostr_event_free(out.event);
            CHECK(nostr_subscription_next_ordered(sub, &out) == NOSTR_ORDERED_NONE);
            CHECK(go_channel_try_send(fx.replay_allowed, NULL) == 0);
            NostrOrderedKind kind;
            while ((kind = nostr_subscription_next_ordered(sub, &out)) == NOSTR_ORDERED_NONE)
                (void)receive(ordered);
            CHECK(kind == NOSTR_ORDERED_EVENT && !strcmp(out.event->id, ids[1]));
            CHECK(out.generation > 1 && out.live_since == 0);
            nostr_event_free(out.event);
            while ((kind = nostr_subscription_next_ordered(sub, &out)) == NOSTR_ORDERED_NONE)
                (void)receive(ordered);
            CHECK(kind == NOSTR_ORDERED_EOSE);
        } else {
            expect_event(sub->events, ids[0]);
            CHECK(go_channel_try_send(fx.replay_allowed, NULL) == 0);
            (void)receive(sub->end_of_stored_events);
            expect_event(sub->events, ids[1]);
        }
        CHECK(go_channel_get_depth(sub->events) == 0);
        CHECK(nostr_subscription_is_eosed(sub));
        CHECK(atomic_load(&fx.req_count) == 2);
        CHECK(nostr_relay_get_queue_overflows(relay) == 1);
    } else if (mode == FIXTURE_EOSE_PRESSURE) {
        /* Nine disconnects with no EOSE consumer must not strand the reader
         * at the ninth signal. The tenth REQ supplies this event barrier. */
        expect_event_for(sub->events, ids[2], 30000);
        CHECK(atomic_load(&fx.req_count) == 10);
        CHECK(go_channel_get_depth(sub->end_of_stored_events) == 8);
    } else if (mode == FIXTURE_HOSTILE) {
        expect_event(sub->events, ids[0]);
        (void)receive(sub->end_of_stored_events);
        for (size_t i = 0; i < fx.stream_count; i++)
            expect_event(sub->events, fx.stream_ids[i]);
        (void)receive(sub->end_of_stored_events);
        expect_event(sub->events, ids[0]); /* eviction permits redelivery */
        expect_event(sub->events, ids[1]); /* unseen same-second ID survives */
        expect_event(sub->events, ids[2]);
        nsync_mu_lock(&sub->priv->sub_mutex);
        CHECK(sub->priv->seen_events);
        CHECK(sub->priv->seen_events->count == SEEN_CURSOR_CAPACITY);
        CHECK(atomic_load(&sub->priv->last_seen_created_at) == 0);
        nsync_mu_unlock(&sub->priv->sub_mutex);
        CHECK(atomic_load(&fx.req_count) == 2);
        CHECK(!atomic_load(&fx.bad_cursor));
        void *extra = NULL;
        CHECK(go_channel_try_receive(sub->events, &extra) != 0);
    } else if (mode == FIXTURE_AHEAD) {
        expect_event(sub->events, ids[0]);
        expect_event(sub->events, ids[1]);
        (void)receive(sub->end_of_stored_events);
        (void)receive(sub->end_of_stored_events); /* both replays suppressed */
        expect_event(sub->events, ids[2]);
        expect_event(sub->events, ids[3]);
        CHECK(atomic_load(&fx.req_count) == 2);
        CHECK(!atomic_load(&fx.bad_cursor));
        void *extra = NULL;
        CHECK(go_channel_try_receive(sub->events, &extra) != 0);
    } else {
        expect_event(sub->events, ids[0]);
        (void)receive(sub->end_of_stored_events);
        if (mode == FIXTURE_NEWEST_FIRST) {
            expect_event(sub->events, ids[2]);
            expect_event(sub->events, ids[1]);
        } else {
            expect_event(sub->events, ids[1]);
        }
        (void)receive(sub->end_of_stored_events);
        if (mode == FIXTURE_ORDERED) expect_event(sub->events, ids[2]);
        else expect_event(sub->events, ids[3]);
        CHECK(atomic_load(&fx.req_count) == 2);
        CHECK(!atomic_load(&fx.bad_cursor));
        void *extra = NULL;
        CHECK(go_channel_try_receive(sub->events, &extra) != 0);
        CHECK(go_channel_try_receive(sub->end_of_stored_events, &extra) != 0);
    }

    nostr_subscription_unsubscribe(sub);
    nostr_subscription_free(sub);
    if (ordered) go_channel_unref(ordered);
    nostr_filters_free(filters);
    nostr_relay_close(relay, NULL);
    nostr_relay_free(relay);
    fixture_stop();
    if (overflow_case) {
        for (size_t i = 0; i < sizeof(gates) / sizeof(*gates); i++) {
            go_channel_free(*gates[i]);
            *gates[i] = NULL;
        }
    }
    printf("  [ok] reconnect case %d\n", (int)mode);
}

static void send_fixture_command(NostrRelay *relay, char *msg) {
    GoChannel *answer = nostr_relay_write(relay, msg);
    CHECK(answer);
    nostr_relay_write_answer_release(answer);
}

static int rx_is_paused(const void *arg) {
    return ((const NostrConnectionPrivate *)arg)->rx_paused;
}

static NostrOrderedKind await_ordered(NostrSubscription *sub, GoChannel *wake,
                                      NostrOrderedDelivery *out) {
    NostrOrderedKind kind;
    while ((kind = nostr_subscription_next_ordered(sub, out)) == NOSTR_ORDERED_NONE)
        (void)receive(wake);
    return kind;
}

static void run_backpressure_case(FixtureMode mode, bool cancel_while_paused) {
    fx.mode = mode;
    atomic_store(&fx.req_count, 0);
    fx.reader_parked = go_channel_create(1);
    fx.reader_resume = go_channel_create(1);
    fx.peer_progress = go_channel_create(1);
    CHECK(fx.reader_parked && fx.reader_resume && fx.peer_progress);
    fixture_start();
    char url[64];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%d", fx.port);
    Error *err = NULL;
    NostrRelay *relay = nostr_relay_new(NULL, url, &err);
    CHECK(relay && !err);
    if (mode == FIXTURE_RECV_BACKPRESSURE) nostr_relay_set_custom_handler(relay, park_reader);
    CHECK(nostr_relay_connect(relay, &err) && nostr_relay_wait_established(relay, 10000, &err));
    CHECK(!err);
    NostrRelay *peer = nostr_relay_new(NULL, url, &err);
    CHECK(peer && !err);
    nostr_relay_set_custom_handler(peer, peer_progress);
    CHECK(nostr_relay_connect(peer, &err) && nostr_relay_wait_established(peer, 10000, &err));
    CHECK(!err);

    NostrFilters *filters = nostr_filters_new();
    NostrFilter *filter = nostr_filter_new();
    int kind = 24133;
    nostr_filter_set_kinds(filter, &kind, 1);
    CHECK(nostr_filters_add(filters, filter));
    nostr_filter_free(filter);
    CHECK(setenv("NOSTR_SUB_EVENTS_CAP", mode == FIXTURE_SUB_BACKPRESSURE ? "1" : "32", 1) == 0);
    NostrSubscription *sub = nostr_relay_prepare_subscription(relay, NULL, filters);
    unsetenv("NOSTR_SUB_EVENTS_CAP");
    CHECK(sub);
    GoChannel *ordered = go_channel_create(1);
    CHECK(ordered && nostr_subscription_enable_ordered(sub, ordered));
    CHECK(nostr_subscription_fire(sub, &err) && !err);
    NostrOrderedDelivery out;
    CHECK(await_ordered(sub, ordered, &out) == NOSTR_ORDERED_EOSE);

    nsync_mu_lock(&relay->priv->mutex);
    NostrConnection *conn = relay->connection;
    CHECK(conn);
    conn->priv->relay_leases++;
    nsync_mu_unlock(&relay->priv->mutex);
    if (mode == FIXTURE_RECV_BACKPRESSURE) {
        /* The reader is parked outside read_message before the burst starts. */
        (void)receive(fx.reader_parked);
        nsync_mu_lock(&conn->priv->mutex);
        GoChannel *old = conn->recv_channel;
        CHECK(go_channel_get_depth(old) == 0);
        conn->recv_channel = go_channel_create(1);
        CHECK(conn->recv_channel);
        nsync_mu_unlock(&conn->priv->mutex);
        go_channel_free(old);
    }
    send_fixture_command(relay, "[\"TEST-FILL\"]");
    nsync_mu_lock(&conn->priv->mutex);
    CHECK(nsync_mu_wait_with_deadline(&conn->priv->mutex, rx_is_paused, conn->priv, NULL,
          nsync_time_add(nsync_time_now(), nsync_time_ms(10000)), NULL) == 0);
    CHECK(mode == FIXTURE_RECV_BACKPRESSURE ? conn->priv->rx_queue_blocked :
                                             conn->priv->rx_delivery_blocked);
    nsync_mu_unlock(&conn->priv->mutex);
    nsync_mu_lock(&relay->priv->mutex);
    if (--conn->priv->relay_leases == 0) nsync_cv_broadcast(&relay->priv->conn_leases_cv);
    nsync_mu_unlock(&relay->priv->mutex);

    /* While this WSI is paused, another connection on the same service
     * thread still makes round-trip progress. Only then let our reader drain. */
    send_fixture_command(peer, "[\"TEST-PEER\"]");
    (void)receive(fx.peer_progress);
    if (cancel_while_paused) {
        int open = nostr_connection_unreleased_count();
        GoChannel *answers[8];
        for (size_t i = 0; i < sizeof(answers) / sizeof(*answers); i++) {
            answers[i] = nostr_relay_write(relay, "[\"CLOSE\",\"unused\"]");
            CHECK(answers[i]);
        }
        /* Do not drain the subscription. Close must cancel the wait and
         * dispose of the retained EVENT, not wait for another pool turn. */
        CHECK(nostr_relay_close(relay, &err) && !err);
        CHECK(nostr_connection_unreleased_count() == open - 1);
        CHECK(go_channel_get_depth(relay->priv->write_queue) == 0);
        CHECK(nostr_relay_get_queue_overflows(relay) == 0);
        CHECK(go_channel_get_depth(sub->events) == 1); /* only the accepted EVENT */
        for (size_t i = 0; i < sizeof(answers) / sizeof(*answers); i++) {
            void *answer = NULL;
            GoSelectCase c = { .op = GO_SELECT_RECEIVE, .chan = answers[i], .recv_buf = &answer };
            GoSelectResult res = go_select_timeout(&c, 1, 10000);
            CHECK(res.selected_case == 0 && res.ok);
            if (answer) free_error(answer);
            nostr_relay_write_answer_release(answers[i]);
        }
        goto cleanup;
    }
    if (mode == FIXTURE_RECV_BACKPRESSURE)
        CHECK(go_channel_try_send(fx.reader_resume, NULL) == 0);
    for (size_t i = 0; i < fx.stream_count; i++) {
        CHECK(await_ordered(sub, ordered, &out) == NOSTR_ORDERED_EVENT);
        CHECK(out.event->kind == 24133 && !strcmp(out.event->id, fx.stream_ids[i]));
        CHECK(out.generation == 1 && out.live_since > 0);
        nostr_event_free(out.event);
    }
    CHECK(await_ordered(sub, ordered, &out) == NOSTR_ORDERED_CLOSED);
    CHECK(out.reason && !strcmp(out.reason, "test-complete"));
    free(out.reason);
    CHECK(nostr_relay_get_queue_overflows(relay) == 0);
    CHECK(nostr_subscription_get_queue_overflows(sub) == 0);
    CHECK(atomic_load(&fx.req_count) == 1);

cleanup:
    nostr_subscription_free(sub);
    go_channel_unref(ordered);
    nostr_filters_free(filters);
    nostr_relay_close(peer, NULL);
    nostr_relay_free(peer);
    if (!cancel_while_paused) nostr_relay_close(relay, NULL);
    nostr_relay_free(relay);
    fixture_stop();
    go_channel_free(fx.reader_parked);
    go_channel_free(fx.reader_resume);
    go_channel_free(fx.peer_progress);
    printf("  [ok] ephemeral backpressure case %d%s\n", (int)mode,
           cancel_while_paused ? " (close while paused)" : "");
}

int main(int argc, char **argv) {
    unsetenv("NOSTR_TEST_MODE");
    fx.created_at = 1700000000;
    char *sk = nostr_key_generate_private();
    CHECK(sk);
    if (argc == 2 && strcmp(argv[1], "backpressure") == 0) {
        char *messages[12], *ephemeral_ids[12];
        fx.stream_events = messages;
        fx.stream_ids = ephemeral_ids;
        fx.stream_count = sizeof(messages) / sizeof(*messages);
        for (size_t i = 0; i < fx.stream_count; i++) {
            char content[32];
            snprintf(content, sizeof(content), "ephemeral-%zu", i);
            messages[i] = signed_event_for_kind(sk, time(NULL), content, &ephemeral_ids[i], 24133);
        }
        run_backpressure_case(FIXTURE_RECV_BACKPRESSURE, false);
        run_backpressure_case(FIXTURE_SUB_BACKPRESSURE, false);
        run_backpressure_case(FIXTURE_SUB_BACKPRESSURE, true);
        for (size_t i = 0; i < fx.stream_count; i++) { free(messages[i]); free(ephemeral_ids[i]); }
        free(sk);
        return 0;
    }
    char *ids[4];
    fx.events[0] = signed_event(sk, fx.created_at, "first", &ids[0]);
    fx.events[1] = signed_event(sk, fx.created_at, "second", &ids[1]);
    fx.events[2] = signed_event(sk, fx.created_at + 1, "next second", &ids[2]);
    fx.events[3] = signed_event(sk, fx.created_at + 2, "live barrier", &ids[3]);
    CHECK(strcmp(ids[0], ids[1]) != 0);

    if (argc == 2 && strcmp(argv[1], "overflow") == 0) {
        run_case(FIXTURE_RECV_OVERFLOW, ids);
        free(ids[1]);
        free(fx.events[1]);
        fx.events[1] = signed_event(sk, fx.created_at - NOSTR_REFIRE_OVERLAP_SECONDS - 1,
                                    "older live event", &ids[1]);
        run_case(FIXTURE_SUB_OVERFLOW, ids);
        for (int i = 0; i < 4; i++) { free(ids[i]); free(fx.events[i]); }
        free(sk);
        return 0;
    }

    run_case(FIXTURE_ORDERED, ids);
    run_case(FIXTURE_NEWEST_FIRST, ids);
    run_case(FIXTURE_EOSE_PRESSURE, ids);

    for (int i = 0; i < 4; i++) { free(ids[i]); free(fx.events[i]); }

    /* A hostile relay pins a future second and streams more distinct, valid
     * signed IDs than the cache can retain. The stream and replay order are
     * fixed; no sleeps or external relay are involved. */
    fx.created_at = 2000000000;
    fx.events[0] = signed_event(sk, fx.created_at, "future first", &ids[0]);
    fx.events[1] = signed_event(sk, fx.created_at, "future unseen", &ids[1]);
    fx.events[2] = signed_event(sk, fx.created_at + 1, "future barrier", &ids[2]);
    fx.events[3] = signed_event(sk, fx.created_at + 2, "unused", &ids[3]);
    fx.stream_count = SEEN_CURSOR_CAPACITY + 64;
    fx.stream_events = calloc(fx.stream_count, sizeof(*fx.stream_events));
    fx.stream_ids = calloc(fx.stream_count, sizeof(*fx.stream_ids));
    CHECK(fx.stream_events && fx.stream_ids);
    for (size_t i = 0; i < fx.stream_count; i++) {
        char content[32];
        snprintf(content, sizeof(content), "future-%zu", i);
        fx.stream_events[i] = signed_event(sk, fx.created_at, content,
                                           &fx.stream_ids[i]);
    }
    run_case(FIXTURE_HOSTILE, ids);
    for (size_t i = 0; i < fx.stream_count; i++) {
        free(fx.stream_ids[i]);
        free(fx.stream_events[i]);
    }
    free(fx.stream_ids);
    free(fx.stream_events);
    for (int i = 0; i < 4; i++) { free(ids[i]); free(fx.events[i]); }

    /* One client's clock runs an hour ahead, another's five seconds behind. */
    fx.created_at = (int64_t)time(NULL) - 1;
    fx.events[0] = signed_event(sk, fx.created_at, "on time", &ids[0]);
    fx.events[1] = signed_event(sk, fx.created_at + 3600, "ahead", &ids[1]);
    fx.events[2] = signed_event(sk, fx.created_at - 5, "behind", &ids[2]);
    fx.events[3] = signed_event(sk, fx.created_at + 1, "live barrier", &ids[3]);
    run_case(FIXTURE_AHEAD, ids);
    for (int i = 0; i < 4; i++) { free(ids[i]); free(fx.events[i]); }
    free(sk);
    puts("test_reconnect_same_second: OK");
    return 0;
}
