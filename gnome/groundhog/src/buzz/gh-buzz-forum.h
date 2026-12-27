#ifndef GH_BUZZ_FORUM_H
#define GH_BUZZ_FORUM_H

#include "gh-message.h"
#include "gh-store.h"

/* Room-local proof against the signed originals, never a global ID lookup. */
typedef struct {
  GhStore *store;
  gint64 conversation_id;
  const gchar *channel, *relay, *account;
  gint64 now;
} GhBuzzForumScope;

typedef enum { FORUM_INVALID, FORUM_MISSING, FORUM_BOUND, FORUM_STORE_ERROR } GhBuzzForumBinding;

/* Worker admission aborts the transaction for an unbound comment. The
 * owner uses these verdicts to hold missing dependencies or discard invalid ones. */
#define GH_BUZZ_FORUM_ERROR (g_quark_from_static_string("gh-buzz-forum-error"))

GhBuzzForumBinding gh_buzz_forum_target(const GhBuzzForumScope *, const gchar *id, GhMessage **, GError **);
GhBuzzForumBinding gh_buzz_forum_comment_binding(const GhBuzzForumScope *, GhMessage *, GError **);

#endif
