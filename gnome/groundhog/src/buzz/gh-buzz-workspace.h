#ifndef GH_BUZZ_WORKSPACE_H
#define GH_BUZZ_WORKSPACE_H

#include "gh-buzz-http.h"
#include "gh-nip11.h"
#include "gh-relay-publish.h"
#include "gh-nip29-service.h"

G_BEGIN_DECLS

typedef enum {
  GH_BUZZ_PROBING, GH_BUZZ_CONNECTING, GH_BUZZ_INVITE_REQUIRED, GH_BUZZ_CLAIMING,
  GH_BUZZ_READY, GH_BUZZ_OFFLINE, GH_BUZZ_AUTH_REFUSED, GH_BUZZ_ACCESS_REMOVED,
  GH_BUZZ_UNSUPPORTED, GH_BUZZ_ERROR
} GhBuzzWorkspaceState;

/* Evidence for GH_BUZZ_AUTH_REFUSED, not inferred from display strings. */
typedef enum {
  GH_BUZZ_SIGN_IN_RELAY_REFUSED,
  GH_BUZZ_SIGN_IN_SIGNER_DECLINED,
  GH_BUZZ_SIGN_IN_UNCONFIRMED,
} GhBuzzSignInFailure;

#define GH_TYPE_BUZZ_CHANNEL_ITEM (gh_buzz_channel_item_get_type())
G_DECLARE_FINAL_TYPE(GhBuzzChannelItem, gh_buzz_channel_item, GH, BUZZ_CHANNEL_ITEM, GObject)
/* All strings and the flags are borrowed from the immutable row. */
const GhBuzzChannel *gh_buzz_channel_item_get_metadata(GhBuzzChannelItem *);
GhNip29Room *gh_buzz_channel_item_dup_room(GhBuzzChannelItem *);

#define GH_TYPE_BUZZ_MEMBER (gh_buzz_member_get_type())
G_DECLARE_FINAL_TYPE(GhBuzzMember, gh_buzz_member, GH, BUZZ_MEMBER, GObject)
const gchar *gh_buzz_member_get_pubkey(GhBuzzMember *);
const gchar *gh_buzz_member_get_role(GhBuzzMember *);

#define GH_TYPE_BUZZ_WORKSPACE (gh_buzz_workspace_get_type())
G_DECLARE_FINAL_TYPE(GhBuzzWorkspace, gh_buzz_workspace, GH, BUZZ_WORKSPACE, GObject)

const gchar *gh_buzz_workspace_get_relay_url(GhBuzzWorkspace *);
const gchar *gh_buzz_workspace_get_display_name(GhBuzzWorkspace *);
GhBuzzWorkspaceState gh_buzz_workspace_get_state(GhBuzzWorkspace *);
typedef struct _GhBuzzMedia GhBuzzMedia;
/* Owned reference; NULL unless currently admitted. */
GhBuzzMedia *gh_buzz_workspace_dup_media(GhBuzzWorkspace *);
GhBuzzSignInFailure gh_buzz_workspace_get_sign_in_failure(GhBuzzWorkspace *);
const gchar *gh_buzz_workspace_get_detail(GhBuzzWorkspace *);
gboolean gh_buzz_workspace_get_discovery_incomplete(GhBuzzWorkspace *);
gboolean gh_buzz_workspace_get_roster_available(GhBuzzWorkspace *);
/* Borrowed role from the verified workspace roster (if available). */
const gchar *gh_buzz_workspace_get_member_role(GhBuzzWorkspace *, const gchar *pubkey);
/* Borrowed models; observe items-changed. */
GListModel *gh_buzz_workspace_get_channels(GhBuzzWorkspace *);
GListModel *gh_buzz_workspace_get_dms(GhBuzzWorkspace *);
GListModel *gh_buzz_workspace_get_roster(GhBuzzWorkspace *);
const gchar *gh_buzz_workspace_member_name(GhBuzzWorkspace *, const gchar *pubkey);
void gh_buzz_workspace_request_member_name(GhBuzzWorkspace *, const gchar *pubkey);
void gh_buzz_workspace_request_dm_names(GhBuzzWorkspace *, GhNip29Room *);
void gh_buzz_workspace_retry(GhBuzzWorkspace *);

