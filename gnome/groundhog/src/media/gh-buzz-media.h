#ifndef GH_BUZZ_MEDIA_H
#define GH_BUZZ_MEDIA_H

#include "gh-nip29-service.h"
#include "gh-net-http.h"

G_BEGIN_DECLS

#define GH_BUZZ_MEDIA_MAX_BYTES (25u * 1024u * 1024u)
#define GH_TYPE_BUZZ_MEDIA (gh_buzz_media_get_type())
G_DECLARE_FINAL_TYPE(GhBuzzMedia, gh_buzz_media, GH, BUZZ_MEDIA, GObject)

typedef struct {
  gchar *url, *sha256, *mime, *dimensions;
  gsize size;
} GhBuzzMediaDescriptor;
void gh_buzz_media_descriptor_free(GhBuzzMediaDescriptor *);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(GhBuzzMediaDescriptor, gh_buzz_media_descriptor_free)
NostrTag *gh_buzz_media_descriptor_imeta(const GhBuzzMediaDescriptor *);

/* Constructed by the Workspace after admission, for one access epoch. */
GhBuzzMedia *gh_buzz_media_new(GhNetHttp *, GhAccountController *, const gchar *account,
                              guint64 generation, const gchar *relay, GCancellable *epoch);

/* The caller must disclose plaintext storage and obtain consent before calling.
 * room may be NULL for Workspace-level uploads (e.g. the Workspace icon).
 * file is opened and read once, within a fixed byte limit, before signing. */
void gh_buzz_media_upload_async(GhBuzzMedia *, GhNip29Room *room, GFile *file,
                               GCancellable *, GAsyncReadyCallback, gpointer);
GhBuzzMediaDescriptor *gh_buzz_media_upload_finish(GhBuzzMedia *, GAsyncResult *, GError **);

/* Only resolves the current effective attachment in a confirmed room. Index
 * counts imeta tags, including invalid ones. No free-form URL entry point. */
void gh_buzz_media_download_async(GhBuzzMedia *, GhNip29Room *, const gchar *message_id,
                                 guint index, GCancellable *, GAsyncReadyCallback, gpointer);
GBytes *gh_buzz_media_download_finish(GhBuzzMedia *, GAsyncResult *, GError **);

G_END_DECLS
#endif
