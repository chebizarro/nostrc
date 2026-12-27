#include "gh-mls-media.h"
#include "gh-mls-media-private.h"

#include "gh-attachment.h"
#include "gh-store.h"

#include <limits.h>
#include <nostr-event.h>
#include <nostr-tag.h>
#include <openssl/crypto.h>
#include <sodium.h>
#include <stdlib.h>
#include <string.h>

G_DEFINE_QUARK(gh-mls-media-error-quark, gh_mls_media_error)

struct _GhMlsAttachment {
  MarmotMediaReference ref;
  guint64 source_epoch;
};

/* ---- the attachment --------------------------------------------------------------- */

static GhMlsAttachment *
attachment_take(MarmotMediaReference *ref, guint64 source_epoch)
{
  GhMlsAttachment *a = g_new0(GhMlsAttachment, 1);
  a->ref = *ref;
  memset(ref, 0, sizeof *ref);
  a->source_epoch = source_epoch;
  return a;
}

void
gh_mls_attachment_free(GhMlsAttachment *attachment)
{
  if (!attachment)
    return;
  marmot_media_reference_clear(&attachment->ref);
  g_free(attachment);
}

GhMlsAttachment *
gh_mls_attachment_copy(const GhMlsAttachment *src)
{
  g_return_val_if_fail(src != NULL, NULL);
  MarmotMediaReference ref = { 0 };
  memcpy(ref.ciphertext_sha256, src->ref.ciphertext_sha256, 32);
  memcpy(ref.plaintext_sha256, src->ref.plaintext_sha256, 32);
  memcpy(ref.nonce, src->ref.nonce, 12);
  ref.media_type = g_strdup(src->ref.media_type);
  ref.filename = g_strdup(src->ref.filename);
  gboolean ok = marmot_media_reference_set_hints(&ref, src->ref.dim, src->ref.thumbhash) ==
                MARMOT_OK;
  for (size_t i = 0; ok && i < src->ref.locator_count; i++)
    ok = marmot_media_reference_add_locator(&ref, src->ref.locators[i].kind,
                                            src->ref.locators[i].value) == MARMOT_OK;
  if (!ok)
    g_error("out of memory copying an attachment");
  return attachment_take(&ref, src->source_epoch);
}

G_DEFINE_BOXED_TYPE(GhMlsAttachment, gh_mls_attachment, gh_mls_attachment_copy,
                    gh_mls_attachment_free)

guint64
gh_mls_attachment_get_source_epoch(const GhMlsAttachment *a)
{
  g_return_val_if_fail(a != NULL, 0);
  return a->source_epoch;
}

const gchar *
gh_mls_attachment_get_media_type(const GhMlsAttachment *a)
{
  g_return_val_if_fail(a != NULL, NULL);
  return a->ref.media_type;
}

const gchar *
gh_mls_attachment_get_filename(const GhMlsAttachment *a)
{
  g_return_val_if_fail(a != NULL, NULL);
  return a->ref.filename;
}

const gchar *
gh_mls_attachment_get_dim(const GhMlsAttachment *a)
{
  g_return_val_if_fail(a != NULL, NULL);
  return a->ref.dim;
}

static gchar *
hex_of(const guint8 *bytes, gsize n)
{
  gchar *out = g_malloc(2 * n + 1);
  for (gsize i = 0; i < n; i++)
    g_snprintf(out + 2 * i, 3, "%02x", bytes[i]);
  return out;
}

gchar *
gh_mls_attachment_dup_ciphertext_sha256(const GhMlsAttachment *a)
{
  g_return_val_if_fail(a != NULL, NULL);
  return hex_of(a->ref.ciphertext_sha256, 32);
}

gchar *
gh_mls_attachment_dup_file_id(const GhMlsAttachment *a, const gchar *group_id_hex)
{
  g_return_val_if_fail(a != NULL, NULL);
  return gh_store_mls_media_file_id(group_id_hex, a->source_epoch, a->ref.ciphertext_sha256,
                                    a->ref.plaintext_sha256, a->ref.nonce, a->ref.media_type,
                                    a->ref.filename);
}

GStrv
gh_mls_attachment_dup_blossom_urls(const GhMlsAttachment *a)
{
  g_return_val_if_fail(a != NULL, NULL);
  g_autoptr(GStrvBuilder) urls = g_strv_builder_new();
  for (size_t i = 0; i < a->ref.locator_count; i++)
    if (g_strcmp0(a->ref.locators[i].kind, MARMOT_MEDIA_LOCATOR_BLOSSOM_V1) == 0)
      g_strv_builder_add(urls, a->ref.locators[i].value);
  return g_strv_builder_end(urls);
}

