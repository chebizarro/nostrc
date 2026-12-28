#include "gh-store-reactions.h"

#include <sqlite3.h>

struct _GhStoreReactions {
  GObject parent_instance;
  GhStore *store;       /* borrowed */
  gboolean closed;
};

G_DEFINE_FINAL_TYPE(GhStoreReactions, gh_store_reactions, G_TYPE_OBJECT)

/* Reaction room ids use the model's namespace. MLS conversations persist the
 * bare group id as backend_key, while their model room id is "mls:<group id>".
 * Keep that distinction in every room/target lookup, including restore and
 * pending-reaction pruning. Backend 3 is GH_STORE_BACKEND_MLS in the schema. */
#define CONVERSATION_ROOM_SQL \
  "(CASE WHEN c.backend = 3 THEN 'mls:' || c.backend_key ELSE c.backend_key END)"

static gboolean
sql_error(sqlite3 *db, int rc, const gchar *what, GError **error)
{
  if (rc == SQLITE_OK || rc == SQLITE_DONE)
    return TRUE;
  g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s: %s", what, sqlite3_errmsg(db));
  return FALSE;
}

static gboolean
lookup_room(sqlite3 *db, const gchar *room_id, gboolean *known, GError **error)
{
  *known = FALSE;
  sqlite3_stmt *stmt = NULL;
  if (!sql_error(db, sqlite3_prepare_v2(db,
      "SELECT 1 FROM conversations c WHERE " CONVERSATION_ROOM_SQL " = ? LIMIT 1", -1, &stmt, NULL),
      "prepare room lookup", error))
    return FALSE;
  sqlite3_bind_text(stmt, 1, room_id, -1, SQLITE_TRANSIENT);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (rc == SQLITE_ROW)
    *known = TRUE;
  return rc == SQLITE_ROW || sql_error(db, rc, "lookup room", error);
}

static gboolean
delete_pending(sqlite3 *db, const gchar *rid, GError **error)
{
  sqlite3_stmt *stmt = NULL;
  if (!sql_error(db, sqlite3_prepare_v2(db,
      "DELETE FROM pending_reactions WHERE reaction_msg_id = ?", -1, &stmt, NULL),
      "prepare pending delete", error))
    return FALSE;
  sqlite3_bind_text(stmt, 1, rid, -1, SQLITE_TRANSIENT);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return sql_error(db, rc, "delete pending", error);
}

static void
gh_store_reactions_finalize(GObject *object)
{
  /* store is borrowed; nothing to free. */
  G_OBJECT_CLASS(gh_store_reactions_parent_class)->finalize(object);
}

static void
gh_store_reactions_class_init(GhStoreReactionsClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->finalize = gh_store_reactions_finalize;
}

static void
gh_store_reactions_init(GhStoreReactions *self)
{
  (void)self;
}

GhStoreReactions *
gh_store_reactions_new(GhStore *store)
{
  g_return_val_if_fail(store != NULL, NULL);
  GhStoreReactions *self = g_object_new(GH_TYPE_STORE_REACTIONS, NULL);
  self->store = store;
  return self;
}

/* ---- Delegate callbacks ---------------------------------------------------- */

