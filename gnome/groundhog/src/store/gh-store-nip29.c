#include "gh-store-nip29.h"
#include "gh-buzz-edit.h"
#include "gh-buzz-forum.h"
#include "gh-buzz-wire.h"

#include "gh-conversation-private.h"

#include <string.h>

#include <sqlite3.h>

/* The service's group record: four relay-signed snapshots (a 39002 of a big
 * group is the largest part), the timeline ring and a little state. */
#define MAX_STATE_JSON (8 * 1024 * 1024)
#define MAX_PAGE 1000

struct _GhStoreNip29 {
  GObject parent_instance;
  GhStore *store;  /* borrowed; NULL once closed */
  gchar *account;
  GhStoreNip29WorkflowPinLookup workflow_pin_lookup;
  gpointer workflow_pin_data;
  GWeakRef model;  /* the GhConversationStore it is the NIP-29 delegate of */
};

G_DEFINE_FINAL_TYPE(GhStoreNip29, gh_store_nip29, G_TYPE_OBJECT)

/* ---- Statements -------------------------------------------------------------- */

/* As in gh-store-conversations.c: nothing runs as if a transaction SQLite
 * abandoned (disk full, I/O error) were still open. */
static sqlite3_stmt *
prepare(GhStore *store, const char *sql, GError **error)
{
  struct sqlite3 *db = gh_store_get_db(store);
  if (gh_store_get_transaction_depth(store) > 0 && sqlite3_get_autocommit(db)) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_FAILED,
                        "The store transaction was rolled back by an earlier error");
    return NULL;
  }
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
  if (rc == SQLITE_OK)
    return stmt;
  sqlite3_finalize(stmt);
  gh_store_set_sqlite_error(store, rc, "Preparing a group statement", error);
  return NULL;
}

#define BIND(expr)                                                              \
  G_STMT_START {                                                                \
    int bind_rc_ = (expr);                                                      \
    if (bind_rc_ != SQLITE_OK) {                                                \
      gh_store_set_sqlite_error(store, bind_rc_, "Binding a group value", error); \
      goto fail;                                                                \
    }                                                                           \
  } G_STMT_END

static int
bind_text(sqlite3_stmt *stmt, int index, const gchar *text)
{
  if (!text)
    return sqlite3_bind_null(stmt, index);
  return sqlite3_bind_text(stmt, index, text, -1, SQLITE_STATIC);
}

static gboolean
step_row(GhStore *store, sqlite3_stmt *stmt, gboolean *has_row, const gchar *what,
         GError **error)
{
  int rc = sqlite3_step(stmt);
  *has_row = rc == SQLITE_ROW;
  if (rc == SQLITE_ROW || rc == SQLITE_DONE)
    return TRUE;
  return gh_store_set_sqlite_error(store, rc, what, error);
}

static gboolean
step_done(GhStore *store, sqlite3_stmt *stmt, const gchar *what, GError **error)
{
  int rc = sqlite3_step(stmt);
  if (rc == SQLITE_DONE)
    return TRUE;
  if (rc == SQLITE_ROW) {
    g_set_error(error, GH_STORE_ERROR, GH_STORE_ERROR_FAILED, "%s: unexpected row", what);
    return FALSE;
  }
  return gh_store_set_sqlite_error(store, rc, what, error);
}

static gchar *
column_text(sqlite3_stmt *stmt, int column)
{
  const unsigned char *text = sqlite3_column_text(stmt, column);
  return text ? g_strdup((const gchar *)text) : NULL;
}

void
gh_store_nip29_buzz_message_free(GhStoreNip29BuzzMessage *m)
{
  g_free(m->event_id);
  g_free(m->raw_json);
  g_free(m->body);
  g_free(m->thread_parent);
  g_free(m);
}

static GhStoreNip29BuzzMessage *
buzz_message_row(sqlite3_stmt *stmt)
{
  GhStoreNip29BuzzMessage *m = g_new0(GhStoreNip29BuzzMessage, 1);
  m->event_id = column_text(stmt, 0);
  m->raw_json = column_text(stmt, 1);
  m->body = column_text(stmt, 2);
  m->thread_parent = column_text(stmt, 3);
  m->created_at = sqlite3_column_int64(stmt, 4);
  m->expires_at = sqlite3_column_int64(stmt, 5);
  m->seq = sqlite3_column_int64(stmt, 6);
  m->hidden = sqlite3_column_int(stmt, 7);
  return m;
}

#define BUZZ_MESSAGES "SELECT m.backend_msg_id,m.raw_json,m.body,m.buzz_thread_parent," \
  "m.created_at,m.expires_at,m.seq,m.social_hidden FROM messages m " \
  "WHERE m.conversation_id=?1 AND EXISTS(SELECT 1 FROM nip29_groups g " \
  "JOIN buzz_workspaces w USING(relay_url) WHERE g.conversation_id=?1) "

GhStoreNip29BuzzMessage *
gh_store_nip29_get_buzz_message(GhStore *store, gint64 room, const gchar *id, GError **error)
{
  sqlite3_stmt *stmt = prepare(store, BUZZ_MESSAGES "AND m.backend_msg_id=?2", error);
  GhStoreNip29BuzzMessage *message = NULL;
  if (!stmt)
    return NULL;
  BIND(sqlite3_bind_int64(stmt, 1, room));
  BIND(bind_text(stmt, 2, id));
  gboolean row;
  if (step_row(store, stmt, &row, "Restoring a Buzz message", error) && row)
    message = buzz_message_row(stmt);
fail:
  sqlite3_finalize(stmt);
  return message;
}

/* The root is not a stored column. Inspect only this room's signed envelopes
 * to recover explicit root links whose immediate parent may be unavailable. */
GPtrArray *
gh_store_nip29_list_buzz_root_links(GhStore *store, gint64 room, const gchar *root,
                                   guint limit, GError **error)
{
  if (!root || !*root || limit == 0 || limit > MAX_PAGE)
    return NULL;
  g_autoptr(GPtrArray) messages = g_ptr_array_new_with_free_func((GDestroyNotify)gh_store_nip29_buzz_message_free);
  sqlite3_stmt *stmt = prepare(store, BUZZ_MESSAGES
    "AND m.social_hidden=0 "
    "AND instr(lower(m.raw_json), ?2)>0 AND EXISTS ("
    "SELECT 1 FROM json_each(m.raw_json, '$.tags') t "
    "WHERE json_extract(t.value, '$[0]')='e' "
    "AND lower(json_extract(t.value, '$[1]'))=?2 "
    "AND (lower(json_extract(t.value, '$[3]'))='root' OR "
    "(m.buzz_thread_parent IS NULL AND lower(json_extract(t.value, '$[3]'))='reply'))) "
    "ORDER BY m.backend_msg_id LIMIT ?3", error);
  if (!stmt)
    return NULL;
  BIND(sqlite3_bind_int64(stmt, 1, room));
  BIND(bind_text(stmt, 2, root));
  BIND(sqlite3_bind_int(stmt, 3, limit));
  for (;;) {
    gboolean row;
    if (!step_row(store, stmt, &row, "Listing Buzz root links", error))
      goto fail;
    if (!row) {
      sqlite3_finalize(stmt);
      return g_steal_pointer(&messages);
    }
    g_ptr_array_add(messages, buzz_message_row(stmt));
  }
fail:
  sqlite3_finalize(stmt);
  return NULL;
}

GPtrArray *
gh_store_nip29_list_buzz_children(GhStore *store, gint64 room, const gchar *parent,
                                const gchar *after, guint limit, gboolean *more, GError **error)
{
  if (more)
    *more = FALSE;
  if (!parent || !*parent || limit == 0 || limit > MAX_PAGE) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID, "Invalid Buzz ancestry query");
    return NULL;
  }
  g_autoptr(GPtrArray) messages = g_ptr_array_new_with_free_func((GDestroyNotify) gh_store_nip29_buzz_message_free);
  sqlite3_stmt *stmt = prepare(store, BUZZ_MESSAGES
    "AND m.buzz_thread_parent=?2 AND m.backend_msg_id>?3 ORDER BY m.backend_msg_id LIMIT ?4", error);
  if (!stmt)
    return NULL;
  BIND(sqlite3_bind_int64(stmt, 1, room));
  BIND(bind_text(stmt, 2, parent));
  BIND(bind_text(stmt, 3, after ? after : ""));
  BIND(sqlite3_bind_int(stmt, 4, limit + 1));
  for (;;) {
    gboolean row;
    if (!step_row(store, stmt, &row, "Listing Buzz thread children", error))
      goto fail;
    if (!row || messages->len == limit) {
      if (more)
        *more = row;
      sqlite3_finalize(stmt);
      return g_steal_pointer(&messages);
    }
    g_ptr_array_add(messages, buzz_message_row(stmt));
  }
fail:
  sqlite3_finalize(stmt);
  return NULL;
}

static gboolean
invalid(GError **error, const gchar *message)
{
  g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID, message);
  return FALSE;
}

