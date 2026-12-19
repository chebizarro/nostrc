#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "ws_parse.h"

#define REQUEST "GET / HTTP/1.1\r\nHost: test.fips:4846\r\nConnection: keep-alive, UpGrAdE\r\n" \
    "upgrade: WebSocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
#define RESPONSE "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n" \
    "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n"
#define MASK 0x12, 0x34, 0x56, 0x78

static struct timespec deadline(long ms)
{
    struct timespec t;
    assert(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    t.tv_sec += ms / 1000;
    t.tv_nsec += (ms % 1000) * 1000000;
    if (t.tv_nsec >= 1000000000) {
        ++t.tv_sec;
        t.tv_nsec -= 1000000000;
    }
    return t;
}

static void nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    assert(flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
}

static void pair(int fd[2])
{
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    nonblock(fd[0]);
    nonblock(fd[1]);
}

static void fixture_ready(int fd, short events, struct timespec end)
{
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    long ms = (long)(end.tv_sec - now.tv_sec) * 1000 +
              (end.tv_nsec - now.tv_nsec) / 1000000;
    assert(ms > 0);
    struct pollfd p = {fd, events, 0};
    assert(poll(&p, 1, (int)ms) == 1);
}

static void write_bytes(int fd, const void *data, size_t len)
{
    const uint8_t *p = data;
    struct timespec end = deadline(3000);
    while (len) {
        fixture_ready(fd, POLLOUT, end);
        ssize_t n = write(fd, p, len);
        assert(n > 0);
        p += n;
        len -= (size_t)n;
    }
}

static void read_bytes(int fd, void *data, size_t len)
{
    uint8_t *p = data;
    struct timespec end = deadline(3000);
    while (len) {
        fixture_ready(fd, POLLIN, end);
        ssize_t n = read(fd, p, len);
        assert(n > 0);
        p += n;
        len -= (size_t)n;
    }
}

static void expect_bytes(int fd, const void *data, size_t len)
{
    uint8_t got[256];
    assert(len <= sizeof got);
    read_bytes(fd, got, len);
    assert(memcmp(got, data, len) == 0);
}

static Nip46Ws *new_ws(int fd, int wake, Nip46WsRole role, size_t cap)
{
    Nip46Ws *ws = NULL;
    assert(nip46_ws_new(&ws, fd, wake, role, cap) == 0);
    return ws;
}

static void destroy(Nip46Ws *ws, int fd[2])
{
    nip46_ws_free(ws);
    assert(close(fd[0]) == 0);
    assert(close(fd[1]) == 0);
}

static void expect_event(Nip46Ws *ws, Nip46WsEvent expected, const void *bytes, size_t n)
{
    Nip46WsEvent event;
    const uint8_t *data;
    size_t len;
    assert(nip46_ws_recv(ws, &event, &data, &len, deadline(3000)) == 0);
    assert(event == expected && len == n && (!n || memcmp(data, bytes, n) == 0));
}

static int recv_error(Nip46Ws *ws, long ms)
{
    Nip46WsEvent event;
    const uint8_t *data;
    size_t len;
    return nip46_ws_recv(ws, &event, &data, &len, deadline(ms));
}

static Nip46Ws *raw_server(int fd[2], int wake, size_t cap, const void *first, size_t len)
{
    pair(fd);
    Nip46Ws *ws = new_ws(fd[0], wake, NIP46_WS_SERVER, cap);
    uint8_t request[sizeof REQUEST + 2 + 16];
    const size_t header = sizeof(REQUEST "\r\n") - 1;
    assert(len <= sizeof request - header);
    memcpy(request, REQUEST "\r\n", header);
    if (len)
        memcpy(request + header, first, len);
    write_bytes(fd[1], request, header + len);
    assert(nip46_ws_upgrade(ws, NULL, deadline(3000)) == 0);
    expect_bytes(fd[1], RESPONSE, sizeof RESPONSE - 1);
    return ws;
}

struct RawWrite { int fd; const void *data; size_t len; };

static void *raw_write(void *arg)
{
    const struct RawWrite *w = arg;
    write_bytes(w->fd, w->data, w->len);
    return NULL;
}

static void check_request(const void *req, size_t len, int expected)
{
    int fd[2];
    pair(fd);
    Nip46Ws *ws = new_ws(fd[0], -1, NIP46_WS_SERVER, 0);
    struct RawWrite w = {fd[1], req, len};
    pthread_t thread;
    assert(pthread_create(&thread, NULL, raw_write, &w) == 0);
    assert(nip46_ws_upgrade(ws, NULL, deadline(3000)) == expected);
    assert(pthread_join(thread, NULL) == 0);
    if (!expected)
        expect_bytes(fd[1], RESPONSE, sizeof RESPONSE - 1);
    destroy(ws, fd);
}

static void bad_response(const char *response)
{
    int fd[2];
    pair(fd);
    Nip46Ws *ws = new_ws(fd[0], -1, NIP46_WS_CLIENT, 0);
    write_bytes(fd[1], response, strlen(response));
    assert(nip46_ws_upgrade(ws, "test.fips:4846", deadline(3000)) == EPROTO);
    static const char request_line[] = "GET / HTTP/1.1\r\nHost: test.fips:4846\r\n";
    expect_bytes(fd[1], request_line, sizeof request_line - 1);
    destroy(ws, fd);
}

static void test_handshake(void)
{
    static const char *bad_requests[] = {
        "GET /other HTTP/1.1\r\n" REQUEST "\r\n",
        "GET / HTTP/1.0\r\n" REQUEST "\r\n",
        "GET / HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: host\r\nUpgrade: websocket\r\nConnection: not-upgrade\r\n"
            "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: host\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Version: 12\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: host\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZR==\r\n\r\n",
        REQUEST "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n",
        REQUEST "Host: other\r\n\r\n",
        REQUEST "X-Test : value\r\n\r\n",
        REQUEST "X-Test: value\r\n folded\r\n\r\n",
        REQUEST "Content-Length: 1\r\n\r\n",
        REQUEST "Transfer-Encoding: chunked\r\n\r\n",
    };
    for (size_t i = 0; i < sizeof bad_requests / sizeof *bad_requests; ++i)
        check_request(bad_requests[i], strlen(bad_requests[i]), EPROTO);
    const char nul[] = REQUEST "X-Test: \0\r\n\r\n";
    check_request(nul, sizeof nul - 1, EPROTO);
    bad_response(RESPONSE); /* Valid for the RFC example nonce, not this client's nonce. */
    static const char stacked[] = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket, other\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n";
    const char *expected = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";
    assert(nip46_ws_parse_http(NIP46_WS_CLIENT, RESPONSE, sizeof RESPONSE - 1, expected, NULL) == 0);
    assert(nip46_ws_parse_http(NIP46_WS_CLIENT, stacked, sizeof stacked - 1, expected, NULL) == EPROTO);
    bad_response("HTTP/1.1 200 OK\r\nUpgrade: websocket\r\nConnection: upgrade\r\n\r\n");
    bad_response("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: upgrade\r\n\r\n");

    char limit[NIP46_WS_HTTP_MAX + 1];
    const size_t prefix = sizeof(REQUEST "X-Pad: ") - 1;
    memcpy(limit, REQUEST "X-Pad: ", prefix);
    memset(limit + prefix, 'x', sizeof limit - prefix);
    memcpy(limit + sizeof limit - 5, "\r\n\r\n", 4);
    check_request(limit, sizeof limit - 1, 0);
    memcpy(limit + sizeof limit - 5, "x\r\n\r\n", 5);
    check_request(limit, sizeof limit, EMSGSIZE);

    int fd[2];
    pair(fd);
    Nip46Ws *ws = new_ws(fd[0], -1, NIP46_WS_SERVER, 0);
    write_bytes(fd[1], REQUEST, sizeof REQUEST - 1); /* Missing the final CRLF. */
    assert(nip46_ws_upgrade(ws, NULL, deadline(30)) == ETIMEDOUT);
    destroy(ws, fd);

    pair(fd);
    ws = new_ws(fd[0], -1, NIP46_WS_CLIENT, 0);
    assert(nip46_ws_upgrade(ws, "host\r\nX-Injected: yes", deadline(3000)) == EINVAL);
    destroy(ws, fd);
}

/* The expected errors must be detected using only these bytes, without EOF. */
static void test_rejected_frames(void)
{
    static const struct { uint8_t bytes[16]; size_t n; int error; } cases[] = {
        {{0xc1, 0x80}, 2, EPROTO}, /* RSV */
        {{0x81, 0}, 2, EPROTO}, /* no client mask */
        {{0x89, 0xfe}, 2, EPROTO}, /* oversized control */
        {{0x09, 0x80}, 2, EPROTO}, /* fragmented control */
        {{0x83, 0x80}, 2, EPROTO}, /* reserved data opcode */
        {{0x8b, 0x80}, 2, EPROTO}, /* reserved control opcode */
        {{0x80, 0x80}, 2, EPROTO}, /* orphan continuation */
        {{0x01, 0x80, MASK, 0x81, 0x80}, 8, EPROTO}, /* nested message */
        {{0x81, 0xfe, 0, 125, MASK}, 8, EPROTO}, /* nonminimal 16-bit length */
        {{0x81, 0xff, 0, 0, 0, 0, 0, 0, 0xff, 0xff, MASK}, 14, EPROTO},
        {{0x81, 0xff, 0x80, 0, 0, 0, 0, 0, 0, 0, MASK}, 14, EPROTO},
        {{0x88, 0x81, MASK, 0x12}, 7, EPROTO}, /* one-byte close */
        {{0x88, 0x82, MASK, 0x03 ^ 0x12, 0xed ^ 0x34}, 8, EPROTO}, /* reserved 1005 */
        {{0x88, 0x83, MASK, 0x03 ^ 0x12, 0xe8 ^ 0x34, 0xff ^ 0x56}, 9, EILSEQ},
        {{0x82, 0x82, MASK, 0xc0 ^ 0x12, 0xaf ^ 0x34}, 8, EILSEQ}, /* overlong UTF-8 */
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        int fd[2];
        Nip46Ws *ws = raw_server(fd, -1, 256, cases[i].bytes, cases[i].n);
        assert(recv_error(ws, 3000) == cases[i].error);
        uint8_t close_frame[] = {0x88, 2, 3, cases[i].error == EPROTO ? 0xea : 0xef};
        expect_bytes(fd[1], close_frame, sizeof close_frame);
        assert(recv_error(ws, 3000) == ENOTCONN);
        destroy(ws, fd);
    }
}

static void test_fragment_and_cancel(void)
{
    int wake[2], fd[2];
    assert(pipe(wake) == 0);
    /* Binary message with a multibyte UTF-8 code point crossing fragments. */
    const uint8_t first[] = {0x02, 0x82, MASK, 'a' ^ 0x12, 0xe2 ^ 0x34};
    Nip46Ws *ws = raw_server(fd, wake[0], 4, first, sizeof first);
    const uint8_t ping_then_partial[] = {0x89, 0x81, MASK, 'p' ^ 0x12,
        0x80, 0x82, MASK, 0x82 ^ 0x12};
    write_bytes(fd[1], ping_then_partial, sizeof ping_then_partial);
    assert(recv_error(ws, 30) == ETIMEDOUT);
    expect_bytes(fd[1], "\x8a\x01p", 3);
    const uint8_t last = 0xac ^ 0x34;
    write_bytes(fd[1], &last, 1);
    write_bytes(wake[1], "!", 1);
    assert(recv_error(ws, 3000) == ECANCELED); /* Both fds readable. */
    expect_bytes(wake[0], "!", 1); /* Codec did not drain the owner's wake. */
    expect_event(ws, NIP46_WS_TEXT, "a\xe2\x82\xac", 4);
    assert(shutdown(fd[1], SHUT_WR) == 0);
    assert(recv_error(ws, 3000) == ECONNRESET);
    destroy(ws, fd);
    assert(close(wake[0]) == 0 && close(wake[1]) == 0);
}

struct Client {
    Nip46Ws *ws;
    int fd;
    const uint8_t *large;
};

static void *client_main(void *arg)
{
    struct Client *c = arg;
    assert(nip46_ws_upgrade(c->ws, "[::1]:4846", deadline(3000)) == 0);
    expect_event(c->ws, NIP46_WS_TEXT, c->large, NIP46_WS_SERVER_SEND_MAX);
    assert(nip46_ws_send_ping(c->ws, "client ping", 11, deadline(3000)) == 0);
    assert(nip46_ws_send_text(c->ws, c->large, NIP46_WS_CLIENT_SEND_MAX, deadline(3000)) == 0);
    expect_event(c->ws, NIP46_WS_PONG, "client ping", 11);
    assert(nip46_ws_send_close(c->ws, 1000, "bye", 3, deadline(3000)) == 0);
    expect_event(c->ws, NIP46_WS_CLOSE, "\x03\xe8" "bye", 5);
    return NULL;
}

static void small_send_buffer(int fd)
{
    const int small = 4096;
    assert(setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &small, sizeof small) == 0);
}

