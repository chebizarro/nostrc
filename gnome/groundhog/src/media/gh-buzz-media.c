#include "gh-buzz-media.h"
#include "gh-attachment-path.h"
#include "gh-nip11.h"

#include <glib/gi18n.h>
#include <jansson.h>
#include <nostr/bud02/auth.h>

G_DEFINE_AUTOPTR_CLEANUP_FUNC(json_t, json_decref)

struct _GhBuzzMedia {
  GObject parent_instance;
  GhNetHttp *http;
  GhAccountController *accounts;
  gchar *account, *relay;
  GUri *origin;
  GCancellable *epoch, *account_cancel;
  guint64 generation;
};

G_DEFINE_TYPE(GhBuzzMedia, gh_buzz_media, G_TYPE_OBJECT)

typedef struct {
  GhNip29Room *room;
  GCancellable *cancel, *caller, *epoch;
  gulong epoch_id, account_id, caller_id, access_id, writable_id, projection_id;
  GCancellable *account_cancel;
  gchar *message_id, *url, *mime;
  guint index;
  gchar hash[65], auth_id[65];
  gint64 expires;
  GBytes *body;
} Transfer;

void
gh_buzz_media_descriptor_free(GhBuzzMediaDescriptor *d)
{
  if (!d)
    return;
  g_free(d->url);
  g_free(d->sha256);
  g_free(d->mime);
  g_free(d->dimensions);
  g_free(d);
}

NostrTag *
gh_buzz_media_descriptor_imeta(const GhBuzzMediaDescriptor *d)
{
  g_autofree gchar *url = g_strconcat("url ", d->url, NULL);
  g_autofree gchar *hash = g_strconcat("x ", d->sha256, NULL);
  g_autofree gchar *mime = g_strconcat("m ", d->mime, NULL);
  g_autofree gchar *size = g_strdup_printf("size %" G_GSIZE_FORMAT, d->size);
  NostrTag *tag = nostr_tag_new("imeta", url, mime, hash, size, NULL);
  if (d->dimensions) {
    g_autofree gchar *dimensions = g_strconcat("dim ", d->dimensions, NULL);
    nostr_tag_append(tag, dimensions);
  }
  return tag;
}

static void
gh_buzz_media_finalize(GObject *object)
{
  GhBuzzMedia *self = GH_BUZZ_MEDIA(object);
  g_clear_object(&self->http);
  g_clear_object(&self->accounts);
  g_clear_object(&self->epoch);
  g_clear_object(&self->account_cancel);
  g_clear_pointer(&self->origin, g_uri_unref);
  g_free(self->account);
  g_free(self->relay);
  G_OBJECT_CLASS(gh_buzz_media_parent_class)->finalize(object);
}

static void gh_buzz_media_class_init(GhBuzzMediaClass *klass)
{
  G_OBJECT_CLASS(klass)->finalize = gh_buzz_media_finalize;
}

static void gh_buzz_media_init(GhBuzzMedia *self) { (void)self; }

GhBuzzMedia *
gh_buzz_media_new(GhNetHttp *http, GhAccountController *accounts, const gchar *account,
                  guint64 generation, const gchar *relay, GCancellable *epoch)
{
  g_autofree gchar *url = gh_nip11_document_url(relay, NULL);
  g_autoptr(GUri) origin = url ? g_uri_parse(url, G_URI_FLAGS_SCHEME_NORMALIZE, NULL) : NULL;
  if (!origin)
    return NULL;
  GhBuzzMedia *self = g_object_new(GH_TYPE_BUZZ_MEDIA, NULL);
  self->http = g_object_ref(http);
  self->accounts = g_object_ref(accounts);
  self->account = g_strdup(account);
  self->generation = generation;
  self->relay = g_strdup(relay);
  self->origin = g_steal_pointer(&origin);
  self->epoch = g_object_ref(epoch);
  self->account_cancel = g_object_ref(gh_account_controller_get_cancellable(accounts));
  return self;
}

static gchar *
endpoint(GhBuzzMedia *self, const gchar *path)
{
  return g_uri_join(G_URI_FLAGS_SCHEME_NORMALIZE, g_uri_get_scheme(self->origin), NULL,
                    g_uri_get_host(self->origin), g_uri_get_port(self->origin), path, NULL, NULL);
}

/* Accept one literal blob route. In particular, a thumbnail is not the blob
 * whose digest appears in its name. Never use the input URI for the request. */