static gboolean
lower_hex(const gchar *s, gsize length)
{
  if (!s || strlen(s) != length)
    return FALSE;
  for (gsize i = 0; i < length; i++)
    if (!g_ascii_isdigit(s[i]) && (s[i] < 'a' || s[i] > 'f'))
      return FALSE;
  return TRUE;
}

static gboolean lookup_room(GhStore *store, const gchar *room_id, gboolean *found, gint64 *id,
                            GError **error);
static gboolean update_read_state(GhStore *store, gint64 conversation_id, GhStoreReadMove move,
                                  gint64 row, gint64 read_seq, gint64 *out_unread,
                                  GError **error);

/* ---- Groups ------------------------------------------------------------------- */

void
gh_store_nip29_group_free(GhStoreNip29Group *group)
{
  if (!group)
    return;
  g_free(group->relay_url);
  g_free(group->group_id);
  g_free(group->relay_pubkey);
  g_free(group->state_json);
  g_free(group->title);
  g_free(group);
}

static gboolean
check_group(const gchar *relay_url, const gchar *group_id, const gchar *relay_pubkey,
            const gchar *state_json, const gchar *title, GError **error)
{
  g_autofree gchar *room = relay_url && group_id ? gh_message_nip29_room_id(relay_url, group_id)
                                                 : NULL;
  if (!room || !gh_message_nip29_room_split(room, NULL, NULL) ||
      strlen(room) > GH_STORE_MAX_BACKEND_KEY)
    return invalid(error, "A normalized relay URL and a NIP-29 group id are required");
  if (!relay_pubkey || (*relay_pubkey && !lower_hex(relay_pubkey, 64)))
    return invalid(error, "The relay key must be 64 lowercase hex or empty");
  if (state_json && (strnlen(state_json, MAX_STATE_JSON + 1) > MAX_STATE_JSON ||
                     !g_utf8_validate(state_json, -1, NULL)))
    return invalid(error, "The group record is too large or not UTF-8");
  if (title && (strnlen(title, GH_STORE_MAX_TITLE + 1) > GH_STORE_MAX_TITLE ||
                !g_utf8_validate(title, -1, NULL)))
    return invalid(error, "The group name is too long or not UTF-8");
  return TRUE;
}

static gboolean
save_group(GhStore *store, const gchar *relay_url, const gchar *group_id,
           const gchar *relay_pubkey, const gchar *state_json, const gchar *title,
           gboolean preserve_history, gint64 *out_conversation_id, GError **error)
{
  g_return_val_if_fail(store != NULL, FALSE);
  if (!check_group(relay_url, group_id, relay_pubkey, state_json, title, error))
    return FALSE;
  g_autofree gchar *key = gh_message_nip29_room_id(relay_url, group_id);
  gint64 id = 0;
  sqlite3_stmt *stmt = NULL;
  if (!gh_store_begin(store, error))
    return FALSE;
  if (!gh_store_ensure_conversation(store, GH_STORE_BACKEND_NIP29, key,
                                    GH_STORE_REQUEST_ACCEPTED, &id, error))
    goto fail;
  if (title) {
    stmt = prepare(store, "UPDATE conversations SET title = ?1 WHERE id = ?2", error);
    if (!stmt)
      goto fail;
    BIND(bind_text(stmt, 1, *title ? title : NULL));
    BIND(sqlite3_bind_int64(stmt, 2, id));
    if (!step_done(store, stmt, "Naming a group", error))
      goto fail;
    g_clear_pointer(&stmt, sqlite3_finalize);
  }
  stmt = prepare(store,
    "INSERT INTO nip29_groups (conversation_id, relay_url, group_id, relay_pubkey, "
    "snapshot_json) VALUES (?1, ?2, ?3, ?4, ?5) ON CONFLICT (conversation_id) DO UPDATE SET "
    "relay_url = excluded.relay_url, group_id = excluded.group_id, "
    "relay_pubkey = excluded.relay_pubkey, snapshot_json = CASE "
    "WHEN ?6 AND json_valid(nip29_groups.snapshot_json) THEN json_set(excluded.snapshot_json, "
    "'$.oldest_until', COALESCE(json_extract(nip29_groups.snapshot_json, '$.oldest_until'), 0), "
    "'$.history_state', CASE WHEN json_extract(excluded.snapshot_json, '$.history_state') = 'complete' "
    "THEN 'complete' ELSE COALESCE(json_extract(nip29_groups.snapshot_json, '$.history_state'), "
    "'incomplete') END) ELSE excluded.snapshot_json END", error);
  if (!stmt)
    goto fail;
  BIND(sqlite3_bind_int64(stmt, 1, id));
  BIND(bind_text(stmt, 2, relay_url));
  BIND(bind_text(stmt, 3, group_id));
  BIND(bind_text(stmt, 4, relay_pubkey));
  BIND(bind_text(stmt, 5, state_json));
  BIND(sqlite3_bind_int(stmt, 6, preserve_history));
  if (!step_done(store, stmt, "Saving a group", error))
    goto fail;
  g_clear_pointer(&stmt, sqlite3_finalize);
  if (!gh_store_commit(store, error))
    return FALSE;
  if (out_conversation_id)
    *out_conversation_id = id;
  return TRUE;
fail:
  sqlite3_finalize(stmt);
  gh_store_rollback(store);
  return FALSE;
}

gboolean
gh_store_nip29_save_group(GhStore *store, const gchar *relay_url, const gchar *group_id,
                          const gchar *relay_pubkey, const gchar *state_json,
                          const gchar *title, gint64 *out_conversation_id, GError **error)
{
  return save_group(store, relay_url, group_id, relay_pubkey, state_json, title, FALSE,
                    out_conversation_id, error);
}

gboolean
gh_store_nip29_save_room_snapshot(GhStore *store, const gchar *relay_url, const gchar *group_id,
                                  const gchar *relay_pubkey, const gchar *state_json,
                                  const gchar *title, gint64 *out_conversation_id, GError **error)
{
  return save_group(store, relay_url, group_id, relay_pubkey, state_json, title, TRUE,
                    out_conversation_id, error);
}

