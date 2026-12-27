/* NIP-42 helpers shared by the relay session (relay_auth.c) and the
 * transport-neutral session (auth_session.c), so both build and verify
 * AUTH events the same way (nostrc-090as). */
#ifndef NOSTR_AUTH_PRIVATE_H
#define NOSTR_AUTH_PRIVATE_H

#include "nostr-event.h"

#include <stddef.h>
#include <stdint.h>

#define NOSTR_AUTH_MAX_SKEW_SECONDS 600
#define NOSTR_AUTH_REQUIRED_PREFIX "auth-required:"

/* The first value of the tags named @key; *@count: how many there are. */
const char *nostr_auth_tag_value(const NostrEvent *ev, const char *key, size_t *count);

/* NULL when @ev is a valid answer to (@url, @challenge): kind 22242, valid
 * id and signature, one relay tag naming @url (a trailing '/' aside), one
 * challenge tag equal to @challenge, created_at within
 * NOSTR_AUTH_MAX_SKEW_SECONDS of now and, if given, @expected_pubkey.
 * Otherwise why not. Fills @id_out (65 bytes) once the id is computed. */
const char *nostr_auth_event_problem(const NostrEvent *ev, const char *url,
                                     const char *challenge, const char *expected_pubkey,
                                     char id_out[65]);

/* The unsigned kind-22242 template: created_at now, empty content, tags
 * ["relay",url], ["challenge",challenge], ["nonce",<nonce>], pubkey only if
 * @expected_pubkey. NULL on allocation failure. */
NostrEvent *nostr_auth_template_new(const char *url, const char *challenge, uint64_t nonce,
                                    const char *expected_pubkey);

#endif
