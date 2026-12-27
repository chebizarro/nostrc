#include "../app/agent-activity-fixture.h"
#include "gh-store-agent-activity.h"

#include <glib/gstdio.h>
#include <sqlite3.h>

#define NOW G_GINT64_CONSTANT(1797782500)

static gint64
sql_int(GhStore *store, const gchar *sql)
{
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint(sqlite3_prepare_v2(gh_store_get_db(store), sql, -1, &stmt, NULL), ==, SQLITE_OK);
  g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
  gint64 value = sqlite3_column_int64(stmt, 0);
  g_assert_cmpint(sqlite3_finalize(stmt), ==, SQLITE_OK);
  return value;
}

static void
exec_sql(GhStore *store, const gchar *sql)
{
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_store_exec(store, sql, &error));
  g_assert_no_error(error);
}

static GhStore *
open_disk(const GhStoreConfig *config, GhStoreOpenFlags flags)
{
  guint8 test_key[GH_STORE_KEY_SIZE] = { 42, 19 };
  g_autoptr(GBytes) key = g_bytes_new_static(test_key, sizeof test_key);
  g_autoptr(GError) error = NULL;
  GhStore *store = gh_store_open_with_key(config, key, "93fece32-512b-4345-9293-deb83ff3cff3", flags, &error);
  g_assert_no_error(error);
  g_assert_nonnull(store);
  return store;
}

static GhStore *
open_memory(JsonObject *vector, GhClock *clock)
{
  g_autoptr(GError) error = NULL;
  GhStore *store = gh_store_open_ephemeral(activity_recipient(vector), clock, &error);
  g_assert_no_error(error);
  g_assert_nonnull(store);
  g_assert_null(gh_store_get_path(store));
  return store;
}

static gchar *
wrap(guint serial)
{
  return g_strdup_printf("%064x", serial);
}

static void
admit(GhStore *store, GhAgentActivityEvent *event, guint serial, GhStoreDisposition policy,
      GhStoreAgentActivityResult expected)
{
  g_autofree gchar *wrap_id = wrap(serial);
  g_autoptr(GError) error = NULL;
  GhStoreAgentActivityResult result;
  g_assert_true(gh_store_agent_activity_admit(store, event, wrap_id, policy, &result, &error));
  g_assert_no_error(error);
  g_assert_cmpint(result, ==, expected);
}

static GPtrArray *
window(GhStore *store, const gchar *room, gint64 start, gint64 end)
{
  g_autoptr(GError) error = NULL;
  GPtrArray *rows = gh_store_agent_activity_query_window(store, GH_STORE_BACKEND_NIP17, room,
    start, end, gh_clock_get_unix(gh_store_get_clock(store)), &error);
  g_assert_no_error(error);
  g_assert_nonnull(rows);
  return rows;
}

static GPtrArray *
chain(GhStore *store, GhAgentActivityEvent *event)
{
  g_autoptr(GError) error = NULL;
  GPtrArray *rows = gh_store_agent_activity_query_chain(store, GH_STORE_BACKEND_NIP17,
    event->room_key, event->author, event->root_id, gh_clock_get_unix(gh_store_get_clock(store)), &error);
  g_assert_no_error(error);
  g_assert_nonnull(rows);
  return rows;
}