static gboolean
persist_reaction(GhStore *store, GhReaction *reaction, GError **error)
{
  /* The caller owns the transaction. */
  sqlite3 *db = gh_store_get_db(store);
  if (!db) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Store unavailable");
    return FALSE;
  }

  /* A reaction only belongs to the room that owns its target. For NIP-17,
   * room_id is the canonical set of the reaction author and its p-tags, so
   * this also requires the author and recipients to match the target room.
   * Never update the target-only in-memory summary for an unknown room. */
  const gchar *room_id = gh_reaction_get_room_id(reaction);
  gboolean known = FALSE;
  if (!lookup_room(db, room_id, &known, error))
    return FALSE;
  if (!known)
    return FALSE;
  if (!gh_store_prune_deferred(store, error))
    return FALSE;
  sqlite3_stmt *tombstone = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT 1 FROM reaction_tombstones WHERE reaction_msg_id = ? AND room_id = ? "
    "AND sender_pubkey = ?", -1, &tombstone, NULL);
  if (!sql_error(db, rc, "prepare tombstone lookup", error))
    return FALSE;
  sqlite3_bind_text(tombstone, 1, gh_reaction_get_reaction_rumor_id(reaction), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(tombstone, 2, room_id, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(tombstone, 3, gh_reaction_get_sender(reaction), -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(tombstone);
  sqlite3_finalize(tombstone);
  if (rc == SQLITE_ROW)
    return FALSE;
  if (rc != SQLITE_DONE)
    return sql_error(db, rc, "lookup tombstone", error);
  sqlite3_stmt *find_conv = NULL;
  rc = sqlite3_prepare_v2(db,
    "SELECT c.id FROM conversations c JOIN messages m ON m.conversation_id = c.id "
    "WHERE " CONVERSATION_ROOM_SQL " = ? AND m.backend_msg_id = ?", -1, &find_conv, NULL);
  if (rc != SQLITE_OK) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "prepare: %s", sqlite3_errmsg(db));
    return FALSE;
  }
  sqlite3_bind_text(find_conv, 1, room_id, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(find_conv, 2, gh_reaction_get_target_rumor_id(reaction),
                    -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(find_conv);
  gint64 conversation_id = -1;
  if (rc == SQLITE_ROW)
    conversation_id = sqlite3_column_int64(find_conv, 0);
  sqlite3_finalize(find_conv);

  if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "lookup target: %s", sqlite3_errmsg(db));
    return FALSE;
  }
  if (conversation_id < 0) {
    sqlite3_stmt *pending = NULL;
    rc = sqlite3_prepare_v2(db,
      "INSERT OR IGNORE INTO pending_reactions "
      "(reaction_msg_id, room_id, target_msg_id, sender_pubkey, emoji, created_at, received_at) "
      "VALUES (?, ?, ?, ?, ?, ?, CAST(strftime('%s','now') AS INTEGER))",
      -1, &pending, NULL);
    if (!sql_error(db, rc, "prepare pending reaction", error))
      return FALSE;
    sqlite3_bind_text(pending, 1, gh_reaction_get_reaction_rumor_id(reaction), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(pending, 2, room_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(pending, 3, gh_reaction_get_target_rumor_id(reaction), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(pending, 4, gh_reaction_get_sender(reaction), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(pending, 5, gh_reaction_get_emoji(reaction), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(pending, 6, gh_reaction_get_created_at(reaction));
    rc = sqlite3_step(pending);
    sqlite3_finalize(pending);
    if (!sql_error(db, rc, "insert pending reaction", error) ||
        !gh_store_prune_deferred(store, error))
      return FALSE;
    return FALSE;
  }

  sqlite3_stmt *stmt = NULL;
  rc = sqlite3_prepare_v2(db,
    "INSERT OR IGNORE INTO reactions "
    "(conversation_id, target_msg_id, reaction_msg_id, sender_pubkey, emoji, created_at, room_id) "
    "VALUES (?, ?, ?, ?, ?, ?, ?)", -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "prepare: %s", sqlite3_errmsg(db));
    return FALSE;
  }
  sqlite3_bind_int64(stmt, 1, conversation_id);
  sqlite3_bind_text(stmt, 2, gh_reaction_get_target_rumor_id(reaction), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 3, gh_reaction_get_reaction_rumor_id(reaction), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 4, gh_reaction_get_sender(reaction), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 5, gh_reaction_get_emoji(reaction), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 6, gh_reaction_get_created_at(reaction));
  sqlite3_bind_text(stmt, 7, gh_reaction_get_room_id(reaction), -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "insert: %s", sqlite3_errmsg(db));
    return FALSE;
  }
  return delete_pending(db, gh_reaction_get_reaction_rumor_id(reaction), error);
}

gboolean
gh_store_reactions_persist_deletion(GhStore *store, const gchar *rid, const gchar *sender,
                                     const gchar *room, GError **error)
{
  sqlite3 *db = gh_store_get_db(store);
  gboolean known = FALSE;
  if (!lookup_room(db, room, &known, error))
    return FALSE;
  if (!known)
    return TRUE;
  if (!gh_store_prune_deferred(store, error))
    return FALSE;
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(db,
    "INSERT INTO reaction_tombstones (reaction_msg_id, room_id, sender_pubkey, received_at) "
    "VALUES (?, ?, ?, CAST(strftime('%s','now') AS INTEGER)) "
    "ON CONFLICT(reaction_msg_id, room_id, sender_pubkey) DO UPDATE SET "
    "received_at = excluded.received_at, arrival_seq = excluded.arrival_seq",
    -1, &stmt, NULL);
  if (!sql_error(db, rc, "prepare deletion notice", error))
    return FALSE;
  sqlite3_bind_text(stmt, 1, rid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, room, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 3, sender, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (!sql_error(db, rc, "write deletion notice", error))
    return FALSE;
  rc = sqlite3_prepare_v2(db,
    "DELETE FROM pending_reactions WHERE reaction_msg_id = ? AND room_id = ? "
    "AND sender_pubkey = ?", -1, &stmt, NULL);
  if (!sql_error(db, rc, "prepare pending deletion", error))
    return FALSE;
  sqlite3_bind_text(stmt, 1, rid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, room, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 3, sender, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (!sql_error(db, rc, "remove pending reaction", error))
    return FALSE;
  rc = sqlite3_prepare_v2(db,
    "DELETE FROM reactions WHERE reaction_msg_id = ? AND room_id = ? AND sender_pubkey = ?",
    -1, &stmt, NULL);
  if (!sql_error(db, rc, "prepare reaction deletion", error))
    return FALSE;
  sqlite3_bind_text(stmt, 1, rid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, room, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 3, sender, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return sql_error(db, rc, "remove reaction", error) &&
         gh_store_prune_deferred(store, error);
}

gboolean
gh_store_reactions_publishable(GhStore *store, GhReaction *reaction, GError **error)
{
  sqlite3 *db = gh_store_get_db(store);
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT 1 FROM messages m JOIN conversations c ON c.id=m.conversation_id "
    "WHERE " CONVERSATION_ROOM_SQL "=?1 AND m.backend_msg_id=?2 AND m.social_hidden=0 "
    "AND (?3=?4 OR NOT EXISTS (SELECT 1 FROM social_mutes s WHERE s.tag_name='p' AND s.value=?3)) "
    "AND EXISTS (SELECT 1 FROM reactions r WHERE r.conversation_id=c.id "
      "AND r.target_msg_id=?2 AND r.reaction_msg_id=?5 AND r.sender_pubkey=?3)",
    -1, &stmt, NULL);
  if (!sql_error(db, rc, "prepare reaction visibility", error))
    return FALSE;
  sqlite3_bind_text(stmt, 1, gh_reaction_get_room_id(reaction), -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 2, gh_reaction_get_target_rumor_id(reaction), -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 3, gh_reaction_get_sender(reaction), -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 4, gh_store_get_account_pubkey(store), -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 5, gh_reaction_get_reaction_rumor_id(reaction), -1, SQLITE_STATIC);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (rc == SQLITE_ROW)
    return TRUE;
  sql_error(db, rc, "read reaction visibility", error);
  return FALSE;
}

gboolean
gh_store_reactions_write_wrap(GhStore *store, GhReaction *reaction, const gchar *wrap_id,
                              gboolean *publish, GError **error)
{
  g_autoptr(GError) local = NULL;
  *publish = persist_reaction(store, reaction, &local) &&
    gh_store_reactions_publishable(store, reaction, &local);
  if (local) {
    g_propagate_error(error, g_steal_pointer(&local));
    return FALSE;
  }
  return !wrap_id || gh_store_seen_add(store, GH_STORE_SEEN_WRAP, wrap_id, error);
}

static gboolean
delegate_admit(gpointer data, GhReaction *reaction, GError **error)
{
  GhStoreReactions *self = data;
  if (self->closed) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Reaction store closed");
    return FALSE;
  }
  if (!gh_store_begin(self->store, error))
    return FALSE;
  g_autoptr(GError) local_error = NULL;
  gboolean admitted = persist_reaction(self->store, reaction, &local_error);
  if (local_error) {
    gh_store_rollback(self->store);
    g_propagate_error(error, g_steal_pointer(&local_error));
    return FALSE;
  }
  if (!gh_store_commit(self->store, error))
    return FALSE;
  return admitted && gh_store_reactions_publishable(self->store, reaction, error);
}

static gboolean
delegate_delete_event(gpointer data, const gchar *rid, const gchar *sender,
                      const gchar *room, GError **error)
{
  GhStoreReactions *self = data;
  if (self->closed) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Reaction store closed");
    return FALSE;
  }
  if (!gh_store_begin(self->store, error))
    return FALSE;
  if (!gh_store_reactions_persist_deletion(self->store, rid, sender, room, error)) {
    gh_store_rollback(self->store);
    return FALSE;
  }
  return gh_store_commit(self->store, error);
}

static gboolean
delegate_remove(gpointer data, const gchar *reaction_rumor_id, GError **error)
{
  GhStoreReactions *self = data;
  if (self->closed) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Reaction store closed");
    return FALSE;
  }
  sqlite3 *db = gh_store_get_db(self->store);
  if (!db) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Store unavailable");
    return FALSE;
  }
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(db,
    "DELETE FROM reactions WHERE reaction_msg_id = ?", -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "prepare: %s", sqlite3_errmsg(db));
    return FALSE;
  }
  sqlite3_bind_text(stmt, 1, reaction_rumor_id, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "delete: %s", sqlite3_errmsg(db));
    return FALSE;
  }
  return TRUE;
}

