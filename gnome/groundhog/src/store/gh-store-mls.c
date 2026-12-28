#include "gh-store-mls.h"
#include "gh-agent-event.h"
#include "gh-agent-activity-marmot.h"
#include "gh-store-agent-activity.h"

#include "gh-conversation-private.h"
#include "gh-mls-imeta.h"

#include <string.h>

#include <sqlite3.h>

#define MAX_PAGE 1000
/* Only application messages belong in a conversation. Commits (kind 445)
 * and Welcome wraps (kind 444) do not; poll definitions and votes do. */

struct _GhStoreMls {
  GObject parent_instance;
  GhStore *store;  /* borrowed; NULL once closed */
  gchar *account;
  GWeakRef model;  /* the GhConversationStore it is the MLS delegate of */
};

G_DEFINE_FINAL_TYPE(GhStoreMls, gh_store_mls, G_TYPE_OBJECT)

/* ---- Statements (as gh-store-nip29.c) --------------------------------------- */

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
  gh_store_set_sqlite_error(store, rc, "Preparing an encrypted-group statement", error);
  return NULL;
}

#define BIND(expr)                                                                  \
  G_STMT_START {                                                                    \
    int bind_rc_ = (expr);                                                          \
    if (bind_rc_ != SQLITE_OK) {                                                    \
      gh_store_set_sqlite_error(store, bind_rc_, "Binding an encrypted-group value", \
                                error);                                             \
      goto fail;                                                                    \
    }                                                                               \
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

static gboolean
invalid(GError **error, const gchar *message)
{
  g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID, message);
  return FALSE;
}

gboolean
gh_store_mls_withdraw_message(GhStore *store, const gchar *group, const gchar *id, GError **error)
{
  g_return_val_if_fail(gh_store_get_transaction_depth(store) > 0, FALSE);
  if (!gh_store_mls_mark_withdrawn(store, group, id, error))
    return FALSE;
  sqlite3_stmt *stmt = prepare(store,
    "DELETE FROM agent_activity_events WHERE backend=3 AND room_key=?1 AND event_id=?2", error);
  if (!stmt)
    return FALSE;
  BIND(bind_text(stmt, 1, group));
  BIND(bind_text(stmt, 2, id));
  gboolean ok = step_done(store, stmt, "Withdrawing encrypted group activity", error);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

static gboolean
legacy_visible(GhMessage *message)
{
  GhMarmotActivityRoute route = gh_agent_activity_marmot_decode(message, 0, NULL);
  return (route == GH_MARMOT_ACTIVITY_LEGACY || route == GH_MARMOT_ACTIVITY_OTHER) &&
    gh_agent_event_is_visible(gh_message_get_kind(message), gh_message_get_content(message));
}

/* ---- Rooms ----------------------------------------------------------------- */

gboolean
gh_store_mls_save_room(GhStore *store, const gchar *group_id_hex, const gchar *title,
                       gint64 *out_conversation_id, GError **error)
{
  g_return_val_if_fail(store != NULL, FALSE);
  g_autofree gchar *room_id = gh_message_mls_room_id(group_id_hex);
  if (!room_id)
    return invalid(error, "An MLS group id is lowercase hex");
  if (title && strnlen(title, 65536) > 65535)
    return invalid(error, "The group name is too long");
  gint64 conversation_id = 0;
  sqlite3_stmt *stmt = NULL;
  if (!gh_store_begin(store, error))
    return FALSE;
  if (!gh_store_ensure_conversation(store, GH_STORE_BACKEND_MLS, group_id_hex,
                                    GH_STORE_REQUEST_ACCEPTED, &conversation_id, error))
    goto fail;
  if (title) {
    stmt = prepare(store, "UPDATE conversations SET title = ?1 WHERE id = ?2", error);
    if (!stmt)
      goto fail;
    BIND(bind_text(stmt, 1, *title ? title : NULL));
    BIND(sqlite3_bind_int64(stmt, 2, conversation_id));
    if (!step_done(store, stmt, "Naming an encrypted group", error))
      goto fail;
    g_clear_pointer(&stmt, sqlite3_finalize);
  }
  if (!gh_store_commit(store, error))
    return FALSE;
  if (out_conversation_id)
    *out_conversation_id = conversation_id;
  return TRUE;
fail:
  sqlite3_finalize(stmt);
  gh_store_rollback(store);
  return FALSE;
}

static gboolean
check_open(GhStoreMls *self, GError **error)
{
  if (self->store)
    return TRUE;
  g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_STATE,
                      "The encrypted-group store is closed");
  return FALSE;
}

/* The conversation of an MLS room id ("mls:<hex>"); *found FALSE when it is
 * not stored. */