static void test_roundtrip(void)
{
    size_t n = NIP46_WS_SERVER_SEND_MAX;
    uint8_t *message = malloc(n);
    assert(message);
    for (size_t i = 0; i < n; ++i)
        message[i] = (uint8_t)('a' + i % 23);
    int fd[2];
    pair(fd);
    small_send_buffer(fd[0]);
    small_send_buffer(fd[1]);
    Nip46Ws *server = new_ws(fd[0], -1, NIP46_WS_SERVER, NIP46_WS_CLIENT_SEND_MAX);
    struct Client client = {.ws = new_ws(fd[1], -1, NIP46_WS_CLIENT, n), .large = message};
    pthread_t thread;
    assert(pthread_create(&thread, NULL, client_main, &client) == 0);
    assert(nip46_ws_upgrade(server, NULL, deadline(3000)) == 0);
    assert(nip46_ws_check_send_size(NIP46_WS_SERVER, n) == 0);
    assert(nip46_ws_check_send_size(NIP46_WS_SERVER, n + 1) == EMSGSIZE);
    assert(nip46_ws_check_send_size(NIP46_WS_CLIENT, NIP46_WS_CLIENT_SEND_MAX) == 0);
    assert(nip46_ws_check_send_size(NIP46_WS_CLIENT, NIP46_WS_CLIENT_SEND_MAX + 1) == EMSGSIZE);
    assert(nip46_ws_send_text(server, message, n + 1, deadline(3000)) == EMSGSIZE);
    assert(nip46_ws_send_text(server, message, n, deadline(3000)) == 0);
    expect_event(server, NIP46_WS_TEXT, message, NIP46_WS_CLIENT_SEND_MAX);
    expect_event(server, NIP46_WS_CLOSE, "\x03\xe8" "bye", 5);
    assert(pthread_join(thread, NULL) == 0);
    nip46_ws_free(client.ws);
    destroy(server, fd);
    free(message);
}