static gchar *
blob_url(GhBuzzMedia *self, const gchar *input, gchar hash[65])
{
  if (!input || strlen(input) > 2048 || strpbrk(input, "%\\?#\r\n\t "))
    return NULL;
  g_autoptr(GUri) uri = NULL;
  const gchar *path = input;
  if (!g_str_has_prefix(input, "/media/")) {
    uri = g_uri_parse(input, G_URI_FLAGS_SCHEME_NORMALIZE, NULL);
    if (!uri || !g_uri_get_host(uri) || g_uri_get_userinfo(uri) ||
        g_ascii_strcasecmp(g_uri_get_host(uri), g_uri_get_host(self->origin)) ||
        g_strcmp0(g_uri_get_scheme(uri), g_uri_get_scheme(self->origin)) ||
        g_uri_get_port(uri) != g_uri_get_port(self->origin))
      return NULL;
    path = g_uri_get_path(uri);
  }
  if (!path || !g_str_has_prefix(path, "/media/") || strlen(path + 7) < 64)
    return NULL;
  const gchar *p = path + 7;
  for (guint i = 0; i < 64; i++)
    if (!(g_ascii_isdigit(p[i]) || (p[i] >= 'a' && p[i] <= 'f')))
      return NULL;
  if (p[64]) {
    const gchar *ext = p + 65;
    if (p[64] != '.' || !*ext || strlen(ext) > 16)
      return NULL;
    for (; *ext; ext++)
      if (!g_ascii_isalnum(*ext))
        return NULL;
  }
  memcpy(hash, p, 64);
  hash[64] = 0;
  return endpoint(self, path);
}

static json_t *
attachment_tags(GhMessage *message, json_t **root)
{
  const gchar *effective = gh_message_get_buzz_effective_json(message);
  *root = effective ? json_loads(effective, JSON_REJECT_DUPLICATES, NULL) : NULL;
  return json_object_get(*root, "tags");
}

static gboolean
is_imeta(json_t *tag)
{
  return g_strcmp0(json_string_value(json_array_get(tag, 0)), "imeta") == 0;
}

static gchar *
resolve(GhBuzzMedia *self, Transfer *tr, gchar hash[65])
{
  g_autoptr(GhMessage) message = gh_nip29_room_get_thread_message(tr->room, tr->message_id, NULL);
  if (!message || !gh_message_is_signed(message))
    return NULL;
  g_autoptr(json_t) root = NULL;
  json_t *tags = attachment_tags(message, &root), *tag;
  size_t i;
  guint remaining = tr->index;
  json_array_foreach(tags, i, tag) {
    if (!is_imeta(tag) || remaining-- != 0)
      continue;
    const gchar *url = NULL, *x = NULL;
    for (size_t j = 1; j < json_array_size(tag); j++) {
      json_t *value = json_array_get(tag, j);
      const gchar *s = json_string_value(value);
      if (!s || strlen(s) != json_string_length(value))
        return NULL;
      if (g_str_has_prefix(s, "url ")) {
        if (url)
          return NULL;
        url = s + 4;
      } else if (g_str_has_prefix(s, "x ")) {
        if (x)
          return NULL;
        x = s + 2;
      }
    }
    g_autofree gchar *canonical = blob_url(self, url, hash);
    if (canonical && (!x || g_str_equal(x, hash)))
      return g_steal_pointer(&canonical);
    return NULL;
  }
  return NULL;
}

static void
forward_cancel(GCancellable *source, gpointer target)
{
  (void)source;
  g_cancellable_cancel(target);
}

static void
room_changed(GObject *room, GParamSpec *prop, gpointer data)
{
  (void)room;
  (void)prop;
  g_cancellable_cancel(data);
}

static void
projection_changed(GhNip29Room *room, gpointer data)
{
  (void)room;
  g_cancellable_cancel(data);
}

static void
transfer_free(gpointer data)
{
  Transfer *tr = data;
  if (tr->caller_id)
    g_cancellable_disconnect(tr->caller, tr->caller_id);
  if (tr->epoch_id)
    g_cancellable_disconnect(tr->epoch, tr->epoch_id);
  g_object_unref(tr->epoch);
  if (tr->account_id)
    g_cancellable_disconnect(tr->account_cancel, tr->account_id);
  g_object_unref(tr->account_cancel);
  if (tr->room) {
    g_signal_handler_disconnect(tr->room, tr->access_id);
    if (tr->writable_id)
      g_signal_handler_disconnect(tr->room, tr->writable_id);
    if (tr->projection_id)
      g_signal_handler_disconnect(tr->room, tr->projection_id);
  }
  g_clear_object(&tr->room);
  g_clear_object(&tr->caller);
  g_clear_object(&tr->cancel);
  g_clear_pointer(&tr->body, g_bytes_unref);
  g_free(tr->message_id);
  g_free(tr->url);
  g_free(tr->mime);
  g_free(tr);
}