static gboolean
delegate_remove_by_sender(gpointer data, const gchar *target_rumor_id,
                           const gchar *sender_pubkey, const gchar *emoji, GError **error)
{
  GhStoreReactions *self = data;
  if (self->closed) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Reaction store closed");
    return FALSE;
  }
  sqlite3 *db = gh_store_get_db(self->store);
  if (!db) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Store unavailable");
    return FALSE;
  }
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(db,
    "DELETE FROM reactions WHERE target_msg_id = ? AND sender_pubkey = ? AND emoji = ?",
    -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "prepare: %s", sqlite3_errmsg(db));
    return FALSE;
  }
  sqlite3_bind_text(stmt, 1, target_rumor_id, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, sender_pubkey, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 3, emoji, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "delete: %s", sqlite3_errmsg(db));
    return FALSE;
  }
  return TRUE;
}

static gboolean try_worker_reload(GhStoreReactions *, GhReactionStore *, const gchar *,
                                  const gchar *, gboolean);

static gboolean
delegate_reload(gpointer data, GhReactionStore *model, GError **error)
{
  return try_worker_reload(data, model, NULL, NULL, TRUE) ||
         gh_store_reactions_attach(data, model, error);
}

static const GhReactionDelegate store_delegate = {
  .admit = delegate_admit,
  .remove = delegate_remove,
  .remove_by_sender = delegate_remove_by_sender,
  .delete_event = delegate_delete_event,
  .reload = delegate_reload,
};

