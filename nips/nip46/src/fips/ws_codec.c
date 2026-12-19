#include "ws_parse.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include <openssl/evp.h>
#include <openssl/rand.h>

#ifdef __linux__
#define WS_SEND_FLAGS MSG_NOSIGNAL
#else
#define WS_SEND_FLAGS 0
#endif

struct Nip46Ws {
    int fd, wake_fd;
    Nip46WsRole role;
    enum { WS_NEW, WS_OPEN, WS_DEAD } state;
    bool close_sent, oversized;
    Nip46WsRx rx;
};

int nip46_ws_new(Nip46Ws **out, int fd, int wake_fd, Nip46WsRole role,
                 size_t message_cap)
{
    if (!out)
        return EINVAL;
    *out = NULL;
    if (fd < 0 || wake_fd < -1 || wake_fd == fd ||
        (role != NIP46_WS_SERVER && role != NIP46_WS_CLIENT))
        return EINVAL;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0)
        return errno;
    if (!(flags & O_NONBLOCK))
        return EINVAL;
#ifdef __APPLE__
    const int yes = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof yes) != 0)
        return errno;
#endif
    Nip46Ws *ws = calloc(1, sizeof *ws);
    if (!ws)
        return ENOMEM;
    if (message_cap && !(ws->rx.message = malloc(message_cap))) {
        free(ws);
        return ENOMEM;
    }
    ws->fd = fd;
    ws->wake_fd = wake_fd;
    ws->role = role;
    ws->rx.cap = message_cap;
    ws->rx.header_len = 2;
    ws->rx.masked = role == NIP46_WS_SERVER;
    *out = ws;
    return 0;
}

void nip46_ws_free(Nip46Ws *ws)
{
    if (ws) {
        free(ws->rx.message);
        free(ws);
    }
}

static int time_left(struct timespec deadline, int *ms)
{
    if (deadline.tv_nsec < 0 || deadline.tv_nsec >= 1000000000L)
        return EINVAL;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return errno;
    if (deadline.tv_sec < now.tv_sec ||
        (deadline.tv_sec == now.tv_sec && deadline.tv_nsec <= now.tv_nsec))
        return ETIMEDOUT;
    time_t sec = deadline.tv_sec - now.tv_sec;
    long ns = deadline.tv_nsec - now.tv_nsec;
    if (ns < 0) {
        --sec;
        ns += 1000000000L;
    }
    *ms = sec >= INT_MAX / 1000 ? INT_MAX : (int)(sec * 1000 + (ns + 999999) / 1000000);
    return 0;
}

static int wait_ready(Nip46Ws *ws, short events, struct timespec deadline)
{
    struct pollfd p[] = {{ws->fd, events, 0}, {ws->wake_fd, POLLIN, 0}};
    for (;;) {
        int ms, rc = time_left(deadline, &ms);
        if (rc)
            return rc;
        int n = poll(p, 2, ms);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return errno;
        }
        if ((p[0].revents | p[1].revents) & POLLNVAL)
            return EBADF;
        if (p[1].revents)
            return ECANCELED;
        if (n)
            return time_left(deadline, &ms);
    }
}

/* One nonblocking read, or a bounded readiness wait. Never retries an offset
 * after reporting progress; the caller owns the offset or parser state. */
static int read_some(Nip46Ws *ws, void *data, size_t len, int flags,
                     struct timespec deadline, size_t *got)
{
    for (;;) {
        int rc = wait_ready(ws, POLLIN, deadline);
        if (rc)
            return rc;
        ssize_t n = recv(ws->fd, data, len, flags);
        if (n > 0) {
            *got = (size_t)n;
            return 0;
        }
        if (n == 0)
            return ECONNRESET;
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
            return errno;
    }
}

static int write_all(Nip46Ws *ws, const void *data, size_t len, struct timespec deadline)
{
    const uint8_t *bytes = data;
    for (size_t off = 0; off < len;) {
        int rc = wait_ready(ws, POLLOUT, deadline);
        if (rc)
            return rc;
        ssize_t n = send(ws->fd, bytes + off, len - off, WS_SEND_FLAGS);
        if (n > 0)
            off += (size_t)n;
        else if (n == 0)
            return EPIPE;
        else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
            return errno;
    }
    return 0;
}

