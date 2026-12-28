#include "gh-store-conversations.h"
#include "gh-store-drafts.h"
#include "gh-store-agent-activity.h"
#include "gh-agent-activity-dm.h"

#include "gh-conversation-private.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <sqlite3.h>

enum { SIGNAL_DRAFT_CHANGED, N_SIGNALS };
static guint signals[N_SIGNALS];

/* The legacy GhNip17Seen file (gh-nip17-inbox.c). */
#define SEEN_MAGIC "groundhog-nip17-seen 1 "
#define SEEN_LINE  67 /* "w ", "r " or "x " + 64 hex + "\n" */
/* A canonical room id: at most sender + GH_MESSAGE_MAX_RECIPIENTS pubkeys. */
#define MAX_ROOM_ID ((GH_MESSAGE_MAX_RECIPIENTS + 1) * 65 - 1)

struct _GhStoreConversations {
  GObject parent_instance;
  GhStore *store;  /* borrowed; NULL once closed */
  gchar *account;
  GWeakRef model;  /* the GhConversationStore it was attached to */
  GhMessagePolicy *policy;
};

G_DEFINE_FINAL_TYPE(GhStoreConversations, gh_store_conversations, G_TYPE_OBJECT)

/* ---- Statements ------------------------------------------------------------- */

static gboolean
check_open(GhStoreConversations *self, GError **error)
{
  if (self->store)
    return TRUE;
  g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_STATE,
                      "The conversation store is closed");
  return FALSE;
}

/* If SQLite abandoned the caller's transaction (disk full, I/O error),
 * nothing may run as if it were still open: each statement would autocommit
 * a fragment of an atomic operation. */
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
  gh_store_set_sqlite_error(store, rc, "Preparing a conversation statement", error);
  return NULL;
}

