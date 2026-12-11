/* Included by the NIP-29 service driver after its isolated Buzz fixtures. */
#include "gh-buzz-media.h"
#include <nostr/bud02/auth.h>
#include <glib/gstdio.h>

static const gchar media_png[] =
  "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+j9ioAAAAASUVORK5CYII=";

typedef struct {
  GBytes *body;
  gchar *origin, *hash, *redirect;
  guint puts, gets, foreign;
  gboolean corrupt, redirect_get, foreign_descriptor, hold, unavailable;
  SoupServerMessage *held;
} BuzzMediaServer;

static void
buzz_media_foreign(SoupServer *server, SoupServerMessage *msg, const char *path,
                  GHashTable *query, gpointer data)
{
  (void)server;
  (void)path;
  (void)query;
  ((BuzzMediaServer *)data)->foreign++;
  soup_server_message_set_status(msg, 500, NULL);
}

static void
buzz_media_http(SoupServer *server, SoupServerMessage *msg, const char *path,
               GHashTable *query, gpointer data)
{
  (void)server;
  BuzzMediaServer *fixture = data;
  g_assert_null(query);
  gboolean put = g_str_equal(soup_server_message_get_method(msg), "PUT");
  SoupMessageHeaders *headers = soup_server_message_get_request_headers(msg);
  NostrEvent *auth = NULL;
  g_assert_cmpint(nostr_bud02_parse_auth_header(soup_message_headers_get_one(headers, "Authorization"),
    &auth), ==, NOSTR_BUD02_OK);
  g_assert_true(nostr_event_check_signature(auth));
  g_assert_cmpint(nostr_event_get_kind(auth), ==, 24242);
  g_assert_cmpstr(nostr_event_get_pubkey(auth), ==, hex_alice);
  g_assert_cmpstr(nostr_bud02_get_action(auth), ==, put ? "upload" : "get");
  g_assert_cmpstr(nostr_bud02_get_hash(auth), ==, fixture->hash);
  g_autofree gchar *bound = g_strconcat(fixture->origin, "/", NULL);
  g_assert_cmpstr(nostr_bud02_get_server(auth), ==, bound);
  gint64 lifetime = nostr_bud02_get_expiration(auth) - nostr_event_get_created_at(auth);
  g_assert_cmpint(lifetime, >, 0);
  g_assert_cmpint(lifetime, <=, 60);
  nostr_event_free(auth);
  gsize size = 0;
  const gchar *bytes = g_bytes_get_data(fixture->body, &size);
  g_autofree gchar *blob = g_strdup_printf("/media/%s.png", fixture->hash);
  if (put) {
    fixture->puts++;
    g_assert_cmpstr(path, ==, "/media/upload");
    g_assert_cmpstr(soup_message_headers_get_one(headers, "X-SHA-256"), ==, fixture->hash);
    SoupMessageBody *request = soup_server_message_get_request_body(msg);
    g_assert_cmpmem(request->data, request->length, bytes, size);
    g_autofree gchar *json = g_strdup_printf(
      "{\"url\":\"%s%s\",\"sha256\":\"%s\",\"type\":\"image/png\",\"size\":%" G_GSIZE_FORMAT ",\"uploaded\":1700000000,\"dim\":\"1x1\"}",
      fixture->foreign_descriptor ? fixture->redirect : fixture->origin, blob, fixture->hash, size);
    buzz_relay_json(msg, 200, json);
    return;
  }
  fixture->gets++;
  g_assert_cmpstr(soup_server_message_get_method(msg), ==, "GET");
  g_assert_cmpstr(path, ==, blob);
  if (fixture->redirect_get) {
    g_autofree gchar *destination = g_strconcat(fixture->redirect, blob, NULL);
    soup_server_message_set_redirect(msg, 307, destination);
  } else if (fixture->unavailable) {
    soup_server_message_set_status(msg, 404, NULL);
  } else {
    soup_server_message_set_status(msg, 200, NULL);
    if (fixture->corrupt)
      soup_server_message_set_response(msg, "image/png", SOUP_MEMORY_STATIC, "wrong digest", 12);
    else
      soup_server_message_set_response(msg, "image/png", SOUP_MEMORY_COPY, bytes, size);
    if (fixture->hold) {
      soup_server_message_pause(msg);
      fixture->held = g_object_ref(msg);
    }
  }
}

