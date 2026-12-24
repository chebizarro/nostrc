#pragma once

#include <glib.h>

G_BEGIN_DECLS

typedef struct {
  gpointer item;
  gint64 at;
  const gchar *id;     /* raw chronological ID */
  const gchar *scope;  /* caller-supplied backend/author/sequence scope, NULL for chat */
  gint64 seq;
  gboolean timer;     /* local timer row follows the second */
  gboolean live;      /* transient item, placed after its durable anchor */
} GhTimelinePlacement;

/* Sort ordinary entries by raw chronology, then sort only the slots in
 * each same-second activity partition by seq. Live slots are inserted
 * afterward and never participate in chronological comparisons. */
GPtrArray *gh_timeline_merge(const GArray *placements);

/* Inclusive raw storage cursors. Sequence order is never used for membership. */
gboolean gh_timeline_merge_in_window(gint64 at, const gchar *id,
    gint64 first, const gchar *first_id, gint64 last, const gchar *last_id);

typedef struct {
  guint position, removed, added;
} GhTimelineSplice;

GhTimelineSplice gh_timeline_merge_splice(const GPtrArray *old, const GPtrArray *next);

G_END_DECLS
