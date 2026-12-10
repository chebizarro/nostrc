#ifndef GH_STORE_BUZZ_H
#define GH_STORE_BUZZ_H

#include "gh-store.h"

G_BEGIN_DECLS

/* Account-store queries for the store's owner thread. Callers supply normalized
 * URLs, canonical IDs and verified, channel-bound data. These queries do not
 * authenticate events. Input rows are borrowed; result arrays own their rows. */
#define GH_STORE_BUZZ_PENDING_LIMIT 512
#define GH_STORE_BUZZ_PENDING_TTL (24 * 60 * 60)
#define GH_STORE_BUZZ_PAGE_LIMIT 1000

typedef struct {
  const gchar *relay_url, *display_name, *relay_pubkey;
  gint64 created_at;
  gboolean claim_pending, share_presence, share_typing, sync_read_state;
} GhStoreBuzzWorkspace;

/* Add is idempotent; update never creates a row or changes created_at. */
gboolean gh_store_buzz_add_workspace(GhStore *, const GhStoreBuzzWorkspace *, GError **);
gboolean gh_store_buzz_update_workspace(GhStore *, const GhStoreBuzzWorkspace *, GError **);
GPtrArray *gh_store_buzz_list_workspaces(GhStore *, GError **);
/* Transactionally forgets all rooms and removes the Workspace and its intents. */
gboolean gh_store_buzz_remove_workspace(GhStore *, const gchar *relay_url, GError **);

typedef enum { GH_STORE_BUZZ_EDIT, GH_STORE_BUZZ_TOMBSTONE } GhStoreBuzzEvidenceKind;

typedef struct {
  GhStoreBuzzEvidenceKind kind;
  const gchar *event_id, *target_id, *event_json;
  gint64 created_at; /* used only for edits */
  gboolean pending;  /* target authorization still needs verification */
} GhStoreBuzzEvidence;

/* Pending receipt uses the store clock. Replay does not refresh it; verified
 * replay promotes the same candidate without rewriting its signed JSON.
 * out_evicted counts TTL and capacity evictions in this Workspace (optional).
 * Use gh_store_transaction() to commit evidence and projection together. */
gboolean gh_store_buzz_put_evidence(GhStore *, gint64 room, const GhStoreBuzzEvidence *,
                                    guint *out_evicted, GError **);
gboolean gh_store_buzz_prune_pending(GhStore *, const gchar *relay_url, guint *out_evicted, GError **);
/* Winning signed edit JSON (owned), or NULL if absent or on error. */
gchar *gh_store_buzz_lookup_edit(GhStore *, gint64 room, const gchar *target_id, GError **);
/* Reviewed deletion only; pending evidence never suppresses a target. */
gchar *gh_store_buzz_lookup_pending_edit_event(GhStore *, gint64 room, const gchar *event_id, GError **);
gchar *gh_store_buzz_lookup_edit_event(GhStore *, gint64 room, const gchar *event_id, GError **);
gboolean gh_store_buzz_has_tombstone(GhStore *, gint64 room, const gchar *target_id,
                                     gboolean *out_deleted, GError **);
/* Reviewed and unexpired pending evidence for this target. These bounded
 * queries set optional out_more when additional results exist. */
GPtrArray *gh_store_buzz_list_evidence(GhStore *, gint64 room, const gchar *target_id,
                                      guint limit, gboolean *out_more, GError **);
/* Updates body and visibility without touching signed original or sequence.
 * hidden covers non-content policy; either bit hides the message. */
gboolean gh_store_buzz_expire_target(GhStore *, gint64 room, const gchar *target_id,
                                     gboolean *expired, GError **);
GPtrArray *gh_store_buzz_list_pending_evidence(GhStore *, gint64 room, const gchar *target_id,
                                              GError **error);
/* Preserve visibility, but withhold text/attachments until provenance is recovered. */
gboolean gh_store_buzz_withhold_projection(GhStore *, gint64 room, const gchar *event_id, GError **);
gboolean gh_store_buzz_project_message(GhStore *, gint64 room, const gchar *event_id,
                                       const gchar *body, gboolean hidden, gboolean content_hidden, GError **);

typedef struct {
  const gchar *channel_id, *root_id, *message_id; /* NULL/empty root = channel */
  gint64 queued_at;
} GhStoreBuzzReadIntent;

gboolean gh_store_buzz_queue_read(GhStore *, const gchar *relay_url, const GhStoreBuzzReadIntent *, GError **);
GPtrArray *gh_store_buzz_list_intents(GhStore *, const gchar *relay_url, guint limit,
                                     gboolean *out_more, GError **);
GPtrArray *gh_store_buzz_list_intents_after(GhStore *, const gchar *relay_url,
                                           const GhStoreBuzzReadIntent *cursor, guint limit,
                                           gboolean *out_more, GError **);
/* Compare-and-delete: acknowledging an old value cannot drop a newer one. */
gboolean gh_store_buzz_ack_read(GhStore *, const gchar *relay_url, const GhStoreBuzzReadIntent *, GError **);
/* Same compare-and-delete, also reports whether the in-flight value was current. */
gboolean gh_store_buzz_ack_read_current(GhStore *, const gchar *relay_url, const GhStoreBuzzReadIntent *,
                                        gboolean *matched, GError **);

typedef struct {
  const gchar *root_id, *read_through_id, *latest_id;
  gint64 unread, mentions;
} GhStoreBuzzReadRow;

gboolean gh_store_buzz_put_read_row(GhStore *, gint64 room, const GhStoreBuzzReadRow *, GError **);
GPtrArray *gh_store_buzz_list_read_rows(GhStore *, gint64 room, guint limit, gboolean *out_more, GError **);
gboolean gh_store_buzz_clear_room_read_rows(GhStore *, gint64 room, GError **);
/* Owned array of channel IDs with persisted rows or intents on this Workspace. */
GPtrArray *gh_store_buzz_list_read_channels(GhStore *, const gchar *relay_url, GError **);
/* Verified channel removal: delete both projections and queued operands. */
gboolean gh_store_buzz_forget_channel_read_state(GhStore *, const gchar *relay_url,
                                                const gchar *channel_id, GError **);
gboolean gh_store_buzz_clear_read_intents(GhStore *, const gchar *relay_url, GError **);
/* Clear cached rows at capability loss, not queued intents. */
gboolean gh_store_buzz_clear_read_rows(GhStore *, const gchar *relay_url, GError **);

typedef struct {
  const gchar *target_id, *voter_pubkey, *vote_id;
  gint64 created_at;
  gint direction;
} GhStoreBuzzVote;

/* Latest (created_at, vote_id) wins, independent of delivery order. */
gboolean gh_store_buzz_put_vote(GhStore *, gint64 room, const GhStoreBuzzVote *, GError **);
gboolean gh_store_buzz_last_vote_at(GhStore *, gint64 room, const gchar *target,
                                    const gchar *voter, gint64 *at, GError **);
gboolean gh_store_buzz_vote_tally(GhStore *, gint64 room, const gchar *target_id,
                                  const gchar *own_pubkey, gint64 *out_tally, gint *out_own_vote, GError **);

G_END_DECLS
#endif