static GPtrArray *
read_pending_reactions(GhStore *store, const gchar *room_id, const gchar *target_id, GError **error)
{
  sqlite3 *db = gh_store_get_db(store);
  if (!gh_store_prune_deferred(store, error))
    return NULL;
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT p.target_msg_id, p.reaction_msg_id, p.sender_pubkey, p.emoji, "
    "p.created_at, p.room_id FROM pending_reactions p "
    "JOIN conversations c ON " CONVERSATION_ROOM_SQL " = p.room_id "
    "JOIN messages m ON m.conversation_id = c.id AND m.backend_msg_id = p.target_msg_id "
    "WHERE (?1 IS NULL OR p.room_id = ?1) AND (?2 IS NULL OR p.target_msg_id = ?2) "
    "ORDER BY p.created_at, p.reaction_msg_id", -1, &stmt, NULL);
  if (!sql_error(db, rc, "prepare pending reconciliation", error))
    return NULL;
  sqlite3_bind_text(stmt, 1, room_id, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, target_id, -1, SQLITE_TRANSIENT);
  g_autoptr(GPtrArray) ready = g_ptr_array_new_with_free_func(g_object_unref);
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    const gchar *target = (const gchar *)sqlite3_column_text(stmt, 0);
    const gchar *rid = (const gchar *)sqlite3_column_text(stmt, 1);
    const gchar *sender = (const gchar *)sqlite3_column_text(stmt, 2);
    const gchar *emoji = (const gchar *)sqlite3_column_text(stmt, 3);
    const gchar *room = (const gchar *)sqlite3_column_text(stmt, 5);
    GhReaction *reaction = gh_reaction_new(target, rid, sender, emoji,
                                           sqlite3_column_int64(stmt, 4), room);
    if (reaction)
      g_ptr_array_add(ready, reaction);
  }
  sqlite3_finalize(stmt);
  if (!sql_error(db, rc, "read pending reactions", error))
    return NULL;
  return g_steal_pointer(&ready);
}