gboolean
gh_store_nip29_save_history_position(GhStore *store, gint64 conversation_id,
                                     gint64 until, const gchar *state, GError **error)
{
  /* A page owns only its position, not the room's concurrently changing snapshot. */
  sqlite3_stmt *stmt = prepare(store,
    "UPDATE nip29_groups SET snapshot_json = json_set(snapshot_json, "
    "'$.oldest_until', CASE WHEN ?2 <= 0 THEN COALESCE(json_extract(snapshot_json, '$.oldest_until'), 0) "
    "WHEN COALESCE(json_extract(snapshot_json, '$.oldest_until'), 0) = 0 THEN ?2 "
    "ELSE min(?2, json_extract(snapshot_json, '$.oldest_until')) END, "
    "'$.history_state', CASE WHEN json_extract(snapshot_json, '$.history_state') = 'complete' "
    "THEN 'complete' ELSE ?3 END) WHERE conversation_id = ?1", error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
  BIND(sqlite3_bind_int64(stmt, 2, until));
  BIND(bind_text(stmt, 3, state));
  if (!step_done(store, stmt, "Saving a group history position", error))
    goto fail;
  sqlite3_finalize(stmt);
  if (sqlite3_changes(gh_store_get_db(store)) > 0)
    return TRUE;
  g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND, "No such group");
  return FALSE;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

GPtrArray *
gh_store_nip29_list_groups(GhStore *store, GError **error)
{
  g_return_val_if_fail(store != NULL, NULL);
  sqlite3_stmt *stmt = prepare(store,
    "SELECT g.conversation_id, g.relay_url, g.group_id, g.relay_pubkey, g.snapshot_json, "
    "c.title FROM nip29_groups g JOIN conversations c ON c.id = g.conversation_id "
    "ORDER BY g.conversation_id", error);
  if (!stmt)
    return NULL;
  g_autoptr(GPtrArray) groups =
    g_ptr_array_new_with_free_func((GDestroyNotify)gh_store_nip29_group_free);
  while (TRUE) {
    gboolean has_row = FALSE;
    if (!step_row(store, stmt, &has_row, "Listing groups", error)) {
      sqlite3_finalize(stmt);
      return NULL;
    }
    if (!has_row)
      break;
    GhStoreNip29Group *group = g_new0(GhStoreNip29Group, 1);
    group->conversation_id = sqlite3_column_int64(stmt, 0);
    group->relay_url = column_text(stmt, 1);
    group->group_id = column_text(stmt, 2);
    group->relay_pubkey = column_text(stmt, 3);
    group->state_json = column_text(stmt, 4);
    group->title = column_text(stmt, 5);
    g_ptr_array_add(groups, group);
  }
  sqlite3_finalize(stmt);
  return g_steal_pointer(&groups);
}

gboolean
gh_store_nip29_delete_group(GhStore *store, gint64 conversation_id, GError **error)
{
  g_return_val_if_fail(store != NULL, FALSE);
  sqlite3_stmt *stmt = prepare(store, "DELETE FROM nip29_groups WHERE conversation_id = ?1",
                               error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
  if (!step_done(store, stmt, "Deleting a group", error))
    goto fail;
  sqlite3_finalize(stmt);
  if (sqlite3_changes(gh_store_get_db(store)) == 0) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND, "No such group");
    return FALSE;
  }
  return TRUE;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

gboolean
gh_store_nip29_get_room(GhStore *store, gint64 conversation_id, gchar **out_relay_url,
                        gchar **out_group_id, GError **error)
{
  g_return_val_if_fail(store != NULL, FALSE);
  gchar *key = NULL;
  gboolean has_row = FALSE;
  sqlite3_stmt *stmt = prepare(store,
    "SELECT backend_key FROM conversations WHERE id = ?1 AND backend = 2", error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
  if (!step_row(store, stmt, &has_row, "Looking up a group", error))
    goto fail;
  key = has_row ? column_text(stmt, 0) : NULL;
  sqlite3_finalize(stmt);
  gboolean found = key && gh_message_nip29_room_split(key, out_relay_url, out_group_id);
  g_free(key);
  if (!found) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND, "No such group");
    return FALSE;
  }
  return TRUE;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

gboolean
gh_store_nip29_enqueue_operation(GhStore *store, gint64 conversation_id, const gchar *op_id,
                                 const gchar *unsigned_json, gint64 *out_outbox_id,
                                 GError **error)
{
  g_return_val_if_fail(store != NULL, FALSE);
  if (!lower_hex(op_id, 32))
    return invalid(error, "The operation id must be 32 lowercase hex");
  if (!unsigned_json || strnlen(unsigned_json, GH_STORE_MAX_EVENT_JSON + 1) >
                          GH_STORE_MAX_EVENT_JSON || !g_utf8_validate(unsigned_json, -1, NULL))
    return invalid(error, "The operation's event is missing, too large or not UTF-8");
  if (gh_store_is_read_only(store)) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_CORRUPT,
                        "The message storage is read-only");
    return FALSE;
  }
  sqlite3_stmt *stmt = NULL;
  gboolean has_row = FALSE;
  gint64 id = 0;
  if (!gh_store_begin(store, error))
    return FALSE;
  /* Idempotent on op_id, as gh_store_enqueue(). */
  stmt = prepare(store, "SELECT id FROM outbox WHERE op_id = ?1", error);
  if (!stmt)
    goto fail;
  BIND(bind_text(stmt, 1, op_id));
  if (!step_row(store, stmt, &has_row, "Looking up an operation", error))
    goto fail;
  if (has_row) {
    id = sqlite3_column_int64(stmt, 0);
    g_clear_pointer(&stmt, sqlite3_finalize);
    gh_store_rollback(store);
    if (out_outbox_id)
      *out_outbox_id = id;
    return TRUE;
  }
  g_clear_pointer(&stmt, sqlite3_finalize);
  stmt = prepare(store, "SELECT backend FROM conversations WHERE id = ?1", error);
  if (!stmt)
    goto fail;
  BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
  if (!step_row(store, stmt, &has_row, "Looking up a group", error))
    goto fail;
  if (!has_row || sqlite3_column_int64(stmt, 0) != GH_STORE_BACKEND_NIP29) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND, "No such group");
    goto fail;
  }
  g_clear_pointer(&stmt, sqlite3_finalize);
  stmt = prepare(store,
    "INSERT INTO outbox (conversation_id, op_id, backend, state, rumor_json, created_at) "
    "VALUES (?1, ?2, ?3, ?4, ?5, ?6)", error);
  if (!stmt)
    goto fail;
  BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
  BIND(bind_text(stmt, 2, op_id));
  BIND(sqlite3_bind_int64(stmt, 3, GH_STORE_BACKEND_NIP29));
  BIND(sqlite3_bind_int64(stmt, 4, GH_STORE_OUTBOX_QUEUED));
  BIND(bind_text(stmt, 5, unsigned_json));
  BIND(sqlite3_bind_int64(stmt, 6, gh_clock_get_unix(gh_store_get_clock(store))));
  if (!step_done(store, stmt, "Queueing a group operation", error))
    goto fail;
  g_clear_pointer(&stmt, sqlite3_finalize);
  id = sqlite3_last_insert_rowid(gh_store_get_db(store));
  if (!gh_store_commit(store, error))
    return FALSE;
  if (out_outbox_id)
    *out_outbox_id = id;
  return TRUE;
fail:
  sqlite3_finalize(stmt);
  gh_store_rollback(store);
  return FALSE;
}

/* ---- Read state ---------------------------------------------------------------- */

static gboolean
check_open(GhStoreNip29 *self, GError **error)
{
  if (self->store)
    return TRUE;
  g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_STATE,
                      "The group store is closed");
  return FALSE;
}

