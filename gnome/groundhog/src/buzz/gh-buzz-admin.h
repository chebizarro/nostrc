#ifndef GH_BUZZ_ADMIN_H
#define GH_BUZZ_ADMIN_H

#include "gh-buzz-workspace.h"

G_BEGIN_DECLS

typedef enum {
  GH_BUZZ_ADMIN_NAME, GH_BUZZ_ADMIN_ABOUT, GH_BUZZ_ADMIN_TOPIC, GH_BUZZ_ADMIN_PURPOSE,
  GH_BUZZ_ADMIN_VISIBILITY, GH_BUZZ_ADMIN_UNLISTED, GH_BUZZ_ADMIN_ADMIN_ADDS,
  GH_BUZZ_ADMIN_JOIN_ROLE, GH_BUZZ_ADMIN_TTL, GH_BUZZ_ADMIN_AUTO_JOIN,
  GH_BUZZ_ADMIN_ARCHIVED, GH_BUZZ_ADMIN_N_FIELDS
} GhBuzzAdminField;

/* NULL means leave alone; an empty string explicitly clears a text field. */
typedef struct { const gchar *value[GH_BUZZ_ADMIN_N_FIELDS]; } GhBuzzChannelPatch;

const gchar *gh_buzz_admin_workspace_role(GhBuzzWorkspace *);
gboolean gh_buzz_admin_can_manage_workspace(GhBuzzWorkspace *);
/* One outstanding command per member (or icon). Success acknowledges relay
 * receipt; roster rows still come exclusively from kind 13534. For the icon,
 * success additionally requires a fresh read of the relay document. */
void gh_buzz_admin_community_async(GhBuzzWorkspace *, int kind, const gchar *pubkey,
                                  const gchar *value, GAsyncReadyCallback, gpointer);
/* Use only the verified URL from this Workspace's media upload completion. */
void gh_buzz_admin_community_uploaded_icon_async(GhBuzzWorkspace *, const gchar *verified_url,
                                                GAsyncReadyCallback, gpointer);
gboolean gh_buzz_admin_community_finish(GhBuzzWorkspace *, GAsyncResult *, GError **);

gboolean gh_buzz_admin_can_create(GhBuzzWorkspace *);
gboolean gh_buzz_admin_can_edit(GhBuzzWorkspace *, GhNip29Room *, GhBuzzAdminField);
gboolean gh_buzz_admin_can_delete(GhBuzzWorkspace *, GhNip29Room *);
gboolean gh_buzz_admin_can_add(GhBuzzWorkspace *, GhNip29Room *);
gboolean gh_buzz_admin_can_remove(GhBuzzWorkspace *, GhNip29Room *, const gchar *pubkey);
gchar *gh_buzz_admin_dup_field(GhNip29Room *, GhBuzzAdminField);

/* Operation status reports receipt only. Observe the Workspace channels model
 * for creation/deletion and the room's group-changed signal for settings and
 * member snapshots. A queued command may outlive the dialog that issued it. */
void gh_buzz_admin_create_async(GhBuzzWorkspace *, const gchar *name, const gchar *about,
                               const gchar *type, gboolean private_channel,
                               gboolean unlisted, gboolean admin_adds,
                               GAsyncReadyCallback, gpointer);
void gh_buzz_admin_delete_async(GhBuzzWorkspace *, GhNip29Room *, GAsyncReadyCallback, gpointer);
GhNip29Op *gh_buzz_admin_operation_finish(GhBuzzWorkspace *, GAsyncResult *, GError **);
GhNip29Op *gh_buzz_admin_patch(GhBuzzWorkspace *, GhNip29Room *, const GhBuzzChannelPatch *, GError **);
GhNip29Op *gh_buzz_admin_add(GhBuzzWorkspace *, GhNip29Room *, const gchar *const *people,
                            const gchar *role, GError **);
GhNip29Op *gh_buzz_admin_remove(GhBuzzWorkspace *, GhNip29Room *, const gchar *pubkey, GError **);

/* A batch may return a members report even in OK false. Single-person add
 * and remove do not return a report in the pinned relay. */
typedef enum { GH_BUZZ_PERSON_ADDED, GH_BUZZ_PERSON_UPDATED, GH_BUZZ_PERSON_ALREADY,
               GH_BUZZ_PERSON_REJECTED } GhBuzzPersonOutcome;
typedef void (*GhBuzzPersonResult)(const gchar *pubkey, GhBuzzPersonOutcome, const gchar *reason,
                                 gpointer);
gboolean gh_buzz_admin_member_results(const gchar *message, GhBuzzPersonResult, gpointer);
gboolean gh_buzz_admin_duplicate_name(const gchar *message);
gboolean gh_buzz_admin_patch_matches(GhNip29Room *, GhNip29Op *);

/* Check the stored command against current evidence before sign/seal/publish. */
gboolean gh_buzz_admin_allows_command(GhBuzzWorkspace *, GhNip29Room *, const gchar *unsigned_json);

G_END_DECLS
#endif
