#pragma once

#include "gh-store.h"

G_BEGIN_DECLS

typedef struct _GhAgentActivityEvent GhAgentActivityEvent;

typedef enum {
  GH_STORE_DISPOSITION_DROP,
  GH_STORE_DISPOSITION_RETAIN_HIDDEN,
  GH_STORE_DISPOSITION_VISIBLE,
} GhStoreDisposition;

typedef enum {
  GH_STORE_AGENT_ACTIVITY_NEW,
  GH_STORE_AGENT_ACTIVITY_DUPLICATE,
  GH_STORE_AGENT_ACTIVITY_HIDDEN,
} GhStoreAgentActivityResult;

/* DM admission on the store owner context. The caller must resolve policy
 * before calling. DROP consumes the authenticated receipt without retaining
 * content. RETAIN_HIDDEN retains only if the caller's policy permits it.
 * Invalidate/requery the chain after the outermost commit for NEW or HIDDEN:
 * even a dropped root can suppress a previously provisional row. Never
 * project from the incoming event alone. */
gboolean gh_store_agent_activity_admit(GhStore *store, const GhAgentActivityEvent *event,
    const gchar *wrap_id, GhStoreDisposition disposition,
    GhStoreAgentActivityResult *out_result, GError **error);

typedef struct {
  gchar *author, *root_id, *event_id, *raw_json;
  gboolean has_expires_at, has_mls_epoch;
  gint64 expires_at, mls_epoch;
} GhStoreAgentActivityRow;

/* Owned arrays of GhStoreAgentActivityRow, or NULL on error. These return
 * ledger evidence, not a display projection: reparse and re-evaluate current
 * visibility (including retained-hidden rows) before using any of these rows.
 * Window seconds are inclusive; returns complete chains for the anchors in
 * range, including revisions outside the window. Known-purged roots cannot
 * create provisional DM rows. @now is the caller's replay cutoff for expiry. */
/* Requires the enclosing MLS receive transaction. No model publication. */
gboolean gh_store_agent_activity_insert_mls(GhStore *store, const GhAgentActivityEvent *event,
    GhStoreDisposition disposition, gboolean *changed, GError **error);

GPtrArray *gh_store_agent_activity_query_chain(GhStore *store, GhStoreBackend backend,
    const gchar *room_key, const gchar *author, const gchar *root_id, gint64 now, GError **error);
GPtrArray *gh_store_agent_activity_query_window(GhStore *store, GhStoreBackend backend,
    const gchar *room_key, gint64 first_second, gint64 last_second, gint64 now, GError **error);
/* Complete DM chains with any surviving evidence for the scoped turn. The
 * reducer can still move a chain to another turn if its root disagrees. */
GPtrArray *gh_store_agent_activity_query_dm_turn(GhStore *store, const gchar *room_key,
    const gchar *author, const gchar *request_id, const gchar *turn_id, gint64 now, GError **error);

G_END_DECLS
