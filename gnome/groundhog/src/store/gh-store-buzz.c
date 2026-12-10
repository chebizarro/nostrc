#include "gh-store-buzz.h"

#include <sqlite3.h>
#include <string.h>

G_DEFINE_AUTOPTR_CLEANUP_FUNC(sqlite3_stmt, sqlite3_finalize)

typedef struct { const gchar *text; gint64 integer; gboolean is_text; } Bind;
#define T(value) { .text = (value), .is_text = TRUE }
#define I(value) { .integer = (value) }
#define BINDS(...) ((const Bind[]){ __VA_ARGS__ })

static sqlite3_stmt *
prepare(GhStore *store, const gchar *sql, const Bind *bind, GError **error)
{
  sqlite3 *db = gh_store_get_db(store);
  if (gh_store_get_transaction_depth(store) && sqlite3_get_autocommit(db)) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_FAILED,
                        "The store transaction was rolled back by an earlier error");
    return NULL;
  }
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
  for (int i = 1; rc == SQLITE_OK && i <= sqlite3_bind_parameter_count(stmt); i++, bind++)
    rc = bind->is_text ? sqlite3_bind_text(stmt, i, bind->text, -1, SQLITE_TRANSIENT)
                       : sqlite3_bind_int64(stmt, i, bind->integer);
  if (rc == SQLITE_OK)
    return stmt;
  gh_store_set_sqlite_error(store, rc, "Preparing a Buzz store query", error);
  sqlite3_finalize(stmt);
  return NULL;
}

static gboolean
run(GhStore *store, const gchar *sql, const Bind *bind, GError **error)
{
  g_autoptr(sqlite3_stmt) stmt = prepare(store, sql, bind, error);
  if (!stmt)
    return FALSE;
  int rc = sqlite3_step(stmt);
  return rc == SQLITE_DONE || gh_store_set_sqlite_error(store, rc, "Writing Buzz state", error);
}

static gchar *
str(sqlite3_stmt *stmt, int i)
{
  return g_strdup((const gchar *) sqlite3_column_text(stmt, i));
}

static gboolean
invalid(GError **error)
{
  g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID, "Invalid Buzz store value");
  return FALSE;
}

static gboolean
not_found(GError **error)
{
  g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND, "No such Buzz record");
  return FALSE;
}

/* SELECT column 0 must be non-null if the row exists. */
static gchar *
lookup(GhStore *store, const gchar *sql, const Bind *bind, gboolean required, GError **error)
{
  g_autoptr(sqlite3_stmt) stmt = prepare(store, sql, bind, error);
  if (!stmt)
    return NULL;
  int rc = sqlite3_step(stmt);
  if (rc == SQLITE_ROW)
    return str(stmt, 0);
  if (rc != SQLITE_DONE)
    gh_store_set_sqlite_error(store, rc, "Reading Buzz state", error);
  else if (required)
    not_found(error);
  return NULL;
}

#define ROOM_RELAY "SELECT g.relay_url FROM nip29_groups g JOIN buzz_workspaces w USING(relay_url) WHERE g.conversation_id=?1"

static gboolean
managed(GhStore *store, gint64 room, GError **error)
{
  g_autofree gchar *relay = lookup(store, ROOM_RELAY, BINDS(I(room)), TRUE, error);
  return relay != NULL;
}

static void
workspace_free(gpointer row)
{
  GhStoreBuzzWorkspace *w = row;
  g_free((gpointer) w->relay_url);
  g_free((gpointer) w->display_name);
  g_free((gpointer) w->relay_pubkey);
  g_free(w);
}

static gpointer
workspace_row(sqlite3_stmt *s)
{
  GhStoreBuzzWorkspace *w = g_new0(GhStoreBuzzWorkspace, 1);
  *w = (GhStoreBuzzWorkspace) { str(s, 0), str(s, 2), str(s, 3), sqlite3_column_int64(s, 1),
    sqlite3_column_int(s, 4), sqlite3_column_int(s, 5), sqlite3_column_int(s, 6), sqlite3_column_int(s, 7) };
  return w;
}

