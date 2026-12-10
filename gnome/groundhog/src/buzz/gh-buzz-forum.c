#include "gh-buzz-forum.h"
#include "gh-buzz-wire.h"
#include "gh-store-buzz.h"
#include "gh-store-nip29.h"

GhBuzzForumBinding
gh_buzz_forum_target(const GhBuzzForumScope *scope, const gchar *id, GhMessage **message, GError **error)
{
  gboolean deleted = FALSE;
  if (!gh_store_buzz_has_tombstone(scope->store, scope->conversation_id, id, &deleted, error))
    return FORUM_STORE_ERROR;
  if (deleted)
    return FORUM_INVALID;
  g_autoptr(GError) local = NULL;
  g_autoptr(GhStoreNip29BuzzMessage) row =
    gh_store_nip29_get_buzz_message(scope->store, scope->conversation_id, id, &local);
  if (local) {
    g_propagate_error(error, g_steal_pointer(&local));
    return FORUM_STORE_ERROR;
  }
  if (!row)
    return FORUM_MISSING;
  g_autoptr(GhMessage) original = gh_message_new_from_buzz_event(scope->account, scope->relay, row->raw_json, NULL);
  if (!original || !gh_message_is_signed(original) ||
      g_strcmp0(scope->channel, gh_message_get_group_id(original)) != 0 ||
      g_strcmp0(id, gh_message_get_rumor_id(original)) != 0 ||
      (gh_message_get_expires_at(original) && gh_message_get_expires_at(original) <= scope->now) ||
      (gh_message_get_kind(original) != GH_BUZZ_KIND_FORUM_POST &&
       gh_message_get_kind(original) != GH_BUZZ_KIND_FORUM_COMMENT))
    return FORUM_INVALID;
  if (message)
    *message = g_steal_pointer(&original);
  return FORUM_BOUND;
}

GhBuzzForumBinding
gh_buzz_forum_comment_binding(const GhBuzzForumScope *scope, GhMessage *comment, GError **error)
{
  const gchar *parent = gh_message_get_buzz_parent(comment);
  const gchar *root = gh_message_get_buzz_root(comment);
  if (!parent || !root || !gh_message_is_signed(comment) ||
      g_strcmp0(scope->channel, gh_message_get_group_id(comment)) != 0)
    return FORUM_INVALID;
  /* A matching root marker is not proof of ancestry. Parent-only links
   * use parent == root in the codec until a signed post anchors the chain. */
  g_autofree gchar *id = g_strdup(parent);
  for (guint depth = 0; depth < 64; depth++) {
    if (g_str_equal(id, gh_message_get_rumor_id(comment)))
      return FORUM_INVALID;
    g_autoptr(GhMessage) target = NULL;
    GhBuzzForumBinding binding = gh_buzz_forum_target(scope, id, &target, error);
    if (binding != FORUM_BOUND)
      return binding;
    if (gh_message_get_kind(target) == GH_BUZZ_KIND_FORUM_POST)
      return g_str_equal(parent, root) || g_str_equal(id, root) ? FORUM_BOUND : FORUM_INVALID;
    const gchar *next = gh_message_get_buzz_parent(target);
    const gchar *named = gh_message_get_buzz_root(target);
    if (!next || (!g_str_equal(parent, root) && !g_str_equal(next, named) && !g_str_equal(root, named)))
      return FORUM_INVALID;
    g_free(id);
    id = g_strdup(next);
  }
  return FORUM_INVALID;
}