static gboolean
lookup_room(GhStore *store, const gchar *room_id, gboolean *found, gint64 *id, GError **error)
{
  *found = FALSE;
  *id = 0;
  g_autofree gchar *hex = NULL;
  if (!gh_message_mls_room_split(room_id, &hex))
    return TRUE;
  sqlite3_stmt *stmt = prepare(store,
    "SELECT id FROM conversations WHERE backend = 3 AND backend_key = ?1", error);
  if (!stmt)
    return FALSE;
  BIND(bind_text(stmt, 1, hex));
  gboolean ok = step_row(store, stmt, found, "Looking up an encrypted group", error);
  if (ok && *found)
    *id = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

static gboolean
message_row(GhStore *store, gint64 conversation_id, const gchar *message_id, gint64 *row,
            GError **error)
{
  *row = 0;
  sqlite3_stmt *stmt = prepare(store,
    "SELECT id FROM messages WHERE conversation_id = ?1 AND backend_msg_id = ?2 "
    "AND kind IN (?3, ?4, ?5, 1200, 1201, 1202)",
    error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
  BIND(bind_text(stmt, 2, message_id));
  BIND(sqlite3_bind_int(stmt, 3, GH_MESSAGE_MLS_KIND));
  BIND(sqlite3_bind_int(stmt, 4, GH_MESSAGE_MLS_POLL_KIND));
  BIND(sqlite3_bind_int(stmt, 5, GH_MESSAGE_MLS_POLL_VOTE_KIND));
  gboolean has_row = FALSE;
  gboolean ok = step_row(store, stmt, &has_row, "Looking up an encrypted-group message", error);
  if (ok && has_row)
    *row = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

/* ---- The delegate --------------------------------------------------------------- */

static gboolean
delegate_has_wrap(gpointer data, const gchar *wrap_id)
{
  (void)data;
  (void)wrap_id;
  return FALSE; /* kind-445 envelopes are deduplicated by libmarmot */
}

/* The seen set keys an MLS message by (group, id) (gh-store.h), and this
 * pre-check gets the id alone: T-admit (delegate_admit) is where a
 * duplicate within its group is recognized. */
static gboolean
delegate_has_rumor(gpointer data, const gchar *message_id)
{
  (void)data;
  (void)message_id;
  return FALSE;
}

/* T-admit of one decrypted group message (see the header). */
gboolean
gh_store_mls_admit_message(GhStore *store, GhMessage *message, const gchar *wrap_id,
                           GhMessageDisposition disposition, GhConversationCommit *commit,
                           GError **error)
{
  if (!gh_message_is_mls(message) || gh_message_get_kind(message) == 1009 ||
      g_strcmp0(gh_message_get_account(message), gh_store_get_account_pubkey(store)) != 0)
    return invalid(error, "Not an encrypted-group message of this account");
  const gboolean own = gh_message_is_self(message);
  const gchar *room_id = gh_message_get_room_id(message);
  guint64 epoch = 0;
  gboolean has_epoch = gh_message_get_mls_epoch(message, &epoch);
  g_auto(GStrv) media_ids = has_epoch ? gh_mls_imeta_dup_file_ids(message) : NULL;
  GhStoreMessage m = {
    .backend = GH_STORE_BACKEND_MLS,
    .backend_key = gh_message_get_group_id(message),
    .backend_msg_id = gh_message_get_rumor_id(message),
    .sender_pubkey = gh_message_get_sender(message),
    .kind = gh_message_get_kind(message),
    .created_at = gh_message_get_created_at(message),
    .direction = own ? GH_STORE_DIRECTION_OUT : GH_STORE_DIRECTION_IN,
    .body = gh_message_get_content(message),
    .raw_json = gh_message_get_rumor_json(message),
    .expires_at = gh_message_get_expires_at(message),
    .unread = !own && disposition == GH_MESSAGE_INCLUDE && !gh_agent_event_is_kind(gh_message_get_kind(message)),
    .social_hidden = disposition == GH_MESSAGE_HIDE_RETAIN,
    .drop = disposition == GH_MESSAGE_DROP,
    .request_state = GH_STORE_REQUEST_ACCEPTED,
    .has_mls_epoch = has_epoch,
    .mls_epoch = epoch,
    .media_ids = (const gchar *const *)media_ids,
  };
  GhStoreAdmitResult result = GH_STORE_ADMIT_DUPLICATE;
  gint64 row = 0, conversation_id = 0;
  gboolean found = FALSE;
  if (!gh_store_begin(store, error))
    return FALSE;
  if (!gh_store_admit(store, &m, &result, &row, error) ||
      !lookup_room(store, room_id, &found, &conversation_id, error))
    goto fail;
  commit->duplicate = result == GH_STORE_ADMIT_DUPLICATE;
  /* A duplicate may still be stored (a send stored its message first). */
  if (found && result == GH_STORE_ADMIT_DUPLICATE &&
      !message_row(store, conversation_id, m.backend_msg_id, &row, error))
    goto fail;
  if (found && row > 0) {
    if (!legacy_visible(message))
      commit->hidden = TRUE;
    GhStoreReadMove move = !own ? GH_STORE_READ_RECOUNT
                           : !wrap_id ? GH_STORE_READ_LISTED
                           : result == GH_STORE_ADMIT_STORED ? GH_STORE_READ_REPLY
                           : GH_STORE_READ_RECOUNT;
    gint64 seq = 0;
    if (!gh_store_message_seq(store, row, &seq, error) ||
        (disposition == GH_MESSAGE_INCLUDE &&
         !gh_store_read_state_update(store, conversation_id, move, row, seq, &commit->unread,
                                     error)))
      goto fail;
    commit->seq = seq;
    commit->hidden = commit->hidden || disposition != GH_MESSAGE_INCLUDE;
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
  (void)classifier;
  GhStoreMls *self = data;
  return check_open(self, error) && gh_store_mls_admit_message(self->store, message, wrap_id,
                                                             disposition, commit, error);
}

static gboolean
delegate_mark_read(gpointer data, GhConversation *conversation, GhMessage *last_read,
                   GError **error)
{
  GhStoreMls *self = data;
  if (!check_open(self, error))
    return FALSE;
  GhStore *store = self->store;
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  g_autofree gchar *group = NULL;
  if (!gh_message_mls_room_split(room_id, &group))
    return invalid(error, "Invalid encrypted room id");
  if (gh_store_try_queue_read_marker(store, GH_STORE_BACKEND_MLS, group,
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
       !gh_store_read_state_update(store, conversation_id, GH_STORE_READ_LISTED, row,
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
  return gh_store_mls_reset_latest(data, conversation, error);
}

static guint poll_history_restored;

static gboolean
read_visible_polls(GhStore *store, GPtrArray *polls, GError **error)
{
  const gchar *account = gh_store_get_account_pubkey(store);
  sqlite3_stmt *stmt = prepare(store,
    "SELECT c.backend_key,m.raw_json FROM messages m JOIN conversations c ON c.id=m.conversation_id "
    "WHERE c.backend=3 AND m.social_hidden=0 AND m.kind IN (?1,?2) "
    "ORDER BY CASE WHEN m.kind=?1 THEN 0 ELSE 1 END,m.created_at,m.backend_msg_id", error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int(stmt, 1, GH_MESSAGE_MLS_POLL_KIND));
  BIND(sqlite3_bind_int(stmt, 2, GH_MESSAGE_MLS_POLL_VOTE_KIND));
  for (;;) {
    gboolean row = FALSE;
    if (!step_row(store, stmt, &row, "Reading visible group polls", error))
      goto fail;
    if (!row)
      break;
    GhMessage *message = gh_message_new_from_mls(account, (const gchar *)sqlite3_column_text(stmt, 0),
                                                (const gchar *)sqlite3_column_text(stmt, 1), NULL);
    if (message)
      g_ptr_array_add(polls, message);
  }
  sqlite3_finalize(stmt);
  return TRUE;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

static gboolean
delegate_reload(gpointer data, GhConversationStore *model, GError **error)
{
  GhStoreMls *self = data;
  g_autoptr(GPtrArray) polls = g_ptr_array_new_with_free_func(g_object_unref);
  if (!gh_store_mls_attach(self, model, 0, error) || !read_visible_polls(self->store, polls, error))
    return FALSE;
  g_signal_emit(self, poll_history_restored, 0, polls);
  return TRUE;
}

static GPtrArray *
activity_load_from(GhStore *store, const gchar *room, gint64 first, gint64 last, gint64 now,
                   GhConversationStore *model, GhConversationAdmission *filter, GError **error)
{
  g_autoptr(GPtrArray) events = g_ptr_array_new_with_free_func((GDestroyNotify)gh_agent_activity_event_free);
  g_autofree gchar *group = NULL;
  if (!gh_message_mls_room_split(room, &group))
    return g_steal_pointer(&events);
  g_autoptr(GPtrArray) rows = gh_store_agent_activity_query_window(store,
    GH_STORE_BACKEND_MLS, group, first, last, now, error);
  if (!rows)
    return NULL;
  for (guint i = 0; i < rows->len; i++) {
    const GhStoreAgentActivityRow *row = rows->pdata[i];
    if (!row->has_mls_epoch || row->mls_epoch < 0)
      continue;
    g_autoptr(GhMessage) message = gh_message_new_from_mls(gh_store_get_account_pubkey(store), group, row->raw_json, NULL);
    if (!message || g_strcmp0(row->author, gh_message_get_sender(message)) ||
        g_strcmp0(row->event_id, gh_message_get_rumor_id(message)))
      continue;
    g_autoptr(GhAgentActivityEvent) event = NULL;
    if (gh_agent_activity_marmot_decode(message, row->mls_epoch, &event) != GH_MARMOT_ACTIVITY_LEDGER ||
        g_strcmp0(row->root_id, event->root_id))
      continue;
    gboolean withdrawn;
    if (!gh_store_mls_is_withdrawn(store, group, row->event_id, &withdrawn, error))
      return NULL;
    if (withdrawn)
      continue;
    GhMessageDisposition disposition = GH_MESSAGE_INCLUDE;
    if (filter) {
      g_set_object(&filter->message, message);
      filter->disposition = GH_MESSAGE_INCLUDE;
      if (!gh_conversation_admission_classify(filter, error))
        return NULL;
      disposition = filter->disposition;
    } else if (!gh_conversation_store_classify(model, message, &disposition, error)) {
      return NULL;
    }
    if (disposition == GH_MESSAGE_INCLUDE)
      g_ptr_array_add(events, g_steal_pointer(&event));
  }
  return g_steal_pointer(&events);
}

static GPtrArray *
activity_window(gpointer data, const gchar *room, gint64 first, gint64 last,
                gint64 now, GError **error)
{
  GhStoreMls *self = data;
  if (!check_open(self, error))
    return NULL;
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  if (!model)
    return NULL;
  now = gh_clock_get_unix(gh_store_get_clock(self->store));
  return activity_load_from(self->store, room, first, last, now, model, NULL, error);
}

typedef struct {
  const GhAgentActivityWindow *window;
  GCancellable *cancel;
  GhConversationAdmission *filter;
  GhAgentActivityReadDone done;
  gpointer data;
  GHashTable *projection;
} MlsActivityRead;

static gboolean
read_activity_window(GhStore *store, gpointer data, GError **error)
{
  MlsActivityRead *read = data;
  if (g_cancellable_set_error_if_cancelled(read->cancel, error))
    return FALSE;
  const GhAgentActivityWindow *window = read->window;
  gint64 now = gh_clock_get_unix(gh_store_get_clock(store));
  g_autoptr(GPtrArray) events = activity_load_from(store, window->room, window->first,
                                                   window->last, now, NULL, read->filter, error);
  if (!events)
    return FALSE;
  read->projection = gh_agent_activity_read_projection(window, events, TRUE, NULL, NULL,
                                                        now, read->cancel, error);
  return read->projection != NULL;
}

static void
activity_read_done(gpointer data, const GError *error)
{
  MlsActivityRead *read = data;
  read->done(read->projection, error, read->data);
}

static void
activity_read_free(gpointer data)
{
  MlsActivityRead *read = data;
  gh_conversation_admission_free(read->filter);
  g_clear_pointer(&read->projection, g_hash_table_unref);
  g_free(read);
}

static gboolean
activity_try_read(gpointer data, const GhAgentActivityWindow *window, GCancellable *cancel,
                  GhAgentActivityReadDone done, gpointer done_data)
{
  GhStoreMls *self = data;
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  if (!model || !gh_store_has_worker(self->store))
    return FALSE;
  MlsActivityRead *read = g_new0(MlsActivityRead, 1);
  read->window = window;
  read->cancel = cancel;
  read->filter = gh_conversation_admission_capture(model, TRUE);
  read->done = done;
  read->data = done_data;
  gh_store_submit_read(self->store, read_activity_window, activity_read_done, read,
                       activity_read_free);
  return TRUE;
}

static const GhAgentActivityStorage activity_storage = { .window = activity_window, .try_read = activity_try_read };

typedef struct {
  gchar *group;
  gint64 first, last;
  GVariant *rows;
  GhStoreMls *delegate;
  GhConversationDeparturesDone done;
  gpointer data;
  GDestroyNotify destroy;
} DepartureRead;

static gboolean
read_departures(GhStore *store, gpointer data, GError **error)
{
  DepartureRead *read = data;
  read->rows = gh_store_mls_load_departures(store, read->group, read->first, read->last,
                                            GH_STORE_MLS_DEPARTURE_LIMIT, error);
  return read->rows != NULL;
}

static void
finish_departures(gpointer data, const GError *error)
{
  DepartureRead *read = data;
  g_autoptr(GError) retired = NULL;
  if (!error)
    check_open(read->delegate, &retired);
  read->done(read->rows, error ? error : retired, read->data);
}

static void
free_departures(gpointer data)
{
  DepartureRead *read = data;
  read->destroy(read->data);
  g_clear_pointer(&read->rows, g_variant_unref);
  g_object_unref(read->delegate);
  g_free(read->group);
  g_free(read);
}

static void
delegate_load_departures(gpointer data, const gchar *room, gint64 first, gint64 last,
                         GhConversationDeparturesDone done, gpointer user_data, GDestroyNotify destroy)
{
  GhStoreMls *self = data;
  g_autofree gchar *group = NULL;
  g_autoptr(GError) error = NULL;
  if (!check_open(self, &error) || !gh_message_mls_room_split(room, &group)) {
    done(NULL, error, user_data);
    destroy(user_data);
    return;
  }
  DepartureRead *read = g_new0(DepartureRead, 1);
  *read = (DepartureRead){ g_steal_pointer(&group), first, last, NULL, g_object_ref(self),
    done, user_data, destroy };
  if (gh_store_has_worker(self->store)) {
    gh_store_submit_read(self->store, read_departures, finish_departures, read, free_departures);
    return;
  }
  read_departures(self->store, read, &error);
  finish_departures(read, error);
  free_departures(read);
}

static const GhConversationReloadOps group_reload_ops;

static const GhConversationDelegate mls_delegate = {
  .activity = &activity_storage,
  .load_departures = delegate_load_departures,
  .has_wrap = delegate_has_wrap,
  .has_rumor = delegate_has_rumor,
  .admit = delegate_admit,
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

static gboolean
read_older_rows(GhStore *store, gint64 conversation_id, const gchar *group_hex,
                Place *cursor, gboolean latest, guint limit, GPtrArray *messages,
                gboolean *out_more, GError **error)
{
  const gint64 now = gh_clock_get_unix(gh_store_get_clock(store));
  sqlite3_stmt *stmt = prepare(store,
    "SELECT created_at, backend_msg_id, raw_json, expires_at, seq, mls_epoch FROM messages "
    "WHERE conversation_id = ?1 AND social_hidden = 0 AND kind IN (?6, ?7, ?8, 1201, 1202) "
    "AND (?2 = 0 OR created_at < ?3 OR "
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
    BIND(sqlite3_bind_int(stmt, 6, GH_MESSAGE_MLS_KIND));
    BIND(sqlite3_bind_int(stmt, 7, GH_MESSAGE_MLS_POLL_KIND));
    BIND(sqlite3_bind_int(stmt, 8, GH_MESSAGE_MLS_POLL_VOTE_KIND));
    guint rows = 0;
    more = FALSE;
    while (TRUE) {
      gboolean has_row = FALSE;
      if (!step_row(store, stmt, &has_row, "Reading stored encrypted-group messages", error))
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
      GhMessage *message = gh_message_new_from_mls(gh_store_get_account_pubkey(store), group_hex,
        (const gchar *)sqlite3_column_text(stmt, 2), &bad);
      if (!message) {
        g_warning("Groundhog skipped a stored encrypted-group message that failed "
                  "verification: %s", bad->message);
        continue;
      }
      if (!legacy_visible(message)) {
        g_object_unref(message);
        continue;
      }
      gh_message_set_expires_at(message, expires_at);
      gh_message_set_seq(message, (guint64)MAX(sqlite3_column_int64(stmt, 4), 0));
      /* Its files again, with the epoch stored when it arrived (W25); a row
       * from before has none, and its files show but can't be opened. */
      gboolean has_epoch = sqlite3_column_type(stmt, 5) == SQLITE_INTEGER &&
                           sqlite3_column_int64(stmt, 5) >= 0;
      if (gh_message_get_kind(message) == GH_MESSAGE_MLS_KIND)
        gh_mls_imeta_describe(message, group_hex, has_epoch,
                              has_epoch ? (guint64)sqlite3_column_int64(stmt, 5) : 0);
      /* Withdrawn when the group resolved a conflict (nostrc-xrza). */
      gboolean withdrawn = FALSE;
      if (!gh_store_mls_is_withdrawn(store, group_hex, gh_message_get_rumor_id(message),
                                     &withdrawn, error)) {
        g_object_unref(message);
        goto fail;
      }
      gh_message_set_withdrawn(message, withdrawn);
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
  if (!step_row(store, stmt, &has_row, "Reading an encrypted group", error))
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

static gboolean
restore_room(GhStoreMls *self, GhConversationStore *model, gint64 conversation_id,
             const gchar *group_hex, GhConversation *conversation, guint limit,
             gboolean reset, guint *out_listed, GError **error)
{
  g_autofree gchar *room_id = gh_message_mls_room_id(group_hex);
  *out_listed = 0;
  if (!room_id)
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
  gboolean ok = read_older_rows(self->store, conversation_id, group_hex, &cursor, !conversation,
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
list_history_rooms(GhStore *store, GArray *ids, GPtrArray *groups, GError **error)
{
  sqlite3_stmt *stmt = prepare(store,
    "SELECT id, backend_key FROM conversations c WHERE backend = 3 AND ("
    "EXISTS (SELECT 1 FROM messages m WHERE m.conversation_id = c.id "
      "AND m.kind IN (?1, ?2, ?3, 1201, 1202)) OR "
    "EXISTS (SELECT 1 FROM mls_departures d WHERE d.conversation_id = c.id)) "
    "ORDER BY last_activity DESC, backend_key", error);
  if (!stmt)
    return FALSE;
  if (sqlite3_bind_int(stmt, 1, GH_MESSAGE_MLS_KIND) != SQLITE_OK ||
      sqlite3_bind_int(stmt, 2, GH_MESSAGE_MLS_POLL_KIND) != SQLITE_OK ||
      sqlite3_bind_int(stmt, 3, GH_MESSAGE_MLS_POLL_VOTE_KIND) != SQLITE_OK) {
    gh_store_set_sqlite_error(store, SQLITE_ERROR, "Binding an encrypted-group value", error);
    sqlite3_finalize(stmt);
    return FALSE;
  }
  while (TRUE) {
    gboolean has_row = FALSE;
    if (!step_row(store, stmt, &has_row, "Listing encrypted groups", error)) {
      sqlite3_finalize(stmt);
      return FALSE;
    }
    if (!has_row)
      break;
    gint64 id = sqlite3_column_int64(stmt, 0);
    g_array_append_val(ids, id);
    g_ptr_array_add(groups, column_text(stmt, 1));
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
  GPtrArray *pages, *polls;
  GhStoreMls *adapter;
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
  reload->adapter = g_object_ref(backend);
  reload->polls = g_ptr_array_new_with_free_func(g_object_unref);
  reload->listed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
  reload->pages = g_ptr_array_new_with_free_func(group_reload_page_free);
  for (guint i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(model)); i++) {
    g_autoptr(GhConversation) room = g_list_model_get_item(G_LIST_MODEL(model), i);
    if (gh_conversation_get_backend(room) != GH_CONVERSATION_BACKEND_MLS)
      continue;
    const gchar *id = gh_conversation_get_room_id(room);
    g_hash_table_insert(reload->listed, g_strdup(id), g_steal_pointer(&room));
  }
  return reload;
}

static gboolean
group_reload_read_room(GhStore *store, GroupReload *reload, gint64 id, const gchar *room_id,
                       GError **error)
{
  g_autofree gchar *group = NULL;
  if (!gh_message_mls_room_split(room_id, &group))
    return invalid(error, "Invalid encrypted room id");
  GroupReloadPage *page = g_new0(GroupReloadPage, 1);
  page->room_id = g_strdup(room_id);
  page->messages = g_ptr_array_new_with_free_func(g_object_unref);
  g_ptr_array_add(reload->pages, page);
  return read_older_rows(store, id, group, &page->floor, TRUE, GH_STORE_MLS_PAGE_SIZE,
                         page->messages, &page->more, error) &&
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
    g_autofree gchar *room = gh_message_mls_room_id(rooms->pdata[i]);
    if (!room)
      return invalid(error, "Invalid encrypted room id");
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
  return read_visible_polls(store, reload->polls, error);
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
  if (gh_conversation_store_reload_is_current(model, binding, cancel))
    g_signal_emit(reload->adapter, poll_history_restored, 0, reload->polls);
}

static void
group_reload_free(gpointer data)
{
  GroupReload *reload = data;
  g_hash_table_unref(reload->listed);
  g_ptr_array_unref(reload->pages);
  g_ptr_array_unref(reload->polls);
  g_object_unref(reload->adapter);
  g_free(reload);
}

static const GhConversationReloadOps group_reload_ops = {
  .capture = group_reload_capture,
  .read = group_reload_read,
  .project = group_reload_project,
  .destroy = group_reload_free,
};

gboolean
gh_store_mls_attach(GhStoreMls *self, GhConversationStore *model, guint page_size,
                    GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_MLS(self), FALSE);
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(model), FALSE);
  if (!check_open(self, error))
    return FALSE;
  GhStore *store = self->store;
  guint limit = page_size ? MIN(page_size, MAX_PAGE) : GH_STORE_MLS_PAGE_SIZE;
  if (!gh_conversation_store_set_backend_delegate(model, GH_CONVERSATION_BACKEND_MLS,
                                                  self->account, &mls_delegate,
                                                  g_object_ref(self), g_object_unref)) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_STATE,
                        "The conversation list belongs to another account");
    return FALSE;
  }
  g_weak_ref_set(&self->model, model);
  gh_agent_activity_model_invalidate(gh_conversation_store_get_activity(model), NULL);
  g_autoptr(GArray) ids = g_array_new(FALSE, FALSE, sizeof(gint64));
  g_autoptr(GPtrArray) groups = g_ptr_array_new_with_free_func(g_free);
  if (!list_history_rooms(store, ids, groups, error))
    return FALSE;
  for (guint i = 0; i < ids->len; i++) {
    guint listed = 0;
    if (!restore_room(self, model, g_array_index(ids, gint64, i), g_ptr_array_index(groups, i),
                      NULL, limit, TRUE, &listed, error))
      return FALSE;
  }
  return TRUE;
}

gboolean
gh_store_mls_load_older(GhStoreMls *self, GhConversation *conversation, guint limit,
                        guint *out_loaded, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_MLS(self), FALSE);
  g_return_val_if_fail(GH_IS_CONVERSATION(conversation), FALSE);
  if (out_loaded)
    *out_loaded = 0;
  if (!check_open(self, error))
    return FALSE;
  if (limit == 0 || limit > MAX_PAGE)
    return invalid(error, "A page holds 1 to 1000 messages");
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  g_autofree gchar *hex = NULL;
  if (!model || gh_conversation_store_lookup(model, room_id) != conversation ||
      !gh_message_mls_room_split(room_id, &hex))
    return invalid(error, "The encrypted group is not listed by the attached model");
  gboolean found = FALSE;
  gint64 id = 0;
  if (!lookup_room(self->store, room_id, &found, &id, error))
    return FALSE;
  if (!found) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND,
                        "No such encrypted group");
    return FALSE;
  }
  guint listed = 0;
  if (!restore_room(self, model, id, hex, conversation, limit, FALSE, &listed, error))
    return FALSE;
  if (out_loaded)
    *out_loaded = listed;
  return TRUE;
}

static gboolean
read_newer_rows(GhStore *store, gint64 id, const gchar *hex, gint64 at, const gchar *edge_id,
                guint limit, GPtrArray *messages, gboolean *out_more, GError **error)
{
  sqlite3_stmt *stmt = prepare(store,
    "SELECT raw_json, expires_at, seq, mls_epoch FROM messages "
    "WHERE conversation_id = ?1 AND social_hidden = 0 AND kind IN (?4, ?5, ?6, 1201, 1202) "
    "AND (created_at > ?2 OR (created_at = ?2 AND backend_msg_id > ?3)) "
    "ORDER BY created_at ASC, backend_msg_id ASC", error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, id));
  BIND(sqlite3_bind_int64(stmt, 2, at));
  BIND(bind_text(stmt, 3, edge_id));
  BIND(sqlite3_bind_int(stmt, 4, GH_MESSAGE_MLS_KIND));
  BIND(sqlite3_bind_int(stmt, 5, GH_MESSAGE_MLS_POLL_KIND));
  BIND(sqlite3_bind_int(stmt, 6, GH_MESSAGE_MLS_POLL_VOTE_KIND));
  gboolean more = FALSE;
  gint64 now = gh_clock_get_unix(gh_store_get_clock(store));
  while (TRUE) {
    gboolean has_row = FALSE;
    if (!step_row(store, stmt, &has_row, "Reading newer encrypted-group messages", error))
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
    GhMessage *message = gh_message_new_from_mls(gh_store_get_account_pubkey(store), hex,
      (const gchar *)sqlite3_column_text(stmt, 0), &bad);
    if (!message) {
      g_warning("Groundhog skipped a stored encrypted-group message that failed verification: %s",
                bad ? bad->message : "invalid message");
      continue;
    }
    if (!legacy_visible(message)) {
      g_object_unref(message);
      continue;
    }
    gh_message_set_expires_at(message, expires_at);
    gh_message_set_seq(message, (guint64)MAX(sqlite3_column_int64(stmt, 2), 0));
    gboolean has_epoch = sqlite3_column_type(stmt, 3) == SQLITE_INTEGER &&
                         sqlite3_column_int64(stmt, 3) >= 0;
    if (gh_message_get_kind(message) == GH_MESSAGE_MLS_KIND)
      gh_mls_imeta_describe(message, hex, has_epoch,
                             has_epoch ? (guint64)sqlite3_column_int64(stmt, 3) : 0);
    gboolean withdrawn = FALSE;
    if (!gh_store_mls_is_withdrawn(store, hex, gh_message_get_rumor_id(message),
                                   &withdrawn, error)) {
      g_object_unref(message);
      goto fail;
    }
    gh_message_set_withdrawn(message, withdrawn);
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
gh_store_mls_load_newer(GhStoreMls *self, GhConversation *conversation, guint limit,
                        guint *out_loaded, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_MLS(self), FALSE);
  g_return_val_if_fail(GH_IS_CONVERSATION(conversation), FALSE);
  if (out_loaded)
    *out_loaded = 0;
  if (!check_open(self, error))
    return FALSE;
  if (limit == 0 || limit > MAX_PAGE)
    return invalid(error, "Invalid page size");
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  g_autofree gchar *hex = NULL;
  if (!model || gh_conversation_store_lookup(model, room_id) != conversation ||
      !gh_message_mls_room_split(room_id, &hex))
    return invalid(error, "The encrypted group is not listed by the attached model");
  gint64 at = 0, id = 0;
  const gchar *edge_id = NULL;
  gboolean found = FALSE;
  if (!gh_conversation_get_newer_cursor(conversation, &at, &edge_id) ||
      !lookup_room(self->store, room_id, &found, &id, error))
    return FALSE;
  if (!found)
    return invalid(error, "No such encrypted group");
  g_autoptr(GPtrArray) messages = g_ptr_array_new_with_free_func(g_object_unref);
  gboolean more = FALSE;
  if (!read_newer_rows(self->store, id, hex, at, edge_id, limit, messages, &more, error))
    return FALSE;
  gh_conversation_window_add_newer(conversation, messages, more);
  if (out_loaded)
    *out_loaded = messages->len;
  return TRUE;
}

gboolean
gh_store_mls_reset_latest(GhStoreMls *self, GhConversation *conversation, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_MLS(self), FALSE);
  g_return_val_if_fail(GH_IS_CONVERSATION(conversation), FALSE);
  if (!check_open(self, error))
    return FALSE;
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  g_autofree gchar *hex = NULL;
  if (!model || gh_conversation_store_lookup(model, room_id) != conversation ||
      !gh_message_mls_room_split(room_id, &hex))
    return invalid(error, "The encrypted group is not listed by the attached model");
  gint64 id = 0;
  gboolean found = FALSE;
  if (!lookup_room(self->store, room_id, &found, &id, error))
    return FALSE;
  if (!found)
    return invalid(error, "No such encrypted group");
  guint listed = 0;
  return restore_room(self, model, id, hex, NULL, GH_CONVERSATION_WINDOW_OPEN,
                      TRUE, &listed, error);
}

typedef struct {
  GTask *task;
  GhConversation *conversation;
  GhStoreMlsPageDirection direction;
  gchar *room_id, *hex, *floor_id, *edge_id;
  gint64 floor_at, edge_at, pin;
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
  if (!gh_store_find_conversation(store, GH_STORE_BACKEND_MLS, page->hex, &id, error))
    return FALSE;
  page->messages = g_ptr_array_new_with_free_func(g_object_unref);
  if (page->direction == GH_STORE_MLS_PAGE_NEWER)
    return read_newer_rows(store, id, page->hex, page->edge_at, page->edge_id,
                           page->limit, page->messages, &page->more, error);
  gboolean latest = page->direction == GH_STORE_MLS_PAGE_LATEST;
  if (!latest)
    page->cursor = (Place){ TRUE, page->floor_at, g_strdup(page->floor_id) };
  return read_older_rows(store, id, page->hex, &page->cursor, latest, page->limit,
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
  GhStoreMls *self = g_task_get_source_object(page->task);
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  gint64 floor_at = 0, edge_at = 0;
  const gchar *floor_id = NULL, *edge_id = NULL;
  gh_conversation_get_floor(page->conversation, &floor_at, &floor_id);
  gh_conversation_get_newer_cursor(page->conversation, &edge_at, &edge_id);
  if (!self->store || !model || g_strcmp0(gh_conversation_store_get_account(model), self->account) ||
      gh_conversation_store_lookup(model, page->room_id) != page->conversation ||
      (page->direction != GH_STORE_MLS_PAGE_NEWER &&
       (floor_at != page->floor_at || g_strcmp0(floor_id, page->floor_id))) ||
      (page->direction != GH_STORE_MLS_PAGE_OLDER &&
       (edge_at != page->edge_at || g_strcmp0(edge_id, page->edge_id))) ||
      (page->direction == GH_STORE_MLS_PAGE_LATEST &&
       (page->read_seq != gh_conversation_get_read_seq(page->conversation) ||
        page->unread != gh_conversation_get_unread_count(page->conversation) ||
        page->pin != gh_conversation_get_pinned_rank(page->conversation) ||
        page->count != g_list_model_get_n_items(G_LIST_MODEL(page->conversation))))) {
    g_task_return_new_error(page->task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "The encrypted-group window changed before history arrived");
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
  case GH_STORE_MLS_PAGE_OLDER:
    gh_conversation_window_add_older(page->conversation, page->messages,
      page->more && page->cursor.has, page->cursor.created_at, page->cursor.id);
    break;
  case GH_STORE_MLS_PAGE_NEWER:
    gh_conversation_window_add_newer(page->conversation, page->messages, page->more);
    break;
  case GH_STORE_MLS_PAGE_LATEST:
    project_room(model, page->room_id, page->messages, &page->state, &page->cursor,
                 page->more, TRUE);
    break;
  }
  g_task_return_boolean(page->task, TRUE);
}

static void
page_free(gpointer data)
{
  RoomPage *page = data;
  g_object_unref(page->task);
  g_object_unref(page->conversation);
  g_free(page->room_id);
  g_free(page->hex);
  g_free(page->floor_id);
  g_free(page->edge_id);
  g_free(page->cursor.id);
  group_state_clear(&page->state);
  g_clear_pointer(&page->messages, g_ptr_array_unref);
  g_free(page);
}

gboolean
gh_store_mls_try_page_worker(GhStoreMls *self, GhConversation *conversation,
                             GhStoreMlsPageDirection direction, guint limit,
                             GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_return_val_if_fail(GH_IS_STORE_MLS(self) && GH_IS_CONVERSATION(conversation), FALSE);
  if (!gh_store_has_worker(self->store))
    return FALSE;
  g_autoptr(GTask) task = g_task_new(self, cancel, callback, data);
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  g_autofree gchar *hex = NULL;
  if (!limit || limit > MAX_PAGE || !model ||
      gh_conversation_store_lookup(model, room_id) != conversation ||
      !gh_message_mls_room_split(room_id, &hex)) {
    g_task_return_new_error(task, GH_STORE_ERROR, GH_STORE_ERROR_INVALID,
                            "Invalid encrypted-group history scope");
    return TRUE;
  }
  gint64 floor_at = 0, edge_at = 0;
  const gchar *floor_id = NULL, *edge_id = NULL;
  gboolean has_floor = gh_conversation_get_floor(conversation, &floor_at, &floor_id);
  gboolean has_edge = gh_conversation_get_newer_cursor(conversation, &edge_at, &edge_id);
  if ((direction == GH_STORE_MLS_PAGE_OLDER && !has_floor) ||
      (direction == GH_STORE_MLS_PAGE_NEWER && !has_edge)) {
    g_task_return_boolean(task, TRUE);
    return TRUE;
  }
  RoomPage *page = g_new0(RoomPage, 1);
  page->task = g_steal_pointer(&task);
  page->conversation = g_object_ref(conversation);
  page->direction = direction;
  page->room_id = g_strdup(room_id);
  page->hex = g_steal_pointer(&hex);
  page->floor_id = g_strdup(floor_id);
  page->floor_at = floor_at;
  page->edge_id = g_strdup(edge_id);
  page->edge_at = edge_at;
  page->pin = gh_conversation_get_pinned_rank(conversation);
  page->read_seq = gh_conversation_get_read_seq(conversation);
  page->unread = gh_conversation_get_unread_count(conversation);
  page->count = g_list_model_get_n_items(G_LIST_MODEL(conversation));
  page->limit = direction == GH_STORE_MLS_PAGE_LATEST ? GH_CONVERSATION_WINDOW_OPEN : limit;
  gh_store_submit_read(self->store, read_page, page_done, page, page_free);
  return TRUE;
}

/* ---- Object ---------------------------------------------------------------------- */

GhStoreMls *
gh_store_mls_new(GhStore *store)
{
  g_return_val_if_fail(store != NULL, NULL);
  GhStoreMls *self = g_object_new(GH_TYPE_STORE_MLS, NULL);
  self->store = store;
  self->account = g_strdup(gh_store_get_account_pubkey(store));
  return self;
}

void
gh_store_mls_close(GhStoreMls *self)
{
  g_return_if_fail(GH_IS_STORE_MLS(self));
  self->store = NULL;
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  g_weak_ref_set(&self->model, NULL);
  if (model)
    gh_conversation_store_clear_backend_delegate(model, GH_CONVERSATION_BACKEND_MLS, self);
}

static void
gh_store_mls_finalize(GObject *object)
{
  GhStoreMls *self = GH_STORE_MLS(object);
  g_weak_ref_clear(&self->model);
  g_free(self->account);
  G_OBJECT_CLASS(gh_store_mls_parent_class)->finalize(object);
}

static void
gh_store_mls_class_init(GhStoreMlsClass *klass)
{
  G_OBJECT_CLASS(klass)->finalize = gh_store_mls_finalize;
  poll_history_restored = g_signal_new("poll-history-restored", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_PTR_ARRAY);
}

static void
gh_store_mls_init(GhStoreMls *self)
{
  g_weak_ref_init(&self->model, NULL);
}
