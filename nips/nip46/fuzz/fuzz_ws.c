#include "ws_parse.h"
#include "door_json.h"

#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!size)
        return 0;
    uint8_t flags = *data++;
    --size;
    Nip46WsRole role = flags & 1 ? NIP46_WS_SERVER : NIP46_WS_CLIENT;
    if (flags & 2) {
        char key[25];
        (void)nip46_ws_parse_http(role, (const char *)data, size,
            "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", key);
        return 0;
    }

    uint8_t msg[4096];
    Nip46WsRx rx = {.message = msg, .cap = sizeof msg, .header_len = 2,
                    .masked = role == NIP46_WS_SERVER};
    while (size) {
        size_t n;
        uint8_t *span = nip46_ws_rx_span(&rx, &n);
        size_t chunk = 1 + (size_t)(flags >> 2);
        if (n > chunk)
            n = chunk;
        if (n > size)
            n = size;
        memcpy(span, data, n);
        Nip46WsFrame frame;
        if (nip46_ws_rx_commit(&rx, n, &frame) || frame.opcode == NIP46_WS_CLOSE)
            break;
        if (frame.opcode == NIP46_WS_TEXT) {
            json_t *msg = door_parse(frame.data, frame.len);
            const char *verb = door_string(json_array_get(msg, 0));
            const char *sub, *author;
            int64_t since;
            if (verb && (!strcmp(verb, "REQ") || !strcmp(verb, "CLOSE"))) {
                int remove = !strcmp(verb, "CLOSE");
                if (door_subscription(msg, remove, &sub, &author, &since) && !remove &&
                    (!sub || !author || since < 0)) __builtin_trap();
            }
            json_decref(msg);
        }
        data += n;
        size -= n;
    }
    return 0;
}