static GPtrArray *
list(GhStore *store, const gchar *sql, const Bind *bind, guint limit, gboolean *more,
     gpointer (*read_row)(sqlite3_stmt *), GDestroyNotify free_row, GError **error)
{
  if (more)
    *more = FALSE;
  g_autoptr(sqlite3_stmt) stmt = prepare(store, sql, bind, error);
  if (!stmt)
    return NULL;
  g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func(free_row);
  int rc;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    if (limit && rows->len == limit) {
      if (more)
        *more = TRUE;
      break;
    }
    g_ptr_array_add(rows, read_row(stmt));
  }
  if (rc == SQLITE_ROW || rc == SQLITE_DONE)
    return g_steal_pointer(&rows);
  gh_store_set_sqlite_error(store, rc, "Listing Buzz state", error);
  return NULL;
}

#define WORKSPACE_FIELDS "relay_url,created_at,display_name,relay_pubkey,claim_pending,share_presence,share_typing,sync_read_state"
#define WORKSPACE_BINDS(w) BINDS(T(w->relay_url), I(w->created_at), T(w->display_name), T(w->relay_pubkey), \
                                 I(!!w->claim_pending), I(!!w->share_presence), I(!!w->share_typing), I(!!w->sync_read_state))

gboolean
gh_store_buzz_add_workspace(GhStore *store, const GhStoreBuzzWorkspace *w, GError **error)
{
  if (!w->relay_url || !*w->relay_url || w->created_at < 0)
    return invalid(error);
  return run(store, "INSERT INTO buzz_workspaces(" WORKSPACE_FIELDS ") VALUES(?1,?2,?3,?4,?5,?6,?7,?8) "
                    "ON CONFLICT(relay_url) DO NOTHING", WORKSPACE_BINDS(w), error);
}

gboolean
gh_store_buzz_update_workspace(GhStore *store, const GhStoreBuzzWorkspace *w, GError **error)
{
  if (!run(store, "UPDATE buzz_workspaces SET display_name=?2,relay_pubkey=?3,claim_pending=?4,"
                   "share_presence=?5,share_typing=?6,sync_read_state=?7 WHERE relay_url=?1",
           BINDS(T(w->relay_url), T(w->display_name), T(w->relay_pubkey), I(!!w->claim_pending),
                 I(!!w->share_presence), I(!!w->share_typing), I(!!w->sync_read_state)), error))
    return FALSE;
  return sqlite3_changes(gh_store_get_db(store)) > 0 || not_found(error);
}

GPtrArray *
gh_store_buzz_list_workspaces(GhStore *store, GError **error)
{
  return list(store, "SELECT " WORKSPACE_FIELDS " FROM buzz_workspaces ORDER BY created_at,relay_url",
              NULL, 0, NULL, workspace_row, workspace_free, error);
}

static gboolean
remove_workspace(GhStore *store, gpointer data, GError **error)
{
  const gchar *relay = data;
  g_autoptr(GArray) rooms = g_array_new(FALSE, FALSE, sizeof(gint64));
  g_autoptr(sqlite3_stmt) stmt = prepare(store, "SELECT conversation_id FROM nip29_groups WHERE relay_url=?1 "
    "AND EXISTS(SELECT 1 FROM buzz_workspaces WHERE relay_url=?1)", BINDS(T(relay)), error);
  if (!stmt)
    return FALSE;
  int rc;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    gint64 room = sqlite3_column_int64(stmt, 0);
    g_array_append_val(rooms, room);
  }
  if (rc != SQLITE_DONE)
    return gh_store_set_sqlite_error(store, rc, "Listing Workspace rooms to forget", error);
  g_clear_pointer(&stmt, sqlite3_finalize);
  for (guint i = 0; i < rooms->len; i++) {
    gint64 room = g_array_index(rooms, gint64, i);
    if (!gh_store_forget_conversation(store, room, error) ||
        !run(store, "DELETE FROM pending_reactions WHERE room_id=(SELECT backend_key FROM conversations WHERE id=?1)",
             BINDS(I(room)), error) ||
        !run(store, "DELETE FROM reaction_tombstones WHERE room_id=(SELECT backend_key FROM conversations WHERE id=?1)",
             BINDS(I(room)), error) ||
        !run(store, "DELETE FROM conversations WHERE id=?1", BINDS(I(room)), error))
      return FALSE;
  }
  if (!run(store, "DELETE FROM buzz_workspaces WHERE relay_url=?1", BINDS(T(relay)), error))
    return FALSE;
  return sqlite3_changes(gh_store_get_db(store)) > 0 || not_found(error);
}