#define BIND(expr)                                                              \
  G_STMT_START {                                                                \
    int bind_rc_ = (expr);                                                      \
    if (bind_rc_ != SQLITE_OK) {                                                \
      gh_store_set_sqlite_error(store, bind_rc_, "Binding a conversation value", error); \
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

/* ---- Rooms and read state ------------------------------------------------------ */

static gboolean
is_hex64(const gchar *s)
{
  for (guint i = 0; i < 64; i++)
    if (!g_ascii_isdigit(s[i]) && (s[i] < 'a' || s[i] > 'f'))
      return FALSE;
  return TRUE;
}

/* A canonical NIP-17 room id of the account: sorted, unique lowercase hex
 * pubkeys joined by ',', one of them the account (gh_message_get_room_id()). */
static gboolean
check_room(GhStoreConversations *self, const gchar *room_id, GError **error)
{
  gsize len = room_id ? strnlen(room_id, MAX_ROOM_ID + 1) : 0;
  gboolean ok = len > 0 && len <= MAX_ROOM_ID && len % 65 == 64;
  gboolean has_account = FALSE;
  for (gsize off = 0; ok && off < len; off += 65) {
    ok = is_hex64(room_id + off) && (off + 64 == len || room_id[off + 64] == ',') &&
         (off == 0 || strncmp(room_id + off - 65, room_id + off, 64) < 0);
    has_account = has_account || strncmp(room_id + off, self->account, 64) == 0;
  }
  if (ok && has_account)
    return TRUE;
  g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID,
                      "Not a NIP-17 room of this account");
  return FALSE;
}

/* The stored room's id; *found FALSE when it is not stored. */
static gboolean
lookup_room(GhStore *store, const gchar *room_id, gboolean *found, gint64 *id,
            GError **error)
{
  *found = FALSE;
  *id = 0;
  sqlite3_stmt *stmt = prepare(store,
    "SELECT id FROM conversations WHERE backend = 1 AND backend_key = ?1", error);
  if (!stmt)
    return FALSE;
  BIND(bind_text(stmt, 1, room_id));
  gboolean ok = step_row(store, stmt, found, "Looking up a conversation", error);
  if (ok && *found)
    *id = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

/* Whether the stored room is blocked (request_state BLOCKED); FALSE when it
 * is not stored. */
static gboolean
room_blocked(GhStore *store, const gchar *room_id, gboolean *blocked, GError **error)
{
  *blocked = FALSE;
  sqlite3_stmt *stmt = prepare(store,
    "SELECT request_state FROM conversations WHERE backend = 1 AND backend_key = ?1", error);
  if (!stmt)
    return FALSE;
  BIND(bind_text(stmt, 1, room_id));
  gboolean found = FALSE;
  gboolean ok = step_row(store, stmt, &found, "Reading a conversation's block", error);
  if (ok && found)
    *blocked = sqlite3_column_int64(stmt, 0) == GH_STORE_REQUEST_BLOCKED;
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

/* A checked one-to-one room names exactly one person to block. */
static const gchar *
direct_peer(const gchar *account, const gchar *room_id, gchar peer[65])
{
  if (strlen(room_id) != 129)
    return NULL;
  const gchar *other = strncmp(room_id, account, 64) == 0 ? room_id + 65 : room_id;
  memcpy(peer, other, 64);
  peer[64] = '\0';
  return peer;
}

static gboolean
sender_blocked(GhStore *store, const gchar *sender, gboolean *blocked, GError **error)
{
  sqlite3_stmt *stmt = prepare(store,
    "SELECT 1 FROM contacts WHERE pubkey = ?1 AND blocked != 0", error);
  if (!stmt)
    return FALSE;
  BIND(bind_text(stmt, 1, sender));
  gboolean ok = step_row(store, stmt, blocked, "Reading a sender's block", error);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

static gboolean
set_direct_peer_block(GhStore *store, const gchar *account, const gchar *room_id, gboolean blocked,
                      GError **error)
{
  gchar peer[65];
  if (!direct_peer(account, room_id, peer))
    return TRUE;
  sqlite3_stmt *stmt = prepare(store, blocked
    ? "INSERT INTO contacts (pubkey, blocked) VALUES (?1, 1) "
      "ON CONFLICT(pubkey) DO UPDATE SET blocked = 1"
    : "UPDATE contacts SET blocked = 0 WHERE pubkey = ?1", error);
  if (!stmt)
    return FALSE;
  BIND(bind_text(stmt, 1, peer));
  gboolean ok = step_done(store, stmt, blocked ? "Blocking a sender" : "Unblocking a sender", error);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

/* A stored message's place in the message order. */
typedef struct {
  gboolean has;
  gint64 row;         /* messages.id */
  gint64 created_at;
  gchar *id;          /* backend_msg_id (the rumor id) */
} Place;

static void
place_clear(Place *place)
{
  g_clear_pointer(&place->id, g_free);
  memset(place, 0, sizeof *place);
}

static void
place_set(Place *place, gint64 row, gint64 created_at, const gchar *id)
{
  gchar *copy = g_strdup(id);
  place_clear(place);
  place->has = TRUE;
  place->row = row;
  place->created_at = created_at;
  place->id = copy;
}


/* The stored row of the room's message rumor_id; 0 when not stored. */
static gboolean
find_message_row(GhStore *store, const gchar *room_id, const gchar *rumor_id,
                 gint64 *out_row, GError **error)
{
  *out_row = 0;
  sqlite3_stmt *stmt = prepare(store,
    "SELECT m.id FROM messages m JOIN conversations c ON c.id = m.conversation_id "
    "WHERE c.backend = 1 AND c.backend_key = ?1 AND m.backend_msg_id = ?2", error);
  if (!stmt)
    return FALSE;
  BIND(bind_text(stmt, 1, room_id));
  BIND(bind_text(stmt, 2, rumor_id));
  gboolean has_row = FALSE;
  gboolean ok = step_row(store, stmt, &has_row, "Looking up a message", error);
  if (ok && has_row)
    *out_row = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

/* The read state after a stored message (see GhStoreReadState): an own
 * message accepts a message request and moves the read state (replying
 * implies having read what came before). One written on this device (its
 * local echo, wrap_id NULL, whether new or stored by T-enqueue) reads what
 * had arrived before it and sorts before it; one another device wrote,
 * first delivered now (stored), moves the reply boundary; a relay's copy of
 * an own message already stored changes nothing. The unread count follows.
 * It never lifts a block: only writing from this device does, in T-enqueue
 * (gh_store_enqueue()), which stored the message before its local echo gets
 * here. A self-copy a relay delivers (replayed, older, or written on another
 * device, which knows nothing of this device's block, P8) leaves the room
 * blocked. With keep_read (unread history not listed yet, nostrc-xn4b) the
 * local echo moves nothing: the unread count is recounted. */
static gboolean
admit_read_state(GhStore *store, const gchar *room_id, gint64 message_row, gint64 seq,
                 GhMessage *message, const gchar *wrap_id, gboolean stored_now,
                 gboolean keep_read, gint64 *out_unread, GError **error)
{
  gboolean found = FALSE;
  gint64 conversation_id = 0;
  if (!lookup_room(store, room_id, &found, &conversation_id, error))
    return FALSE;
  if (!found) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND, "No such conversation");
    return FALSE;
  }
  GhStoreReadMove move = GH_STORE_READ_RECOUNT;
  gboolean ok = TRUE;
  if (gh_message_is_self(message)) {
    move = !wrap_id ? (keep_read ? GH_STORE_READ_RECOUNT : GH_STORE_READ_LISTED)
           : stored_now ? GH_STORE_READ_REPLY : GH_STORE_READ_RECOUNT;
    sqlite3_stmt *stmt = prepare(store,
      "UPDATE conversations SET request_state = 0 WHERE id = ?1 AND request_state = 1", error);
    ok = stmt && sqlite3_bind_int64(stmt, 1, conversation_id) == SQLITE_OK &&
         step_done(store, stmt, "Accepting a conversation", error);
    sqlite3_finalize(stmt);
  }
  return ok && gh_store_read_state_update(store, conversation_id, move, message_row, seq,
                                          out_unread, error);
}

/* ---- The delegate ---------------------------------------------------------------- */

static gboolean
seen_contains(GhStoreConversations *self, GhStoreSeenNs ns, const gchar *id)
{
  if (!self->store || !id)
    return FALSE;
  gboolean seen = FALSE;
  g_autoptr(GError) error = NULL;
  if (gh_store_seen_contains(self->store, ns, id, &seen, &error))
    return seen;
  /* Not seen: the caller unwraps, and the commit then fails the same way,
   * so the wrap is deferred rather than lost. A malformed id is never seen. */
  if (!g_error_matches(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID))
    g_warning("Groundhog could not read the seen set: %s", error->message);
  return FALSE;
}

static gboolean
delegate_has_wrap(gpointer data, const gchar *wrap_id)
{
  return seen_contains(data, GH_STORE_SEEN_WRAP, wrap_id);
}

static gboolean
delegate_has_rumor(gpointer data, const gchar *rumor_id)
{
  return seen_contains(data, GH_STORE_SEEN_RUMOR, rumor_id);
}

static gboolean
delegate_has_rejected(gpointer data, const gchar *wrap_id)
{
  return seen_contains(data, GH_STORE_SEEN_REJECTED_WRAP, wrap_id);
}

static gboolean
delegate_add_rejected(gpointer data, const gchar *wrap_id, GError **error)
{
  GhStoreConversations *self = data;
  return check_open(self, error) &&
         gh_store_seen_add(self->store, GH_STORE_SEEN_REJECTED_WRAP, wrap_id, error);
}

/* The room name is bounded in the store; a longer subject is cut at a
 * character boundary (the message keeps it whole). */
static gchar *
bounded_title(const gchar *subject)
{
  if (!subject)
    return NULL;
  gsize len = strnlen(subject, GH_STORE_MAX_TITLE + 1);
  if (len <= GH_STORE_MAX_TITLE)
    return g_strdup(subject);
  const gchar *end = subject + GH_STORE_MAX_TITLE;
  while (end > subject && ((guchar)*end & 0xc0) == 0x80)
    end--;
  return g_strndup(subject, end - subject);
}

/* A message from someone else in a blocked room (G18): its wrap and rumor
 * ids are recorded as seen, so it is neither unwrapped nor offered again,
 * and nothing of it is stored. */
static gboolean
admit_blocked(GhStore *store, GhMessage *message, const gchar *wrap_id, GError **error)
{
  return (!wrap_id || gh_store_seen_add(store, GH_STORE_SEEN_WRAP, wrap_id, error)) &&
         gh_store_seen_add(store, GH_STORE_SEEN_RUMOR, gh_message_get_rumor_id(message), error);
}

/* T-admit (see the header): one transaction for the message, its room, its
 * seen keys and the room's read state. */
static gboolean
persist_admission(GhStore *store, GhMessage *message, const gchar *wrap_id,
                  GhMessageDisposition disposition, GhConversationCommit *commit, GError **error)
{
  if (g_strcmp0(gh_message_get_account(message), gh_store_get_account_pubkey(store)) != 0) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID,
                        "The message belongs to another account");
    return FALSE;
  }
  const gboolean own = gh_message_is_self(message);
  const gchar *room_id = gh_message_get_room_id(message);
  g_autofree gchar *title = bounded_title(gh_message_get_subject(message));
  GhStoreMessage m = {
    .backend = GH_STORE_BACKEND_NIP17,
    .backend_key = room_id,
    .backend_msg_id = gh_message_get_rumor_id(message),
    .wrap_id = wrap_id,
    .sender_pubkey = gh_message_get_sender(message),
    .kind = gh_message_get_kind(message),
    .created_at = gh_message_get_created_at(message),
    .direction = own ? GH_STORE_DIRECTION_OUT : GH_STORE_DIRECTION_IN,
    .body = gh_message_get_content(message),
    .raw_json = gh_message_get_rumor_json(message),
    .expires_at = gh_message_get_expires_at(message),
    .title = title,
    .participants = gh_message_get_participants(message),
    .unread = !own && disposition == GH_MESSAGE_INCLUDE,
    .social_hidden = disposition == GH_MESSAGE_HIDE_RETAIN,
    .drop = disposition == GH_MESSAGE_DROP,
    .request_state = own ? GH_STORE_REQUEST_ACCEPTED : GH_STORE_REQUEST_PENDING,
  };
  GhStoreAdmitResult result = GH_STORE_ADMIT_DUPLICATE;
  gint64 message_row = 0;
  if (!gh_store_begin(store, error))
    return FALSE;
  if (!own) {
    gboolean blocked = FALSE;
    if (!room_blocked(store, room_id, &blocked, error) ||
        (!blocked && !sender_blocked(store, m.sender_pubkey, &blocked, error)))
      goto fail;
    if (blocked) {
      if (!admit_blocked(store, message, wrap_id, error))
        goto fail;
      commit->hidden = TRUE;
      return gh_store_commit(store, error);
    }
  }
  if (!gh_store_admit(store, &m, &result, &message_row, error))
    goto fail;
  commit->duplicate = result == GH_STORE_ADMIT_DUPLICATE;
  /* A duplicate may still be a stored message (e.g. the outbox stored it
   * before this local echo); otherwise it was recorded as seen only. */
  if (result == GH_STORE_ADMIT_DUPLICATE &&
      !find_message_row(store, room_id, m.backend_msg_id, &message_row, error))
    goto fail;
  if (message_row > 0) {
    gint64 seq = 0;
    if (!gh_store_message_seq(store, message_row, &seq, error) ||
        (disposition == GH_MESSAGE_INCLUDE &&
         !admit_read_state(store, room_id, message_row, seq, message, wrap_id,
                           result == GH_STORE_ADMIT_STORED, commit->keep_read,
                           &commit->unread, error)))
      goto fail;
    commit->seq = seq;
    /* Someone else's message in a blocked room returned above. An own one
     * is stored; the local echo of a message this device wrote is listed,
     * since its T-enqueue lifted the block, while a relay's self-copy in a
     * room that is still blocked stays unlisted with it. */
    gboolean blocked = FALSE;
    if (!room_blocked(store, room_id, &blocked, error))
      goto fail;
    commit->hidden = blocked || disposition != GH_MESSAGE_INCLUDE;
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
  GhStoreConversations *self = data;
  return check_open(self, error) &&
    persist_admission(self->store, message, wrap_id, disposition, commit, error);
}

typedef struct {
  GhConversationAdmission *admission;
  GhStoreConversations *delegate; /* owner context only; close clears its store */
  gboolean check_visible;
} InboxAdmission;

static gboolean
run_admission(GhStore *store, gpointer data, GError **error)
{
  InboxAdmission *job = data;
  GhConversationAdmission *admission = job->admission;
  gboolean ok = persist_admission(store, admission->message, admission->wrap_id,
                           admission->disposition, &admission->commit, error);
  job->check_visible = ok && !admission->commit.hidden;
  return ok;
}

static gboolean
check_admission(GhStore *store, gpointer data, GError **error)
{
  InboxAdmission *job = data;
  GhConversationAdmission *a = job->admission;
  return !job->check_visible ||
    gh_store_revalidate_admission(store, GH_STORE_BACKEND_NIP17,
      gh_message_get_room_id(a->message), gh_message_get_rumor_id(a->message),
      a->commit.seq, &a->commit.hidden, &a->commit.unread, error);
}

static void
finish_admission(gpointer data, const GError *error)
{
  InboxAdmission *job = data;
  g_autoptr(GError) closed = NULL;
  if (!error)
    check_open(job->delegate, &closed);
  gh_conversation_admission_done(job->admission, error ? error : closed);
}

static void
inbox_admission_free(gpointer data)
{
  InboxAdmission *job = data;
  gh_conversation_admission_free(job->admission);
  g_object_unref(job->delegate);
  g_free(job);
}

static gboolean
submit_admission(gpointer data, GhConversationAdmission *admission)
{
  GhStoreConversations *self = data;
  if (!gh_store_has_worker(self->store))
    return FALSE;
  InboxAdmission *job = g_new(InboxAdmission, 1);
  *job = (InboxAdmission){ admission, g_object_ref(self),
    FALSE };
  gh_store_submit_checked(self->store, run_admission, check_admission,
                          finish_admission, job, inbox_admission_free);
  return TRUE;
}

/* The stored row of @message in the room, or with @newest and none, the
 * room's newest stored message; 0 when neither. */
static gboolean
room_message_row(GhStore *store, gint64 conversation_id, GhMessage *message, gboolean newest,
                 gint64 *out_row, GError **error)
{
  *out_row = 0;
  static const char *const queries[] = {
    "SELECT id FROM messages WHERE conversation_id = ?1 AND backend_msg_id = ?2",
    "SELECT id FROM messages WHERE conversation_id = ?1 AND social_hidden = 0 "
    "ORDER BY created_at DESC, backend_msg_id DESC LIMIT 1",
  };
  sqlite3_stmt *stmt = NULL;
  for (guint i = 0; i < (newest ? 2u : 1u) && *out_row == 0; i++) {
    stmt = prepare(store, queries[i], error);
    if (!stmt)
      return FALSE;
    BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
    if (i == 0)
      BIND(bind_text(stmt, 2, gh_message_get_rumor_id(message)));
    gboolean has_row = FALSE;
    if (!step_row(store, stmt, &has_row, "Looking up a message", error))
      goto fail;
    if (has_row)
      *out_row = sqlite3_column_int64(stmt, 0);
    g_clear_pointer(&stmt, sqlite3_finalize);
  }
  return TRUE;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

/* Mark read or unread (gh_conversation_mark_read()/_unread()) in one
 * transaction; read state is local only (P8). */
static gboolean
persist_read_move(GhStoreConversations *self, GhConversation *conversation, GhMessage *message,
                  GhStoreReadMove move, GError **error)
{
  if (!check_open(self, error))
    return FALSE;
  GhStore *store = self->store;
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  if (gh_store_try_queue_read_marker(store, GH_STORE_BACKEND_NIP17, room_id,
      gh_message_get_rumor_id(message), move,
      (gint64)MIN(gh_conversation_get_read_seq(conversation), (guint64)G_MAXINT64)))
    return TRUE;
  gboolean found = FALSE;
  gint64 conversation_id = 0, row = 0;
  if (!gh_store_begin(store, error))
    return FALSE;
  if (!lookup_room(store, gh_conversation_get_room_id(conversation), &found,
                   &conversation_id, error))
    goto fail;
  if (!found) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND, "No such conversation");
    goto fail;
  }
  /* Read: the listed newest message, or (not stored) the newest stored one;
   * a read position only moves forward. Unread: exactly that message. */
  if (!room_message_row(store, conversation_id, message, move == GH_STORE_READ_LISTED, &row,
                        error))
    goto fail;
  if (row > 0 &&
      !gh_store_read_state_update(store, conversation_id, move, row,
                                  (gint64)MIN(gh_conversation_get_read_seq(conversation),
                                              (guint64)G_MAXINT64),
                                  NULL, error))
    goto fail;
  return gh_store_commit(store, error);

fail:
  gh_store_rollback(store);
  return FALSE;
}

static gboolean
delegate_mark_read(gpointer data, GhConversation *conversation, GhMessage *last_read,
                   GError **error)
{
  return persist_read_move(data, conversation, last_read, GH_STORE_READ_LISTED, error);
}

static gboolean
delegate_mark_unread(gpointer data, GhConversation *conversation, GhMessage *first_unread,
                     GError **error)
{
  return persist_read_move(data, conversation, first_unread, GH_STORE_READ_UNREAD, error);
}

static gboolean
delegate_accept(gpointer data, GhConversation *conversation, GError **error)
{
  GhStoreConversations *self = data;
  if (!check_open(self, error))
    return FALSE;
  GhStore *store = self->store;
  /* Only a request is accepted here; a blocked room stays blocked. */
  sqlite3_stmt *stmt = prepare(store,
    "UPDATE conversations SET request_state = 0 "
    "WHERE backend = 1 AND backend_key = ?1 AND request_state = 1", error);
  if (!stmt)
    return FALSE;
  BIND(bind_text(stmt, 1, gh_conversation_get_room_id(conversation)));
  gboolean ok = step_done(store, stmt, "Accepting a conversation", error);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

static gboolean
delegate_is_blocked(gpointer data, const gchar *room_id)
{
  GhStoreConversations *self = data;
  gboolean blocked = FALSE;
  g_autoptr(GError) error = NULL;
  if (!self->store || !check_room(self, room_id, NULL))
    return FALSE;
  if (!room_blocked(self->store, room_id, &blocked, &error))
    g_warning("Groundhog could not read a conversation's block: %s", error->message);
  return blocked;
}

static gboolean unblock_room(GhStoreConversations *self, const gchar *room_id, gboolean accept,
                             GError **error);

/* New Message to someone blocked (G18): starting a conversation accepts it. */
static gboolean
delegate_unblock(gpointer data, const gchar *room_id, GError **error)
{
  return unblock_room(data, room_id, TRUE, error);
}

static gboolean delegate_submit_open(gpointer data, const gchar *id, gboolean probe,
                                     gboolean restore, GTask *task);

static gboolean
delegate_reset_latest(gpointer data, GhConversation *conversation, GError **error)
{
  return gh_store_conversations_reset_latest(data, conversation, error);
}

static gboolean
delegate_reload(gpointer data, GhConversationStore *model, GError **error)
{
  return gh_store_conversations_attach(data, model, 0, error);
}

static gboolean
activity_policy(GhStoreConversations *self, const GhAgentActivityEvent *event,
                GhMessageDisposition *policy, GError **error)
{
  return check_open(self, error) && check_room(self, event->room_key, error) &&
    gh_message_policy_classify_event(self->policy, self->account, event->author,
      event->room_key, event->event_id, event->raw_json, NULL, policy, error);
}

static gboolean
persist_activity(GhStore *store, const GhAgentActivityEvent *event, const gchar *wrap,
                 GhMessageDisposition policy, gboolean *changed, gboolean *inserted, GError **error)
{
  gboolean blocked;
  if (!room_blocked(store, event->room_key, &blocked, error))
    return FALSE;
  GhStoreDisposition disposition = blocked || policy == GH_MESSAGE_DROP ? GH_STORE_DISPOSITION_DROP :
    policy == GH_MESSAGE_HIDE_RETAIN ? GH_STORE_DISPOSITION_RETAIN_HIDDEN : GH_STORE_DISPOSITION_VISIBLE;
  GhStoreAgentActivityResult result;
  if (!gh_store_agent_activity_admit(store, event, wrap, disposition, &result, error))
    return FALSE;
  *changed = result != GH_STORE_AGENT_ACTIVITY_DUPLICATE;
  *inserted = result == GH_STORE_AGENT_ACTIVITY_NEW;
  if (*changed && event->expires_at.present && disposition != GH_STORE_DISPOSITION_DROP)
    gh_store_note_committed_expiry(store, event->expires_at.value);
  return TRUE;
}

static gboolean
activity_admit(gpointer data, const GhAgentActivityEvent *event, const gchar *wrap,
               gboolean *changed, gboolean *inserted, GError **error)
{
  GhStoreConversations *self = data;
  GhMessageDisposition policy;
  return activity_policy(self, event, &policy, error) &&
    persist_activity(self->store, event, wrap, policy, changed, inserted, error);
}

typedef struct {
  const GhAgentActivityEvent *event;
  gchar *wrap;
  GhMessageDisposition policy;
  gboolean changed, inserted;
  GhAgentActivityWriteDone done;
  gpointer data;
} ActivityWrite;

static gboolean
run_activity_write(GhStore *store, gpointer data, GError **error)
{
  ActivityWrite *write = data;
  return persist_activity(store, write->event, write->wrap, write->policy,
                           &write->changed, &write->inserted, error);
}

static void
activity_write_done(gpointer data, const GError *error)
{
  ActivityWrite *write = data;
  write->done(write->changed, write->inserted, error, write->data);
}

static void
activity_write_free(gpointer data)
{
  ActivityWrite *write = data;
  g_free(write->wrap);
  g_free(write);
}

static gboolean
activity_submit(gpointer data, const GhAgentActivityEvent *event, const gchar *wrap,
                GhAgentActivityWriteDone done, gpointer done_data)
{
  GhStoreConversations *self = data;
  if (!gh_store_has_worker(self->store))
    return FALSE;
  GhMessageDisposition policy;
  g_autoptr(GError) error = NULL;
  if (!activity_policy(self, event, &policy, &error)) {
    done(FALSE, FALSE, error, done_data);
    return TRUE;
  }
  ActivityWrite *write = g_new0(ActivityWrite, 1);
  *write = (ActivityWrite){ event, g_strdup(wrap), policy, FALSE, FALSE, done, done_data };
  gh_store_submit(self->store, run_activity_write, activity_write_done, write, activity_write_free);
  return TRUE;
}

static GPtrArray *
activity_load_from(GhStore *store, const GhMessagePolicyClassifier *classifier,
              const gchar *room, const gchar *author,
              const gchar *request, const gchar *turn, const gchar *root, gint64 first, gint64 last,
              gint64 now, GError **error)
{
  gboolean blocked;
  if (!room_blocked(store, room, &blocked, error))
    return NULL;
  g_autoptr(GPtrArray) events = g_ptr_array_new_with_free_func((GDestroyNotify)gh_agent_activity_event_free);
  if (blocked)
    return g_steal_pointer(&events);
  now = gh_clock_get_unix(gh_store_get_clock(store));
  g_autoptr(GPtrArray) rows = root ?
    gh_store_agent_activity_query_chain(store, GH_STORE_BACKEND_NIP17, room, author, root, now, error) :
    turn ? gh_store_agent_activity_query_dm_turn(store, room, author, request, turn, now, error) :
    gh_store_agent_activity_query_window(store, GH_STORE_BACKEND_NIP17, room, first, last, now, error);
  if (!rows)
    return NULL;
  g_autoptr(GHashTable) hidden_roots = g_hash_table_new(g_str_hash, g_str_equal);
  guint invalid = 0;
  for (guint i = 0; i < rows->len; i++) {
    const GhStoreAgentActivityRow *row = rows->pdata[i];
    g_autoptr(GhAgentActivityEvent) event =
      gh_agent_activity_dm_parse(row->raw_json, row->author, gh_store_get_account_pubkey(store), NULL);
    GhMessageDisposition disposition = GH_MESSAGE_DROP;
    if (event && !g_strcmp0(event->room_key, room) &&
        !g_strcmp0(event->event_id, row->event_id) && !g_strcmp0(event->root_id, row->root_id)) {
      if (!gh_message_policy_classifier_classify_event(classifier, gh_store_get_account_pubkey(store),
          row->author, room, row->event_id, row->raw_json, &disposition, error))
        return NULL;
    } else {
      invalid++;
    }
    if (disposition != GH_MESSAGE_INCLUDE) {
      if (!g_strcmp0(row->event_id, row->root_id))
        g_hash_table_add(hidden_roots, row->root_id);
      continue;
    }
    g_ptr_array_add(events, g_steal_pointer(&event));
  }
  for (guint i = events->len; i > 0; i--)
    if (g_hash_table_contains(hidden_roots, ((GhAgentActivityEvent *)events->pdata[i - 1])->root_id))
      g_ptr_array_remove_index_fast(events, i - 1);
  if (invalid)
    g_debug("Groundhog skipped %u invalid stored private activity events", invalid);
  return g_steal_pointer(&events);
}

static GPtrArray *
activity_load(GhStoreConversations *self, const gchar *room, const gchar *author,
              const gchar *request, const gchar *turn, const gchar *root, gint64 first, gint64 last,
              gint64 now, GError **error)
{
  if (!check_open(self, error) || !check_room(self, room, error))
    return NULL;
  g_autoptr(GhMessagePolicyClassifier) classifier = gh_message_policy_capture_classifier(self->policy);
  return activity_load_from(self->store, classifier, room, author, request, turn, root,
                            first, last, now, error);
}

typedef struct {
  const GhAgentActivityWindow *window;
  GCancellable *cancel;
  GhMessagePolicyClassifier *classifier;
  GhStore *store; /* only set and used by the worker */
  GhAgentActivityReadDone done;
  gpointer data;
  GHashTable *projection;
} DmActivityRead;

static GPtrArray *
read_activity_turn(gpointer data, const gchar *room, const gchar *author, const gchar *request,
                   const gchar *turn, gint64 now, GError **error)
{
  DmActivityRead *read = data;
  return activity_load_from(read->store, read->classifier, room, author, request, turn, NULL,
                            0, 0, now, error);
}

static gboolean
read_activity_window(GhStore *store, gpointer data, GError **error)
{
  DmActivityRead *read = data;
  if (g_cancellable_set_error_if_cancelled(read->cancel, error))
    return FALSE;
  read->store = store;
  const GhAgentActivityWindow *window = read->window;
  gint64 now = gh_clock_get_unix(gh_store_get_clock(store));
  g_autoptr(GPtrArray) events = activity_load_from(store, read->classifier, window->room,
    NULL, NULL, NULL, NULL, window->first, window->last, now, error);
  if (!events)
    return FALSE;
  read->projection = gh_agent_activity_read_projection(window, events, FALSE, read_activity_turn,
                                                        read, now, read->cancel, error);
  return read->projection != NULL;
}

static void
activity_read_done(gpointer data, const GError *error)
{
  DmActivityRead *read = data;
  read->done(read->projection, error, read->data);
}

static void
activity_read_free(gpointer data)
{
  DmActivityRead *read = data;
  gh_message_policy_classifier_free(read->classifier);
  g_clear_pointer(&read->projection, g_hash_table_unref);
  g_free(read);
}

static gboolean
activity_try_read(gpointer data, const GhAgentActivityWindow *window, GCancellable *cancel,
                  GhAgentActivityReadDone done, gpointer done_data)
{
  GhStoreConversations *self = data;
  if (!gh_store_has_worker(self->store))
    return FALSE;
  DmActivityRead *read = g_new0(DmActivityRead, 1);
  read->window = window;
  read->cancel = cancel;
  read->classifier = gh_message_policy_capture_classifier(self->policy);
  read->done = done;
  read->data = done_data;
  gh_store_submit_read(self->store, read_activity_window, activity_read_done, read,
                       activity_read_free);
  return TRUE;
}

static GPtrArray *
activity_window(gpointer data, const gchar *room, gint64 first, gint64 last, gint64 now, GError **error)
{
  return activity_load(data, room, NULL, NULL, NULL, NULL, first, last, now, error);
}

static GPtrArray *
activity_turn(gpointer data, const gchar *room, const gchar *author, const gchar *request,
              const gchar *turn, gint64 now, GError **error)
{
  return activity_load(data, room, author, request, turn, NULL, 0, 0, now, error);
}

static GPtrArray *
activity_chain(gpointer data, const gchar *room, const gchar *author, const gchar *root,
               gint64 now, GError **error)
{
  return activity_load(data, room, author, NULL, NULL, root, 0, 0, now, error);
}

static const GhAgentActivityStorage activity_storage = {
  .window = activity_window, .chain = activity_chain, .turn = activity_turn, .admit = activity_admit,
  .submit = activity_submit, .try_read = activity_try_read,
};

static void
activity_invalidate(GhStoreConversations *self)
{
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  if (model && !g_strcmp0(gh_conversation_store_get_account(model), self->account))
    gh_agent_activity_model_invalidate(gh_conversation_store_get_activity(model), NULL);
}

static const GhConversationReloadOps dm_reload_ops;

static const GhConversationDelegate store_delegate = {
  .activity = &activity_storage,
  .has_wrap = delegate_has_wrap,
  .has_rumor = delegate_has_rumor,
  .admit = delegate_admit,
  .submit_admission = submit_admission,
  .has_rejected = delegate_has_rejected,
  .add_rejected = delegate_add_rejected,
  .mark_read = delegate_mark_read,
  .accept = delegate_accept,
  .is_blocked = delegate_is_blocked,
  .unblock = delegate_unblock,
  .submit_open = delegate_submit_open,
  .mark_unread = delegate_mark_unread,
  .reset_latest = delegate_reset_latest,
  .reload = delegate_reload,
  .reload_worker = &dm_reload_ops,
};

/* ---- Restore ------------------------------------------------------------------------ */

/* The room's durable state for GhConversationState. */
typedef struct {
  gint64 request_state;
  gchar *title;
  gint64 pinned_rank;
  gint64 timer_seconds;
  gint64 timer_changed_at;
  GhStoreReadState read;
} RoomState;

static void
room_state_clear(RoomState *state)
{
  g_clear_pointer(&state->title, g_free);
  gh_store_read_state_clear(&state->read);
}

static gboolean
load_room_state(GhStore *store, gint64 conversation_id, RoomState *state, GError **error)
{
  sqlite3_stmt *stmt = prepare(store,
    "SELECT request_state, title, pinned_rank, disappearing_s, timer_changed_at "
    "FROM conversations WHERE id = ?1", error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
  gboolean has_row = FALSE;
  if (!step_row(store, stmt, &has_row, "Reading a conversation", error))
    goto fail;
  if (!has_row) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND, "No such conversation");
    goto fail;
  }
  state->request_state = sqlite3_column_int64(stmt, 0);
  state->title = column_text(stmt, 1);
  state->pinned_rank = sqlite3_column_type(stmt, 2) == SQLITE_NULL
                         ? 0 : MAX(sqlite3_column_int64(stmt, 2), 1);
  state->timer_seconds = sqlite3_column_int64(stmt, 3);
  state->timer_changed_at = sqlite3_column_int64(stmt, 4);
  sqlite3_finalize(stmt);
  return gh_store_read_state_load(store, conversation_id, &state->read, error);
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

/* The model's view of a stored room's state (borrows from state). */
static GhConversationState
conversation_state(const RoomState *state, gboolean has_older, gint64 floor_created_at,
                   const gchar *floor_id)
{
  return (GhConversationState){
    .accepted = state->request_state == GH_STORE_REQUEST_ACCEPTED,
    .has_marker = state->read.has_marker,
    .marker_created_at = state->read.marker_created_at,
    .marker_id = state->read.marker_id,
    .subject = state->title,
    .unread = (guint)CLAMP(state->read.unread, 0, (gint64)G_MAXUINT),
    .has_older = has_older,
    .floor_created_at = floor_created_at,
    .floor_id = floor_id,
    .read_seq = (guint64)MAX(state->read.read_seq, 0),
    .has_reply = state->read.has_reply,
    .reply_created_at = state->read.reply_created_at,
    .reply_id = state->read.reply_id,
    .pinned_rank = state->pinned_rank,
    .timer_seconds = state->timer_seconds,
    .timer_changed_at = state->timer_changed_at,
  };
}

/* Rows a room keeps for delivery or bookkeeping but never lists as chat:
 * sent NIP-09 deletions (5), NIP-25 reactions (7) and MLS welcomes (444).
 * Their rumors are not messages, so parsing them would read as a failed
 * verification. */
#define NOT_CHAT_ROW "kind NOT IN (5, 7, 444)"

/* Value inputs only: this query is also used by the worker. */
static gboolean
read_older_rows(GhStore *store, const gchar *account, gint64 conversation_id, const gchar *room_id,
                Place *cursor, gboolean initial, guint limit, GPtrArray *messages,
                gboolean *out_more, GError **error)
{
  const gint64 now = gh_clock_get_unix(gh_store_get_clock(store));
  sqlite3_stmt *stmt = prepare(store,
    "SELECT created_at, backend_msg_id, raw_json, expires_at, seq FROM messages "
    "WHERE conversation_id = ?1 AND social_hidden = 0 AND " NOT_CHAT_ROW " AND (?2 = 0 OR created_at < ?3 OR "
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
    gboolean has_row = FALSE;
    more = FALSE;
    while (TRUE) {
      if (!step_row(store, stmt, &has_row, "Reading stored messages", error))
        goto fail;
      if (!has_row)
        break;
      if (++rows > limit) {
        more = TRUE; /* the extra row only tells that older ones exist */
        break;
      }
      place_set(cursor, 0, sqlite3_column_int64(stmt, 0),
                (const gchar *)sqlite3_column_text(stmt, 1));
      gint64 expires_at = sqlite3_column_int64(stmt, 3);
      if (expires_at > 0 && expires_at <= now)
        continue; /* expired; the purge (G07) deletes it */
      g_autoptr(GError) invalid = NULL;
      GhMessage *message = gh_message_new_from_rumor(account,
        (const gchar *)sqlite3_column_text(stmt, 2), &invalid);
      if (!message || g_strcmp0(gh_message_get_room_id(message), room_id) != 0) {
        g_warning("Groundhog skipped a stored message that failed verification: %s",
                  invalid ? invalid->message : "it belongs to another room");
        g_clear_object(&message);
        continue;
      }
      gh_message_set_expires_at(message, expires_at);
      gh_message_set_seq(message, (guint64)MAX(sqlite3_column_int64(stmt, 4), 0));
      g_ptr_array_add(messages, message);
    }
  } while (initial && messages->len == 0 && more);
  sqlite3_finalize(stmt);
  *out_more = more;
  return TRUE;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

typedef struct {
  gchar *room_id;
  GPtrArray *messages;
  RoomState state;
  Place cursor;
  gboolean more, has_draft;
} RestoredRoom;

static void
restored_room_free(gpointer data)
{
  RestoredRoom *room = data;
  g_free(room->room_id);
  g_clear_pointer(&room->messages, g_ptr_array_unref);
  room_state_clear(&room->state);
  place_clear(&room->cursor);
  g_free(room);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(RestoredRoom, restored_room_free)

static RestoredRoom *
read_restored_room(GhStore *store, gint64 id, const gchar *room_id, guint limit,
                   const gchar *floor, gint64 floor_at, GError **error)
{
  g_autoptr(RestoredRoom) page = g_new0(RestoredRoom, 1);
  page->room_id = g_strdup(room_id);
  page->messages = g_ptr_array_new_with_free_func(g_object_unref);
  if (floor)
    place_set(&page->cursor, 0, floor_at, floor);
  if (!read_older_rows(store, gh_store_get_account_pubkey(store), id, room_id,
                       &page->cursor, !floor, limit, page->messages, &page->more, error))
    return NULL;
  if (!floor && !page->messages->len) {
    g_autofree gchar *draft = NULL;
    if (!gh_store_get_draft(store, id, &draft, error))
      return NULL;
    page->has_draft = draft != NULL;
  }
  if (!load_room_state(store, id, &page->state, error))
    return NULL;
  return g_steal_pointer(&page);
}

static guint
project_restored_room(GhStoreConversations *self, GhConversationStore *model,
                      RestoredRoom *page, gboolean initial, gboolean reset)
{
  const gchar *room_id = page->room_id;
  GhConversation *existing = gh_conversation_store_lookup(model, room_id);
  if (initial && page->messages->len == 0) {
    if (!page->has_draft && !gh_conversation_store_is_explicitly_opened(model, room_id)) {
      if (existing)
        gh_conversation_store_remove(model, room_id);
      return 0;
    }
    if (existing)
      gh_conversation_window_clear(existing);
    else {
      g_auto(GStrv) members = g_strsplit(room_id, ",", -1);
      g_autoptr(GhConversation) empty = gh_conversation_new_for_room(self->account,
        (const gchar *const *)members, 0);
      gh_conversation_store_restore_empty(model, empty);
    }
  } else if (reset && existing) {
    gh_conversation_window_clear(existing);
  }
  GhConversationState restored = conversation_state(&page->state, page->more && page->cursor.has,
                                                     page->cursor.created_at, page->cursor.id);
  GhConversation *listed = gh_conversation_store_restore(model, room_id, page->messages, &restored);
  if (listed)
    gh_conversation_window_enable(listed);
  return page->messages->len;
}

static gboolean
restore_room(GhStoreConversations *self, GhConversationStore *model, gint64 conversation_id,
             const gchar *room_id, GhConversation *conversation, guint limit,
             gboolean reset, guint *out_listed, GError **error)
{
  const gchar *floor = NULL;
  gint64 floor_at = 0;
  *out_listed = 0;
  if (conversation && !gh_conversation_get_floor(conversation, &floor_at, &floor))
    return TRUE;
  g_autoptr(RestoredRoom) page = read_restored_room(self->store, conversation_id, room_id,
                                                   limit, floor, floor_at, error);
  if (!page)
    return FALSE;
  *out_listed = project_restored_room(self, model, page, !conversation, reset);
  return TRUE;
}

static gboolean
bind_conversation_delegate(GhStoreConversations *self, GhConversationStore *model, GError **error)
{
  if (!check_open(self, error))
    return FALSE;
  GhStore *store = self->store;
  if (!self->policy) {
    self->policy = gh_message_policy_new(self->account);
  }
  if (!gh_message_policy_is_loaded(self->policy) && !gh_message_policy_load(self->policy, store, error)) {
    GhConversationDelegate failed = store_delegate;
    failed.activity = NULL;
    failed.policy = self->policy;
    gh_conversation_store_set_account(model, self->account, &failed,
                                      g_object_ref(self), g_object_unref);
    g_weak_ref_set(&self->model, model);
    return FALSE;
  }
  GhConversationDelegate delegate = store_delegate;
  delegate.policy = self->policy;
  gh_conversation_store_set_account(model, self->account, &delegate,
                                    g_object_ref(self), g_object_unref);
  g_weak_ref_set(&self->model, model);

  return TRUE;
}

static gboolean
list_restorable_rooms(GhStore *store, GArray *ids, GPtrArray *rooms, GError **error)
{
  sqlite3_stmt *stmt = prepare(store,
    "SELECT id, backend_key FROM conversations c WHERE backend = 1 AND request_state != 2 AND "
    "(EXISTS (SELECT 1 FROM messages m WHERE m.conversation_id = c.id) OR c.draft IS NOT NULL) "
    "ORDER BY last_activity DESC, backend_key", error);
  if (!stmt)
    return FALSE;
  gboolean has_row = FALSE;
  while (TRUE) {
    if (!step_row(store, stmt, &has_row, "Listing conversations", error)) {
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

gboolean
gh_store_conversations_attach(GhStoreConversations *self, GhConversationStore *model,
                              guint page_size, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(model), FALSE);
  if (!bind_conversation_delegate(self, model, error))
    return FALSE;
  guint limit = page_size ? MIN(page_size, GH_STORE_CONVERSATIONS_MAX_PAGE_SIZE)
                          : GH_STORE_CONVERSATIONS_PAGE_SIZE;
  g_autoptr(GArray) ids = g_array_new(FALSE, FALSE, sizeof(gint64));
  g_autoptr(GPtrArray) rooms = g_ptr_array_new_with_free_func(g_free);
  if (!list_restorable_rooms(self->store, ids, rooms, error))
    return FALSE;
  for (guint i = 0; i < ids->len; i++) {
    guint listed = 0;
    if (!restore_room(self, model, g_array_index(ids, gint64, i),
                      g_ptr_array_index(rooms, i), NULL, limit, TRUE, &listed, error))
      return FALSE;
  }
  return TRUE;
}

typedef struct {
  GTask *task;
  GPtrArray *pages;
  gint64 owner_changes;
} StartupRestore;

static void
startup_restore_free(gpointer data)
{
  StartupRestore *restore = data;
  g_object_unref(restore->task);
  g_clear_pointer(&restore->pages, g_ptr_array_unref);
  g_free(restore);
}

static gboolean
read_dm_snapshots(GhStore *store, GPtrArray *pages, GError **error)
{
  g_autoptr(GArray) ids = g_array_new(FALSE, FALSE, sizeof(gint64));
  g_autoptr(GPtrArray) rooms = g_ptr_array_new_with_free_func(g_free);
  if (!list_restorable_rooms(store, ids, rooms, error))
    return FALSE;
  for (guint i = 0; i < ids->len; i++) {
    RestoredRoom *page = read_restored_room(store, g_array_index(ids, gint64, i), rooms->pdata[i],
                                            GH_STORE_CONVERSATIONS_PAGE_SIZE, NULL, 0, error);
    if (!page)
      return FALSE;
    g_ptr_array_add(pages, page);
  }
  return TRUE;
}

static gboolean
read_startup_restore(GhStore *store, gpointer data, GError **error)
{
  StartupRestore *restore = data;
  restore->pages = g_ptr_array_new_with_free_func(restored_room_free);
  return read_dm_snapshots(store, restore->pages, error);
}

typedef struct {
  GhStoreConversations *adapter; /* only consulted on the owner context */
  GPtrArray *pages;
} DmReload;

static gpointer
dm_reload_capture(gpointer backend, GhConversationStore *model)
{
  (void)model;
  DmReload *reload = g_new0(DmReload, 1);
  reload->adapter = g_object_ref(backend);
  reload->pages = g_ptr_array_new_with_free_func(restored_room_free);
  return reload;
}

static gboolean
dm_reload_read(GhStore *store, gpointer data, GError **error)
{
  return read_dm_snapshots(store, ((DmReload *)data)->pages, error);
}

static void
dm_reload_project(GhConversationStore *model, gpointer data, guint64 binding, GCancellable *cancel)
{
  DmReload *reload = data;
  for (guint i = 0; i < reload->pages->len &&
       gh_conversation_store_reload_is_current(model, binding, cancel); i++)
    project_restored_room(reload->adapter, model, reload->pages->pdata[i], TRUE, TRUE);
}

static void
dm_reload_free(gpointer data)
{
  DmReload *reload = data;
  g_object_unref(reload->adapter);
  g_ptr_array_unref(reload->pages);
  g_free(reload);
}

static const GhConversationReloadOps dm_reload_ops = {
  .capture = dm_reload_capture,
  .read = dm_reload_read,
  .project = dm_reload_project,
  .destroy = dm_reload_free,
};

static void queue_startup_restore(GhStoreConversations *self, GTask *task);

static void
startup_restore_done(gpointer data, const GError *error)
{
  StartupRestore *restore = data;
  GhStoreConversations *self = g_task_get_source_object(restore->task);
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  if (!self->store || !model || g_strcmp0(gh_conversation_store_get_account(model), self->account)) {
    g_task_return_new_error(restore->task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Store binding changed");
    return;
  }
  if (!error && restore->owner_changes != gh_store_get_change_count(self->store)) {
    queue_startup_restore(self, restore->task);
    return;
  }
  for (guint i = 0; restore->pages && i < restore->pages->len; i++) {
    if (!self->store || g_strcmp0(gh_conversation_store_get_account(model), self->account)) {
      g_task_return_new_error(restore->task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Store binding changed");
      return;
    }
    project_restored_room(self, model, restore->pages->pdata[i], TRUE, TRUE);
  }
  if (error)
    g_task_return_error(restore->task, g_error_copy(error));
  else
    g_task_return_boolean(restore->task, TRUE);
}

static void
queue_startup_restore(GhStoreConversations *self, GTask *task)
{
  StartupRestore *restore = g_new0(StartupRestore, 1);
  restore->task = g_object_ref(task);
  restore->owner_changes = gh_store_get_change_count(self->store);
  gh_store_submit_read(self->store, read_startup_restore, startup_restore_done, restore,
                       startup_restore_free);
}

gboolean
gh_store_conversations_try_attach_worker(GhStoreConversations *self, GhConversationStore *model,
                                         GAsyncReadyCallback callback, gpointer data)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self) && GH_IS_CONVERSATION_STORE(model), FALSE);
  if (!gh_store_has_worker(self->store))
    return FALSE;
  g_autoptr(GTask) task = g_task_new(self, NULL, callback, data);
  g_task_set_source_tag(task, gh_store_conversations_try_attach_worker);
  g_autoptr(GError) error = NULL;
  if (!bind_conversation_delegate(self, model, &error))
    g_task_return_error(task, g_steal_pointer(&error));
  else if (!gh_store_has_worker(self->store))
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Store binding changed");
  else
    queue_startup_restore(self, task);
  return TRUE;
}

gboolean
gh_store_conversations_load_older(GhStoreConversations *self, GhConversation *conversation,
                                  guint limit, guint *out_loaded, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  g_return_val_if_fail(GH_IS_CONVERSATION(conversation), FALSE);
  if (out_loaded)
    *out_loaded = 0;
  if (!check_open(self, error))
    return FALSE;
  if (limit == 0 || limit > GH_STORE_CONVERSATIONS_MAX_PAGE_SIZE) {
    g_set_error(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID,
                "A page holds 1 to %u messages", GH_STORE_CONVERSATIONS_MAX_PAGE_SIZE);
    return FALSE;
  }
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  if (!model || g_strcmp0(gh_conversation_store_get_account(model), self->account) != 0 ||
      gh_conversation_store_lookup(model, room_id) != conversation) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID,
                        "The conversation is not listed by the attached model");
    return FALSE;
  }
  gboolean found = FALSE;
  gint64 conversation_id = 0;
  if (!lookup_room(self->store, room_id, &found, &conversation_id, error))
    return FALSE;
  if (!found) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND, "No such conversation");
    return FALSE;
  }
  guint listed = 0;
  if (!restore_room(self, model, conversation_id, room_id, conversation, limit, FALSE, &listed, error))
    return FALSE;
  if (out_loaded)
    *out_loaded = listed;
  return TRUE;
}

static gboolean
read_newer_rows(GhStore *store, const gchar *account, gint64 conversation_id,
                const gchar *room_id, gint64 at, const gchar *edge_id, guint limit,
                GPtrArray *messages, gboolean *out_more, GError **error)
{
  sqlite3_stmt *stmt = prepare(store,
    "SELECT raw_json, expires_at, seq FROM messages WHERE conversation_id = ?1 AND social_hidden = 0 "
    "AND " NOT_CHAT_ROW " AND (created_at > ?2 OR (created_at = ?2 AND backend_msg_id > ?3)) "
    "ORDER BY created_at ASC, backend_msg_id ASC", error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
  BIND(sqlite3_bind_int64(stmt, 2, at));
  BIND(bind_text(stmt, 3, edge_id));
  gboolean more = FALSE, has_row = FALSE;
  gint64 now = gh_clock_get_unix(gh_store_get_clock(store));
  while (TRUE) {
    if (!step_row(store, stmt, &has_row, "Reading newer stored messages", error)) {
      sqlite3_finalize(stmt);
      return FALSE;
    }
    if (!has_row)
      break;
    if (messages->len == limit) {
      more = TRUE;
      break;
    }
    gint64 expires_at = sqlite3_column_int64(stmt, 1);
    if (expires_at > 0 && expires_at <= now)
      continue;
    g_autoptr(GError) invalid = NULL;
    GhMessage *message = gh_message_new_from_rumor(account,
      (const gchar *)sqlite3_column_text(stmt, 0), &invalid);
    if (!message || g_strcmp0(gh_message_get_room_id(message), room_id) != 0) {
      g_warning("Groundhog skipped a stored message that failed verification: %s",
                invalid ? invalid->message : "it belongs to another room");
      g_clear_object(&message);
      continue;
    }
    gh_message_set_expires_at(message, expires_at);
    gh_message_set_seq(message, (guint64)MAX(sqlite3_column_int64(stmt, 2), 0));
    g_ptr_array_add(messages, message);
  }
  sqlite3_finalize(stmt);
  *out_more = more;
  return TRUE;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

typedef enum { PAGE_OLDER, PAGE_NEWER, PAGE_LATEST } PageDirection;

typedef struct {
  GTask *task;
  GhConversation *conversation;
  gchar *account, *room_id, *floor_id, *edge_id, *draft;
  gint64 floor_at, edge_at, pin, timer_at, timer_seconds;
  guint64 read_seq;
  guint unread, count;
  PageDirection direction;
  RoomState state;
  guint limit;
  Place cursor;
  GPtrArray *messages;
  gboolean more;
} WindowPage;

static gboolean
read_window_page(GhStore *store, gpointer data, GError **error)
{
  WindowPage *page = data;
  if (g_cancellable_set_error_if_cancelled(g_task_get_cancellable(page->task), error))
    return FALSE;
  gboolean found = FALSE;
  gint64 id = 0;
  if (!lookup_room(store, page->room_id, &found, &id, error))
    return FALSE;
  if (!found) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND, "No such conversation");
    return FALSE;
  }
  page->messages = g_ptr_array_new_with_free_func(g_object_unref);
  if (page->direction == PAGE_NEWER)
    return read_newer_rows(store, page->account, id, page->room_id, page->edge_at,
                           page->edge_id, page->limit, page->messages, &page->more, error);
  gboolean latest = page->direction == PAGE_LATEST;
  if (!latest)
    place_set(&page->cursor, 0, page->floor_at, page->floor_id);
  return read_older_rows(store, page->account, id, page->room_id, &page->cursor, latest,
                         page->limit, page->messages, &page->more, error) &&
         (!latest ||
          ((page->messages->len || gh_store_get_draft(store, id, &page->draft, error)) &&
           load_room_state(store, id, &page->state, error)));
}

static void
window_page_done(gpointer data, const GError *error)
{
  WindowPage *page = data;
  if (g_task_return_error_if_cancelled(page->task))
    return;
  if (error) {
    g_task_return_error(page->task, g_error_copy(error));
    return;
  }
  GhStoreConversations *self = g_task_get_source_object(page->task);
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  gint64 floor_at = 0, edge_at = 0, timer_seconds = 0;
  const gchar *floor_id = NULL, *edge_id = NULL;
  gint64 timer_at = gh_conversation_get_timer_change(page->conversation, &timer_seconds);
  gh_conversation_get_floor(page->conversation, &floor_at, &floor_id);
  gh_conversation_get_newer_cursor(page->conversation, &edge_at, &edge_id);
  if (!self->store || !model || g_strcmp0(gh_conversation_store_get_account(model), page->account) ||
      gh_conversation_store_lookup(model, page->room_id) != page->conversation ||
      (page->direction != PAGE_NEWER &&
       (floor_at != page->floor_at || g_strcmp0(floor_id, page->floor_id))) ||
      (page->direction != PAGE_OLDER &&
       (edge_at != page->edge_at || g_strcmp0(edge_id, page->edge_id))) ||
      (page->direction == PAGE_LATEST &&
       (page->read_seq != gh_conversation_get_read_seq(page->conversation) ||
        page->unread != gh_conversation_get_unread_count(page->conversation) ||
        page->count != g_list_model_get_n_items(G_LIST_MODEL(page->conversation)) ||
        page->pin != gh_conversation_get_pinned_rank(page->conversation) ||
        page->timer_at != timer_at || page->timer_seconds != timer_seconds))) {
    g_task_return_new_error(page->task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "The conversation window changed before history arrived");
    return;
  }
  for (guint i = 0; i < page->messages->len;) {
    GhMessage *message = g_ptr_array_index(page->messages, i);
    GhMessageDisposition disposition;
    if (!gh_conversation_store_classify(model, message, &disposition, NULL) ||
        disposition != GH_MESSAGE_INCLUDE ||
        (gh_message_get_expires_at(message) > 0 &&
         gh_message_get_expires_at(message) <= gh_clock_get_unix(gh_store_get_clock(self->store))))
      g_ptr_array_remove_index(page->messages, i);
    else
      i++;
  }
  gboolean has_older = page->more && page->cursor.has;
  if (page->direction == PAGE_NEWER) {
    gh_conversation_window_add_newer(page->conversation, page->messages, page->more);
  } else if (page->direction == PAGE_OLDER) {
    gh_conversation_window_add_older(page->conversation, page->messages, has_older,
                                     page->cursor.created_at, page->cursor.id);
  } else if (!page->messages->len && !page->draft && !has_older &&
             !gh_conversation_store_is_explicitly_opened(model, page->room_id)) {
    gh_conversation_store_remove(model, page->room_id);
  } else {
    GhConversationState restored = conversation_state(&page->state, has_older,
                                                       page->cursor.created_at, page->cursor.id);
    gh_conversation_window_clear(page->conversation);
    if (!self->store || gh_conversation_store_lookup(model, page->room_id) != page->conversation) {
      g_task_return_new_error(page->task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                              "The conversation was removed while applying history");
      return;
    }
    GhConversation *listed = gh_conversation_store_restore(model, page->room_id,
                                                            page->messages, &restored);
    if (listed)
      gh_conversation_window_enable(listed);
  }
  g_task_return_boolean(page->task, TRUE);
}

static void
window_page_free(gpointer data)
{
  WindowPage *page = data;
  g_object_unref(page->task);
  g_object_unref(page->conversation);
  g_free(page->account);
  g_free(page->room_id);
  g_free(page->floor_id);
  g_free(page->edge_id);
  g_free(page->draft);
  room_state_clear(&page->state);
  place_clear(&page->cursor);
  g_clear_pointer(&page->messages, g_ptr_array_unref);
  g_free(page);
}

static gboolean
try_window_worker(GhStoreConversations *self, GhConversation *conversation,
                  PageDirection direction, guint limit, GCancellable *cancel,
                  GAsyncReadyCallback callback, gpointer data, gpointer tag)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self) && GH_IS_CONVERSATION(conversation), FALSE);
  if (!gh_store_has_worker(self->store) ||
      gh_conversation_get_backend(conversation) != GH_CONVERSATION_BACKEND_NIP17)
    return FALSE;
  g_autoptr(GTask) task = g_task_new(self, cancel, callback, data);
  g_task_set_source_tag(task, tag);
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  if (!limit || limit > GH_STORE_CONVERSATIONS_MAX_PAGE_SIZE || !model ||
      g_strcmp0(gh_conversation_store_get_account(model), self->account) != 0 ||
      gh_conversation_store_lookup(model, room_id) != conversation) {
    g_task_return_new_error(task, GH_STORE_ERROR, GH_STORE_ERROR_INVALID, "Invalid stored history scope");
    return TRUE;
  }
  gint64 floor_at = 0, edge_at = 0;
  const gchar *floor_id = NULL, *edge_id = NULL;
  gboolean has_floor = gh_conversation_get_floor(conversation, &floor_at, &floor_id);
  gboolean has_edge = gh_conversation_get_newer_cursor(conversation, &edge_at, &edge_id);
  if ((direction == PAGE_OLDER && !has_floor) || (direction == PAGE_NEWER && !has_edge)) {
    g_task_return_boolean(task, TRUE);
    return TRUE;
  }
  WindowPage *page = g_new0(WindowPage, 1);
  page->direction = direction;
  page->task = g_steal_pointer(&task);
  page->conversation = g_object_ref(conversation);
  page->account = g_strdup(self->account);
  page->room_id = g_strdup(room_id);
  page->floor_id = g_strdup(floor_id);
  page->floor_at = floor_at;
  page->edge_id = g_strdup(edge_id);
  page->edge_at = edge_at;
  page->read_seq = gh_conversation_get_read_seq(conversation);
  page->pin = gh_conversation_get_pinned_rank(conversation);
  page->timer_at = gh_conversation_get_timer_change(conversation, &page->timer_seconds);
  page->unread = gh_conversation_get_unread_count(conversation);
  page->count = g_list_model_get_n_items(G_LIST_MODEL(conversation));
  page->limit = limit;
  gh_store_submit_read(self->store, read_window_page, window_page_done, page, window_page_free);
  return TRUE;
}