struct Boundary { int fd; bool over; };

static void *boundary_writer(void *arg)
{
    struct Boundary *fixture = arg;
    int fd = fixture->fd;
    /* 512 KiB non-final frame, followed by an announced one-byte continuation. */
    const uint8_t head[] = {0x01, 0xff, 0, 0, 0, 0, 0, 8, 0, 0, MASK};
    write_bytes(fd, head, sizeof head);
    uint8_t chunk[4096];
    const uint8_t mask[] = {MASK};
    for (size_t i = 0; i < sizeof chunk; ++i)
        chunk[i] = 'x' ^ mask[i % 4];
    for (size_t i = 0; i < (512u << 10) / sizeof chunk; ++i)
        write_bytes(fd, chunk, sizeof chunk);
    const uint8_t more[] = {0x80, fixture->over ? 0x81 : 0x80, MASK};
    write_bytes(fd, more, sizeof more);
    return NULL;
}

static void test_oversize(void)
{
    int fd[2];
    Nip46Ws *ws = raw_server(fd, -1, 512u << 10, NULL, 0);
    pthread_t thread;
    struct Boundary fixture = {fd[1], false};
    assert(pthread_create(&thread, NULL, boundary_writer, &fixture) == 0);
    Nip46WsEvent event;
    const uint8_t *data;
    size_t len;
    assert(nip46_ws_recv(ws, &event, &data, &len, deadline(3000)) == 0);
    assert(event == NIP46_WS_TEXT && len == (512u << 10));
    for (size_t i = 0; i < len; ++i)
        assert(data[i] == 'x');
    assert(pthread_join(thread, NULL) == 0);
    fixture.over = true;
    assert(pthread_create(&thread, NULL, boundary_writer, &fixture) == 0);
    assert(recv_error(ws, 3000) == EMSGSIZE);
    assert(recv_error(ws, 3000) == ENOTCONN);
    assert(nip46_ws_send_text(ws, "notice", 6, deadline(3000)) == 0);
    expect_bytes(fd[1], "\x81\x06notice", 8);
    assert(nip46_ws_send_close(ws, 1009, NULL, 0, deadline(3000)) == 0);
    expect_bytes(fd[1], "\x88\x02\x03\xf1", 4);
    assert(pthread_join(thread, NULL) == 0);
    destroy(ws, fd);
}

