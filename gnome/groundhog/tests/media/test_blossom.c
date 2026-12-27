/* G21 transfer tests (privacy charter §6, §9.2 AT-1..AT-3, AT-5..AT-9) on a
 * local Blossom server (tests/media/blossom-fixture.c, SoupServer on
 * 127.0.0.1) and the SOCKS5 fixture (H3). Every wait spins the main context
 * until a condition holds; nothing sleeps. The process runs with private XDG
 * directories and TMPDIR under one root, which the H7 canary scanner reads at
 * the end of the tests that handle plaintext (AT-5). */
#include "gh-attachment.h"
#include "gh-message.h"
#include "gh-store-media.h"
#include "blossom-fixture.h"
#include "nostr-share-kind15-fixture.h"
#include "gh-attachments.h"
#include "gh-social-lists.h"
#include "canary-scan.h"
#include "socks5-fixture.h"
#include "../gh-test-port.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <nostr-event.h>
#include <nostr-keys.h>
#include <nostr-tag.h>
#include <nostr/bud02/auth.h>
#include <stdlib.h>
#include <string.h>

#define ONION "groundhogtestblobqw4yvkpvrbwe5wtamgzhhdrhm5k2ww7m3tgdwbzdyd.onion"
#define GPS_CANARY "GPS-CANARY-47.3769N-8.5417E-blossom"

static gchar *root;
static const gchar *const xdg_names[] = { "data", "config", "cache", "runtime", "state", "tmp" };
static const gchar *const xdg_vars[] = { "XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME",
                                         "XDG_RUNTIME_DIR", "XDG_STATE_HOME", "TMPDIR" };
static const gchar *const alice = "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798";
static const gchar *const bob = "c6047f9441ed7d6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5";

static gchar *
root_dir(const gchar *name)
{
  return g_build_filename(root, name, NULL);
}

typedef gboolean (*Cond)(gpointer data);

static gboolean
spin_expired(gpointer data)
{
  *(gboolean *)data = TRUE;
  return G_SOURCE_REMOVE;
}

/* The deadline is a failure bound only: it names the wait that never ended
 * (before the ctest timeout would, unnamed). */
static void
spin_until_at(Cond cond, gpointer data, int line)
{
  gboolean expired = FALSE;
  guint timer = g_timeout_add_seconds(30, spin_expired, &expired);
  while (!cond(data) && !expired)
    g_main_context_iteration(NULL, TRUE);
  if (expired)
    g_error("condition waited for at line %d did not hold within 30s", line);
  g_source_remove(timer);
}
#define spin_until(cond, data) spin_until_at((cond), (data), __LINE__)

static void
drain(void)
{
  while (g_main_context_iteration(NULL, FALSE))
    ;
}

/* ---- a plaintext that must never reach the disk ---------------------------------- */

static gchar *file_canary;

/* A JPEG of about size bytes: APP0, an APP1 EXIF with a GPS canary, a frame
 * header and entropy data that carries file_canary (the plaintext H7 looks
 * for) and never a marker. */
static GBytes *
make_jpeg(gsize size)
{
  GByteArray *out = g_byte_array_new();
  static const guint8 head[] = {
    0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x07, 'J', 'F', 'I', 'F', 0x00,
  };
  g_byte_array_append(out, head, sizeof head);
  g_autofree gchar *exif = g_strdup_printf("Exif%c%cMM GPSInfo %s", 0, 0, GPS_CANARY);
  gsize exif_size = 6 + strlen(exif + 6);
  guint8 app1[4] = { 0xFF, 0xE1, (guint8)((exif_size + 2) >> 8), (guint8)(exif_size + 2) };
  g_byte_array_append(out, app1, 4);
  g_byte_array_append(out, (const guint8 *)exif, (guint)exif_size);
  static const guint8 sof[] = { 0xFF, 0xC0, 0x00, 0x0B, 8, 0x03, 0x00, 0x04, 0x00, 1, 1, 0x11,
                                0 };
  g_byte_array_append(out, sof, sizeof sof);
  static const guint8 sos[] = { 0xFF, 0xDA, 0x00, 0x08, 1, 1, 0, 0, 63, 0 };
  g_byte_array_append(out, sos, sizeof sos);
  guint32 seed = 7;
  while (out->len + 2 < size) {
    if (out->len % 65536 == 1000)
      g_byte_array_append(out, (const guint8 *)file_canary, (guint)strlen(file_canary));
    seed = seed * 1103515245u + 12345u;
    guint8 byte = (guint8)(seed >> 16);
    if (byte == 0xFF)
      byte = 0xFE;
    g_byte_array_append(out, &byte, 1);
  }
  static const guint8 eoi[] = { 0xFF, 0xD9 };
  g_byte_array_append(out, eoi, 2);
  return g_byte_array_free_to_bytes(out);
}

static gboolean
contains(GBytes *bytes, const gchar *needle)
{
  gsize size = 0;
  const guint8 *data = g_bytes_get_data(bytes, &size);
  gsize n = strlen(needle);
  for (gsize i = 0; n <= size && i <= size - n; i++)
    if (memcmp(data + i, needle, n) == 0)
      return TRUE;
  return FALSE;
}

static gchar *
sha256_hex(GBytes *bytes)
{
  gsize size = 0;
  gconstpointer data = g_bytes_get_data(bytes, &size);
  return g_compute_checksum_for_data(G_CHECKSUM_SHA256, data, size);
}

/* ---- the account signer (AT-6) ----------------------------------------------------- */

typedef struct {
  gchar *secret;
  gchar *pubkey;
  guint calls;
  guint lie; /* signs something else than asked */
} FakeSigner;

static void
fake_sign_async(gpointer data, const gchar *unsigned_json, GCancellable *cancellable,
                GAsyncReadyCallback callback, gpointer callback_data)
{
  FakeSigner *signer = data;
  signer->calls++;
  GTask *task = g_task_new(NULL, cancellable, callback, callback_data);
  NostrEvent *event = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_compact(event, unsigned_json, NULL), ==, 1);
  g_assert_cmpint(nostr_event_get_kind(event), ==, 24242);
  if (signer->lie == 1)
    nostr_event_set_content(event, "Delete everything");
  else if (signer->lie == 2)
    nostr_event_set_created_at(event, nostr_event_get_created_at(event) + 1);
  else if (signer->lie == 3)
    nostr_tags_append(nostr_event_get_tags(event),
                     nostr_tag_new("server", "https://other.example", NULL));
  g_assert_cmpint(nostr_event_sign(event, signer->secret), ==, 0);
  char *json = nostr_event_serialize_compact(event);
  nostr_event_free(event);
  g_task_return_pointer(task, g_strdup(json), g_free);
  free(json);
  g_object_unref(task);
}

static gchar *
fake_sign_finish(GAsyncResult *result, GError **error)
{
  return g_task_propagate_pointer(G_TASK(result), error);
}

static void
fake_signer_init(FakeSigner *signer)
{
  char *secret = nostr_key_generate_private();
  char *pubkey = nostr_key_get_public(secret);
  signer->secret = g_strdup(secret);
  signer->pubkey = g_strdup(pubkey);
  free(secret);
  free(pubkey);
  signer->calls = 0;
  signer->lie = FALSE;
}

static void
fake_signer_clear(FakeSigner *signer)
{
  g_free(signer->secret);
  g_free(signer->pubkey);
}

/* ---- fixture --------------------------------------------------------------------- */

typedef struct {
  GSettings *settings;
  GhNetHttp *http;
  GhBlossomClient *client;
  BlossomFixture *blossom;
  GhStore *store;       /* the account's encrypted store: the media cache */
  gchar *store_dir;
} Fixture;

static void
fixture_up(Fixture *f, const gchar *mode)
{
  memset(f, 0, sizeof *f);
  f->settings = g_settings_new("org.nostr.Groundhog");
  g_settings_set_string(f->settings, "network-mode", mode);
  f->blossom = blossom_fixture_new();
  const gchar *servers[] = { blossom_fixture_url(f->blossom), NULL };
  f->http = gh_net_http_new(f->settings);
  f->client = gh_blossom_client_new(f->settings, f->http);
  gh_blossom_client_set_servers(f->client, servers);
  /* The fixture is on loopback, which real downloads may not reach. */
  gh_blossom_client_set_allow_private_hosts(f->client, TRUE);
}