gboolean
gh_store_buzz_remove_workspace(GhStore *store, const gchar *relay, GError **error)
{
  if (!gh_store_transaction(store, remove_workspace, (gpointer) relay, error))
    return FALSE;
  if (!gh_store_get_transaction_depth(store) && !gh_store_is_ephemeral(store))
    (void) gh_store_checkpoint(store, NULL);
  return TRUE;
}

#define WORKSPACE_ROOMS "SELECT conversation_id FROM nip29_groups WHERE relay_url=?1"
#define PENDING_FILTER " WHERE conversation_id IN (" WORKSPACE_ROOMS ") AND pending_received_at IS NOT NULL"
#define EXPIRE(table) "DELETE FROM " table PENDING_FILTER " AND pending_received_at<=?2"
#define OLDEST_PENDING "SELECT conversation_id,event_id,target_id,0 AS kind,pending_received_at FROM buzz_edits" PENDING_FILTER \
  " UNION ALL SELECT conversation_id,deletion_id,target_id,1,pending_received_at FROM buzz_event_tombstones" PENDING_FILTER \
  " ORDER BY pending_received_at DESC,kind DESC,conversation_id DESC,event_id DESC,target_id DESC LIMIT -1 OFFSET ?2"

static gboolean
prune_pending(GhStore *store, const gchar *relay, gint64 now, guint *evicted, GError **error)
{
  const gchar *expires[] = { EXPIRE("buzz_edits"), EXPIRE("buzz_event_tombstones") };
  guint count = 0;
  for (guint i = 0; i < G_N_ELEMENTS(expires); i++) {
    if (!run(store, expires[i], BINDS(T(relay), I(now - G_TIME_SPAN_SECOND * GH_STORE_BUZZ_PENDING_TTL)), error))
      return FALSE;
    count += sqlite3_changes(gh_store_get_db(store));
  }
  /* Materialize the eviction set before deleting either kind so the second
   * deletion cannot move the first kind's rows across the capacity boundary. */
  g_autoptr(sqlite3_stmt) stmt = prepare(store, OLDEST_PENDING,
    BINDS(T(relay), I(GH_STORE_BUZZ_PENDING_LIMIT)), error);
  if (!stmt)
    return FALSE;
  g_autoptr(GPtrArray) victims = g_ptr_array_new_with_free_func((GDestroyNotify) g_strfreev);
  int rc;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    gchar **row = g_new0(gchar *, 5);
    for (int i = 0; i < 4; i++)
      row[i] = str(stmt, i);
    g_ptr_array_add(victims, row);
  }
  if (rc != SQLITE_DONE)
    return gh_store_set_sqlite_error(store, rc, "Listing excess Buzz evidence", error);
  g_clear_pointer(&stmt, sqlite3_finalize);
  for (guint i = 0; i < victims->len; i++) {
    gchar **row = g_ptr_array_index(victims, i);
    if (!run(store, row[3][0] == '0'
        ? "DELETE FROM buzz_edits WHERE conversation_id=?1 AND event_id=?2 AND target_id=?3"
        : "DELETE FROM buzz_event_tombstones WHERE conversation_id=?1 AND deletion_id=?2 AND target_id=?3",
        BINDS(T(row[0]), T(row[1]), T(row[2])), error))
      return FALSE;
  }
  *evicted = count + victims->len;
  return TRUE;
}

static gboolean
finish(GhStore *store, gboolean ok, GError **error)
{
  if (ok)
    return gh_store_commit(store, error);
  gh_store_rollback(store);
  return FALSE;
}

