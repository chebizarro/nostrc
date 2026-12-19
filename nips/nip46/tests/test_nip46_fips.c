#ifdef NDEBUG
#undef NDEBUG
#endif
#include "door.h"
#include <nostr-event.h>
#include <nostr-keys.h>
#include <nostr-tag.h>
#include <nostr/nip19/nip19.h>
#include <nostr/nip44/nip44.h>
#include <nostr/nip46/nip46_bunker.h>
#include <nostr/nip46/nip46_msg.h>

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <ftw.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define WAIT 5000
static int64_t fixture_wall;
static const char client_sk[] = "1111111111111111111111111111111111111111111111111111111111111111";
static const char signer_sk[] = "2222222222222222222222222222222222222222222222222222222222222222";
static const char other_sk[] = "3333333333333333333333333333333333333333333333333333333333333333";
static char *author, *signer, *other, *server_npub, *client_npub;
static const char *who;

#define OK(call) do { int rc_ = (call); if (rc_) { \
    fprintf(stderr, "%s:%d: %s: %d\n", who, __LINE__, #call, rc_); abort(); } } while (0)

static void io(int fd, void *buffer, size_t n, bool writing)
{
    int64_t deadline = door_now() + WAIT;
    char *p = buffer;
    while (n) {
        struct pollfd pollfd = {fd, writing ? POLLOUT : POLLIN, 0};
        int rc = poll(&pollfd, 1, door_wait_ms(door_now(), deadline));
        if (rc < 0 && errno == EINTR) continue;
        assert(rc == 1);
        ssize_t got = writing ? write(fd, p, n) : read(fd, p, n);
        if (got < 0 && errno == EINTR) continue;
        assert(got > 0);
        n -= (size_t)got;
        p += got;
    }
}

static void byte(int fd, char c) { io(fd, &c, 1, true); }
static char take(int fd) { char c; io(fd, &c, 1, false); return c; }
static void expect_byte(int fd, char want)
{
    char got = take(fd);
    if (got != want) { fprintf(stderr, "%s: pipe expected %c got %c\n", who, want, got); abort(); }
}

static void hex(const char *str, uint8_t bytes[32])
{
    for (unsigned i = 0; i < 32; ++i) {
        unsigned value;
        assert(sscanf(str + i * 2, "%2x", &value) == 1);
        bytes[i] = (uint8_t)value;
    }
}

static char *npub(const char *secret)
{
    char *pub = nostr_key_get_public(secret), *encoded = NULL;
    uint8_t bytes[32];
    hex(pub, bytes);
    OK(nostr_nip19_encode_npub(bytes, &encoded));
    free(pub);
    return encoded;
}

static int reserve_udp(uint16_t *port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    OK(bind(fd, (struct sockaddr *)&addr, sizeof addr));
    socklen_t len = sizeof addr;
    OK(getsockname(fd, (struct sockaddr *)&addr, &len));
    *port = ntohs(addr.sin_port);
    return fd;
}

static fips_node *start_node(uint16_t port, uint16_t peer_port, const char *peer,
    const char *state, const char *sk)
{
    char yaml[512];
    snprintf(yaml, sizeof yaml,
        "transports: {udp: {bind_addr: '127.0.0.1:%u'}}\n"
        "peers: [{npub: '%s', addresses: [{transport: udp, addr: '127.0.0.1:%u'}]}]\n",
        (unsigned)port, peer, (unsigned)peer_port);
    fips_node_config *cfg = NULL;
    OK(fips_node_config_new(&cfg));
    assert(cfg);
    uint8_t bytes[32];
    hex(sk, bytes);
    OK(fips_node_config_set_yaml(cfg, yaml, strlen(yaml)));
    OK(fips_node_config_set_secret_key(cfg, bytes));
    OK(fips_node_config_set_state_dir(cfg, state));
    fips_node *node = NULL;
    char error[256] = {0};
    int rc = fips_node_create(cfg, &node, error, sizeof error);
    if (rc) { fprintf(stderr, "fixture node: %s\n", error); abort(); }
    fips_node_config_free(cfg);
    OK(fips_node_start(node));
    return node;
}

static void wait_route(fips_node *node, const char *peer)
{
    int64_t until = door_now() + 10000;
    int fd;
    OK(fips_node_event_fd(node, &fd));
    for (;;) {
        fips_event event;
        while (!fips_node_next_event(node, &event)) {}
        fips_peer_status status;
        OK(fips_node_peer_status(node, peer, &status));
        if (status.route_usable) return;
        struct pollfd p = {fd, POLLIN, 0};
        int n = poll(&p, 1, door_wait_ms(door_now(), until));
        if (n < 0 && errno == EINTR) continue;
        assert(n == 1);
    }
}

static char *event(const char *sk, const char *recipient, int kind, const char *content, int64_t stamp)
{
    NostrEvent *ev = nostr_event_new();
    assert(ev);
    nostr_event_set_content(ev, content);
    nostr_event_set_kind(ev, kind);
    nostr_event_set_created_at(ev, stamp);
    nostr_event_set_tags(ev, nostr_tags_new(1, nostr_tag_new("p", recipient, NULL)));
    OK(nostr_event_sign(ev, sk));
    char *json = nostr_event_serialize_compact(ev);
    nostr_event_free(ev);
    assert(json);
    return json;
}

typedef struct { int fd; Nip46Ws *ws; } Socket;
static struct timespec deadline(void) { return door_until(door_now() + WAIT); }

static Socket upgrade(int fd, Nip46WsRole role, const char *host)
{
    Socket s = {.fd = fd};
    OK(door_set_nonblocking(fd));
    OK(nip46_ws_new(&s.ws, fd, -1, role, DOOR_INBOUND));
    OK(nip46_ws_upgrade(s.ws, host, deadline()));
    return s;
}

static Socket dial(fips_node *node, uint16_t port)
{
    int fd;
    OK(fips_stream_connect(node, server_npub, port, WAIT, &fd));
    return upgrade(fd, NIP46_WS_CLIENT, "fixture.fips:4846");
}

static void close_socket(Socket *s)
{
    nip46_ws_free(s->ws);
    close(s->fd);
    *s = (Socket){.fd = -1};
}

static void send_text(Socket *s, const char *text)
{
    OK(nip46_ws_send_text(s->ws, text, strlen(text), deadline()));
}

static void send_event(Socket *s, const char *cmd, const char *json)
{
    size_t n = strlen(cmd) + strlen(json) + 7;
    char *frame = malloc(n);
    assert(frame);
    snprintf(frame, n, "[\"%s\",%s]", cmd, json);
    send_text(s, frame);
    free(frame);
}

static char *read_text(Socket *s)
{
    Nip46WsEvent op;
    const uint8_t *p;
    size_t n;
    do { OK(nip46_ws_recv(s->ws, &op, &p, &n, deadline())); } while (op == NIP46_WS_PONG);
    assert(op == NIP46_WS_TEXT);
    return strndup((const char *)p, n);
}

static void expect(Socket *s, const char *text)
{
    char *actual = read_text(s);
    if (strcmp(actual, text)) {
        fprintf(stderr, "%s: expected %.250s\n%s: received %.250s\n", who, text, who, actual);
        abort();
    }
    free(actual);
}

static void expect_ok(Socket *s, const char *json, const char *reason)
{
    json_t *ev = door_parse(json, strlen(json));
    const char *id = door_string(json_object_get(ev, "id"));
    char wanted[256];
    snprintf(wanted, sizeof wanted, "[\"OK\",\"%s\",%s,\"%s\"]", id,
        reason ? "false" : "true", reason ? reason : "");
    expect(s, wanted);
    json_decref(ev);
}

static void req(Socket *s, const char *sub, const char *client)
{
    char buf[256];
    snprintf(buf, sizeof buf, "[\"REQ\",\"%s\",{\"kinds\":[24133],\"#p\":[\"%s\"],\"since\":%lld}]",
        sub, client, (long long)fixture_wall - 10);
    send_text(s, buf);
    snprintf(buf, sizeof buf, "[\"EOSE\",\"%s\"]", sub);
    expect(s, buf);
}

static void remote_close(Socket *s)
{
    Nip46WsEvent op;
    const uint8_t *p;
    size_t n;
    int rc = nip46_ws_recv(s->ws, &op, &p, &n, deadline());
    assert(rc == ECONNRESET || (rc == 0 && op == NIP46_WS_CLOSE));
    if (!rc) {
        struct pollfd fd = {s->fd, POLLIN, 0};
        assert(poll(&fd, 1, WAIT) == 1);
        char eof;
        assert(read(s->fd, &eof, 1) == 0);
    }
    close_socket(s);
}

static void close_nicely(Socket *s)
{
    OK(nip46_ws_send_close(s->ws, 1000, NULL, 0, deadline()));
    remote_close(s);
}

typedef struct { int fd; char failure; } Receipt;

typedef struct {
    NostrNip46Session *bunker;
    NostrNip46FipsListener *door;
    pthread_mutex_t mu;
    NostrNip46ReplySink *saved[80];
    Receipt receipts[80];
    unsigned nsaved, next;
    NostrNip46ReplySink *deferred[16];
    unsigned ndeferred;
    int notify_fd;
    atomic_int_fast64_t clock;
    atomic_int mode;
} Host;

static int64_t fake_now(void *p) { return atomic_load(&((Host *)p)->clock); }
static time_t test_wall(void *p) { (void)p; return fixture_wall; }
static void notify(int accepted, void *p) { byte(((Host *)p)->notify_fd, accepted ? 'Y' : 'N'); }
static void ordered_notify(int accepted, void *p)
{
    Receipt *receipt = p;
    byte(receipt->fd, accepted ? 'Y' : receipt->failure);
}

static NostrNip46FipsAdmission ingress(const char *json, size_t len, const char *peer,
    NostrNip46ReplySink *sink, void *data)
{
    Host *h = data;
    assert(!strcmp(peer, client_npub));
    assert(!strcmp(peer, nostr_nip46_fips_reply_peer(sink)));
    NostrEvent *ev = NULL;
    assert(nostr_nip46_event_verify(json, len, &ev) == NOSTR_NIP46_EVENT_VERIFIED);
    bool ours = nostr_nip46_event_matches_recipient(ev, signer);
    const char *content = nostr_event_get_content(ev);
    NostrNip46FipsAdmission result = NOSTR_NIP46_FIPS_NOT_FOR_US;
    if (ours && !strncmp(content, "deferred:", 9)) {
        if (!strcmp(content, "deferred:early"))
            nostr_nip46_fips_classify(sink, NOSTR_NIP46_FIPS_ADMITTED_PAIRED);
        OK(pthread_mutex_lock(&h->mu));
        assert(h->ndeferred < sizeof h->deferred / sizeof h->deferred[0]);
        h->deferred[h->ndeferred++] = nostr_nip46_reply_sink_ref(sink);
        OK(pthread_mutex_unlock(&h->mu));
        byte(h->notify_fd, 'D');
        result = NOSTR_NIP46_FIPS_ADMITTED_DEFERRED;
    } else if (ours && (!strncmp(content, "hold:", 5) || !strncmp(content, "pending:", 8))) {
        OK(pthread_mutex_lock(&h->mu));
        assert(h->nsaved < sizeof h->saved / sizeof h->saved[0]);
        h->saved[h->nsaved++] = nostr_nip46_reply_sink_ref(sink);
        OK(pthread_mutex_unlock(&h->mu));
        byte(h->notify_fd, 'H');
        result = content[0] == 'h' ? NOSTR_NIP46_FIPS_ADMITTED_PAIRED : NOSTR_NIP46_FIPS_ADMITTED_UNPAIRED;
    } else if (ours && !strncmp(content, "reply-only:", 11)) {
        OK(nostr_nip46_reply_sink_deliver(sink,
            event(signer_sk, nostr_event_get_pubkey(ev), 24133, content, fixture_wall - 40),
            NULL, NULL, NULL));
        result = NOSTR_NIP46_FIPS_ADMITTED_REPLY_ONLY;
    } else if (ours && !strncmp(content, "proof:", 6)) {
        /* Terminal immediately, but confirms the fixture's paired status. */
        nostr_nip46_reply_sink_cancel(sink);
        result = NOSTR_NIP46_FIPS_ADMITTED_PAIRED;
    } else if (ours && strcmp(content, "replay:host-refused")) {
        assert(!strstr(content, "?iv="));
        if (nostr_nip46_bunker_ingest_event(h->bunker, json, len, sink) == NOSTR_NIP46_INGRESS_ADMITTED)
            result = NOSTR_NIP46_FIPS_ADMITTED_PAIRED;
    }
    nostr_event_free(ev);
    return result;
}

static void bunker_request(NostrNip46BunkerRequest *request, void *data)
{
    Host *h = data;
    assert(!nostr_nip46_bunker_request_relay(request));
    const NostrNip46Request *rpc = nostr_nip46_bunker_request_rpc(request);
    assert(strlen(rpc->id) == 32);
    int mode = atomic_load(&h->mode);
    if (mode == 2) { byte(h->notify_fd, 'W'); return; }
    if (!strcmp(rpc->method, "connect")) {
        assert(rpc->n_params == 2 && !strcmp(rpc->params[0], signer) && !strcmp(rpc->params[1], "test"));
        OK(nostr_nip46_bunker_request_complete(request, mode == 1 ? "\"wrong\"" : "\"ack\"", NULL));
    } else if (mode == 3) {
        /* The result fits the core JSON input cap, but the full RPC reply
         * including its ID exceeds the NIP-44 plaintext cap. */
        enum { FILL = 65536 - 32 - (sizeof("{\"id\":\"\",\"result\":\"\"}") - 1) };
        char *large = malloc(FILL + 3);
        assert(large);
        large[0] = '"'; memset(large + 1, 'z', FILL);
        large[FILL + 1] = '"'; large[FILL + 2] = 0;
        OK(nostr_nip46_bunker_request_complete(request, large, NULL));
        free(large);
    } else if (!strcmp(rpc->method, "get_public_key")) {
        char result[67];
        snprintf(result, sizeof result, "\"%s\"", signer);
        OK(nostr_nip46_bunker_request_complete(request, result, NULL));
    } else {
        OK(nostr_nip46_bunker_request_complete(request, NULL, "refused"));
    }
}

static char *raw_reply(void) { return event(signer_sk, author, 24133, "held-reply", fixture_wall - 40); }

static void command(int control, int ack, char verb)
{
    byte(control, verb);
    expect_byte(ack, verb);
}

static char *read_rpc(Socket *s)
{
    char *frame = read_text(s);
    json_t *message = door_parse(frame, strlen(frame));
    assert(json_array_size(message) == 2 && !strcmp(door_string(json_array_get(message, 0)), "EVENT"));
    char *event_json = json_dumps(json_array_get(message, 1), JSON_COMPACT);
    NostrEvent *ev = NULL;
    assert(event_json && nostr_nip46_event_verify(event_json, strlen(event_json), &ev) == NOSTR_NIP46_EVENT_VERIFIED);
    assert(!strcmp(nostr_event_get_pubkey(ev), author) && nostr_nip46_event_matches_recipient(ev, signer));
    uint8_t sk[32], pk[32];
    hex(signer_sk, sk); hex(author, pk);
    const char *cipher = nostr_event_get_content(ev);
    uint8_t *plain = NULL;
    size_t len = 0;
    OK(nostr_nip44_decrypt_v2(sk, pk, cipher, &plain, &len));
    char *text = strndup((const char *)plain, len);
    free(plain); free(event_json); free(frame);
    nostr_event_free(ev);
    json_decref(message);
    return text;
}

static Socket fake_accept(fips_listener *listener, char sub[DOOR_SUB_MAX + 1])
{
    int fd;
    char peer[FIPS_NPUB_MAX];
    OK(fips_stream_accept(listener, WAIT, &fd, peer, NULL));
    assert(!strcmp(peer, client_npub));
    Socket s = upgrade(fd, NIP46_WS_SERVER, NULL);
    char *frame = read_text(&s);
    json_t *msg = door_parse(frame, strlen(frame));
    const char *id = door_string(json_array_get(msg, 1));
    json_t *filter = json_array_get(msg, 2);
    assert(!strcmp(door_string(json_array_get(msg, 0)), "REQ") && id && strlen(id) <= DOOR_SUB_MAX);
    assert(json_integer_value(json_array_get(json_object_get(filter, "kinds"), 0)) == 24133);
    assert(!strcmp(door_string(json_array_get(json_object_get(filter, "#p"), 0)), author));
    assert(llabs((int64_t)time(NULL) - json_integer_value(json_object_get(filter, "since")) - 10) <= 2);
    strcpy(sub, id);
    free(frame); json_decref(msg);
    return s;
}

static void candidate(Socket *s, const char *sub, const char *sk, const char *recipient,
    const char *id, const char *result, bool decrypts)
{
    uint8_t secret[32], receiver[32];
    char *cipher = NULL;
    hex(sk, secret); hex(recipient, receiver);
    json_t *reply = json_pack("{s:s,s:s}", "id", id, "result", result);
    char *json = json_dumps(reply, JSON_COMPACT);
    assert(json);
    if (decrypts) OK(nostr_nip44_encrypt_v2(secret, receiver, (const uint8_t *)json, strlen(json), &cipher));
    char *ev = event(sk, recipient, 24133, decrypts ? cipher : "bad-ciphertext", time(NULL));
    size_t n = strlen(sub) + strlen(ev) + 16;
    char *frame = malloc(n);
    assert(frame);
    snprintf(frame, n, "[\"EVENT\",\"%s\",%s]", sub, ev);
    send_text(s, frame);
    free(frame); free(ev); free(cipher); free(json);
    json_decref(reply);
}

static const char *rpc_field(json_t *rpc, const char *key)
{
    const char *field = door_string(json_object_get(rpc, key));
    assert(field);
    return field;
}

static json_t *fake_rpc(Socket *s)
{
    char *text = read_rpc(s);
    json_t *rpc = door_parse(text, strlen(text));
    free(text);
    assert(rpc && strlen(rpc_field(rpc, "id")) == 32);
    return rpc;
}

static const char *rpc_input(json_t *rpc)
{
    const char *input = door_string(json_array_get(json_object_get(rpc, "params"), 1));
    assert(input);
    return input;
}

static void fake_serve(fips_node *node, int ack)
{
    fips_listener *listener = NULL;
    OK(fips_stream_listen(node, 0, &listener));
    uint16_t port = fips_listener_port(listener);
    io(ack, &port, sizeof port, true);
    char sub[DOOR_SUB_MAX + 1];
    Socket s = fake_accept(listener, sub);
    json_t *rpc = fake_rpc(&s);
    const char *id = rpc_field(rpc, "id");
    assert(!strcmp(rpc_input(rpc), "validation"));
    send_text(&s, "[\"OK\",\"ignored\",false,\"not a response\"]");
    send_text(&s, "[\"NOTICE\",\"ignored\"]");
    candidate(&s, "wrong-sub", signer_sk, author, id, "wrong", true);
    candidate(&s, sub, other_sk, author, id, "wrong", true);
    candidate(&s, sub, signer_sk, other, id, "wrong", true);
    candidate(&s, sub, signer_sk, author, "unrelated-id", "wrong", true);
    candidate(&s, sub, signer_sk, author, id, "wrong", false);
    candidate(&s, sub, signer_sk, author, id, "auth_url", true);
    candidate(&s, sub, signer_sk, author, id, "valid", true);
    json_decref(rpc);
    json_t *a = fake_rpc(&s), *b = fake_rpc(&s);
    assert(strcmp(rpc_input(a), rpc_input(b)) && strcmp(rpc_field(a, "id"), rpc_field(b, "id")));
    candidate(&s, sub, signer_sk, author, rpc_field(b, "id"), rpc_input(b), true);
    candidate(&s, sub, signer_sk, author, rpc_field(a, "id"), rpc_input(a), true);
    json_decref(a); json_decref(b);
    rpc = fake_rpc(&s);
    assert(!strcmp(rpc_input(rpc), "lost"));
    json_decref(rpc);
    close_socket(&s);
    s = fake_accept(listener, sub);
    rpc = fake_rpc(&s);
    assert(!strcmp(rpc_input(rpc), "oversized-inbound")); /* Never resend lost. */
    json_decref(rpc);
    const uint8_t oversized[] = {0x81, 127, 0, 0, 0, 0, 0, 2, 0, 1};
    io(s.fd, (void *)oversized, sizeof oversized, true);
    remote_close(&s);
    s = fake_accept(listener, sub);
    rpc = fake_rpc(&s);
    assert(!strcmp(rpc_input(rpc), "timeout"));
    candidate(&s, sub, signer_sk, author, rpc_field(rpc, "id"), "wrong", false);
    json_decref(rpc);
    remote_close(&s);
    fips_listener_close(listener);
}

static void expect_cancelled_dial(fips_node *node, int ack)
{
    fips_listener *listener = NULL;
    OK(fips_stream_listen(node, 0, &listener));
    uint16_t port = fips_listener_port(listener);
    io(ack, &port, sizeof port, true);
    int fd;
    char peer[FIPS_NPUB_MAX];
    OK(fips_stream_accept(listener, WAIT, &fd, peer, NULL));
    assert(!strcmp(peer, client_npub));
    struct pollfd p = {fd, POLLIN, 0};
    assert(poll(&p, 1, WAIT) == 1);
    char eof;
    assert(read(fd, &eof, 1) == 0); /* Cancelled dial must not send an HTTP Upgrade. */
    close(fd);
    fips_listener_close(listener);
}

static void host_run(fips_node *node, int control, int ack, int notify_fd)
{
    Host h = {.mu = PTHREAD_MUTEX_INITIALIZER, .notify_fd = notify_fd};
    atomic_init(&h.clock, 1000);
    atomic_init(&h.mode, 0);
    unsigned char bunker_key[32];
    hex(signer_sk, bunker_key);
    h.bunker = nostr_nip46_bunker_new(NULL);
    assert(h.bunker);
    OK(nostr_nip46_bunker_set_transport_key(h.bunker, bunker_key));
    OK(nostr_nip46_bunker_set_request_handler(h.bunker, bunker_request, &h));
    OK(nostr_nip46_bunker_start_ingress(h.bunker));
    DoorLimits limits = door_default_limits;
    limits.connections = 3;
    limits.reserved = 1;
    limits.reserve_prove_ms = 750;
    limits.held = 2;
    limits.now = fake_now;
    limits.wall = test_wall;
    limits.clock_data = &h;
    /* Real attached requests use wall time, not the transcript timestamp. */
    uint16_t port, real_port;
    NostrNip46FipsListener *real = NULL;
    OK(door_listener_start(node, 0, ingress, &h, &limits, &h.door, &port));
    int unnamed[2];
    OK(socketpair(AF_UNIX, SOCK_STREAM, 0, unnamed));
    door_admit_fd(h.door, unnamed[0], "");
    char eof;
    assert(read(unnamed[1], &eof, 1) == 0);
    close(unnamed[1]);
    DoorLimits real_limits = door_default_limits;
    OK(door_listener_start(node, 0, ingress, &h, &real_limits, &real, &real_port));
    io(ack, &port, sizeof port, true);
    io(ack, &real_port, sizeof real_port, true);
    for (;;) {
        char verb = take(control);
        if (verb == 'p' || verb == 'x' || verb == 'b') {
            OK(pthread_mutex_lock(&h.mu));
            assert(h.next < h.nsaved);
            unsigned idx = h.next++;
            NostrNip46ReplySink *sink = h.saved[idx];
            OK(pthread_mutex_unlock(&h.mu));
            h.receipts[idx] = (Receipt){h.notify_fd, (char)('a' + idx)};
            if (verb == 'b') OK(nostr_nip46_reply_sink_deliver(sink, raw_reply(), NULL, ordered_notify, &h.receipts[idx]));
            else OK(nostr_nip46_reply_sink_deliver(sink, raw_reply(), NULL, notify, &h));
            if (verb == 'x') nostr_nip46_reply_sink_cancel(sink);
        } else if (strchr("PURKVFN", verb)) {
            unsigned idx = (unsigned char)take(control);
            OK(pthread_mutex_lock(&h.mu));
            assert(idx < h.ndeferred);
            NostrNip46ReplySink *sink = h.deferred[idx];
            OK(pthread_mutex_unlock(&h.mu));
            if (verb == 'K') {
                nostr_nip46_reply_sink_cancel(sink);
            } else if (verb == 'V' || verb == 'F') {
                /* F forces an enqueue refusal, settling the sink as failed. */
                int rc = nostr_nip46_reply_sink_deliver(sink,
                    verb == 'V' ? raw_reply() : strdup("{}"), NULL, notify, &h);
                assert(rc == (verb == 'V' ? 0 : -1));
            } else {
                nostr_nip46_fips_classify(sink, verb == 'P' ? NOSTR_NIP46_FIPS_ADMITTED_PAIRED :
                    verb == 'U' ? NOSTR_NIP46_FIPS_ADMITTED_UNPAIRED :
                    verb == 'N' ? NOSTR_NIP46_FIPS_NOT_FOR_US : NOSTR_NIP46_FIPS_ADMITTED_REPLY_ONLY);
            }
        } else if (verb == 'm') {
            atomic_fetch_add(&h.clock, limits.reserve_prove_ms);
            door_listener_wake(h.door);
        } else if (verb == 't' || verb == 'g' || verb == 'e' || verb == 'd' || verb == 'i' || verb == 'o') {
            atomic_fetch_add(&h.clock, verb == 't' ? 2000 : verb == 'g' ? 3100 :
                verb == 'd' ? 10000 : verb == 'i' ? 60000 : verb == 'o' ? 30000 : 120000);
            door_listener_wake(h.door);
        } else if (verb >= '0' && verb <= '3') {
            atomic_store(&h.mode, verb - '0');
        } else if (verb == 'r') {
            nostr_nip46_fips_listener_stop(real);
            nostr_nip46_fips_listener_free(real);
            real = NULL;
        } else if (verb == 'z') {
            assert(!real);
            OK(nostr_nip46_fips_listener_start(node, real_port, ingress, &h, &real));
        } else if (verb == 'f') {
            fake_serve(node, ack);
        } else if (verb == 'j') {
            expect_cancelled_dial(node, ack);
        } else if (verb == 's') {
            nostr_nip46_fips_listener_stop(h.door);
            nostr_nip46_fips_listener_stop(h.door);
        } else {
            assert(verb == 'q');
            break;
        }
        byte(ack, verb);
    }
    nostr_nip46_fips_listener_free(h.door);
    nostr_nip46_fips_listener_free(real);
    for (unsigned i = 0; i < h.nsaved; ++i) {
        assert(nostr_nip46_reply_sink_deliver(h.saved[i], raw_reply(), NULL, notify, &h) != 0);
        nostr_nip46_reply_sink_unref(h.saved[i]);
    }
    for (unsigned i = 0; i < h.ndeferred; ++i) {
        nostr_nip46_fips_classify(h.deferred[i], NOSTR_NIP46_FIPS_ADMITTED_PAIRED);
        nostr_nip46_reply_sink_unref(h.deferred[i]);
    }
    nostr_nip46_session_free(h.bunker);
    OK(pthread_mutex_destroy(&h.mu));
}

static void transcript(fips_node *node, uint16_t port)
{
    Socket s = dial(node, port);
    req(&s, "kit", author); /* fips-signer-kit CONTRACT.md §3, pinned at 38ce7be. */
    const char rpc_id[] = "00112233445566778899aabbccddeeff";
    char plain[256];
    snprintf(plain, sizeof plain, "{\"id\":\"%s\",\"method\":\"connect\",\"params\":[\"%s\",\"test\"]}", rpc_id, signer);
    uint8_t sk[32], pk[32];
    hex(client_sk, sk); hex(signer, pk);
    char *cipher = NULL;
    OK(nostr_nip44_encrypt_v2(sk, pk, (const uint8_t *)plain, strlen(plain), &cipher));
    char *valid = event(client_sk, signer, 24133, cipher, fixture_wall);
    free(cipher);
    send_event(&s, "EVENT", valid);
    expect_ok(&s, valid, NULL);
    char *reply = read_text(&s);
    json_t *message = door_parse(reply, strlen(reply));
    assert(!strcmp(door_string(json_array_get(message, 0)), "EVENT"));
    assert(!strcmp(door_string(json_array_get(message, 1)), "kit"));
    char *response = json_dumps(json_array_get(message, 2), JSON_COMPACT);
    NostrEvent *ev = NULL;
    assert(response && nostr_nip46_event_verify(response, strlen(response), &ev) == NOSTR_NIP46_EVENT_VERIFIED);
    assert(!strcmp(nostr_event_get_pubkey(ev), signer) && nostr_nip46_event_matches_recipient(ev, author));
    uint8_t *opened = NULL;
    size_t len = 0;
    OK(nostr_nip44_decrypt_v2(sk, pk, nostr_event_get_content(ev), &opened, &len));
    json_t *rpc = door_parse(opened, len);
    assert(!strcmp(rpc_field(rpc, "id"), rpc_id) && !strcmp(rpc_field(rpc, "result"), "ack"));
    json_decref(rpc); free(opened); nostr_event_free(ev); free(response); json_decref(message); free(reply);
    send_event(&s, "EVENT", valid);
    expect_ok(&s, valid, "duplicate: already taken");
    send_event(&s, "AUTH", valid);
    expect_ok(&s, valid, NULL);
    free(valid);
    struct Case { const char *recipient, *content; int kind, skew; const char *reason; } cases[] = {
        {other, "foreign", 24133, 0, NULL},
        {signer, "legacy?iv=payload", 24133, 0, NULL},
        {signer, "wrong kind", 1, 0, "blocked: this is a NIP-46 signer, not a relay"},
        {signer, "stale", 24133, -121, "invalid: created_at too far from now"},
        {signer, "future", 24133, 121, "invalid: created_at too far from now"}
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        struct Case *c = &cases[i];
        char *json = event(client_sk, c->recipient, c->kind, c->content, fixture_wall + c->skew);
        send_event(&s, "EVENT", json);
        expect_ok(&s, json, c->reason);
        free(json);
    }
    char *bad = event(client_sk, signer, 24133, "signature fixture", fixture_wall);
    char *p = strstr(bad, "\"sig\":\"");
    assert(p); p[7] = p[7] == '0' ? '1' : '0';
    send_event(&s, "EVENT", bad);
    expect_ok(&s, bad, "invalid: bad signature");
    free(bad);
    bad = event(client_sk, signer, 24133, "ID fixture", fixture_wall);
    p = strstr(bad, "\"id\":\"");
    assert(p); p[6] = p[6] == '0' ? '1' : '0';
    send_event(&s, "EVENT", bad);
    expect_ok(&s, bad, "invalid: bad signature");
    free(bad);
    send_text(&s, "[\"REQ\",\"kit\",{}]");
    expect(&s, "[\"NOTICE\",\"invalid: REQ\"]");
    send_text(&s, "[");
    expect(&s, "[\"NOTICE\",\"invalid: not a NIP-01 message\"]");
    send_text(&s, "[\"COUNT\"]");
    expect(&s, "[\"NOTICE\",\"unsupported: COUNT\"]");
    for (unsigned i = 1; i < 20; ++i) { char sub[16]; snprintf(sub, sizeof sub, "sub%u", i); req(&s, sub, author); }
    char frame[256];
    snprintf(frame, sizeof frame, "[\"REQ\",\"extra\",{\"kinds\":[24133],\"#p\":[\"%s\"]}]", author);
    send_text(&s, frame);
    expect(&s, "[\"CLOSED\",\"extra\",\"error: too many subscriptions\"]");
    send_text(&s, "[\"CLOSE\",\"kit\"]");
    req(&s, "extra", author);
    /* Exact cap is accepted. The next header declares one byte over and
     * carries no payload; the receiver must reject without waiting for it. */
    uint8_t header[] = {0x81, 0xff, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0};
    char *at_cap = malloc(131072);
    assert(at_cap);
    memset(at_cap, ' ', 131072);
    memcpy(at_cap, "[\"COUNT\"]", 9);
    io(s.fd, header, sizeof header, true);
    io(s.fd, at_cap, 131072, true);
    free(at_cap);
    expect(&s, "[\"NOTICE\",\"unsupported: COUNT\"]");
    header[9] = 1;
    io(s.fd, header, sizeof header, true);
    expect(&s, "[\"NOTICE\",\"invalid: message too large\"]");
    remote_close(&s);
}

static void signed_command(Socket *s, const char *key, const char *content, const char *reason)
{
    char *json = event(key, signer, 24133, content, fixture_wall);
    send_event(s, "EVENT", json);
    expect_ok(s, json, reason);
    free(json);
}

static void held(fips_node *node, uint16_t port, int control, int ack, int notifications)
{
    command(control, ack, 't');
    Socket first = dial(node, port);
    req(&first, "first", author);
    signed_command(&first, client_sk, "hold:replay", NULL);
    expect_byte(notifications, 'H');
    send_text(&first, "[\"CLOSE\",\"first\"]");
    req(&first, "fence", other);
    close_nicely(&first);
    Socket second = dial(node, port);
    req(&second, "replay", author);
    command(control, ack, 'p');
    char *foreign = event(client_sk, other, 24133, "foreign-proof", fixture_wall);
    send_event(&second, "EVENT", foreign);
    expect_ok(&second, foreign, NULL);
    free(foreign);
    signed_command(&second, client_sk, "replay:host-refused", NULL);
    /* A later reply for a different, admitted key fences earlier delivery.
     * The held reply must not have been targeted by either refused EVENT. */
    req(&second, "other", other);
    signed_command(&second, other_sk, "reply-only:proof-fence", NULL);
    char *fence = read_text(&second);
    json_t *fenced = door_parse(fence, strlen(fence));
    assert(!strcmp(door_string(json_array_get(fenced, 1)), "other"));
    json_decref(fenced);
    free(fence);
    signed_command(&second, client_sk, "proof:reconnect", NULL);
    char *reply = raw_reply(), *got = read_text(&second);
    json_t *msg = door_parse(got, strlen(got)), *expected = door_parse(reply, strlen(reply));
    assert(!strcmp(door_string(json_array_get(msg, 0)), "EVENT"));
    assert(!strcmp(door_string(json_array_get(msg, 1)), "replay"));
    /* Signatures are randomized; compare the signed event identity and fields. */
    assert(json_equal(json_object_get(json_array_get(msg, 2), "id"), json_object_get(expected, "id")));
    free(reply); free(got); json_decref(msg); json_decref(expected);
    expect_byte(notifications, 'Y');
    send_text(&second, "[\"CLOSE\",\"replay\"]");
    req(&second, "fence", other);
    signed_command(&second, client_sk, "hold:cancel", NULL);
    expect_byte(notifications, 'H');
    command(control, ack, 'x');
    expect_byte(notifications, 'N');
    for (int i = 0; i < 3; ++i) {
        char content[32]; snprintf(content, sizeof content, "hold:capacity-%d", i);
        signed_command(&second, client_sk, content, NULL);
        expect_byte(notifications, 'H');
        command(control, ack, 'b');
    }
    expect_byte(notifications, 'c'); /* Injected 2-slot limit evicts the oldest. */
    command(control, ack, 'e');
    char expired = take(notifications);
    assert(expired == 'd' || expired == 'e');
    expect_byte(notifications, expired == 'd' ? 'e' : 'd');
    close_nicely(&second);
}

static void expect_ping(Socket *s, bool reply)
{
    int64_t until = door_now() + WAIT;
    for (;;) {
        struct pollfd p = {s->fd, POLLIN, 0};
        assert(poll(&p, 1, door_wait_ms(door_now(), until)) == 1);
        Nip46WsEvent op;
        const uint8_t *bytes;
        size_t size;
        int rc = nip46_ws_try_recv(s->ws, &op, &bytes, &size);
        if (rc == EAGAIN) continue;
        OK(rc);
        assert(op == NIP46_WS_PING);
        if (reply) {
            DoorFrame f = {0};
            OK(door_frame(&f, s->ws, NIP46_WS_PONG, bytes, size, until));
            io(s->fd, f.bytes, f.len, true);
            door_frame_clear(&f);
        }
        return;
    }
}

static void ping_policy(fips_node *node, uint16_t port, int control, int ack)
{
    Socket s = dial(node, port);
    signed_command(&s, client_sk, "proof:ping", NULL);
    req(&s, "ping", author);
    command(control, ack, 'i');
    expect_ping(&s, true);
    req(&s, "pong-barrier", author);
    command(control, ack, 'i');
    expect_ping(&s, false);
    command(control, ack, 'o');
    remote_close(&s);
}

static void pairing_handoff(fips_node *node, uint16_t port, int control, int ack, int notifications)
{
    command(control, ack, 't');
    Socket source = dial(node, port), target = dial(node, port);
    signed_command(&source, client_sk, "pending:handoff", NULL);
    expect_byte(notifications, 'H');
    /* Only the other connection can deliver the reply. Its write releases
     * the source's hold, which must start a fresh window there as well. */
    req(&source, "pending-fence", other);
    req(&target, "handoff", author);
    signed_command(&target, client_sk, "proof:handoff", NULL);
    req(&target, "handoff-fence", other);
    command(control, ack, 'd');
    command(control, ack, 'p');
    char *frame = read_text(&target);
    json_t *msg = door_parse(frame, strlen(frame));
    assert(!strcmp(door_string(json_array_get(msg, 1)), "handoff"));
    json_decref(msg);
    free(frame);
    expect_byte(notifications, 'Y');
    signed_command(&source, client_sk, "proof:after-handoff", NULL);
    req(&source, "source-still-live", author);
    close_nicely(&source);
    close_nicely(&target);
}

static void limits(fips_node *node, uint16_t port, int control, int ack, int notifications)
{
    command(control, ack, 't');
    Socket s = dial(node, port);
    signed_command(&s, client_sk, "proof:paired-budget", NULL);
    req(&s, "paired-budget", author);
    command(control, ack, 't'); /* Refill the token spent establishing proof. */
    const char *rate = "rate-limited: too many requests in flight";
    Socket flood = dial(node, port);
    /* Valid envelopes intentionally refused by the host never earn paired
     * status. One connection can spend only four of the eight shared tokens. */
    for (unsigned i = 0; i < 5; ++i) {
        char content[32]; snprintf(content, sizeof content, "foreign-budget-%u", i);
        char *json = event(client_sk, other, 24133, content, fixture_wall);
        send_event(&flood, "EVENT", json);
        expect_ok(&flood, json, i < 4 ? NULL : rate);
        free(json);
    }
    Socket bad_peer = dial(node, port);
    char *bad = event(client_sk, signer, 24133, "unproven signature fixture", fixture_wall);
    char *sig = strstr(bad, "\"sig\":\"");
    assert(sig); sig[7] = sig[7] == '0' ? '1' : '0';
    for (unsigned i = 0; i < 3; ++i) {
        send_event(&bad_peer, "EVENT", bad);
        expect_ok(&bad_peer, bad, "invalid: bad signature");
    }
    remote_close(&bad_peer);
    bad_peer = dial(node, port);
    send_event(&bad_peer, "EVENT", bad);
    expect_ok(&bad_peer, bad, "invalid: bad signature");
    send_event(&bad_peer, "EVENT", bad);
    expect_ok(&bad_peer, bad, rate);
    free(bad);
    for (unsigned i = 0; i < 25; ++i) {
        char content[32]; snprintf(content, sizeof content, "proof:rate-%u", i);
        signed_command(&s, client_sk, content, i < 24 ? NULL : rate);
    }
    close_nicely(&flood);
    close_nicely(&bad_peer);
    close_nicely(&s);
    command(control, ack, 't');
    Socket a = dial(node, port), b = dial(node, port), c = dial(node, port);
    signed_command(&a, client_sk, "pending:a", NULL);
    expect_byte(notifications, 'H');
    signed_command(&b, client_sk, "pending:b", NULL);
    expect_byte(notifications, 'H');
    signed_command(&c, client_sk, "pending:c", NULL);
    expect_byte(notifications, 'H');
    remote_close(&c);
    command(control, ack, 'd');
    req(&a, "pending-after-deadline", author);
    req(&b, "also-pending", author);
    c = dial(node, port);
    req(&c, "unproven", author);
    Socket reserved = dial(node, port);
    command(control, ack, 'm');
    remote_close(&reserved); /* Silent reserved slot expired; regular one didn't. */
    req(&c, "regular-still-live", author);
    reserved = dial(node, port);
    char *foreign = event(client_sk, other, 24133, "reserved-unpaired", fixture_wall);
    send_event(&reserved, "EVENT", foreign);
    expect_ok(&reserved, foreign, NULL);
    free(foreign);
    remote_close(&reserved);
    reserved = dial(node, port);
    signed_command(&reserved, client_sk, "proof:reserved", NULL);
    req(&reserved, "reserved-proved", author);
    int refused;
    int rc = fips_stream_connect(node, server_npub, port, WAIT, &refused);
    if (!rc) {
        Nip46Ws *ws = NULL;
        OK(door_set_nonblocking(refused));
        OK(nip46_ws_new(&ws, refused, -1, NIP46_WS_CLIENT, DOOR_INBOUND));
        assert(nip46_ws_upgrade(ws, "fixture.fips:4846", deadline()) != 0);
        nip46_ws_free(ws);
        close(refused);
    } else assert(rc == ECONNREFUSED || rc == ECONNRESET);
    req(&reserved, "proved-after-deadline", author);
    close_nicely(&reserved);
    command(control, ack, 'g');
    Socket eviction = dial(node, port);
    remote_close(&c);
    req(&eviction, "grace", author);
    command(control, ack, 'd');
    remote_close(&eviction);
    close_nicely(&a);
    close_nicely(&b);
}

static void reply_only(fips_node *node, uint16_t port, int control, int ack, int notifications)
{
    Socket s = dial(node, port);
    signed_command(&s, client_sk, "reply-only:held", NULL);
    req(&s, "late-sub", author);
    char *got = read_text(&s);
    json_t *msg = door_parse(got, strlen(got));
    assert(!strcmp(door_string(json_array_get(msg, 0)), "EVENT"));
    assert(!strcmp(door_string(json_array_get(msg, 1)), "late-sub"));
    assert(!strcmp(door_string(json_object_get(json_array_get(msg, 2), "content")), "reply-only:held"));
    json_decref(msg);
    free(got);

    Socket a = dial(node, port), b = dial(node, port);
    signed_command(&a, client_sk, "pending:alongside-a", NULL);
    expect_byte(notifications, 'H');
    req(&a, "pending-a-fence", other);
    signed_command(&b, client_sk, "pending:alongside-b", NULL);
    expect_byte(notifications, 'H');
    req(&b, "pending-b-fence", other);

    /* All three regular slots are occupied and still within the grace period. */
    Socket reserved = dial(node, port);
    signed_command(&reserved, other_sk, "reply-only:reserved", NULL);
    remote_close(&reserved);

    command(control, ack, 'd');
    remote_close(&s);
    req(&a, "pending-a-survived", author);
    req(&b, "pending-b-survived", author);
    close_nicely(&a);
    close_nicely(&b);
}

static void deferred_action(int control, int ack, char action, unsigned index)
{
    byte(control, action);
    byte(control, (char)index);
    expect_byte(ack, action);
}

static void deferred_event(Socket *s, const char *content, int notifications)
{
    signed_command(s, client_sk, content, NULL);
    expect_byte(notifications, 'D');
    /* EOSE fences completion of the ingress callback on this worker. */
    req(s, "deferred", author);
}

static void deferred_reply(Socket *s, int control, int ack, int notifications, unsigned index)
{
    deferred_action(control, ack, 'V', index);
    char *got = read_text(s);
    json_t *msg = door_parse(got, strlen(got));
    assert(!strcmp(door_string(json_array_get(msg, 0)), "EVENT"));
    assert(!strcmp(door_string(json_array_get(msg, 1)), "deferred"));
    assert(!strcmp(door_string(json_object_get(json_array_get(msg, 2), "content")), "held-reply"));
    json_decref(msg);
    free(got);
    expect_byte(notifications, 'Y');
}

static void deferred_admission(fips_node *node, uint16_t port, int control, int ack, int notifications)
{
    Socket a = dial(node, port), b = dial(node, port);
    deferred_event(&a, "deferred:paired", notifications); /* 0 */
    deferred_action(control, ack, 'P', 0);
    deferred_event(&b, "deferred:early", notifications); /* 1, before ingress returns */
    command(control, ack, 'd');
    req(&a, "late-paired", author);
    req(&b, "early-paired", author);
    close_nicely(&a);
    close_nicely(&b);

    a = dial(node, port); b = dial(node, port);
    Socket c = dial(node, port);
    deferred_event(&a, "deferred:pending-deliver", notifications); /* 2 */
    deferred_action(control, ack, 'U', 2);
    deferred_event(&b, "deferred:pending-fail", notifications); /* 3 */
    deferred_action(control, ack, 'U', 3);
    /* No reply on b's subscription: a's delivery must settle on a. */
    send_text(&b, "[\"CLOSE\",\"deferred\"]");
    req(&b, "pending-b", other);
    deferred_event(&c, "deferred:pending-cap", notifications); /* 4 */
    deferred_action(control, ack, 'U', 4);
    remote_close(&c);
    command(control, ack, 'd');
    req(&a, "pending-a", other);
    req(&b, "still-pending-b", other);
    deferred_reply(&a, control, ack, notifications, 2);
    /* The old prove window already elapsed while waiting for approval. The
     * first request sent after the ack must be able to mark this stream. */
    signed_command(&a, client_sk, "proof:after-slow-pairing", NULL);
    req(&a, "paired-after-ack", author);
    close_nicely(&a);
    c = dial(node, port);
    deferred_event(&c, "deferred:pending-next", notifications); /* 5 */
    deferred_action(control, ack, 'U', 5);
    deferred_action(control, ack, 'F', 3);
    remote_close(&b);
    command(control, ack, 'd');
    req(&c, "replacement-pending", author);
    deferred_action(control, ack, 'K', 5);
    remote_close(&c);

    a = dial(node, port);
    deferred_event(&a, "deferred:reply-only", notifications); /* 6 */
    deferred_action(control, ack, 'R', 6);
    deferred_action(control, ack, 'P', 6); /* Cannot overwrite the first decision. */
    deferred_reply(&a, control, ack, notifications, 6);
    send_text(&a, "[\"CLOSE\",\"deferred\"]");
    req(&a, "reply-only-fence", other);
    b = dial(node, port);
    deferred_event(&b, "deferred:unclassified", notifications); /* 7 */
    deferred_action(control, ack, 'V', 7); /* Staged, not deliverable yet. */
    deferred_action(control, ack, 'N', 7);
    expect_byte(notifications, 'N');
    deferred_action(control, ack, 'P', 7); /* Cannot overwrite refusal. */
    command(control, ack, 'd');
    remote_close(&a);
    remote_close(&b);

    a = dial(node, port);
    deferred_event(&a, "deferred:disconnect", notifications); /* 8 */
    close_nicely(&a);
    a = dial(node, port);
    req(&a, "new-connection", author);
    deferred_action(control, ack, 'P', 8); /* Cannot classify a reused slot. */
    command(control, ack, 'd');
    remote_close(&a);

    a = dial(node, port); b = dial(node, port); c = dial(node, port);
    Socket reserved = dial(node, port);
    deferred_event(&reserved, "deferred:reserved-no", notifications); /* 9 */
    signed_command(&reserved, client_sk, "proof:reserved-second", "rate-limited: too many requests in flight");
    deferred_action(control, ack, 'R', 9);
    remote_close(&reserved);
    reserved = dial(node, port);
    deferred_event(&reserved, "deferred:reserved-yes", notifications); /* 10 */
    deferred_action(control, ack, 'P', 10);
    command(control, ack, 'd');
    req(&reserved, "reserved-after-deadline", author);
    remote_close(&a);
    remote_close(&b);
    remote_close(&c);
    close_nicely(&reserved);

    /* Hold an admitted reply with no subscription. Refusing a deferred event
     * by the same author must neither target that reply nor prove this stream. */
    a = dial(node, port);
    deferred_event(&a, "deferred:held-source", notifications); /* 11 */
    deferred_action(control, ack, 'P', 11);
    send_text(&a, "[\"CLOSE\",\"deferred\"]");
    req(&a, "fence", other);
    deferred_action(control, ack, 'V', 11);
    close_nicely(&a);
    b = dial(node, port);
    deferred_event(&b, "deferred:pin-refused", notifications); /* 12 */
    deferred_action(control, ack, 'N', 12);
    req(&b, "refusal-fence", other);
    command(control, ack, 'd');
    remote_close(&b);
    a = dial(node, port);
    req(&a, "legitimate", author);
    signed_command(&a, client_sk, "proof:held-after-refusal", NULL);
    char *body = read_text(&a);
    json_t *msg = door_parse(body, strlen(body));
    assert(!strcmp(door_string(json_array_get(msg, 1)), "legitimate"));
    assert(!strcmp(door_string(json_object_get(json_array_get(msg, 2), "content")), "held-reply"));
    json_decref(msg);
    free(body);
    expect_byte(notifications, 'Y');
    close_nicely(&a);
}

static NostrNip46Session *client_session_ex(fips_node *node, uint16_t port, DoorDial dial_fn, void *data)
{
    char uri[256];
    snprintf(uri, sizeof uri, "bunker://%s?fips=%s&fips_port=%u&secret=test", signer, server_npub, (unsigned)port);
    NostrNip46Session *s = nostr_nip46_client_new();
    assert(s);
    OK(nostr_nip46_client_set_secret(s, client_sk));
    if (dial_fn) OK(door_client_attach(s, node, dial_fn, data));
    else OK(nostr_nip46_fips_client_attach(s, node));
    OK(nostr_nip46_client_connect(s, uri, NULL));
    OK(nostr_nip46_client_start(s));
    return s;
}

static NostrNip46Session *client_session(fips_node *node, uint16_t port)
{
    return client_session_ex(node, port, NULL, NULL);
}

static void async_cancelled(NostrNip46Session *s, const char *result, const char *err, void *p)
{
    assert(s && !result && err && !strcmp(err, "cancelled"));
    free((void *)err); /* The async callback owns its result/error strings. */
    byte(*(int *)p, 'C');
}

static NostrNip46RpcError encrypt_rpc(NostrNip46Session *, const char *, const char *);

static void peer_quota(fips_node *node, uint16_t port)
{
    Socket sockets[4];
    for (unsigned i = 0; i < 4; ++i) sockets[i] = dial(node, port);
    int fd;
    int rc = fips_stream_connect(node, server_npub, port, WAIT, &fd);
    if (!rc) {
        Nip46Ws *ws = NULL;
        OK(door_set_nonblocking(fd));
        OK(nip46_ws_new(&ws, fd, -1, NIP46_WS_CLIENT, DOOR_INBOUND));
        assert(nip46_ws_upgrade(ws, "fixture.fips:4846", deadline()) != 0);
        nip46_ws_free(ws);
        close(fd);
    } else assert(rc == ECONNREFUSED || rc == ECONNRESET);
    for (unsigned i = 0; i < 4; ++i) close_nicely(&sockets[i]);
}

static void real_client(fips_node *node, uint16_t port, int control, int ack, int notifications)
{
    NostrNip46Session *s = client_session(node, port);
    NostrNip46RequestOptions opts = {.deadline_ms = door_now() + WAIT};
    char *result = NULL;
    OK(nostr_nip46_client_connect_rpc_opts(s, NULL, NULL, &opts, &result));
    assert(result && !strcmp(result, "ack")); free(result); result = NULL;
    command(control, ack, '1');
    opts.deadline_ms = door_now() + WAIT;
    assert(nostr_nip46_client_connect_rpc_opts(s, NULL, NULL, &opts, &result) != 0 && !result);
    command(control, ack, '0');
    opts.deadline_ms = door_now() + WAIT;
    OK(nostr_nip46_client_get_public_key_rpc_opts(s, &opts, &result));
    assert(result && !strcmp(result, signer)); free(result); result = NULL;
    command(control, ack, '3');
    assert(encrypt_rpc(s, "large-response", NULL) == NOSTR_NIP46_RPC_ERR_DENIED);
    command(control, ack, '2');
    int done[2];
    OK(pipe(done));
    opts.deadline_ms = door_now() + WAIT;
    opts.cancel_handle = nostr_nip46_cancel_handle_new();
    assert(opts.cancel_handle);
    nostr_nip46_client_get_public_key_rpc_async_opts(s, &opts, async_cancelled, &done[1]);
    expect_byte(notifications, 'W');
    nostr_nip46_cancel_handle_cancel(opts.cancel_handle);
    expect_byte(done[0], 'C');
    nostr_nip46_cancel_handle_unref(opts.cancel_handle);
    opts.cancel_handle = NULL;
    close(done[0]); close(done[1]);
    command(control, ack, 'r');
    nostr_nip46_client_set_timeout(s, WAIT);
    assert(encrypt_rpc(s, "listener-stopped", NULL) == NOSTR_NIP46_RPC_ERR_TRANSPORT);
    nostr_nip46_client_stop(s);
    nostr_nip46_session_free(s);

    /* Same port and same running node, with readiness acknowledged on the pipe. */
    command(control, ack, '0');
    command(control, ack, 'z');
    s = client_session(node, port);
    opts.deadline_ms = door_now() + WAIT;
    OK(nostr_nip46_client_connect_rpc_opts(s, NULL, NULL, &opts, &result));
    assert(result && !strcmp(result, "ack"));
    free(result);
    nostr_nip46_client_stop(s);
    nostr_nip46_session_free(s);
}

static NostrNip46RpcError encrypt_rpc(NostrNip46Session *s, const char *input, const char *expected)
{
    NostrNip46RpcError error = NOSTR_NIP46_RPC_OK;
    char *result = NULL;
    int rc = nostr_nip46_client_nip44_encrypt_rpc_ex(s, signer, input, &result, &error);
    if (expected) assert(!rc && result && !strcmp(result, expected));
    else assert(rc && !result);
    free(result);
    return error;
}

typedef struct { NostrNip46Session *s; const char *input; } Concurrent;

static void *parallel_call(void *p)
{
    Concurrent *call = p;
    assert(encrypt_rpc(call->s, call->input, call->input) == NOSTR_NIP46_RPC_OK);
    return NULL;
}

static void client_validation(fips_node *node, int control, int ack)
{
    byte(control, 'f');
    uint16_t port;
    io(ack, &port, sizeof port, false);
    NostrNip46Session *s = client_session(node, port);
    nostr_nip46_client_set_timeout(s, WAIT);
    char *large = malloc(66001);
    assert(large);
    memset(large, 'a', 66000);
    large[66000] = 0;
    assert(encrypt_rpc(s, large, NULL) == NOSTR_NIP46_RPC_ERR_PROTOCOL);
    large[50000] = 0;
    assert(encrypt_rpc(s, large, NULL) == NOSTR_NIP46_RPC_ERR_PROTOCOL);
    free(large);
    assert(encrypt_rpc(s, "validation", "valid") == NOSTR_NIP46_RPC_OK);
    Concurrent a = {s, "parallel-a"}, b = {s, "parallel-b"};
    pthread_t t1, t2;
    OK(pthread_create(&t1, NULL, parallel_call, &a));
    OK(pthread_create(&t2, NULL, parallel_call, &b));
    OK(pthread_join(t1, NULL)); OK(pthread_join(t2, NULL));
    assert(encrypt_rpc(s, "lost", NULL) == NOSTR_NIP46_RPC_ERR_TRANSPORT);
    assert(encrypt_rpc(s, "oversized-inbound", NULL) == NOSTR_NIP46_RPC_ERR_TRANSPORT);
    nostr_nip46_client_set_timeout(s, 300);
    assert(encrypt_rpc(s, "timeout", NULL) == NOSTR_NIP46_RPC_ERR_TIMEOUT);
    nostr_nip46_client_stop(s);
    nostr_nip46_session_free(s);
    expect_byte(ack, 'f');
}

typedef struct { int entered, release; } DialGate;

static int wait_in_dial(void *p, fips_node *node, const char *npub, uint16_t port, unsigned ms, int *fd)
{
    DialGate *gate = p;
    assert(ms && ms <= 2000);
    int rc = fips_stream_connect(node, npub, port, ms, fd);
    assert(rc == 0);
    byte(gate->entered, 'D');
    expect_byte(gate->release, 'R');
    return rc;
}

static void cancel_dial(fips_node *node, int control, int ack)
{
    byte(control, 'j');
    uint16_t port;
    io(ack, &port, sizeof port, false);
    int entered[2], release[2], done[2];
    OK(pipe(entered)); OK(pipe(release)); OK(pipe(done));
    DialGate gate = {entered[1], release[0]};
    NostrNip46Session *s = client_session_ex(node, port, wait_in_dial, &gate);
    NostrNip46RequestOptions opts = {.deadline_ms = door_now() + WAIT,
        .cancel_handle = nostr_nip46_cancel_handle_new()};
    assert(opts.cancel_handle);
    nostr_nip46_client_get_public_key_rpc_async_opts(s, &opts, async_cancelled, &done[1]);
    expect_byte(entered[0], 'D');
    nostr_nip46_cancel_handle_cancel(opts.cancel_handle);
    expect_byte(done[0], 'C');
    byte(release[1], 'R');
    nostr_nip46_client_stop(s);
    nostr_nip46_session_free(s);
    nostr_nip46_cancel_handle_unref(opts.cancel_handle);
    expect_byte(ack, 'j');
    close(entered[0]); close(entered[1]); close(release[0]); close(release[1]); close(done[0]); close(done[1]);
}

static void stop_live(fips_node *node, uint16_t port, int control, int ack, int notifications)
{
    command(control, ack, 't');
    Socket s = dial(node, port);
    for (unsigned i = 0; i < 8; ++i) {
        char content[32]; snprintf(content, sizeof content, "hold:inflight-%u", i);
        signed_command(&s, client_sk, content, NULL);
        expect_byte(notifications, 'H');
    }
    signed_command(&s, client_sk, "hold:inflight-over", "rate-limited: too many requests in flight");
    Socket deferred = dial(node, port);
    signed_command(&deferred, client_sk, "deferred:stop", NULL); /* 11 */
    expect_byte(notifications, 'D');
    req(&deferred, "stop-fence", other);
    /* The first still-retained pairing sink has lost its connection. Stop must
     * fail its held delivery, wake the live connection, and fence late sinks. */
    command(control, ack, 'p');
    command(control, ack, 's');
    deferred_action(control, ack, 'P', 11);
    expect_byte(notifications, 'N');
    remote_close(&s);
    remote_close(&deferred);
}

static int remove_entry(const char *path, const struct stat *st, int kind, struct FTW *f)
{
    (void)st; (void)kind; (void)f;
    return remove(path);
}

int main(void)
{
    who = "coordinator";
    fixture_wall = time(NULL);
    char server_dir[] = "/tmp/nip46-fips-server.XXXXXX", client_dir[] = "/tmp/nip46-fips-client.XXXXXX";
    assert(mkdtemp(server_dir) && mkdtemp(client_dir));
    author = nostr_key_get_public(client_sk);
    signer = nostr_key_get_public(signer_sk);
    other = nostr_key_get_public(other_sk);
    server_npub = npub(signer_sk);
    client_npub = npub(client_sk);
    uint16_t server_udp, client_udp;
    int r1 = reserve_udp(&server_udp), r2 = reserve_udp(&client_udp);
    int c[2], a[2], e[2];
    OK(pipe(c)); OK(pipe(a)); OK(pipe(e));
    pid_t server = fork();
    assert(server >= 0);
    if (!server) {
        who = "door";
        close(r1); close(r2);
        close(c[1]); close(a[0]); close(e[0]);
        fips_node *node = start_node(server_udp, client_udp, client_npub, server_dir, signer_sk);
        host_run(node, c[0], a[1], e[1]);
        fips_node_destroy(node);
        close(c[0]); close(a[1]); close(e[1]);
        free(author); free(signer); free(other); free(server_npub); free(client_npub);
        return 0;
    }
    pid_t client = fork();
    assert(client >= 0);
    if (!client) {
        who = "client";
        close(r1); close(r2);
        close(c[0]); close(a[1]); close(e[1]);
        uint16_t port, real_port;
        io(a[0], &port, sizeof port, false);
        io(a[0], &real_port, sizeof real_port, false);
        fips_node *node = start_node(client_udp, server_udp, server_npub, client_dir, client_sk);
        wait_route(node, server_npub);
        transcript(node, port);
        who = "held";
        held(node, port, c[1], a[0], e[0]);
        who = "ping policy";
        ping_policy(node, port, c[1], a[0]);
        who = "pairing handoff";
        pairing_handoff(node, port, c[1], a[0], e[0]);
        who = "limits";
        limits(node, port, c[1], a[0], e[0]);
        who = "reply only";
        reply_only(node, port, c[1], a[0], e[0]);
        who = "deferred admission";
        deferred_admission(node, port, c[1], a[0], e[0]);
        who = "client";
        peer_quota(node, real_port);
        real_client(node, real_port, c[1], a[0], e[0]);
        client_validation(node, c[1], a[0]);
        cancel_dial(node, c[1], a[0]);
        stop_live(node, port, c[1], a[0], e[0]);
        byte(c[1], 'q');
        fips_node_destroy(node);
        close(c[1]); close(a[0]); close(e[0]);
        free(author); free(signer); free(other); free(server_npub); free(client_npub);
        return 0;
    }
    close(r1); close(r2);
    close(c[0]); close(c[1]); close(a[0]); close(a[1]); close(e[0]); close(e[1]);
    bool passed = true;
    for (unsigned i = 0; i < 2; ++i) {
        int status;
        pid_t done;
        do { done = waitpid(-1, &status, 0); } while (done < 0 && errno == EINTR);
        assert(done == server || done == client);
        if (done == server) server = -1;
        else client = -1;
        if (!WIFEXITED(status) || WEXITSTATUS(status)) {
            passed = false;
            if (server > 0) kill(server, SIGTERM);
            if (client > 0) kill(client, SIGTERM);
        }
    }
    OK(nftw(server_dir, remove_entry, 16, FTW_DEPTH | FTW_PHYS));
    OK(nftw(client_dir, remove_entry, 16, FTW_DEPTH | FTW_PHYS));
    free(author); free(signer); free(other); free(server_npub); free(client_npub);
    return passed ? 0 : 1;
}