static GhStore *
fixture_store(Fixture *f)
{
  if (f->store)
    return f->store;
  guint8 raw[32];
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = (guint8)g_random_int();
  g_autoptr(GBytes) key = g_bytes_new(raw, sizeof raw);
  f->store_dir = root_dir("data");
  GhStoreConfig config = { .data_dir = f->store_dir, .account_pubkey = bob };
  g_autofree gchar *store_id = g_uuid_string_random();
  g_autoptr(GError) error = NULL;
  f->store = gh_store_open_with_key(&config, key, store_id, GH_STORE_OPEN_CREATE, &error);
  g_assert_no_error(error);
  return f->store;
}

static void
fixture_down(Fixture *f)
{
  g_clear_object(&f->client);
  g_clear_object(&f->http);
  drain();
  blossom_fixture_free(f->blossom);
  if (f->store) {
    gh_store_close(f->store);
    g_assert_true(gh_store_delete_files(f->store_dir, bob, NULL));
  }
  g_free(f->store_dir);
  g_settings_reset(f->settings, "network-mode");
  g_settings_reset(f->settings, "tor-socks-address");
  g_settings_reset(f->settings, "blossom-servers");
  g_clear_object(&f->settings);
}

typedef struct {
  gboolean done;
  GhNip17File *file;
  GBytes *bytes;
  gboolean cached;
  GError *error;
} Result;

static gboolean
result_done(gpointer data)
{
  return ((Result *)data)->done;
}

static void
result_clear(Result *r)
{
  gh_nip17_file_free(r->file);
  g_clear_pointer(&r->bytes, g_bytes_unref);
  g_clear_error(&r->error);
  memset(r, 0, sizeof *r);
}

static void
on_upload(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  Result *r = data;
  r->file = gh_attachment_upload_finish(result, &r->error);
  r->done = TRUE;
}

static void
on_download(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  Result *r = data;
  r->bytes = gh_attachment_download_finish(result, &r->cached, &r->error);
  r->done = TRUE;
}

static void
upload(Fixture *f, GBytes *file, Result *r, GCancellable *cancellable)
{
  result_clear(r);
  gh_attachment_upload_async(f->client, file, NULL, cancellable, on_upload, r);
  spin_until(result_done, r);
}

static void
download(Fixture *f, GhStore *cache, const GhNip17File *file, Result *r,
         GCancellable *cancellable)
{
  result_clear(r);
  gh_attachment_download_async(f->client, cache, file, cancellable, on_download, r);
  spin_until(result_done, r);
}

/* Files anywhere under the transient directories (never: P3, AT-5, AT-8). */
static void
assert_no_transient_files(const gchar *what)
{
  static const gchar *const transient[] = { "cache", "runtime", "tmp" };
  for (guint i = 0; i < G_N_ELEMENTS(transient); i++) {
    g_autofree gchar *dir = root_dir(transient[i]);
    CanaryScan *scan = canary_scan_new();
    guint files = 0;
    canary_scan_tree(scan, dir, &files);
    canary_scan_free(scan);
    if (files)
      g_error("%s: %u file(s) in %s", what, files, transient[i]);
  }
}

/* H7 (AT-5): the plaintext canary is nowhere on disk (the encrypted store
 * included) and in no captured log. */
static void
assert_no_plaintext(const gchar *what)
{
  CanaryScan *scan = canary_scan_new();
  canary_scan_add(scan, "file plaintext", file_canary);
  canary_scan_add(scan, "EXIF GPS", GPS_CANARY);
  guint files = 0;
  canary_scan_tree(scan, root, &files);
  canary_log_capture_sync();
  g_autofree gchar *logs = canary_log_capture_dup();
  canary_scan_text(scan, "logs", logs);
  g_assert_true(canary_scan_check_clean(scan, what));
  canary_scan_free(scan);
  assert_no_transient_files(what);
}

/* ---- tests ----------------------------------------------------------------------- */

/* D6: no server chosen, nothing contacted, an honest error. */
static void
test_no_server(void)
{
  Fixture f;
  fixture_up(&f, "none");
  gh_blossom_client_set_servers(f.client, NULL);
  g_autoptr(GBytes) jpeg = make_jpeg(4096);
  Result r = { 0 };
  upload(&f, jpeg, &r, NULL);
  g_assert_error(r.error, GH_BLOSSOM_ERROR, GH_BLOSSOM_ERROR_NO_SERVER);
  g_assert_cmpuint(blossom_fixture_count(f.blossom, NULL), ==, 0);
  /* Blank entries are no servers either. */
  const gchar *blank[] = { "", "  ", NULL };
  gh_blossom_client_set_servers(f.client, blank);
  upload(&f, jpeg, &r, NULL);
  g_assert_error(r.error, GH_BLOSSOM_ERROR, GH_BLOSSOM_ERROR_NO_SERVER);
  g_assert_cmpuint(blossom_fixture_count(f.blossom, NULL), ==, 0);
  result_clear(&r);
  fixture_down(&f);
}

/* Only for handcrafted invalid requests below. Production encoding is
 * exercised through GnBlossomClient by strict-encrypted-upload. */
static gchar *
fixture_authorization(const gchar *json)
{
  g_autofree gchar *encoded = g_base64_encode((const guchar *)json, strlen(json));
  for (gchar *p = encoded; *p; p++) {
    if (*p == '+') *p = '-';
    else if (*p == '/') *p = '_';
    else if (*p == '=') { *p = 0; break; }
  }
  return g_strconcat("Nostr ", encoded, NULL);
}

/* A strict BUD-02/BUD-11 server accepts the ciphertext, hash header and
 * unpadded Base64url authorization. A media-only server tells the truth. */
static void
test_strict_encrypted_upload(void)
{
  Fixture f;
  fixture_up(&f, "none");
  blossom_fixture_set_strict_upload(f.blossom, TRUE);
  g_autoptr(GBytes) jpeg = make_jpeg(4096);
  Result r = { 0 };
  upload(&f, jpeg, &r, NULL);
  g_assert_no_error(r.error);
  g_assert_nonnull(r.file);
  BlossomRequest *put = g_ptr_array_index(blossom_fixture_requests(f.blossom), 0);
  g_assert_true(put->auth_valid);
  g_assert_true(put->auth_base64url);
  g_assert_cmpstr(put->content_type, ==, "application/octet-stream");
  g_assert_cmpstr(put->x_sha256, ==, r.file->x);
  blossom_fixture_reject_opaque(f.blossom, TRUE);
  upload(&f, jpeg, &r, NULL);
  g_assert_error(r.error, GH_BLOSSOM_ERROR, GH_BLOSSOM_ERROR_REFUSED);
  g_assert_nonnull(strstr(r.error->message, "HTTP 415"));
  g_assert_nonnull(strstr(r.error->message, "File type not allowed"));
  g_autofree gchar *shown = gh_attachments_describe_error(r.error, GH_ATTACHMENTS_UPLOAD,
                                                         FALSE, FALSE, NULL, NULL);
  g_assert_nonnull(strstr(shown, "HTTP 415"));
  result_clear(&r);
  fixture_down(&f);
}

typedef struct {
  gboolean done;
  GError *error;
} RawPut;

static gboolean
raw_put_done(gpointer data)
{
  return ((RawPut *)data)->done;
}

static void
on_raw_put(GObject *source, GAsyncResult *result, gpointer data)
{
  RawPut *put = data;
  g_autoptr(GBytes) response = soup_session_send_and_read_finish(SOUP_SESSION(source), result,
                                                                 &put->error);
  put->done = TRUE;
}

/* Send directly to the fixture so the declared MIME can be spoofed without
 * changing Groundhog's intentionally fixed application/octet-stream client. */
static guint
raw_fixture_put(BlossomFixture *fixture, GBytes *body, const gchar *mime)
{
  g_autofree gchar *hash = sha256_hex(body);
  gint64 now = g_get_real_time() / G_USEC_PER_SEC;
  gchar expiration[24];
  g_snprintf(expiration, sizeof expiration, "%" G_GINT64_FORMAT, now + 600);
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, 24242);
  nostr_event_set_created_at(event, now);
  nostr_event_set_content(event, "Upload Blob");
  nostr_event_set_pubkey(event, alice);
  nostr_event_set_tags(event, nostr_tags_new(4, nostr_tag_new("t", "upload", NULL),
                                            nostr_tag_new("x", hash, NULL),
                                            nostr_tag_new("expiration", expiration, NULL),
                                            nostr_tag_new("server", "127.0.0.1", NULL)));
  g_assert_cmpint(nostr_event_sign(event,
    "0000000000000000000000000000000000000000000000000000000000000001"), ==, 0);
  char *json = nostr_event_serialize_compact(event);
  g_assert_nonnull(json);
  g_autofree gchar *auth = fixture_authorization(json);
  free(json);
  nostr_event_free(event);

  g_autofree gchar *url = g_strdup_printf("%s/upload", blossom_fixture_url(fixture));
  g_autoptr(GProxyResolver) direct = g_simple_proxy_resolver_new(NULL, NULL);
  g_autoptr(SoupSession) session = soup_session_new_with_options("proxy-resolver", direct, NULL);
  g_autoptr(SoupMessage) message = soup_message_new(SOUP_METHOD_PUT, url);
  soup_message_set_request_body_from_bytes(message, mime, body);
  soup_message_headers_replace(soup_message_get_request_headers(message), "Authorization", auth);
  soup_message_headers_replace(soup_message_get_request_headers(message), "X-SHA-256", hash);
  RawPut put = { 0 };
  soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, on_raw_put, &put);
  spin_until(raw_put_done, &put);
  g_assert_no_error(put.error);
  guint status = soup_message_get_status(message);
  soup_session_abort(session);
  return status;
}

