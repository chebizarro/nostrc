#include "door.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CLIENT_SUB "nip46"

typedef struct Client Client;
typedef struct Call {
    struct Call *next;
    Client *client;
    uint64_t id, generation, offered;
    const char *address, *request;
    char author[65];
    uint16_t port;
    size_t len;
    int64_t deadline;
    const NostrNip46CancelHandle *run_cancel;
    NostrNip46CancelHandle *cancel;
    NostrNip46ResponseConsumer consume;
    void *data;
    bool sent, consuming, done;
    NostrNip46RpcError result;
} Call;

struct Client {
    fips_node *node;
    DoorDial dial;
    void *dial_data;
    DoorWake wake, interrupt_upgrade;
    pthread_mutex_t mu;
    pthread_cond_t changed;
    pthread_t worker;
    Call *calls;
    uint64_t generation, closed_generation, serial, dialing;
    bool quit;
};

static void complete(Client *c, Call *call, NostrNip46RpcError rc)
{
    if (call->done) return;
    call->result = rc;
    call->done = true;
    pthread_cond_broadcast(&c->changed);
}

static NostrNip46RpcError call_state(const Call *call, int64_t now)
{
    if (nostr_nip46_cancel_handle_is_cancelled(call->run_cancel))
        return NOSTR_NIP46_RPC_ERR_TRANSPORT;
    if (now >= call->deadline || nostr_nip46_cancel_handle_is_cancelled(call->cancel))
        return NOSTR_NIP46_RPC_ERR_TIMEOUT;
    return NOSTR_NIP46_RPC_OK;
}

/* Worker only. Do not retain Call pointers across an unlock except while
 * invoking their consumer; the caller waits for consuming to clear. */
static void offer(Client *c, uint64_t generation, uint64_t frame_id, const void *bytes, size_t len)
{
    json_t *msg = door_parse(bytes, len);
    const char *verb = door_string(json_array_get(msg, 0));
    const char *sub = door_string(json_array_get(msg, 1));
    json_t *ev = json_array_get(msg, 2);
    char *event = verb && !strcmp(verb, "EVENT") && sub && !strcmp(sub, CLIENT_SUB) &&
        json_array_size(msg) == 3 && json_is_object(ev) ? json_dumps(ev, JSON_COMPACT) : NULL;
    json_decref(msg);
    if (!event) return;
    size_t event_len = strlen(event);
    pthread_mutex_lock(&c->mu);
    for (;;) {
        Call *call = c->calls;
        while (call && (call->done || !call->sent || call->generation != generation ||
               call->offered == frame_id || call_state(call, door_now()))) call = call->next;
        if (!call || generation != c->generation) break;
        call->offered = frame_id;
        call->consuming = true;
        pthread_mutex_unlock(&c->mu);
        int taken = call->consume(call->data, event, event_len);
        pthread_mutex_lock(&c->mu);
        call->consuming = false;
        pthread_cond_broadcast(&c->changed);
        if (taken) {
            complete(c, call, call_state(call, door_now()));
            break;
        }
    }
    pthread_mutex_unlock(&c->mu);
    free(event);
}

static void fail_generation(Client *c, uint64_t generation)
{
    for (Call *p = c->calls; p; p = p->next) {
        if (p->generation != generation || p->done) continue;
        NostrNip46RpcError state = call_state(p, door_now());
        complete(c, p, state ? state : NOSTR_NIP46_RPC_ERR_TRANSPORT);
    }
}

/* Runs with mu held, then releases it for the uncancellable bounded dial and
 * cancellable HTTP upgrade. Returns with mu held. No borrowed call survives. */