static gboolean
lookup_room(GhStore *store, const gchar *room_id, gboolean *found, gint64 *id, GError **error)
{
  *found = FALSE;
  *id = 0;
  sqlite3_stmt *stmt = prepare(store,
    "SELECT id FROM conversations WHERE backend = 2 AND backend_key = ?1", error);
  if (!stmt)
    return FALSE;
  BIND(bind_text(stmt, 1, room_id));
  gboolean ok = step_row(store, stmt, found, "Looking up a group room", error);
  if (ok && *found)
    *id = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

/* The stored row of message_id in the room; 0 when not stored. */
static gboolean
message_row(GhStore *store, gint64 conversation_id, const gchar *message_id, gint64 *row,
            GError **error)
{
  *row = 0;
  sqlite3_stmt *stmt = prepare(store,
    "SELECT id FROM messages WHERE conversation_id = ?1 AND backend_msg_id = ?2", error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
  BIND(bind_text(stmt, 2, message_id));
  gboolean has_row = FALSE;
  gboolean ok = step_row(store, stmt, &has_row, "Looking up a group message", error);
  if (ok && has_row)
    *row = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

/* The group room's read state after a change (gh-store.h GhStoreReadState,
 * shared with NIP-17 rooms): the unread count is recomputed, *out_unread
 * (nullable) receives it. */
static gboolean
update_read_state(GhStore *store, gint64 conversation_id, GhStoreReadMove move, gint64 row,
                  gint64 read_seq, gint64 *out_unread, GError **error)
{
  return gh_store_read_state_update(store, conversation_id, move, row, read_seq, out_unread,
                                    error);
}

gboolean
gh_store_nip29_recount(GhStore *store, gint64 room, GError **error)
{
  return update_read_state(store, room, GH_STORE_READ_RECOUNT, 0, 0, NULL, error);
}

gboolean
gh_store_nip29_delete_message(GhStore *store, const gchar *room_id, const gchar *event_id,
                              GError **error)
{
  g_return_val_if_fail(store != NULL, FALSE);
  if (!lower_hex(event_id, 64))
    return invalid(error, "A group event id is 64 lowercase hex");
  gboolean found = FALSE;
  gint64 conversation_id = 0;
  sqlite3_stmt *stmt = NULL;
  if (!gh_store_begin(store, error))
    return FALSE;
  if (!lookup_room(store, room_id, &found, &conversation_id, error))
    goto fail;
  if (!found) {
    gh_store_rollback(store);
    return TRUE;
  }
  stmt = prepare(store,
    "DELETE FROM messages WHERE conversation_id = ?1 AND backend_msg_id = ?2", error);
  if (!stmt)
    goto fail;
  BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
  BIND(bind_text(stmt, 2, event_id));
  if (!step_done(store, stmt, "Deleting a group message", error))
    goto fail;
  g_clear_pointer(&stmt, sqlite3_finalize);
  if (!update_read_state(store, conversation_id, GH_STORE_READ_RECOUNT, 0, 0, NULL, error))
    goto fail;
  return gh_store_commit(store, error);
fail:
  sqlite3_finalize(stmt);
  gh_store_rollback(store);
  return FALSE;
}

/* ---- The delegate ----------------------------------------------------------------- */

static gboolean
delegate_has_wrap(gpointer data, const gchar *wrap_id)
{
  (void)data;
  (void)wrap_id;
  return FALSE; /* group events have no wraps */
}

static gboolean
delegate_has_rumor(gpointer data, const gchar *event_id)
{
  GhStoreNip29 *self = data;
  gboolean seen = FALSE;
  g_autoptr(GError) error = NULL;
  if (!self->store || !event_id)
    return FALSE;
  if (gh_store_seen_contains(self->store, GH_STORE_SEEN_NIP29_EVENT, event_id, &seen, &error))
    return seen;
  if (!g_error_matches(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID))
    g_warning("Groundhog could not read the group seen set: %s", error->message);
  return FALSE;
}

/* An outbox template has no signature. Upgrade only that local placeholder
 * when a verified event with the same room and id is actually received. */
static gboolean
confirm_buzz_echo(GhStore *store, gint64 row, const GhStoreMessage *message, GError **error)
{
  sqlite3_stmt *stmt = prepare(store,
    "UPDATE messages SET raw_json=?2 WHERE id=?1 AND COALESCE(json_extract(raw_json,'$.sig'),'')=''", error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, row));
  BIND(bind_text(stmt, 2, message->raw_json));
  gboolean ok = step_done(store, stmt, "Confirming a Buzz echo", error);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

/* Thread history is inserted outside arrival order. This sentinel, set only
 * on a new row in the same transaction, survives future recounts and restore
 * without moving either read frontier or changing any existing sequence. */
static gboolean
mark_thread_history(GhStore *store, gint64 row, GError **error)
{
  sqlite3_stmt *stmt = prepare(store, "UPDATE messages SET seq=-1 WHERE id=?1", error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, row));
  gboolean ok = step_done(store, stmt, "Listing a historical thread message", error);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

/* T-admit of one group event (see the header). */
static gboolean
persist_admission(GhStore *store, GhMessage *message, const gchar *wrap_id,
                  GhMessageDisposition disposition, const GhMessagePolicyClassifier *classifier,
                  GhConversationCommit *commit, GError **error)
{
  /* The event is its own carrier: wrap_id only tells a relay's delivery
   * from the local echo. */
  if (!gh_message_is_nip29(message) ||
      g_strcmp0(gh_message_get_account(message), gh_store_get_account_pubkey(store)) != 0)
    return invalid(error, "Not a group message of this account");
  const gboolean own = gh_message_is_self(message);
  const gchar *room_id = gh_message_get_room_id(message);
  GhStoreAdmitResult result = GH_STORE_ADMIT_DUPLICATE;
  gint64 row = 0, conversation_id = 0;
  gboolean found = FALSE;
  if (!gh_store_begin(store, error))
    return FALSE;
  if (gh_message_is_buzz(message) && gh_message_is_signed(message)) {
    gboolean deleted = FALSE;
    if (!lookup_room(store, room_id, &found, &conversation_id, error) ||
        (found && !gh_buzz_edit_prepare_original(store, conversation_id, message, &deleted, error)))
      goto fail;
    if (deleted) {
      if (!gh_store_nip29_delete_message(store, room_id, gh_message_get_rumor_id(message), error))
        goto fail;
      commit->hidden = TRUE;
      return gh_store_commit(store, error);
    }
    if (classifier && !gh_message_policy_classifier_classify(classifier, message, &disposition,
                                                              error))
      goto fail;
  }
  GhStoreMessage m = {
    .backend = GH_STORE_BACKEND_NIP29,
    .backend_key = room_id,
    .backend_msg_id = gh_message_get_rumor_id(message),
    .sender_pubkey = gh_message_get_sender(message),
    .kind = gh_message_get_kind(message),
    .created_at = gh_message_get_created_at(message),
    .direction = own ? GH_STORE_DIRECTION_OUT : GH_STORE_DIRECTION_IN,
    .body = gh_message_get_buzz_edit_unavailable(message) ? NULL : gh_message_get_content(message),
    .raw_json = gh_message_get_rumor_json(message),
    .buzz_thread_parent = gh_message_get_buzz_parent(message),
    .reply_to = gh_message_is_buzz(message) ? gh_message_get_reply_to_id(message) : NULL,
    .expires_at = gh_message_get_expires_at(message),
    .unread = !own && !gh_message_is_buzz_history(message) && disposition == GH_MESSAGE_INCLUDE,
    .social_hidden = disposition == GH_MESSAGE_HIDE_RETAIN,
    .drop = disposition == GH_MESSAGE_DROP,
    .request_state = GH_STORE_REQUEST_ACCEPTED,
  };
  if (!gh_store_admit(store, &m, &result, &row, error) ||
      !lookup_room(store, room_id, &found, &conversation_id, error))
    goto fail;
  commit->duplicate = result == GH_STORE_ADMIT_DUPLICATE;
  /* A duplicate may still be stored (the outbox stored the echo first). */
  if (found && result == GH_STORE_ADMIT_DUPLICATE &&
      !message_row(store, conversation_id, m.backend_msg_id, &row, error))
    goto fail;
  if (found && row > 0) {
    if (result == GH_STORE_ADMIT_STORED && gh_message_is_buzz_history(message) &&
        !mark_thread_history(store, row, error))
      goto fail;
    if (commit->duplicate && gh_message_is_buzz(message) && gh_message_is_signed(message)) {
      g_autoptr(GhStoreNip29BuzzMessage) prior =
        gh_store_nip29_get_buzz_message(store, conversation_id, m.backend_msg_id, error);
      if (!prior || (own && !confirm_buzz_echo(store, row, &m, error)))
        goto fail;
      if (!prior->body)
        gh_message_set_buzz_edit_unavailable(message, TRUE);
      else if (gh_message_get_buzz_edit_unavailable(message)) {
        if (!gh_store_buzz_withhold_projection(store, conversation_id, m.backend_msg_id, error))
          goto fail;
      } else if (!gh_store_buzz_project_message(store, conversation_id, m.backend_msg_id, m.body,
                disposition == GH_MESSAGE_DROP, disposition == GH_MESSAGE_HIDE_RETAIN, error))
        goto fail;
    }
    if (!commit->duplicate && gh_message_is_buzz(message) && disposition == GH_MESSAGE_HIDE_RETAIN &&
        !gh_store_buzz_project_message(store, conversation_id, m.backend_msg_id, m.body, FALSE, TRUE, error))
      goto fail;
    /* An own event: its local echo reads what arrived before it; one another
     * device posted (first delivered now) moves the reply boundary. */
    GhStoreReadMove move = (!own || gh_message_is_buzz_history(message)) ? GH_STORE_READ_RECOUNT
                           : !wrap_id ? GH_STORE_READ_LISTED
                           : result == GH_STORE_ADMIT_STORED ? GH_STORE_READ_REPLY
                           : GH_STORE_READ_RECOUNT;
    gint64 seq = 0;
    if (!gh_store_message_seq(store, row, &seq, error) ||
        (disposition == GH_MESSAGE_INCLUDE &&
         !update_read_state(store, conversation_id, move, row, seq, &commit->unread, error)))
      goto fail;
    commit->seq = MAX(seq, 0);
    commit->hidden = disposition != GH_MESSAGE_INCLUDE;
  } else {
    commit->hidden = TRUE; /* seen only: expired, forgotten room, purged */
  }
  return gh_store_commit(store, error);
fail:
  gh_store_rollback(store);
  return FALSE;
}

static gboolean
delegate_admit(gpointer data, GhMessage *message, const gchar *wrap_id,
               GhMessageDisposition disposition, const GhMessagePolicyClassifier *classifier,
               GhConversationCommit *commit, GError **error)
{
  GhStoreNip29 *self = data;
  return check_open(self, error) &&
    persist_admission(self->store, message, wrap_id, disposition, classifier, commit, error);
}

typedef struct {
  GhConversationAdmission *admission;
  GhStoreNip29 *delegate; /* owner context only */
  gboolean check_visible;
} GroupAdmission;

static gboolean
run_admission(GhStore *store, gpointer data, GError **error)
{
  GroupAdmission *job = data;
  GhConversationAdmission *a = job->admission;
  if (g_cancellable_set_error_if_cancelled(a->cancellable, error))
    return FALSE;
  if (gh_message_is_buzz(a->message) &&
      gh_message_get_kind(a->message) == GH_BUZZ_KIND_FORUM_COMMENT) {
    gboolean found = FALSE;
    gint64 conversation_id = 0;
    if (!lookup_room(store, gh_message_get_room_id(a->message), &found, &conversation_id, error))
      return FALSE;
    GhBuzzForumScope scope = { store, conversation_id, gh_message_get_group_id(a->message),
      gh_message_get_group_relay(a->message), gh_message_get_account(a->message),
      gh_clock_get_unix(gh_store_get_clock(store)) };
    GhBuzzForumBinding binding = found ? gh_buzz_forum_comment_binding(&scope, a->message, error)
                                      : FORUM_INVALID;
    if (binding != FORUM_BOUND) {
      if (binding != FORUM_STORE_ERROR)
        g_set_error_literal(error, GH_BUZZ_FORUM_ERROR, binding, "Unbound Workspace forum comment");
      return FALSE;
    }
  }
  gboolean ok = persist_admission(store, a->message, a->wrap_id, a->disposition, a->classifier,
                           &a->commit, error);
  job->check_visible = ok && !a->commit.hidden;
  return ok;
}

static gboolean
check_admission(GhStore *store, gpointer data, GError **error)
{
  GroupAdmission *job = data;
  GhConversationAdmission *a = job->admission;
  return !job->check_visible ||
    gh_store_revalidate_admission(store, GH_STORE_BACKEND_NIP29,
      gh_message_get_room_id(a->message), gh_message_get_rumor_id(a->message),
      a->commit.seq, &a->commit.hidden, &a->commit.unread, error);
}

static void
finish_admission(gpointer data, const GError *error)
{
  GroupAdmission *job = data;
  g_autoptr(GError) closed = NULL;
  if (!error)
    check_open(job->delegate, &closed);
  gh_conversation_admission_done(job->admission, error ? error : closed);
}

static void
free_admission(gpointer data)
{
  GroupAdmission *job = data;
  gh_conversation_admission_free(job->admission);
  g_object_unref(job->delegate);
  g_free(job);
}

static gboolean
submit_admission(gpointer data, GhConversationAdmission *admission)
{
  GhStoreNip29 *self = data;
  if (!gh_store_has_worker(self->store))
    return FALSE;
  GroupAdmission *job = g_new(GroupAdmission, 1);
  *job = (GroupAdmission){ admission, g_object_ref(self),
    FALSE };
  gh_store_submit_checked(self->store, run_admission, check_admission,
                          finish_admission, job, free_admission);
  return TRUE;
}

static gboolean
delegate_mark_read(gpointer data, GhConversation *conversation, GhMessage *last_read,
                   GError **error)
{
  GhStoreNip29 *self = data;
  if (!check_open(self, error))
    return FALSE;
  GhStore *store = self->store;
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  if (gh_store_try_queue_read_marker(store, GH_STORE_BACKEND_NIP29, room_id,
      gh_message_get_rumor_id(last_read), GH_STORE_READ_LISTED,
      (gint64)MIN(gh_conversation_get_read_seq(conversation), (guint64)G_MAXINT64)))
    return TRUE;
  gboolean found = FALSE;
  gint64 conversation_id = 0, row = 0;
  if (!gh_store_begin(store, error))
    return FALSE;
  if (!lookup_room(store, gh_conversation_get_room_id(conversation), &found, &conversation_id,
                   error))
    goto fail;
  if (!found) {
    gh_store_rollback(store);
    return TRUE; /* a memory-only room */
  }
  if (!message_row(store, conversation_id, gh_message_get_rumor_id(last_read), &row, error) ||
      (row > 0 &&
       !update_read_state(store, conversation_id, GH_STORE_READ_LISTED, row,
                          (gint64)MIN(gh_conversation_get_read_seq(conversation),
                                      (guint64)G_MAXINT64), NULL, error)))
    goto fail;
  return gh_store_commit(store, error);
fail:
  gh_store_rollback(store);
  return FALSE;
}

static gboolean
delegate_reset_latest(gpointer data, GhConversation *conversation, GError **error)
{
  return gh_store_nip29_reset_latest(data, conversation, error);
}

static gboolean
delegate_reload(gpointer data, GhConversationStore *model, GError **error)
{
  return gh_store_nip29_attach(data, model, 0, error);
}

static const GhConversationReloadOps group_reload_ops;

static const GhConversationDelegate group_delegate = {
  .has_wrap = delegate_has_wrap,
  .has_rumor = delegate_has_rumor,
  .admit = delegate_admit,
  .submit_admission = submit_admission,
  .mark_read = delegate_mark_read,
  .reset_latest = delegate_reset_latest,
  .reload = delegate_reload,
  .reload_worker = &group_reload_ops,
};

/* ---- Restore ------------------------------------------------------------------------ */

typedef struct {
  gboolean has;
  gint64 created_at;
  gchar *id;
} Place;

/* Lists a page of a stored group room: its newest messages (conversation
 * NULL) or those before the listed room's floor, as gh-store-conversations.c
 * does for NIP-17 rooms. */
static GhMessage *
restore_message(GhStore *store, const gchar *pin, const gchar *relay_url, gint64 room,
                sqlite3_stmt *stmt,
                int json_column, int managed_column, int seq_column, int kind_column,
                int body_column, GError **error)
{
  const gchar *json = (const gchar *)sqlite3_column_text(stmt, json_column);
  gint kind = sqlite3_column_int(stmt, kind_column);
  gboolean buzz = sqlite3_column_int(stmt, managed_column) && !(kind >= 10 && kind <= 12);
  GhMessage *message = buzz ? gh_message_new_from_managed_buzz_event(gh_store_get_account_pubkey(store), relay_url,
                                                                    json, pin, error)
                           : gh_message_new_from_nip29_event(gh_store_get_account_pubkey(store), relay_url, json, error);
  if (message && buzz) {
    if (sqlite3_column_type(stmt, body_column) == SQLITE_NULL)
      gh_message_set_buzz_edit_unavailable(message, TRUE);
    else if (!gh_buzz_edit_restore(store, room, message, error))
      g_clear_object(&message);
  }
  if (message) {
    gint64 seq = sqlite3_column_int64(stmt, seq_column);
    if (buzz && seq < 0)
      gh_message_mark_buzz_history(message);
    gh_message_set_seq(message, (guint64)MAX(seq, 0));
  }
  return message;
}

#define MANAGED_ROOM_SQL "EXISTS (SELECT 1 FROM nip29_groups g " \
  "JOIN buzz_workspaces w USING(relay_url) WHERE g.conversation_id=?1) "

static gboolean
read_older_rows(GhStore *store, gint64 conversation_id, const gchar *room_id,
                const gchar *relay_url, const gchar *pin, Place *cursor, gboolean latest,
                guint limit, GPtrArray *messages, gboolean *out_more, GError **error)
{
  gint64 now = gh_clock_get_unix(gh_store_get_clock(store));
  sqlite3_stmt *stmt = prepare(store,
    "SELECT created_at, backend_msg_id, raw_json, expires_at, seq, kind, " MANAGED_ROOM_SQL
    ", body FROM messages "
    "WHERE conversation_id = ?1 AND social_hidden = 0 AND (?2 = 0 OR created_at < ?3 OR "
    "(created_at = ?3 AND backend_msg_id < ?4)) "
    "ORDER BY created_at DESC, backend_msg_id DESC LIMIT ?5", error);
  if (!stmt)
    goto fail;
  gboolean more = FALSE;
  do {
    sqlite3_reset(stmt);
    BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
    BIND(sqlite3_bind_int(stmt, 2, cursor->has));
    BIND(sqlite3_bind_int64(stmt, 3, cursor->created_at));
    BIND(bind_text(stmt, 4, cursor->has ? cursor->id : ""));
    BIND(sqlite3_bind_int64(stmt, 5, (gint64)limit + 1));
    guint rows = 0;
    more = FALSE;
    while (TRUE) {
      gboolean has_row = FALSE;
      if (!step_row(store, stmt, &has_row, "Reading stored group messages", error))
        goto fail;
      if (!has_row)
        break;
      if (++rows > limit) {
        more = TRUE;
        break;
      }
      cursor->has = TRUE;
      cursor->created_at = sqlite3_column_int64(stmt, 0);
      g_free(cursor->id);
      cursor->id = column_text(stmt, 1);
      gint64 expires_at = sqlite3_column_int64(stmt, 3);
      if (expires_at > 0 && expires_at <= now)
        continue;
      g_autoptr(GError) bad = NULL;
      GhMessage *message = restore_message(store, pin, relay_url, conversation_id, stmt, 2, 6, 4, 5, 7, &bad);
      if (!message || g_strcmp0(gh_message_get_room_id(message), room_id) != 0) {
        g_warning("Groundhog skipped a stored group message that failed verification: %s",
                  bad ? bad->message : "it belongs to another group");
        g_clear_object(&message);
        continue;
      }
      gh_message_set_expires_at(message, expires_at);
      g_ptr_array_add(messages, message);
    }
  } while (latest && messages->len == 0 && more);
  g_clear_pointer(&stmt, sqlite3_finalize);
  *out_more = more;
  return TRUE;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

typedef struct {
  GhStoreReadState read;
  gchar *title;
  gint64 pinned_rank;
} GroupState;

static void
group_state_clear(GroupState *state)
{
  g_free(state->title);
  gh_store_read_state_clear(&state->read);
}

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(GroupState, group_state_clear)

static gboolean
read_group_state(GhStore *store, gint64 conversation_id, GroupState *state, GError **error)
{
  sqlite3_stmt *stmt = prepare(store, "SELECT title, pinned_rank FROM conversations WHERE id = ?1",
                               error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
  gboolean has_row = FALSE;
  if (!step_row(store, stmt, &has_row, "Reading a group room", error))
    goto fail;
  if (has_row) {
    state->title = column_text(stmt, 0);
    state->pinned_rank = sqlite3_column_type(stmt, 1) == SQLITE_NULL
                           ? 0 : MAX(sqlite3_column_int64(stmt, 1), 1);
  }
  sqlite3_finalize(stmt);
  return gh_store_read_state_load(store, conversation_id, &state->read, error);
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

static void
project_room(GhConversationStore *model, const gchar *room_id, GPtrArray *messages,
             const GroupState *stored, const Place *floor, gboolean more, gboolean replace)
{
  const GhStoreReadState *read = &stored->read;
  GhConversationState state = {
    .accepted = TRUE,
    .has_marker = read->has_marker,
    .marker_created_at = read->marker_created_at,
    .marker_id = read->marker_id,
    .subject = stored->title,
    .unread = (guint)CLAMP(read->unread, 0, (gint64)G_MAXUINT),
    .has_older = more && floor->has,
    .floor_created_at = floor->created_at,
    .floor_id = floor->id,
    .read_seq = (guint64)MAX(read->read_seq, 0),
    .has_reply = read->has_reply,
    .reply_created_at = read->reply_created_at,
    .reply_id = read->reply_id,
    .pinned_rank = stored->pinned_rank,
  };
  if (replace) {
    GhConversation *existing = gh_conversation_store_lookup(model, room_id);
    if (existing)
      gh_conversation_window_clear(existing);
    else if (!messages->len)
      gh_conversation_store_ensure_group(model, room_id, NULL);
  }
  GhConversation *listed = gh_conversation_store_restore(model, room_id, messages, &state);
  if (listed)
    gh_conversation_window_enable(listed);
}

static const gchar *
workflow_pin(GhStoreNip29 *self, const gchar *room_id)
{
  return self->workflow_pin_lookup ? self->workflow_pin_lookup(room_id, self->workflow_pin_data) : NULL;
}

static gboolean
restore_room(GhStoreNip29 *self, GhConversationStore *model, gint64 conversation_id,
             const gchar *room_id, GhConversation *conversation, guint limit,
             gboolean reset, guint *out_listed, GError **error)
{
  g_autofree gchar *relay = NULL;
  *out_listed = 0;
  if (!gh_message_nip29_room_split(room_id, &relay, NULL))
    return TRUE;
  Place cursor = { 0 };
  if (conversation) {
    const gchar *floor_id = NULL;
    if (!gh_conversation_get_floor(conversation, &cursor.created_at, &floor_id))
      return TRUE;
    cursor.has = TRUE;
    cursor.id = g_strdup(floor_id);
  }
  g_autoptr(GPtrArray) messages = g_ptr_array_new_with_free_func(g_object_unref);
  gboolean more = FALSE;
  g_auto(GroupState) stored = { 0 };
  gboolean ok = read_older_rows(self->store, conversation_id, room_id, relay,
                   workflow_pin(self, room_id), &cursor, !conversation,
                   limit, messages, &more, error) &&
                read_group_state(self->store, conversation_id, &stored, error);
  if (ok) {
    project_room(model, room_id, messages, &stored, &cursor, more,
                 reset || (!conversation && messages->len == 0));
    *out_listed = messages->len;
  }
  g_free(cursor.id);
  return ok;
}

static gboolean
list_history_rooms(GhStore *store, GArray *ids, GPtrArray *rooms, GError **error)
{
  sqlite3_stmt *stmt = prepare(store,
    "SELECT id, backend_key FROM conversations c WHERE backend = 2 AND "
    "EXISTS (SELECT 1 FROM messages m WHERE m.conversation_id = c.id) "
    "AND NOT EXISTS (SELECT 1 FROM nip29_groups g JOIN buzz_workspaces w USING(relay_url) "
    "WHERE g.conversation_id = c.id) "
    "ORDER BY last_activity DESC, backend_key", error);
  if (!stmt)
    return FALSE;
  while (TRUE) {
    gboolean has_row = FALSE;
    if (!step_row(store, stmt, &has_row, "Listing group rooms", error)) {
      sqlite3_finalize(stmt);
      return FALSE;
    }
    if (!has_row)
      break;
    gint64 id = sqlite3_column_int64(stmt, 0);
    g_array_append_val(ids, id);
    g_ptr_array_add(rooms, column_text(stmt, 1));
  }
  sqlite3_finalize(stmt);
  return TRUE;
}

typedef struct {
  gchar *room_id;
  Place floor;
  GroupState stored;
  GPtrArray *messages;
  gboolean more;
} GroupReloadPage;

typedef struct {
  GHashTable *listed; /* existing owner-side room identities */
  GPtrArray *pages;
  GHashTable *pins;
  GhStoreNip29 *adapter;
} GroupReload;

static void
group_reload_page_free(gpointer data)
{
  GroupReloadPage *page = data;
  g_free(page->room_id);
  g_free(page->floor.id);
  group_state_clear(&page->stored);
  g_ptr_array_unref(page->messages);
  g_free(page);
}

static gpointer
group_reload_capture(gpointer backend, GhConversationStore *model)
{
  GroupReload *reload = g_new0(GroupReload, 1);
  reload->listed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
  reload->pages = g_ptr_array_new_with_free_func(group_reload_page_free);
  reload->adapter = g_object_ref(backend);
  reload->pins = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  for (guint i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(model)); i++) {
    g_autoptr(GhConversation) room = g_list_model_get_item(G_LIST_MODEL(model), i);
    if (gh_conversation_get_backend(room) != GH_CONVERSATION_BACKEND_NIP29)
      continue;
    const gchar *id = gh_conversation_get_room_id(room);
    const gchar *pin = workflow_pin(backend, id);
    if (pin)
      g_hash_table_insert(reload->pins, g_strdup(id), g_strdup(pin));
    g_hash_table_insert(reload->listed, g_strdup(id), g_steal_pointer(&room));
  }
  return reload;
}

static gboolean
group_reload_read_room(GhStore *store, GroupReload *reload, gint64 id, const gchar *room_id,
                       GError **error)
{
  g_autofree gchar *relay = NULL;
  if (!gh_message_nip29_room_split(room_id, &relay, NULL))
    return invalid(error, "Invalid group room id");
  GroupReloadPage *page = g_new0(GroupReloadPage, 1);
  page->room_id = g_strdup(room_id);
  page->messages = g_ptr_array_new_with_free_func(g_object_unref);
  g_ptr_array_add(reload->pages, page);
  return read_older_rows(store, id, room_id, relay, g_hash_table_lookup(reload->pins, room_id),
                         &page->floor, TRUE, GH_STORE_NIP29_PAGE_SIZE, page->messages, &page->more,
                         error) &&
         read_group_state(store, id, &page->stored, error);
}

static gboolean
group_reload_read(GhStore *store, gpointer data, GError **error)
{
  GroupReload *reload = data;
  g_autoptr(GArray) ids = g_array_new(FALSE, FALSE, sizeof(gint64));
  g_autoptr(GPtrArray) rooms = g_ptr_array_new_with_free_func(g_free);
  if (!list_history_rooms(store, ids, rooms, error))
    return FALSE;
  g_autoptr(GHashTable) captured = g_hash_table_new(g_str_hash, g_str_equal);
  for (guint i = 0; i < rooms->len; i++) {
    const gchar *room = rooms->pdata[i];
    if (!group_reload_read_room(store, reload, g_array_index(ids, gint64, i), room, error))
      return FALSE;
    g_hash_table_add(captured, ((GroupReloadPage *)reload->pages->pdata[reload->pages->len-1])->room_id);
  }
  /* Also clear rooms whose visible history is now empty, and reload only
   * managed Workspace rooms that were already admitted and listed. */
  GHashTableIter iter;
  gpointer key;
  g_hash_table_iter_init(&iter, reload->listed);
  while (g_hash_table_iter_next(&iter, &key, NULL)) {
    if (g_hash_table_contains(captured, key))
      continue;
    gboolean exists = FALSE;
    gint64 id = 0;
    if (!lookup_room(store, key, &exists, &id, error) ||
        (exists && !group_reload_read_room(store, reload, id, key, error)))
      return FALSE;
  }
  return TRUE;
}

static void
group_reload_project(GhConversationStore *model, gpointer data, guint64 binding, GCancellable *cancel)
{
  GroupReload *reload = data;
  for (guint i = 0; i < reload->pages->len &&
       gh_conversation_store_reload_is_current(model, binding, cancel); i++) {
    GroupReloadPage *page = reload->pages->pdata[i];
    if (gh_conversation_store_lookup(model, page->room_id) !=
        g_hash_table_lookup(reload->listed, page->room_id))
      continue; /* the service changed this room's membership while SQL ran */
    project_room(model, page->room_id, page->messages, &page->stored, &page->floor, page->more, TRUE);
  }
}

static void
group_reload_free(gpointer data)
{
  GroupReload *reload = data;
  g_hash_table_unref(reload->listed);
  g_hash_table_unref(reload->pins);
  g_object_unref(reload->adapter);
  g_ptr_array_unref(reload->pages);
  g_free(reload);
}

static gboolean
group_reload_validate(gpointer data)
{
  GroupReload *reload = data;
  GHashTableIter iter;
  gpointer key;
  g_hash_table_iter_init(&iter, reload->listed);
  while (g_hash_table_iter_next(&iter, &key, NULL)) {
    if (g_strcmp0(g_hash_table_lookup(reload->pins, key), workflow_pin(reload->adapter, key)))
      return FALSE;
  }
  return TRUE;
}

static const GhConversationReloadOps group_reload_ops = {
  .capture = group_reload_capture,
  .read = group_reload_read,
  .project = group_reload_project,
  .destroy = group_reload_free,
  .validate = group_reload_validate,
};

gboolean
gh_store_nip29_attach(GhStoreNip29 *self, GhConversationStore *model, guint page_size,
                      GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_NIP29(self), FALSE);
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(model), FALSE);
  if (!check_open(self, error))
    return FALSE;
  GhStore *store = self->store;
  guint limit = page_size ? MIN(page_size, MAX_PAGE) : GH_STORE_NIP29_PAGE_SIZE;
  if (!gh_conversation_store_set_backend_delegate(model, GH_CONVERSATION_BACKEND_NIP29,
                                                  self->account, &group_delegate,
                                                  g_object_ref(self), g_object_unref)) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_STATE,
                        "The conversation list belongs to another account");
    return FALSE;
  }
  g_weak_ref_set(&self->model, model);
  g_autoptr(GArray) ids = g_array_new(FALSE, FALSE, sizeof(gint64));
  g_autoptr(GPtrArray) rooms = g_ptr_array_new_with_free_func(g_free);
  if (!list_history_rooms(store, ids, rooms, error))
    return FALSE;
  for (guint i = 0; i < ids->len; i++) {
    guint listed = 0;
    if (!restore_room(self, model, g_array_index(ids, gint64, i), g_ptr_array_index(rooms, i),
                      NULL, limit, TRUE, &listed, error))
      return FALSE;
  }
  return TRUE;
}

gboolean
gh_store_nip29_load_older(GhStoreNip29 *self, GhConversation *conversation, guint limit,
                          guint *out_loaded, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_NIP29(self), FALSE);
  g_return_val_if_fail(GH_IS_CONVERSATION(conversation), FALSE);
  if (out_loaded)
    *out_loaded = 0;
  if (!check_open(self, error))
    return FALSE;
  if (limit == 0 || limit > MAX_PAGE)
    return invalid(error, "A page holds 1 to 1000 messages");
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  if (!model || gh_conversation_store_lookup(model, room_id) != conversation ||
      gh_conversation_get_backend(conversation) != GH_CONVERSATION_BACKEND_NIP29)
    return invalid(error, "The group room is not listed by the attached model");
  gboolean found = FALSE;
  gint64 id = 0;
  if (!lookup_room(self->store, room_id, &found, &id, error))
    return FALSE;
  if (!found) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND, "No such group room");
    return FALSE;
  }
  guint listed = 0;
  if (!restore_room(self, model, id, room_id, conversation, limit, FALSE, &listed, error))
    return FALSE;
  if (out_loaded)
    *out_loaded = listed;
  return TRUE;
}