/* A media-only server checks bytes, not a plaintext-MIME claim on ciphertext.
 * Strict header conformance is a separate fixture mode tested above. */
static void
test_media_only_sniffs_body(void)
{
  Fixture f;
  fixture_up(&f, "none");
  blossom_fixture_reject_opaque(f.blossom, TRUE);
  guint8 ciphertext[1024];
  guint32 state = 0x9e3779b9u;
  for (gsize i = 0; i < sizeof ciphertext; i++) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    ciphertext[i] = (guint8)state;
  }
  ciphertext[0] = 0x42; /* never accidentally a supported file signature */
  g_autoptr(GBytes) opaque = g_bytes_new(ciphertext, sizeof ciphertext);
  g_assert_cmpuint(raw_fixture_put(f.blossom, opaque, "image/png"), ==,
                   SOUP_STATUS_UNSUPPORTED_MEDIA_TYPE);
  g_autofree gchar *opaque_hash = sha256_hex(opaque);
  g_assert_null(blossom_fixture_get_blob(f.blossom, opaque_hash));
  g_autoptr(GBytes) jpeg = make_jpeg(4096);
  g_assert_cmpuint(raw_fixture_put(f.blossom, jpeg, "image/jpeg"), ==, SOUP_STATUS_OK);
  fixture_down(&f);
}

/* AT-1 (transfer half; the relay half is test-groundhog-privacy-e2e): a
 * 3 MiB JPEG with EXIF GPS goes to the local Blossom server and back through
 * a kind-15 rumor, and AT-7: receiving it fetches nothing until Download. */
static void
test_at1_round_trip(void)
{
  Fixture f;
  fixture_up(&f, "none");
  g_autoptr(GBytes) jpeg = make_jpeg(3 * 1024 * 1024);
  g_assert_true(contains(jpeg, GPS_CANARY));
  g_autoptr(GhAttachmentPrepared) expected = gh_attachment_prepare(jpeg, NULL, 1 << 25, NULL);

  Result r = { 0 };
  upload(&f, jpeg, &r, NULL);
  g_assert_no_error(r.error);
  GhNip17File *sent = r.file;
  g_autofree gchar *url = g_strdup_printf("%s/%s", blossom_fixture_url(f.blossom), sent->x);
  g_assert_cmpstr(sent->url, ==, url);
  g_assert_cmpuint(blossom_fixture_count(f.blossom, "PUT"), ==, 1);
  BlossomRequest *put = g_ptr_array_index(blossom_fixture_requests(f.blossom), 0);
  g_assert_true(put->auth_valid);
  g_assert_cmpstr(put->auth_x, ==, sent->x);
  g_assert_cmpstr(put->auth_server, ==, blossom_fixture_url(f.blossom));
  g_assert_cmpstr(put->auth_pubkey, !=, alice);
  /* The server holds ciphertext only, and it is exactly x. */
  GBytes *blob = blossom_fixture_get_blob(f.blossom, sent->x);
  g_assert_nonnull(blob);
  g_autofree gchar *x = sha256_hex(blob);
  g_assert_cmpstr(x, ==, sent->x);
  g_assert_false(contains(blob, file_canary));
  /* The long plaintext canary above is meaningful; a short JPEG marker
   * can occur in random ciphertext and is not evidence of leaked plaintext. */

  /* Sent as a kind-15 rumor, received as a message: no request (AT-7). */
  g_autoptr(GError) error = NULL;
  g_autofree gchar *rumor = gh_nip17_file_rumor_new(alice, bob, sent, 1700000000, 0, NULL, &error);
  g_assert_no_error(error);
  g_autoptr(GhMessage) message = gh_message_new_from_rumor(bob, rumor, &error);
  g_assert_no_error(error);
  g_autoptr(GhNip17File) received = gh_message_dup_file(message);
  g_assert_nonnull(received);
  drain();
  g_assert_cmpuint(blossom_fixture_count(f.blossom, "GET"), ==, 0);

  /* Bob's inbox stores the message (the cache keeps only files a stored
   * message names), then Download (the user's consent): x, decrypt, ox;
   * into the encrypted cache. */
  g_autofree gchar *id = NULL;
  g_autofree gchar *stored = gh_nip17_file_rumor_new(alice, bob, sent, 1700000000, 0, &id, &error);
  g_assert_no_error(error);
  g_autofree gchar *room = strcmp(alice, bob) < 0 ? g_strconcat(alice, ",", bob, NULL)
                                                  : g_strconcat(bob, ",", alice, NULL);
  g_autofree gchar *wrap = g_compute_checksum_for_string(G_CHECKSUM_SHA256, id, -1);
  const gchar *participants[] = { alice, bob, NULL };
  GhStoreMessage admitted = {
    .backend = GH_STORE_BACKEND_NIP17, .backend_key = room, .backend_msg_id = id,
    .wrap_id = wrap, .sender_pubkey = alice, .kind = GH_NIP17_FILE_KIND,
    .created_at = 1700000000, .direction = GH_STORE_DIRECTION_IN, .body = sent->url,
    .raw_json = stored, .participants = participants,
  };
  g_assert_true(gh_store_admit(fixture_store(&f), &admitted, NULL, NULL, &error));
  g_assert_no_error(error);
  download(&f, fixture_store(&f), received, &r, NULL);
  g_assert_no_error(r.error);
  g_assert_false(r.cached);
  g_assert_cmpuint(blossom_fixture_count(f.blossom, "GET"), ==, 1);
  g_assert_true(g_bytes_equal(r.bytes, expected->plaintext)); /* the stripped original */
  g_assert_false(contains(r.bytes, GPS_CANARY));              /* no APP1 */
  g_assert_false(contains(r.bytes, "Exif"));
  g_assert_true(contains(r.bytes, file_canary));
  g_autofree gchar *ox = sha256_hex(r.bytes);
  g_assert_cmpstr(ox, ==, received->ox);
  /* A second Download comes from the encrypted cache: no request. */
  download(&f, fixture_store(&f), received, &r, NULL);
  g_assert_no_error(r.error);
  g_assert_true(r.cached);
  g_assert_cmpuint(blossom_fixture_count(f.blossom, "GET"), ==, 1);
  g_assert_true(g_bytes_equal(r.bytes, expected->plaintext));
  /* Control: the scanner does see this plaintext where it would leak. */
  g_autofree gchar *control = g_build_filename(root, "tmp", "control", NULL);
  g_assert_true(g_file_set_contents(control, g_bytes_get_data(r.bytes, NULL),
                                    (gssize)g_bytes_get_size(r.bytes), NULL));
  CanaryScan *scan = canary_scan_new();
  canary_scan_add(scan, "file plaintext", file_canary);
  g_assert_cmpuint(canary_scan_tree(scan, root, NULL), >, 0);
  canary_scan_free(scan);
  g_assert_cmpint(g_unlink(control), ==, 0);
  result_clear(&r);
  gh_store_checkpoint(f.store, NULL);
  assert_no_plaintext("AT-1/AT-5");
  fixture_down(&f);
}

static GBytes *
fixture_bytes(const gchar *b64)
{
  gsize n;
  guchar *bytes = g_base64_decode(b64, &n);
  return g_bytes_new_take(bytes, n);
}

/* Receive a real nostr-share upload: parse the original rumor, download its
 * ciphertext over HTTP, verify the advertised hashes, and open the file. */