static int open_door(Client *c, const Call *first, Nip46Ws **ws, int *fd, DoorFrame *req,
    bool *abandoned)
{
    char address[FIPS_NPUB_MAX], host[FIPS_NPUB_MAX + 16], author[65];
    snprintf(address, sizeof address, "%s", first->address);
    memcpy(author, first->author, sizeof author);
    uint16_t port = first->port;
    uint64_t id = first->id, gen = first->generation;
    int64_t deadline = first->deadline, remaining = deadline - door_now();
    if (remaining <= 0) { *abandoned = true; return ETIMEDOUT; }
    door_wake_drain(&c->interrupt_upgrade);
    c->dialing = id;
    pthread_mutex_unlock(&c->mu);
    unsigned bound = (unsigned)(remaining < 2000 ? remaining : 2000);
    int rc = c->dial ? c->dial(c->dial_data, c->node, address, port, bound, fd) :
        fips_stream_connect(c->node, address, port, bound, fd);
    pthread_mutex_lock(&c->mu);
    const Call *live = c->calls;
    while (live && live->id != id) live = live->next;
    *abandoned = gen == c->generation && (!live || live->done || call_state(live, door_now()));
    if (!rc && (*abandoned || gen != c->generation)) rc = ECANCELED;
    pthread_mutex_unlock(&c->mu);
    if (!rc) rc = door_set_nonblocking(*fd);
    if (!rc) rc = nip46_ws_new(ws, *fd, c->interrupt_upgrade.rd, NIP46_WS_CLIENT, NIP46_WS_SERVER_SEND_MAX);
    snprintf(host, sizeof host, "%s.fips:%u", address, (unsigned)port);
    if (!rc) rc = nip46_ws_upgrade(*ws, host, door_until(deadline));
    pthread_mutex_lock(&c->mu);
    c->dialing = 0;
    live = c->calls;
    while (live && live->id != id) live = live->next;
    *abandoned = gen == c->generation && (!live || live->done || call_state(live, door_now()));
    if (!rc && (*abandoned || gen != c->generation)) rc = ECANCELED;
    if (!rc) rc = door_text(req, *ws, json_pack("[s,s,{s:[i],s:[s],s:I}]", "REQ", CLIENT_SUB,
        "kinds", 24133, "#p", author, "since", (json_int_t)time(NULL) - 10), deadline);
    return rc;
}