typedef struct {
  gboolean done;
  GhBuzzMediaDescriptor *descriptor;
  GBytes *bytes;
  GError *error;
} BuzzMediaResult;

static gboolean buzz_media_done(gpointer data) { return ((BuzzMediaResult *)data)->done; }
static gboolean buzz_media_held(gpointer data) { return ((BuzzMediaServer *)data)->held != NULL; }

static void
buzz_media_uploaded(GObject *source, GAsyncResult *result, gpointer data)
{
  BuzzMediaResult *r = data;
  r->descriptor = gh_buzz_media_upload_finish(GH_BUZZ_MEDIA(source), result, &r->error);
  r->done = TRUE;
}

static void
buzz_media_downloaded(GObject *source, GAsyncResult *result, gpointer data)
{
  BuzzMediaResult *r = data;
  r->bytes = gh_buzz_media_download_finish(GH_BUZZ_MEDIA(source), result, &r->error);
  r->done = TRUE;
}

static void
buzz_media_refused(BuzzMediaResult *r, GQuark domain, gint code)
{
  gh_test_spin_until(buzz_media_done, r);
  g_assert_null(r->descriptor);
  g_assert_null(r->bytes);
  g_assert_error(r->error, domain, code);
  g_clear_error(&r->error);
  r->done = FALSE;
}

typedef struct { GhNip29Room *room; const gchar *id; guint count; } MediaProjection;
static gboolean
buzz_media_projected(gpointer data)
{
  MediaProjection *expected = data;
  g_autoptr(GhMessage) message = gh_nip29_room_get_thread_message(expected->room, expected->id, NULL);
  return message && gh_message_is_signed(message) &&
    gh_message_count_buzz_attachments(message) == expected->count;
}

static gchar *
buzz_media_receive(BuzzFixture *f, const gchar *url, const gchar *hash, gint64 at)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, 9);
  nostr_event_set_created_at(event, at);
  nostr_event_set_content(event, "");
  g_autofree gchar *link = g_strconcat("url ", url, NULL);
  g_autofree gchar *digest = g_strconcat("x ", hash, NULL);
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("h", BUZZ_CHAN, NULL));
  nostr_tags_append(tags, nostr_tag_new("imeta", link, digest, "m image/png", NULL));
  nostr_event_set_tags(event, tags);
  g_assert_cmpint(nostr_event_sign(event, gh_test_secret[KEY_BOB]), ==, 0);
  gchar *id = g_strdup(nip29_event_id(event));
  nip29_store(&f->relay, event);
  return id;
}