static int read_http(Nip46Ws *ws, char http[NIP46_WS_HTTP_MAX], size_t *len,
                     struct timespec deadline)
{
    /* Peek to find the end of the header without consuming any frame bytes.
     * Only this owner reads the fd, so the following reads consume that prefix. */
    for (size_t used = 0; used < NIP46_WS_HTTP_MAX;) {
        size_t peeked;
        int rc = read_some(ws, http + used, NIP46_WS_HTTP_MAX - used, MSG_PEEK,
                           deadline, &peeked);
        if (rc)
            return rc;
        size_t end = used + peeked;
        bool complete = false;
        for (size_t i = used >= 3 ? used - 3 : 0; i + 4 <= end; ++i) {
            if (memcmp(http + i, "\r\n\r\n", 4) == 0) {
                complete = true;
                end = i + 4;
                break;
            }
        }
        while (used < end) {
            size_t got;
            rc = read_some(ws, http + used, end - used, 0, deadline, &got);
            if (rc)
                return rc;
            used += got;
        }
        if (complete) {
            *len = used;
            return 0;
        }
    }
    return EMSGSIZE;
}

static int make_accept(const char key[25], char accept[29])
{
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    unsigned char digest[20], input[24 + sizeof guid - 1];
    memcpy(input, key, 24);
    memcpy(input + 24, guid, sizeof guid - 1);
    unsigned n;
    if (EVP_Digest(input, sizeof input, digest, &n, EVP_sha1(), NULL) != 1 || n != sizeof digest)
        return EIO;
    return EVP_EncodeBlock((unsigned char *)accept, digest, sizeof digest) == 28 ? 0 : EIO;
}

int nip46_ws_upgrade(Nip46Ws *ws, const char *host, struct timespec deadline)
{
    if (!ws || ws->state != WS_NEW)
        return EINVAL;
    char http[NIP46_WS_HTTP_MAX + 1], key[25], accept[29];
    size_t len;
    int rc;
    ws->state = WS_DEAD;
    if (ws->role == NIP46_WS_CLIENT) {
        unsigned char nonce[16];
        size_t host_len = host ? strnlen(host, NIP46_WS_HTTP_MAX) : 0;
        if (!host_len)
            return EINVAL;
        if (host_len == NIP46_WS_HTTP_MAX)
            return EMSGSIZE;
        if (!nip46_ws_valid_host(host, host_len))
            return EINVAL;
        if (RAND_bytes(nonce, sizeof nonce) != 1 ||
            EVP_EncodeBlock((unsigned char *)key, nonce, sizeof nonce) != 24)
            return EIO;
        rc = make_accept(key, accept);
        if (rc)
            return rc;
        int n = snprintf(http, sizeof http,
            "GET / HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: %s\r\n\r\n", host, key);
        if (n < 0 || (size_t)n > NIP46_WS_HTTP_MAX)
            return EMSGSIZE;
        rc = write_all(ws, http, (size_t)n, deadline);
        if (!rc)
            rc = read_http(ws, http, &len, deadline);
        if (!rc)
            rc = nip46_ws_parse_http(ws->role, http, len, accept, NULL);
    } else {
        if (host)
            return EINVAL;
        rc = read_http(ws, http, &len, deadline);
        if (!rc)
            rc = nip46_ws_parse_http(ws->role, http, len, NULL, key);
        if (!rc)
            rc = make_accept(key, accept);
        if (!rc) {
            int n = snprintf(http, sizeof http, "HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", accept);
            if (n < 0 || (size_t)n > NIP46_WS_HTTP_MAX)
                return EIO;
            rc = write_all(ws, http, (size_t)n, deadline);
        }
    }
    if (!rc)
        ws->state = WS_OPEN;
    return rc;
}

static size_t frame_header(uint8_t h[14], uint8_t opcode, size_t len)
{
    h[0] = 0x80 | opcode;
    h[1] = 0;
    size_t n = 2;
    if (len < 126) {
        h[1] = (uint8_t)len;
    } else {
        size_t ext = len <= UINT16_MAX ? 2 : 8;
        h[1] = ext == 2 ? 126 : 127;
        for (size_t i = ext; i > 0; --i)
            h[n++] = (uint8_t)((uint64_t)len >> ((i - 1) * 8));
    }
    return n;
}