static void
test_migrate_restart_and_forget_account(void)
{
  g_autoptr(JsonParser) parser = activity_fixture();
  JsonArray *vectors = activity_vectors(parser, 0);
  JsonObject *first = json_array_get_object_element(vectors, 0);
  g_autoptr(GhAgentActivityEvent) root = activity_valid(first);
  g_autoptr(GhAgentActivityEvent) revision = activity_valid(json_array_get_object_element(vectors, 3));
  g_autoptr(GError) error = NULL;
  g_autofree gchar *directory = g_dir_make_tmp("groundhog-activity-store-XXXXXX", &error);
  g_assert_no_error(error);
  g_autoptr(GhClock) clock = gh_clock_new_fake(NOW * G_USEC_PER_SEC);
  GhStoreConfig config = { .data_dir = directory, .account_pubkey = activity_recipient(first), .clock = clock };
  GhStore *store = open_disk(&config, GH_STORE_OPEN_CREATE);
  g_autofree gchar *path = g_strdup(gh_store_get_path(store));
  g_autofree gchar *rejected = wrap(9);
  g_assert_true(gh_store_seen_add(store, GH_STORE_SEEN_REJECTED_WRAP, rejected, &error));
  /* Reconstruct v16: drop the two tables added since (and their indexes). */
  exec_sql(store, "DROP TABLE mls_departures; DROP TABLE agent_activity_events; DELETE FROM schema_migrations WHERE version>16;"
                  " PRAGMA user_version=16;");
  gh_store_close(store);

  store = open_disk(&config, GH_STORE_OPEN_NONE);
  g_assert_cmpint(sql_int(store, "PRAGMA user_version"), ==, GH_STORE_SCHEMA_VERSION);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM schema_migrations WHERE version=17"), ==, 1);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM seen WHERE ns=5"), ==, 1);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM sqlite_master WHERE name='agent_activity_upgrade'"), ==, 0);
  admit(store, revision, 1, GH_STORE_DISPOSITION_VISIBLE, GH_STORE_AGENT_ACTIVITY_NEW);
  g_autoptr(GPtrArray) orphan = window(store, root->room_key, revision->created_at, revision->created_at);
  g_assert_cmpuint(orphan->len, ==, 1);
  admit(store, root, 2, GH_STORE_DISPOSITION_VISIBLE, GH_STORE_AGENT_ACTIVITY_NEW);
  gh_store_close(store);

  store = open_disk(&config, GH_STORE_OPEN_NONE);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM schema_migrations"), ==, GH_STORE_SCHEMA_VERSION);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM conversations"), ==, 0);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM messages"), ==, 0);
  g_autoptr(GPtrArray) revision_page = window(store, root->room_key, revision->created_at, revision->created_at);
  g_assert_cmpuint(revision_page->len, ==, 0);
  g_autoptr(GPtrArray) rows = window(store, root->room_key, root->created_at, root->created_at);
  g_assert_cmpuint(rows->len, ==, 2); /* Inclusive window, complete chain. */
  g_autoptr(GPtrArray) turn_rows = gh_store_agent_activity_query_dm_turn(store, root->room_key,
    root->author, root->request_id, root->turn_id, NOW, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(turn_rows->len, ==, 2);
  g_autoptr(GPtrArray) events = g_ptr_array_new_with_free_func((GDestroyNotify)gh_agent_activity_event_free);
  for (guint i = 0; i < rows->len; i++) {
    GhStoreAgentActivityRow *row = g_ptr_array_index(rows, i);
    g_assert_cmpstr(row->root_id, ==, root->event_id);
    g_assert_false(row->has_expires_at);
    g_assert_false(row->has_mls_epoch);
    GhAgentActivityEvent *e = gh_agent_activity_dm_parse(row->raw_json, row->author, config.account_pubkey, &error);
    g_assert_no_error(error);
    g_assert_nonnull(e);
    g_ptr_array_add(events, e);
  }
  g_autoptr(GhAgentActivityItem) item = gh_agent_activity_item_new(root->backend, root->room_key, root->author, root->root_id);
  g_autoptr(GhAgentActivityPresentation) p = gh_agent_activity_dm_reduce(item, events, NULL);
  g_assert_false(p->provisional);
  g_assert_cmpint(p->state, ==, GH_AGENT_ACTIVITY_DONE);
  g_assert_cmpint(p->created_at, ==, root->created_at);

  g_assert_true(gh_store_forget(store, NULL, &error));
  g_assert_no_error(error);
  g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
  store = open_disk(&config, GH_STORE_OPEN_CREATE);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM agent_activity_events"), ==, 0);
  g_assert_true(gh_store_forget(store, NULL, &error));
  g_assert_no_error(error);
  g_autofree gchar *accounts = g_build_filename(directory, "groundhog", "accounts", NULL);
  g_autofree gchar *app = g_build_filename(directory, "groundhog", NULL);
  g_assert_cmpint(g_rmdir(accounts), ==, 0);
  g_assert_cmpint(g_rmdir(app), ==, 0);
  g_assert_cmpint(g_rmdir(directory), ==, 0);
}

