#ifndef NOSTR_NIP17_PRIVATE_H
#define NOSTR_NIP17_PRIVATE_H

#include <nostr/nip17/nip17.h>

/* Shared by local unwrap and the facade. Not installed or exported. */
NostrEvent *nostr_nip17_parse_seal_plaintext(const char *json);
NostrEvent *nostr_nip17_parse_rumor_plaintext(const char *json);
bool nostr_nip17_names_recipient(NostrEvent *event, const char *pubkey);
bool nostr_nip17_rumor_matches(NostrEvent *rumor, NostrEvent *verified_seal, const char *recipient);

#endif