/* libmarmot's verdict as a GError. */
static gboolean
media_fail(MarmotError err, const gchar *what, GError **error)
{
  GhMlsMediaError code;
  switch (err) {
  case MARMOT_ERR_MEDIA_INVALID_REFERENCE:
  case MARMOT_ERR_INVALID_INPUT:
    code = GH_MLS_MEDIA_ERROR_INVALID;
    break;
  case MARMOT_ERR_MEDIA_UNSUPPORTED_VERSION:
    code = GH_MLS_MEDIA_ERROR_UNSUPPORTED;
    break;
  case MARMOT_ERR_MEDIA_CIPHERTEXT_HASH:
  case MARMOT_ERR_MEDIA_DECRYPT:
  case MARMOT_ERR_MEDIA_HASH_MISMATCH:
    code = GH_MLS_MEDIA_ERROR_DAMAGED;
    break;
  case MARMOT_ERR_STORAGE_NOT_FOUND:
    code = GH_MLS_MEDIA_ERROR_NO_KEY;
    break;
  default:
    code = GH_MLS_MEDIA_ERROR_FAILED;
  }
  g_set_error(error, GH_MLS_MEDIA_ERROR, code, "%s: %s", what, marmot_error_string(err));
  return FALSE;
}

GStrv
gh_mls_attachment_dup_imeta(const GhMlsAttachment *a, GError **error)
{
  g_return_val_if_fail(a != NULL, NULL);
  char **fields = NULL;
  size_t n = 0;
  MarmotError err = marmot_media_imeta_build(&a->ref, NULL, &fields, &n);
  if (err != MARMOT_OK) {
    media_fail(err, "The attachment cannot be sent", error);
    return NULL;
  }
  GStrv tag = g_new0(gchar *, n + 1);
  for (size_t i = 0; i < n; i++)
    tag[i] = g_strdup(fields[i]);
  marmot_media_imeta_fields_free(fields, n);
  return tag;
}

GhMlsAttachment *
gh_mls_attachment_new_from_imeta(const gchar *const *tag, guint64 source_epoch, GError **error)
{
  g_return_val_if_fail(tag != NULL, NULL);
  MarmotMediaReference ref;
  MarmotError err = marmot_media_imeta_parse((const char *const *)tag, NULL,
                                             g_strv_length((GStrv)tag), &ref);
  if (err != MARMOT_OK) {
    media_fail(err, "The attachment is not readable", error);
    return NULL;
  }
  return attachment_take(&ref, source_epoch);
}

GPtrArray *
gh_mls_attachments_from_inner_event(const gchar *inner_json, guint64 source_epoch,
                                    guint *out_rejected)
{
  GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)gh_mls_attachment_free);
  if (out_rejected)
    *out_rejected = 0;
  NostrEvent *event = inner_json ? nostr_event_new() : NULL;
  if (!event)
    return out;
  if (nostr_event_deserialize_unsigned(event, inner_json, NULL) == NOSTR_EVENT_VALIDATION_OK) {
    NostrTags *tags = nostr_event_get_tags(event);
    for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
      NostrTag *t = nostr_tags_get(tags, i);
      if (!t || nostr_tag_size(t) < 1 || g_strcmp0(nostr_tag_get(t, 0), "imeta") != 0)
        continue;
      g_autoptr(GStrvBuilder) b = g_strv_builder_new();
      for (size_t k = 0; k < nostr_tag_size(t); k++)
        g_strv_builder_add(b, nostr_tag_get(t, k) ? nostr_tag_get(t, k) : "");
      g_auto(GStrv) fields = g_strv_builder_end(b);
      GhMlsAttachment *a =
        gh_mls_attachment_new_from_imeta((const gchar *const *)fields, source_epoch, NULL);
      if (a)
        g_ptr_array_add(out, a);
      else if (out_rejected)
        (*out_rejected)++;
    }
  }
  nostr_event_free(event);
  return out;
}

/* ---- step 1: a file on this device ------------------------------------------------ */

typedef struct {
  gchar *name, *type;
  gsize max_size;
} FileInfo;

static void
file_info_free(gpointer data)
{
  FileInfo *info = data;
  g_free(info->name);
  g_free(info->type);
  g_free(info);
}

static void
refuse_not_local(GTask *task)
{
  g_task_return_new_error(task, GH_MLS_MEDIA_ERROR, GH_MLS_MEDIA_ERROR_NOT_LOCAL,
                          "Only files on this device can be sent");
  g_object_unref(task);
}

static void
on_file_loaded(GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data;
  GError *error = NULL;
  GBytes *bytes = g_file_load_bytes_finish(G_FILE(source), result, NULL, &error);
  if (bytes)
    g_task_return_pointer(task, bytes, (GDestroyNotify)g_bytes_unref);
  else
    g_task_return_error(task, error);
  g_object_unref(task);
}

static void
on_filesystem_info(GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data;
  g_autoptr(GFileInfo) fs = g_file_query_filesystem_info_finish(G_FILE(source), result, NULL);
  const gchar *type = fs ? g_file_info_get_attribute_string(fs, G_FILE_ATTRIBUTE_FILESYSTEM_TYPE)
                         : NULL;
  if (type && strstr(type, "gvfs")) {
    refuse_not_local(task);
    return;
  }
  g_file_load_bytes_async(G_FILE(source), g_task_get_cancellable(task), on_file_loaded, task);
}