static void
test_atomic_admission(void)
{
  g_autoptr(JsonParser) parser = activity_fixture();
  JsonObject *vector = json_array_get_object_element(activity_vectors(parser, 0), 0);
  g_autoptr(GhAgentActivityEvent) event = activity_valid(vector);
  GhStore *store = open_memory(vector, NULL);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *wrap_id = wrap(1);
  exec_sql(store, "CREATE TRIGGER fail_activity BEFORE INSERT ON agent_activity_events"
                  " BEGIN SELECT RAISE(ABORT,'injected'); END;");
  g_assert_false(gh_store_agent_activity_admit(store, event, wrap_id, GH_STORE_DISPOSITION_VISIBLE, NULL, &error));
  g_assert_nonnull(error);
  g_clear_error(&error);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM agent_activity_events"), ==, 0);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM seen"), ==, 0);
  exec_sql(store, "DROP TRIGGER fail_activity");
  g_assert_true(gh_store_begin(store, &error));
  admit(store, event, 1, GH_STORE_DISPOSITION_VISIBLE, GH_STORE_AGENT_ACTIVITY_NEW);
  gh_store_rollback(store);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM agent_activity_events"), ==, 0);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM seen"), ==, 0);
  admit(store, event, 1, GH_STORE_DISPOSITION_VISIBLE, GH_STORE_AGENT_ACTIVITY_NEW);
  admit(store, event, 1, GH_STORE_DISPOSITION_VISIBLE, GH_STORE_AGENT_ACTIVITY_DUPLICATE);
  admit(store, event, 2, GH_STORE_DISPOSITION_VISIBLE, GH_STORE_AGENT_ACTIVITY_DUPLICATE);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM agent_activity_events"), ==, 1);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM seen WHERE ns=1"), ==, 2);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM seen WHERE ns=2"), ==, 1);
  gh_store_close(store);
}

static void
test_retention_forget_and_policy(void)
{
  g_autoptr(JsonParser) parser = activity_fixture();
  JsonArray *vectors = activity_vectors(parser, 0);
  JsonObject *vector = json_array_get_object_element(vectors, 0);
  g_autoptr(GhAgentActivityEvent) root = activity_valid(vector);
  g_autoptr(GhAgentActivityEvent) tool = activity_valid(json_array_get_object_element(vectors, 1));
  g_autoptr(GhAgentActivityEvent) tool_edit = activity_valid(json_array_get_object_element(vectors, 2));
  g_autoptr(GhAgentActivityEvent) edit = activity_valid(json_array_get_object_element(vectors, 3));
  g_autoptr(GhClock) clock = gh_clock_new_fake(NOW * G_USEC_PER_SEC);
  GhStore *store = open_memory(vector, clock);
  g_autoptr(GError) error = NULL;
  admit(store, root, 1, GH_STORE_DISPOSITION_VISIBLE, GH_STORE_AGENT_ACTIVITY_NEW);
  gh_clock_fake_advance(clock, 2 * G_USEC_PER_SEC);
  admit(store, edit, 2, GH_STORE_DISPOSITION_VISIBLE, GH_STORE_AGENT_ACTIVITY_NEW);
  admit(store, tool, 3, GH_STORE_DISPOSITION_RETAIN_HIDDEN, GH_STORE_AGENT_ACTIVITY_HIDDEN);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM agent_activity_events"), ==, 3);
  g_assert_true(gh_store_purge(store, NOW + 1, NULL, &error));
  g_assert_no_error(error);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM agent_activity_events"), ==, 2);
  g_autoptr(GPtrArray) retained = chain(store, edit);
  g_assert_cmpuint(retained->len, ==, 0); /* Root's durable seen evidence outlives its JSON. */
  g_autoptr(GPtrArray) rows = window(store, root->room_key, 0, G_MAXINT64);
  g_assert_cmpuint(rows->len, ==, 1); /* Hidden evidence awaits current policy, not projection. */
  admit(store, root, 4, GH_STORE_DISPOSITION_VISIBLE, GH_STORE_AGENT_ACTIVITY_DUPLICATE);

  gint64 room_id = 0;
  g_assert_true(gh_store_ensure_conversation(store, GH_STORE_BACKEND_NIP17, tool->room_key,
      GH_STORE_REQUEST_ACCEPTED, &room_id, &error));
  g_assert_true(gh_store_forget_conversation(store, room_id, &error));
  g_assert_no_error(error);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM agent_activity_events"), ==, 0);
  admit(store, tool, 5, GH_STORE_DISPOSITION_VISIBLE, GH_STORE_AGENT_ACTIVITY_DUPLICATE);
  admit(store, tool_edit, 6, GH_STORE_DISPOSITION_VISIBLE, GH_STORE_AGENT_ACTIVITY_HIDDEN);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM agent_activity_events"), ==, 0);
  gh_store_close(store);

  store = open_memory(vector, clock);
  admit(store, tool, 1, GH_STORE_DISPOSITION_DROP, GH_STORE_AGENT_ACTIVITY_HIDDEN);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM agent_activity_events"), ==, 0);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM seen"), ==, 2);
  admit(store, tool, 2, GH_STORE_DISPOSITION_VISIBLE, GH_STORE_AGENT_ACTIVITY_DUPLICATE);
  gh_store_close(store);
}

