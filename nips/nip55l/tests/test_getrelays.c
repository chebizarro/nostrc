/* GetRelays: exercises the file+normalise path with a scoped XDG_CONFIG_HOME
 * (so the real user's relays.conf is never touched) plus the direct helpers
 * for edge cases the D-Bus dispatch also uses.
 *
 * Asserts:
 *   - Absent config → NOT_FOUND (never a stub "[]" or a network fetch).
 *   - Valid config → JSON array in read order, lowercased scheme/host, bare
 *     trailing "/" dropped, duplicates removed.
 *   - Malformed config → INVALID_JSON.
 *   - relays_from_list refuses non-relay URLs and returns NOT_FOUND for an
 *     empty list.
 */
#include "nostr/nip55l/signer_ops.h"
#include "nostr/nip55l/error.h"

#include <glib.h>
#include <glib/gstdio.h>
#ifdef _WIN32
#include <glib/gwin32.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nostrc-test-env.h"

/* Always-on check: CHECK() vanishes under -DNDEBUG (Release/RelWithDebInfo),
 * which silently skipped every check and tripped -Werror unused warnings
 * (nostrc-llh3, nostrc-vul2). */
#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); \
  } } while (0)

static char *scratch, *config, *dir, *path;

static void set_scratch(void) {
  scratch = g_dir_make_tmp("nip55l_relays_XXXXXX", NULL);
  CHECK(scratch);
#ifdef _WIN32
  /* The XDG path check expects a leading slash; use the HOME fallback. */
  CHECK(nostrc_test_unsetenv("XDG_CONFIG_HOME") == 0);
  /* GLib paths are UTF-8; the signer uses the CRT's narrow fopen. */
  char *crt_path = g_win32_locale_filename_from_utf8(scratch);
  CHECK(crt_path);
  CHECK(nostrc_test_setenv("HOME", crt_path) == 0);
  g_free(crt_path);
  config = g_build_filename(scratch, ".config", NULL);
  CHECK(g_mkdir(config, 0700) == 0);
#else
  CHECK(nostrc_test_setenv("XDG_CONFIG_HOME", scratch) == 0);
  CHECK(nostrc_test_unsetenv("HOME") == 0);
  config = g_strdup(scratch);
#endif
  dir = g_build_filename(config, "nostr", NULL);
  CHECK(g_mkdir(dir, 0700) == 0);
  path = g_build_filename(dir, "relays.conf", NULL);
}

static void write_conf(const char *body) {
  CHECK(g_file_set_contents(path, body, -1, NULL));
}

int main(void) {
  set_scratch();

  /* No file: NOT_FOUND. Callers must fall back, never treat this as fatal. */
  char *out = NULL;
  int rc = nostr_nip55l_get_relays(&out);
  CHECK(rc == NOSTR_SIGNER_ERROR_NOT_FOUND);
  CHECK(out == NULL);

  /* Empty JSON array: still NOT_FOUND. */
  write_conf("[]");
  out = NULL;
  rc = nostr_nip55l_get_relays(&out);
  CHECK(rc == NOSTR_SIGNER_ERROR_NOT_FOUND);
  CHECK(out == NULL);

  /* Normal case: two relays, order preserved, whitespace tolerated. */
  write_conf("[ \"wss://relay.example\", \"wss://nos.lol\" ]");
  out = NULL;
  rc = nostr_nip55l_get_relays(&out);
  CHECK(rc == 0 && out);
  CHECK(strcmp(out, "[\"wss://relay.example\",\"wss://nos.lol\"]") == 0);
  free(out);

  /* Normalisation: uppercase scheme+host lowered, bare trailing "/"
   * dropped, exact duplicate removed. Order of first-appearance is kept. */
  write_conf("[\"WSS://Nos.Lol/\", \"wss://nos.lol\", \"ws://LocalHost:4848/\"]");
  out = NULL;
  rc = nostr_nip55l_get_relays(&out);
  CHECK(rc == 0 && out);
  CHECK(strcmp(out, "[\"wss://nos.lol\",\"ws://localhost:4848\"]") == 0);
  free(out);

  /* Malformed: not an array. */
  write_conf("{\"relays\":[]}");
  out = NULL;
  rc = nostr_nip55l_get_relays(&out);
  CHECK(rc == NOSTR_SIGNER_ERROR_INVALID_JSON);
  CHECK(out == NULL);

  /* Malformed: non-relay URL. */
  write_conf("[\"http://example.com\"]");
  out = NULL;
  rc = nostr_nip55l_get_relays(&out);
  CHECK(rc == NOSTR_SIGNER_ERROR_INVALID_JSON);
  CHECK(out == NULL);

  /* Malformed: JSON escape in a URL (relay URLs never need one; the
   * signer refuses them rather than decoding). */
  write_conf("[\"wss://example.com/\\u002f\"]");
  out = NULL;
  rc = nostr_nip55l_get_relays(&out);
  CHECK(rc == NOSTR_SIGNER_ERROR_INVALID_JSON);
  CHECK(out == NULL);

  CHECK(g_unlink(path) == 0);

  /* Direct helper: an empty list returns NOT_FOUND. */
  out = NULL;
  rc = nostr_nip55l_relays_from_list(NULL, 0, &out);
  CHECK(rc == NOSTR_SIGNER_ERROR_NOT_FOUND);
  CHECK(out == NULL);

  /* Direct helper: a bad entry is refused as INVALID_ARG. */
  const char *bad[] = { "wss://ok.example", "not-a-url" };
  out = NULL;
  rc = nostr_nip55l_relays_from_list(bad, 2, &out);
  CHECK(rc == NOSTR_SIGNER_ERROR_INVALID_ARG);
  CHECK(out == NULL);

  /* Direct helper: normal case matches the file path. */
  const char *good[] = { "wss://a.example", "wss://a.example", "ws://b:4848" };
  out = NULL;
  rc = nostr_nip55l_relays_from_list(good, 3, &out);
  CHECK(rc == 0 && out);
  CHECK(strcmp(out, "[\"wss://a.example\",\"ws://b:4848\"]") == 0);
  free(out);

  /* Clean up */
  CHECK(g_rmdir(dir) == 0);
#ifdef _WIN32
  CHECK(g_rmdir(config) == 0);
#endif
  CHECK(g_rmdir(scratch) == 0);
  g_free(path);
  g_free(dir);
  g_free(config);
  g_free(scratch);

  printf("test_nip55l_getrelays: PASS\n");
  return 0;
}