static void
on_file_info(GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data;
  GError *error = NULL;
  g_autoptr(GFileInfo) info = g_file_query_info_finish(G_FILE(source), result, &error);
  if (!info) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  if (g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR) {
    refuse_not_local(task);
    return;
  }
  FileInfo *fi = g_task_get_task_data(task);
  /* The size limit before a byte is read (a 6 GB video is not loaded to
   * be refused at 25 MiB). */
  goffset size = g_file_info_get_size(info);
  if (size < 0 || (guint64)size > fi->max_size) {
    g_task_return_new_error(task, GH_MLS_MEDIA_ERROR, GH_MLS_MEDIA_ERROR_TOO_LARGE,
                            "The file is larger than %" G_GSIZE_FORMAT " MB, so it can't be sent",
                            fi->max_size / (1024 * 1024));
    g_object_unref(task);
    return;
  }
  fi->name = g_strdup(g_file_info_get_display_name(info));
  const gchar *type = g_file_info_get_content_type(info);
  fi->type = type ? g_content_type_get_mime_type(type) : NULL;
  g_file_query_filesystem_info_async(G_FILE(source), G_FILE_ATTRIBUTE_FILESYSTEM_TYPE,
                                     G_PRIORITY_DEFAULT, g_task_get_cancellable(task),
                                     on_filesystem_info, task);
}

void
gh_mls_media_read_file_async(GFile *file, gsize max_size, GCancellable *cancellable,
                             GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail(G_IS_FILE(file));
  GTask *task = g_task_new(NULL, cancellable, callback, user_data);
  g_task_set_source_tag(task, gh_mls_media_read_file_async);
  FileInfo *fi = g_new0(FileInfo, 1);
  fi->max_size = max_size;
  g_task_set_task_data(task, fi, file_info_free);
  /* Charter §4.2: nothing of a remote GVfs location (https://, smb://) is
   * queried or read; GVfs would fetch it outside GhNetHttp and Tor. Its
   * FUSE mount is the same location under a native path: refused by path,
   * as given and with symlinks resolved, before any content is read. */
  if (!g_file_is_native(file)) {
    refuse_not_local(task);
    return;
  }
  g_autofree gchar *path = g_file_get_path(file);
  if (gh_attachment_path_on_remote_mount(path)) {
    refuse_not_local(task);
    return;
  }
  g_file_query_info_async(file,
                          G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_SIZE ","
                          G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME ","
                          G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE,
                          G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, cancellable, on_file_info,
                          task);
}

GBytes *
gh_mls_media_read_file_finish(GAsyncResult *result, gchar **out_name, gchar **out_type,
                              GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
  FileInfo *fi = g_task_get_task_data(G_TASK(result));
  GBytes *bytes = g_task_propagate_pointer(G_TASK(result), error);
  if (out_name)
    *out_name = bytes && fi ? g_strdup(fi->name) : NULL;
  if (out_type)
    *out_type = bytes && fi ? g_strdup(fi->type) : NULL;
  return bytes;
}

/* ---- step 2: seal ----------------------------------------------------------------- */

static gboolean
gid_from_hex(const gchar *hex, MarmotGroupId *out, GError **error)
{
  gsize len = hex ? strlen(hex) : 0;
  guint8 bytes[256];
  gboolean ok = len >= 2 && len % 2 == 0 && len / 2 <= sizeof bytes;
  for (gsize i = 0; ok && i < len / 2; i++) {
    gint hi = g_ascii_xdigit_value(hex[2 * i]), lo = g_ascii_xdigit_value(hex[2 * i + 1]);
    ok = hi >= 0 && lo >= 0;
    bytes[i] = (guint8)(hi << 4 | lo);
  }
  if (ok)
    *out = marmot_group_id_new(bytes, len / 2);
  if (!ok || !out->data) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Not a group id");
    return FALSE;
  }
  return TRUE;
}

void
gh_mls_media_sealed_free(GhMlsMediaSealed *sealed)
{
  if (!sealed)
    return;
  g_clear_pointer(&sealed->plaintext, g_bytes_unref);
  g_clear_pointer(&sealed->ciphertext, g_bytes_unref);
  g_clear_pointer(&sealed->attachment, gh_mls_attachment_free);
  g_free(sealed);
}

