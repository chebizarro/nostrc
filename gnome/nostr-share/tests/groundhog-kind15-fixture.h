/* Captured from Groundhog 0.15.0 (unreleased) at nostrc 2d56cd723: one
 * upload through Groundhog's own attachment path (gh_attachment_prepare,
 * AES-256-GCM, Blossom PUT) in test-groundhog-blossom against its loopback
 * Blossom fixture, then gh_nip17_file_rumor_new(). Holds the unmodified
 * kind-15 rumor, the PUT body as the server stored it, and the stripped
 * plaintext. Throwaway keys only. nostr-share opens it with its own code.
 */
#ifndef NS_TEST_GROUNDHOG_KIND15_FIXTURE_H
#define NS_TEST_GROUNDHOG_KIND15_FIXTURE_H

static const char groundhog_rumor[] =
  "{\"id\":\"3390de2861c4a23bd5c2f852b3f631489be4db3bc4edf93981d53867421b0d17\""
  ",\"pubkey\":\"79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f817"
  "98\",\"created_at\":1700000000,\"kind\":15,\"tags\":[[\"p\",\"c6047f9441ed7d"
  "6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5\"],[\"file-type\",\"image"
  "/jpeg\"],[\"encryption-algorithm\",\"aes-gcm\"],[\"decryption-key\",\"04c249"
  "78a760d418931f0f1da4100f0c48d33e26b1f8b67b13f9134e59775fdb\"],[\"decryption-"
  "nonce\",\"7754cc65b3a3a0a8578a5853\"],[\"x\",\"67cb94b1f14862c54c22bd02c1d40"
  "fa3e36f3f5c485f54cbdcaf26355f572784\"],[\"ox\",\"3203f897523ec96c63798e1862b"
  "0f5f5376a3ad6089f0e00c520033285d05d9c\"],[\"size\",\"111\"],[\"dim\",\"1024x"
  "768\"]],\"content\":\"http://127.0.0.1:55352/67cb94b1f14862c54c22bd02c1d40fa"
  "3e36f3f5c485f54cbdcaf26355f572784\"}";

static const char groundhog_cipher_b64[] =
  "7q7sNIcdtZfpBD9FULQke7z6omkhOIO99D5g6tNMwcwwWCC+Z5yntFugdDugpcMtxg/g4eDhNH/d"
  "1vWY5VDUSuqVJhisK4I5NEvzVZlMN+G2wdm7iKz0vsNfiXnlLYFJ4AqUMpRhnNsnALmXaOxv";

static const char groundhog_plain_b64[] =
  "/9j/wAALCAMABAABAREA/9oACAEBAAA/AGxOdJITJSIuMaHNE74S7UJpZs4k/CPX2o0gl2FqBpVu"
  "worUAxNoKNRXHjxd7m5ewEqREV9dO1E+wlOkFq1u5TiUEdAo/9k=";

#endif
