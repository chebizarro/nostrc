/* SPDX-License-Identifier: MIT
 * Crypto-only NIP-46 client for test_live_sub_daemon.py (nostrc-c8rjw): it
 * seals requests and opens replies, and knows nothing about relays or timing.
 *   req <id> <created_at>  -> signed kind 24133 ping event
 *   open <content>         -> decrypted reply
 */
#include "test_check.h"
#include <nostr-event.h>
#include <nostr-keys.h>
#include <nostr-tag.h>
#include <nostr/nip44/nip44.h>
#include <sodium.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void unhex(const char *hex, uint8_t out[32]) {
  size_t n = 0;
  CHECK(sodium_hex2bin(out, 32, hex, strlen(hex), NULL, &n, NULL) == 0 && n == 32);
}

int main(int argc, char **argv) {
  CHECK(argc == 2 && sodium_init() >= 0); /* argv[1]: bunker secret, hex */
  char *secret = nostr_key_generate_private();
  char *pubkey = nostr_key_get_public(secret);
  char *bunker = nostr_key_get_public(argv[1]);
  CHECK(secret && pubkey && bunker);
  uint8_t sk[32], bunker_pk[32];
  unhex(secret, sk);
  unhex(bunker, bunker_pk);
  printf("%s %s\n", pubkey, bunker);
  fflush(stdout);

  static char line[65536], text[65536];
  while (fgets(line, sizeof(line), stdin)) {
    line[strcspn(line, "\n")] = '\0';
    char id[64];
    long long created_at;
    if (sscanf(line, "req %63s %lld", id, &created_at) == 2) {
      snprintf(text, sizeof(text), "{\"id\":\"%s\",\"method\":\"ping\",\"params\":[]}", id);
      char *sealed = NULL;
      CHECK(nostr_nip44_encrypt_v2(sk, bunker_pk, (const uint8_t *)text, strlen(text),
                                   &sealed) == 0 && sealed);
      NostrEvent *event = nostr_event_new();
      nostr_event_set_kind(event, 24133);
      nostr_event_set_created_at(event, created_at);
      nostr_event_set_content(event, sealed);
      NostrTags *tags = nostr_tags_new(0);
      nostr_tags_append(tags, nostr_tag_new("p", bunker, NULL));
      nostr_event_set_tags(event, tags);
      CHECK(nostr_event_sign(event, secret) == 0);
      char *json = nostr_event_serialize_compact(event);
      CHECK(json);
      puts(json);
      free(json);
      nostr_event_free(event);
      free(sealed);
    } else if (strncmp(line, "open ", 5) == 0) {
      uint8_t *plain = NULL;
      size_t len = 0;
      CHECK(nostr_nip44_decrypt_v2(sk, bunker_pk, line + 5, &plain, &len) == 0 && plain);
      printf("%.*s\n", (int)len, (const char *)plain);
      free(plain);
    } else {
      CHECK(!"unknown command");
    }
    fflush(stdout);
  }
  free(secret);
  free(pubkey);
  free(bunker);
  return 0;
}
