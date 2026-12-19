#include "ws_parse.h"

#include <errno.h>
#include <string.h>

typedef struct { const char *p; size_t n; } Slice;

static bool equal(Slice s, const char *literal)
{
    return strlen(literal) == s.n && memcmp(s.p, literal, s.n) == 0;
}

static bool iequal(Slice s, const char *lower)
{
    if (strlen(lower) != s.n)
        return false;
    for (size_t i = 0; i < s.n; ++i) {
        unsigned char c = (unsigned char)s.p[i];
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        if (c != (unsigned char)lower[i])
            return false;
    }
    return true;
}

static bool alnum_ascii(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool nip46_ws_valid_host(const char *host, size_t len)
{
    if (len == 0)
        return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)host[i];
        if (!alnum_ascii(c) && !(c && strchr("-._~%:[]!$&'()*+;=", c)))
            return false;
    }
    return true;
}

static Slice trim(Slice s)
{
    while (s.n && (*s.p == ' ' || *s.p == '\t')) {
        ++s.p;
        --s.n;
    }
    while (s.n && (s.p[s.n - 1] == ' ' || s.p[s.n - 1] == '\t'))
        --s.n;
    return s;
}

static bool has_token(Slice s, const char *name)
{
    while (s.n) {
        const char *comma = memchr(s.p, ',', s.n);
        size_t n = comma ? (size_t)(comma - s.p) : s.n;
        if (iequal(trim((Slice){s.p, n}), name))
            return true;
        if (!comma)
            break;
        s.p += n + 1;
        s.n -= n + 1;
    }
    return false;
}

static bool next_line(Slice *rest, Slice *line)
{
    const char *lf = memchr(rest->p, '\n', rest->n);
    if (!lf || lf == rest->p || lf[-1] != '\r')
        return false;
    *line = (Slice){rest->p, (size_t)(lf - rest->p) - 1};
    rest->p = lf + 1;
    rest->n -= line->n + 2;
    for (size_t i = 0; i < line->n; ++i) {
        unsigned char c = (unsigned char)line->p[i];
        if ((c < 0x20 && c != '\t') || c == 0x7f)
            return false;
    }
    return true;
}

static bool valid_key(Slice key)
{
    if (key.n != 24 || memcmp(key.p + 22, "==", 2) != 0)
        return false;
    /* A canonical base64 encoding of 16 bytes has four zero pad bits. */
    for (size_t i = 0; i < 22; ++i) {
        unsigned char c = (unsigned char)key.p[i];
        if (!alnum_ascii(c) && c != '+' && c != '/')
            return false;
    }
    return strchr("AQgw", key.p[21]) != NULL;
}

int nip46_ws_parse_http(Nip46WsRole role, const char *buf, size_t len,
                       const char *accept, char key[25])
{
    if (len > NIP46_WS_HTTP_MAX)
        return EMSGSIZE;
    bool server = role == NIP46_WS_SERVER;
    Slice rest = {buf, len}, line;
    if (!next_line(&rest, &line))
        return EPROTO;
    if (server ? !equal(line, "GET / HTTP/1.1")
               : (line.n < 13 || memcmp(line.p, "HTTP/1.1 101 ", 13) != 0))
        return EPROTO;

    bool upgrade = false, connection = false, value = false;
    bool host = false, version = false, length = false;
    while (next_line(&rest, &line)) {
        if (!line.n)
            return !rest.n && upgrade && connection && value && (!server || (host && version))
                ? 0 : EPROTO;
        const char *colon = memchr(line.p, ':', line.n);
        if (!colon || colon == line.p)
            return EPROTO;
        Slice name = {line.p, (size_t)(colon - line.p)};
        for (size_t i = 0; i < name.n; ++i) {
            unsigned char c = (unsigned char)name.p[i];
            if (!alnum_ascii(c) && !strchr("!#$%&'*+-.^_`|~", c))
                return EPROTO;
        }
        Slice v = trim((Slice){colon + 1, line.n - name.n - 1});
        if (iequal(name, "connection")) {
            connection |= has_token(v, "upgrade");
        } else if (iequal(name, "upgrade")) {
            if (!server && (upgrade || !iequal(v, "websocket")))
                return EPROTO;
            upgrade |= server ? has_token(v, "websocket") : true;
        } else if (server && iequal(name, "host")) {
            if (host || !nip46_ws_valid_host(v.p, v.n))
                return EPROTO;
            host = true;
        } else if (server && iequal(name, "sec-websocket-version")) {
            if (version || !equal(v, "13"))
                return EPROTO;
            version = true;
        } else if (server && iequal(name, "sec-websocket-key")) {
            if (value || !valid_key(v))
                return EPROTO;
            memcpy(key, v.p, 24);
            key[24] = '\0';
            value = true;
        } else if (!server && iequal(name, "sec-websocket-accept")) {
            if (value || !equal(v, accept))
                return EPROTO;
            value = true;
        } else if (iequal(name, "content-length")) {
            if (length || !equal(v, "0"))
                return EPROTO;
            length = true;
        } else if (iequal(name, "transfer-encoding") ||
                   (!server && (iequal(name, "sec-websocket-extensions") ||
                                iequal(name, "sec-websocket-protocol")))) {
            return EPROTO;
        }
    }
    return EPROTO;
}

