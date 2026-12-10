#include "gh-store-buzz.h"
#include "gh-store-nip29.h"

#include <glib/gstdio.h>
#include <sqlite3.h>
#include <string.h>

#define A "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
#define B "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
#define C "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"
#define D "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd"
#define E "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"
#define RELAY "wss://nos.lol"
#define OTHER "wss://relay.nostr.band"
#define CHANNEL "00000000-0000-4000-8000-000000000001"
#define CHANNEL2 "00000000-0000-4000-8000-000000000002"
#define UUID "00000000-0000-4000-8000-000000000003"
#define NOW G_GINT64_CONSTANT(1790000000)

static void
sql(sqlite3 *db, const gchar *text)
{
  char *error = NULL;
  if (sqlite3_exec(db, text, NULL, NULL, &error) != SQLITE_OK)
    g_error("Fixture SQL failed: %s", error);
  sqlite3_free(error);
}

static gint64
scalar(GhStore *store, const gchar *query)
{
  sqlite3_stmt *s = NULL;
  g_assert_cmpint(sqlite3_prepare_v2(gh_store_get_db(store), query, -1, &s, NULL), ==, SQLITE_OK);
  g_assert_cmpint(sqlite3_step(s), ==, SQLITE_ROW);
  gint64 n = sqlite3_column_int64(s, 0);
  sqlite3_finalize(s);
  return n;
}

static GhStore *
open_memory(GhClock *clock)
{
  g_autoptr(GError) error = NULL;
  GhStore *store = gh_store_open_ephemeral(A, clock, &error);
  g_assert_no_error(error);
  g_assert_nonnull(store);
  return store;
}

static void
add_workspace(GhStore *store, const gchar *relay)
{
  GhStoreBuzzWorkspace w = { .relay_url = relay, .created_at = NOW, .sync_read_state = TRUE };
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_store_buzz_add_workspace(store, &w, &error));
  g_assert_no_error(error);
}

static gint64
add_room(GhStore *store, const gchar *relay, const gchar *channel)
{
  gint64 room = 0;
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_store_nip29_save_group(store, relay, channel, "", NULL, "room", &room, &error));
  g_assert_no_error(error);
  g_assert_cmpint(room, >, 0);
  return room;
}

static void
admit(GhStore *store, const gchar *relay, const gchar *id, const gchar *parent, gint64 expires)
{
  g_autofree gchar *room_key = g_strconcat(relay, "\x1f", CHANNEL, NULL);
  GhStoreMessage m = { .backend = GH_STORE_BACKEND_NIP29, .backend_key = room_key,
    .backend_msg_id = id, .sender_pubkey = B, .kind = 9, .created_at = NOW,
    .body = "original", .raw_json = "{}", .reply_to = E, .buzz_thread_parent = parent,
    .expires_at = expires, .direction = GH_STORE_DIRECTION_IN };
  GhStoreAdmitResult result;
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_store_admit(store, &m, &result, NULL, &error));
  g_assert_no_error(error);
  g_assert_cmpint(result, ==, GH_STORE_ADMIT_STORED);
}

static gint64
enqueue(GhStore *store, gint64 room, const gchar *id, const gchar *parent)
{
  g_autofree gchar *op_id = gh_store_new_op_id();
  GhStoreOutgoing m = { .conversation_id = room, .op_id = op_id, .backend_msg_id = id,
    .sender_pubkey = A, .kind = 9, .created_at = NOW, .body = "queued", .rumor_json = "{}",
    .buzz_thread_parent = parent };
  g_autoptr(GError) error = NULL;
  gint64 outbox = 0;
  g_assert_true(gh_store_enqueue(store, &m, &outbox, NULL, &error));
  g_assert_no_error(error);
  return outbox;
}

static void
assert_schema(GhStore *store)
{
  g_assert_cmpint(scalar(store, "PRAGMA user_version"), ==, GH_STORE_SCHEMA_VERSION);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM schema_migrations"), ==, GH_STORE_SCHEMA_VERSION);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name LIKE 'buzz_%'"), ==, 6);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM pragma_table_info('messages') WHERE name='buzz_thread_parent' AND NOT \"notnull\""), ==, 1);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM pragma_foreign_key_check"), ==, 0);
}

static void
test_fresh(void)
{
  GhStore *store = open_memory(NULL);
  assert_schema(store);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM pragma_index_list('messages') WHERE name='messages_buzz_parent' AND partial"), ==, 1);
  gh_store_close(store);
}