GhMlsMediaSealed *
gh_mls_media_seal(Marmot *marmot, const gchar *group_id_hex, GBytes *file,
                  const gchar *mime_hint, const gchar *filename, gsize max_size, GError **error)
{
  g_return_val_if_fail(marmot != NULL && file != NULL, NULL);
  if (!filename || !*filename || strlen(filename) > MARMOT_MEDIA_FILENAME_MAX ||
      !g_utf8_validate(filename, -1, NULL)) {
    g_set_error_literal(error, GH_MLS_MEDIA_ERROR, GH_MLS_MEDIA_ERROR_INVALID,
                        "The file name must be 1 to 255 bytes of text");
    return NULL;
  }
  MarmotGroupId gid;
  if (!gid_from_hex(group_id_hex, &gid, error))
    return NULL;
  /* Metadata out first (§6 step 2): what is encrypted is what is sent. */
  g_autoptr(GhAttachmentPrepared) prepared = gh_attachment_prepare(file, mime_hint, max_size,
                                                                   error);
  if (!prepared) {
    marmot_group_id_free(&gid);
    return NULL;
  }
  gsize len = 0;
  const guint8 *data = g_bytes_get_data(prepared->plaintext, &len);
  /* A hint libmarmot cannot canonicalize is sent as opaque bytes. */
  g_autofree gchar *mime = NULL;
  char *canonical = NULL;
  if (prepared->mime && marmot_media_type_canonicalize(prepared->mime, &canonical) == MARMOT_OK)
    mime = g_strdup(canonical);
  else
    mime = g_strdup("application/octet-stream");
  free(canonical);
  MarmotMediaUpload up;
  MarmotError err = marmot_media_encrypt(marmot, &gid, data, len, mime, filename, &up);
  marmot_group_id_free(&gid);
  if (err != MARMOT_OK) {
    media_fail(err, "The attachment could not be encrypted", error);
    return NULL;
  }
  GhMlsMediaSealed *sealed = g_new0(GhMlsMediaSealed, 1);
  sealed->plaintext = g_bytes_ref(prepared->plaintext);
  sealed->ciphertext = g_bytes_new_take(up.ciphertext, up.ciphertext_len);
  up.ciphertext = NULL;
  if (prepared->width && prepared->height) {
    g_autofree gchar *dim = g_strdup_printf("%ux%u", prepared->width, prepared->height);
    if (marmot_media_reference_set_hints(&up.reference, dim, NULL) != MARMOT_OK)
      g_error("out of memory sealing an attachment");
  }
  sealed->width = prepared->width;
  sealed->height = prepared->height;
  sealed->stripped = prepared->stripped;
  sealed->may_have_metadata = prepared->may_have_metadata;
  sealed->attachment = attachment_take(&up.reference, up.source_epoch);
  marmot_media_upload_clear(&up);
  return sealed;
}

/* ---- step 3: upload --------------------------------------------------------------- */

typedef struct {
  GhMlsAttachment *attachment;
  gchar *server;   /* used, or the one that asked for a known account */
  gchar *cleanup_auth;
} UploadOp;

static void
upload_op_free(gpointer data)
{
  UploadOp *op = data;
  gh_mls_attachment_free(op->attachment);
  g_free(op->server);
  g_free(op->cleanup_auth);
  g_free(op);
}

static void
on_uploaded(GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data;
  UploadOp *op = g_task_get_task_data(task);
  GError *error = NULL;
  g_autofree gchar *url = gh_blossom_client_upload_finish(GH_BLOSSOM_CLIENT(source), result,
                                                          &op->server, &error);
  if (!url) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  op->cleanup_auth = gh_blossom_client_dup_cleanup_auth(result);
  GhMlsAttachment *a = gh_mls_attachment_copy(op->attachment);
  if (marmot_media_reference_add_locator(&a->ref, MARMOT_MEDIA_LOCATOR_BLOSSOM_V1, url) !=
      MARMOT_OK)
    g_error("out of memory adding a locator");
  /* The server's answer is the locator only if it is a valid one. */
  g_auto(GStrv) check = gh_mls_attachment_dup_imeta(a, &error);
  if (!check) {
    g_autofree gchar *sha = gh_mls_attachment_dup_ciphertext_sha256(a);
    gh_blossom_client_cleanup(GH_BLOSSOM_CLIENT(source), op->server, sha, op->cleanup_auth, NULL);
    gh_mls_attachment_free(a);
    g_task_return_error(task, error);
  } else {
    g_task_return_pointer(task, a, (GDestroyNotify)gh_mls_attachment_free);
  }
  g_object_unref(task);
}

void
gh_mls_media_upload_async(GhBlossomClient *client, const GhMlsMediaSealed *sealed,
                          GCancellable *cancellable, GAsyncReadyCallback callback,
                          gpointer user_data)
{
  gh_mls_media_upload_on_servers_async(client, sealed, NULL, cancellable, callback, user_data);
}

void
gh_mls_media_upload_on_servers_async(GhBlossomClient *client, const GhMlsMediaSealed *sealed,
                                     const gchar *const *servers, GCancellable *cancellable,
                                     GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail(GH_IS_BLOSSOM_CLIENT(client));
  g_return_if_fail(sealed != NULL && sealed->ciphertext && sealed->attachment);
  GTask *task = g_task_new(NULL, cancellable, callback, user_data);
  g_task_set_source_tag(task, gh_mls_media_upload_async);
  /* Let a successful PUT reach the caller even if cancellation raced the
   * reply, so a send that is no longer current can delete the confirmed blob. */
  g_task_set_check_cancellable(task, FALSE);
  UploadOp *op = g_new0(UploadOp, 1);
  op->attachment = gh_mls_attachment_copy(sealed->attachment);
  g_task_set_task_data(task, op, upload_op_free);
  g_autofree gchar *sha = gh_mls_attachment_dup_ciphertext_sha256(sealed->attachment);
  gh_blossom_client_upload_with_cleanup_async(client, servers, sealed->ciphertext, sha,
                                              cancellable, on_uploaded, task);
}

GhMlsAttachment *
gh_mls_media_upload_finish(GAsyncResult *result, GError **error)
{
  return gh_mls_media_upload_finish_full(result, NULL, NULL, error);
}