static void *upgrade_server(void *arg)
{
    struct Client *s = arg;
    assert(nip46_ws_upgrade(s->ws, NULL, deadline(3000)) == 0);
    const uint8_t masked[] = {0x81, 0x80, MASK};
    assert(send(s->fd, masked, sizeof masked, 0) == (ssize_t)sizeof masked);
    return NULL;
}

static void test_client_mask_rejection(void)
{
    int fd[2];
    pair(fd);
    Nip46Ws *client = new_ws(fd[0], -1, NIP46_WS_CLIENT, 0);
    struct Client server = {.ws = new_ws(fd[1], -1, NIP46_WS_SERVER, 0), .fd = fd[1]};
    pthread_t thread;
    assert(pthread_create(&thread, NULL, upgrade_server, &server) == 0);
    assert(nip46_ws_upgrade(client, "host", deadline(3000)) == 0);
    assert(recv_error(client, 3000) == EPROTO);
    assert(pthread_join(thread, NULL) == 0);
    nip46_ws_free(server.ws);
    destroy(client, fd);
}

static void *cancelled_writer(void *arg)
{
    struct Client *s = arg;
    assert(nip46_ws_send_text(s->ws, s->large, NIP46_WS_SERVER_SEND_MAX, deadline(3000)) == ECANCELED);
    assert(nip46_ws_send_text(s->ws, NULL, 0, deadline(3000)) == ENOTCONN);
    return NULL;
}