static gboolean
current(GhBuzzMedia *self, Transfer *tr)
{
  return !g_cancellable_is_cancelled(self->epoch) && !g_cancellable_is_cancelled(tr->cancel) &&
    self->generation == gh_account_controller_get_generation(self->accounts) &&
    gh_account_controller_get_state(self->accounts) == GH_ACCOUNT_STATE_ACTIVE &&
    (!tr->room || (gh_nip29_room_get_buzz_access(tr->room) &&
      g_strcmp0(gh_nip29_room_get_relay_url(tr->room), self->relay) == 0 &&
      (tr->message_id || !gh_nip29_room_get_buzz_read_only(tr->room))));
}

static gboolean
check_current(GTask *task)
{
  if (current(g_task_get_source_object(task), g_task_get_task_data(task)))
    return TRUE;
  g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "%s", _("Workspace access changed"));
  return FALSE;
}

static GTask *
transfer_new(GhBuzzMedia *self, GhNip29Room *room, const gchar *id, guint index,
             GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  Transfer *tr = g_new0(Transfer, 1);
  tr->message_id = g_strdup(id);
  tr->index = index;
  tr->cancel = g_cancellable_new();
  tr->epoch = g_object_ref(self->epoch);
  tr->epoch_id = g_cancellable_connect(tr->epoch, G_CALLBACK(forward_cancel), tr->cancel, NULL);
  tr->account_cancel = g_object_ref(self->account_cancel);
  tr->account_id = g_cancellable_connect(tr->account_cancel, G_CALLBACK(forward_cancel), tr->cancel, NULL);
  if (cancel) {
    tr->caller = g_object_ref(cancel);
    tr->caller_id = g_cancellable_connect(cancel, G_CALLBACK(forward_cancel), tr->cancel, NULL);
  }
  if (room) {
    tr->room = g_object_ref(room);
    tr->access_id = g_signal_connect(room, "notify::buzz-access", G_CALLBACK(room_changed), tr->cancel);
    if (id)
      tr->projection_id = g_signal_connect(room, "buzz-projection-changed", G_CALLBACK(projection_changed), tr->cancel);
    else
      tr->writable_id = g_signal_connect(room, "notify::buzz-read-only", G_CALLBACK(room_changed), tr->cancel);
  }
  GTask *task = g_task_new(self, tr->cancel, callback, data);
  g_task_set_task_data(task, tr, transfer_free);
  return task;
}

static gboolean
valid_mime(const gchar *s)
{
  return s && strlen(s) <= 128 && strchr(s, '/') &&
    strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/+.-_") == strlen(s);
}

static GhBuzzMediaDescriptor *
read_descriptor(GhBuzzMedia *self, Transfer *tr, GBytes *bytes)
{
  gsize size;
  const gchar *data = g_bytes_get_data(bytes, &size);
  g_autoptr(json_t) root = size ? json_loadb(data, size, JSON_REJECT_DUPLICATES, NULL) : NULL;
  const gchar *sha = json_string_value(json_object_get(root, "sha256"));
  const gchar *mime = json_string_value(json_object_get(root, "type"));
  const gchar *dim = json_string_value(json_object_get(root, "dim"));
  json_t *number = json_object_get(root, "size");
  json_t *uploaded = json_object_get(root, "uploaded");
  gchar path_hash[65];
  g_autofree gchar *url = blob_url(self, json_string_value(json_object_get(root, "url")), path_hash);
  if (!url || g_strcmp0(sha, tr->hash) || !g_str_equal(path_hash, tr->hash) || !valid_mime(mime) ||
      !json_is_integer(number) || json_integer_value(number) != (json_int_t)g_bytes_get_size(tr->body) ||
      !json_is_integer(uploaded) || json_integer_value(uploaded) < 0)
    return NULL;
  GhBuzzMediaDescriptor *d = g_new0(GhBuzzMediaDescriptor, 1);
  d->url = g_steal_pointer(&url);
  d->sha256 = g_strdup(sha);
  d->mime = g_strdup(mime);
  d->size = g_bytes_get_size(tr->body);
  if (dim && strlen(dim) <= 21) {
    gsize width = strspn(dim, "0123456789");
    if (width && dim[width] == 'x' && dim[width + 1] &&
        strspn(dim + width + 1, "0123456789") == strlen(dim + width + 1))
      d->dimensions = g_strdup(dim);
  }
  return d;
}