gboolean
gh_store_conversations_try_load_older_worker(GhStoreConversations *self, GhConversation *conversation,
                                            guint limit, GCancellable *cancel,
                                            GAsyncReadyCallback callback, gpointer data)
{
  return try_window_worker(self, conversation, PAGE_OLDER, limit, cancel, callback, data,
                            gh_store_conversations_try_load_older_worker);
}

gboolean
gh_store_conversations_try_navigate_worker(GhStoreConversations *self, GhConversation *conversation,
                                          gboolean latest, guint limit, GCancellable *cancel,
                                          GAsyncReadyCallback callback, gpointer data)
{
  return try_window_worker(self, conversation, latest ? PAGE_LATEST : PAGE_NEWER,
                            latest ? GH_CONVERSATION_WINDOW_OPEN : limit,
                            cancel, callback, data, gh_store_conversations_try_navigate_worker);
}

gboolean
gh_store_conversations_navigate_finish(GhStoreConversations *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self) &&
    g_async_result_is_tagged(result, gh_store_conversations_try_navigate_worker), FALSE);
  return g_task_propagate_boolean(G_TASK(result), error);
}

gboolean
gh_store_conversations_load_older_finish(GhStoreConversations *self, GAsyncResult *result,
                                         GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self) &&
    g_async_result_is_tagged(result, gh_store_conversations_try_load_older_worker), FALSE);
  return g_task_propagate_boolean(G_TASK(result), error);
}