GhMlsAttachment *
gh_mls_media_upload_finish_full(GAsyncResult *result, gchar **out_server,
                                gchar **out_cleanup_auth, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
  UploadOp *op = g_task_get_task_data(G_TASK(result));
  if (out_server)
    *out_server = op ? g_strdup(op->server) : NULL;
  if (out_cleanup_auth)
    *out_cleanup_auth = op ? g_strdup(op->cleanup_auth) : NULL;
  return g_task_propagate_pointer(G_TASK(result), error);
}

/* ---- step 4: the epoch ------------------------------------------------------------ */

gboolean
gh_mls_media_check_epoch(Marmot *marmot, const gchar *group_id_hex,
                         const GhMlsAttachment *attachment, GError **error)
{
  g_return_val_if_fail(marmot != NULL && attachment != NULL, FALSE);
  MarmotGroupId gid;
  if (!gid_from_hex(group_id_hex, &gid, error))
    return FALSE;
  /* Reconciles an interrupted epoch transition first, as
   * marmot_create_message() does (review L3). */
  MarmotError err = marmot_media_check_epoch(marmot, &gid, attachment->source_epoch);
  marmot_group_id_free(&gid);
  if (err == MARMOT_ERR_MEDIA_EPOCH_CHANGED) {
    g_set_error_literal(error, GH_MLS_MEDIA_ERROR, GH_MLS_MEDIA_ERROR_EPOCH_CHANGED,
                        "The group changed while the file was uploading; it is sent again");
    return FALSE;
  }
  if (err != MARMOT_OK)
    return media_fail(err, "The group is not available", error);
  return TRUE;
}

/* A decrypted attachment: wiped when the last reference goes (review L4),
 * as the NIP-17 open path does. */
typedef struct {
  guint8 *data;
  gsize size;
} Wiped;

static gsize wiped_total;   /* atomically updated: a GBytes may die on any thread */

static void
wiped_free(gpointer data)
{
  Wiped *w = data;
  OPENSSL_cleanse(w->data, w->size);
  g_atomic_pointer_add(&wiped_total, (gssize)w->size);
  free(w->data);   /* libmarmot's malloc */
  g_free(w);
}

static GBytes *
wiped_bytes_take(guint8 *data, gsize size)
{
  Wiped *w = g_new0(Wiped, 1);
  w->data = data;
  w->size = size;
  return g_bytes_new_with_free_func(data, size, wiped_free, w);
}

/* ---- download --------------------------------------------------------------------- */

typedef struct {
  GhBlossomClient *client;
  GStrv urls;
  guint next;
  gchar *sha;
  GError *last;
} Fetch;

static void
fetch_free(gpointer data)
{
  Fetch *f = data;
  g_clear_object(&f->client);
  g_strfreev(f->urls);
  g_free(f->sha);
  g_clear_error(&f->last);
  g_free(f);
}

static void fetch_next(GTask *task);

static gboolean
bytes_have_sha256(GBytes *bytes, const gchar *sha)
{
  g_autofree gchar *got = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, bytes);
  return got && g_ascii_strcasecmp(got, sha) == 0;
}

static void
on_fetched(GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data;
  Fetch *f = g_task_get_task_data(task);
  GError *error = NULL;
  GBytes *body = gh_blossom_client_download_finish(GH_BLOSSOM_CLIENT(source), result, &error);
  if (body && bytes_have_sha256(body, f->sha)) {
    g_task_return_pointer(task, body, (GDestroyNotify)g_bytes_unref);
    g_object_unref(task);
    return;
  }
  if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  g_clear_pointer(&body, g_bytes_unref);
  if (g_error_matches(error, GH_ATTACHMENT_ERROR, GH_ATTACHMENT_ERROR_DAMAGED)) {
    g_clear_error(&error);
    error = g_error_new_literal(GH_MLS_MEDIA_ERROR, GH_MLS_MEDIA_ERROR_DAMAGED,
                                "The server sent other bytes than the file");
  }
  g_clear_error(&f->last);
  f->last = error ? error
                  : g_error_new_literal(GH_MLS_MEDIA_ERROR, GH_MLS_MEDIA_ERROR_DAMAGED,
                                        "The server sent other bytes than the file");
  fetch_next(task);
}

static void
fetch_next(GTask *task)
{
  Fetch *f = g_task_get_task_data(task);
  if (!f->urls[f->next]) {
    if (f->last && f->last->domain == GH_MLS_MEDIA_ERROR) {
      g_task_return_error(task, g_steal_pointer(&f->last));
    } else {
      g_task_return_new_error(task, GH_MLS_MEDIA_ERROR, GH_MLS_MEDIA_ERROR_UNAVAILABLE,
                              "The file is not available%s%s", f->last ? ": " : "",
                              f->last ? f->last->message : "");
    }
    g_object_unref(task);
    return;
  }
  const gchar *url = f->urls[f->next++];
  gh_blossom_client_download_async(f->client, url, f->sha, 0, g_task_get_cancellable(task),
                                   on_fetched, task);
}