static void test_write_cancel(void)
{
    int fd[2], wake[2];
    assert(pipe(wake) == 0);
    Nip46Ws *ws = raw_server(fd, wake[0], 0, NULL, 0);
    small_send_buffer(fd[0]);
    uint8_t *large = calloc(1, NIP46_WS_SERVER_SEND_MAX);
    assert(large);
    struct Client state = {.ws = ws, .large = large};
    pthread_t thread;
    assert(pthread_create(&thread, NULL, cancelled_writer, &state) == 0);
    expect_bytes(fd[1], "\x81\x7f\0\0\0\0\0\x02\0\0", 10);
    write_bytes(wake[1], "!", 1);
    assert(pthread_join(thread, NULL) == 0);
    destroy(ws, fd);
    assert(close(wake[0]) == 0 && close(wake[1]) == 0);
    free(large);
}

static void test_sigpipe(void)
{
    int fd[2];
    Nip46Ws *ws = raw_server(fd, -1, 0, NULL, 0);
    assert(close(fd[1]) == 0);
    assert(nip46_ws_send_text(ws, NULL, 0, deadline(3000)) == EPIPE);
    nip46_ws_free(ws);
    assert(close(fd[0]) == 0);
}

int main(void)
{
    test_handshake();
    test_rejected_frames();
    test_fragment_and_cancel();
    test_roundtrip();
    test_oversize();
    test_client_mask_rejection();
    test_write_cancel();
    test_sigpipe();
    puts("NIP-46 FIPS WebSocket codec tests passed");
    return 0;
}