static void
test_nostr_share_kind15(void)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNip17File) file = gh_nip17_file_from_rumor(nostr_share_rumor, &error);
  g_assert_no_error(error);
  g_assert_nonnull(file);
  g_autoptr(GBytes) ciphertext = fixture_bytes(nostr_share_cipher_b64);
  g_autoptr(GBytes) expected = fixture_bytes(nostr_share_plain_b64);
  g_autofree gchar *cipher_hash = sha256_hex(ciphertext);
  g_autofree gchar *plain_hash = sha256_hex(expected);
  g_assert_cmpstr(file->x, ==, cipher_hash);
  g_assert_cmpstr(file->ox, ==, plain_hash);
  g_assert_cmpuint(file->size, ==, g_bytes_get_size(ciphertext));
  g_assert_cmpstr(file->file_type, ==, "image/jpeg");
  g_assert_cmpuint(file->nonce_size, ==, 12);

  Fixture f;
  fixture_up(&f, "none");
  blossom_fixture_put_blob(f.blossom, file->x, ciphertext);
  /* Retain everything from the rumor except the expired loopback port. */
  g_free(file->url);
  file->url = g_strdup_printf("%s/%s", blossom_fixture_url(f.blossom), file->x);
  for (guint i = 0; i < 2; i++) {
    Result r = { 0 };
    download(&f, NULL, file, &r, NULL);
    g_assert_no_error(r.error);
    g_assert_nonnull(r.bytes);
    g_assert_true(g_bytes_equal(r.bytes, expected));
    result_clear(&r);
    /* Also accept clients whose advertised size excludes the GCM tag. */
    file->size = g_bytes_get_size(expected);
  }
  g_assert_cmpuint(blossom_fixture_count(f.blossom, "GET"), ==, 2);
  fixture_down(&f);
}

/* AT-2 over the wire: a server that flips one bit is caught by x before any
 * decryption, and nothing is cached. */
static void
test_at2_tampered_download(void)
{
  Fixture f;
  fixture_up(&f, "none");
  g_autoptr(GBytes) jpeg = make_jpeg(64 * 1024);
  Result r = { 0 };
  upload(&f, jpeg, &r, NULL);
  g_assert_no_error(r.error);
  g_autoptr(GhNip17File) file = g_steal_pointer(&r.file);
  GBytes *stored = blossom_fixture_get_blob(f.blossom, file->x);
  gsize size = g_bytes_get_size(stored);
  guint8 *flipped = g_memdup2(g_bytes_get_data(stored, NULL), size);
  flipped[size / 2] ^= 0x04;
  g_autoptr(GBytes) tampered = g_bytes_new_take(flipped, size);
  blossom_fixture_put_blob(f.blossom, file->x, tampered);
  download(&f, fixture_store(&f), file, &r, NULL);
  g_assert_error(r.error, GH_ATTACHMENT_ERROR, GH_ATTACHMENT_ERROR_DAMAGED);
  g_assert_null(r.bytes);
  g_autoptr(GError) error = NULL;
  g_assert_null(gh_store_media_get(f.store, file, NULL, &error));
  g_assert_no_error(error);
  result_clear(&r);
  fixture_down(&f);
}

/* AT-3: the download aborts at the cap (+ 1 KiB), with or without a
 * Content-Length; a size tag over the cap is refused before any request, and
 * so is an upload over it. */
static void
test_at3_size_cap(void)
{
  Fixture f;
  fixture_up(&f, "none");
  gh_blossom_client_set_max_file_size(f.client, 64 * 1024);
  const gsize cap = 64 * 1024 + 16;
  g_autoptr(GBytes) huge = g_bytes_new_take(g_malloc0(cap + GH_BLOSSOM_DOWNLOAD_SLACK + 1),
                                            cap + GH_BLOSSOM_DOWNLOAD_SLACK + 1);
  g_autofree gchar *x = sha256_hex(huge);
  blossom_fixture_put_blob(f.blossom, x, huge);
  GhNip17File file = { 0 };
  file.url = g_strdup_printf("%s/%s", blossom_fixture_url(f.blossom), x);
  file.file_type = g_strdup("application/octet-stream");
  file.nonce_size = 12;
  g_strlcpy(file.x, x, sizeof file.x);
  Result r = { 0 };
  for (guint chunked = 0; chunked < 2; chunked++) {
    blossom_fixture_set_chunked(f.blossom, chunked);
    download(&f, NULL, &file, &r, NULL);
    g_assert_error(r.error, G_IO_ERROR, G_IO_ERROR_MESSAGE_TOO_LARGE);
  }
  /* Exactly the cap + slack is still read (then refused as damaged: the
   * bytes are not a real ciphertext of this file). */
  g_autoptr(GBytes) fits = g_bytes_new_from_bytes(huge, 0, cap + GH_BLOSSOM_DOWNLOAD_SLACK);
  g_autofree gchar *fits_x = sha256_hex(fits);
  blossom_fixture_put_blob(f.blossom, fits_x, fits);
  GhNip17File fit = file;
  fit.url = g_strdup_printf("%s/%s", blossom_fixture_url(f.blossom), fits_x);
  g_strlcpy(fit.x, fits_x, sizeof fit.x);
  download(&f, NULL, &fit, &r, NULL);
  g_assert_error(r.error, GH_ATTACHMENT_ERROR, GH_ATTACHMENT_ERROR_DAMAGED);
  /* A size tag caps it lower: size + 1 KiB. */
  file.size = 1000;
  download(&f, NULL, &file, &r, NULL);
  g_assert_error(r.error, G_IO_ERROR, G_IO_ERROR_MESSAGE_TOO_LARGE);
  /* A size tag over the cap: no request at all. */
  guint gets = blossom_fixture_count(f.blossom, "GET");
  file.size = cap + 1;
  download(&f, NULL, &file, &r, NULL);
  g_assert_error(r.error, GH_BLOSSOM_ERROR, GH_BLOSSOM_ERROR_TOO_LARGE);
  g_assert_cmpuint(blossom_fixture_count(f.blossom, "GET"), ==, gets);
  /* An upload over the cap: refused before any request. */
  g_autoptr(GBytes) big = make_jpeg(80 * 1024);
  upload(&f, big, &r, NULL);
  g_assert_error(r.error, GH_ATTACHMENT_ERROR, GH_ATTACHMENT_ERROR_TOO_LARGE);
  g_assert_cmpuint(blossom_fixture_count(f.blossom, "PUT"), ==, 0);
  /* The default cap is D6's 25 MiB. */
  GhBlossomClient *fresh = gh_blossom_client_new(NULL, f.http);
  g_assert_cmpuint(gh_blossom_client_get_max_file_size(fresh), ==, 25 * 1024 * 1024);
  g_object_unref(fresh);
  g_free(file.url);
  g_free(file.file_type);
  g_free(fit.url);
  result_clear(&r);
  fixture_down(&f);
}

/* AT-6: the kind-24242 pubkey is never the account's unless the user
 * consented for that server; the account signer is not called otherwise. A
 * server that demands a known pubkey ends the upload (no other server gets
 * the file) until the user decides. */