gboolean
gh_store_conversations_load_newer(GhStoreConversations *self, GhConversation *conversation,
                                  guint limit, guint *out_loaded, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  g_return_val_if_fail(GH_IS_CONVERSATION(conversation), FALSE);
  if (out_loaded)
    *out_loaded = 0;
  if (!check_open(self, error))
    return FALSE;
  if (limit == 0 || limit > GH_STORE_CONVERSATIONS_MAX_PAGE_SIZE) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID, "Invalid page size");
    return FALSE;
  }
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  if (!model || gh_conversation_store_lookup(model, room_id) != conversation ||
      gh_conversation_get_backend(conversation) != GH_CONVERSATION_BACKEND_NIP17) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID,
                        "The conversation is not listed by the attached model");
    return FALSE;
  }
  gint64 at = 0, conversation_id = 0;
  const gchar *edge_id = NULL;
  gboolean found = FALSE;
  if (!gh_conversation_get_newer_cursor(conversation, &at, &edge_id) ||
      !lookup_room(self->store, room_id, &found, &conversation_id, error))
    return FALSE;
  if (!found) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND, "No such conversation");
    return FALSE;
  }
  g_autoptr(GPtrArray) messages = g_ptr_array_new_with_free_func(g_object_unref);
  gboolean more = FALSE;
  if (!read_newer_rows(self->store, self->account, conversation_id, room_id, at, edge_id,
                       limit, messages, &more, error))
    return FALSE;
  gh_conversation_window_add_newer(conversation, messages, more);
  if (out_loaded)
    *out_loaded = messages->len;
  return TRUE;
}