/* Create a keyed, committed v15 fixture using only the released migrations.
 * No test changes user_version on an existing v16 database. */
static void
create_v15(const GhStoreConfig *config)
{
  g_autoptr(GError) error = NULL;
  g_autofree gchar *account_dir = gh_store_account_dir_path(config->data_dir, A, &error);
  g_assert_no_error(error);
  g_assert_cmpint(g_mkdir_with_parents(account_dir, 0700), ==, 0);
  g_autofree gchar *path = g_build_filename(account_dir, "store.db", NULL);
  sqlite3 *db = NULL;
  g_assert_cmpint(sqlite3_open(path, &db), ==, SQLITE_OK);
  g_assert_cmpint(g_chmod(path, 0600), ==, 0);
  sql(db, "PRAGMA key=\"x'2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a2a'\"; BEGIN IMMEDIATE;");
  const GhStoreMigration *migrations = gh_store_schema_get_migrations(NULL);
  for (guint i = 0; i < 15; i++) {
    sql(db, migrations[i].sql);
    char *record = sqlite3_mprintf("INSERT INTO schema_migrations(version,applied_at,description) VALUES(%d,1,%Q)",
                                  migrations[i].version, migrations[i].description);
    sql(db, record);
    sqlite3_free(record);
  }
  sql(db, "INSERT INTO meta(key,value) VALUES('account_pubkey','" A "'),('store_id','" UUID "'),('created_at','1');"
          "INSERT INTO conversations(id,backend,backend_key,title,created_at,last_activity) VALUES(1,1,'legacy','kept',1,2);"
          "INSERT INTO messages(conversation_id,backend_msg_id,sender_pubkey,kind,created_at,received_at,direction,body,raw_json,reply_to)"
          "VALUES(1,'" B "','" C "',14,2,2,0,'legacy body','{}','" D "');"
          "PRAGMA user_version=15; COMMIT;");
  g_assert_cmpint(sqlite3_close(db), ==, SQLITE_OK);
}

static void
test_upgrade_reopen_account_removal(void)
{
  g_autoptr(GError) error = NULL;
  g_autofree gchar *dir = g_dir_make_tmp("buzz-store-XXXXXX", &error);
  g_assert_no_error(error);
  guint8 raw[GH_STORE_KEY_SIZE];
  memset(raw, 42, sizeof(raw));
  g_autoptr(GBytes) key = g_bytes_new(raw, sizeof(raw));
  GhStoreConfig config = { .account_pubkey = A, .data_dir = dir };
  create_v15(&config);
  for (guint i = 0; i < 2; i++) {
    GhStore *store = gh_store_open_with_key(&config, key, UUID, GH_STORE_OPEN_NONE, &error);
    g_assert_no_error(error);
    g_assert_nonnull(store);
    assert_schema(store);
    g_assert_cmpint(scalar(store, "SELECT count(*) FROM messages WHERE body='legacy body' AND reply_to='" D "' AND buzz_thread_parent IS NULL"), ==, 1);
    g_assert_cmpint(scalar(store, "SELECT count(*) FROM conversations WHERE id=1 AND backend=1 AND title='kept'"), ==, 1);
    if (i == 0) {
      add_workspace(store, RELAY);
      GhStoreBuzzWorkspace workspace = { .relay_url = RELAY, .share_presence = TRUE };
      g_assert_true(gh_store_buzz_update_workspace(store, &workspace, &error));
      gint64 room = add_room(store, RELAY, CHANNEL);
      admit(store, RELAY, C, B, 0);
      GhStoreBuzzReadRow row = { .unread = 7, .mentions = 2, .latest_id = C };
      g_assert_true(gh_store_buzz_put_read_row(store, room, &row, &error));
      gh_store_close(store);
    } else {
      g_autoptr(GPtrArray) rows = gh_store_buzz_list_workspaces(store, &error);
      g_assert_no_error(error);
      g_assert_cmpuint(rows->len, ==, 1);
      GhStoreBuzzWorkspace *workspace = rows->pdata[0];
      g_assert_true(workspace->share_presence);
      g_assert_false(workspace->share_typing);
      g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_read_rows WHERE unread=7 AND mentions=2"), ==, 1);
      gint64 room = scalar(store, "SELECT conversation_id FROM nip29_groups");
      g_autoptr(GhStoreNip29BuzzMessage) m = gh_store_nip29_get_buzz_message(store, room, C, &error);
      g_assert_no_error(error);
      g_assert_nonnull(m);
      g_assert_cmpstr(m->thread_parent, ==, B);
      g_autofree gchar *path = g_strdup(gh_store_get_path(store));
      g_assert_true(gh_store_forget(store, NULL, &error));
      g_assert_no_error(error);
      g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    }
  }
  GhStore *store = gh_store_open_with_key(&config, key, UUID, GH_STORE_OPEN_CREATE, &error);
  g_assert_no_error(error);
  g_autoptr(GPtrArray) workspaces = gh_store_buzz_list_workspaces(store, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(workspaces->len, ==, 0);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_read_rows"), ==, 0);
  g_assert_true(gh_store_forget(store, NULL, &error));
  g_assert_no_error(error);
  g_autofree gchar *accounts = g_build_filename(dir, "groundhog", "accounts", NULL);
  g_autofree gchar *app = g_build_filename(dir, "groundhog", NULL);
  g_assert_cmpint(g_rmdir(accounts), ==, 0);
  g_assert_cmpint(g_rmdir(app), ==, 0);
  g_assert_cmpint(g_rmdir(dir), ==, 0);
}

static void
put(GhStore *store, gint64 room, GhStoreBuzzEvidenceKind kind, const gchar *target,
    const gchar *id, const gchar *json, gboolean pending, guint *evicted)
{
  GhStoreBuzzEvidence e = { kind, id, target, json, NOW, pending };
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_store_buzz_put_evidence(store, room, &e, evicted, &error));
  g_assert_no_error(error);
}

