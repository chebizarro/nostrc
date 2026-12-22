#include "gh-store-agent-activity.h"
#include "gh-agent-activity.h"

#include <sqlite3.h>

G_STATIC_ASSERT((int)GH_AGENT_ACTIVITY_NIP17 == (int)GH_STORE_BACKEND_NIP17);
G_STATIC_ASSERT((int)GH_AGENT_ACTIVITY_MLS == (int)GH_STORE_BACKEND_MLS);
/* SQL literals below are the existing seen/backend namespaces. */
G_STATIC_ASSERT(GH_STORE_SEEN_RUMOR == 2 && GH_STORE_BACKEND_NIP17 == 1);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(sqlite3_stmt, sqlite3_finalize)

typedef enum { INTEGER, TEXT, ABSENT } BindType;
typedef struct { BindType type; const gchar *text; gint64 integer; } Bind;
#define T(s) { .type = TEXT, .text = (s) }
#define I(n) { .type = INTEGER, .integer = (n) }
#define OPT(n) { .type = (n).present ? INTEGER : ABSENT, .integer = (n).value }
#define BINDS(...) ((const Bind[]){ __VA_ARGS__ })

static sqlite3_stmt *
prepare(GhStore *store, const gchar *sql, const Bind *args, GError **error)
{
  sqlite3 *db = gh_store_get_db(store);
  if (gh_store_get_transaction_depth(store) && sqlite3_get_autocommit(db)) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_FAILED,
                        "The store transaction was rolled back by an earlier error");
    return NULL;
  }
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
  for (int i = 1; rc == SQLITE_OK && i <= sqlite3_bind_parameter_count(stmt); i++, args++) {
    if (args->type == TEXT)
      rc = sqlite3_bind_text(stmt, i, args->text, -1, SQLITE_TRANSIENT);
    else if (args->type == INTEGER)
      rc = sqlite3_bind_int64(stmt, i, args->integer);
    else
      rc = sqlite3_bind_null(stmt, i);
  }
  if (rc == SQLITE_OK)
    return stmt;
  gh_store_set_sqlite_error(store, rc, "Preparing an activity ledger query", error);
  sqlite3_finalize(stmt);
  return NULL;
}

typedef struct {
  const GhAgentActivityEvent *event;
  const gchar *wrap_id;
  GhStoreDisposition disposition;
  GhStoreAgentActivityResult result;
  gboolean inserted;
} Admission;

static gboolean insert_event(GhStore *store, Admission *a, GError **error);

static gboolean
admit(GhStore *store, gpointer data, GError **error)
{
  Admission *a = data;
  const GhAgentActivityEvent *e = a->event;
  gboolean seen = FALSE;
  a->result = GH_STORE_AGENT_ACTIVITY_DUPLICATE;
  if (!gh_store_seen_contains(store, GH_STORE_SEEN_WRAP, a->wrap_id, &seen, error))
    return FALSE;
  if (seen)
    return TRUE;
  if (!gh_store_seen_add(store, GH_STORE_SEEN_WRAP, a->wrap_id, error) ||
      !gh_store_seen_contains(store, GH_STORE_SEEN_RUMOR, e->event_id, &seen, error))
    return FALSE;
  if (seen)
    return TRUE;
  if (!gh_store_seen_add(store, GH_STORE_SEEN_RUMOR, e->event_id, error))
    return FALSE;

  return insert_event(store, a, error);
}

static gboolean
insert_event(GhStore *store, Admission *a, GError **error)
{
  const GhAgentActivityEvent *e = a->event;
  gint64 now = gh_clock_get_unix(gh_store_get_clock(store));
  a->result = GH_STORE_AGENT_ACTIVITY_HIDDEN;
  if (a->disposition == GH_STORE_DISPOSITION_DROP || (e->expires_at.present && e->expires_at.value <= now))
    return TRUE;
  /* Match chat's forget watermark without creating a conversation shell. */
  g_autoptr(sqlite3_stmt) stmt = prepare(store,
    "INSERT INTO agent_activity_events(backend,room_key,event_id,root_id,author,turn_id,item_id,item_type,"
    " request_id,version,wire_seq,created_at,expires_at,mls_epoch,raw_json,received_at)"
    " SELECT ?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16"
    " WHERE NOT EXISTS(SELECT 1 FROM conversations WHERE backend=?1 AND backend_key=?2 AND forgotten_before>?12)"
    " ON CONFLICT(backend,room_key,event_id) DO NOTHING",
    BINDS(I(e->backend), T(e->room_key), T(e->event_id), T(e->root_id), T(e->author), T(e->turn_id),
          T(e->item_id), T(e->wire_type), T(e->request_id), I(e->version), I(e->wire_seq), I(e->created_at),
          OPT(e->expires_at), OPT(e->mls_epoch), T(e->raw_json), I(now)), error);
  if (!stmt)
    return FALSE;
  int rc = sqlite3_step(stmt);
  if (rc != SQLITE_DONE)
    return gh_store_set_sqlite_error(store, rc, "Admitting durable activity", error);
  a->inserted = sqlite3_changes(gh_store_get_db(store)) > 0;
  if (a->inserted && a->disposition == GH_STORE_DISPOSITION_VISIBLE)
    a->result = GH_STORE_AGENT_ACTIVITY_NEW;
  return TRUE;
}

