#ifndef NIP46_MSG_INTERNAL_H
#define NIP46_MSG_INTERNAL_H

#include "nostr/nip46/nip46_msg.h"

/* 0: valid request, 1: malformed request with only id retained, -1: no reply. */
int nip46_request_parse_deferred(const char *text, NostrNip46Request *out);

#endif