static void
expect_edit(GhStore *store, gint64 room, const gchar *target, const gchar *expected)
{
  g_autoptr(GError) error = NULL;
  g_autofree gchar *winner = gh_store_buzz_lookup_edit(store, room, target, &error);
  g_assert_no_error(error);
  g_assert_cmpstr(winner, ==, expected);
}

static gboolean
abort_projection(GhStore *store, gpointer data, GError **error)
{
  gint64 room = *(gint64 *) data;
  put(store, room, GH_STORE_BUZZ_EDIT, B, D, "rolled back", FALSE, NULL);
  return gh_store_buzz_project_message(store, room, E, "no such original", FALSE, FALSE, error);
}

static void
test_evidence_projection(void)
{
  GhStore *store = open_memory(NULL);
  add_workspace(store, RELAY);
  add_workspace(store, OTHER);
  gint64 room = add_room(store, RELAY, CHANNEL), other = add_room(store, OTHER, CHANNEL);
  admit(store, RELAY, B, NULL, 0);
  admit(store, OTHER, B, NULL, 0);
  put(store, room, GH_STORE_BUZZ_EDIT, B, D, "winner", TRUE, NULL);
  expect_edit(store, room, B, NULL);
  put(store, room, GH_STORE_BUZZ_EDIT, B, C, "older", FALSE, NULL);
  put(store, room, GH_STORE_BUZZ_EDIT, B, D, "winner", FALSE, NULL);
  put(store, room, GH_STORE_BUZZ_EDIT, B, D, "untrusted replay", TRUE, NULL);
  expect_edit(store, room, B, "winner");
  expect_edit(store, other, B, NULL);
  put(store, room, GH_STORE_BUZZ_TOMBSTONE, D, E, "delete edit", TRUE, NULL);
  g_autoptr(GError) error = NULL;
  gboolean deleted = TRUE;
  g_assert_true(gh_store_buzz_has_tombstone(store, room, D, &deleted, &error));
  g_assert_false(deleted);
  expect_edit(store, room, B, "winner");
  put(store, room, GH_STORE_BUZZ_TOMBSTONE, D, E, "delete edit", FALSE, NULL);
  expect_edit(store, room, B, "older");
  g_assert_true(gh_store_buzz_has_tombstone(store, room, D, &deleted, &error));
  g_assert_true(deleted);
  g_assert_true(gh_store_buzz_has_tombstone(store, other, D, &deleted, &error));
  g_assert_false(deleted);
  gboolean more = FALSE;
  g_autoptr(GPtrArray) rows = gh_store_buzz_list_evidence(store, room, B, 1, &more, &error);
  g_assert_no_error(error);
  g_assert_true(more);
  g_assert_cmpuint(rows->len, ==, 1);
  GhStoreBuzzEvidence *first = g_ptr_array_index(rows, 0);
  g_assert_cmpstr(first->event_json, ==, "winner");
  g_assert_false(first->pending);
  put(store, room, GH_STORE_BUZZ_TOMBSTONE, B, E, "delete original", FALSE, NULL);
  expect_edit(store, room, B, NULL);
  g_assert_true(gh_store_buzz_project_message(store, room, B, "edited", FALSE, TRUE, &error));
  g_autoptr(GhStoreNip29BuzzMessage) m = gh_store_nip29_get_buzz_message(store, room, B, &error);
  g_assert_no_error(error);
  g_assert_cmpstr(m->raw_json, ==, "{}");
  g_assert_cmpstr(m->body, ==, "edited");
  g_assert_true(m->hidden);
  g_assert_cmpint(m->seq, >, 0);
  g_assert_false(gh_store_transaction(store, abort_projection, &other, &error));
  g_assert_error(error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND);
  expect_edit(store, other, B, NULL);
  gh_store_close(store);
}