bool nip46_ws_valid_utf8(const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len;) {
        unsigned c = data[i++], extra, min, max = 0xbf;
        if (c < 0x80)
            continue;
        if (c >= 0xc2 && c <= 0xdf) {
            extra = 1;
            min = 0x80;
        } else if (c >= 0xe0 && c <= 0xef) {
            extra = 2;
            min = c == 0xe0 ? 0xa0 : 0x80;
            if (c == 0xed)
                max = 0x9f;
        } else if (c >= 0xf0 && c <= 0xf4) {
            extra = 3;
            min = c == 0xf0 ? 0x90 : 0x80;
            if (c == 0xf4)
                max = 0x8f;
        } else {
            return false;
        }
        if (len - i < extra || data[i] < min || data[i] > max)
            return false;
        for (++i; --extra; ++i)
            if ((data[i] & 0xc0) != 0x80)
                return false;
    }
    return true;
}

int nip46_ws_validate_close(const uint8_t *data, size_t len)
{
    if (!len)
        return 0;
    if (len < 2 || len > 125)
        return EPROTO;
    unsigned code = ((unsigned)data[0] << 8) | data[1];
    if (!((code >= 1000 && code <= 1014 && code != 1004 && code != 1005 && code != 1006)
          || (code >= 3000 && code <= 4999)))
        return EPROTO;
    return nip46_ws_valid_utf8(data + 2, len - 2) ? 0 : EILSEQ;
}

static bool control(const Nip46WsRx *rx)
{
    return (rx->header[0] & 8) != 0;
}

static uint8_t *payload(const Nip46WsRx *rx)
{
    return rx->message ? rx->message + rx->total : NULL;
}

uint8_t *nip46_ws_rx_span(Nip46WsRx *rx, size_t *len)
{
    if (rx->header_used < rx->header_len) {
        *len = rx->header_len - rx->header_used;
        return rx->header + rx->header_used;
    }
    *len = rx->frame_len - rx->frame_used;
    return (control(rx) ? rx->control : payload(rx)) + rx->frame_used;
}

static int read_frame_header(Nip46WsRx *rx)
{
    uint8_t first = rx->header[0], second = rx->header[1];
    unsigned opcode = first & 15, short_len = second & 127;
    if ((first & 0x70) || ((second & 0x80) != 0) != rx->masked)
        return EPROTO;
    if (control(rx)) {
        if (!(first & 0x80) || short_len > 125 || opcode > NIP46_WS_PONG)
            return EPROTO;
    } else if (opcode > NIP46_WS_BINARY || ((opcode == 0) != rx->fragmented)) {
        return EPROTO;
    }
    size_t ext = short_len == 127 ? 8 : short_len == 126 ? 2 : 0;
    rx->header_len = 2 + ext + (rx->masked ? 4 : 0);
    if (rx->header_used < rx->header_len)
        return 0;
    uint64_t n = short_len;
    if (ext) {
        n = 0;
        for (size_t i = 0; i < ext; ++i)
            n = (n << 8) | rx->header[2 + i];
        if ((n >> 63) || n < (ext == 8 ? 65536u : 126u))
            return EPROTO;
    }
    if (!control(rx) && n > rx->cap - rx->total)
        return EMSGSIZE;
    rx->frame_len = (size_t)n;
    return 0;
}

int nip46_ws_rx_commit(Nip46WsRx *rx, size_t len, Nip46WsFrame *frame)
{
    frame->opcode = 0;
    bool ctrl = control(rx);
    uint8_t *data = ctrl ? rx->control : payload(rx);
    if (rx->header_used < rx->header_len) {
        rx->header_used += len;
        if (rx->header_used < rx->header_len)
            return 0;
        int rc = read_frame_header(rx);
        if (rc || rx->header_used < rx->header_len || rx->frame_len)
            return rc;
    } else {
        if (rx->masked) {
            const uint8_t *mask = rx->header + rx->header_len - 4;
            for (size_t i = rx->frame_used; i < rx->frame_used + len; ++i)
                data[i] ^= mask[i % 4];
        }
        rx->frame_used += len;
        if (rx->frame_used < rx->frame_len)
            return 0;
    }
    if (ctrl) {
        unsigned opcode = rx->header[0] & 15;
        if (opcode == NIP46_WS_CLOSE) {
            int rc = nip46_ws_validate_close(data, rx->frame_len);
            if (rc)
                return rc;
        }
        *frame = (Nip46WsFrame){opcode, data, rx->frame_len};
    } else {
        rx->total += rx->frame_len;
        rx->fragmented = !(rx->header[0] & 0x80);
        if (!rx->fragmented) {
            if (!nip46_ws_valid_utf8(rx->message, rx->total))
                return EILSEQ;
            *frame = (Nip46WsFrame){NIP46_WS_TEXT, rx->message, rx->total};
            rx->total = 0;
        }
    }
    rx->header_used = rx->frame_used = rx->frame_len = 0;
    rx->header_len = 2;
    return 0;
}