gboolean
gh_store_buzz_prune_pending(GhStore *store, const gchar *relay, guint *out_evicted, GError **error)
{
  if (out_evicted)
    *out_evicted = 0;
  if (!gh_store_begin(store, error))
    return FALSE;
  guint evicted;
  if (!finish(store, prune_pending(store, relay, gh_clock_get_real_time(gh_store_get_clock(store)), &evicted, error), error))
    return FALSE;
  if (out_evicted)
    *out_evicted = evicted;
  return TRUE;
}

gboolean
gh_store_buzz_put_evidence(GhStore *store, gint64 room, const GhStoreBuzzEvidence *e,
                            guint *out_evicted, GError **error)
{
  if (out_evicted)
    *out_evicted = 0;
  if ((e->kind != GH_STORE_BUZZ_EDIT && e->kind != GH_STORE_BUZZ_TOMBSTONE) ||
      !e->event_id || !e->target_id || !e->event_json || strlen(e->event_json) > GH_STORE_MAX_EVENT_JSON)
    return invalid(error);
  g_autofree gchar *relay = lookup(store, ROOM_RELAY, BINDS(I(room)), TRUE, error);
  if (!relay || !gh_store_begin(store, error))
    return FALSE;
  gint64 now = gh_clock_get_real_time(gh_store_get_clock(store));
  guint evicted = 0;
  gboolean ok = run(store, e->kind == GH_STORE_BUZZ_EDIT
    ? "INSERT INTO buzz_edits(conversation_id,event_id,target_id,event_json,pending_received_at,created_at) "
      "VALUES(?1,?2,?3,?4,CASE WHEN ?5 THEN ?6 END,?7) ON CONFLICT(conversation_id,event_id) "
      "DO UPDATE SET pending_received_at=NULL WHERE NOT ?5 AND target_id=?3"
    : "INSERT INTO buzz_event_tombstones(conversation_id,deletion_id,target_id,event_json,pending_received_at) "
      "VALUES(?1,?2,?3,?4,CASE WHEN ?5 THEN ?6 END) ON CONFLICT(conversation_id,target_id,deletion_id) "
      "DO UPDATE SET pending_received_at=NULL WHERE NOT ?5",
    BINDS(I(room), T(e->event_id), T(e->target_id), T(e->event_json), I(e->pending), I(now), I(e->created_at)), error);
  if (!finish(store, ok && (!e->pending || prune_pending(store, relay, now, &evicted, error)), error))
    return FALSE;
  if (out_evicted)
    *out_evicted = evicted;
  return TRUE;
}

gchar *
gh_store_buzz_lookup_edit(GhStore *store, gint64 room, const gchar *target, GError **error)
{
  if (!managed(store, room, error))
    return NULL;
  return lookup(store, "SELECT e.event_json FROM buzz_edits e WHERE e.conversation_id=?1 AND e.target_id=?2 "
    "AND e.pending_received_at IS NULL AND NOT EXISTS(SELECT 1 FROM buzz_event_tombstones t "
    "WHERE t.conversation_id=?1 AND t.target_id=?2 AND t.pending_received_at IS NULL) "
    "AND NOT EXISTS(SELECT 1 FROM buzz_event_tombstones t WHERE t.conversation_id=?1 AND t.target_id=e.event_id "
    "AND t.pending_received_at IS NULL) ORDER BY e.created_at DESC,e.event_id DESC LIMIT 1",
    BINDS(I(room), T(target)), FALSE, error);
}

gchar *
gh_store_buzz_lookup_pending_edit_event(GhStore *store, gint64 room, const gchar *id, GError **error)
{
  if (!managed(store, room, error))
    return NULL;
  gint64 cutoff = gh_clock_get_real_time(gh_store_get_clock(store)) -
                  G_TIME_SPAN_SECOND * GH_STORE_BUZZ_PENDING_TTL;
  return lookup(store, "SELECT event_json FROM buzz_edits WHERE conversation_id=?1 AND event_id=?2 "
    "AND pending_received_at>?3", BINDS(I(room), T(id), I(cutoff)), FALSE, error);
}