static void
test_pending_bounds(void)
{
  g_autoptr(GhClock) clock = gh_clock_new_fake(NOW * G_USEC_PER_SEC);
  GhStore *store = open_memory(clock);
  add_workspace(store, RELAY);
  add_workspace(store, OTHER);
  gint64 room = add_room(store, RELAY, CHANNEL), room2 = add_room(store, RELAY, CHANNEL2);
  gint64 other = add_room(store, OTHER, CHANNEL);
  put(store, other, GH_STORE_BUZZ_EDIT, A, B, "other pending", TRUE, NULL);
  put(store, room, GH_STORE_BUZZ_TOMBSTONE, B, C, "retained", FALSE, NULL);
  put(store, room2, GH_STORE_BUZZ_TOMBSTONE, D, C, "oldest", TRUE, NULL);
  gh_clock_fake_advance(clock, 1);
  guint evicted = 0;
  for (guint i = 0; i < GH_STORE_BUZZ_PENDING_LIMIT; i++) {
    g_autofree gchar *id = g_strdup_printf("%064x", i);
    put(store, room, GH_STORE_BUZZ_EDIT, D, id, "pending", TRUE, &evicted);
  }
  g_assert_cmpuint(evicted, ==, 1);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_event_tombstones WHERE pending_received_at IS NOT NULL"), ==, 0);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_edits"), ==, GH_STORE_BUZZ_PENDING_LIMIT + 1);
  gh_clock_fake_advance(clock, G_TIME_SPAN_DAY - 1);
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_store_buzz_prune_pending(store, OTHER, &evicted, &error));
  g_assert_cmpuint(evicted, ==, 1);
  g_assert_true(gh_store_buzz_prune_pending(store, RELAY, &evicted, &error));
  g_assert_cmpuint(evicted, ==, 0);
  gh_clock_fake_advance(clock, 1);
  g_autoptr(GPtrArray) hidden = gh_store_buzz_list_evidence(store, room, D, 10, NULL, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(hidden->len, ==, 0);
  GhStorePurgeStats stats;
  g_assert_true(gh_store_purge(store, 0, &stats, &error));
  g_assert_no_error(error);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_edits"), ==, 0);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_event_tombstones"), ==, 1);
  gh_store_close(store);
}