static void
test_at6_upload_auth_key(void)
{
  Fixture f;
  fixture_up(&f, "none");
  BlossomFixture *second = blossom_fixture_new();
  const gchar *servers[] = { blossom_fixture_url(f.blossom), blossom_fixture_url(second), NULL };
  gh_blossom_client_set_servers(f.client, servers);
  FakeSigner signer;
  fake_signer_init(&signer);
  gh_blossom_client_set_account_signer(f.client, signer.pubkey, fake_sign_async,
                                       fake_sign_finish, &signer, NULL);
  g_autoptr(GBytes) jpeg = make_jpeg(8 * 1024);
  Result r = { 0 };

  /* Default: a throwaway key, new for every upload. */
  upload(&f, jpeg, &r, NULL);
  g_assert_no_error(r.error);
  upload(&f, jpeg, &r, NULL);
  g_assert_no_error(r.error);
  g_assert_cmpuint(signer.calls, ==, 0);
  GPtrArray *requests = blossom_fixture_requests(f.blossom);
  g_assert_cmpuint(requests->len, ==, 2);
  BlossomRequest *one = g_ptr_array_index(requests, 0), *two = g_ptr_array_index(requests, 1);
  g_assert_true(one->auth_valid && two->auth_valid);
  g_assert_cmpstr(one->auth_pubkey, !=, signer.pubkey);
  g_assert_cmpstr(two->auth_pubkey, !=, signer.pubkey);
  g_assert_cmpstr(one->auth_pubkey, !=, two->auth_pubkey);
  gint64 now = g_get_real_time() / G_USEC_PER_SEC;
  g_assert_cmpint(one->auth_expiration, >, now);
  g_assert_cmpint(one->auth_expiration, <=, now + NOSTR_BUD02_DEFAULT_EXPIRATION + 5);

  /* The server wants the account: the upload stops there, unsigned by it. */
  blossom_fixture_require_pubkey(f.blossom, signer.pubkey);
  upload(&f, jpeg, &r, NULL);
  g_assert_error(r.error, GH_BLOSSOM_ERROR, GH_BLOSSOM_ERROR_AUTH_REQUIRED);
  g_assert_cmpuint(signer.calls, ==, 0);
  g_assert_cmpuint(blossom_fixture_count(second, NULL), ==, 0);
  /* Consent for another server changes nothing here. */
  gh_blossom_client_set_account_consent(f.client, blossom_fixture_url(second), TRUE);
  upload(&f, jpeg, &r, NULL);
  g_assert_error(r.error, GH_BLOSSOM_ERROR, GH_BLOSSOM_ERROR_AUTH_REQUIRED);
  g_assert_cmpuint(signer.calls, ==, 0);

  /* With consent for this server (as the preferences store it, trailing
   * slash and all): the account signs, once. */
  g_autofree gchar *with_slash = g_strconcat(blossom_fixture_url(f.blossom), "/", NULL);
  gh_blossom_client_set_account_consent(f.client, with_slash, TRUE);
  g_assert_true(gh_blossom_client_get_account_consent(f.client, blossom_fixture_url(f.blossom)));
  upload(&f, jpeg, &r, NULL);
  g_assert_no_error(r.error);
  g_assert_cmpuint(signer.calls, ==, 1);
  BlossomRequest *last = g_ptr_array_index(requests, requests->len - 1);
  g_assert_cmpstr(last->auth_pubkey, ==, signer.pubkey);
  g_assert_true(last->auth_valid);
  g_assert_cmpstr(last->auth_server, ==, blossom_fixture_url(f.blossom));

  /* A signer that signs something else is caught before any request. */
  guint puts = blossom_fixture_count(f.blossom, "PUT");
  for (signer.lie = 1; signer.lie <= 3; signer.lie++) {
    upload(&f, jpeg, &r, NULL);
    g_assert_error(r.error, GH_BLOSSOM_ERROR, GH_BLOSSOM_ERROR_SIGNER);
    g_assert_cmpuint(blossom_fixture_count(f.blossom, "PUT"), ==, puts);
  }
  signer.lie = 0;

  /* A new account signer (a new generation) forgets every consent. */
  gh_blossom_client_set_account_signer(f.client, signer.pubkey, fake_sign_async,
                                       fake_sign_finish, &signer, NULL);
  g_assert_false(gh_blossom_client_get_account_consent(f.client, blossom_fixture_url(f.blossom)));
  guint calls = signer.calls;
  upload(&f, jpeg, &r, NULL);
  g_assert_error(r.error, GH_BLOSSOM_ERROR, GH_BLOSSOM_ERROR_AUTH_REQUIRED);
  g_assert_cmpuint(signer.calls, ==, calls);

  /* A server that fails otherwise hands over to the next one. */
  blossom_fixture_require_pubkey(f.blossom, NULL);
  blossom_fixture_set_lie(f.blossom, "0000000000000000000000000000000000000000000000000000000000000000");
  upload(&f, jpeg, &r, NULL);
  g_assert_no_error(r.error);
  g_assert_true(g_str_has_prefix(r.file->url, blossom_fixture_url(second)));
  g_assert_cmpuint(blossom_fixture_count(second, "PUT"), ==, 1);
  result_clear(&r);
  gh_blossom_client_set_account_signer(f.client, NULL, NULL, NULL, NULL, NULL);
  fake_signer_clear(&signer);
  blossom_fixture_free(second);
  fixture_down(&f);
}

typedef struct {
  BlossomFixture *blossom;
  guint count;
} HeldWait;

static gboolean
held(gpointer data)
{
  HeldWait *wait = data;
  return blossom_fixture_held(wait->blossom) >= wait->count;
}

/* AT-8: cancelling mid-transfer ends the upload or download with
 * G_IO_ERROR_CANCELLED, keeps nothing and writes no file. */
