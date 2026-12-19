#ifndef NIP46_FIPS_WS_PARSE_H
#define NIP46_FIPS_WS_PARSE_H

#include "ws_codec.h"
#include <stdbool.h>

/* Pure parsers shared by the stream codec and the fuzzer. */
int nip46_ws_parse_http(Nip46WsRole role, const char *buf, size_t len,
                       const char *accept, char key[25]);
bool nip46_ws_valid_host(const char *host, size_t len);
bool nip46_ws_valid_utf8(const uint8_t *data, size_t len);
int nip46_ws_validate_close(const uint8_t *data, size_t len);

enum { NIP46_WS_BINARY = 2, NIP46_WS_PING = 9 };
typedef struct {
    uint8_t *message;
    size_t cap, total;
    bool masked, fragmented;
    uint8_t header[14], control[125];
    size_t header_used, header_len, frame_used, frame_len;
} Nip46WsRx;

typedef struct {
    unsigned opcode; /* Zero when no event has completed. */
    const uint8_t *data;
    size_t len;
} Nip46WsFrame;

/* Initialize with header_len=2, a caller-owned cap-byte message area, and masked
 * set for server input. Commit only bytes written into the current span, then
 * get the next span. Spans are never empty. Stop on error. */
uint8_t *nip46_ws_rx_span(Nip46WsRx *rx, size_t *len);
int nip46_ws_rx_commit(Nip46WsRx *rx, size_t len, Nip46WsFrame *frame);

#endif