static gboolean
read_newer_rows(GhStore *store, gint64 id, const gchar *room_id, const gchar *relay_url,
                const gchar *pin, gint64 at, const gchar *edge_id,
                guint limit, GPtrArray *messages, gboolean *out_more, GError **error)
{
  sqlite3_stmt *stmt = prepare(store,
    "SELECT raw_json, expires_at, seq, kind, " MANAGED_ROOM_SQL
    ", body FROM messages WHERE conversation_id = ?1 AND social_hidden = 0 "
    "AND (created_at > ?2 OR (created_at = ?2 AND backend_msg_id > ?3)) "
    "ORDER BY created_at ASC, backend_msg_id ASC", error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, id));
  BIND(sqlite3_bind_int64(stmt, 2, at));
  BIND(bind_text(stmt, 3, edge_id));
  gboolean more = FALSE;
  gint64 now = gh_clock_get_unix(gh_store_get_clock(store));
  while (TRUE) {
    gboolean has_row = FALSE;
    if (!step_row(store, stmt, &has_row, "Reading newer group messages", error))
      goto fail;
    if (!has_row)
      break;
    if (messages->len == limit) {
      more = TRUE;
      break;
    }
    gint64 expires_at = sqlite3_column_int64(stmt, 1);
    if (expires_at > 0 && expires_at <= now)
      continue;
    g_autoptr(GError) bad = NULL;
    GhMessage *message = restore_message(store, pin, relay_url, id, stmt, 0, 4, 2, 3, 5, &bad);
    if (!message || g_strcmp0(gh_message_get_room_id(message), room_id) != 0) {
      g_warning("Groundhog skipped a stored group message that failed verification: %s",
                bad ? bad->message : "it belongs to another group");
      g_clear_object(&message);
      continue;
    }
    gh_message_set_expires_at(message, expires_at);
    g_ptr_array_add(messages, message);
  }
  sqlite3_finalize(stmt);
  *out_more = more;
  return TRUE;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