gboolean
gh_store_agent_activity_admit(GhStore *store, const GhAgentActivityEvent *event,
    const gchar *wrap_id, GhStoreDisposition disposition,
    GhStoreAgentActivityResult *out_result, GError **error)
{
  /* DM owns wrap/rumor seen IDs; MLS owns its enclosing ratchet transaction. */
  if (!store || !event || event->backend != GH_AGENT_ACTIVITY_NIP17 || !wrap_id ||
      event->type < GH_AGENT_ACTIVITY_TURN || event->type > GH_AGENT_ACTIVITY_PLAN ||
      event->live_until.present || event->mls_epoch.present || !event->room_key ||
      !event->request_id || !event->wire_type || disposition < GH_STORE_DISPOSITION_DROP ||
      disposition > GH_STORE_DISPOSITION_VISIBLE) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID, "Invalid durable activity admission");
    return FALSE;
  }
  g_auto(GStrv) members = g_strsplit(event->room_key, ",", -1);
  if (!g_strv_contains((const gchar *const *)members, gh_store_get_account_pubkey(store))) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID, "Activity is not addressed to this store");
    return FALSE;
  }
  Admission args = { .event = event, .wrap_id = wrap_id, .disposition = disposition };
  if (!gh_store_transaction(store, admit, &args, error))
    return FALSE;
  if (out_result)
    *out_result = args.result;
  return TRUE;
}

gboolean
gh_store_agent_activity_insert_mls(GhStore *store, const GhAgentActivityEvent *event,
    GhStoreDisposition disposition, gboolean *changed, GError **error)
{
  *changed = FALSE;
  if (!gh_store_get_transaction_depth(store) || event->backend != GH_AGENT_ACTIVITY_MLS ||
      !event->mls_epoch.present || event->request_id || event->live_until.present ||
      !g_strcmp0(event->wire_type, "reasoning")) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID, "Invalid MLS activity admission");
    return FALSE;
  }
  gboolean withdrawn;
  if (!gh_store_mls_is_withdrawn(store, event->room_key, event->event_id, &withdrawn, error))
    return FALSE;
  if (withdrawn)
    return TRUE;
  Admission args = { .event = event, .disposition = disposition };
  if (!insert_event(store, &args, error))
    return FALSE;
  *changed = args.inserted;
  return TRUE;
}

static void
row_free(GhStoreAgentActivityRow *row)
{
  g_free(row->author);
  g_free(row->root_id);
  g_free(row->event_id);
  g_free(row->raw_json);
  g_free(row);
}

static GPtrArray *
collect(GhStore *store, sqlite3_stmt *stmt, GError **error)
{
  if (!stmt)
    return NULL;
  g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func((GDestroyNotify)row_free);
  int rc;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    GhStoreAgentActivityRow *row = g_new0(GhStoreAgentActivityRow, 1);
    row->author = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));
    row->root_id = g_strdup((const gchar *)sqlite3_column_text(stmt, 1));
    row->event_id = g_strdup((const gchar *)sqlite3_column_text(stmt, 2));
    row->raw_json = g_strdup((const gchar *)sqlite3_column_text(stmt, 3));
    row->has_expires_at = sqlite3_column_type(stmt, 4) != SQLITE_NULL;
    row->expires_at = sqlite3_column_int64(stmt, 4);
    row->has_mls_epoch = sqlite3_column_type(stmt, 5) != SQLITE_NULL;
    row->mls_epoch = sqlite3_column_int64(stmt, 5);
    g_ptr_array_add(rows, row);
  }
  if (rc != SQLITE_DONE) {
    gh_store_set_sqlite_error(store, rc, "Reading durable activity", error);
    return NULL;
  }
  return g_steal_pointer(&rows);
}