gboolean
gh_store_conversations_reset_latest(GhStoreConversations *self, GhConversation *conversation,
                                    GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  g_return_val_if_fail(GH_IS_CONVERSATION(conversation), FALSE);
  if (!check_open(self, error))
    return FALSE;
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  if (!model || gh_conversation_store_lookup(model, room_id) != conversation) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID,
                        "The conversation is not listed by the attached model");
    return FALSE;
  }
  gint64 id = 0;
  gboolean found = FALSE;
  if (!lookup_room(self->store, room_id, &found, &id, error))
    return FALSE;
  if (!found) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND, "No such conversation");
    return FALSE;
  }
  guint listed = 0;
  return restore_room(self, model, id, room_id, NULL, GH_CONVERSATION_WINDOW_OPEN,
                      TRUE, &listed, error);
}

/* ---- Drafts and forget ---------------------------------------------------------------- */

static gboolean
lookup_group_draft_room(GhStore *store, const gchar *room_id, gboolean *found, gint64 *id,
                       GError **error)
{
  sqlite3_stmt *stmt = prepare(store,
    "SELECT id FROM conversations WHERE backend = ?2 AND backend_key = ?1", error);
  if (!stmt)
    return FALSE;
  BIND(bind_text(stmt, 1, room_id));
  BIND(sqlite3_bind_int(stmt, 2, GH_STORE_BACKEND_NIP29));
  gboolean ok = step_row(store, stmt, found, "Looking up a group draft", error);
  if (ok && *found)
    *id = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

gboolean
gh_store_conversations_get_draft(GhStoreConversations *self, const gchar *room_id,
                                 gchar **out_draft, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  g_return_val_if_fail(out_draft != NULL, FALSE);
  *out_draft = NULL;
  gboolean group = gh_message_nip29_room_split(room_id, NULL, NULL);
  if (!check_open(self, error) || (!group && !check_room(self, room_id, error)))
    return FALSE;
  gboolean found = FALSE;
  gint64 id = 0;
  if (!(group ? lookup_group_draft_room : lookup_room)(self->store, room_id, &found, &id, error))
    return FALSE;
  return !found || gh_store_get_draft(self->store, id, out_draft, error);
}

typedef struct {
  GTask *task;
  gchar *room_id;
  gboolean group;
  GhStoreComposerState result;
} ComposerRead;

void
gh_store_composer_state_free(GhStoreComposerState *state)
{
  g_free(state->draft);
  g_free(state);
}

static gboolean
read_composer_state(GhStore *store, gpointer data, GError **error)
{
  ComposerRead *read = data;
  if (g_cancellable_set_error_if_cancelled(g_task_get_cancellable(read->task), error))
    return FALSE;
  gboolean found = FALSE;
  gint64 id = 0;
  if (!(read->group ? lookup_group_draft_room : lookup_room)(store, read->room_id,
                                                            &found, &id, error))
    return FALSE;
  if (!found)
    return TRUE;
  return gh_store_get_draft(store, id, &read->result.draft, error) &&
         (read->group || gh_store_get_disappearing(store, id, &read->result.timer, error));
}

static void
composer_read_done(gpointer data, const GError *error)
{
  ComposerRead *read = data;
  GhStoreConversations *self = g_task_get_source_object(read->task);
  if (error)
    g_task_return_error(read->task, g_error_copy(error));
  else if (!self->store)
    g_task_return_new_error(read->task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Account store closed");
  else {
    GhStoreComposerState *state = g_memdup2(&read->result, sizeof read->result);
    read->result.draft = NULL;
    g_task_return_pointer(read->task, state, (GDestroyNotify)gh_store_composer_state_free);
  }
}

static void
composer_read_free(gpointer data)
{
  ComposerRead *read = data;
  g_object_unref(read->task);
  g_free(read->room_id);
  g_free(read->result.draft);
  g_free(read);
}

gboolean
gh_store_conversations_try_read_composer_worker(GhStoreConversations *self, const gchar *room_id,
                                               GCancellable *cancel, GAsyncReadyCallback callback,
                                               gpointer data)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  if (!gh_store_has_worker(self->store))
    return FALSE;
  g_autoptr(GTask) task = g_task_new(self, cancel, callback, data);
  g_task_set_source_tag(task, gh_store_conversations_try_read_composer_worker);
  gboolean group = gh_message_nip29_room_split(room_id, NULL, NULL);
  g_autoptr(GError) error = NULL;
  if (!check_open(self, &error) || (!group && !check_room(self, room_id, &error))) {
    g_task_return_error(task, g_steal_pointer(&error));
    return TRUE;
  }
  ComposerRead *read = g_new0(ComposerRead, 1);
  read->task = g_steal_pointer(&task);
  read->room_id = g_strdup(room_id);
  read->group = group;
  read->result.timer = -1;
  gh_store_submit_read(self->store, read_composer_state, composer_read_done, read, composer_read_free);
  return TRUE;
}

GhStoreComposerState *
gh_store_conversations_read_composer_finish(GhStoreConversations *self, GAsyncResult *result,
                                           GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self) &&
    g_async_result_is_tagged(result, gh_store_conversations_try_read_composer_worker), NULL);
  return g_task_propagate_pointer(G_TASK(result), error);
}

gboolean
gh_store_conversations_set_draft(GhStoreConversations *self, const gchar *room_id,
                                 const gchar *draft, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  gboolean group = gh_message_nip29_room_split(room_id, NULL, NULL);
  if (!check_open(self, error) || (!group && !check_room(self, room_id, error)))
    return FALSE;
  GhStore *store = self->store;
  if (draft && !*draft)
    draft = NULL;
  gboolean found = FALSE;
  gint64 id = 0;
  /* Relay groups already have an account-local row. Never create a DM
   * room, advance a NIP-37 revision, or wake the sync scheduler for it. */
  if (group) {
    if (!lookup_group_draft_room(store, room_id, &found, &id, error))
      return FALSE;
    if (!found && draft) {
      g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND, "No such relay group");
      return FALSE;
    }
    return !found || gh_store_set_draft(store, id, draft, error);
  }
  if (!gh_store_begin(store, error))
    return FALSE;
  if (!lookup_room(store, room_id, &found, &id, error))
    goto fail;
  if (!found && !draft) {
    gh_store_rollback(store);
    return TRUE; /* nothing to clear */
  }
  /* Composing to someone is this account's own intent: a room it creates is
   * accepted (an existing request keeps its state). */
  if ((!found && !gh_store_ensure_conversation(store, GH_STORE_BACKEND_NIP17, room_id,
                                               GH_STORE_REQUEST_ACCEPTED, &id, error)) ||
      !gh_store_set_draft(store, id, draft, error))
    goto fail;
  /* The sync revision moves with the text, in the same transaction (plan
   * §3.7 "Write path"): a saved text is a new dirty revision, an emptied one
   * a tombstone. The signal after the commit only wakes the scheduler. */
  if (draft ? !gh_store_drafts_touch(store, id, error)
            : !gh_store_drafts_clear(store, id, gh_clock_get_unix(gh_store_get_clock(store)), error))
    goto fail;
  if (!gh_store_commit(store, error))
    return FALSE;
  g_signal_emit(self, signals[SIGNAL_DRAFT_CHANGED], 0, room_id);
  return TRUE;
fail:
  gh_store_rollback(store);
  return FALSE;
}

gboolean
gh_store_conversations_forget(GhStoreConversations *self, const gchar *room_id,
                              GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  if (!check_open(self, error) || !check_room(self, room_id, error))
    return FALSE;
  gint64 id = 0;
  if (!gh_store_find_conversation(self->store, GH_STORE_BACKEND_NIP17, room_id, &id, error) ||
      !gh_store_forget_conversation(self->store, id, error))
    return FALSE;
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  if (model && g_strcmp0(gh_conversation_store_get_account(model), self->account) == 0)
    gh_conversation_store_remove(model, room_id);
  g_signal_emit(self, signals[SIGNAL_DRAFT_CHANGED], 0, room_id);
  return TRUE;
}

/* After a committed block: the deleted messages leave the WAL now (the
 * nested forget could not checkpoint) and the room leaves the model. */
static void
unlist_blocked(GhStoreConversations *self, const gchar *room_id)
{
  g_autoptr(GError) checkpoint = NULL;
  if (gh_store_get_transaction_depth(self->store) == 0 &&
      !gh_store_checkpoint(self->store, &checkpoint))
    g_message("Groundhog will clear a blocked conversation from its journal later: %s",
              checkpoint->message);
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  if (model && g_strcmp0(gh_conversation_store_get_account(model), self->account) == 0)
    gh_conversation_store_remove(model, room_id);
}