static void
test_expiry_and_live_exclusion(void)
{
  g_autoptr(JsonParser) parser = activity_fixture();
  JsonArray *vectors = activity_vectors(parser, 1);
  JsonObject *vector = json_array_get_object_element(vectors, 0);
  g_autoptr(GhAgentActivityEvent) root = activity_valid(vector);
  g_autoptr(GhAgentActivityEvent) rev = activity_valid(json_array_get_object_element(vectors, 6));
  g_autoptr(GError) error = NULL;
  g_autoptr(GhClock) clock = gh_clock_new_fake(NOW * G_USEC_PER_SEC);
  GhStore *store = open_memory(vector, clock);
  g_autoptr(GhAgentActivityEvent) reasoning = activity_parse(json_array_get_object_element(vectors, 2), &error);
  g_assert_null(reasoning);
  g_assert_error(error, GH_AGENT_ACTIVITY_DM_ERROR, GH_AGENT_ACTIVITY_DM_ERROR_CARRIER);
  g_clear_error(&error);
  root->live_until = (GhAgentActivityOptionalInt){ TRUE, NOW + 1 };
  g_autofree gchar *wrap_id = wrap(1);
  g_assert_false(gh_store_agent_activity_admit(store, root, wrap_id, GH_STORE_DISPOSITION_VISIBLE, NULL, &error));
  g_assert_error(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID);
  g_clear_error(&error);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM seen"), ==, 0);
  root->live_until.present = FALSE;
  root->expires_at = (GhAgentActivityOptionalInt){ TRUE, NOW + 1 };
  admit(store, root, 1, GH_STORE_DISPOSITION_VISIBLE, GH_STORE_AGENT_ACTIVITY_NEW);
  admit(store, rev, 2, GH_STORE_DISPOSITION_VISIBLE, GH_STORE_AGENT_ACTIVITY_NEW);
  GhStorePurgeStats stats = { 0 };
  g_assert_true(gh_store_purge(store, 0, &stats, &error));
  g_assert_cmpint(stats.next_expires_at, ==, NOW + 1);
  gh_clock_fake_advance(clock, G_USEC_PER_SEC);
  g_autoptr(GPtrArray) expired = chain(store, root);
  g_assert_cmpuint(expired->len, ==, 0);
  g_assert_true(gh_store_purge(store, 0, &stats, &error));
  g_assert_no_error(error);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM agent_activity_events"), ==, 1);
  g_assert_cmpint(sql_int(store, "SELECT count(*) FROM agent_activity_events WHERE raw_json LIKE '%live_until%'"), ==, 0);
  gh_store_close(store);
}

int
main(int argc, char **argv)
{
  g_test_init(&argc, &argv, NULL);
  g_test_add_func("/activity/store/migrate-restart-account-forget", test_migrate_restart_and_forget_account);
  g_test_add_func("/activity/store/atomic-admission", test_atomic_admission);
  g_test_add_func("/activity/store/retention-forget-policy", test_retention_forget_and_policy);
  g_test_add_func("/activity/store/expiry-and-live-exclusion", test_expiry_and_live_exclusion);
  return g_test_run();
}