static void
fetch_start(GhBlossomClient *client, GStrv urls, gchar *sha, GCancellable *cancellable,
            GAsyncReadyCallback callback, gpointer user_data)
{
  GTask *task = g_task_new(NULL, cancellable, callback, user_data);
  g_task_set_source_tag(task, gh_mls_media_fetch_async);
  Fetch *f = g_new0(Fetch, 1);
  f->client = g_object_ref(client);
  f->urls = urls;
  f->sha = sha;
  g_task_set_task_data(task, f, fetch_free);
  fetch_next(task);
}

/* The attachment's own blossom-v1 locators, then each fallback not already
 * among them. */
static GStrv
urls_with_fallbacks(const GhMlsAttachment *attachment, const gchar *const *fallbacks)
{
  g_auto(GStrv) own = gh_mls_attachment_dup_blossom_urls(attachment);
  g_autoptr(GStrvBuilder) all = g_strv_builder_new();
  g_strv_builder_addv(all, (const char **)own);
  for (guint i = 0; fallbacks && fallbacks[i]; i++)
    if (!g_strv_contains((const gchar *const *)own, fallbacks[i]))
      g_strv_builder_add(all, fallbacks[i]);
  return g_strv_builder_end(all);
}

void
gh_mls_media_fetch_async(GhBlossomClient *client, const GhMlsAttachment *attachment,
                         GCancellable *cancellable, GAsyncReadyCallback callback,
                         gpointer user_data)
{
  gh_mls_media_fetch_with_fallbacks_async(client, attachment, NULL, cancellable, callback,
                                          user_data);
}

void
gh_mls_media_fetch_with_fallbacks_async(GhBlossomClient *client,
                                        const GhMlsAttachment *attachment,
                                        const gchar *const *fallback_urls,
                                        GCancellable *cancellable,
                                        GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail(GH_IS_BLOSSOM_CLIENT(client));
  g_return_if_fail(attachment != NULL);
  fetch_start(client, urls_with_fallbacks(attachment, fallback_urls),
              gh_mls_attachment_dup_ciphertext_sha256(attachment), cancellable, callback,
              user_data);
}

GStrv
gh_mls_media_fallback_urls(const MarmotGroupComponents *components,
                           const guint8 ciphertext_sha256[32])
{
  g_return_val_if_fail(components != NULL && ciphertext_sha256 != NULL, NULL);
  g_autoptr(GStrvBuilder) urls = g_strv_builder_new();
  const MarmotGroupMediaPolicy *policy = &components->media_policy;
  for (size_t i = 0; components->has_media_policy && i < policy->default_blob_endpoint_count;
       i++) {
    const MarmotMediaBlobEndpoint *e = &policy->default_blob_endpoints[i];
    /* An endpoint libmarmot couldn't verify is never contacted (u7cb M3). */
    if (e->base_url_unverified || g_strcmp0(e->locator_kind, MARMOT_MEDIA_LOCATOR_BLOSSOM_V1))
      continue;
    char *url = NULL;
    if (marmot_media_blossom_fallback_url(e->base_url, ciphertext_sha256, &url) == MARMOT_OK)
      g_strv_builder_add(urls, url);
    free(url);
  }
  return g_strv_builder_end(urls);
}

GStrv
gh_mls_media_dup_servers(const MarmotGroupComponents *components)
{
  g_return_val_if_fail(components != NULL, NULL);
  g_autoptr(GStrvBuilder) servers = g_strv_builder_new();
  const MarmotGroupMediaPolicy *policy = &components->media_policy;
  for (size_t i = 0; components->has_media_policy && i < policy->default_blob_endpoint_count;
       i++) {
    const MarmotMediaBlobEndpoint *e = &policy->default_blob_endpoints[i];
    if (!e->base_url_unverified && !g_strcmp0(e->locator_kind, MARMOT_MEDIA_LOCATOR_BLOSSOM_V1))
      g_strv_builder_add(servers, e->base_url);
  }
  return g_strv_builder_end(servers);
}

gboolean
gh_mls_media_policy_allows_blossom(const MarmotGroupComponents *components)
{
  g_return_val_if_fail(components != NULL, FALSE);
  if (!components->has_media_policy)
    return TRUE;   /* the default policy: blossom-v1 */
  for (size_t i = 0; i < components->media_policy.allowed_locator_kind_count; i++)
    if (!g_strcmp0(components->media_policy.allowed_locator_kinds[i],
                   MARMOT_MEDIA_LOCATOR_BLOSSOM_V1))
      return TRUE;
  return FALSE;
}

/* ---- the group picture (0x8002) --------------------------------------------------- */

static const gchar PICTURE_ID_DOMAIN[] = "groundhog-mls-picture-id-v1";

gchar *
gh_mls_media_picture_id(const MarmotGroupBlossomImage *image)
{
  g_return_val_if_fail(image != NULL, NULL);
  if (!image->present || !image->media_type)
    return NULL;
  crypto_hash_sha256_state state;
  guint8 digest[crypto_hash_sha256_BYTES];
  crypto_hash_sha256_init(&state);
  crypto_hash_sha256_update(&state, (const guint8 *)PICTURE_ID_DOMAIN, sizeof PICTURE_ID_DOMAIN);
  crypto_hash_sha256_update(&state, image->image_hash, 32);
  crypto_hash_sha256_update(&state, image->image_key, 32);
  crypto_hash_sha256_update(&state, image->image_nonce, 12);
  crypto_hash_sha256_update(&state, (const guint8 *)image->media_type,
                            strlen(image->media_type) + 1);
  crypto_hash_sha256_final(&state, digest);
  sodium_memzero(&state, sizeof state);
  return hex_of(digest, sizeof digest);
}