gboolean
gh_store_nip29_load_newer(GhStoreNip29 *self, GhConversation *conversation, guint limit,
                          guint *out_loaded, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_NIP29(self), FALSE);
  g_return_val_if_fail(GH_IS_CONVERSATION(conversation), FALSE);
  if (out_loaded)
    *out_loaded = 0;
  if (!check_open(self, error))
    return FALSE;
  if (limit == 0 || limit > MAX_PAGE)
    return invalid(error, "Invalid page size");
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  if (!model || gh_conversation_store_lookup(model, room_id) != conversation ||
      gh_conversation_get_backend(conversation) != GH_CONVERSATION_BACKEND_NIP29)
    return invalid(error, "The group room is not listed by the attached model");
  gint64 at = 0, id = 0;
  const gchar *edge_id = NULL;
  gboolean found = FALSE;
  if (!gh_conversation_get_newer_cursor(conversation, &at, &edge_id) ||
      !lookup_room(self->store, room_id, &found, &id, error))
    return FALSE;
  if (!found)
    return invalid(error, "No such group room");
  g_autofree gchar *relay_url = NULL;
  if (!gh_message_nip29_room_split(room_id, &relay_url, NULL))
    return invalid(error, "Invalid group room");
  g_autoptr(GPtrArray) messages = g_ptr_array_new_with_free_func(g_object_unref);
  gboolean more = FALSE;
  if (!read_newer_rows(self->store, id, room_id, relay_url, workflow_pin(self, room_id),
                       at, edge_id, limit, messages, &more, error))
    return FALSE;
  gh_conversation_window_add_newer(conversation, messages, more);
  if (out_loaded)
    *out_loaded = messages->len;
  return TRUE;
}

