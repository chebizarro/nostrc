#ifndef GH_BUZZ_EDIT_H
#define GH_BUZZ_EDIT_H

#include "gh-buzz-wire.h"
#include "gh-message.h"
#include "gh-store-buzz.h"

/* A missing h is permitted only after resolving a signed target in this room. */
gboolean gh_buzz_edit_channel_matches(const NostrEvent *, const gchar *channel, gboolean allow_tagless);
gboolean gh_buzz_edit_governs(gint kind);

/* Reverify the stored winner and project it into a fresh message. */
gboolean gh_buzz_edit_pending_deletion(GhStore *, gint64 room, const gchar *channel,
                                       const gchar *id, const gchar *author, gboolean *deleted, GError **);
gboolean gh_buzz_edit_restore(GhStore *, gint64 room, GhMessage *, GError **);
/* Promote bounded pending evidence against a newly arrived signed original.
 * Caller owns the transaction and must not admit a tombstoned original. */
gboolean gh_buzz_edit_prepare_original(GhStore *, gint64 room, GhMessage *, gboolean *deleted,
                                      GError **);
/* Caller owns the transaction; apply UI changes only after committing. */
gboolean gh_buzz_edit_receive(GhStore *, gint64 room, const gchar *channel, const gchar *account,
                              const gchar *relay, const gchar *workflow_pin, const NostrEvent *, const gchar *wire,
                              gboolean strong, GhMessage **original, gboolean *accepted,
                              gboolean *evicted, GError **);
gboolean gh_buzz_edit_delete(GhStore *, gint64 room, const gchar *channel, const NostrEvent *,
                             const gchar *wire, const gchar *id, const gchar *target, gboolean moderator,
                             gchar **original_id, gboolean *deleted, gboolean *evicted,
                             gboolean *was_winner, GError **);

#endif