GStrv
gh_mls_media_picture_urls(const MarmotGroupComponents *components)
{
  g_return_val_if_fail(components != NULL, NULL);
  if (!components->image.present)
    return g_new0(gchar *, 1);
  return gh_mls_media_fallback_urls(components, components->image.image_hash);
}

void
gh_mls_media_fetch_picture_async(GhBlossomClient *client, const MarmotGroupComponents *components,
                                 GCancellable *cancellable, GAsyncReadyCallback callback,
                                 gpointer user_data)
{
  g_return_if_fail(GH_IS_BLOSSOM_CLIENT(client));
  g_return_if_fail(components != NULL);
  fetch_start(client, gh_mls_media_picture_urls(components),
              hex_of(components->image.image_hash, 32), cancellable, callback, user_data);
}

GBytes *
gh_mls_media_open_picture(const MarmotGroupBlossomImage *image, GBytes *ciphertext,
                          GError **error)
{
  g_return_val_if_fail(image != NULL && ciphertext != NULL, NULL);
  gsize len = 0;
  const guint8 *data = g_bytes_get_data(ciphertext, &len);
  uint8_t *pt = NULL;
  size_t pt_len = 0;
  /* The blob's hash first, then the AEAD (marmot_group_image_decrypt()). */
  MarmotError err = marmot_group_image_decrypt(image, data ? data : (const guint8 *)"", len, &pt,
                                               &pt_len);
  if (err != MARMOT_OK) {
    media_fail(err, "The group picture could not be opened", error);
    return NULL;
  }
  return wiped_bytes_take(pt, pt_len);
}

/* MIP-01 image encryption (not the adopted 0x8002 component):
 * https://github.com/marmot-protocol/marmot/blob/master/01.md#image-encryption */
MarmotGroup *
gh_mls_media_load_legacy_picture(Marmot *marmot, const gchar *group_id_hex, GError **error)
{
  MarmotGroupId gid;
  if (!gid_from_hex(group_id_hex, &gid, error)) return NULL;
  MarmotGroup *group = NULL;
  MarmotError err = marmot_get_group(marmot, &gid, &group);
  marmot_group_id_free(&gid);
  if (err != MARMOT_OK || !group) {
    media_fail(err == MARMOT_OK ? MARMOT_ERR_GROUP_NOT_FOUND : err,
                 "The group picture is not available", error);
    return NULL;
  }
  gboolean any = group->image_hash || group->image_key || group->image_nonce;
  if (any && (!group->image_hash || !group->image_key || !group->image_nonce ||
              group->group_data_version == 0)) {
    g_set_error_literal(error, GH_MLS_MEDIA_ERROR, GH_MLS_MEDIA_ERROR_UNSUPPORTED,
                          "The older group picture has incomplete or unknown key metadata");
    if (group->image_key) sodium_memzero(group->image_key, 32);
    marmot_group_free(group);
    return NULL;
  }
  return group;
}

gchar *
gh_mls_media_legacy_picture_id(const MarmotGroup *group)
{
  if (!group || !group->image_hash || !group->image_key || !group->image_nonce ||
      !group->group_data_version) return NULL;
  crypto_hash_sha256_state state;
  guint8 digest[32], version[] = { group->group_data_version >> 8, group->group_data_version };
  static const gchar domain[] = "groundhog-mip01-picture-v1";
  crypto_hash_sha256_init(&state);
  crypto_hash_sha256_update(&state, (const guint8 *)domain, sizeof domain);
  crypto_hash_sha256_update(&state, version, sizeof version);
  crypto_hash_sha256_update(&state, group->image_hash, 32);
  crypto_hash_sha256_update(&state, group->image_key, 32);
  crypto_hash_sha256_update(&state, group->image_nonce, 12);
  crypto_hash_sha256_final(&state, digest);
  sodium_memzero(&state, sizeof state);
  return hex_of(digest, sizeof digest);
}