gboolean
gh_store_nip29_reset_latest(GhStoreNip29 *self, GhConversation *conversation,
                            GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_NIP29(self), FALSE);
  g_return_val_if_fail(GH_IS_CONVERSATION(conversation), FALSE);
  if (!check_open(self, error))
    return FALSE;
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  if (!model || gh_conversation_store_lookup(model, room_id) != conversation)
    return invalid(error, "The group room is not listed by the attached model");
  gint64 id = 0;
  gboolean found = FALSE;
  if (!lookup_room(self->store, room_id, &found, &id, error))
    return FALSE;
  if (!found)
    return invalid(error, "No such group room");
  guint listed = 0;
  return restore_room(self, model, id, room_id, NULL, GH_CONVERSATION_WINDOW_OPEN,
                      TRUE, &listed, error);
}

gboolean
gh_store_nip29_restore_managed(GhStoreNip29 *self, GhConversationStore *model,
                              gint64 id, const gchar *room_id, GError **error)
{
  guint listed = 0;
  return check_open(self, error) &&
    restore_room(self, model, id, room_id, NULL, GH_STORE_NIP29_PAGE_SIZE, TRUE, &listed, error);
}

typedef struct {
  GTask *task;
  GhConversation *conversation;
  GhStoreNip29PageDirection direction;
  gchar *room_id, *relay, *pin, *floor_id, *edge_id;
  GhStoreNip29ValidatePage validate;
  gpointer validation_data;
  gint64 floor_at, edge_at, pinned_rank;
  guint64 read_seq;
  guint unread, count, limit;
  Place cursor;
  GPtrArray *messages;
  GroupState state;
  gboolean more;
} RoomPage;

static gboolean
read_page(GhStore *store, gpointer data, GError **error)
{
  RoomPage *page = data;
  if (g_cancellable_set_error_if_cancelled(g_task_get_cancellable(page->task), error))
    return FALSE;
  gint64 id = 0;
  gboolean found = FALSE;
  if (!lookup_room(store, page->room_id, &found, &id, error))
    return FALSE;
  if (!found) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND, "No such group");
    return FALSE;
  }
  page->messages = g_ptr_array_new_with_free_func(g_object_unref);
  if (page->direction == GH_STORE_NIP29_PAGE_NEWER)
    return read_newer_rows(store, id, page->room_id, page->relay, page->pin, page->edge_at, page->edge_id,
                           page->limit, page->messages, &page->more, error);
  gboolean latest = page->direction == GH_STORE_NIP29_PAGE_LATEST;
  if (!latest)
    page->cursor = (Place){ TRUE, page->floor_at, g_strdup(page->floor_id) };
  return read_older_rows(store, id, page->room_id, page->relay, page->pin,
                         &page->cursor, latest, page->limit,
                         page->messages, &page->more, error) &&
         (!latest || read_group_state(store, id, &page->state, error));
}