static int write_frame(Nip46Ws *ws, uint8_t opcode, const void *data, size_t len,
                       struct timespec deadline)
{
    uint8_t h[14], mask[4];
    size_t n = frame_header(h, opcode, len);
    bool masked = ws->role == NIP46_WS_CLIENT;
    int rc = 0;
    if (masked) {
        if (RAND_bytes(mask, sizeof mask) != 1) {
            ws->state = WS_DEAD;
            return EIO;
        }
        h[1] |= 0x80;
        memcpy(h + n, mask, sizeof mask);
        n += sizeof mask;
    }
    rc = write_all(ws, h, n, deadline);
    if (!rc && !masked)
        rc = write_all(ws, data, len, deadline);
    if (masked) {
        const uint8_t *src = data;
        uint8_t chunk[4096];
        for (size_t off = 0; !rc && off < len;) {
            size_t count = len - off < sizeof chunk ? len - off : sizeof chunk;
            for (size_t i = 0; i < count; ++i)
                chunk[i] = src[off + i] ^ mask[(off + i) % sizeof mask];
            rc = write_all(ws, chunk, count, deadline);
            off += count;
        }
    }
    if (rc)
        ws->state = WS_DEAD;
    else if (opcode == NIP46_WS_CLOSE)
        ws->close_sent = true;
    return rc;
}

int nip46_ws_check_send_size(Nip46WsRole role, size_t len)
{
    switch (role) {
    case NIP46_WS_SERVER: return len <= NIP46_WS_SERVER_SEND_MAX ? 0 : EMSGSIZE;
    case NIP46_WS_CLIENT: return len <= NIP46_WS_CLIENT_SEND_MAX ? 0 : EMSGSIZE;
    default: return EINVAL;
    }
}

int nip46_ws_send_text(Nip46Ws *ws, const void *data, size_t len, struct timespec deadline)
{
    if (!ws || (!data && len))
        return EINVAL;
    if (ws->state != WS_OPEN || ws->close_sent)
        return ENOTCONN;
    int rc = nip46_ws_check_send_size(ws->role, len);
    if (rc)
        return rc;
    if (!nip46_ws_valid_utf8(data, len))
        return EILSEQ;
    return write_frame(ws, NIP46_WS_TEXT, data, len, deadline);
}

int nip46_ws_send_ping(Nip46Ws *ws, const void *data, size_t len, struct timespec deadline)
{
    if (!ws || (!data && len))
        return EINVAL;
    if (ws->state != WS_OPEN || ws->close_sent || ws->oversized)
        return ENOTCONN;
    if (len > 125)
        return EMSGSIZE;
    return write_frame(ws, NIP46_WS_PING, data, len, deadline);
}

int nip46_ws_send_close(Nip46Ws *ws, uint16_t code, const void *reason, size_t len,
                        struct timespec deadline)
{
    if (!ws || (len && (!reason || !code)) || len > 123)
        return EINVAL;
    if (ws->state != WS_OPEN || ws->close_sent)
        return ENOTCONN;
    uint8_t body[125] = {(uint8_t)(code >> 8), (uint8_t)code};
    if (len)
        memcpy(body + 2, reason, len);
    size_t n = code ? len + 2 : 0;
    int rc = nip46_ws_validate_close(body, n);
    if (rc)
        return rc;
    return write_frame(ws, NIP46_WS_CLOSE, body, n, deadline);
}

int nip46_ws_encode(Nip46Ws *ws, Nip46WsEvent opcode, const void *data, size_t len,
                    uint8_t **out, size_t *out_len)
{
    if ((!data && len) || !out || !out_len || ws->state != WS_OPEN)
        return EINVAL;
    if (opcode == NIP46_WS_TEXT) {
        int rc = nip46_ws_check_send_size(ws->role, len);
        if (rc) return rc;
        if (!nip46_ws_valid_utf8(data, len)) return EILSEQ;
    } else if (opcode != NIP46_WS_PING && opcode != NIP46_WS_PONG && opcode != NIP46_WS_CLOSE) {
        return EINVAL;
    } else if (len > 125) {
        return EMSGSIZE;
    } else if (opcode == NIP46_WS_CLOSE && nip46_ws_validate_close(data, len)) {
        return EPROTO;
    }
    uint8_t h[14];
    size_t n = frame_header(h, opcode, len);
    bool masked = ws->role == NIP46_WS_CLIENT;
    if (masked) {
        if (RAND_bytes(h + n, 4) != 1) return EIO;
        n += 4;
        h[1] |= 0x80;
    }
    uint8_t *frame = malloc(n + len);
    if (!frame) return ENOMEM;
    memcpy(frame, h, n);
    const uint8_t *in = data;
    for (size_t i = 0; i < len; ++i)
        frame[n + i] = in[i] ^ (masked ? h[n - 4 + i % 4] : 0);
    *out = frame;
    *out_len = n + len;
    return 0;
}