GBytes *
gh_mls_media_open_legacy_picture(const MarmotGroup *group, GBytes *ciphertext, GError **error)
{
  g_return_val_if_fail(group && ciphertext, NULL);
  if (!group->group_data_version || !group->image_key || !group->image_hash ||
      !group->image_nonce) {
    g_set_error_literal(error, GH_MLS_MEDIA_ERROR, GH_MLS_MEDIA_ERROR_UNSUPPORTED,
                          "The group picture's encryption version is not known");
    return NULL;
  }
  gsize len;
  const guint8 *ct = g_bytes_get_data(ciphertext, &len);
  guint8 hash[32];
  if (len < crypto_aead_chacha20poly1305_ietf_ABYTES ||
      len > GH_MLS_MEDIA_PICTURE_MAX + crypto_aead_chacha20poly1305_ietf_ABYTES) goto damaged;
  crypto_hash_sha256(hash, ct, len);
  if (sodium_memcmp(hash, group->image_hash, 32) != 0) goto damaged;
  guint8 key[32];
  if (group->group_data_version == 1) {
    memcpy(key, group->image_key, 32);
  } else {
    /* RFC 5869, one output block. HMAC pads the empty salt with zeros. */
    guint8 salt[32] = { 0 }, prk[32], one = 1;
    static const gchar info[] = "mip01-image-encryption-v2";
    crypto_auth_hmacsha256(prk, group->image_key, 32, salt);
    crypto_auth_hmacsha256_state hmac;
    crypto_auth_hmacsha256_init(&hmac, prk, sizeof prk);
    crypto_auth_hmacsha256_update(&hmac, (const guint8 *)info, sizeof info - 1);
    crypto_auth_hmacsha256_update(&hmac, &one, 1);
    crypto_auth_hmacsha256_final(&hmac, key);
    sodium_memzero(&hmac, sizeof hmac);
    sodium_memzero(prk, sizeof prk);
  }
  guint8 *plain = g_malloc(MAX(len - crypto_aead_chacha20poly1305_ietf_ABYTES, 1));
  unsigned long long plain_len = 0;
  int rc = crypto_aead_chacha20poly1305_ietf_decrypt(plain, &plain_len, NULL, ct, len,
                                                   NULL, 0, group->image_nonce, key);
  sodium_memzero(key, sizeof key);
  if (rc == 0) return wiped_bytes_take(plain, plain_len);
  sodium_memzero(plain, len - crypto_aead_chacha20poly1305_ietf_ABYTES);
  g_free(plain);
damaged:
  g_set_error_literal(error, GH_MLS_MEDIA_ERROR, GH_MLS_MEDIA_ERROR_DAMAGED,
                        "The encrypted group picture is damaged");
  return NULL;
}

void
gh_mls_media_fetch_picture_urls_async(GhBlossomClient *client, const guint8 hash[32],
  const gchar *const *urls, GCancellable *cancellable, GAsyncReadyCallback callback,
  gpointer user_data)
{
  g_return_if_fail(GH_IS_BLOSSOM_CLIENT(client) && hash);
  fetch_start(client, urls ? g_strdupv((GStrv)urls) : g_new0(gchar *, 1),
                hex_of(hash, 32), cancellable, callback, user_data);
}

GBytes *
gh_mls_media_seal_picture(GBytes *file, const gchar *mime_hint, MarmotGroupBlossomImage *out,
                          GError **error)
{
  g_return_val_if_fail(file != NULL && out != NULL, NULL);
  memset(out, 0, sizeof *out);
  /* A photo only, its metadata removed (what is encrypted is what is shown
   * to every member); MDK's limit. */
  g_autoptr(GhAttachmentPrepared) prepared =
    gh_attachment_prepare(file, mime_hint, GH_MLS_MEDIA_PICTURE_MAX, error);
  if (!prepared)
    return NULL;
  if (!prepared->stripped || !prepared->mime ||
      (g_strcmp0(prepared->mime, "image/jpeg") && g_strcmp0(prepared->mime, "image/png"))) {
    g_set_error_literal(error, GH_MLS_MEDIA_ERROR, GH_MLS_MEDIA_ERROR_UNSUPPORTED,
                        "A group picture must be a JPEG or PNG photo");
    return NULL;
  }
  gsize len = 0;
  const guint8 *data = g_bytes_get_data(prepared->plaintext, &len);
  uint8_t *ct = NULL;
  size_t ct_len = 0;
  MarmotError err = marmot_group_image_encrypt(data, len, prepared->mime, out, &ct, &ct_len);
  if (err != MARMOT_OK) {
    marmot_group_blossom_image_clear(out);
    media_fail(err, "The picture could not be encrypted", error);
    return NULL;
  }
  return g_bytes_new_with_free_func(ct, ct_len, free, ct);
}

GBytes *
gh_mls_media_fetch_finish(GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
  return g_task_propagate_pointer(G_TASK(result), error);
}

gsize
gh_mls_media_test_wiped_bytes(void)
{
  return (gsize)g_atomic_pointer_get(&wiped_total);
}

GBytes *
gh_mls_media_open(Marmot *marmot, const gchar *group_id_hex, const GhMlsAttachment *attachment,
                  GBytes *ciphertext, GError **error)
{
  g_return_val_if_fail(marmot != NULL && attachment != NULL && ciphertext != NULL, NULL);
  MarmotGroupId gid;
  if (!gid_from_hex(group_id_hex, &gid, error))
    return NULL;
  gsize len = 0;
  const guint8 *data = g_bytes_get_data(ciphertext, &len);
  uint8_t *pt = NULL;
  size_t pt_len = 0;
  MarmotError err = marmot_media_decrypt(marmot, &gid, attachment->source_epoch,
                                         &attachment->ref, data ? data : (const guint8 *)"",
                                         len, &pt, &pt_len);
  marmot_group_id_free(&gid);
  if (err != MARMOT_OK) {
    media_fail(err, "The file could not be opened", error);
    return NULL;
  }
  return wiped_bytes_take(pt, pt_len);
}
