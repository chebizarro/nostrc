#ifndef NOSTR_FACADE_INTERNAL_H
#define NOSTR_FACADE_INTERNAL_H

#include <nostr/facade.h>
#include "nostr-event.h"

int32_t nf_status(int32_t, const char *);
bool nf_relay_url(const char *);
NostrEvent *nf_parse_event(const char *json, bool require_signed);

#endif