int nip46_ws_try_send(Nip46Ws *ws, const uint8_t *frame, size_t len, size_t *off)
{
    if (*off == len) return 0;
    ssize_t n = send(ws->fd, frame + *off, len - *off, WS_SEND_FLAGS);
    if (n > 0) {
        *off += (size_t)n;
        return *off == len ? 0 : EAGAIN;
    }
    if (n == 0) return EPIPE;
    return errno == EINTR || errno == EWOULDBLOCK ? EAGAIN : errno;
}

int nip46_ws_try_recv(Nip46Ws *ws, Nip46WsEvent *event, const uint8_t **data, size_t *len)
{
    if (ws->state != WS_OPEN || ws->oversized) return ENOTCONN;
    /* Yield to writes and deadlines even with continuous fragmented input. */
    for (unsigned i = 0; i < 32; ++i) {
        size_t want;
        uint8_t *span = nip46_ws_rx_span(&ws->rx, &want);
        ssize_t n = recv(ws->fd, span, want > 16384 ? 16384 : want, 0);
        if (n == 0) return ECONNRESET;
        if (n < 0) return errno == EINTR || errno == EWOULDBLOCK ? EAGAIN : errno;
        Nip46WsFrame frame;
        int rc = nip46_ws_rx_commit(&ws->rx, (size_t)n, &frame);
        if (rc == EMSGSIZE) ws->oversized = true;
        if (rc) return rc;
        if (frame.opcode) {
            *event = (Nip46WsEvent)frame.opcode;
            *data = frame.data;
            *len = frame.len;
            return 0;
        }
    }
    return EAGAIN;
}

int nip46_ws_recv(Nip46Ws *ws, Nip46WsEvent *event, const uint8_t **data,
                  size_t *len, struct timespec deadline)
{
    if (!ws || !event || !data || !len)
        return EINVAL;
    if (ws->state != WS_OPEN || ws->oversized)
        return ENOTCONN;
    for (;;) {
        size_t want, got;
        uint8_t *span = nip46_ws_rx_span(&ws->rx, &want);
        int rc = read_some(ws, span, want > 16384 ? 16384 : want, 0, deadline, &got);
        if (rc) {
            if (rc != ETIMEDOUT && rc != ECANCELED)
                ws->state = WS_DEAD;
            return rc;
        }
        Nip46WsFrame frame;
        rc = nip46_ws_rx_commit(&ws->rx, got, &frame);
        if (rc == EMSGSIZE) {
            ws->oversized = true;
            return rc;
        }
        if (rc) {
            if (!ws->close_sent)
                (void)nip46_ws_send_close(ws, rc == EILSEQ ? 1007 : 1002, NULL, 0, deadline);
            ws->state = WS_DEAD;
            return rc;
        }
        if (!frame.opcode)
            continue;
        if (frame.opcode == NIP46_WS_PING) {
            rc = write_frame(ws, NIP46_WS_PONG, frame.data, frame.len, deadline);
            if (rc)
                return rc;
            continue;
        }
        if (frame.opcode == NIP46_WS_CLOSE) {
            if (!ws->close_sent)
                rc = write_frame(ws, NIP46_WS_CLOSE, frame.data, frame.len, deadline);
            ws->state = WS_DEAD;
            if (rc)
                return rc;
        } else if (frame.opcode == NIP46_WS_TEXT && ws->close_sent) {
            continue;
        }
        *event = (Nip46WsEvent)frame.opcode;
        *data = frame.data;
        *len = frame.len;
        return 0;
    }
}