gboolean
gh_store_conversations_block_and_forget(GhStoreConversations *self, const gchar *room_id, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  if (!check_open(self, error) || !check_room(self, room_id, error))
    return FALSE;
  GhStore *store = self->store;
  const guint depth = gh_store_get_transaction_depth(store);
  gint64 id = 0;
  sqlite3_stmt *stmt = NULL;
  if (!gh_store_begin(store, error))
    return FALSE;
  if (!gh_store_find_conversation(store, GH_STORE_BACKEND_NIP17, room_id, &id, error))
    goto fail;
  stmt = prepare(store, "UPDATE conversations SET request_state = 2 WHERE id = ?1", error);
  if (!stmt)
    goto fail;
  BIND(sqlite3_bind_int64(stmt, 1, id));
  if (!step_done(store, stmt, "Blocking a conversation", error))
    goto fail;
  g_clear_pointer(&stmt, sqlite3_finalize);
  /* Nested: the forget is part of this transaction. */
  if (!set_direct_peer_block(store, self->account, room_id, TRUE, error) ||
      !gh_store_forget_conversation(store, id, error) || !gh_store_commit(store, error))
    goto fail;
  unlist_blocked(self, room_id);
  return TRUE;

fail:
  sqlite3_finalize(stmt);
  /* A failed commit has already rolled back. */
  if (gh_store_get_transaction_depth(store) > depth)
    gh_store_rollback(store);
  return FALSE;
}

gboolean
gh_store_conversations_is_blocked(GhStoreConversations *self, const gchar *room_id,
                                  gboolean *out_blocked, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  g_return_val_if_fail(out_blocked != NULL, FALSE);
  *out_blocked = FALSE;
  return check_open(self, error) && check_room(self, room_id, error) &&
         room_blocked(self->store, room_id, out_blocked, error);
}

/* ---- Purge ------------------------------------------------------------------------------ */

/* The stored name of a room follows its newest subject (see delegate_admit):
 * after a purge it is the newest remaining message's subject, or none, so a
 * purged message's subject does not outlive it. */
static gboolean
refresh_title(GhStore *store, gint64 conversation_id, gboolean *out_changed, GError **error)
{
  g_autofree gchar *title = NULL;
  sqlite3_stmt *stmt = prepare(store,
    "SELECT raw_json FROM messages WHERE conversation_id = ?1 AND social_hidden = 0 AND "
    "instr(raw_json, '\"subject\"') > 0 ORDER BY created_at DESC, backend_msg_id DESC", error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
  gboolean has_row = FALSE;
  while (!title) {
    if (!step_row(store, stmt, &has_row, "Reading stored subjects", error))
      goto fail;
    if (!has_row)
      break;
    g_autoptr(GhMessage) message = gh_message_new_from_rumor(gh_store_get_account_pubkey(store),
      (const gchar *)sqlite3_column_text(stmt, 0), NULL);
    if (message && gh_message_get_subject(message))
      title = bounded_title(gh_message_get_subject(message));
  }
  g_clear_pointer(&stmt, sqlite3_finalize);
  stmt = prepare(store, "UPDATE conversations SET title = ?2 WHERE id = ?1 AND title IS NOT ?2",
                 error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
  BIND(bind_text(stmt, 2, title));
  if (!step_done(store, stmt, "Renaming a conversation", error))
    goto fail;
  *out_changed = *out_changed || sqlite3_changes(gh_store_get_db(store)) > 0;
  sqlite3_finalize(stmt);
  return TRUE;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

/* Whether the room stores a message (before the place (created_at, id) when
 * id is not NULL). */
static gboolean
room_has_messages(GhStore *store, gint64 conversation_id, gint64 created_at, const gchar *id,
                  gboolean *out_exists, GError **error)
{
  *out_exists = FALSE;
  sqlite3_stmt *stmt = prepare(store,
    "SELECT EXISTS (SELECT 1 FROM messages WHERE conversation_id = ?1 AND social_hidden = 0 AND "
    "(?3 IS NULL OR (created_at, backend_msg_id) < (?2, ?3)))", error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, conversation_id));
  BIND(sqlite3_bind_int64(stmt, 2, created_at));
  BIND(bind_text(stmt, 3, id));
  gboolean has_row = FALSE;
  gboolean ok = step_row(store, stmt, &has_row, "Reading stored messages", error);
  *out_exists = ok && has_row && sqlite3_column_int(stmt, 0) != 0;
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

/* Deletion removes loaded messages immediately. Reconcile the surviving
 * room from one worker read without consulting its model on that thread. */
typedef struct {
  GhStoreConversations *owner;
  GhConversation *conversation;
  gchar *account, *room_id, *floor_id, *edge_id;
  gint64 floor_at, edge_at, changes;
  guint count, unread;
  guint64 read_seq;
  RoomState state;
  Place cursor;
  GPtrArray *messages;
  gboolean found, older;
} RoomRefresh;

static RoomRefresh *
room_refresh_new(GhStoreConversations *self, GhConversation *conversation)
{
  RoomRefresh *read = g_new0(RoomRefresh, 1);
  read->owner = g_object_ref(self);
  read->conversation = g_object_ref(conversation);
  read->account = g_strdup(self->account);
  read->room_id = g_strdup(gh_conversation_get_room_id(conversation));
  const gchar *floor_id = NULL, *edge_id = NULL;
  gh_conversation_get_floor(conversation, &read->floor_at, &floor_id);
  gh_conversation_get_newer_cursor(conversation, &read->edge_at, &edge_id);
  read->floor_id = g_strdup(floor_id);
  read->edge_id = g_strdup(edge_id);
  read->count = g_list_model_get_n_items(G_LIST_MODEL(conversation));
  read->unread = gh_conversation_get_unread_count(conversation);
  read->read_seq = gh_conversation_get_read_seq(conversation);
  read->changes = gh_store_get_change_count(self->store);
  return read;
}

static void
room_refresh_free(gpointer data)
{
  RoomRefresh *read = data;
  g_object_unref(read->owner);
  g_object_unref(read->conversation);
  g_free(read->account);
  g_free(read->room_id);
  g_free(read->floor_id);
  g_free(read->edge_id);
  room_state_clear(&read->state);
  place_clear(&read->cursor);
  g_clear_pointer(&read->messages, g_ptr_array_unref);
  g_free(read);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(RoomRefresh, room_refresh_free)

static gboolean
read_room_refresh(GhStore *store, gpointer data, GError **error)
{
  RoomRefresh *read = data;
  gboolean listed = FALSE;
  gint64 id = 0;
  if (!lookup_room(store, read->room_id, &listed, &id, error) ||
      (listed && !room_has_messages(store, id, 0, NULL, &read->found, error)))
    return FALSE;
  if (!read->found)
    return TRUE;
  if (!load_room_state(store, id, &read->state, error))
    return FALSE;
  if (read->floor_id) {
    place_set(&read->cursor, 0, read->floor_at, read->floor_id);
    if (!room_has_messages(store, id, read->floor_at, read->floor_id, &read->older, error))
      return FALSE;
  }
  if (!read->count && read->older) {
    read->messages = g_ptr_array_new_with_free_func(g_object_unref);
    return read_older_rows(store, read->account, id, read->room_id, &read->cursor, FALSE,
                           GH_STORE_CONVERSATIONS_PAGE_SIZE, read->messages, &read->older, error);
  }
  return TRUE;
}

static void
apply_room_refresh(RoomRefresh *read, GhConversationStore *model)
{
  if (!read->found) {
    gh_conversation_store_remove(model, read->room_id);
    return;
  }
  GhConversationState state = conversation_state(&read->state, read->older && read->cursor.has,
    read->cursor.created_at, read->cursor.id);
  gh_conversation_store_restore(model, read->room_id, read->messages, &state);
}

static void room_refresh_done(gpointer data, const GError *error);

static void
queue_room_refresh(GhStoreConversations *self, GhConversation *conversation)
{
  gh_store_submit_read(self->store, read_room_refresh, room_refresh_done,
                       room_refresh_new(self, conversation), room_refresh_free);
}

static void
room_refresh_done(gpointer data, const GError *error)
{
  RoomRefresh *read = data;
  GhStoreConversations *self = read->owner;
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  if (!self->store || !model || g_strcmp0(gh_conversation_store_get_account(model), read->account) ||
      gh_conversation_store_lookup(model, read->room_id) != read->conversation)
    return;
  if (error) {
    if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      g_warning("Groundhog could not reconcile a deleted message: %s", error->message);
    return;
  }
  GhConversation *conversation = read->conversation;
  gint64 floor_at = 0, edge_at = 0;
  const gchar *floor_id = NULL, *edge_id = NULL;
  gh_conversation_get_floor(conversation, &floor_at, &floor_id);
  gh_conversation_get_newer_cursor(conversation, &edge_at, &edge_id);
  if (read->changes != gh_store_get_change_count(self->store) ||
      read->count != g_list_model_get_n_items(G_LIST_MODEL(conversation)) ||
      read->read_seq != gh_conversation_get_read_seq(conversation) ||
      read->unread != gh_conversation_get_unread_count(conversation) ||
      read->floor_at != floor_at || g_strcmp0(read->floor_id, floor_id) ||
      read->edge_at != edge_at || g_strcmp0(read->edge_id, edge_id)) {
    /* A different result is needed after an actual model or store change. */
    queue_room_refresh(self, conversation);
    return;
  }
  for (guint i = 0; read->messages && i < read->messages->len;) {
    GhMessage *message = g_ptr_array_index(read->messages, i);
    GhMessageDisposition disposition;
    if (!gh_conversation_store_classify(model, message, &disposition, NULL) ||
        disposition != GH_MESSAGE_INCLUDE ||
        (gh_message_get_expires_at(message) > 0 &&
         gh_message_get_expires_at(message) <= gh_clock_get_unix(gh_store_get_clock(self->store))))
      g_ptr_array_remove_index(read->messages, i);
    else
      i++;
  }
  apply_room_refresh(read, model);
}

static gboolean
refresh_room(GhStoreConversations *self, GhConversationStore *model, const gchar *room_id,
             GError **error)
{
  GhConversation *conversation = gh_conversation_store_lookup(model, room_id);
  if (!conversation)
    return TRUE;
  if (gh_store_has_worker(self->store)) {
    queue_room_refresh(self, conversation);
    return TRUE;
  }
  g_autoptr(RoomRefresh) read = room_refresh_new(self, conversation);
  if (!read_room_refresh(self->store, read, error))
    return FALSE;
  apply_room_refresh(read, model);
  return TRUE;
}

/* A read-only store (STORE_CORRUPT) deletes nothing: messages whose time
 * has come only leave the attached model, and retention waits for a store
 * that can be written. The next expiry is the earliest later one stored. */
static gboolean
hide_expired(GhStoreConversations *self, GhStorePurgeStats *stats, GStrvBuilder *ids,
             GError **error)
{
  GhStore *store = self->store;
  const gint64 now = gh_clock_get_unix(gh_store_get_clock(store));
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  if (model && g_strcmp0(gh_conversation_store_get_account(model), self->account) == 0) {
    g_autoptr(GPtrArray) expired = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) rooms = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(model)); i++) {
      g_autoptr(GhConversation) conversation = g_list_model_get_item(G_LIST_MODEL(model), i);
      gboolean touched = FALSE;
      for (guint j = 0; j < g_list_model_get_n_items(G_LIST_MODEL(conversation)); j++) {
        g_autoptr(GhMessage) message = g_list_model_get_item(G_LIST_MODEL(conversation), j);
        gint64 expires_at = gh_message_get_expires_at(message);
        if (expires_at > 0 && expires_at <= now) {
          g_ptr_array_add(expired, g_strdup(gh_message_get_rumor_id(message)));
          touched = TRUE;
        }
      }
      if (touched)
        g_ptr_array_add(rooms, g_strdup(gh_conversation_get_room_id(conversation)));
    }
    for (guint i = 0; i < expired->len; i++) {
      gh_conversation_store_remove_message(model, g_ptr_array_index(expired, i));
      g_strv_builder_add(ids, g_ptr_array_index(expired, i));
    }
    stats->n_expired = expired->len;
    for (guint i = 0; i < rooms->len; i++) {
      GhConversation *conversation = gh_conversation_store_lookup(model, g_ptr_array_index(rooms, i));
      if (conversation && g_list_model_get_n_items(G_LIST_MODEL(conversation)) == 0 &&
          !gh_conversation_get_has_older(conversation))
        gh_conversation_store_remove(model, g_ptr_array_index(rooms, i));
    }
  }
  sqlite3_stmt *stmt = prepare(store,
    "SELECT min(next) FROM (SELECT min(expires_at) AS next FROM messages WHERE expires_at > ?1"
    " UNION ALL SELECT min(expires_at) FROM agent_activity_events WHERE expires_at > ?1)", error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, now));
  gboolean has_row = FALSE;
  gboolean ok = step_row(store, stmt, &has_row, "Reading the next expiry", error);
  if (ok && has_row)
    stats->next_expires_at = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

gboolean
gh_store_conversations_purge(GhStoreConversations *self, gint64 retention_cutoff,
                             GhStorePurgeStats *out_stats, GStrv *out_purged, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  if (out_stats)
    *out_stats = (GhStorePurgeStats){ 0 };
  if (out_purged)
    *out_purged = NULL;
  if (!check_open(self, error))
    return FALSE;
  GhStore *store = self->store;
  GhStorePurgeStats stats = { 0 };
  if (gh_store_is_read_only(store)) {
    g_autoptr(GStrvBuilder) hidden = g_strv_builder_new();
    if (!hide_expired(self, &stats, hidden, error))
      return FALSE;
    activity_invalidate(self);
    if (out_stats)
      *out_stats = stats;
    if (out_purged)
      *out_purged = g_strv_builder_end(hidden);
    return TRUE;
  }
  g_autoptr(GPtrArray) purged = NULL;
  if (!gh_store_purge_full(store, retention_cutoff, &purged, &stats, error))
    return FALSE;
  activity_invalidate(self);
  if (out_stats)
    *out_stats = stats;

  /* The NIP-17 rooms it touched (keys borrowed from purged), in order. */
  g_autoptr(GPtrArray) rooms = g_ptr_array_new();
  g_autoptr(GHashTable) seen_rooms = g_hash_table_new(g_str_hash, g_str_equal);
  g_autoptr(GStrvBuilder) ids = g_strv_builder_new();
  for (guint i = 0; i < purged->len; i++) {
    GhStorePurgedMessage *message = g_ptr_array_index(purged, i);
    if (message->backend != GH_STORE_BACKEND_NIP17)
      continue;
    g_strv_builder_add(ids, message->backend_msg_id);
    if (g_hash_table_add(seen_rooms, message->backend_key))
      g_ptr_array_add(rooms, message->backend_key);
  }

  /* The purge is committed: what follows only brings names and the model in
   * line, so a failure there is reported but the model still drops every
   * purged message. */
  g_autoptr(GError) sync_error = NULL;
  gboolean renamed = FALSE;
  if (rooms->len > 0 && gh_store_begin(store, &sync_error)) {
    gboolean ok = TRUE;
    for (guint i = 0; ok && i < rooms->len; i++) {
      gboolean found = FALSE;
      gint64 id = 0;
      ok = lookup_room(store, g_ptr_array_index(rooms, i), &found, &id, &sync_error) &&
           (!found || refresh_title(store, id, &renamed, &sync_error));
    }
    if (!ok)
      gh_store_rollback(store);
    else if (!gh_store_commit(store, &sync_error))
      renamed = FALSE;
  }
  /* A new name must not leave the purged one in the WAL; the purge's own
   * checkpoint decided that this is not too soon. */
  if (renamed && stats.checkpointed && !sync_error)
    (void)gh_store_checkpoint(store, NULL);

  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  if (model && g_strcmp0(gh_conversation_store_get_account(model), self->account) == 0) {
    for (guint i = 0; i < purged->len; i++) {
      GhStorePurgedMessage *message = g_ptr_array_index(purged, i);
      if (message->backend == GH_STORE_BACKEND_NIP17)
        gh_conversation_store_remove_message(model, message->backend_msg_id);
    }
    for (guint i = 0; i < rooms->len; i++) {
      g_autoptr(GError) room_error = NULL;
      if (!refresh_room(self, model, g_ptr_array_index(rooms, i), &room_error) && !sync_error)
        sync_error = g_steal_pointer(&room_error);
    }
  }
  if (sync_error)
    g_warning("Groundhog could not update conversations after a purge: %s",
              sync_error->message);
  if (out_purged)
    *out_purged = g_strv_builder_end(ids);
  return TRUE;
}

/* ---- Delete for Me (groundhog/bubble-menu) ----------------------------------------------- */

gboolean
gh_store_conversations_retitle_after_deletions(GhStore *store, const gchar *room_id, GError **error)
{
  gboolean found = FALSE, renamed = FALSE;
  gint64 id = 0;
  return lookup_room(store, room_id, &found, &id, error) &&
    (!found || refresh_title(store, id, &renamed, error));
}

void
gh_store_conversations_publish_deletions(GhStoreConversations *self, const gchar *room_id,
                                         GPtrArray *deleted)
{
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  if (deleted->len == 0 || !model || !self->store)
    return;
  for (guint i = 0; i < deleted->len; i++) {
    if (!self->store || g_strcmp0(gh_conversation_store_get_account(model), self->account) != 0)
      return;
    gh_conversation_store_remove_room_message(model, room_id, deleted->pdata[i]);
  }
  g_autoptr(GError) error = NULL;
  if (self->store && g_strcmp0(gh_conversation_store_get_account(model), self->account) == 0 &&
      !refresh_room(self, model, room_id, &error))
    g_warning("Groundhog could not update a conversation after deleting a message: %s",
              error->message);
}

gboolean
gh_store_conversations_delete_message(GhStoreConversations *self, const gchar *room_id,
                                      const gchar *rumor_id, const gchar *sender_pubkey,
                                      gboolean *out_deleted, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  if (out_deleted)
    *out_deleted = FALSE;
  if (!check_open(self, error) || !check_room(self, room_id, error))
    return FALSE;
  if (!rumor_id || !*rumor_id) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID, "No message id");
    return FALSE;
  }
  GhStore *store = self->store;
  gboolean deleted = FALSE;
  if (!gh_store_delete_message(store, GH_STORE_BACKEND_NIP17, room_id, rumor_id, sender_pubkey,
                               &deleted, error))
    return FALSE;
  if (out_deleted)
    *out_deleted = deleted;
  if (!deleted)
    return TRUE;
  /* Committed: what follows brings the room's name and the model in line,
   * as after a purge; a failure there is logged, and the message still
   * leaves the model. */
  g_autoptr(GError) sync_error = NULL;
  gboolean renamed = FALSE;
  if (gh_store_begin(store, &sync_error)) {
    gboolean found = FALSE;
    gint64 id = 0;
    if (!lookup_room(store, room_id, &found, &id, &sync_error) ||
        (found && !refresh_title(store, id, &renamed, &sync_error)))
      gh_store_rollback(store);
    else if (!gh_store_commit(store, &sync_error))
      renamed = FALSE;
  }
  /* A name taken from the deleted message must not stay in the WAL. */
  if (renamed && !sync_error && gh_store_get_transaction_depth(store) == 0)
    (void)gh_store_checkpoint(store, NULL);
  g_autoptr(GhConversationStore) model = g_weak_ref_get(&self->model);
  if (model && g_strcmp0(gh_conversation_store_get_account(model), self->account) == 0) {
    gh_conversation_store_remove_message(model, rumor_id);
    g_autoptr(GError) room_error = NULL;
    if (!refresh_room(self, model, room_id, &room_error) && !sync_error)
      sync_error = g_steal_pointer(&room_error);
  }
  if (sync_error)
    g_warning("Groundhog could not update a conversation after deleting a message: %s",
              sync_error->message);
  return TRUE;
}