static void
test_threads_retention_cancel(void)
{
  g_autoptr(GhClock) clock = gh_clock_new_fake(NOW * G_USEC_PER_SEC);
  GhStore *store = open_memory(clock);
  add_workspace(store, RELAY);
  add_workspace(store, OTHER);
  gint64 room = add_room(store, RELAY, CHANNEL);
  add_room(store, OTHER, CHANNEL);
  admit(store, RELAY, B, NULL, 0);
  admit(store, RELAY, C, B, NOW + 1);
  admit(store, OTHER, C, B, 0);
  gint64 outbox = enqueue(store, room, D, B);
  g_autoptr(GError) error = NULL;
  gboolean more = FALSE;
  g_autoptr(GPtrArray) first = gh_store_nip29_list_buzz_children(store, room, B, NULL, 1, &more, &error);
  g_assert_no_error(error);
  g_assert_true(more);
  g_assert_cmpuint(first->len, ==, 1);
  GhStoreNip29BuzzMessage *m = g_ptr_array_index(first, 0);
  g_assert_cmpstr(m->event_id, ==, C);
  g_assert_cmpstr(m->thread_parent, ==, B);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM messages WHERE reply_to='" E "' AND backend_msg_id='" C "'"), ==, 2);
  g_autoptr(GPtrArray) second = gh_store_nip29_list_buzz_children(store, room, B, C, 1, &more, &error);
  g_assert_no_error(error);
  g_assert_false(more);
  g_assert_cmpuint(second->len, ==, 1);
  m = g_ptr_array_index(second, 0);
  g_assert_cmpstr(m->event_id, ==, D);
  put(store, room, GH_STORE_BUZZ_EDIT, C, E, "expire with message", FALSE, NULL);
  put(store, room, GH_STORE_BUZZ_EDIT, D, A, "cancel with message", FALSE, NULL);
  put(store, room, GH_STORE_BUZZ_TOMBSTONE, E, B, "retained", FALSE, NULL);
  g_assert_true(gh_store_outbox_delete(store, outbox, &error));
  g_assert_no_error(error);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_edits"), ==, 1);
  gh_clock_fake_advance(clock, G_TIME_SPAN_SECOND);
  GhStorePurgeStats stats;
  g_assert_true(gh_store_purge(store, 0, &stats, &error));
  g_assert_no_error(error);
  g_assert_cmpuint(stats.n_expired, ==, 1);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_edits"), ==, 0);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_event_tombstones"), ==, 1);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM messages WHERE buzz_thread_parent IS NOT NULL"), ==, 1);
  g_assert_true(gh_store_forget_conversation(store, room, &error));
  g_assert_no_error(error);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_event_tombstones"), ==, 0);
  gh_store_close(store);
}