gchar *
gh_store_buzz_lookup_edit_event(GhStore *store, gint64 room, const gchar *id, GError **error)
{
  if (!managed(store, room, error))
    return NULL;
  return lookup(store, "SELECT event_json FROM buzz_edits WHERE conversation_id=?1 AND event_id=?2 "
    "AND pending_received_at IS NULL", BINDS(I(room), T(id)), FALSE, error);
}

gboolean
gh_store_buzz_has_tombstone(GhStore *store, gint64 room, const gchar *target,
                            gboolean *out_deleted, GError **error)
{
  g_return_val_if_fail(out_deleted != NULL, FALSE);
  *out_deleted = FALSE;
  if (!managed(store, room, error))
    return FALSE;
  g_autofree gchar *found = lookup(store, "SELECT EXISTS(SELECT 1 FROM buzz_event_tombstones "
    "WHERE conversation_id=?1 AND target_id=?2 AND pending_received_at IS NULL)",
    BINDS(I(room), T(target)), TRUE, error);
  if (!found)
    return FALSE;
  *out_deleted = found[0] == '1';
  return TRUE;
}

static gpointer
evidence_row(sqlite3_stmt *s)
{
  GhStoreBuzzEvidence *e = g_new0(GhStoreBuzzEvidence, 1);
  *e = (GhStoreBuzzEvidence) { sqlite3_column_int(s, 0), str(s, 1), str(s, 2), str(s, 3),
    sqlite3_column_int64(s, 4), sqlite3_column_int(s, 5) };
  return e;
}

static void
evidence_free(gpointer row)
{
  GhStoreBuzzEvidence *e = row;
  g_free((gpointer) e->event_id);
  g_free((gpointer) e->target_id);
  g_free((gpointer) e->event_json);
  g_free(e);
}

static gboolean
valid_limit(guint limit, GError **error)
{
  return (limit > 0 && limit <= GH_STORE_BUZZ_PAGE_LIMIT) || invalid(error);
}

#define UNEXPIRED "(pending_received_at IS NULL OR pending_received_at>?3)"
static GPtrArray *
list_evidence(GhStore *store, gint64 room, const gchar *target, guint limit,
              gboolean pending_only, gboolean *more, GError **error)
{
  if (!valid_limit(limit, error) || !managed(store, room, error))
    return NULL;
  gint64 cutoff = gh_clock_get_real_time(gh_store_get_clock(store)) - G_TIME_SPAN_SECOND * GH_STORE_BUZZ_PENDING_TTL;
  return list(store, "SELECT 0 AS kind,event_id,target_id,event_json,created_at,pending_received_at IS NOT NULL "
    "FROM buzz_edits WHERE conversation_id=?1 AND target_id=?2 AND " UNEXPIRED
    " AND (NOT ?5 OR pending_received_at IS NOT NULL)"
    " UNION ALL SELECT 1,deletion_id,target_id,event_json,0,pending_received_at IS NOT NULL "
    "FROM buzz_event_tombstones WHERE conversation_id=?1 AND target_id=?2 AND " UNEXPIRED
    " AND (NOT ?5 OR pending_received_at IS NOT NULL)"
    " ORDER BY kind,created_at DESC,event_id DESC LIMIT ?4", BINDS(I(room), T(target), I(cutoff), I(limit + 1), I(pending_only)),
    limit, more, evidence_row, evidence_free, error);
}

GPtrArray *
gh_store_buzz_list_evidence(GhStore *store, gint64 room, const gchar *target, guint limit,
                            gboolean *more, GError **error)
{
  return list_evidence(store, room, target, limit, FALSE, more, error);
}

gboolean
gh_store_buzz_expire_target(GhStore *store, gint64 room, const gchar *target, gboolean *expired,
                            GError **error)
{
  if (!managed(store, room, error))
    return FALSE;
  const gint64 cutoff = gh_clock_get_real_time(gh_store_get_clock(store)) -
                        G_TIME_SPAN_SECOND * GH_STORE_BUZZ_PENDING_TTL;
  if (!run(store, "DELETE FROM buzz_edits WHERE conversation_id=?1 AND target_id=?2 "
                  "AND pending_received_at<=?3", BINDS(I(room), T(target), I(cutoff)), error))
    return FALSE;
  *expired = sqlite3_changes(gh_store_get_db(store)) > 0;
  if (!run(store, "DELETE FROM buzz_event_tombstones WHERE conversation_id=?1 AND target_id=?2 "
                  "AND pending_received_at<=?3", BINDS(I(room), T(target), I(cutoff)), error))
    return FALSE;
  *expired |= sqlite3_changes(gh_store_get_db(store)) > 0;
  return TRUE;
}