/* ---- Pins and timer changes (nostrc-qp24.86, qp24.83) ----------------------------------- */

/* The attached model's listing of room_id, or NULL. */
static GhConversation *
listed_room(GhStoreConversations *self, GhConversationStore **out_model, const gchar *room_id)
{
  *out_model = g_weak_ref_get(&self->model);
  if (!*out_model || g_strcmp0(gh_conversation_store_get_account(*out_model), self->account) != 0)
    return NULL;
  return gh_conversation_store_lookup(*out_model, room_id);
}

static void
pin_listed(GhStoreConversations *self, const gchar *room_id, gint64 rank)
{
  g_autoptr(GhConversationStore) model = NULL;
  GhConversation *conversation = listed_room(self, &model, room_id);
  if (conversation)
    gh_conversation_store_pin(model, conversation, rank);
}

gboolean
gh_store_conversations_set_pinned(GhStoreConversations *self, const gchar *room_id,
                                  gboolean pinned, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  if (!check_open(self, error) || !check_room(self, room_id, error))
    return FALSE;
  GhStore *store = self->store;
  gboolean found = FALSE;
  gint64 id = 0, rank = 0;
  sqlite3_stmt *stmt = NULL;
  if (!gh_store_begin(store, error))
    return FALSE;
  if (!lookup_room(store, room_id, &found, &id, error))
    goto fail;
  if (!found && !pinned) {
    gh_store_rollback(store);
    return TRUE; /* nothing stored, nothing pinned */
  }
  /* Pinning is the account's own choice: a room it creates is accepted. A new
   * pin goes after the others; a pinned room keeps its place. */
  if ((!found && !gh_store_ensure_conversation(store, GH_STORE_BACKEND_NIP17, room_id,
                                               GH_STORE_REQUEST_ACCEPTED, &id, error)))
    goto fail;
  stmt = prepare(store, pinned
    ? "UPDATE conversations SET pinned_rank = COALESCE(pinned_rank, (SELECT "
      "COALESCE(MAX(pinned_rank), 0) + 1 FROM conversations WHERE backend = 1)) WHERE id = ?1 "
      "RETURNING pinned_rank"
    : "UPDATE conversations SET pinned_rank = NULL WHERE id = ?1 RETURNING 0", error);
  if (!stmt)
    goto fail;
  BIND(sqlite3_bind_int64(stmt, 1, id));
  gboolean has_row = FALSE;
  if (!step_row(store, stmt, &has_row, pinned ? "Pinning a conversation"
                                              : "Unpinning a conversation", error))
    goto fail;
  rank = has_row ? MAX(sqlite3_column_int64(stmt, 0), 0) : 0;
  g_clear_pointer(&stmt, sqlite3_finalize);
  if (!gh_store_commit(store, error))
    return FALSE;
  pin_listed(self, room_id, rank);
  return TRUE;
fail:
  sqlite3_finalize(stmt);
  gh_store_rollback(store);
  return FALSE;
}

gboolean
gh_store_conversations_sync_timer(GhStoreConversations *self, const gchar *room_id,
                                  GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  if (!check_open(self, error) || !check_room(self, room_id, error))
    return FALSE;
  gboolean found = FALSE;
  gint64 id = 0, seconds = 0, changed_at = 0;
  if (!lookup_room(self->store, room_id, &found, &id, error))
    return FALSE;
  if (found && !gh_store_get_timer_change(self->store, id, &seconds, &changed_at, error))
    return FALSE;
  g_autoptr(GhConversationStore) model = NULL;
  GhConversation *conversation = listed_room(self, &model, room_id);
  if (conversation)
    gh_conversation_set_timer_change(conversation, seconds, changed_at);
  return TRUE;
}

/* ---- Notification state ---------------------------------------------------------------- */

gboolean
gh_store_conversations_get_notify_state(GhStoreConversations *self, const gchar *room_id,
                                        GhStoreNotifyState *out_state, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  g_return_val_if_fail(out_state != NULL, FALSE);
  *out_state = (GhStoreNotifyState){ 0 };
  if (!check_open(self, error))
    return FALSE;
  g_autofree gchar *group_hex = NULL;
  GhStoreBackend backend = gh_message_mls_room_split(room_id, &group_hex) ? GH_STORE_BACKEND_MLS :
    gh_message_nip29_room_split(room_id, NULL, NULL) ? GH_STORE_BACKEND_NIP29 : GH_STORE_BACKEND_NIP17;
  if (backend == GH_STORE_BACKEND_NIP17 && !check_room(self, room_id, error))
    return FALSE;
  GhStore *store = self->store;
  sqlite3_stmt *stmt = prepare(store,
    "SELECT muted_until, request_state FROM conversations "
    "WHERE backend = ?2 AND backend_key = ?1", error);
  if (!stmt)
    return FALSE;
  BIND(bind_text(stmt, 1, group_hex ? group_hex : room_id));
  BIND(sqlite3_bind_int(stmt, 2, backend));
  gboolean found = FALSE;
  gboolean ok = step_row(store, stmt, &found, "Reading a conversation's notification state",
                         error);
  if (ok && found) {
    out_state->muted_until = MAX(sqlite3_column_int64(stmt, 0), 0);
    out_state->blocked = sqlite3_column_int64(stmt, 1) == GH_STORE_REQUEST_BLOCKED;
  }
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

gboolean
gh_store_conversations_set_muted_until(GhStoreConversations *self, const gchar *room_id,
                                       gint64 muted_until, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  if (!check_open(self, error) || !check_room(self, room_id, error))
    return FALSE;
  if (muted_until < 0) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID,
                        "A mute cannot end before 1970");
    return FALSE;
  }
  GhStore *store = self->store;
  gboolean found = FALSE;
  gint64 id = 0;
  if (!lookup_room(store, room_id, &found, &id, error))
    return FALSE;
  if (!found) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND,
                        "The conversation is not stored");
    return FALSE;
  }
  sqlite3_stmt *stmt = prepare(store, "UPDATE conversations SET muted_until = ?2 WHERE id = ?1",
                               error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, id));
  BIND(sqlite3_bind_int64(stmt, 2, muted_until));
  gboolean ok = step_done(store, stmt, "Muting a conversation", error);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

/* Blocked, or back from blocked: accepted when @accept (the user starts a
 * conversation with them, G18), else a request again unless the account
 * wrote in the room (unblocking alone is not accepting, charter PT-8). */
static gboolean
update_block(GhStore *store, gint64 id, gboolean blocked, gboolean accept, GError **error)
{
  sqlite3_stmt *stmt = prepare(store,
    "UPDATE conversations SET request_state = CASE WHEN ?2 THEN 2 WHEN ?3 THEN 0 "
    "  WHEN EXISTS (SELECT 1 FROM messages WHERE conversation_id = ?1 AND direction = 1) "
    "  THEN 0 ELSE 1 END WHERE id = ?1", error);
  if (!stmt)
    return FALSE;
  BIND(sqlite3_bind_int64(stmt, 1, id));
  BIND(sqlite3_bind_int(stmt, 2, blocked));
  BIND(sqlite3_bind_int(stmt, 3, accept));
  gboolean ok = step_done(store, stmt, blocked ? "Blocking a conversation"
                                                : "Unblocking a conversation", error);
  sqlite3_finalize(stmt);
  return ok;
fail:
  sqlite3_finalize(stmt);
  return FALSE;
}

typedef struct {
  GTask *task;
  gchar *id, *account;
  gboolean probe, restore, blocked;
  GhConversation *restored;
} OpenDm;

static void
open_dm_free(gpointer data)
{
  OpenDm *open = data;
  g_object_unref(open->task);
  g_free(open->id);
  g_free(open->account);
  g_clear_object(&open->restored);
  g_free(open);
}

static gboolean
read_open_dm(GhStore *store, gpointer data, GError **error)
{
  OpenDm *open = data;
  GCancellable *cancel = g_task_get_cancellable(open->task);
  gboolean found = FALSE;
  gint64 id = 0;
  if (g_cancellable_set_error_if_cancelled(cancel, error) ||
      !lookup_room(store, open->id, &found, &id, error))
    return FALSE;
  if (!found)
    return TRUE;
  if (!room_blocked(store, open->id, &open->blocked, error))
    return FALSE;
  if (open->probe)
    return TRUE;
  if (!update_block(store, id, FALSE, TRUE, error) ||
      (open->blocked && !set_direct_peer_block(store, open->account, open->id, FALSE, error)))
    return FALSE;
  if (open->restore) {
    g_autoptr(RestoredRoom) page = read_restored_room(store, id, open->id,
      GH_STORE_CONVERSATIONS_PAGE_SIZE, NULL, 0, error);
    if (!page)
      return FALSE;
    g_auto(GStrv) members = g_strsplit(open->id, ",", -1);
    open->restored = gh_conversation_new_for_room(open->account, (const gchar *const *)members, 0);
    GhConversationState state = conversation_state(&page->state, page->more && page->cursor.has,
                                                   page->cursor.created_at, page->cursor.id);
    gh_conversation_restore(open->restored, page->messages, &state);
    gh_conversation_window_enable(open->restored);
  }
  return !g_cancellable_set_error_if_cancelled(cancel, error);
}