static void
test_reads_votes_workspace_removal(void)
{
  GhStore *store = open_memory(NULL);
  add_workspace(store, RELAY);
  add_workspace(store, OTHER);
  gint64 room = add_room(store, RELAY, CHANNEL), other = add_room(store, OTHER, CHANNEL);
  admit(store, RELAY, B, NULL, 0);
  enqueue(store, room, C, B);
  g_autoptr(GError) error = NULL;
  GhStoreBuzzWorkspace w = { .relay_url = RELAY, .display_name = "Workspace", .relay_pubkey = A,
    .created_at = NOW + 1, .claim_pending = TRUE, .share_presence = TRUE, .share_typing = TRUE };
  g_assert_true(gh_store_buzz_update_workspace(store, &w, &error));
  add_workspace(store, RELAY);
  g_autoptr(GPtrArray) ws = gh_store_buzz_list_workspaces(store, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(ws->len, ==, 2);
  /* Both rows have the same time; nos.lol sorts first. */
  GhStoreBuzzWorkspace *saved = g_ptr_array_index(ws, 0);
  g_assert_cmpstr(saved->display_name, ==, "Workspace");
  g_assert_cmpstr(saved->relay_pubkey, ==, A);
  g_assert_true(saved->claim_pending);
  g_assert_true(saved->share_presence);
  g_assert_true(saved->share_typing);
  g_assert_false(saved->sync_read_state);
  g_assert_cmpint(saved->created_at, ==, NOW);
  GhStoreBuzzReadIntent old = { CHANNEL, NULL, B, NOW }, newer = { CHANNEL, NULL, C, NOW + 1 };
  GhStoreBuzzReadIntent thread = { CHANNEL, B, D, NOW + 2 };
  g_assert_true(gh_store_buzz_queue_read(store, RELAY, &old, &error));
  g_assert_true(gh_store_buzz_queue_read(store, RELAY, &newer, &error));
  g_assert_true(gh_store_buzz_queue_read(store, RELAY, &old, &error));
  g_assert_true(gh_store_buzz_queue_read(store, RELAY, &thread, &error));
  g_assert_true(gh_store_buzz_queue_read(store, OTHER, &old, &error));
  g_assert_true(gh_store_buzz_ack_read(store, RELAY, &old, &error));
  gboolean more;
  g_autoptr(GPtrArray) intents = gh_store_buzz_list_intents(store, RELAY, 1, &more, &error);
  g_assert_no_error(error);
  g_assert_true(more);
  GhStoreBuzzReadIntent *intent = g_ptr_array_index(intents, 0);
  g_assert_cmpstr(intent->message_id, ==, C);
  g_assert_cmpstr(intent->root_id, ==, "");
  g_assert_true(gh_store_buzz_ack_read(store, RELAY, &newer, &error));
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_read_intents"), ==, 2);
  GhStoreBuzzReadRow row = { NULL, B, C, 3, 1 }, thread_row = { B, NULL, D, 5, 2 };
  g_assert_true(gh_store_buzz_put_read_row(store, room, &row, &error));
  row.unread = 4;
  g_assert_true(gh_store_buzz_put_read_row(store, room, &row, &error));
  g_assert_true(gh_store_buzz_put_read_row(store, room, &thread_row, &error));
  g_assert_true(gh_store_buzz_put_read_row(store, other, &row, &error));
  g_autoptr(GPtrArray) rows = gh_store_buzz_list_read_rows(store, room, 1, &more, &error);
  g_assert_no_error(error);
  g_assert_true(more);
  GhStoreBuzzReadRow *read = g_ptr_array_index(rows, 0);
  g_assert_cmpint(read->unread, ==, 4);
  g_assert_cmpstr(read->read_through_id, ==, B);
  g_assert_true(gh_store_buzz_clear_read_rows(store, RELAY, &error));
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_read_rows"), ==, 1);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_read_intents"), ==, 2);
  g_assert_true(gh_store_buzz_put_read_row(store, room, &row, &error));
  GhStoreBuzzVote vote = { B, A, C, NOW, 1 }, changed = { B, A, D, NOW, -1 };
  GhStoreBuzzVote peer = { B, B, E, NOW, 1 };
  g_assert_true(gh_store_buzz_put_vote(store, room, &vote, &error));
  g_assert_true(gh_store_buzz_put_vote(store, room, &changed, &error));
  g_assert_true(gh_store_buzz_put_vote(store, room, &vote, &error));
  g_assert_true(gh_store_buzz_put_vote(store, room, &peer, &error));
  gint64 tally = 0;
  gint own = 0;
  g_assert_true(gh_store_buzz_vote_tally(store, room, B, A, &tally, &own, &error));
  g_assert_no_error(error);
  g_assert_cmpint(tally, ==, 0);
  g_assert_cmpint(own, ==, -1);
  vote.direction = 0;
  g_assert_false(gh_store_buzz_put_vote(store, room, &vote, &error));
  g_assert_nonnull(error);
  g_clear_error(&error);
  put(store, room, GH_STORE_BUZZ_EDIT, B, E, "edit", FALSE, NULL);
  put(store, room, GH_STORE_BUZZ_TOMBSTONE, C, E, "deletion", FALSE, NULL);
  sql(gh_store_get_db(store), "CREATE TRIGGER fail_remove BEFORE DELETE ON buzz_workspaces BEGIN SELECT RAISE(ABORT,'injected'); END;");
  g_assert_false(gh_store_buzz_remove_workspace(store, RELAY, &error));
  g_assert_nonnull(error);
  g_clear_error(&error);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM messages"), ==, 2);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_votes"), ==, 2);
  sql(gh_store_get_db(store), "DROP TRIGGER fail_remove;");
  g_assert_true(gh_store_buzz_remove_workspace(store, RELAY, &error));
  g_assert_no_error(error);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM messages"), ==, 0);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM outbox"), ==, 0);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM nip29_groups"), ==, 1);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM conversations"), ==, 1);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_workspaces"), ==, 1);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_read_intents"), ==, 1);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_read_rows"), ==, 1);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_votes"), ==, 0);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_edits"), ==, 0);
  g_assert_cmpint(scalar(store, "SELECT count(*) FROM buzz_event_tombstones"), ==, 0);
  gh_store_close(store);
}

int
main(int argc, char **argv)
{
  g_test_init(&argc, &argv, NULL);
  g_test_add_func("/buzz/store/fresh", test_fresh);
  g_test_add_func("/buzz/store/upgrade-reopen-account-removal", test_upgrade_reopen_account_removal);
  g_test_add_func("/buzz/store/evidence-projection", test_evidence_projection);
  g_test_add_func("/buzz/store/pending-bounds", test_pending_bounds);
  g_test_add_func("/buzz/store/threads-retention-cancel", test_threads_retention_cancel);
  g_test_add_func("/buzz/store/reads-votes-workspace-removal", test_reads_votes_workspace_removal);
  return g_test_run();
}