typedef enum {
  GH_BUZZ_MEMBER_UNKNOWN, GH_BUZZ_MEMBER_OFFLINE, GH_BUZZ_MEMBER_AWAY, GH_BUZZ_MEMBER_ACTIVE
} GhBuzzMemberPresence;

/* Account-local settings. The setter changes live policy only after saving. */
void gh_buzz_workspace_get_sharing(GhBuzzWorkspace *, gboolean *presence, gboolean *typing);
gboolean gh_buzz_workspace_set_sharing(GhBuzzWorkspace *, gboolean presence, gboolean typing,
                                      GError **);
/* NULL channel means that the selected Workspace has no active channel. */
void gh_buzz_workspace_select_ephemeral(GhBuzzWorkspace *, gboolean selected, gboolean foreground,
                                       const gchar *channel, gboolean writable);
void gh_buzz_workspace_user_activity(GhBuzzWorkspace *);
void gh_buzz_workspace_thread_activity(GhBuzzWorkspace *, const gchar *channel,
                                       const gchar *root, const gchar *parent, GCancellable *scope);
guint gh_buzz_workspace_thread_typing_count(GhBuzzWorkspace *, const gchar *channel,
                                            const gchar *root);
/* Observe ephemeral-changed for snapshot, live updates and local expiry. */
gboolean gh_buzz_workspace_presence_available(GhBuzzWorkspace *);
GhBuzzMemberPresence gh_buzz_workspace_member_presence(GhBuzzWorkspace *, const gchar *pubkey);
guint gh_buzz_workspace_typing_count(GhBuzzWorkspace *, const gchar *root);

void gh_buzz_workspace_policy_async(GhBuzzWorkspace *, GCancellable *,
                                   GAsyncReadyCallback, gpointer);
GhBuzzPolicy *gh_buzz_workspace_policy_finish(GhBuzzWorkspace *, GAsyncResult *, GError **);
/* Accepted version must be from the policy explicitly shown to the user.
 * NULL means no policy. Success means the HTTP claim was acknowledged;
 * wait for READY before showing joined state. */