static void
http_done(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data;
  GhBuzzMedia *self = g_task_get_source_object(task);
  Transfer *tr = g_task_get_task_data(task);
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) bytes = gh_net_http_send_finish(GH_NET_HTTP(source), result, &error);
  if (!check_current(task))
    return;
  if (!bytes) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  if (!tr->message_id) {
    GhBuzzMediaDescriptor *d = read_descriptor(self, tr, bytes);
    if (d) {
      g_task_return_pointer(task, d, (GDestroyNotify)gh_buzz_media_descriptor_free);
      return;
    }
  } else {
    g_autofree gchar *sha = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, bytes);
    gchar path_hash[65];
    g_autofree gchar *url = resolve(self, tr, path_hash);
    if (g_strcmp0(url, tr->url) == 0 && g_str_equal(sha, tr->hash)) {
      g_task_return_pointer(task, g_steal_pointer(&bytes), (GDestroyNotify)g_bytes_unref);
      return;
    }
  }
  g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s", _("Attachment could not be verified"));
}

static void
signed_transfer(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autoptr(GTask) task = data;
  GhBuzzMedia *self = g_task_get_source_object(task);
  Transfer *tr = g_task_get_task_data(task);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *wire = gh_account_controller_sign_finish(result, &error);
  if (!check_current(task))
    return;
  gchar id[65];
  NostrEvent *event = nostr_event_new();
  char *header = NULL;
  if (wire && nostr_event_deserialize_signed(event, wire, NULL) == NOSTR_EVENT_VALIDATION_OK &&
      nostr_event_compute_id(event, id) == NOSTR_EVENT_VALIDATION_OK && g_str_equal(id, tr->auth_id) &&
      nostr_event_check_signature(event) &&
      tr->expires > g_get_real_time() / G_USEC_PER_SEC)
    header = nostr_bud02_create_auth_header(event);
  nostr_event_free(event);
  if (!header) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "%s", _("The signer did not authorize the attachment transfer"));
    return;
  }
  GhNetHttpRequest req = {
    .method = tr->message_id ? "GET" : "PUT", .uri = tr->url,
    .accept = tr->message_id ? "*/*" : "application/json", .authorization = header,
    .body = tr->body, .content_type = tr->mime, .x_sha256 = tr->body ? tr->hash : NULL,
    .max_bytes = tr->message_id ? GH_BUZZ_MEDIA_MAX_BYTES : 16 * 1024, .public_only = TRUE,
  };
  gh_net_http_send_async(self->http, &req, tr->cancel, http_done, g_object_ref(task));
  free(header);
}

static void
sign_transfer(GTask *task)
{
  GhBuzzMedia *self = g_task_get_source_object(task);
  Transfer *tr = g_task_get_task_data(task);
  if (!check_current(task))
    return;
  const gchar *host = g_uri_get_host(self->origin);
  if (gh_net_host_is_local(host) && !gh_net_http_allows_local_network(self->http)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "%s", _("Local network access is disabled"));
    return;
  }
  g_autofree gchar *server = endpoint(self, "/");
  tr->expires = g_get_real_time() / G_USEC_PER_SEC + 60;
  NostrEvent *event = nostr_bud02_create_auth_event(NOSTR_BUD02_ACTION_UPLOAD, tr->hash, tr->expires, server);
  /* The BUD-02 codec has no BUD-01 get enum; replace its one verb tag. */
  if (event && tr->message_id) {
    NostrTags *tags = nostr_event_get_tags(event);
    for (gsize i = 0; i < nostr_tags_size(tags); i++) {
      NostrTag *tag = nostr_tags_get(tags, i);
      if (g_strcmp0(nostr_tag_get_key(tag), "t") == 0)
        nostr_tag_set(tag, 1, "get");
    }
  }
  char *wire = NULL;
  if (event) {
    nostr_event_set_pubkey(event, self->account);
    g_autofree gchar *nonce = g_uuid_string_random();
    nostr_tags_append(nostr_event_get_tags(event), nostr_tag_new("nonce", nonce, NULL));
    if (nostr_event_compute_id(event, tr->auth_id) == NOSTR_EVENT_VALIDATION_OK)
      wire = nostr_event_serialize_compact(event);
    nostr_event_free(event);
  }
  if (!wire) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", _("Could not prepare the attachment signature"));
    return;
  }
  gh_account_controller_sign_with_cancellable_async(self->accounts, wire, tr->cancel, signed_transfer, g_object_ref(task));
  free(wire);
}