#define ROWS "a.author,a.root_id,a.event_id,a.raw_json,a.expires_at,a.mls_epoch"
#define ALIVE(alias) "(" alias ".expires_at IS NULL OR " alias ".expires_at>?5)"
#define SAME_CHAIN(alias) alias ".backend=a.backend AND " alias ".room_key=a.room_key AND " \
    alias ".author=a.author AND " alias ".root_id=a.root_id"
/* Only DM permits provisional display, never from replacements of a root
 * known to seen but now missing (retention, forget, or policy drop). */
#define MAY_BE_PROVISIONAL "a.backend=1 AND NOT EXISTS(SELECT 1 FROM seen s WHERE s.ns=2 AND s.id=a.root_id)"
#define CHAIN_VISIBLE "((" MAY_BE_PROVISIONAL ") OR EXISTS(SELECT 1 FROM agent_activity_events r" \
  " WHERE " SAME_CHAIN("r") " AND r.event_id=a.root_id AND " ALIVE("r") "))"

GPtrArray *
gh_store_agent_activity_query_chain(GhStore *store, GhStoreBackend backend, const gchar *room_key,
    const gchar *author, const gchar *root_id, gint64 now, GError **error)
{
  g_autoptr(sqlite3_stmt) stmt = prepare(store,
    "SELECT " ROWS " FROM agent_activity_events a"
    " WHERE a.backend=?1 AND a.room_key=?2 AND a.author=?3 AND a.root_id=?4 AND " ALIVE("a")
    " AND " CHAIN_VISIBLE
    " ORDER BY a.created_at,a.event_id", BINDS(I(backend), T(room_key), T(author), T(root_id), I(now)), error);
  return collect(store, stmt, error);
}

GPtrArray *
gh_store_agent_activity_query_window(GhStore *store, GhStoreBackend backend, const gchar *room_key,
    gint64 first_second, gint64 last_second, gint64 now, GError **error)
{
  /* Start from the time index. A revision can only be an anchor when the
   * root is absent and it is the earliest surviving candidate in its chain. */
  g_autoptr(sqlite3_stmt) stmt = prepare(store,
    "WITH anchors AS (SELECT a.author,a.root_id FROM agent_activity_events a"
    " WHERE a.backend=?1 AND a.room_key=?2 AND a.created_at BETWEEN ?3 AND ?4 AND " ALIVE("a")
    " AND (a.event_id=a.root_id OR ((" MAY_BE_PROVISIONAL ") AND NOT EXISTS(SELECT 1"
    " FROM agent_activity_events earlier WHERE " SAME_CHAIN("earlier") " AND " ALIVE("earlier")
    " AND (earlier.created_at,earlier.event_id)<(a.created_at,a.event_id)))))"
    " SELECT " ROWS " FROM anchors k JOIN agent_activity_events a"
    " ON a.backend=?1 AND a.room_key=?2 AND a.author=k.author AND a.root_id=k.root_id"
    " WHERE " ALIVE("a") " ORDER BY a.author,a.root_id,a.created_at,a.event_id",
    BINDS(I(backend), T(room_key), I(first_second), I(last_second), I(now)), error);
  return collect(store, stmt, error);
}

GPtrArray *
gh_store_agent_activity_query_dm_turn(GhStore *store, const gchar *room_key, const gchar *author,
    const gchar *request_id, const gchar *turn_id, gint64 now, GError **error)
{
  g_autoptr(sqlite3_stmt) stmt = prepare(store,
    "WITH chains AS (SELECT DISTINCT a.root_id FROM agent_activity_events a"
    " WHERE a.backend=1 AND a.room_key=?1 AND a.author=?2 AND a.request_id=?3 AND a.turn_id=?4 AND " ALIVE("a") ")"
    " SELECT " ROWS " FROM chains k JOIN agent_activity_events a"
    " ON a.backend=1 AND a.room_key=?1 AND a.author=?2 AND a.root_id=k.root_id"
    " WHERE " ALIVE("a") " AND " CHAIN_VISIBLE " ORDER BY a.root_id,a.created_at,a.event_id",
    BINDS(T(room_key), T(author), T(request_id), T(turn_id), I(now)), error);
  return collect(store, stmt, error);
}