GPtrArray *
gh_store_buzz_list_pending_evidence(GhStore *store, gint64 room, const gchar *target, GError **error)
{
  return list_evidence(store, room, target, GH_STORE_BUZZ_PAGE_LIMIT, TRUE, NULL, error);
}

gboolean
gh_store_buzz_withhold_projection(GhStore *store, gint64 room, const gchar *id, GError **error)
{
  return managed(store, room, error) &&
    run(store, "UPDATE messages SET body=NULL WHERE conversation_id=?1 AND backend_msg_id=?2",
      BINDS(I(room), T(id)), error);
}

gboolean
gh_store_buzz_project_message(GhStore *store, gint64 room, const gchar *id, const gchar *body,
                               gboolean hidden, gboolean content_hidden, GError **error)
{
  if (body && strlen(body) > GH_STORE_MAX_BODY)
    return invalid(error);
  if (!managed(store, room, error) || !gh_store_begin(store, error))
    return FALSE;
  gboolean ok = run(store, "UPDATE messages SET body=?3,"
    "social_hidden=?4,social_content_hidden=?5 WHERE conversation_id=?1 AND backend_msg_id=?2",
    BINDS(I(room), T(id), T(body), I(!!hidden || !!content_hidden), I(!!content_hidden)), error);
  if (ok && !sqlite3_changes(gh_store_get_db(store)))
    ok = not_found(error);
  /* A policy projection may already have visited this row with its old body.
   * Its final commit falls back to our fresh flags if the work row is absent. */
  if (ok)
    ok = run(store, "DELETE FROM social_visibility_work WHERE message_id=(SELECT id FROM messages "
      "WHERE conversation_id=?1 AND backend_msg_id=?2)", BINDS(I(room), T(id)), error);
  return finish(store, ok, error);
}

#define ROOT(row) ((row)->root_id ? (row)->root_id : "")
#define INTENT_BINDS BINDS(T(relay), T(intent->channel_id), T(ROOT(intent)), T(intent->message_id), I(intent->queued_at))

gboolean
gh_store_buzz_queue_read(GhStore *store, const gchar *relay, const GhStoreBuzzReadIntent *intent, GError **error)
{
  return run(store, "INSERT INTO buzz_read_intents(relay_url,channel_id,root_id,message_id,queued_at) "
    "VALUES(?1,?2,?3,?4,?5) ON CONFLICT(relay_url,channel_id,root_id) DO UPDATE SET "
    "message_id=excluded.message_id,queued_at=excluded.queued_at WHERE excluded.queued_at>=queued_at", INTENT_BINDS, error);
}

gboolean
gh_store_buzz_ack_read_current(GhStore *store, const gchar *relay, const GhStoreBuzzReadIntent *intent,
                              gboolean *matched, GError **error)
{
  gboolean ok = run(store, "DELETE FROM buzz_read_intents WHERE relay_url=?1 AND channel_id=?2 AND root_id=?3 "
                           "AND message_id=?4 AND queued_at=?5", INTENT_BINDS, error);
  if (matched)
    *matched = ok && sqlite3_changes(gh_store_get_db(store)) != 0;
  return ok;
}

gboolean
gh_store_buzz_ack_read(GhStore *store, const gchar *relay, const GhStoreBuzzReadIntent *intent, GError **error)
{
  return gh_store_buzz_ack_read_current(store, relay, intent, NULL, error);
}

static gpointer
intent_row(sqlite3_stmt *s)
{
  GhStoreBuzzReadIntent *r = g_new0(GhStoreBuzzReadIntent, 1);
  *r = (GhStoreBuzzReadIntent) { str(s, 0), str(s, 1), str(s, 2), sqlite3_column_int64(s, 3) };
  return r;
}