static void
test_at8_cancel(void)
{
  Fixture f;
  fixture_up(&f, "none");
  g_autoptr(GBytes) jpeg = make_jpeg(512 * 1024);
  Result r = { 0 };
  upload(&f, jpeg, &r, NULL);
  g_assert_no_error(r.error);
  g_autoptr(GhNip17File) file = g_steal_pointer(&r.file);

  /* Upload: the server has the body and holds its answer. */
  blossom_fixture_set_hold(f.blossom, TRUE);
  g_autoptr(GCancellable) up = g_cancellable_new();
  result_clear(&r);
  gh_attachment_upload_async(f.client, jpeg, NULL, up, on_upload, &r);
  HeldWait wait = { f.blossom, 1 };
  spin_until(held, &wait);
  g_cancellable_cancel(up);
  spin_until(result_done, &r);
  g_assert_error(r.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_assert_null(r.file);
  blossom_fixture_release_held(f.blossom);
  blossom_fixture_set_hold(f.blossom, FALSE);

  /* Download: the first chunk arrived, the rest never does. */
  blossom_fixture_set_stall(f.blossom, TRUE);
  g_autoptr(GCancellable) down = g_cancellable_new();
  result_clear(&r);
  gh_attachment_download_async(f.client, fixture_store(&f), file, down, on_download, &r);
  spin_until(held, &wait);
  drain();
  g_assert_false(r.done);
  g_cancellable_cancel(down);
  spin_until(result_done, &r);
  g_assert_error(r.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_assert_null(r.bytes);
  g_autoptr(GError) error = NULL;
  g_assert_null(gh_store_media_get(f.store, file, NULL, &error));
  blossom_fixture_release_held(f.blossom);
  blossom_fixture_set_stall(f.blossom, FALSE);
  drain();
  result_clear(&r);
  assert_no_transient_files("AT-8");
  fixture_down(&f);
}

static void
test_mode_change_in_flight(void)
{
  Fixture f; fixture_up(&f, "none");
  g_autoptr(GBytes) jpeg = make_jpeg(1024);
  Result r = { 0 };
  blossom_fixture_set_hold(f.blossom, TRUE);
  gh_attachment_upload_async(f.client, jpeg, NULL, NULL, on_upload, &r);
  HeldWait wait = { f.blossom, 1 };
  spin_until(held, &wait);
  g_settings_set_string(f.settings, "network-mode", "tor");
  spin_until(result_done, &r);
  g_assert_error(r.error, GH_NET_HTTP_ERROR, GH_NET_HTTP_ERROR_MODE_CHANGED);
  g_assert_null(r.file);
  g_assert_cmpuint(blossom_fixture_count(f.blossom, "PUT"), ==, 1);
  blossom_fixture_release_held(f.blossom);
  result_clear(&r); fixture_down(&f);
}

static void
test_local_policy_revoked_in_flight(void)
{
  Fixture f; fixture_up(&f, "none");
  g_settings_set_boolean(f.settings, "allow-local-network", TRUE);
  g_autoptr(GBytes) jpeg = make_jpeg(1024);
  Result r = { 0 };
  upload(&f, jpeg, &r, NULL); g_assert_no_error(r.error);
  g_autoptr(GhNip17File) file = g_steal_pointer(&r.file);
  result_clear(&r);
  blossom_fixture_set_hold(f.blossom, TRUE);
  gh_attachment_download_async(f.client, NULL, file, NULL, on_download, &r);
  HeldWait wait = { f.blossom, 1 };
  spin_until(held, &wait);
  g_settings_set_boolean(f.settings, "allow-local-network", FALSE);
  spin_until(result_done, &r);
  g_assert_error(r.error, GH_NET_HTTP_ERROR, GH_NET_HTTP_ERROR_MODE_CHANGED);
  g_assert_null(r.bytes);
  blossom_fixture_release_held(f.blossom);
  result_clear(&r); fixture_down(&f);
}

/* AT-9: in Tor mode the upload and the download go through the SOCKS5 proxy
 * (H3) with the host name (remote DNS), each on its own circuit; and a .onion
 * server is refused outside Tor mode without being contacted. */
static void
test_at9_tor(void)
{
  Fixture f;
  fixture_up(&f, "tor");
  /* A .onion is a public address to the download policy: no test seam. */
  gh_blossom_client_set_allow_private_hosts(f.client, FALSE);
  Socks5Fixture *socks = socks5_fixture_new();
  socks5_fixture_set_domain_port(socks, blossom_fixture_port(f.blossom));
  g_settings_set_string(f.settings, "tor-socks-address", socks5_fixture_address(socks));
  g_autofree gchar *onion = g_strdup_printf("http://" ONION ":%u", blossom_fixture_port(f.blossom));
  const gchar *servers[] = { onion, NULL };
  gh_blossom_client_set_servers(f.client, servers);
  g_autoptr(GBytes) jpeg = make_jpeg(32 * 1024);
  Result r = { 0 };
  upload(&f, jpeg, &r, NULL);
  g_assert_no_error(r.error);
  g_autoptr(GhNip17File) file = g_steal_pointer(&r.file);
  g_assert_true(g_str_has_prefix(file->url, onion));
  BlossomRequest *put = g_ptr_array_index(blossom_fixture_requests(f.blossom), 0);
  g_assert_cmpstr(put->auth_server, ==, onion);
  download(&f, NULL, file, &r, NULL);
  g_assert_no_error(r.error);
  GPtrArray *requests = socks5_fixture_requests(socks);
  g_assert_cmpuint(requests->len, ==, 2);
  for (guint i = 0; i < requests->len; i++) {
    Socks5Request *request = g_ptr_array_index(requests, i);
    g_assert_cmpuint(request->method, ==, 0x02);
    g_assert_cmpuint(request->atyp, ==, 0x03);
    g_assert_cmpstr(request->host, ==, ONION);
    g_assert_cmpuint(request->port, ==, blossom_fixture_port(f.blossom));
    g_assert_cmpuint(strlen(request->username), ==, 16);
  }
  Socks5Request *a = g_ptr_array_index(requests, 0), *b = g_ptr_array_index(requests, 1);
  g_assert_cmpstr(a->username, !=, b->username); /* a fresh circuit per request */
  g_assert_cmpuint(blossom_fixture_count(f.blossom, "PUT"), ==, 1);
  g_assert_cmpuint(blossom_fixture_count(f.blossom, "GET"), ==, 1);

  /* No Proxy mode: the .onion server is refused, nothing connects. */
  g_settings_set_string(f.settings, "network-mode", "none");
  upload(&f, jpeg, &r, NULL);
  g_assert_error(r.error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  download(&f, NULL, file, &r, NULL);
  g_assert_error(r.error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_assert_cmpuint(requests->len, ==, 2);
  g_assert_cmpuint(blossom_fixture_count(f.blossom, NULL), ==, 2);
  /* Tor mode with the proxy gone: fails closed, never direct. */
  g_settings_set_string(f.settings, "network-mode", "tor");
  const gchar *direct[] = { blossom_fixture_url(f.blossom), NULL };
  gh_blossom_client_set_servers(f.client, direct);
  socks5_fixture_set_refuse(socks, TRUE);
  upload(&f, jpeg, &r, NULL);
  g_assert_nonnull(r.error);
  g_assert_cmpuint(blossom_fixture_count(f.blossom, NULL), ==, 2);
  result_clear(&r);
  socks5_fixture_free(socks);
  fixture_down(&f);
}

/* W17 review #3: a sender's URL cannot aim Download at the user's own
 * machine or network, nor at anything but the file's Blossom address; all
 * refused before any request. The fixture itself is on loopback, so without
 * the test seam even it is refused, and it sees nothing. */
static void
test_download_address_policy(void)
{
  Fixture f;
  fixture_up(&f, "none");
  gh_blossom_client_set_allow_private_hosts(f.client, FALSE);
  g_autoptr(GBytes) jpeg = make_jpeg(8 * 1024);
  gh_blossom_client_set_allow_private_hosts(f.client, TRUE);
  Result r = { 0 };
  upload(&f, jpeg, &r, NULL);
  g_assert_no_error(r.error);
  g_autoptr(GhNip17File) file = g_steal_pointer(&r.file);
  gh_blossom_client_set_allow_private_hosts(f.client, FALSE);
  const guint before = blossom_fixture_count(f.blossom, NULL);

  const gchar *const hosts[] = {
    "http://127.0.0.1:%u", "https://127.0.0.1", "https://10.1.2.3", "https://172.16.0.1",
    "https://192.168.1.1", "https://169.254.169.254", "https://100.64.0.1", "https://0.0.0.0",
    "https://[::1]", "https://[fe80::1]", "https://[fd00::1]", "https://[::ffff:192.168.1.1]",
    "https://localhost", "https://printer.local", "https://router.lan", "https://nas.home.arpa",
    "https://router", "https://127.1", "https://2130706433", "https://0x7f.0.0.1",
    /* IPv6 carrying a private IPv4 address (nostrc-qi5e): IPv4-compatible,
     * SIIT, NAT64 (well-known and local), 6to4, Teredo (client 127.0.0.1) */
    "https://[::127.0.0.1]", "https://[::ffff:0:127.0.0.1]", "https://[64:ff9b::7f00:1]",
    "https://[64:ff9b::192.168.1.1]", "https://[64:ff9b:1::a01:203]", "https://[2002:c0a8:101::1]",
    "https://[2001:0:4136:e378:8000:63bf:80ff:fffe]",
  };
  for (guint i = 0; i < G_N_ELEMENTS(hosts); i++) {
    g_autofree gchar *origin = g_strdup_printf(hosts[i], blossom_fixture_port(f.blossom));
    g_autoptr(GhNip17File) aimed = gh_nip17_file_copy(file);
    g_free(aimed->url);
    aimed->url = g_strdup_printf("%s/%s", origin, file->x);
    download(&f, NULL, aimed, &r, NULL);
    g_test_message("refused: %s", aimed->url);
    g_assert_error(r.error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  }
  /* Not the file's Blossom address: another path, a query, a fragment, a
   * bad extension. */
  const gchar *const paths[] = { "https://blossom.example.com/admin", "https://blossom.example.com/%s?x=1",
                                 "https://blossom.example.com/%s#top",
                                 "https://blossom.example.com/%s.j-p-g",
                                 "https://blossom.example.com/%s/extra" };
  for (guint i = 0; i < G_N_ELEMENTS(paths); i++) {
    g_autoptr(GhNip17File) aimed = gh_nip17_file_copy(file);
    g_free(aimed->url);
    aimed->url = g_strdup_printf(paths[i], file->x);
    download(&f, NULL, aimed, &r, NULL);
    g_test_message("refused: %s", aimed->url);
    g_assert_error(r.error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  }
  g_assert_cmpuint(blossom_fixture_count(f.blossom, NULL), ==, before);

  /* The real setting, not the fixture seam: live host preflight and HTTP
   * connection policy both allow this same loopback file, and revoke it. */
  const gchar *servers[] = { blossom_fixture_url(f.blossom), "https://printer.local", NULL };
  g_settings_set_boolean(f.settings, "allow-local-network", TRUE);
  g_auto(GStrv) local = gh_blossom_client_dup_public_servers(f.client, servers);
  g_assert_cmpuint(g_strv_length(local), ==, 2);
  download(&f, NULL, file, &r, NULL);
  g_assert_no_error(r.error);
  g_assert_nonnull(r.bytes);
  result_clear(&r);
  g_settings_set_string(f.settings, "network-mode", "tor");
  g_auto(GStrv) tor = gh_blossom_client_dup_public_servers(f.client, servers);
  g_assert_cmpuint(g_strv_length(tor), ==, 0);
  g_settings_set_string(f.settings, "network-mode", "none");
  g_settings_set_boolean(f.settings, "allow-local-network", FALSE);
  g_auto(GStrv) public = gh_blossom_client_dup_public_servers(f.client, servers);
  g_assert_cmpuint(g_strv_length(public), ==, 0);
  download(&f, NULL, file, &r, NULL);
  g_assert_error(r.error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  result_clear(&r);
  g_settings_reset(f.settings, "allow-local-network");

  /* With the seam, the fixture's own address (and an extension) downloads. */
  gh_blossom_client_set_allow_private_hosts(f.client, TRUE);
  g_autoptr(GhNip17File) with_ext = gh_nip17_file_copy(file);
  g_free(with_ext->url);
  with_ext->url = g_strdup_printf("%s/%s.jpg", blossom_fixture_url(f.blossom), file->x);
  download(&f, NULL, with_ext, &r, NULL);
  g_assert_no_error(r.error);
  g_assert_nonnull(r.bytes);
  result_clear(&r);
  fixture_down(&f);
}

/* ---- nostrc-qi5e: DNS rebinding ------------------------------------------------------ */

/* A resolver for one public-looking name that leads to 127.0.0.1. */
#define REBIND_HOST "rebind.groundhog.test"

#define REBIND_TYPE_RESOLVER (rebind_resolver_get_type())
G_DECLARE_FINAL_TYPE(RebindResolver, rebind_resolver, REBIND, RESOLVER, GResolver)
struct _RebindResolver {
  GResolver parent_instance;
  guint lookups;
};
G_DEFINE_FINAL_TYPE(RebindResolver, rebind_resolver, G_TYPE_RESOLVER)

static GList *
rebind_lookup_flags(GResolver *resolver, const gchar *name, GResolverNameLookupFlags flags,
                    GCancellable *cancellable, GError **error)
{
  (void)cancellable;
  REBIND_RESOLVER(resolver)->lookups++;
  if (g_str_equal(name, REBIND_HOST) && !(flags & G_RESOLVER_NAME_LOOKUP_FLAGS_IPV6_ONLY))
    return g_list_append(NULL, g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4));
  g_set_error(error, G_RESOLVER_ERROR, G_RESOLVER_ERROR_NOT_FOUND, "no address for %s", name);
  return NULL;
}

static GList *
rebind_lookup(GResolver *resolver, const gchar *name, GCancellable *cancellable, GError **error)
{
  return rebind_lookup_flags(resolver, name, G_RESOLVER_NAME_LOOKUP_FLAGS_DEFAULT, cancellable,
                             error);
}

static void
rebind_lookup_flags_async(GResolver *resolver, const gchar *name, GResolverNameLookupFlags flags,
                          GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(resolver, cancellable, callback, data);
  GError *error = NULL;
  GList *addresses = rebind_lookup_flags(resolver, name, flags, cancellable, &error);
  if (addresses)
    g_task_return_pointer(task, addresses, (GDestroyNotify)g_resolver_free_addresses);
  else
    g_task_return_error(task, error);
}

static void
rebind_lookup_async(GResolver *resolver, const gchar *name, GCancellable *cancellable,
                    GAsyncReadyCallback callback, gpointer data)
{
  rebind_lookup_flags_async(resolver, name, G_RESOLVER_NAME_LOOKUP_FLAGS_DEFAULT, cancellable,
                            callback, data);
}

static GList *
rebind_lookup_finish(GResolver *resolver, GAsyncResult *result, GError **error)
{
  (void)resolver;
  return g_task_propagate_pointer(G_TASK(result), error);
}

static void
rebind_resolver_class_init(RebindResolverClass *klass)
{
  GResolverClass *resolver = G_RESOLVER_CLASS(klass);
  resolver->lookup_by_name = rebind_lookup;
  resolver->lookup_by_name_async = rebind_lookup_async;
  resolver->lookup_by_name_finish = rebind_lookup_finish;
  resolver->lookup_by_name_with_flags = rebind_lookup_flags;
  resolver->lookup_by_name_with_flags_async = rebind_lookup_flags_async;
  resolver->lookup_by_name_with_flags_finish = rebind_lookup_finish;
}

static void
rebind_resolver_init(RebindResolver *self)
{
  (void)self;
}

static gboolean
on_incoming(GSocketService *service, GSocketConnection *connection, GObject *source,
            gpointer data)
{
  (void)service;
  (void)source;
  (*(guint *)data)++;
  (void)g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
  return TRUE;
}

static gboolean
at_least_one(gpointer data)
{
  return *(guint *)data >= 1;
}

/* A sender's URL whose public-looking name resolves to the user's own machine
 * (DNS rebinding) passes the URL policy, and is refused where the connection
 * is made: nothing connects. With the test seam the same URL does connect,
 * which shows the name really leads to the listener. */
static void
test_download_rebinding(void)
{
  Fixture f;
  fixture_up(&f, "none");
  g_autoptr(GBytes) jpeg = make_jpeg(8 * 1024);
  Result r = { 0 };
  upload(&f, jpeg, &r, NULL);
  g_assert_no_error(r.error);
  g_autoptr(GhNip17File) file = g_steal_pointer(&r.file);

  g_autoptr(GResolver) previous = g_resolver_get_default();
  g_autoptr(RebindResolver) resolver = g_object_new(REBIND_TYPE_RESOLVER, NULL);
  g_resolver_set_default(G_RESOLVER(resolver));
  guint accepted = 0;
  g_autoptr(GSocketService) listener = g_socket_service_new();
  /* 127.0.0.1, where the name leads: a wildcard listener's port can be
   * another process's too (gh-test-port.h, nostrc-vzls). */
  guint16 port = gh_test_listen_loopback(G_SOCKET_LISTENER(listener));
  g_signal_connect(listener, "incoming", G_CALLBACK(on_incoming), &accepted);
  g_socket_service_start(listener);

  g_autoptr(GhNip17File) aimed = gh_nip17_file_copy(file);
  g_free(aimed->url);
  aimed->url = g_strdup_printf("https://" REBIND_HOST ":%u/%s", port, file->x);
  gh_blossom_client_set_allow_private_hosts(f.client, FALSE);
  download(&f, NULL, aimed, &r, NULL);
  if (g_error_matches(r.error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED)) {
    g_assert_cmpuint(accepted, ==, 0);
    g_test_skip(r.error->message); /* Private TLS needs OpenSSL-backed libcurl. */
    goto out;
  }
  g_assert_error(r.error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_assert_cmpuint(resolver->lookups, >, 0); /* resolved when connecting */
  drain();
  g_assert_cmpuint(accepted, ==, 0);

  gh_blossom_client_set_allow_private_hosts(f.client, TRUE);
  download(&f, NULL, aimed, &r, NULL);
  g_assert_nonnull(r.error); /* no TLS there */
  spin_until(at_least_one, &accepted);
out:
  result_clear(&r);

  g_signal_handlers_disconnect_by_data(listener, &accepted);
  g_socket_service_stop(listener);
  drain();
  g_socket_listener_close(G_SOCKET_LISTENER(listener));
  g_resolver_set_default(previous);
  fixture_down(&f);
}

/* W25 review M1, re-review R3 (the reviewer's probe): a keyed upload (a
 * group picture) to a group-named server whose public-looking name passes
 * the preflight but resolves to 127.0.0.1 is refused at connect time
 * (GhNetHttpRequest.public_only): the resolver was asked, and nothing
 * connected. */
typedef struct { gboolean done; gchar *url; GError *error; } KeyedWait;
static gboolean keyed_done(gpointer d) { return ((KeyedWait *)d)->done; }
static void
on_keyed(GObject *source, GAsyncResult *result, gpointer data)
{
  KeyedWait *w = data;
  w->url = gh_blossom_client_upload_finish(GH_BLOSSOM_CLIENT(source), result, NULL, &w->error);
  w->done = TRUE;
}
static void
test_local_network_upload(void)
{
  Fixture f;
  fixture_up(&f, "none");
  gh_blossom_client_set_allow_private_hosts(f.client, FALSE);
  const gchar *servers[] = { blossom_fixture_url(f.blossom), NULL };
  g_autoptr(GBytes) blob = g_bytes_new_static("ciphertext", 10);
  g_autofree gchar *sha = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, blob);
  guint8 key[32];
  memset(key, 0x11, sizeof key);
  KeyedWait w = { 0 };
  gh_blossom_client_upload_keyed_async(f.client, servers, blob, sha, key, NULL, on_keyed, &w);
  spin_until(keyed_done, &w);
  g_assert_nonnull(w.error);
  g_assert_null(w.url);
  g_assert_cmpuint(blossom_fixture_count(f.blossom, NULL), ==, 0);
  g_clear_error(&w.error);
  w.done = FALSE;
  g_settings_set_boolean(f.settings, "allow-local-network", TRUE);
  gh_blossom_client_upload_keyed_async(f.client, servers, blob, sha, key, NULL, on_keyed, &w);
  spin_until(keyed_done, &w);
  g_assert_no_error(w.error);
  g_assert_nonnull(w.url);
  g_assert_cmpuint(blossom_fixture_count(f.blossom, "PUT"), ==, 1);
  g_free(w.url);
  g_settings_reset(f.settings, "allow-local-network");
  fixture_down(&f);
}

static void
test_keyed_upload_rebinding(void)
{
  Fixture f;
  fixture_up(&f, "none");
  g_autoptr(GResolver) previous = g_resolver_get_default();
  g_autoptr(RebindResolver) resolver = g_object_new(REBIND_TYPE_RESOLVER, NULL);
  g_resolver_set_default(G_RESOLVER(resolver));
  guint accepted = 0;
  g_autoptr(GSocketService) listener = g_socket_service_new();
  guint16 port = gh_test_listen_loopback(G_SOCKET_LISTENER(listener));
  g_signal_connect(listener, "incoming", G_CALLBACK(on_incoming), &accepted);
  g_socket_service_start(listener);
  g_autofree gchar *server = g_strdup_printf("https://" REBIND_HOST ":%u", port);
  const gchar *servers[] = { server, NULL };
  g_autoptr(GBytes) blob = g_bytes_new_static("ciphertext", 10);
  g_autofree gchar *sha = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, blob);
  guint8 key[32];
  memset(key, 0x11, sizeof key);
  gh_blossom_client_set_allow_private_hosts(f.client, FALSE);
  g_auto(GStrv) usable = gh_blossom_client_dup_public_servers(f.client, servers);
  g_assert_cmpuint(g_strv_length(usable), ==, 1); /* the name passes the preflight */
  KeyedWait w = { 0 };
  gh_blossom_client_upload_keyed_async(f.client, servers, blob, sha, key, NULL, on_keyed, &w);
  spin_until(keyed_done, &w);
  g_test_message("keyed upload result: %s", w.error ? w.error->message : "no error");
  g_assert_null(w.url);
  g_assert_nonnull(w.error);
  g_assert_cmpuint(resolver->lookups, >, 0);
  drain();
  g_test_message("connections accepted: %u", accepted);
  g_assert_cmpuint(accepted, ==, 0);
  g_clear_error(&w.error);
  g_signal_handlers_disconnect_by_data(listener, &accepted);
  g_socket_service_stop(listener);
  drain();
  g_socket_listener_close(G_SOCKET_LISTENER(listener));
  g_resolver_set_default(previous);
  fixture_down(&f);
}

/* ---- main ------------------------------------------------------------------------ */

static void
remove_tree(const gchar *path)
{
  GDir *dir = g_dir_open(path, 0, NULL);
  if (dir) {
    const gchar *name;
    while ((name = g_dir_read_name(dir))) {
      g_autofree gchar *child = g_build_filename(path, name, NULL);
      if (g_file_test(child, G_FILE_TEST_IS_DIR) && !g_file_test(child, G_FILE_TEST_IS_SYMLINK))
        remove_tree(child);
      else
        g_unlink(child);
    }
    g_dir_close(dir);
  }
  g_rmdir(path);
}

static GStrv account_servers(GObject *owner)
{
  return gh_social_lists_dup_servers(GH_SOCIAL_LISTS(owner), NULL);
}
static gboolean save_servers(GObject *owner, const gchar *const *servers, GError **error)
{
  return gh_social_lists_set_servers(GH_SOCIAL_LISTS(owner), servers, error);
}
static void
test_account_server_source(void)
{
  Fixture f;
  fixture_up(&f, "none");
  gh_blossom_client_set_servers(f.client, NULL);
  const gchar *legacy[] = { blossom_fixture_url(f.blossom), NULL };
  g_settings_set_strv(f.settings, "blossom-servers", legacy);
  g_autoptr(GBytes) jpeg = make_jpeg(4096);
  Result r = {0};
  upload(&f, jpeg, &r, NULL);
  g_assert_error(r.error, GH_BLOSSOM_ERROR, GH_BLOSSOM_ERROR_NO_SERVER);
  g_assert_cmpuint(blossom_fixture_count(f.blossom, NULL), ==, 0); /* global key is not a source */
  result_clear(&r);
  GhStore *store = fixture_store(&f);
  g_assert_true(gh_store_exec(store, "UPDATE social_preferences SET blossom_imported=0", NULL));
  g_autoptr(GhSocialLists) social = gh_social_lists_new_with_settings(NULL, f.settings);
  g_assert_true(gh_social_lists_bind_store(social, store, 1, NULL));
  gh_blossom_client_set_server_source(f.client, G_OBJECT(social), account_servers, save_servers);
  const gchar *changed_global[] = { "https://must-not-be-contacted.invalid", NULL };
  g_settings_set_strv(f.settings, "blossom-servers", changed_global);
  upload(&f, jpeg, &r, NULL);
  g_assert_no_error(r.error); g_assert_nonnull(r.file);
  guint requests = blossom_fixture_count(f.blossom, NULL);
  g_assert_cmpuint(requests, >, 0);
  result_clear(&r);
  g_assert_true(gh_blossom_client_save_servers(f.client, NULL, NULL));
  upload(&f, jpeg, &r, NULL);
  g_assert_error(r.error, GH_BLOSSOM_ERROR, GH_BLOSSOM_ERROR_NO_SERVER);
  g_assert_cmpuint(blossom_fixture_count(f.blossom, NULL), ==, requests);
  result_clear(&r);
  GhStore *other = gh_store_open_ephemeral(alice, NULL, NULL);
  g_assert_true(gh_social_lists_bind_store(social, other, 2, NULL));
  g_auto(GStrv) fresh = gh_blossom_client_dup_servers(f.client);
  g_assert_null(fresh[0]); /* a fresh account never inherits the legacy setting */
  g_assert_true(gh_store_exec(other, "UPDATE social_preferences SET blossom_imported=0", NULL));
  g_settings_set_strv(f.settings, "blossom-servers", legacy);
  g_assert_true(gh_social_lists_bind_store(social, other, 3, NULL));
  g_auto(GStrv) migrated = gh_blossom_client_dup_servers(f.client);
  g_assert_cmpstr(migrated[0], ==, legacy[0]);
  gh_social_lists_close(social); gh_store_close(other);
  g_auto(GStrv) closed = gh_blossom_client_dup_servers(f.client);
  g_assert_null(closed[0]);
  fixture_down(&f);
}

int
main(int argc, char **argv)
{
  /* Private XDG directories and TMPDIR under one root before GLib reads them. */
  const gchar *base = g_getenv("TMPDIR");
  gchar *template = g_build_filename(base && *base ? base : "/tmp", "groundhog-blossom-XXXXXX",
                                     NULL);
  if (!mkdtemp(template))
    g_error("cannot create the test root: %s", g_strerror(errno));
  char *real = realpath(template, NULL);
  g_assert_nonnull(real);
  root = g_strdup(real);
  free(real);
  g_free(template);
  for (guint i = 0; i < G_N_ELEMENTS(xdg_names); i++) {
    g_autofree gchar *dir = root_dir(xdg_names[i]);
    g_assert_cmpint(g_mkdir(dir, 0700), ==, 0);
    g_setenv(xdg_vars[i], dir, TRUE);
  }
  g_setenv("G_MESSAGES_DEBUG", "all", TRUE);
  g_setenv("GIO_USE_VFS", "local", TRUE);
  g_test_init(&argc, &argv, NULL);
  canary_log_capture_install();
  g_autofree gchar *uuid = g_uuid_string_random();
  file_canary = g_strdup_printf("G21-FILE-PLAINTEXT-CANARY-%s", uuid);
  g_test_add_func("/groundhog/blossom/no-server", test_no_server);
  g_test_add_func("/groundhog/blossom/strict-encrypted-upload", test_strict_encrypted_upload);
  g_test_add_func("/groundhog/blossom/media-only-sniffs-body", test_media_only_sniffs_body);
  g_test_add_func("/groundhog/blossom/at1-round-trip", test_at1_round_trip);
  g_test_add_func("/groundhog/blossom/nostr-share-kind15", test_nostr_share_kind15);
  g_test_add_func("/groundhog/blossom/at2-tampered-download", test_at2_tampered_download);
  g_test_add_func("/groundhog/blossom/at3-size-cap", test_at3_size_cap);
  g_test_add_func("/groundhog/blossom/at6-upload-auth-key", test_at6_upload_auth_key);
  g_test_add_func("/groundhog/blossom/at8-cancel", test_at8_cancel);
  g_test_add_func("/groundhog/blossom/at9-tor", test_at9_tor);
  g_test_add_func("/groundhog/blossom/mode-change-in-flight", test_mode_change_in_flight);
  g_test_add_func("/groundhog/blossom/local-policy-revoked-in-flight", test_local_policy_revoked_in_flight);
  g_test_add_func("/groundhog/blossom/download-address-policy", test_download_address_policy);
  g_test_add_func("/groundhog/blossom/download-rebinding", test_download_rebinding);
  g_test_add_func("/groundhog/blossom/keyed-upload-rebinding", test_keyed_upload_rebinding);
  g_test_add_func("/groundhog/blossom/local-network-upload", test_local_network_upload);
  g_test_add_func("/groundhog/blossom/account-server-source-legacy-import", test_account_server_source);
  int status = g_test_run();
  canary_log_capture_uninstall();
  remove_tree(root);
  g_free(root);
  g_free(file_canary);
  return status;
}