void gh_buzz_workspace_claim_async(GhBuzzWorkspace *, const gchar *invite,
                                  const gchar *accepted_version, gboolean age_confirmed,
                                  GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gh_buzz_workspace_claim_finish(GhBuzzWorkspace *, GAsyncResult *, GError **);
void gh_buzz_workspace_refresh_channels_async(GhBuzzWorkspace *, GCancellable *,
                                              GAsyncReadyCallback, gpointer);
gboolean gh_buzz_workspace_refresh_channels_finish(GhBuzzWorkspace *, GAsyncResult *, GError **);
/* Named #d lookup, including unlisted open channels. Does not join. */
void gh_buzz_workspace_lookup_channel_async(GhBuzzWorkspace *, const gchar *id, GCancellable *,
                                            GAsyncReadyCallback, gpointer);
GhBuzzChannelItem *gh_buzz_workspace_lookup_channel_finish(GhBuzzWorkspace *, GAsyncResult *,
                                                          GError **);
GhNip29Op *gh_buzz_workspace_join_channel(GhBuzzWorkspace *, const gchar *id, GError **);
void gh_buzz_workspace_join_channel_async(GhBuzzWorkspace *, const gchar *id,
                                          GAsyncReadyCallback, gpointer);
GhNip29Op *gh_buzz_workspace_join_channel_finish(GhBuzzWorkspace *, GAsyncResult *, GError **);

gboolean gh_buzz_workspace_supports_extension(GhBuzzWorkspace *, const gchar *extension);
GhNip29Room *gh_buzz_workspace_dup_channel_room(GhBuzzWorkspace *, const gchar *id);
/* Backend seam for gh-buzz-admin, after validation of the command. */
GhNip29Op *gh_buzz_workspace_enqueue_admin(GhBuzzWorkspace *, const gchar *id,
                                           NostrEvent *, GError **);

void gh_buzz_workspace_enqueue_admin_async(GhBuzzWorkspace *, const gchar *id, NostrEvent *,
                                          GAsyncReadyCallback, gpointer);

/* Borrowed, current Workspace transport context for community administration. */
typedef struct {
  GhAccountController *accounts;
  GhNetHttp *http;
  GCancellable *cancel;
  GHashTable *targets;
  guint64 generation, epoch;
  gint64 now;
} GhBuzzCommunityContext;
gboolean gh_buzz_workspace_community_context(GhBuzzWorkspace *, GhBuzzCommunityContext *);
GhRelayPublish *gh_buzz_workspace_publish_new(GhBuzzWorkspace *, guint64 epoch, const gchar *wire,
                                               GhRelayPublishUpdateFunc, gpointer);
const gchar *gh_buzz_workspace_get_icon(GhBuzzWorkspace *);
gboolean gh_buzz_workspace_observe_icon(GhBuzzWorkspace *, const GhNip11Document *);

/* A verified hidden DM remains readable but is absent from the DM list. */
const gchar *gh_buzz_workspace_get_account(GhBuzzWorkspace *);
gboolean gh_buzz_workspace_get_dm_visibility_ready(GhBuzzWorkspace *);
gboolean gh_buzz_workspace_dm_is_hidden(GhBuzzWorkspace *, const gchar *id);
GhBuzzChannelItem *gh_buzz_workspace_dup_dm(GhBuzzWorkspace *, const gchar *id);
GStrv gh_buzz_dm_dup_members(GhBuzzChannelItem *);

/* NULL channel opens a DM; non-NULL channel with one peer adds; with NULL
 * peers it hides. WOULD_BLOCK means the relay asked for a history choice.
 * A successful hide has no item; open/add always returns a verified room. */
void gh_buzz_workspace_dm_async(GhBuzzWorkspace *, const gchar *channel,
                                const gchar *const *peers, GhBuzzDmHistory,
                                GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gh_buzz_workspace_dm_finish(GhBuzzWorkspace *, GAsyncResult *,
                                     GhBuzzChannelItem **, GError **);

/* An edit is queued only if the verified head matches expected_edit (NULL for
 * the original). On conflict, return the verified snapshot for draft review. */
void gh_buzz_workspace_save_edit_async(GhBuzzWorkspace *, GhNip29Room *, const gchar *target,
                                       const gchar *expected_edit, const gchar *body,
                                       gboolean clear_media, GCancellable *, GAsyncReadyCallback, gpointer);
GhNip29Op *gh_buzz_workspace_save_edit_finish(GAsyncResult *, gchar **review_id,
                                             gchar **review_body, guint *review_attachments,
                                             gchar **review_media, GError **);
/* Server rows only; NULL means no verified projection. The local counter
 * is maintained independently. The array (including its rows) is owned. */
GPtrArray *gh_buzz_workspace_read_rows(GhBuzzWorkspace *, const gchar *channel);
void gh_buzz_workspace_read_rows_async(GhBuzzWorkspace *, const gchar *channel, GCancellable *,
                                     GAsyncReadyCallback, gpointer);
GPtrArray *gh_buzz_workspace_read_rows_finish(GhBuzzWorkspace *, GAsyncResult *, GError **);
gboolean gh_buzz_workspace_read_sync_pending(GhBuzzWorkspace *);
void gh_buzz_workspace_refresh_read_state(GhBuzzWorkspace *);
void gh_buzz_workspace_mark_through(GhBuzzWorkspace *, const gchar *channel, const gchar *root,
                                    const gchar *observed_anchor);
gboolean gh_buzz_workspace_read_sync_supported(GhBuzzWorkspace *);
gboolean gh_buzz_workspace_get_read_sync(GhBuzzWorkspace *);
gboolean gh_buzz_workspace_set_read_sync(GhBuzzWorkspace *, gboolean enabled, GError **);

/* Completed search hits are owned by the caller and never admitted as history. */
gboolean gh_buzz_workspace_can_search(GhBuzzWorkspace *self, GhNip29Room *room);
void gh_buzz_workspace_search_async(GhBuzzWorkspace *self, GhNip29Room *room, const gchar *query,
                                   GCancellable *cancel, GAsyncReadyCallback callback, gpointer data);
/* Resolve exactly one signed event in the room without admitting it.
 * Complete with search_finish; the array contains zero or one event. */
void gh_buzz_workspace_lookup_search_message_async(GhBuzzWorkspace *self, GhNip29Room *room,
                                                    const gchar *id, GCancellable *cancel,
                                                    GAsyncReadyCallback callback, gpointer data);
GPtrArray *gh_buzz_workspace_search_finish(GhBuzzWorkspace *self, GAsyncResult *result, GError **error);

G_END_DECLS
#endif