static void
read_file(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
  (void)source;
  GFile *file = data;
  g_autofree gchar *path = g_file_is_native(file) ? g_file_get_path(file) : NULL;
  if (!path || gh_attachment_path_on_remote_mount(path)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "%s", _("Choose a local file"));
    return;
  }
  g_autoptr(GError) error = NULL;
  g_autoptr(GFileInfo) info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_TYPE ","
    G_FILE_ATTRIBUTE_STANDARD_SIZE, G_FILE_QUERY_INFO_NONE, cancel, &error);
  if (!info) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  if (g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "%s", _("Choose a regular file"));
    return;
  }
  if (g_file_info_get_size(info) > GH_BUZZ_MEDIA_MAX_BYTES) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_MESSAGE_TOO_LARGE, "%s", _("File is too large for this workspace"));
    return;
  }
  g_autoptr(GFileInputStream) stream = g_file_read(file, cancel, &error);
  g_autoptr(GByteArray) content = g_byte_array_new();
  if (!stream)
    goto fail;
  guint8 buffer[32 * 1024];
  for (;;) {
    gssize n = g_input_stream_read(G_INPUT_STREAM(stream), buffer, sizeof buffer, cancel, &error);
    if (n < 0)
      goto fail;
    if (!n)
      break;
    if ((gsize)n > GH_BUZZ_MEDIA_MAX_BYTES - content->len) {
      g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_MESSAGE_TOO_LARGE, "%s", _("File is too large for this workspace"));
      return;
    }
    g_byte_array_append(content, buffer, n);
  }
  if (!content->len) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s", _("The file is empty"));
    return;
  }
  g_task_return_pointer(task, g_byte_array_free_to_bytes(g_steal_pointer(&content)), (GDestroyNotify)g_bytes_unref);
  return;
fail:
  g_task_return_error(task, g_steal_pointer(&error));
}

static void
file_ready(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autoptr(GTask) task = data;
  Transfer *tr = g_task_get_task_data(task);
  g_autoptr(GError) error = NULL;
  tr->body = g_task_propagate_pointer(G_TASK(result), &error);
    if (!tr->body) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  gsize size;
  const guint8 *bytes = g_bytes_get_data(tr->body, &size);
  g_autofree gchar *type = g_content_type_guess(NULL, bytes, MIN(size, 4096), NULL);
  tr->mime = type ? g_content_type_get_mime_type(type) : NULL;
  if (!valid_mime(tr->mime)) {
    g_free(tr->mime);
    tr->mime = g_strdup("application/octet-stream");
  }
  g_autofree gchar *sha = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, tr->body);
  memcpy(tr->hash, sha, 65);
  sign_transfer(task);
}

void
gh_buzz_media_upload_async(GhBuzzMedia *self, GhNip29Room *room, GFile *file,
                           GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = transfer_new(self, room, NULL, 0, cancel, callback, data);
  if (!check_current(task))
    return;
  Transfer *tr = g_task_get_task_data(task);
  tr->url = endpoint(self, "/media/upload");
  g_autoptr(GTask) reader = g_task_new(NULL, tr->cancel, file_ready, g_object_ref(task));
  g_task_set_task_data(reader, g_object_ref(file), g_object_unref);
  g_task_run_in_thread(reader, read_file);
}

void
gh_buzz_media_download_async(GhBuzzMedia *self, GhNip29Room *room, const gchar *id, guint index,
                             GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_return_if_fail(GH_IS_NIP29_ROOM(room) && id);
  g_autoptr(GTask) task = transfer_new(self, room, id, index, cancel, callback, data);
  if (!check_current(task))
    return;
  Transfer *tr = g_task_get_task_data(task);
  tr->url = resolve(self, tr, tr->hash);
  if (!tr->url) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s", _("Attachment unavailable"));
    return;
  }
  sign_transfer(task);
}

static gpointer
finish(GhBuzzMedia *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self), NULL);
  Transfer *tr = g_task_get_task_data(G_TASK(result));
  gpointer value = g_task_propagate_pointer(G_TASK(result), error);
  if (value && !current(self, tr)) {
    if (tr->message_id)
      g_bytes_unref(value);
    else
      gh_buzz_media_descriptor_free(value);
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED, _("Workspace access changed"));
    return NULL;
  }
  return value;
}

GhBuzzMediaDescriptor *
gh_buzz_media_upload_finish(GhBuzzMedia *self, GAsyncResult *result, GError **error)
{
  return finish(self, result, error);
}

GBytes *
gh_buzz_media_download_finish(GhBuzzMedia *self, GAsyncResult *result, GError **error)
{
  return finish(self, result, error);
}