gboolean
gh_store_reactions_reconcile(GhStoreReactions *self, GhReactionStore *model,
                             const gchar *room_id, const gchar *target_id, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_REACTIONS(self), FALSE);
  g_return_val_if_fail(GH_IS_REACTION_STORE(model), FALSE);
  if (self->closed) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Reaction store closed");
    return FALSE;
  }
  if (try_worker_reload(self, model, room_id, target_id, FALSE))
    return TRUE;
  g_autoptr(GPtrArray) ready = read_pending_reactions(self->store, room_id, target_id, error);
  if (!ready)
    return FALSE;
  for (guint i = 0; i < ready->len; i++) {
    g_autoptr(GError) admit_error = NULL;
    gh_reaction_store_admit(model, g_ptr_array_index(ready, i), &admit_error);
    if (admit_error) {
      g_propagate_error(error, g_steal_pointer(&admit_error));
      return FALSE;
    }
  }
  return TRUE;
}

/* ---- Restore --------------------------------------------------------------- */

static GPtrArray *
read_saved_reactions(GhStore *store, const gchar *account, GError **error)
{
  sqlite3 *db = gh_store_get_db(store);
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(db,
    "SELECT r.target_msg_id, r.reaction_msg_id, r.sender_pubkey, r.emoji, "
    "r.created_at, r.room_id FROM reactions r "
    "JOIN conversations c ON c.id = r.conversation_id "
    "JOIN messages m ON m.conversation_id = c.id AND m.backend_msg_id = r.target_msg_id "
    "WHERE " CONVERSATION_ROOM_SQL " = r.room_id AND m.social_hidden=0 "
    "AND (r.sender_pubkey=?1 OR NOT EXISTS (SELECT 1 FROM social_mutes s "
    "WHERE s.tag_name='p' AND s.value=r.sender_pubkey)) "
    "ORDER BY r.created_at ASC, r.reaction_msg_id ASC",
    -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "prepare: %s", sqlite3_errmsg(db));
    return NULL;
  }

  g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func(g_object_unref);
  sqlite3_bind_text(stmt, 1, account, -1, SQLITE_STATIC);
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    const gchar *target_msg_id = (const gchar *)sqlite3_column_text(stmt, 0);
    const gchar *reaction_msg_id = (const gchar *)sqlite3_column_text(stmt, 1);
    const gchar *sender_pubkey = (const gchar *)sqlite3_column_text(stmt, 2);
    const gchar *emoji = (const gchar *)sqlite3_column_text(stmt, 3);
    gint64 created_at = sqlite3_column_int64(stmt, 4);
    const gchar *room_id = (const gchar *)sqlite3_column_text(stmt, 5);

    if (!target_msg_id || !reaction_msg_id || !sender_pubkey || !emoji || !room_id)
      continue;

    GhReaction *reaction = gh_reaction_new(target_msg_id, reaction_msg_id, sender_pubkey,
                                           emoji, created_at, room_id);
    if (reaction)
      g_ptr_array_add(rows, reaction);
  }
  sqlite3_finalize(stmt);
  if (!sql_error(db, rc, "read stored reactions", error))
    return NULL;
  return g_steal_pointer(&rows);
}

typedef struct {
  GhStoreReactions *adapter;
  GhReactionStore *model;
  gboolean restore;
  gchar *room, *target;
  GPtrArray *visible;
} ReactionReload;

