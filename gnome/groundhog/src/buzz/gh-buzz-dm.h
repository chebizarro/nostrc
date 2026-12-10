#ifndef GH_BUZZ_DM_H
#define GH_BUZZ_DM_H

#include "gh-buzz-workspace.h"
#include "gh-relay-publish.h"

/* Internal DM-only access to the Workspace's verified epoch. */
typedef struct {
  GhAccountController *accounts;
  guint64 generation, epoch;
  gint64 now;
  GHashTable *commands;
} GhBuzzDmContext;

gboolean gh_buzz_workspace_dm_context(GhBuzzWorkspace *, GhBuzzDmContext *);
GhRelayPublish *gh_buzz_workspace_dm_publish_new(GhBuzzWorkspace *, guint64 epoch,
    const gchar *wire, GhRelayPublishUpdateFunc, gpointer);
const gchar *gh_buzz_workspace_dm_visibility_id(GhBuzzWorkspace *);
GhBuzzChannelItem *gh_buzz_workspace_match_dm(GhBuzzWorkspace *, const gchar *const *members);
void gh_buzz_workspace_refresh_dms_async(GhBuzzWorkspace *, GCancellable *,
                                         GAsyncReadyCallback, gpointer);
void gh_buzz_dm_cancel_all(GHashTable *commands);
void gh_buzz_dm_visibility_changed(GHashTable *commands);

#endif