static void *client_worker(void *arg)
{
    Client *c = arg;
    Nip46Ws *ws = NULL;
    int fd = -1;
    DoorFrame tx = {0}, pong = {0};
    uint64_t generation = 0, sending = 0, frame_id = 0;
    bool closing = false;
    for (;;) {
        bool abandoned_open = false;
        pthread_mutex_lock(&c->mu);
        door_wake_drain(&c->wake);
        if (c->quit) { pthread_mutex_unlock(&c->mu); break; }
        if (fd >= 0 && generation != c->generation) goto lost;
        if (fd < 0 && c->closed_generation != c->generation) {
            c->closed_generation = c->generation;
            pthread_cond_broadcast(&c->changed);
        }
        Call *queued = NULL;
        int64_t next = INT64_MAX, now = door_now();
        bool sending_live = false;
        for (Call *p = c->calls; p; p = p->next) {
            if (p->done) continue;
            NostrNip46RpcError state = call_state(p, now);
            if (state || p->generation != c->generation) {
                complete(c, p, state ? state : NOSTR_NIP46_RPC_ERR_TRANSPORT);
                continue;
            }
            if (p->deadline < next) next = p->deadline;
            if (p->id == sending) sending_live = true;
            if (!p->sent && (!queued || p->id < queued->id)) queued = p;
        }
        if (sending && !sending_live) {
            if (tx.off) goto lost; /* A partial frame cannot be abandoned. */
            door_frame_clear(&tx);
            sending = 0;
        }
        if (!ws && queued) {
            generation = queued->generation;
            if (open_door(c, queued, &ws, &fd, &tx, &abandoned_open)) goto lost;
            pthread_mutex_unlock(&c->mu);
            continue;
        }
        if (ws && !tx.bytes && pong.bytes) {
            tx = pong;
            pong = (DoorFrame){0};
        }
        if (ws && !tx.bytes && queued && !closing) {
            size_t n = queued->len + 10;
            char *msg = malloc(n);
            if (!msg) { complete(c, queued, NOSTR_NIP46_RPC_ERR_TRANSPORT); }
            else {
                memcpy(msg, "[\"EVENT\",", 9);
                memcpy(msg + 9, queued->request, queued->len);
                msg[n - 1] = ']';
                int rc = door_frame(&tx, ws, NIP46_WS_TEXT, msg, n, queued->deadline);
                free(msg);
                if (rc) complete(c, queued, NOSTR_NIP46_RPC_ERR_PROTOCOL);
                else sending = queued->id;
            }
        }
        if (tx.bytes && tx.deadline < next) next = tx.deadline;
        if (tx.bytes && now >= tx.deadline) goto lost;
        if (closing && !tx.bytes && !pong.bytes) goto lost;
        struct pollfd p[] = {{fd, (!pong.bytes && !closing ? POLLIN : 0) | (tx.bytes ? POLLOUT : 0), 0},
                             {c->wake.rd, POLLIN, 0}};
        pthread_mutex_unlock(&c->mu);
        int ready = poll(p, 2, door_wait_ms(door_now(), next));
        if (!ready || (ready < 0 && errno == EINTR) || p[1].revents) continue;
        pthread_mutex_lock(&c->mu);
        if (ready < 0 || generation != c->generation || c->quit) goto lost;
        if (p[0].revents & POLLOUT) {
            Call *p = c->calls;
            while (p && p->id != sending) p = p->next;
            if (sending && (!p || p->done || call_state(p, door_now()))) {
                pthread_mutex_unlock(&c->mu);
                continue;
            }
            int rc = door_now() >= tx.deadline ? ETIMEDOUT :
                nip46_ws_try_send(ws, tx.bytes, tx.len, &tx.off);
            if (rc && rc != EAGAIN) goto lost;
            if (!rc) {
                if (p) p->sent = true;
                sending = 0;
                door_frame_clear(&tx);
            }
        }
        pthread_mutex_unlock(&c->mu);
        if (p[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
            if (pong.bytes || closing) { pthread_mutex_lock(&c->mu); goto lost; }
            Nip46WsEvent event;
            const uint8_t *bytes;
            size_t len;
            int rc = nip46_ws_try_recv(ws, &event, &bytes, &len);
            if (!rc && event == NIP46_WS_TEXT) offer(c, generation, ++frame_id, bytes, len);
            if (!rc && (event == NIP46_WS_PING || event == NIP46_WS_CLOSE)) {
                closing = event == NIP46_WS_CLOSE;
                rc = door_frame(&pong, ws, closing ? NIP46_WS_CLOSE : NIP46_WS_PONG,
                    bytes, len, door_now() + DOOR_WRITE_MS);
            }
            if (rc && rc != EAGAIN) { pthread_mutex_lock(&c->mu); goto lost; }
        }
        continue;
lost:
        nip46_ws_free(ws); ws = NULL;
        if (fd >= 0) close(fd);
        fd = -1;
        sending = 0;
        closing = false;
        door_frame_clear(&tx);
        door_frame_clear(&pong);
        /* An opener whose own call was cancelled/expired sent no RPC.
         * Unrelated live calls can still dial without retrying a request. */
        if (!abandoned_open) fail_generation(c, generation);
        pthread_mutex_unlock(&c->mu);
    }
    nip46_ws_free(ws);
    if (fd >= 0) close(fd);
    door_frame_clear(&tx);
    door_frame_clear(&pong);
    return NULL;
}

static void cancelled(void *arg)
{
    Call *call = arg;
    Client *c = call->client;
    pthread_mutex_lock(&c->mu);
    if (c->dialing == call->id) door_wake_signal(&c->interrupt_upgrade);
    door_wake_signal(&c->wake);
    pthread_cond_broadcast(&c->changed);
    pthread_mutex_unlock(&c->mu);
}

static NostrNip46RpcError exchange(void *ctx, const char *address, uint16_t port,
    const char *request, size_t len, int64_t deadline, NostrNip46CancelHandle *cancel,
    const NostrNip46CancelHandle *run, NostrNip46ResponseConsumer consume, void *data)
{
    if (len > NIP46_WS_CLIENT_SEND_MAX - 10) return NOSTR_NIP46_RPC_ERR_PROTOCOL;
    Call call = {.client = ctx, .address = address, .port = port, .request = request,
        .len = len, .deadline = deadline, .cancel = cancel, .run_cancel = run,
        .consume = consume, .data = data};
    json_t *event = door_parse(request, len);
    const char *author = door_string(json_object_get(event, "pubkey"));
    if (door_hex(author, 64)) memcpy(call.author, author, sizeof call.author);
    json_decref(event);
    if (!call.author[0]) return NOSTR_NIP46_RPC_ERR_PROTOCOL;
    Client *c = ctx;
    pthread_mutex_lock(&c->mu);
    call.id = ++c->serial;
    call.generation = c->generation;
    pthread_mutex_unlock(&c->mu);
    if (nostr_nip46_cancel_handle_set_wake(cancel, cancelled, &call)) {
        NostrNip46RpcError state = call_state(&call, door_now());
        return state ? state : NOSTR_NIP46_RPC_ERR_PROTOCOL;
    }
    pthread_mutex_lock(&c->mu);
    call.next = c->calls;
    c->calls = &call;
    door_wake_signal(&c->wake);
    while (!call.done || call.consuming) {
        int64_t left = deadline - door_now();
        NostrNip46RpcError state = call_state(&call, door_now());
        if (state && !call.consuming) {
            complete(c, &call, state);
            if (c->dialing == call.id) door_wake_signal(&c->interrupt_upgrade);
            door_wake_signal(&c->wake);
            break;
        }
        if (left <= 0 || call.consuming) pthread_cond_wait(&c->changed, &c->mu);
#ifdef __APPLE__
        else pthread_cond_timedwait_relative_np(&c->changed, &c->mu, &(struct timespec){
            (time_t)(left / 1000), (long)(left % 1000) * 1000000});
#else
        else pthread_cond_timedwait(&c->changed, &c->mu, &(struct timespec){
            (time_t)(deadline / 1000), (long)(deadline % 1000) * 1000000});
#endif
    }
    Call **link = &c->calls;
    while (*link != &call) link = &(*link)->next;
    *link = call.next;
    pthread_mutex_unlock(&c->mu);
    nostr_nip46_cancel_handle_clear_wake(cancel);
    return call.result;
}

static void stop_client(void *ctx)
{
    Client *c = ctx;
    pthread_mutex_lock(&c->mu);
    uint64_t fence = ++c->generation;
    door_wake_signal(&c->interrupt_upgrade);
    door_wake_signal(&c->wake);
    pthread_cond_broadcast(&c->changed);
    /* Wait for the I/O owner, not callers. This includes at most the
     * bounded libfipsnode dial, whose API has no cancellation handle. */
    while (c->closed_generation < fence) pthread_cond_wait(&c->changed, &c->mu);
    pthread_mutex_unlock(&c->mu);
}

static void destroy_client(void *ctx)
{
    Client *c = ctx;
    pthread_mutex_lock(&c->mu);
    c->quit = true;
    door_wake_signal(&c->interrupt_upgrade);
    door_wake_signal(&c->wake);
    pthread_mutex_unlock(&c->mu);
    pthread_join(c->worker, NULL);
    door_wake_close(&c->interrupt_upgrade);
    door_wake_close(&c->wake);
    pthread_cond_destroy(&c->changed);
    pthread_mutex_destroy(&c->mu);
    free(c);
}

int door_client_attach(NostrNip46Session *session, fips_node *node, DoorDial dial, void *data)
{
    if (!session || !node) return EINVAL;
    if (fips_node_abi_version() < 6) return ENOTSUP;
    Client *c = calloc(1, sizeof *c);
    if (!c) return ENOMEM;
    c->node = node;
    c->dial = dial;
    c->dial_data = data;
    c->generation = 1;
    c->wake = c->interrupt_upgrade = (DoorWake){-1, -1};
    int rc = pthread_mutex_init(&c->mu, NULL);
    if (rc) goto alloc;
    pthread_condattr_t attr;
    rc = pthread_condattr_init(&attr);
    if (rc) goto mutex;
#ifndef __APPLE__
    rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
    if (!rc) rc = pthread_cond_init(&c->changed, &attr);
    pthread_condattr_destroy(&attr);
    if (rc) goto mutex;
    if (!(rc = door_wake_open(&c->wake))) rc = door_wake_open(&c->interrupt_upgrade);
    if (!rc) rc = pthread_create(&c->worker, NULL, client_worker, c);
    if (!rc) {
        const NostrNip46ClientExchangeOps ops = {exchange, stop_client, destroy_client};
        if (!nostr_nip46_client_set_exchange(session, &ops, c)) return 0;
        destroy_client(c);
        return EINVAL;
    }
    door_wake_close(&c->interrupt_upgrade);
    door_wake_close(&c->wake);
    pthread_cond_destroy(&c->changed);
mutex:
    pthread_mutex_destroy(&c->mu);
alloc:
    free(c);
    return rc;
}

int nostr_nip46_fips_client_attach(NostrNip46Session *session, fips_node *node)
{
    return door_client_attach(session, node, NULL, NULL);
}
