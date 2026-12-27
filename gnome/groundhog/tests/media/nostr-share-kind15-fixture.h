/* Captured from nostr-share 0.1.0 at nostrc c83dc00fc, independently of
 * Groundhog's attachment implementation. In nostr-share's
 * /nostr-share/private/upload-unlinked case (the first, permissive server),
 * run ns_share_resolve() and ns_share_build() after ns_share_upload().
 * Capture NsPost.unsigned_json, FakeBlossom.body (the actual PUT body), and
 * NsFile.bytes (the test JPEG after stripping). Only throwaway keys and a
 * loopback Blossom server were used. The original rumor is unmodified;
 * the receiver test redirects the old loopback port to its own fixture.
 */
#ifndef GH_TEST_NOSTR_SHARE_KIND15_FIXTURE_H
#define GH_TEST_NOSTR_SHARE_KIND15_FIXTURE_H

static const char nostr_share_rumor[] =
  "{\"id\":\"cada23fcf09b3a66334e3bdde57a451f1871796850d0bc9d38c05136f2b52e34\",\"pu"
  "bkey\":\"2fc967c257c8ce535383d9e53923a8420d5558a11735afb6a5c7b494e418ac1b\",\"cr"
  "eated_at\":1798394908,\"kind\":15,\"tags\":[[\"p\",\"75ed5cb7a12ac8f0f9ef0e3d1fab4b9"
  "6dbef0d3a6b9a406d99b167def036b7b4\"],[\"file-type\",\"image/jpeg\"],[\"encryption-"
  "algorithm\",\"aes-gcm\"],[\"decryption-key\",\"28c736b9b030356b7398b3c0f83be430c5d"
  "da2e71d9abd50d6e1f15c7e1dd91a\"],[\"decryption-nonce\",\"dee5e191ba5a09f3ad823d5"
  "e\"],[\"x\",\"4138156da386b66f51052345b0730903da0e7b0b08c074a44f5aea5a08bea972\"]"
  ",[\"ox\",\"33121d3812188cf03ccc8e0bf7b623daa092c6a18bddc0f6db95db04eb82a0f9\"],["
  "\"size\",\"45\"],[\"dim\",\"32x16\"]],\"content\":\"http://127.0.0.1:55353/4138156da386"
  "b66f51052345b0730903da0e7b0b08c074a44f5aea5a08bea972\"}";

static const char nostr_share_cipher_b64[] = "4/ozfwUlljNw/FVvIBYaEXx93vPY/FzLmcgXJ23INZ8wxxBLM0utBFRQUMYB";
static const char nostr_share_plain_b64[] = "/9j/wAALCAAQACABAREA/9oACAEBAAA/ABI0/9k=";

#endif