static void
page_done(gpointer data, const GError *error)
{
  RoomPage *page = data;
  if (g_task_return_error_if_cancelled(page->task))
    return;
  if (error) {
    g_task_return_error(page->task, g_error_copy(error));
    return;
  }
  GhStoreNip29 *self = g_task_get_source_object(page->task);
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  gint64 floor_at = 0, edge_at = 0;
  const gchar *floor_id = NULL, *edge_id = NULL;
  if (page->conversation) {
    gh_conversation_get_floor(page->conversation, &floor_at, &floor_id);
    gh_conversation_get_newer_cursor(page->conversation, &edge_at, &edge_id);
  }
  if (!self->store || !model || g_strcmp0(gh_conversation_store_get_account(model), self->account) ||
      gh_conversation_store_lookup(model, page->room_id) != page->conversation ||
      (page->validate && !page->validate(page->validation_data)) ||
      g_strcmp0(page->pin, workflow_pin(self, page->room_id)) ||
      (page->direction != GH_STORE_NIP29_PAGE_NEWER &&
       (floor_at != page->floor_at || g_strcmp0(floor_id, page->floor_id))) ||
      (page->direction != GH_STORE_NIP29_PAGE_OLDER &&
       (edge_at != page->edge_at || g_strcmp0(edge_id, page->edge_id))) ||
      (page->conversation && page->direction == GH_STORE_NIP29_PAGE_LATEST &&
       (page->read_seq != gh_conversation_get_read_seq(page->conversation) ||
        page->unread != gh_conversation_get_unread_count(page->conversation) ||
        page->pinned_rank != gh_conversation_get_pinned_rank(page->conversation) ||
        page->count != g_list_model_get_n_items(G_LIST_MODEL(page->conversation))))) {
    g_task_return_new_error(page->task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "The group window changed before history arrived");
    return;
  }
  const gint64 now = gh_clock_get_unix(gh_store_get_clock(self->store));
  for (guint i = 0; i < page->messages->len;) {
    GhMessage *message = g_ptr_array_index(page->messages, i);
    GhMessageDisposition disposition;
    if (!gh_conversation_store_classify(model, message, &disposition, NULL) ||
        disposition != GH_MESSAGE_INCLUDE ||
        (gh_message_get_expires_at(message) > 0 && gh_message_get_expires_at(message) <= now))
      g_ptr_array_remove_index(page->messages, i);
    else
      i++;
  }
  switch (page->direction) {
  case GH_STORE_NIP29_PAGE_OLDER:
    gh_conversation_window_add_older(page->conversation, page->messages,
      page->more && page->cursor.has, page->cursor.created_at, page->cursor.id);
    break;
  case GH_STORE_NIP29_PAGE_NEWER:
    gh_conversation_window_add_newer(page->conversation, page->messages, page->more);
    break;
  case GH_STORE_NIP29_PAGE_LATEST:
    project_room(model, page->room_id, page->messages, &page->state, &page->cursor,
                 page->more, TRUE);
    break;
  }
  g_task_set_task_data(page->task, GUINT_TO_POINTER(page->messages->len), NULL);
  g_task_return_boolean(page->task, TRUE);
}

static void
page_free(gpointer data)
{
  RoomPage *page = data;
  g_object_unref(page->task);
  g_clear_object(&page->conversation);
  g_free(page->room_id);
  g_free(page->relay);
  g_free(page->pin);
  g_free(page->floor_id);
  g_free(page->edge_id);
  g_free(page->cursor.id);
  group_state_clear(&page->state);
  g_clear_pointer(&page->messages, g_ptr_array_unref);
  g_free(page);
}

gboolean
gh_store_nip29_try_hydrate_worker(GhStoreNip29 *self, const gchar *room_id, GCancellable *cancel,
                                  GhStoreNip29ValidatePage validate, gpointer validation_data,
                                  GAsyncReadyCallback callback, gpointer data)
{
  if (!gh_store_has_worker(self->store))
    return FALSE;
  g_autoptr(GTask) task = g_task_new(self, cancel, callback, data);
  g_autofree gchar *relay = NULL;
  if (!gh_message_nip29_room_split(room_id, &relay, NULL)) {
    g_task_return_new_error(task, GH_STORE_ERROR, GH_STORE_ERROR_INVALID, "Invalid group room");
    return TRUE;
  }
  RoomPage *page = g_new0(RoomPage, 1);
  page->task = g_steal_pointer(&task);
  page->direction = GH_STORE_NIP29_PAGE_LATEST;
  page->room_id = g_strdup(room_id);
  page->relay = g_steal_pointer(&relay);
  page->pin = g_strdup(workflow_pin(self, room_id));
  page->validate = validate;
  page->validation_data = validation_data;
  page->limit = GH_STORE_NIP29_PAGE_SIZE;
  gh_store_submit_read(self->store, read_page, page_done, page, page_free);
  return TRUE;
}

gboolean
gh_store_nip29_try_page_worker(GhStoreNip29 *self, GhConversation *conversation,
                             GhStoreNip29PageDirection direction, guint limit,
                             GCancellable *cancel, GhStoreNip29ValidatePage validate,
                             gpointer validation_data, GAsyncReadyCallback callback, gpointer data)
{
  g_return_val_if_fail(GH_IS_STORE_NIP29(self) && GH_IS_CONVERSATION(conversation), FALSE);
  if (!gh_store_has_worker(self->store))
    return FALSE;
  g_autoptr(GTask) task = g_task_new(self, cancel, callback, data);
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  g_autofree gchar *relay = NULL;
  if (!limit || limit > MAX_PAGE || !model ||
      gh_conversation_store_lookup(model, room_id) != conversation ||
      !gh_message_nip29_room_split(room_id, &relay, NULL)) {
    g_task_return_new_error(task, GH_STORE_ERROR, GH_STORE_ERROR_INVALID,
                            "Invalid group history scope");
    return TRUE;
  }
  gint64 floor_at = 0, edge_at = 0;
  const gchar *floor_id = NULL, *edge_id = NULL;
  gboolean has_floor = gh_conversation_get_floor(conversation, &floor_at, &floor_id);
  gboolean has_edge = gh_conversation_get_newer_cursor(conversation, &edge_at, &edge_id);
  if ((direction == GH_STORE_NIP29_PAGE_OLDER && !has_floor) ||
      (direction == GH_STORE_NIP29_PAGE_NEWER && !has_edge)) {
    g_task_return_boolean(task, TRUE);
    return TRUE;
  }
  RoomPage *page = g_new0(RoomPage, 1);
  page->task = g_steal_pointer(&task);
  page->conversation = g_object_ref(conversation);
  page->direction = direction;
  page->room_id = g_strdup(room_id);
  page->relay = g_steal_pointer(&relay);
  page->pin = g_strdup(workflow_pin(self, room_id));
  page->validate = validate;
  page->validation_data = validation_data;
  page->floor_id = g_strdup(floor_id);
  page->floor_at = floor_at;
  page->edge_id = g_strdup(edge_id);
  page->edge_at = edge_at;
  page->pinned_rank = gh_conversation_get_pinned_rank(conversation);
  page->read_seq = gh_conversation_get_read_seq(conversation);
  page->unread = gh_conversation_get_unread_count(conversation);
  page->count = g_list_model_get_n_items(G_LIST_MODEL(conversation));
  page->limit = direction == GH_STORE_NIP29_PAGE_LATEST ? GH_CONVERSATION_WINDOW_OPEN : limit;
  gh_store_submit_read(self->store, read_page, page_done, page, page_free);
  return TRUE;
}

/* ---- Object ---------------------------------------------------------------------- */

void
gh_store_nip29_set_workflow_pin_lookup(GhStoreNip29 *self, GhStoreNip29WorkflowPinLookup lookup,
                                      gpointer data)
{
  self->workflow_pin_lookup = lookup;
  self->workflow_pin_data = data;
}

GhStoreNip29 *
gh_store_nip29_new(GhStore *store)
{
  g_return_val_if_fail(store != NULL, NULL);
  GhStoreNip29 *self = g_object_new(GH_TYPE_STORE_NIP29, NULL);
  self->store = store;
  self->account = g_strdup(gh_store_get_account_pubkey(store));
  return self;
}

void
gh_store_nip29_close(GhStoreNip29 *self)
{
  g_return_if_fail(GH_IS_STORE_NIP29(self));
  self->store = NULL;
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  g_weak_ref_set(&self->model, NULL);
  if (model)
    gh_conversation_store_clear_backend_delegate(model, GH_CONVERSATION_BACKEND_NIP29, self);
}

static void
gh_store_nip29_finalize(GObject *object)
{
  GhStoreNip29 *self = GH_STORE_NIP29(object);
  g_weak_ref_clear(&self->model);
  g_free(self->account);
  G_OBJECT_CLASS(gh_store_nip29_parent_class)->finalize(object);
}

static void
gh_store_nip29_class_init(GhStoreNip29Class *klass)
{
  G_OBJECT_CLASS(klass)->finalize = gh_store_nip29_finalize;
}

static void
gh_store_nip29_init(GhStoreNip29 *self)
{
  g_weak_ref_init(&self->model, NULL);
}
