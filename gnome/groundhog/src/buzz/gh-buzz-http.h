#ifndef GH_BUZZ_HTTP_H
#define GH_BUZZ_HTTP_H

#include "gh-buzz-wire.h"
#include "gh-net-http.h"
#include "gh-account-controller.h"

G_BEGIN_DECLS

/* Typed, bounded refusal reasons for UI copy. No response text is exposed. */
#define GH_BUZZ_HTTP_ERROR (gh_buzz_http_error_quark())
GQuark gh_buzz_http_error_quark(void);
typedef enum {
  GH_BUZZ_HTTP_ERROR_REFUSED,
  GH_BUZZ_HTTP_ERROR_RATE_LIMITED,
  GH_BUZZ_HTTP_ERROR_POLICY_CHANGED,
  GH_BUZZ_HTTP_ERROR_INVITE_EXPIRED,
  GH_BUZZ_HTTP_ERROR_INVITE_EXHAUSTED,
  GH_BUZZ_HTTP_ERROR_INVITE_RESTRICTED,
} GhBuzzHttpError;

/* Never fetch the pasted URL. These return a normalized root and an opaque
 * code, respectively. An invite must match the selected endpoint. */
gchar *gh_buzz_http_relay_url(const gchar *input, GError **error);
gchar *gh_buzz_http_invite_code(const gchar *url, const gchar *invite, GError **error);

void gh_buzz_http_policy_async(GhNetHttp *, const gchar *url, guint64 generation,
                              GCancellable *, GAsyncReadyCallback, gpointer);
GhBuzzPolicy *gh_buzz_http_policy_finish(GAsyncResult *, GError **);
void gh_buzz_http_policy_free(GhBuzzPolicy *);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(GhBuzzPolicy, gh_buzz_http_policy_free)

void gh_buzz_http_claim_async(GhNetHttp *, GhAccountController *, const gchar *account,
                             guint64 generation, const gchar *url, const gchar *code,
                             const gchar *accepted_version, gboolean age_confirmed,
                             GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gh_buzz_http_claim_finish(GAsyncResult *, GError **);

typedef struct _GhBuzzWorkspace GhBuzzWorkspace;
typedef struct {
  gchar *id;
  gint64 created_at, expires_at, max_uses, use_count;
  gboolean revoked;
} GhBuzzInviteRow;
typedef struct {
  gchar *link; /* Mint only: a bearer secret; do not log or persist. */
  GPtrArray *rows; /* List only; GhBuzzInviteRow, no bearer secrets. */
  gchar *next_before;
} GhBuzzInvites;
void gh_buzz_invites_free(GhBuzzInvites *);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(GhBuzzInvites, gh_buzz_invites_free)
void gh_buzz_http_invite_mint_async(GhBuzzWorkspace *, guint ttl_secs, guint max_uses,
    gboolean never_expires, gboolean confirmed, GCancellable *, GAsyncReadyCallback, gpointer);
void gh_buzz_http_invite_list_async(GhBuzzWorkspace *, const gchar *before,
    GCancellable *, GAsyncReadyCallback, gpointer);
void gh_buzz_http_invite_revoke_async(GhBuzzWorkspace *, const gchar *id,
    GCancellable *, GAsyncReadyCallback, gpointer);
GhBuzzInvites *gh_buzz_http_invites_finish(GAsyncResult *, GError **);

#define GH_BUZZ_PRESENCE_BATCH 64
void gh_buzz_http_presence_async(GhNetHttp *, GhAccountController *, const gchar *account,
                                  guint64 generation, const gchar *relay,
                                  const gchar *const *authors, guint n, GCancellable *,
                                  GAsyncReadyCallback, gpointer);
/* Bounded JSON array of event JSON strings; caller verifies signed rows. */
GPtrArray *gh_buzz_http_presence_finish(GAsyncResult *, GError **);

typedef struct { gchar *original, *edit; } GhBuzzEditHead;
void gh_buzz_edit_head_free(GhBuzzEditHead *);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(GhBuzzEditHead, gh_buzz_edit_head_free)
void gh_buzz_http_edit_head_async(GhNetHttp *, GhAccountController *, const gchar *account,
                                 guint64 generation, const gchar *relay, const gchar *channel,
                                 const gchar *target, GCancellable *, GAsyncReadyCallback, gpointer);
GhBuzzEditHead *gh_buzz_http_edit_head_finish(GAsyncResult *, GError **);
/* Internal to confirmed Workspace read-state. Query is constructed from validated UUIDs. */
void gh_buzz_http_read_state_async(GhNetHttp *, GhAccountController *, const gchar *account,
                                  guint64 generation, const gchar *relay, const gchar *query,
                                  const gchar *body, GCancellable *, GAsyncReadyCallback, gpointer);
GhNetHttpResponse *gh_buzz_http_read_state_finish(GAsyncResult *, GError **);

G_END_DECLS
#endif