static void
open_dm_done(gpointer data, const GError *error)
{
  OpenDm *open = data;
  gh_conversation_store_complete_open(open->task, open->blocked, open->restored, error);
}

static gboolean
delegate_submit_open(gpointer data, const gchar *id, gboolean probe, gboolean restore, GTask *task)
{
  GhStoreConversations *self = data;
  if (!gh_store_has_worker(self->store))
    return FALSE;
  OpenDm *open = g_new0(OpenDm, 1);
  open->task = g_object_ref(task);
  open->id = g_strdup(id);
  open->account = g_strdup(self->account);
  open->probe = probe;
  open->restore = restore;
  if (probe)
    gh_store_submit_read(self->store, read_open_dm, open_dm_done, open, open_dm_free);
  else
    gh_store_submit_metadata(self->store, read_open_dm, open_dm_done, open, open_dm_free);
  return TRUE;
}

/* Sets or lifts the block of a stored room and brings the attached model in
 * line: a blocked room leaves it, an unblocked one is listed again with its
 * newest page (none when nothing of it is stored, e.g. after Block on a
 * request, which forgot it). */
static gboolean
change_block(GhStoreConversations *self, const gchar *room_id, gboolean blocked,
             gboolean accept, GError **error)
{
  if (!check_open(self, error) || !check_room(self, room_id, error))
    return FALSE;
  g_autoptr(GhConversationStore) model = NULL;
  GhStore *store = self->store;
  gboolean found = FALSE, was_blocked = FALSE;
  gint64 id = 0;
  if (!gh_store_begin(store, error))
    return FALSE;
  if (!lookup_room(store, room_id, &found, &id, error) ||
      (found && !room_blocked(store, room_id, &was_blocked, error)))
    goto fail;

  /* An explicit Unblock can also remove a sender block whose room was
   * reopened or no longer exists. A confirmed New Message into a blocked
   * one-to-one room lifts both blocks, as sending in it does (T-enqueue). */
  gchar peer[65];
  gboolean contact_blocked = FALSE;
  if (!found && !blocked && !accept && direct_peer(self->account, room_id, peer) &&
      !sender_blocked(store, peer, &contact_blocked, error))
    goto fail;
  if (!found && !contact_blocked) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND,
                        "The conversation is not stored");
    goto fail;
  }
  gboolean update_room = found && (blocked || was_blocked || accept);
  if ((update_room && !update_block(store, id, blocked, accept, error)) ||
      ((!accept || was_blocked) && !set_direct_peer_block(store, self->account, room_id, blocked, error)))
    goto fail;
  if (!gh_store_commit(store, error))
    return FALSE;
  if (!update_room)
    return TRUE;

  model = g_weak_ref_get(&self->model);
  if (!model || g_strcmp0(gh_conversation_store_get_account(model), self->account) != 0)
    return TRUE;
  if (blocked) {
    gh_conversation_store_remove(model, room_id);
    return TRUE;
  }
  guint listed = 0;
  return restore_room(self, model, id, room_id, NULL, GH_STORE_CONVERSATIONS_PAGE_SIZE, FALSE, &listed,
                      error);
fail:
  gh_store_rollback(store);
  return FALSE;
}

static gboolean
unblock_room(GhStoreConversations *self, const gchar *room_id, gboolean accept, GError **error)
{
  return change_block(self, room_id, FALSE, accept, error);
}

gboolean
gh_store_conversations_set_blocked(GhStoreConversations *self, const gchar *room_id,
                                   gboolean blocked, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  return change_block(self, room_id, !!blocked, FALSE, error);
}

void
gh_store_blocked_room_free(GhStoreBlockedRoom *room)
{
  if (!room)
    return;
  g_free(room->room_id);
  g_free(room);
}

GPtrArray *
gh_store_conversations_list_blocked(GhStoreConversations *self, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), NULL);
  if (!check_open(self, error))
    return NULL;
  GhStore *store = self->store;
  sqlite3_stmt *stmt = prepare(store,
    "WITH people AS (SELECT CASE WHEN pubkey < ?1 THEN pubkey || ',' || ?1 "
    "                    ELSE ?1 || ',' || pubkey END AS room_key "
    "                FROM contacts WHERE blocked != 0), "
    "     keys AS (SELECT room_key FROM people UNION "
    "              SELECT backend_key FROM conversations WHERE backend = 1 AND request_state = 2) "
    "SELECT k.room_key, COALESCE(MAX(c.last_activity, c.forgotten_before), 0) AS activity, "
    "       EXISTS (SELECT 1 FROM messages m WHERE m.conversation_id = c.id), "
    "       EXISTS (SELECT 1 FROM people p WHERE p.room_key = k.room_key) "
    "FROM keys k LEFT JOIN conversations c ON c.backend = 1 AND c.backend_key = k.room_key "
    "ORDER BY activity DESC, k.room_key", error);
  if (!stmt)
    return NULL;
  g_autoptr(GPtrArray) rooms =
    g_ptr_array_new_with_free_func((GDestroyNotify)gh_store_blocked_room_free);
  BIND(bind_text(stmt, 1, self->account));
  gboolean has_row = FALSE;
  while (TRUE) {
    if (!step_row(store, stmt, &has_row, "Listing blocked conversations", error)) {
      sqlite3_finalize(stmt);
      return NULL;
    }
    if (!has_row)
      break;
    GhStoreBlockedRoom *room = g_new0(GhStoreBlockedRoom, 1);
    room->room_id = column_text(stmt, 0);
    room->last_activity = sqlite3_column_int64(stmt, 1);
    room->has_messages = sqlite3_column_int(stmt, 2) != 0;
    room->sender_blocked = sqlite3_column_int(stmt, 3) != 0;
    g_ptr_array_add(rooms, room);
  }
  sqlite3_finalize(stmt);
  return g_steal_pointer(&rooms);
fail:
  sqlite3_finalize(stmt);
  return NULL;
}

/* ---- Legacy seen file ------------------------------------------------------------------ */

gchar *
gh_store_conversations_legacy_seen_path(const gchar *state_dir, const gchar *account_pubkey)
{
  g_return_val_if_fail(account_pubkey != NULL, NULL);
  g_autofree gchar *dir = state_dir ? g_strdup(state_dir)
                                    : g_build_filename(g_get_user_state_dir(), "groundhog",
                                                       "nip17", NULL);
  g_autofree gchar *name = g_strconcat(account_pubkey, ".seen", NULL);
  return g_build_filename(dir, name, NULL);
}

/* Reads a private regular file without following a symlink. *out_missing
 * when there is none. */
static gboolean
read_seen_file(const gchar *path, gchar **out_contents, gsize *out_length,
               gboolean *out_missing, GError **error)
{
  *out_contents = NULL;
  *out_length = 0;
  *out_missing = FALSE;
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    int saved = errno;
    if (saved == ENOENT) {
      *out_missing = TRUE;
      return TRUE;
    }
    g_set_error(error, GH_STORE_ERROR,
                saved == ELOOP ? GH_STORE_ERROR_PERMISSIONS : GH_STORE_ERROR_FAILED,
                "Cannot open the legacy seen file: %s", g_strerror(saved));
    return FALSE;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid()) {
    close(fd);
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_PERMISSIONS,
                        "The legacy seen file is not a regular file of this user");
    return FALSE;
  }
  if (st.st_size > GH_STORE_CONVERSATIONS_MAX_SEEN_FILE) {
    close(fd);
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID,
                        "The legacy seen file is too large");
    return FALSE;
  }
  GByteArray *bytes = g_byte_array_sized_new((guint)st.st_size + 1);
  guint8 buffer[16384];
  gboolean ok = TRUE;
  while (ok) {
    ssize_t n = read(fd, buffer, sizeof buffer);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0) {
      g_set_error(error, GH_STORE_ERROR, GH_STORE_ERROR_FAILED,
                  "Cannot read the legacy seen file: %s", g_strerror(errno));
      ok = FALSE;
    } else if (n == 0) {
      break;
    } else if (bytes->len + (gsize)n > GH_STORE_CONVERSATIONS_MAX_SEEN_FILE) {
      g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID,
                          "The legacy seen file is too large");
      ok = FALSE;
    } else {
      g_byte_array_append(bytes, buffer, (guint)n);
    }
  }
  close(fd);
  if (!ok) {
    g_byte_array_unref(bytes);
    return FALSE;
  }
  *out_length = bytes->len;
  g_byte_array_append(bytes, (const guint8 *)"", 1);
  *out_contents = (gchar *)g_byte_array_free(bytes, FALSE);
  return TRUE;
}

static gboolean
seen_file_invalid(GError **error, const gchar *reason)
{
  g_set_error(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID,
              "Not a NIP-17 seen file: %s", reason);
  return FALSE;
}

/* Checks the header and every line; *out_entries is where the entries start
 * and *out_end where the complete lines end (a torn final line is left out). */
static gboolean
parse_seen_file(GhStoreConversations *self, const gchar *contents, gsize length,
                gsize *out_entries, gsize *out_end, GError **error)
{
  const gsize magic = strlen(SEEN_MAGIC);
  const gsize header = magic + 64 + 1;
  if (memchr(contents, '\0', length))
    return seen_file_invalid(error, "it holds a NUL byte");
  if (length < header || memcmp(contents, SEEN_MAGIC, magic) != 0 ||
      !is_hex64(contents + magic) || contents[magic + 64] != '\n')
    return seen_file_invalid(error, "no seen-set header");
  if (memcmp(contents + magic, self->account, 64) != 0) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_FOREIGN,
                        "The legacy seen file belongs to another account");
    return FALSE;
  }
  gsize end = header;
  while (end < length) {
    const gchar *line = contents + end;
    const gchar *newline = memchr(line, '\n', length - end);
    if (!newline)
      break; /* a torn final append, ignored like GhNip17Seen did */
    if (newline - line != SEEN_LINE - 1 ||
        (line[0] != 'w' && line[0] != 'r' && line[0] != 'x') || line[1] != ' ' ||
        !is_hex64(line + 2))
      return seen_file_invalid(error, "a malformed entry");
    end += SEEN_LINE;
  }
  *out_entries = header;
  *out_end = end;
  return TRUE;
}

gboolean
gh_store_conversations_import_seen_file(GhStoreConversations *self, const gchar *path,
                                        GhStoreSeenImport *out_stats, GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(self), FALSE);
  g_return_val_if_fail(path != NULL, FALSE);
  GhStoreSeenImport stats = { 0 };
  if (out_stats)
    *out_stats = stats;
  if (!check_open(self, error))
    return FALSE;
  GhStore *store = self->store;
  g_autofree gchar *contents = NULL;
  gsize length = 0, entries = 0, end = 0;
  gboolean missing = FALSE;
  if (!read_seen_file(path, &contents, &length, &missing, error))
    return FALSE;
  if (missing)
    return TRUE;
  if (!parse_seen_file(self, contents, length, &entries, &end, error))
    return FALSE;

  const gint64 now = gh_clock_get_unix(gh_store_get_clock(store));
  sqlite3_stmt *stmt = NULL;
  if (!gh_store_begin(store, error))
    return FALSE;
  stmt = prepare(store,
    "INSERT INTO seen (ns, id, first_seen) VALUES (?1, ?2, ?3) "
    "ON CONFLICT (ns, id) DO NOTHING", error);
  if (!stmt)
    goto fail;
  for (gsize off = entries; off < end; off += SEEN_LINE) {
    const gchar *line = contents + off;
    /* Only the rejected namespace: "w"/"r" keys of a memory-only inbox
     * would hide messages no store holds (see the header). */
    if (line[0] != 'x') {
      stats.dropped++;
      continue;
    }
    sqlite3_reset(stmt);
    BIND(sqlite3_bind_int64(stmt, 1, GH_STORE_SEEN_REJECTED_WRAP));
    BIND(sqlite3_bind_text(stmt, 2, line + 2, 64, SQLITE_STATIC));
    BIND(sqlite3_bind_int64(stmt, 3, now));
    if (!step_done(store, stmt, "Importing a rejected wrap id", error))
      goto fail;
    if (sqlite3_changes(gh_store_get_db(store)) > 0)
      stats.rejected++;
  }
  g_clear_pointer(&stmt, sqlite3_finalize);
  if (!gh_store_commit(store, error))
    return FALSE;
  if (out_stats)
    *out_stats = stats;
  /* Imported: the plaintext file goes. A failure is reported; the keys stay
   * imported and a retry deletes the file. */
  if (unlink(path) != 0 && errno != ENOENT) {
    g_set_error(error, GH_STORE_ERROR, GH_STORE_ERROR_FAILED,
                "Imported the legacy seen file but could not delete it: %s",
                g_strerror(errno));
    return FALSE;
  }
  return TRUE;

fail:
  sqlite3_finalize(stmt);
  gh_store_rollback(store);
  return FALSE;
}

GhMessagePolicy *
gh_store_conversations_get_policy(GhStoreConversations *self)
{
  return self->policy;
}

/* ---- Object ------------------------------------------------------------------------------ */

GhStoreConversations *
gh_store_conversations_new(GhStore *store)
{
  g_return_val_if_fail(store != NULL, NULL);
  GhStoreConversations *self = g_object_new(GH_TYPE_STORE_CONVERSATIONS, NULL);
  self->store = store;
  self->account = g_strdup(gh_store_get_account_pubkey(store));
  self->policy = gh_message_policy_new(self->account);
  return self;
}

void
gh_store_conversations_close(GhStoreConversations *self)
{
  g_return_if_fail(GH_IS_STORE_CONVERSATIONS(self));
  if (self->policy)
    gh_message_policy_close(self->policy);
  self->store = NULL;
}

static void
gh_store_conversations_finalize(GObject *object)
{
  GhStoreConversations *self = GH_STORE_CONVERSATIONS(object);
  if (self->policy)
    gh_message_policy_close(self->policy);
  g_clear_object(&self->policy);
  g_weak_ref_clear(&self->model);
  g_free(self->account);
  G_OBJECT_CLASS(gh_store_conversations_parent_class)->finalize(object);
}

static void
gh_store_conversations_class_init(GhStoreConversationsClass *klass)
{
  G_OBJECT_CLASS(klass)->finalize = gh_store_conversations_finalize;
  /* After a committed draft save, clear or forget of a room (its id): the
   * draft synchronization scheduler wakes on it (gh-draft-sync.h). */
  signals[SIGNAL_DRAFT_CHANGED] =
    g_signal_new("draft-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                 NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
gh_store_conversations_init(GhStoreConversations *self)
{
  g_weak_ref_init(&self->model, NULL);
}