static void
intent_free(gpointer row)
{
  GhStoreBuzzReadIntent *r = row;
  g_free((gpointer) r->channel_id);
  g_free((gpointer) r->root_id);
  g_free((gpointer) r->message_id);
  g_free(r);
}

GPtrArray *
gh_store_buzz_list_intents(GhStore *store, const gchar *relay, guint limit, gboolean *more, GError **error)
{
  return gh_store_buzz_list_intents_after(store, relay, NULL, limit, more, error);
}

GPtrArray *
gh_store_buzz_list_intents_after(GhStore *store, const gchar *relay, const GhStoreBuzzReadIntent *cursor,
                                guint limit, gboolean *more, GError **error)
{
  if (!valid_limit(limit, error))
    return NULL;
  return list(store, "SELECT channel_id,root_id,message_id,queued_at FROM buzz_read_intents WHERE relay_url=?1 "
    "AND (?3 IS NULL OR (queued_at,channel_id,root_id)>(?4,?3,?5)) "
    "ORDER BY queued_at,channel_id,root_id LIMIT ?2", BINDS(T(relay), I(limit + 1),
      T(cursor ? cursor->channel_id : NULL), I(cursor ? cursor->queued_at : 0), T(cursor ? ROOT(cursor) : "")),
    limit, more, intent_row, intent_free, error);
}

gboolean
gh_store_buzz_put_read_row(GhStore *store, gint64 room, const GhStoreBuzzReadRow *row, GError **error)
{
  return managed(store, room, error) && run(store, "INSERT INTO buzz_read_rows"
    "(conversation_id,root_id,unread,mentions,read_through_id,latest_id) VALUES(?1,?2,?3,?4,?5,?6) "
    "ON CONFLICT(conversation_id,root_id) DO UPDATE SET unread=excluded.unread,mentions=excluded.mentions,"
    "read_through_id=excluded.read_through_id,latest_id=excluded.latest_id",
    BINDS(I(room), T(ROOT(row)), I(row->unread), I(row->mentions), T(row->read_through_id), T(row->latest_id)), error);
}

static gpointer
read_row(sqlite3_stmt *s)
{
  GhStoreBuzzReadRow *r = g_new0(GhStoreBuzzReadRow, 1);
  *r = (GhStoreBuzzReadRow) { str(s, 0), str(s, 3), str(s, 4), sqlite3_column_int64(s, 1), sqlite3_column_int64(s, 2) };
  return r;
}

static void
read_row_free(gpointer row)
{
  GhStoreBuzzReadRow *r = row;
  g_free((gpointer) r->root_id);
  g_free((gpointer) r->read_through_id);
  g_free((gpointer) r->latest_id);
  g_free(r);
}

GPtrArray *
gh_store_buzz_list_read_rows(GhStore *store, gint64 room, guint limit, gboolean *more, GError **error)
{
  if (!valid_limit(limit, error) || !managed(store, room, error))
    return NULL;
  return list(store, "SELECT root_id,unread,mentions,read_through_id,latest_id FROM buzz_read_rows "
    "WHERE conversation_id=?1 ORDER BY root_id LIMIT ?2", BINDS(I(room), I(limit + 1)), limit, more, read_row, read_row_free, error);
}

gboolean
gh_store_buzz_clear_room_read_rows(GhStore *store, gint64 room, GError **error)
{
  return managed(store, room, error) && run(store,
    "DELETE FROM buzz_read_rows WHERE conversation_id=?1", BINDS(I(room)), error);
}

static gpointer
read_channel_id(sqlite3_stmt *stmt)
{
  return str(stmt, 0);
}

GPtrArray *
gh_store_buzz_list_read_channels(GhStore *store, const gchar *relay, GError **error)
{
  return list(store, "SELECT channel_id FROM buzz_read_intents WHERE relay_url=?1 "
    "UNION SELECT group_id FROM nip29_groups WHERE relay_url=?1 AND EXISTS "
    "(SELECT 1 FROM buzz_read_rows WHERE buzz_read_rows.conversation_id=nip29_groups.conversation_id)",
    BINDS(T(relay)), 0, NULL, read_channel_id, g_free, error);
}