static gboolean
read_reaction_reload(GhStore *store, gpointer data, GError **error)
{
  ReactionReload *reload = data;
  g_autoptr(GPtrArray) pending = read_pending_reactions(store, reload->room, reload->target, error);
  if (!pending)
    return FALSE;
  reload->visible = g_ptr_array_new_with_free_func(g_object_unref);
  for (guint i = 0; i < pending->len; i++) {
    GhReaction *reaction = pending->pdata[i];
    gboolean show = FALSE;
    if (!gh_store_reactions_write_wrap(store, reaction, NULL, &show, error))
      return FALSE;
    if (show && !reload->restore)
      g_ptr_array_add(reload->visible, g_object_ref(reaction));
  }
  if (reload->restore) {
    g_ptr_array_unref(reload->visible);
    reload->visible = read_saved_reactions(store, gh_store_get_account_pubkey(store), error);
  }
  return reload->visible != NULL;
}

static gboolean
check_reaction_reload(GhStore *store, gpointer data, GError **error)
{
  ReactionReload *reload = data;
  if (reload->restore) {
    g_clear_pointer(&reload->visible, g_ptr_array_unref);
    reload->visible = read_saved_reactions(store, gh_store_get_account_pubkey(store), error);
    return reload->visible != NULL;
  }
  for (guint i = reload->visible->len; i > 0; i--) {
    GhReaction *reaction = reload->visible->pdata[i - 1];
    g_autoptr(GError) local = NULL;
    if (!gh_store_reactions_publishable(store, reaction, &local)) {
      if (local) {
        g_propagate_error(error, g_steal_pointer(&local));
        return FALSE;
      }
      g_ptr_array_remove_index(reload->visible, i - 1);
    }
  }
  return TRUE;
}

static void
reaction_reload_done(gpointer data, const GError *error)
{
  ReactionReload *reload = data;
  if (reload->adapter->closed || !gh_reaction_store_is_bound_to(reload->model, reload->adapter))
    return;
  if (error) {
    if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      g_warning("Could not reload reactions: %s", error->message);
    return;
  }
  if (reload->restore)
    gh_reaction_store_clear_projection(reload->model);
  for (guint i = 0; i < reload->visible->len && !reload->adapter->closed &&
       gh_reaction_store_is_bound_to(reload->model, reload->adapter); i++)
    gh_reaction_store_publish_committed(reload->model, reload->visible->pdata[i]);
}

static void
reaction_reload_free(gpointer data)
{
  ReactionReload *reload = data;
  g_object_unref(reload->adapter);
  g_object_unref(reload->model);
  g_free(reload->room);
  g_free(reload->target);
  g_clear_pointer(&reload->visible, g_ptr_array_unref);
  g_free(reload);
}

static gboolean
try_worker_reload(GhStoreReactions *self, GhReactionStore *model, const gchar *room_id,
                  const gchar *target, gboolean restore)
{
  if (self->closed || !gh_store_has_worker(self->store))
    return FALSE;
  ReactionReload *reload = g_new0(ReactionReload, 1);
  reload->adapter = g_object_ref(self);
  reload->model = g_object_ref(model);
  reload->room = g_strdup(room_id);
  reload->target = g_strdup(target);
  reload->restore = restore;
  gh_store_submit_checked(self->store, read_reaction_reload, check_reaction_reload,
                           reaction_reload_done, reload, reaction_reload_free);
  return TRUE;
}

gboolean
gh_store_reactions_attach(GhStoreReactions *self, GhReactionStore *model, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_REACTIONS(self), FALSE);
  g_return_val_if_fail(GH_IS_REACTION_STORE(model), FALSE);

  const gchar *account = gh_store_get_account_pubkey(self->store);
  if (!account) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED, "No account");
    return FALSE;
  }

  gh_reaction_store_set_account(model, account, &store_delegate, self, NULL);
  gh_reaction_store_clear_projection(model);

  g_autoptr(GPtrArray) rows = read_saved_reactions(self->store, account, error);
  if (!rows)
    return FALSE;
  for (guint i = 0; i < rows->len; i++)
    gh_reaction_store_publish_committed(model, rows->pdata[i]);
  return gh_store_reactions_reconcile(self, model, NULL, NULL, error);
}

void
gh_store_reactions_close(GhStoreReactions *self)
{
  g_return_if_fail(GH_IS_STORE_REACTIONS(self));
  self->closed = TRUE;
}