static void
buzz_test_media(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = NULL;
  g_autoptr(GhNip29Room) room = buzz_edit_up(&f, &workspace);
  g_autoptr(GhBuzzMedia) media = gh_buzz_workspace_dup_media(workspace);
  g_assert_nonnull(media);
  gsize size = 0;
  guint8 *png = g_base64_decode(media_png, &size);
  g_autoptr(GBytes) contents = g_bytes_new_take(png, size);
  g_autofree gchar *origin = gh_nip11_document_url(f.relay.url, NULL);
  gsize len = strlen(origin);
  if (origin[len - 1] == '/')
    origin[len - 1] = 0;
  g_autofree gchar *hash = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, contents);
  g_autoptr(SoupServer) foreign = soup_server_new(NULL, NULL);
  g_assert_true(soup_server_listen_local(foreign, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, NULL));
  GSList *uris = soup_server_get_uris(foreign);
  GUri *foreign_uri = uris->data;
  g_autofree gchar *foreign_origin = g_uri_join(0, "http", NULL, g_uri_get_host(foreign_uri),
                                                g_uri_get_port(foreign_uri), "", NULL, NULL);
  g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
  BuzzMediaServer server = {.body = contents, .origin = origin, .hash = hash, .redirect = foreign_origin};
  soup_server_add_handler(foreign, "/media", buzz_media_foreign, &server, NULL);
  soup_server_add_handler(f.relay.server, "/media", buzz_media_http, &server, NULL);
  gchar dir[] = "w8-media-XXXXXX";
  g_assert_nonnull(g_mkdtemp(dir));
  g_autofree gchar *path = g_build_filename(dir, "fixture.png", NULL);
  g_assert_true(g_file_set_contents(path, (const gchar *)png, size, NULL));
  g_autoptr(GFile) file = g_file_new_for_path(path);
  BuzzMediaResult r = {0};
  g_autofree gchar *gvfs_path = g_build_filename(g_get_user_runtime_dir(), "gvfs", "fixture.png", NULL);
  g_autoptr(GFile) gvfs_file = g_file_new_for_path(gvfs_path);
  gh_buzz_media_upload_async(media, room, gvfs_file, NULL, buzz_media_uploaded, &r);
  buzz_media_refused(&r, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
  g_assert_cmpuint(server.puts, ==, 0);
  gh_buzz_media_upload_async(media, room, file, NULL, buzz_media_uploaded, &r);
  gh_test_spin_until(buzz_media_done, &r);
  g_assert_no_error(r.error);
  g_autoptr(GhBuzzMediaDescriptor) descriptor = r.descriptor;
  r = (BuzzMediaResult){0};
  g_assert_nonnull(descriptor);
  g_assert_cmpstr(descriptor->sha256, ==, hash);
  g_assert_cmpuint(descriptor->size, ==, size);
  g_assert_cmpuint(server.puts, ==, 1);
  server.foreign_descriptor = TRUE;
  gh_buzz_media_upload_async(media, room, file, NULL, buzz_media_uploaded, &r);
  buzz_media_refused(&r, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
  server.foreign_descriptor = FALSE;
  g_assert_cmpuint(server.foreign, ==, 0);
  g_assert_cmpint(g_remove(path), ==, 0);
  g_assert_cmpint(g_rmdir(dir), ==, 0);

  NostrTag *tag = gh_buzz_media_descriptor_imeta(descriptor);
  g_autoptr(GhNip29Op) op = gh_nip29_room_send_buzz_media(room, NULL, NULL, "", FALSE, tag, NULL);
  nostr_tag_free(tag);
  g_assert_nonnull(op);
  g_autofree gchar *sent_id = g_strdup(gh_nip29_op_get_event_id(op));
  MediaProjection sent = {room, sent_id, 1};
  gh_test_spin_until(buzz_media_projected, &sent);
  NostrEvent *published = NULL;
  for (guint i = 0; i < f.relay.events->len && !published; i++) {
    NostrEvent *event = g_ptr_array_index(f.relay.events, i);
    if (g_str_equal(nip29_event_id(event), sent_id))
      published = event;
  }
  g_assert_nonnull(published);
  g_assert_cmpint(nostr_event_get_kind(published), ==, 9);
  g_assert_cmpstr(nostr_event_get_content(published), ==, "");

  tag = gh_buzz_media_descriptor_imeta(descriptor);
  g_autoptr(GhNip29Op) reply = gh_nip29_room_send_buzz_media(room, sent_id, sent_id, "", FALSE, tag, NULL);
  nostr_tag_free(tag);
  g_assert_nonnull(reply);
  g_autofree gchar *reply_id = g_strdup(gh_nip29_op_get_event_id(reply));
  MediaProjection thread = {room, reply_id, 1};
  gh_test_spin_until(buzz_media_projected, &thread);
  g_autoptr(GhMessage) reply_message = gh_nip29_room_get_thread_message(room, reply_id, NULL);
  g_assert_cmpstr(gh_message_get_buzz_root(reply_message), ==, sent_id);

  gh_buzz_media_download_async(media, room, sent_id, 0, NULL, buzz_media_downloaded, &r);
  gh_test_spin_until(buzz_media_done, &r);
  g_assert_no_error(r.error);
  g_assert_true(g_bytes_equal(contents, r.bytes));
  g_bytes_unref(r.bytes);
  r = (BuzzMediaResult){0};
  guint gets = server.gets;
  gint64 at = gh_clock_get_unix(f.core.clock);
  g_autofree gchar *relative = g_strdup_printf("/media/%s.png", hash);
  g_autofree gchar *off_origin = g_strconcat(foreign_origin, relative, NULL);
  g_autofree gchar *foreign_id = buzz_media_receive(&f, off_origin, hash, at - 10);
  MediaProjection incoming = {room, foreign_id, 1};
  gh_test_spin_until(buzz_media_projected, &incoming);
  gh_buzz_media_download_async(media, room, foreign_id, 0, NULL, buzz_media_downloaded, &r);
  buzz_media_refused(&r, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
  g_assert_cmpuint(server.foreign, ==, 0);
  g_assert_cmpuint(server.gets, ==, gets);
  g_autofree gchar *wrong_hash = g_strdup(hash);
  wrong_hash[0] = wrong_hash[0] == '0' ? '1' : '0';
  g_autofree gchar *mismatch = buzz_media_receive(&f, relative, wrong_hash, at - 11);
  incoming.id = mismatch;
  gh_test_spin_until(buzz_media_projected, &incoming);
  gh_buzz_media_download_async(media, room, mismatch, 0, NULL, buzz_media_downloaded, &r);
  buzz_media_refused(&r, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
  g_assert_cmpuint(server.gets, ==, gets);

  g_autofree gchar *relative_id = buzz_media_receive(&f, relative, hash, at - 9);
  incoming.id = relative_id;
  gh_test_spin_until(buzz_media_projected, &incoming);
  server.redirect_get = TRUE;
  gh_buzz_media_download_async(media, room, relative_id, 0, NULL, buzz_media_downloaded, &r);
  buzz_media_refused(&r, G_IO_ERROR, G_IO_ERROR_FAILED);
  server.redirect_get = FALSE;
  g_assert_cmpuint(server.foreign, ==, 0);
  server.corrupt = TRUE;
  gh_buzz_media_download_async(media, room, relative_id, 0, NULL, buzz_media_downloaded, &r);
  buzz_media_refused(&r, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
  server.corrupt = FALSE;
  server.unavailable = TRUE;
  gh_buzz_media_download_async(media, room, sent_id, 0, NULL, buzz_media_downloaded, &r);
  buzz_media_refused(&r, GH_NET_HTTP_ERROR, 404);
  server.unavailable = FALSE;

  server.hold = TRUE;
  gh_buzz_media_download_async(media, room, relative_id, 0, NULL, buzz_media_downloaded, &r);
  gh_test_spin_until(buzz_media_held, &server);
  nip29_store(&f.relay, buzz_edit_signed(40003, at - 1, BUZZ_CHAN, relative_id, "removed", FALSE, KEY_BOB));
  incoming.count = 0;
  gh_test_spin_until(buzz_media_projected, &incoming);
  buzz_media_refused(&r, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  soup_server_message_unpause(server.held);
  g_clear_object(&server.held);
  gets = server.gets;
  gh_buzz_media_download_async(media, room, relative_id, 0, NULL, buzz_media_downloaded, &r);
  buzz_media_refused(&r, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
  g_assert_cmpuint(server.gets, ==, gets);

  gh_buzz_media_download_async(media, room, sent_id, 0, NULL, buzz_media_downloaded, &r);
  gh_test_spin_until(buzz_media_held, &server);
  g_settings_set_string(f.core.settings, "current-npub", npub_bob);
  gh_test_spin_until(bob_active, f.core.accounts);
  buzz_media_refused(&r, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  soup_server_message_unpause(server.held);
  g_clear_object(&server.held);
  soup_server_disconnect(foreign);
  buzz_down(&f);
}