typedef struct { const gchar *relay, *channel; } ChannelReadState;

static gboolean
forget_channel_read_state(GhStore *store, gpointer data, GError **error)
{
  ChannelReadState *scope = data;
  return run(store, "DELETE FROM buzz_read_rows WHERE conversation_id IN "
    "(SELECT conversation_id FROM nip29_groups WHERE relay_url=?1 AND group_id=?2)",
    BINDS(T(scope->relay), T(scope->channel)), error) &&
    run(store, "DELETE FROM buzz_read_intents WHERE relay_url=?1 AND channel_id=?2",
        BINDS(T(scope->relay), T(scope->channel)), error);
}

gboolean
gh_store_buzz_forget_channel_read_state(GhStore *store, const gchar *relay, const gchar *channel,
                                      GError **error)
{
  ChannelReadState scope = {relay, channel};
  return gh_store_transaction(store, forget_channel_read_state, &scope, error);
}

gboolean
gh_store_buzz_clear_read_intents(GhStore *store, const gchar *relay, GError **error)
{
  return run(store, "DELETE FROM buzz_read_intents WHERE relay_url=?1", BINDS(T(relay)), error);
}

gboolean
gh_store_buzz_clear_read_rows(GhStore *store, const gchar *relay, GError **error)
{
  return run(store, "DELETE FROM buzz_read_rows WHERE conversation_id IN (" WORKSPACE_ROOMS ")", BINDS(T(relay)), error);
}

gboolean
gh_store_buzz_put_vote(GhStore *store, gint64 room, const GhStoreBuzzVote *vote, GError **error)
{
  return managed(store, room, error) && run(store, "INSERT INTO buzz_votes"
    "(conversation_id,target_id,voter_pubkey,vote_id,direction,created_at) VALUES(?1,?2,?3,?4,?5,?6) "
    "ON CONFLICT(conversation_id,target_id,voter_pubkey) DO UPDATE SET vote_id=excluded.vote_id,"
    "direction=excluded.direction,created_at=excluded.created_at "
    "WHERE (excluded.created_at,excluded.vote_id)>(created_at,vote_id)",
    BINDS(I(room), T(vote->target_id), T(vote->voter_pubkey), T(vote->vote_id), I(vote->direction), I(vote->created_at)), error);
}

gboolean
gh_store_buzz_last_vote_at(GhStore *store, gint64 room, const gchar *target,
                           const gchar *voter, gint64 *at, GError **error)
{
  if (!managed(store, room, error))
    return FALSE;
  g_autoptr(sqlite3_stmt) stmt = prepare(store, "SELECT created_at FROM buzz_votes "
    "WHERE conversation_id=?1 AND target_id=?2 AND voter_pubkey=?3",
    BINDS(I(room), T(target), T(voter)), error);
  if (!stmt)
    return FALSE;
  int rc = sqlite3_step(stmt);
  if (rc != SQLITE_ROW && rc != SQLITE_DONE)
    return gh_store_set_sqlite_error(store, rc, "Reading last Buzz vote", error);
  *at = rc == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : 0;
  return TRUE;
}

gboolean
gh_store_buzz_vote_tally(GhStore *store, gint64 room, const gchar *target, const gchar *own,
                         gint64 *tally, gint *own_vote, GError **error)
{
  if (!managed(store, room, error))
    return FALSE;
  g_autoptr(sqlite3_stmt) stmt = prepare(store, "SELECT coalesce(sum(direction),0),"
    "coalesce(max(CASE WHEN voter_pubkey=?3 THEN direction END),0) FROM buzz_votes "
    "WHERE conversation_id=?1 AND target_id=?2", BINDS(I(room), T(target), T(own)), error);
  if (!stmt)
    return FALSE;
  int rc = sqlite3_step(stmt);
  if (rc != SQLITE_ROW)
    return gh_store_set_sqlite_error(store, rc, "Reading Buzz votes", error);
  if (tally)
    *tally = sqlite3_column_int64(stmt, 0);
  if (own_vote)
    *own_vote = sqlite3_column_int(stmt, 1);
  return TRUE;
}
