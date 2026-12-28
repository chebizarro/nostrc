/* GhMlsService wire tests (nostrc-qp24.13 part 1): three Groundhog accounts
 * (mls-world.h) against local store-and-serve relays through the real gnostr
 * transports. KeyPackages are published and rotated; Alice creates a group
 * and invites Bob (one Add Commit, merged on the relay's OK; the Welcome as a
 * gift wrap to Bob's inbox), Bob joins, messages flow both ways, Carol is
 * added and joins, the group is renamed, Carol is removed and can read
 * nothing afterwards, Bob leaves; a Commit whose relay answer was lost is
 * republished byte for byte after a restart and Carol joins through it; an
 * account switch closes every group connection and reselecting reopens
 * them. */
#include "mls-world.h"
#include <sqlite3.h>
#include <json-glib/json-glib.h>
#include "gh-agent-activity-marmot.h"
#include "gh-store-agent-activity.h"
#include "gh-timeline-merge.h"
#include "gh-store-mls-identity.h"
#include "gh-mls-poll.h"
#include "gh-store-reactions.h"
#include "gh-reaction-store.h"
#include "gh-conversation-private.h"
#if GH_MLS_SERVICE_ACCOUNT_PROOF
#include "mls-forge.h"
#include "convergence.h"
#endif

#include <nostr-keys.h>

static const guint TRIO[] = { ALICE, BOB, CAROL };

static void
wait_key_packages(World *w, const guint *keys, guint n)
{
  for (guint i = 0; i < n; i++)
    spin_until(key_package_published, &w->apps[keys[i]], "a published KeyPackage");
}

/* The d tag of a kind-30443 event. */
static gchar *
d_tag(NostrEvent *event)
{
  NostrTags *tags = nostr_event_get_tags(event);
  for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    if (nostr_tag_size(tag) >= 2 && g_strcmp0(nostr_tag_get(tag, 0), "d") == 0)
      return g_strdup(nostr_tag_get(tag, 1));
  }
  return NULL;
}

/* `key`'s kind-30443 events on the relay of one format (-1: any); out_d:
 * the newest one's d tag. */
static guint
key_packages_of(WireRelay *relay, guint key, gint format, gchar **out_d)
{
  g_autoptr(GPtrArray) events = published(relay, 30443);
  guint n = 0;
  for (guint i = 0; i < events->len; i++) {
    NostrEvent *event = g_ptr_array_index(events, i);
    if (g_strcmp0(nostr_event_get_pubkey(event), hex[key]) != 0 ||
        (format >= 0 && (guint)format != key_package_format(event)))
      continue;
    n++;
    if (out_d) {
      g_free(*out_d);
      *out_d = d_tag(event);
    }
  }
  return n;
}

static guint
key_packages_by(WireRelay *relay, guint key, gchar **out_d)
{
  return key_packages_of(relay, key, -1, out_d);
}

typedef struct {
  WireRelay *relay;
  guint key;
  guint count;
} CountWait;

static gboolean
key_packages_reached(gpointer data)
{
  CountWait *wait = data;
  return key_packages_by(wait->relay, wait->key, NULL) >= wait->count;
}

typedef struct {
  App *app;
  const gchar *old_id;
} RotatedWait;

static gboolean
key_package_rotated(gpointer data)
{
  RotatedWait *wait = data;
  const gchar *id = gh_mls_service_get_key_package_id(wait->app->service);
  return id && g_strcmp0(id, wait->old_id) != 0 &&
         gh_mls_service_get_key_package_state(wait->app->service) ==
           GH_MLS_KEY_PACKAGE_PUBLISHED;
}

/* MIP-00: each account's KeyPackages on its own kind-10002 write relays only
 * (never its 10050 inbox relays, nostrc-0bdg), signed by the account: one per
 * format (nostrc-lf62), each in its own `d` slot, the MDK 0.8 one the newer;
 * the user's rotation replaces both, each in its own slot. */
static void
test_key_packages(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  const guint formats = GH_MLS_ADOPTED_KEY_PACKAGES ? 2 : 1;
  g_autofree gchar *d_first = NULL, *d_second = NULL;
  g_autofree gchar *d_adopted = NULL, *d_adopted_second = NULL;
  g_assert_cmpuint(key_packages_by(&w.w, ALICE, NULL), ==, formats);
  g_assert_cmpuint(key_packages_of(&w.w, ALICE, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, &d_first), ==,
                   1);
  g_assert_cmpuint(key_packages_of(&w.w, ALICE, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED, &d_adopted),
                   ==, formats - 1);
  g_assert_cmpuint(key_packages_by(&w.x, ALICE, NULL), ==, 0);
  g_assert_cmpuint(key_packages_by(&w.w, BOB, NULL), ==, formats);
  g_assert_nonnull(d_first);
#if GH_MLS_ADOPTED_KEY_PACKAGES
  g_assert_nonnull(d_adopted);
  g_assert_cmpstr(d_first, !=, d_adopted);   /* one slot per format */
  /* The MDK 0.8 one is the newer: a slot-blind legacy reader takes it. */
  g_assert_cmpuint(newest_key_package_format(&w.w, ALICE), ==, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY);
#endif
  const gchar *first_id = gh_mls_service_get_key_package_id(w.apps[ALICE].service);
  g_assert_nonnull(first_id);
  g_autofree gchar *first = g_strdup(first_id);

  g_autoptr(GError) error = NULL;
  g_assert_true(gh_mls_service_rotate_key_package(w.apps[ALICE].service, &error));
  g_assert_no_error(error);
  CountWait again = { &w.w, ALICE, 2 * formats };
  spin_until(key_packages_reached, &again, "the rotated KeyPackages");
  RotatedWait rotated = { &w.apps[ALICE], first };
  spin_until(key_package_rotated, &rotated, "the rotated KeyPackage accepted");
  g_assert_cmpuint(key_packages_of(&w.w, ALICE, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, &d_second), ==,
                   2);
  g_assert_cmpstr(d_first, ==, d_second);
#if GH_MLS_ADOPTED_KEY_PACKAGES
  g_assert_cmpuint(key_packages_of(&w.w, ALICE, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED,
                                   &d_adopted_second), ==, 2);
  g_assert_cmpstr(d_adopted, ==, d_adopted_second);
  g_assert_cmpuint(newest_key_package_format(&w.w, ALICE), ==, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY);
#endif

  /* A restart within the lifetime publishes nothing new. */
  app_restart(&w.apps[ALICE]);
  spin_until(key_package_published, &w.apps[ALICE], "the KeyPackage state after a restart");
  g_assert_cmpuint(key_packages_by(&w.w, ALICE, NULL), ==, 2 * formats);
  world_down(&w);
}

/* Review M2: New Group asks for the format it showed. When the lookups at
 * creation no longer give it -- here Bob's write relay keeps his adopted
 * KeyPackage back -- nothing is made (no group, no Commit, no Welcome) and
 * the task says so, where a creation without an expected format would
 * quietly make an older-format group. With the KeyPackage served again, the
 * same request makes the adopted group. */
static G_GNUC_UNUSED void
test_create_in_format(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  g_assert_cmpuint(withhold_key_packages(&w.w, BOB, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED), ==, 1);
  guint g_events = w.g.events, x_events = w.x.events;
  const gchar *relays[] = { w.g.url, NULL };
  const gchar *people[] = { hex[BOB], NULL };
  OpWait refused = { 0 };
  gh_mls_service_create_group_in_format_async(alice->service, "As shown", NULL, relays, people,
                                              GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED, NULL,
                                              on_created, &refused);
  spin_until(op_done, &refused, "the refused creation");
  g_assert_error(refused.error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_FORMAT_CHANGED);
  g_assert_null(refused.result);
  g_clear_error(&refused.error);
  drain();
  g_assert_cmpuint(w.g.events, ==, g_events);
  g_assert_cmpuint(w.x.events, ==, x_events);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(alice->service)), ==, 0);
  /* Without an expected format the service would choose the older one. */
  OpWait any = { 0 };
  gh_mls_service_create_group_async(alice->service, "Any", NULL, relays, people, NULL,
                                    on_created, &any);
  spin_until(op_done, &any, "the creation in any format");
  g_assert_no_error(any.error);
  g_assert_false(gh_mls_group_get_adopted(any.result));
  g_object_unref(any.result);
  /* Served again: the format shown. */
  release_all_withheld(&w.w);
  OpWait made = { 0 };
  gh_mls_service_create_group_in_format_async(alice->service, "As shown", NULL, relays, people,
                                              GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED, NULL,
                                              on_created, &made);
  spin_until(op_done, &made, "the creation as shown");
  g_assert_no_error(made.error);
  g_assert_true(gh_mls_group_get_adopted(made.result));
  g_object_unref(made.result);
  world_down(&w);
}

typedef struct {
  GhMlsGroup *group;
  const gchar *name;
} NameWait;

static gboolean
name_is(gpointer data)
{
  NameWait *wait = data;
  return g_strcmp0(gh_mls_group_get_name(wait->group), wait->name) == 0;
}

static gboolean
group_ended(gpointer data)
{
  return gh_mls_group_get_end(data) != GH_MLS_GROUP_END_NONE;
}

typedef struct {
  App *app;
  const gchar *room_id;
  const gchar *text;
} StatusWait;

static gboolean
sent(gpointer data)
{
  StatusWait *wait = data;
  GhMessage *message = find_message(wait->app, wait->room_id, wait->text);
  return message && gh_message_get_status(message) == GH_MESSAGE_STATUS_SENT;
}

static gboolean
retrying_status(gpointer data)
{
  StatusWait *wait = data;
  GhMessage *message = find_message(wait->app, wait->room_id, wait->text);
  return message && gh_message_get_status(message) == GH_MESSAGE_STATUS_RETRYING;
}

static void
change(App *app, OpWait *wait)
{
  spin_until(op_done, wait, "the group change");
  g_assert_no_error(wait->error);
  g_assert_true(wait->ok);
  (void)app;
}

static void
mls_receive_worker_probe(sqlite3_context *ctx, int argc, sqlite3_value **argv)
{
  (void)argc;
  (void)argv;
  sqlite3_result_int(ctx, sqlite3_user_data(ctx) == NULL);
}

static gboolean
install_mls_receive_probe(GhStore *store, gpointer data, GError **error)
{
  (void)data;
  (void)error;
  return sqlite3_create_function(gh_store_get_db(store), "test_mls_receive_on_worker", 0,
                                  SQLITE_UTF8 | SQLITE_INNOCUOUS, NULL, mls_receive_worker_probe,
                                  NULL, NULL) == SQLITE_OK;
}

static void
mls_receive_probe_installed(gpointer data, const GError *error)
{
  g_assert_no_error(error);
  *(gboolean *)data = TRUE;
}

static gboolean
mls_receive_probe_ready(gpointer data)
{
  return *(gboolean *)data;
}

static void
enable_mls_receive_probe(App *app)
{
  guint8 key[GH_STORE_KEY_SIZE];
  app_store_key(app, key);
  g_autoptr(GBytes) bytes = g_bytes_new(key, sizeof key);
  g_assert_true(gh_store_enable_worker(app->store, bytes, NULL));
  gboolean installed = FALSE;
  gh_store_submit_metadata(app->store, install_mls_receive_probe, mls_receive_probe_installed,
                           &installed, NULL);
  spin_until(mls_receive_probe_ready, &installed, "the worker SQL probe");
}

typedef struct {
  gboolean done;
  gboolean ok;
  GError *error;
} MlsPageWait;

static void
mls_page_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  MlsPageWait *wait = data;
  wait->ok = g_task_propagate_boolean(G_TASK(result), &wait->error);
  wait->done = TRUE;
}

static gboolean
mls_page_completed(gpointer data)
{
  return ((MlsPageWait *)data)->done;
}

static int
deny_owner_mls_page(void *data, int action, const char *table, const char *column,
                   const char *db, const char *trigger)
{
  (void)data; (void)db; (void)trigger;
  return action == SQLITE_READ && g_strcmp0(table, "messages") == 0 &&
         g_strcmp0(column, "raw_json") == 0 ? SQLITE_DENY : SQLITE_OK;
}

static void
page_history(App *app, GhConversation *conversation, GhStoreMlsPageDirection direction)
{
  MlsPageWait wait = { 0 };
  g_assert_true(gh_mls_service_try_page_worker(app->service, conversation, direction, 5,
                                               NULL, mls_page_done, &wait));
  g_assert_false(wait.done);
  spin_until(mls_page_completed, &wait, "an encrypted-group page");
  g_assert_no_error(wait.error);
  g_assert_true(wait.ok);
}

static void rename_group(App *alice, GhMlsGroup *ga, const gchar *name);

typedef struct {
  WireRelay *relay;
  GHashTable *previous;
  gboolean capture, resumed, answer;
} HeldGroupAnswer;

static gboolean
held_group_subscription(gpointer data)
{
  HeldGroupAnswer *held = data;
  if (!held->capture && !held->resumed)
    return FALSE;
  gboolean found = FALSE;
  for (guint i = 0; i < held->relay->connections->len; i++) {
    SoupWebsocketConnection *connection = held->relay->connections->pdata[i];
    if (soup_websocket_connection_get_state(connection) != SOUP_WEBSOCKET_STATE_OPEN)
      continue;
    GHashTableIter iter;
    gpointer id, filters;
    g_hash_table_iter_init(&iter, wire_subs(connection));
    while (g_hash_table_iter_next(&iter, &id, &filters)) {
      if (!wire_filters_want_kind(filters, MARMOT_KIND_GROUP_MESSAGE))
        continue;
      g_autofree gchar *key = g_strdup_printf("%p:%s", (void *)connection, (gchar *)id);
      if (held->capture)
        g_hash_table_add(held->previous, g_steal_pointer(&key));
      else if (!g_hash_table_contains(held->previous, key)) {
        if (held->answer)
          wire_answer_req(held->relay, connection, id, filters);
        found = TRUE;
      }
    }
  }
  return found;
}

static gboolean
worker_resume_barrier(GhStore *store, gpointer data, GError **error)
{
  (void)store; (void)data; (void)error;
  return TRUE;
}

static void
worker_resume_barrier_done(gpointer data, const GError *error)
{
  g_assert_no_error(error);
  ((HeldGroupAnswer *)data)->resumed = TRUE;
}

static void
test_worker_eose_upgrade_eligibility(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *group = create_group(alice, "Guarded catch-up", (const guint[]){ BOB }, 1);
  join(bob, ALICE);
  wait_live(group);
  enable_mls_receive_probe(alice);

  /* The founder is an eligible scheduler and has no worker epoch snapshot.
   * Hold the REQ's answer until reconnect housekeeping has finished. */
  set_online(alice, FALSE);
  w.g.late_kind = MARMOT_KIND_GROUP_MESSAGE;
  g_autoptr(GHashTable) previous = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  HeldGroupAnswer held = { .relay = &w.g, .previous = previous, .capture = TRUE };
  held_group_subscription(&held);
  held.capture = FALSE;
  set_online(alice, TRUE);
  gh_store_submit_read(alice->store, worker_resume_barrier, worker_resume_barrier_done, &held, NULL);
  spin_until(held_group_subscription, &held, "the founder's resumed group REQ");
  spin_until(key_package_published, alice, "the founder's reconnect KeyPackage maintenance");

  g_auto(GhStoreGtkGuard) guard = gh_store_gtk_guard(alice->store);
  w.g.late_kind = 0;
  held.answer = TRUE;
  g_assert_true(held_group_subscription(&held));
  wait_live(group);
  /* The EOSE scheduled eligibility before this barrier. */
  held.resumed = FALSE;
  held.answer = FALSE;
  gh_store_submit_read(alice->store, worker_resume_barrier, worker_resume_barrier_done, &held, NULL);
  spin_until(held_group_subscription, &held, "EOSE's eligibility read completed");
  gh_store_gtk_guard_clear(&guard);
  world_down(&w);
}

static void
test_receive_worker(gconstpointer data)
{
  gboolean backfill = GPOINTER_TO_INT(data);
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Worker receive", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  GhMlsGroup *gb = join(bob, ALICE);
  wait_live(gb);

  if (backfill) {
    /* Reconnect overlaps the durable cursor and replays this same envelope.
     * The guard stays armed for both the duplicate and the new chat. */
    send_text(alice, ga, "worker MLS already received");
    wait_message(bob, room, "worker MLS already received");
  }
  enable_mls_receive_probe(bob);
  /* No SQL connection other than the worker can insert this message. */
  g_assert_true(gh_store_exec(bob->store, "CREATE TRIGGER worker_receive BEFORE INSERT ON messages "
    "WHEN NEW.body='worker MLS chat' BEGIN SELECT test_mls_receive_on_worker(); END", NULL));
  if (backfill)
    set_online(bob, FALSE);
  g_auto(GhStoreGtkGuard) guard = {0};
  if (!backfill)
    guard = gh_store_gtk_guard(bob->store);
  send_text(alice, ga, "worker MLS chat");
  if (backfill) {
    StatusWait sent_chat = { alice, room, "worker MLS chat" };
    spin_until(sent, &sent_chat, "the stored MLS chat");
    g_assert_null(find_message(bob, room, "worker MLS chat"));
    /* Hold the relay's stored answer until startup outbox resume finishes.
     * Nothing from that answer runs outside the receive guard. */
    w.g.late_kind = MARMOT_KIND_GROUP_MESSAGE;
    g_autoptr(GHashTable) previous = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    HeldGroupAnswer held = { .relay = &w.g, .previous = previous, .capture = TRUE };
    held_group_subscription(&held);
    held.capture = FALSE;
    set_online(bob, TRUE);
    gh_store_submit_read(bob->store, worker_resume_barrier, worker_resume_barrier_done, &held, NULL);
    spin_until(held_group_subscription, &held, "the resumed group REQ and the store barrier");
    spin_until(key_package_published, bob, "reconnect KeyPackage maintenance");
    guard = gh_store_gtk_guard(bob->store);
    w.g.late_kind = 0;
    held.answer = TRUE;
    g_assert_true(held_group_subscription(&held));
  }
  wait_message(bob, room, "worker MLS chat");
  gh_store_gtk_guard_clear(&guard);
  g_assert_cmpstr(gh_message_get_sender(find_message(bob, room, "worker MLS chat")), ==, hex[ALICE]);

  /* Exercise latest, older and newer through the service with owner-side
   * raw payload access denied. Keep a loaded edge for both adjacent reads. */
  send_text(alice, ga, "worker MLS next");
  wait_message(bob, room, "worker MLS next");
  GhConversation *conversation = gh_conversation_store_lookup(bob->model, room);
  guint expected = backfill ? 3 : 2;
  g_autoptr(GhMessage) first = g_list_model_get_item(G_LIST_MODEL(conversation), 0);
  g_autoptr(GhMessage) second = g_list_model_get_item(G_LIST_MODEL(conversation), expected - 1);
  g_assert_nonnull(first);
  g_assert_nonnull(second);
  sqlite3 *db = gh_store_get_db(bob->store);
  g_assert_cmpint(sqlite3_set_authorizer(db, deny_owner_mls_page, NULL), ==, SQLITE_OK);
  guard = gh_store_gtk_guard(bob->store);
  gh_conversation_window_clear(conversation);
  page_history(bob, conversation, GH_STORE_MLS_PAGE_LATEST);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, expected);
  gh_conversation_window_clear(conversation);
  g_autoptr(GPtrArray) one = g_ptr_array_new();
  g_ptr_array_add(one, first);
  gh_conversation_window_add_newer(conversation, one, TRUE);
  page_history(bob, conversation, GH_STORE_MLS_PAGE_NEWER);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, expected);
  gh_conversation_window_clear(conversation);
  one->pdata[0] = second;
  GhConversationState tail = {
    .accepted = TRUE, .has_older = TRUE, .floor_created_at = gh_message_get_created_at(second),
    .floor_id = gh_message_get_rumor_id(second),
  };
  gh_conversation_restore(conversation, one, &tail);
  page_history(bob, conversation, GH_STORE_MLS_PAGE_OLDER);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, expected);
  gh_store_gtk_guard_clear(&guard);
  g_assert_cmpint(sqlite3_set_authorizer(db, NULL, NULL), ==, SQLITE_OK);

  wait_live(gb);
  g_assert_true(gh_store_exec(bob->store, "CREATE TRIGGER worker_commit BEFORE UPDATE "
    "ON mls_group_info WHEN NEW.epoch>OLD.epoch "
    "BEGIN SELECT test_mls_receive_on_worker(); END", NULL));
  g_assert_true(gh_store_exec(bob->store, "CREATE TRIGGER worker_group_title BEFORE UPDATE OF title "
    "ON conversations WHEN NEW.title='Worker Commit' "
    "BEGIN SELECT test_mls_receive_on_worker(); END", NULL));
  guint64 epoch = gh_mls_group_get_epoch(gb);
  if (backfill)
    set_online(bob, FALSE);
  else
    guard = gh_store_gtk_guard(bob->store);
  rename_group(alice, ga, "Worker Commit");
  if (backfill)
    set_online(bob, TRUE);
  wait_epoch(gb, epoch + 1);
  gh_store_gtk_guard_clear(&guard);
  g_assert_cmpstr(gh_mls_group_get_name(gb), ==, "Worker Commit");
  /* Withhold the relay echo so only its OK can merge Alice's local Commit.
   * The test SQL function is available only on her worker connection. */
  enable_mls_receive_probe(alice);
  g_assert_true(gh_store_exec(alice->store, "CREATE TRIGGER worker_ack BEFORE UPDATE "
    "ON mls_group_info WHEN NEW.epoch>OLD.epoch "
    "BEGIN SELECT test_mls_receive_on_worker(); END", NULL));
  w.g.withhold_new = TRUE;
  rename_group(alice, ga, "Worker ACK");
  w.g.withhold_new = FALSE;
  g_assert_cmpuint(gh_mls_group_get_epoch(ga), ==, epoch + 2);
  g_assert_cmpstr(gh_mls_group_get_name(ga), ==, "Worker ACK");
  g_assert_true(gh_store_exec(alice->store, "DROP TRIGGER worker_ack", NULL));
  wire_relay_release(&w.g, last_stored_445(&w.g)->id);
  wait_epoch(gb, epoch + 2);
  g_assert_true(gh_store_exec(bob->store, "DROP TRIGGER worker_commit; DROP TRIGGER worker_group_title", NULL));

  wait_live(gb);
  g_assert_true(gh_store_exec(bob->store, "CREATE TRIGGER fail_receive BEFORE INSERT ON messages "
    "WHEN NEW.body='retry MLS chat' BEGIN SELECT RAISE(ABORT, 'test receive rollback'); END", NULL));
  if (backfill)
    set_online(bob, FALSE);
  send_text(alice, ga, "retry MLS chat");
  if (backfill) {
    StatusWait sent_chat = { alice, room, "retry MLS chat" };
    spin_until(sent, &sent_chat, "the MLS chat to replay after rollback");
    set_online(bob, TRUE);
  }
  GroupWait failed = { gb, GH_MLS_READ_DISCONNECTED };
  spin_until(read_is, &failed, "the failed MLS receive");
  g_assert_null(find_message(bob, room, "retry MLS chat"));
  g_assert_true(gh_store_exec(bob->store, "DROP TRIGGER fail_receive; DROP TRIGGER worker_receive", NULL));
  app_restart(bob);
  /* The old subscription did not consume this message's ratchet key or
   * advance the cursor beyond it. The real relay can replay it after restart. */
  wait_message(bob, room, "retry MLS chat");
  world_down(&w);
}

static int
deny_owner_departure_reads(void *data, int action, const char *table, const char *column,
                           const char *schema, const char *trigger)
{
  (void)column;
  (void)schema;
  (void)trigger;
  if (action != SQLITE_READ || g_strcmp0(table, "mls_departures") != 0)
    return SQLITE_OK;
  (*(guint *)data)++;
  return SQLITE_DENY;
}

static gboolean
departure_window_arrived(gpointer data)
{
  g_autoptr(GVariant) rows = gh_conversation_load_departures(data);
  return rows && g_variant_n_children(rows) == GH_STORE_MLS_DEPARTURE_LIMIT;
}

static void
test_departure_window_worker(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Departure window", (const guint[]){ BOB }, 1);
  const gchar *room_id = gh_mls_group_get_room_id(ga);
  GhConversation *room = gh_conversation_store_lookup(alice->model, room_id);
  g_assert_nonnull(room);
  send_text(alice, ga, "window anchor");
  wait_message(alice, room_id, "window anchor");
  GhMessage *anchor = find_message(alice, room_id, "window anchor");
  gint64 at = gh_message_get_created_at(anchor);
  g_autofree gchar *gid = NULL;
  g_assert_true(gh_message_mls_room_split(room_id, &gid));
  g_assert_true(gh_store_mls_record_departure(alice->store, gid, 1, hex[BOB], at - 1, NULL));
  for (guint i = 0; i < GH_STORE_MLS_DEPARTURE_LIMIT + 12; i++)
    g_assert_true(gh_store_mls_record_departure(alice->store, gid, i + 2, hex[BOB], at, NULL));
  g_assert_true(gh_store_mls_record_departure(alice->store, gid, 1000, hex[BOB], at + 1, NULL));
  g_autoptr(GVariant) before = gh_store_mls_load_departures(alice->store, gid, 0, at - 1, 120, NULL);
  g_assert_cmpuint(g_variant_n_children(before), ==, 1);

  GhConversationState middle = { .accepted = TRUE, .has_older = TRUE, .floor_created_at = at,
    .floor_id = gh_message_get_rumor_id(anchor) };
  g_autoptr(GPtrArray) no_new_messages = g_ptr_array_new();
  gh_conversation_restore(room, no_new_messages, &middle);
  gh_conversation_window_set_has_newer(room, TRUE);
  guint8 key[GH_STORE_KEY_SIZE];
  app_store_key(alice, key);
  g_autoptr(GBytes) bytes = g_bytes_new(key, sizeof key);
  g_assert_true(gh_store_enable_worker(alice->store, bytes, NULL));
  guint owner_reads = 0;
  sqlite3 *db = gh_store_get_db(alice->store);
  g_assert_cmpint(sqlite3_set_authorizer(db, deny_owner_departure_reads, &owner_reads), ==, SQLITE_OK);
  g_autoptr(GVariant) pending = gh_conversation_load_departures(room);
  g_assert_cmpuint(g_variant_n_children(pending), ==, 0);
  spin_until(departure_window_arrived, room, "the bounded departure window");
  g_autoptr(GVariant) rows = gh_conversation_load_departures(room);
  GVariantIter iter;
  g_variant_iter_init(&iter, rows);
  const gchar *pubkey;
  gint64 when;
  while (g_variant_iter_next(&iter, "(&sx)", &pubkey, &when)) {
    g_assert_cmpstr(pubkey, ==, hex[BOB]);
    g_assert_cmpint(when, ==, at);
  }
  g_assert_cmpuint(owner_reads, ==, 0);
  g_assert_cmpint(sqlite3_set_authorizer(db, NULL, NULL), ==, SQLITE_OK);
  world_down(&w);
}

/* The whole life of a group among three Groundhog accounts: invite, chat,
 * add, rename, remove, leave, restart. With the shipped producers they make
 * an adopted-profile group (nostrc-lf62: each has an adopted KeyPackage);
 * `legacy` pins every account to the MDK 0.8 format, so the same life runs
 * in an MDK 0.8-profile group. */
static void
group_lifecycle(gboolean legacy)
{
  World w;
  world_legacy_only = legacy;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  wait_key_packages(&w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);
  const gboolean adopted = GH_MLS_ADOPTED_KEY_PACKAGES && !legacy;
  const GhMlsKeyPackageFormat format = adopted ? GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED
                                               : GH_MLS_KEY_PACKAGE_FORMAT_LEGACY;

  /* Create and invite: one Add, merged on the relay's OK. */
  GhMlsGroup *ga = create_group(alice, "Trio", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  g_assert_cmpint(gh_mls_group_get_adopted(ga), ==, adopted);
  g_assert_true(gh_mls_group_get_is_admin(ga));
  g_assert_false(gh_mls_group_get_pending_commit(ga));
  g_assert_cmpuint(gh_mls_group_get_epoch(ga), ==, 1);
  g_auto(GStrv) members = gh_mls_group_dup_members(ga);
  g_assert_cmpuint(g_strv_length(members), ==, 2);
  g_assert_true(g_strv_contains((const gchar *const *)members, hex[BOB]));
  GhConversation *alice_room = gh_conversation_store_lookup(alice->model, room);
  g_assert_nonnull(alice_room);
  g_assert_cmpint(gh_conversation_get_backend(alice_room), ==, GH_CONVERSATION_BACKEND_MLS);
  g_assert_cmpstr(gh_conversation_get_title(alice_room), ==, "Trio");
  g_assert_false(gh_conversation_get_is_request(alice_room));

  /* Join through the Welcome. */
  GhMlsGroup *gb = join(bob, ALICE);
  g_assert_cmpint(gh_mls_group_get_adopted(gb), ==, adopted);
  /* MIP-00: the Welcome spent Bob's KeyPackage of the group's format; a new
   * one replaces it in that format's slot. */
  g_assert_cmpuint(key_packages_of(&w.w, BOB, format, NULL), ==, 2);
  g_assert_cmpstr(gh_mls_group_get_room_id(gb), ==, room);
  g_assert_cmpstr(gh_mls_group_get_name(gb), ==, "Trio");
  g_assert_false(gh_mls_group_get_is_admin(gb));
  GhConversation *bob_room = gh_conversation_store_lookup(bob->model, room);
  g_assert_nonnull(bob_room);
  g_assert_cmpstr(gh_conversation_get_title(bob_room), ==, "Trio");

  /* Messages both ways; the sender's status is honest. */
  send_text(alice, ga, "hello bob");
  wait_message(bob, room, "hello bob");
  StatusWait sent_wait = { alice, room, "hello bob" };
  spin_until(sent, &sent_wait, "hello bob sent");
  g_assert_cmpstr(gh_message_get_sender(find_message(bob, room, "hello bob")), ==, hex[ALICE]);
  send_text(bob, gb, "hi alice");
  wait_message(alice, room, "hi alice");
  g_assert_cmpstr(gh_message_get_sender(find_message(alice, room, "hi alice")), ==, hex[BOB]);

  /* Only an admin changes the group. */
  OpWait refused = { 0 };
  const gchar *carol_only[] = { hex[CAROL], NULL };
  gh_mls_service_add_members_async(bob->service, gb, carol_only, NULL, on_changed, &refused);
  spin_until(op_done, &refused, "the refused add");
  g_assert_error(refused.error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NOT_ADMIN);
  g_clear_error(&refused.error);

  /* Add Carol. */
  OpWait added = { 0 };
  gh_mls_service_add_members_async(alice->service, ga, carol_only, NULL, on_changed, &added);
  change(alice, &added);
  wait_members(gb, 3);
  GhMlsGroup *gc = join(carol, ALICE);
  g_assert_cmpuint(gh_mls_group_get_epoch(gc), ==, gh_mls_group_get_epoch(ga));
  send_text(carol, gc, "carol here");
  wait_message(alice, room, "carol here");
  wait_message(bob, room, "carol here");
  send_text(bob, gb, "welcome carol");
  wait_message(carol, room, "welcome carol");

  /* Metadata. */
  OpWait renamed = { 0 };
  gh_mls_service_update_metadata_async(alice->service, ga, "Renamed", NULL, NULL, on_changed,
                                       &renamed);
  change(alice, &renamed);
  NameWait bob_name = { gb, "Renamed" }, carol_name = { gc, "Renamed" };
  spin_until(name_is, &bob_name, "Bob sees the new name");
  spin_until(name_is, &carol_name, "Carol sees the new name");
  g_assert_cmpstr(gh_conversation_get_title(bob_room), ==, "Renamed");
  g_assert_cmpstr(gh_mls_group_get_description(gb), ==, "a test group");

  /* Remove Carol (nostrc-xrya): her group ends, says who removed her, stops
   * reading and sending, and counts nothing as "unreadable yet"; her
   * history stays. */
  g_assert_cmpint(gh_mls_group_get_end(gc), ==, GH_MLS_GROUP_END_NONE);
  OpWait removed = { 0 };
  gh_mls_service_remove_members_async(alice->service, ga, carol_only, NULL, on_changed,
                                      &removed);
  change(alice, &removed);
  wait_members(gb, 2);
  g_auto(GStrv) after = gh_mls_group_dup_members(ga);
  g_assert_false(g_strv_contains((const gchar *const *)after, hex[CAROL]));
  spin_until(group_ended, gc, "Carol's group ending");
  g_assert_cmpint(gh_mls_group_get_end(gc), ==, GH_MLS_GROUP_END_REMOVED);
  g_assert_cmpstr(gh_mls_group_get_removed_by(gc), ==, hex[ALICE]);
  g_assert_false(gh_mls_group_get_active(gc));
  g_assert_cmpint(gh_mls_group_get_read_state(gc), ==, GH_MLS_READ_IDLE);
  g_assert_cmpint(gh_mls_group_get_end(gb), ==, GH_MLS_GROUP_END_NONE);
  g_assert_nonnull(find_message(carol, room, "welcome carol"));
  g_autoptr(GError) send_error = NULL;
  g_assert_null(gh_mls_service_send(carol->service, gc, "still here?", &send_error));
  g_assert_error(send_error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
  send_text(alice, ga, "after removal");
  wait_message(bob, room, "after removal");
  send_text(bob, gb, "bob after removal");
  wait_message(alice, room, "bob after removal");
  drain();
  g_assert_cmpuint(gh_mls_group_get_unreadable(gc), ==, 0);
  g_assert_null(find_message(carol, room, "after removal"));
  g_assert_null(find_message(carol, room, "bob after removal"));
  /* A restart keeps the end and who caused it. */
  app_restart(carol);
  gc = gh_mls_service_lookup(carol->service, room);
  g_assert_nonnull(gc);
  g_assert_cmpint(gh_mls_group_get_end(gc), ==, GH_MLS_GROUP_END_REMOVED);
  g_assert_cmpstr(gh_mls_group_get_removed_by(gc), ==, hex[ALICE]);
  g_assert_false(gh_mls_group_get_active(gc));
  g_assert_nonnull(find_message(carol, room, "welcome carol"));
  /* A damaged removal record says only that the group ended, never "You
   * left" (W22 review N3). */
  {
    g_autoptr(GError) serror = NULL;
    MarmotStorage *storage = gh_store_marmot_new(carol->store, &serror);
    g_assert_no_error(serror);
    const gchar *gid_hex = gh_mls_group_get_group_id(gc);
    gsize gid_len = strlen(gid_hex) / 2;
    g_autofree guint8 *gid = g_malloc(gid_len);
    g_assert_true(nostr_hex2bin(gid, gid_hex, gid_len));
    const guint8 junk[3] = { 9, 9, 9 };
    g_assert_true(gh_store_begin(carol->store, &serror));
    g_assert_cmpint(storage->mls_store(storage->ctx, "mls_group_removed", gid, gid_len, junk,
                                       sizeof junk), ==, MARMOT_OK);
    g_assert_true(gh_store_commit(carol->store, &serror));
    marmot_storage_free(storage);
  }
  app_restart(carol);
  gc = gh_mls_service_lookup(carol->service, room);
  g_assert_cmpint(gh_mls_group_get_end(gc), ==, GH_MLS_GROUP_END_UNKNOWN);
  g_assert_null(gh_mls_group_get_removed_by(gc));
  g_assert_false(gh_mls_group_get_active(gc));

  /* Bob (not an admin) leaves for everyone (nostrc-2um6), which Alice
   * commits; then he stops reading; his room and history stay. */
  g_autoptr(GError) error = NULL;
  /* Every member supports SelfRemove: Bob's own leave proposal. An adopted
   * group requires it; an MDK 0.8 group Groundhog made required it at its
   * first Add (nostrc-8ndz). */
  g_assert_cmpint(gh_mls_service_leave_kind(bob->service, gb), ==, GH_MLS_LEAVE_EVERYONE);
  g_assert_true(gh_mls_service_leave(bob->service, gb, &error));
  g_assert_no_error(error);
  g_assert_true(gh_mls_group_get_leaving(gb));
  wait_members(ga, 1);
  spin_until(group_ended, gb, "Bob's leave confirmed");
  g_assert_false(gh_mls_group_get_active(gb));
  g_assert_false(gh_mls_group_get_leaving(gb));
  g_assert_cmpint(gh_mls_group_get_end(gb), ==, GH_MLS_GROUP_END_LEFT);
  g_assert_null(gh_mls_group_get_removed_by(gb));
  g_assert_cmpint(gh_mls_group_get_read_state(gb), ==, GH_MLS_READ_IDLE);
  g_assert_nonnull(find_message(bob, room, "hello bob"));
  g_assert_null(gh_mls_service_send(bob->service, gb, "after leaving", &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
  g_clear_error(&error);
  send_text(alice, ga, "after bob left");
  StatusWait left_wait = { alice, room, "after bob left" };
  spin_until(sent, &left_wait, "the message after Bob left sent");
  g_assert_null(find_message(bob, room, "after bob left"));

  /* A restart restores the room, its messages and the group. */
  app_restart(alice);
  GhMlsGroup *ga2 = gh_mls_service_lookup(alice->service, room);
  g_assert_nonnull(ga2);
  g_assert_true(gh_mls_group_get_active(ga2));
  g_assert_cmpstr(gh_mls_group_get_name(ga2), ==, "Renamed");
  g_assert_nonnull(find_message(alice, room, "carol here"));
  wait_live(ga2);
  world_down(&w);
}

static void
test_group_lifecycle(void)
{
  group_lifecycle(FALSE);
}

static void
test_group_lifecycle_legacy(void)
{
  group_lifecycle(TRUE);
}

typedef struct {
  WireRelay *relay;
  const gchar *id;
} StoredWait;

static gboolean
relay_stored(gpointer data)
{
  StoredWait *wait = data;
  for (guint i = 0; i < wait->relay->stored->len; i++)
    if (g_strcmp0(((WireStored *)g_ptr_array_index(wait->relay->stored, i))->id, wait->id) == 0)
      return TRUE;
  return FALSE;
}

typedef struct {
  GhMlsGroup *group;
  WireRelay *relay;
  guint events;
} PendingWait;

static gboolean
pending_and_tried(gpointer data)
{
  PendingWait *wait = data;
  return gh_mls_group_get_pending_commit(wait->group) && wait->relay->events > wait->events;
}

static gchar *
pending_commit_id(App *app, GhMlsGroup *group)
{
  MarmotGroupId gid = { 0 };
  g_autofree guint8 *bytes = g_malloc(strlen(gh_mls_group_get_group_id(group)) / 2);
  g_assert_true(nostr_hex2bin(bytes, gh_mls_group_get_group_id(group),
                              strlen(gh_mls_group_get_group_id(group)) / 2));
  gid.data = bytes;
  gid.len = strlen(gh_mls_group_get_group_id(group)) / 2;
  char *json = NULL;
  g_assert_cmpint(marmot_get_pending_commit(gh_mls_service_get_marmot(app->service), &gid,
                                            &json, NULL), ==, MARMOT_OK);
  g_assert_nonnull(json);
  NostrEvent *event = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_compact(event, json, NULL), ==, 1);
  gchar *id = event_id_dup(event);
  nostr_event_free(event);
  free(json);
  return id;
}

/* A Commit whose relay answer was lost stays pending; after a restart the
 * same signed event is republished (never rebuilt), merged on the relay's OK,
 * and only then does the invitee get its Welcome. */
static void
test_restart_mid_commit(void)
{
  World w;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  wait_key_packages(&w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);
  GhMlsGroup *ga = create_group(alice, "Crash", (const guint[]){ BOB }, 1);
  g_autofree gchar *room_id = g_strdup(gh_mls_group_get_room_id(ga));
  GhMlsGroup *gb = join(bob, ALICE);

  /* The group relay drops the connection on the Commit: no answer. */
  w.g.close_on_event = TRUE;
  guint published_before = 0;
  {
    g_autoptr(GPtrArray) before = published(&w.g, 445);
    published_before = before->len;
  }
  PendingWait tried = { ga, &w.g, w.g.events };
  OpWait added = { 0 };
  const gchar *carol_only[] = { hex[CAROL], NULL };
  gh_mls_service_add_members_async(alice->service, ga, carol_only, NULL, on_changed, &added);
  spin_until(pending_and_tried, &tried, "the Commit tried and left pending");
  g_autofree gchar *commit_id = pending_commit_id(alice, ga);
  g_assert_cmpuint(gh_mls_group_get_epoch(ga), ==, 1);   /* not merged */
  g_assert_cmpuint(carol->invites, ==, 0);                /* no Welcome before the merge */

  /* "Crash": the process goes (the waiting change is cancelled, the
   * Commit stays pending in the store), the relay recovers, it restarts. */
  w.g.close_on_event = FALSE;
  app_restart(alice);
  g_assert_true(added.done);
  g_assert_error(added.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error(&added.error);
  StoredWait stored = { &w.g, commit_id };
  spin_until(relay_stored, &stored, "the same Commit republished and stored");
  GhMlsGroup *ga2 = gh_mls_service_lookup(alice->service, room_id);
  g_assert_nonnull(ga2);
  wait_epoch(ga2, 2);
  wait_members(gb, 3);
  GhMlsGroup *gc = join(carol, ALICE);
  g_assert_cmpuint(gh_mls_group_get_epoch(gc), ==, 2);
  {
    /* Every kind 445 published since the add is that one Commit. */
    g_autoptr(GPtrArray) since_add = published(&w.g, 445);
    g_assert_cmpuint(since_add->len, >, published_before);
    for (guint i = published_before; i < since_add->len; i++) {
      g_autofree gchar *id = event_id_dup(g_ptr_array_index(since_add, i));
      g_assert_cmpstr(id, ==, commit_id);
    }
  }
  send_text(carol, gc, "joined after the crash");
  wait_message(alice, room_id, "joined after the crash");
  wait_message(bob, room_id, "joined after the crash");
  /* Exactly one Add Commit was ever published: the one staged before. */
  g_autoptr(GPtrArray) commits = published(&w.g, 445);
  g_autoptr(GHashTable) ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  for (guint i = 0; i < commits->len; i++)
    g_hash_table_add(ids, event_id_dup(g_ptr_array_index(commits, i)));
  g_assert_true(g_hash_table_contains(ids, commit_id));
  world_down(&w);
}


/* ---- Read cursor and held events (review B1, M1, M3, M4) ------------------------------ */

static void
wait_text(App *app, const gchar *room, const gchar *text)
{
  MessageWait wait = { app, room, text };
  spin_until(message_listed, &wait, "a message listed");
}

static void
rename_group(App *alice, GhMlsGroup *ga, const gchar *name)
{
  OpWait renamed = { 0 };
  gh_mls_service_update_metadata_async(alice->service, ga, name, NULL, NULL, on_changed,
                                       &renamed);
  change(alice, &renamed);
}



static void
test_round_launch_failure(gconstpointer data)
{
  guint boundary = GPOINTER_TO_UINT(data);
  World w;
  const guint keys[] = { ALICE, BOB };
  world_fake_clock = TRUE;
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Before launch failure", (const guint[]){ BOB }, 1);
  GhMlsGroup *gb = join(bob, ALICE);
  wait_live(ga);
  gh_mls_service_test_fail_round_once(boundary);
  if (boundary != 2)
    g_test_expect_message(NULL, G_LOG_LEVEL_WARNING, "*cannot publish a group change:*");
  OpWait changed = { 0 };
  gh_mls_service_update_metadata_async(alice->service, ga, "Recovered launch", NULL, NULL,
                                        on_changed, &changed);
  spin_until(op_done, &changed, "failed launch completing its caller");
  if (boundary != 2)
    g_test_assert_expected_messages();
  g_assert_false(changed.ok);
  g_assert_nonnull(changed.error);
  g_clear_error(&changed.error);
  g_autofree gchar *pending = pending_commit_id(alice, ga);
  g_assert_nonnull(pending);
  gh_clock_fake_advance(alice->clock, 23 * G_USEC_PER_SEC);
  NameWait recovered = { gb, "Recovered launch" };
  spin_until(name_is, &recovered, "the durable Commit recovering without restaging");
  g_autoptr(GPtrArray) events = published(&w.g, 445);
  gboolean same = FALSE;
  for (guint i = 0; i < events->len; i++) {
    g_autofree gchar *id = nostr_event_get_id(g_ptr_array_index(events, i));
    same |= g_strcmp0(id, pending) == 0;
  }
  g_assert_true(same);
  world_down(&w);
}

typedef struct { const guint *value; guint minimum; } LookupRequestWait;
static gboolean lookup_request_seen(gpointer data)
{
  LookupRequestWait *wait = data;
  return *wait->value >= wait->minimum;
}

static void
test_cancel_invitee_lookup(gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT(data);
  gboolean adding = mode == 1, offline = mode == 3;
  World w;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE];
  wait_key_packages(&w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);
  GhMlsGroup *group = adding ? create_group(alice, "Before cancelled add", (const guint[]){ BOB }, 1) : NULL;
  guint groups = g_list_model_get_n_items(G_LIST_MODEL(alice->service));
  guint64 epoch = group ? gh_mls_group_get_epoch(group) : 0;
  w.e.no_eose = TRUE;
  guint requests = w.e.reqs;
  g_autoptr(GCancellable) caller = g_cancellable_new();
  OpWait wait = { 0 };
  const gchar *people[] = { hex[CAROL], NULL };
  const gchar *relays[] = { w.g.url, NULL };
  if (adding)
    gh_mls_service_add_members_async(alice->service, group, people, caller, on_changed, &wait);
  else
    gh_mls_service_create_group_async(alice->service, "Cancelled create", NULL, relays,
                                      people, caller, on_created, &wait);
  LookupRequestWait requested = { &w.e.reqs, requests + 1 };
  gh_test_spin_until(lookup_request_seen, &requested);
  if (offline)
    set_online(alice, FALSE);
  else
    g_cancellable_cancel(caller);
  /* Less than the lookup's 15-second deadline: only cancellation can finish it. */
  gh_test_spin_until(op_done, &wait);
  if (offline)
    g_assert_error(wait.error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED);
  else
    g_assert_error(wait.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error(&wait.error);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(alice->service)), ==, groups);
  if (group)
    g_assert_cmpuint(gh_mls_group_get_epoch(group), ==, epoch);
  w.e.no_eose = FALSE;
  if (offline)
    set_online(alice, TRUE);
  /* Cancelling this caller must not cancel the service's lookup generation. */
  create_group(alice, "After caller cancellation", (const guint[]){ BOB }, 1);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(alice->service)), ==, groups + 1);
  world_down(&w);
}

static int
deny_owner_welcome_group_reads(void *data, int action, const char *table, const char *column,
                               const char *db, const char *trigger)
{
  (void)column;
  (void)db;
  (void)trigger;
  if ((action == SQLITE_READ &&
       (g_strcmp0(table, "mls_groups") == 0 || g_strcmp0(table, "mls_group_info") == 0)) ||
      (action == SQLITE_INSERT && g_strcmp0(table, "mls_key_packages") == 0)) {
    ++*(guint *)data;
    return SQLITE_DENY;
  }
  return SQLITE_OK;
}

static void
test_network_flap_is_not_account_change(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Before network flap", (const guint[]){ BOB }, 1);
  enable_mls_receive_probe(alice);
  enable_mls_receive_probe(bob);
  guint owner_reads = 0;
  sqlite3 *owner = gh_store_get_db(bob->store);
  g_assert_cmpint(sqlite3_set_authorizer(owner, deny_owner_welcome_group_reads, &owner_reads),
                  ==, SQLITE_OK);
  GhMlsGroup *gb = join(bob, ALICE);
  g_assert_cmpint(sqlite3_set_authorizer(owner, NULL, NULL), ==, SQLITE_OK);
  g_assert_cmpuint(owner_reads, ==, 0);
  g_assert_true(gh_mls_group_get_active(gb));
  g_assert_cmpstr(gh_mls_group_get_name(gb), ==, "Before network flap");
  guint64 generation = gh_account_controller_get_generation(alice->accounts);
  w.g.hold_oks = TRUE;
  PendingWait tried = { ga, &w.g, w.g.events };
  OpWait renamed = { 0 };
  gh_mls_service_update_metadata_async(alice->service, ga, "After network flap", NULL,
                                        NULL, on_changed, &renamed);
  spin_until(pending_and_tried, &tried, "the Commit awaiting a relay answer");
  g_autofree gchar *pending = pending_commit_id(alice, ga);
  set_online(alice, FALSE);
  gh_test_spin_until(op_done, &renamed);
  g_assert_error(renamed.error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED);
  g_assert_null(strstr(renamed.error->message, "account changed"));
  g_clear_error(&renamed.error);
  g_assert_cmpuint(gh_account_controller_get_generation(alice->accounts), ==, generation);
  w.g.hold_oks = FALSE;
  set_online(alice, TRUE);
  wire_relay_release_oks(&w.g);
  NameWait recovered = { gb, "After network flap" };
  spin_until(name_is, &recovered, "the pending change resumed after reconnect");
  g_autoptr(GPtrArray) events = published(&w.g, 445);
  gboolean same = FALSE;
  for (guint i = 0; i < events->len; i++) {
    g_autofree gchar *id = nostr_event_get_id(g_ptr_array_index(events, i));
    same |= g_strcmp0(id, pending) == 0;
  }
  g_assert_true(same);
  world_down(&w);
}

static void
track_max(GObject *group, GParamSpec *pspec, gpointer data)
{
  (void)pspec;
  guint *max = data;
  *max = MAX(*max, gh_mls_group_get_unreadable(GH_MLS_GROUP(group)));
}

typedef struct {
  GhMlsGroup *group;
  gint64 at_least;
} CursorWait;

static gboolean
cursor_reached(gpointer data)
{
  CursorWait *wait = data;
  return gh_mls_group_get_cursor(wait->group) >= wait->at_least;
}

static const gchar *
h_of(WireStored *stored)
{
  NostrTags *tags = nostr_event_get_tags(stored->event);
  for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    if (g_strcmp0(nostr_tag_get(tag, 0), "h") == 0)
      return nostr_tag_get(tag, 1);
  }
  return NULL;
}

/* B1: a far-future replay is refused and moves no cursor: after the group
 * is subscribed again (a network flap, a restart) both what was posted
 * meanwhile and what is posted live still arrive. */
static void
test_future_replay_moves_no_cursor(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Clock", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  GhMlsGroup *gb = join(bob, ALICE);
  /* Nothing held may mask the cursor (re-review N5): any Add Commit of
   * Bob's join second ages out as the group's epoch moves on. */
  for (guint i = 0; i < GH_MLS_SERVICE_JUNK_AFTER_EPOCHS; i++) {
    g_autofree gchar *name = g_strdup_printf("Clock %u", i);
    rename_group(alice, ga, name);
    NameWait seen = { gb, name };
    spin_until(name_is, &seen, "Bob applying the rename");
  }
  g_assert_cmpuint(gh_mls_group_get_unreadable(gb), ==, 0);
  send_text(alice, ga, "first");
  wait_message(bob, room, "first");

  /* Ten years ahead, the same content under a fresh key. */
  gint64 now = g_get_real_time() / G_USEC_PER_SEC;
  g_autofree gchar *forged = resigned(last_stored_445(&w.g)->json, now + 10 * 365 * 24 * 3600);
  wire_relay_inject(&w.g, forged);
  send_text(alice, ga, "barrier");            /* delivered after the forgery */
  wait_message(bob, room, "barrier");
  g_assert_cmpint(gh_mls_group_get_cursor(gb), <=, real_now());   /* B1 */

  set_online(bob, FALSE);
  send_text(alice, ga, "while away");
  StatusWait away = { alice, room, "while away" };
  spin_until(sent, &away, "the message sent while Bob was away");
  set_online(bob, TRUE);
  wait_message(bob, room, "while away");      /* history */
  g_assert_cmpint(gh_mls_group_get_cursor(gb), <=, real_now());
  send_text(alice, ga, "live after");
  wait_message(bob, room, "live after");      /* live */

  app_restart(bob);
  gb = gh_mls_service_lookup(bob->service, room);
  wait_live(gb);
  send_text(alice, ga, "after restart");
  wait_message(bob, room, "after restart");
  world_down(&w);
}

/* M1/M4: a later epoch's message that arrives before its Commit is held
 * once (dedup across re-subscriptions), kept across a network flap, not
 * passed by the cursor (a restart fetches it again), and read when the
 * Commit arrives. */
static void
test_held_until_commit(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Epochs", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  GhMlsGroup *gb = join(bob, ALICE);
  /* What Bob holds already: the Add Commit that admitted him, of an epoch
   * he never had (it ages out as junk after a few Commits). */
  gint base = (gint)gh_mls_group_get_unreadable(gb);

  enable_mls_receive_probe(bob);
  set_online(bob, FALSE);
  OpWait renamed = { 0 };
  gh_mls_service_update_metadata_async(alice->service, ga, "Next", NULL, NULL, on_changed,
                                       &renamed);
  change(alice, &renamed);
  g_autofree gchar *commit = g_strdup(last_stored_445(&w.g)->id);
  wire_relay_withhold(&w.g, commit);
  send_text(alice, ga, "next epoch");
  StatusWait next = { alice, room, "next epoch" };
  spin_until(sent, &next, "the next epoch's message sent");

  set_online(bob, TRUE);
  wait_unreadable(gb, base + 1);
  set_online(bob, FALSE);
  g_assert_cmpint(gh_mls_group_get_unreadable(gb), ==, base + 1);   /* not lost offline */
  set_online(bob, TRUE);
  wait_live(gb);
  g_assert_cmpint(gh_mls_group_get_unreadable(gb), ==, base + 1);   /* fetched again, once */

  app_restart(bob);
  gb = gh_mls_service_lookup(bob->service, room);
  wait_live(gb);
  wait_unreadable(gb, base + 1);                   /* the cursor stayed behind them */
  g_assert_null(find_message(bob, room, "next epoch"));
  enable_mls_receive_probe(bob);
  g_assert_true(gh_store_exec(bob->store,
    "CREATE TRIGGER worker_held BEFORE INSERT ON messages WHEN NEW.body='next epoch' "
    "BEGIN SELECT test_mls_receive_on_worker(); END", NULL));
  wire_relay_release(&w.g, commit);
  wait_message(bob, room, "next epoch");
  g_assert_cmpstr(gh_mls_group_get_name(gb), ==, "Next");
  g_assert_cmpint(gh_mls_group_get_unreadable(gb), ==, base);
  world_down(&w);
}

/* M1: a flood of junk with the group's public h cannot push out a genuine
 * later-epoch message that arrives after it (the oldest held goes first),
 * the queue never grows past its cap, and junk that stays unreadable
 * through GH_MLS_SERVICE_JUNK_AFTER_EPOCHS epochs is dropped. The junk
 * comes live in one burst of 300: GNostrSubscription no longer drops events
 * past 200 queued (nostrc-dha5, nostrc-kzun). */
static void
test_junk_does_not_evict(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Flood", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  GhMlsGroup *gb = join(bob, ALICE);
  wait_live(gb);
  g_autofree gchar *h = g_strdup(h_of(last_stored_445(&w.g)));
  guint max = 0;
  g_signal_connect(gb, "notify::unreadable", G_CALLBACK(track_max), &max);

  gint64 now = g_get_real_time() / G_USEC_PER_SEC;
  guint base = gh_mls_group_get_unreadable(gb), injected = 0;
  for (guint i = 0; i < 300; i++) {
    g_autofree gchar *junk = junk_445(h, injected++, now);
    wire_relay_inject(&w.g, junk);
  }
  wait_unreadable(gb, (gint)MIN(base + injected, GH_MLS_SERVICE_MAX_HELD));
  /* The next epoch's Commit, withheld; then its message, live. */
  w.g.withhold_new = TRUE;
  OpWait renamed = { 0 };
  gh_mls_service_update_metadata_async(alice->service, ga, "Flooded", NULL, NULL, on_changed,
                                       &renamed);
  change(alice, &renamed);
  w.g.withhold_new = FALSE;
  g_autofree gchar *commit = g_strdup(last_stored_445(&w.g)->id);
  send_text(alice, ga, "genuine");
  StatusWait genuine = { alice, room, "genuine" };
  spin_until(sent, &genuine, "the genuine message sent");
  wire_relay_release(&w.g, commit);
  wait_message(bob, room, "genuine");      /* it survived the flood */
  for (guint i = 0; i < GH_MLS_SERVICE_JUNK_AFTER_EPOCHS; i++) {
    OpWait again = { 0 };
    g_autofree gchar *name = g_strdup_printf("Flooded %u", i);
    gh_mls_service_update_metadata_async(alice->service, ga, name, NULL, NULL, on_changed,
                                         &again);
    change(alice, &again);
    NameWait seen = { gb, name };
    spin_until(name_is, &seen, "Bob applying the next Commit");
  }
  g_assert_cmpuint(max, ==, GH_MLS_SERVICE_MAX_HELD);          /* full, never over */
  g_assert_cmpuint(gh_mls_group_get_unreadable(gb), ==, 0);    /* the junk is gone */
  g_signal_handlers_disconnect_by_data(gb, &max);
  world_down(&w);
}

/* nostrc-oya4: what the UI shows is "decrypt-pending", not the number of
 * held events: a held event's type (message or Commit) is sealed until its
 * epoch opens. An undecryptable event dated in the join's own second, from
 * a stored answer -- where the joiner's own Add Commit lands -- is held but
 * not shown; a later one is. Junk dropped as the group moved on is held
 * again when a reconnect's overlap fetches it once more -- it may be a
 * competing branch's input (W25 slice N re-review N1) -- but silently:
 * decrypt-pending does not come back for it. */
static gboolean
decrypt_pending_is(gpointer data)
{
  GroupWait *wait = data;
  return gh_mls_group_get_decrypt_pending(wait->group) == (gboolean)wait->value;
}

static void
test_decrypt_pending_honest(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Pending", (const guint[]){ BOB }, 1);
  GhMlsGroup *gb = join(bob, ALICE);
  wait_live(gb);
  gint64 joined = gh_mls_group_get_join_time(gb);
  g_assert_cmpint(joined, >, 0);
  g_autofree gchar *h = g_strdup(h_of(last_stored_445(&w.g)));
  gint base = (gint)gh_mls_group_get_unreadable(gb);
  g_assert_false(gh_mls_group_get_decrypt_pending(gb));

  /* In the join's second, from the stored answer: held, not shown. */
  set_online(bob, FALSE);
  g_autofree gchar *at_join = junk_445(h, 0, joined);
  wire_relay_inject(&w.g, at_join);
  set_online(bob, TRUE);
  wait_live(gb);
  wait_unreadable(gb, base + 1);
  g_assert_false(gh_mls_group_get_decrypt_pending(gb));

  /* Dated later: something is waiting -- for a while (W22 review N4:
   * junk would otherwise keep it up for good in a quiet group). */
  gh_mls_service_set_pending_shown(bob->service, 1000);
  g_autofree gchar *later = junk_445(h, 1, real_now() + 30);
  wire_relay_inject(&w.g, later);
  wait_unreadable(gb, base + 2);
  GroupWait shown = { gb, TRUE };
  spin_until(decrypt_pending_is, &shown, "decrypt-pending");
  GroupWait aged = { gb, FALSE };
  spin_until(decrypt_pending_is, &aged, "decrypt-pending gone after its bound");
  g_assert_cmpuint(gh_mls_group_get_unreadable(gb), ==, (guint)base + 2);   /* still held */
  gh_mls_service_set_pending_shown(bob->service, 0);

  /* The group moved on past the horizon: both are junk, dropped. */
  for (guint i = 0; i < GH_MLS_SERVICE_JUNK_AFTER_EPOCHS; i++) {
    g_autofree gchar *name = g_strdup_printf("Pending %u", i);
    rename_group(alice, ga, name);
    NameWait seen = { gb, name };
    spin_until(name_is, &seen, "Bob applying the next Commit");
  }
  g_assert_cmpuint(gh_mls_group_get_unreadable(gb), ==, 0);
  g_assert_false(gh_mls_group_get_decrypt_pending(gb));

  /* A reconnect's overlap fetches them again: held again, silently. */
  set_online(bob, FALSE);
  set_online(bob, TRUE);
  wait_live(gb);
  wait_unreadable(gb, base + 2);
  g_assert_false(gh_mls_group_get_decrypt_pending(gb));
  world_down(&w);
}

/* W22 review B1: a removal is judged by the Commit ordering, not by
 * arrival. Alice and Bob are admins, and Alice's key sorts below Bob's, so
 * her rename beats Bob's removal of Carol made in the same epoch. Carol gets
 * the removal first: she is removed, but keeps listening; the winning rename
 * then re-activates the group, which is read again, and the removed copy is
 * gone. */
static gboolean
group_end_is(gpointer data)
{
  GroupWait *wait = data;
  return (gint)gh_mls_group_get_end(wait->group) == wait->value;
}

static gboolean
became_admin(gpointer data)
{
  return gh_mls_group_get_is_admin(data);
}

static gboolean
epoch_is(gpointer data)
{
  GroupWait *wait = data;
  return gh_mls_group_get_epoch(wait->group) == (guint64)wait->value;
}

/* Bob and Alice admins of a trio's group (Alice made it). */
static void
trio_two_admins(World *w, GhMlsGroup **ga, GhMlsGroup **gb, GhMlsGroup **gc, gchar **room)
{
  App *alice = &w->apps[ALICE], *bob = &w->apps[BOB], *carol = &w->apps[CAROL];
  wait_key_packages(w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);
  *ga = create_group(alice, "Before", (const guint[]){ BOB, CAROL }, 2);
  *room = g_strdup(gh_mls_group_get_room_id(*ga));
  *gb = join(bob, ALICE);
  *gc = join(carol, ALICE);
  const gchar *admins[] = { hex[ALICE], hex[BOB], NULL };
  OpWait promoted = { 0 };
  gh_mls_service_set_admins_async(alice->service, *ga, admins, NULL, on_changed, &promoted);
  change(alice, &promoted);
  spin_until(became_admin, *gb, "Bob becoming an admin");
  GroupWait carol_epoch = { *gc, (gint)gh_mls_group_get_epoch(*ga) };
  spin_until(epoch_is, &carol_epoch, "Carol in Alice's epoch");
  GroupWait bob_epoch = { *gb, (gint)gh_mls_group_get_epoch(*ga) };
  spin_until(epoch_is, &bob_epoch, "Bob in Alice's epoch");
  wait_live(*gb);
  wait_live(*gc);
}

/* nostrc-w1m0 (W25 review H2): a Commit retained as a losing candidate
 * changes what can be decrypted, so held events are offered again. Bob's
 * two renames (a depth-2 branch) race Alice's one; Carol applies Alice's,
 * then gets Bob's second Commit before his first -- held, not decryptable
 * -- and then his first, which loses on its own and is retained: the held
 * child opens with its state's secret, and the deeper branch wins. */
static void
test_retained_commit_retries_held(void)
{
  World w;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  g_assert_cmpint(strcmp(hex[ALICE], hex[BOB]), <, 0);   /* Alice's Commit sorts first */
  GhMlsGroup *ga, *gb, *gc;
  g_autofree gchar *room = NULL;
  trio_two_admins(&w, &ga, &gb, &gc, &room);

  enable_mls_receive_probe(&w.apps[CAROL]);

  w.g.withhold_new = TRUE;
  rename_group(alice, ga, "Alice's");
  g_autofree gchar *alice_rename = g_strdup(last_stored_445(&w.g)->id);
  rename_group(bob, gb, "Bob 1");
  g_autofree gchar *bob_first = g_strdup(last_stored_445(&w.g)->id);
  rename_group(bob, gb, "Bob 2");
  g_autofree gchar *bob_second = g_strdup(last_stored_445(&w.g)->id);
  w.g.withhold_new = FALSE;

  wire_relay_release(&w.g, alice_rename);
  NameWait carol_alice = { gc, "Alice's" };
  spin_until(name_is, &carol_alice, "Carol applying Alice's rename");
  guint base = gh_mls_group_get_unreadable(gc);
  wire_relay_release(&w.g, bob_second);
  wait_unreadable(gc, (gint)base + 1);   /* the child, before its parent: held */
  wire_relay_release(&w.g, bob_first);
  NameWait carol_bob = { gc, "Bob 2" }, alice_bob = { ga, "Bob 2" };
  spin_until(name_is, &carol_bob, "Carol following the deeper branch");
  spin_until(name_is, &alice_bob, "Alice following the deeper branch");
  wait_unreadable(gc, (gint)base);
  send_text(alice, ga, "on the deeper branch");
  wait_message(&w.apps[CAROL], room, "on the deeper branch");
  wait_message(bob, room, "on the deeper branch");
  world_down(&w);
}

static guint retained_candidates(App *app, GhMlsGroup *group);
typedef struct {
  App *app;
  GhMlsGroup *group;
  guint n;
} CandidatesWait;
static gboolean candidates_are(gpointer data);

/* W25 slice N re-review N1: a competing branch's event that comes several
 * Commits before its parent is still held when the parent arrives. Bob's
 * two renames (a branch) race Alice's; Carol gets Bob's second first --
 * held -- then four more of Alice's Commits (the old rule made a held event
 * junk after three), then Bob's first: retained, it opens the second, which
 * is retained too. Held events age by tip advances beyond Marmot's
 * max_rewind_commits only. */
static void
test_branch_event_outlives_commits(void)
{
  World w;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  GhMlsGroup *ga, *gb, *gc;
  g_autofree gchar *room = NULL;
  trio_two_admins(&w, &ga, &gb, &gc, &room);

  w.g.withhold_new = TRUE;
  rename_group(bob, gb, "Bob 1");
  g_autofree gchar *bob_first = g_strdup(last_stored_445(&w.g)->id);
  rename_group(bob, gb, "Bob 2");
  g_autofree gchar *bob_second = g_strdup(last_stored_445(&w.g)->id);
  w.g.withhold_new = FALSE;

  guint base = gh_mls_group_get_unreadable(gc);
  wire_relay_release(&w.g, bob_second);
  wait_unreadable(gc, (gint)base + 1);   /* before its parent: held */
  for (guint i = 0; i < CONV_MAX_REWIND_COMMITS - 1; i++) {
    g_autofree gchar *name = g_strdup_printf("Alice %u", i);
    rename_group(alice, ga, name);
    NameWait seen = { gc, name };
    spin_until(name_is, &seen, "Carol applying Alice's Commit");
  }
  g_assert_cmpuint(gh_mls_group_get_unreadable(gc), ==, base + 1);   /* still held */
  wire_relay_release(&w.g, bob_first);
  CandidatesWait both = { carol, gc, 2 };
  spin_until(candidates_are, &both, "Carol retaining Bob's branch, both Commits");
  wait_unreadable(gc, (gint)base);
  g_assert_cmpstr(gh_mls_group_get_name(gc), ==, "Alice 3");   /* the deeper branch */
  send_text(alice, ga, "after the branch");
  wait_message(carol, room, "after the branch");
  world_down(&w);
}

static guint
retained_candidates(App *app, GhMlsGroup *group)
{
  Marmot *m = gh_mls_service_get_marmot(app->service);
  const gchar *gid_hex = gh_mls_group_get_group_id(group);
  gsize gid_len = strlen(gid_hex) / 2;
  g_autofree guint8 *gid = g_malloc(gid_len);
  g_assert_true(nostr_hex2bin(gid, gid_hex, gid_len));
  uint8_t *blob = NULL;
  size_t len = 0;
  if (m->storage->mls_load(m->storage->ctx, "mls_group_parent", gid, gid_len, &blob, &len) !=
        MARMOT_OK || !blob)
    return 0;
  ConvHistory *h = g_new0(ConvHistory, 1);
  guint n = conv_history_decode(blob, len, h) == 0 ? (guint)h->n_cands : 0;
  conv_history_clear(h);
  g_free(h);
  sodium_memzero(blob, len);
  free(blob);
  return n;
}

static gboolean
unreadable_at_most(gpointer data)
{
  GroupWait *wait = data;
  return gh_mls_group_get_unreadable(wait->group) <= (guint)wait->value;
}

static gboolean
candidates_are(gpointer data)
{
  CandidatesWait *wait = data;
  return retained_candidates(wait->app, wait->group) == wait->n;
}

/* nostrc-w1m0 (W25 review H1): a losing Commit libmarmot has no room to
 * retain (MARMOT_ERR_RESOURCE_REFUSED) is no judgement on it. Carol floods
 * losing self-updates; Bob retains CONV_MAX_PER_COMMITTER of them and the
 * least likely is refused: held, offered again with every retry and
 * keeping Bob's cursor behind it, until it is stale (Marmot
 * transports/nostr.md "resource_refused"). */
static void
test_capacity_refusal_held_not_junk(void)
{
  World w;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  wait_key_packages(&w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);
  GhMlsGroup *ga = create_group(alice, "Flood", (const guint[]){ BOB, CAROL }, 2);
  GhMlsGroup *gb = join(bob, ALICE);
  GhMlsGroup *gc = join(carol, ALICE);
  GroupWait bob_epoch = { gb, (gint)gh_mls_group_get_epoch(ga) };
  spin_until(epoch_is, &bob_epoch, "Bob in Alice's epoch");
  wait_live(gb);

  enable_mls_receive_probe(bob);

  /* Carol's flood from this epoch, then Alice's (privileged) rename, which
   * every one of them loses to. */
  enum { FLOOD = CONV_MAX_PER_COMMITTER + 1 };
  gchar *flood[FLOOD];
  uint8_t digest[FLOOD][32];
  g_usleep(1100 * 1000);   /* after the join's second (which holds no cursor back) */
  gint64 flooded_at = real_now();
  for (guint i = 0; i < FLOOD; i++)
    flood[i] = forge_self_update(carol, gc, flooded_at, digest[i]);
  for (guint i = 0; i < FLOOD; i++)   /* by digest, the least likely last */
    for (guint j = i + 1; j < FLOOD; j++)
      if (memcmp(digest[j], digest[i], 32) < 0) {
        gchar *t = flood[i];
        flood[i] = flood[j];
        flood[j] = t;
        uint8_t d[32];
        memcpy(d, digest[i], 32);
        memcpy(digest[i], digest[j], 32);
        memcpy(digest[j], d, 32);
      }
  g_usleep(1100 * 1000);   /* every later Commit dated after the flood */
  rename_group(alice, ga, "Renamed");
  NameWait bob_name = { gb, "Renamed" };
  spin_until(name_is, &bob_name, "Bob applying the rename");
  guint base = gh_mls_group_get_unreadable(gb);
  for (guint i = 0; i + 1 < FLOOD; i++)
    wire_relay_inject(&w.g, flood[i]);
  CandidatesWait four = { bob, gb, CONV_MAX_PER_COMMITTER };
  spin_until(candidates_are, &four, "Bob retaining Carol's best losing Commits");
  g_assert_cmpuint(gh_mls_group_get_unreadable(gb), ==, base);   /* retained: processed */
  wire_relay_inject(&w.g, flood[FLOOD - 1]);
  wait_unreadable(gb, (gint)base + 1);   /* refused for capacity: held */
  g_assert_cmpuint(retained_candidates(bob, gb), ==, CONV_MAX_PER_COMMITTER);
  gint64 cursor = gh_mls_group_get_cursor(gb);
  g_assert_cmpint(cursor, >, 0);

  /* Commits move the group on (more than the three that once made a held
   * event junk): it stays held, offered again with every retry, and the
   * cursor stays behind it -- until its source epoch leaves the horizon and
   * libmarmot judges it stale. */
  guint i = 0;
  for (; i < CONV_MAX_REWIND_COMMITS - 1; i++) {
    g_usleep(1100 * 1000);   /* each dated after the cursor */
    g_autofree gchar *name = g_strdup_printf("Moved on %u", i);
    rename_group(alice, ga, name);
    NameWait moved = { gb, name };
    spin_until(name_is, &moved, "Bob following");
  }
  g_assert_cmpuint(gh_mls_group_get_unreadable(gb), ==, base + 1);   /* still held */
  g_assert_cmpint(gh_mls_group_get_cursor(gb), ==, cursor);
  g_autofree gchar *stale = g_strdup_printf("Moved on %u", i);
  rename_group(alice, ga, stale);
  NameWait moved = { gb, stale };
  spin_until(name_is, &moved, "Bob following");
  GroupWait dropped = { gb, (gint)base };
  spin_until(unreadable_at_most, &dropped, "the refused Commit judged stale");
  g_assert_cmpuint(retained_candidates(bob, gb), ==, 0);   /* all stale now */
  for (guint i = 0; i < FLOOD; i++)
    g_free(flood[i]);
  world_down(&w);
}

typedef struct {
  guint fired;
  guint withdrawn;
  guint undone;
} ConflictSeen;

static void
on_conflict(GhMlsGroup *group, guint withdrawn, guint undone, gpointer data)
{
  (void)group;
  ConflictSeen *seen = data;
  seen->fired++;
  seen->withdrawn += withdrawn;
  seen->undone |= undone;
}

/* Build an ordinary unsigned app payload and publish it with the established
 * Marmot sender. The supplied tags are JSON from our test or pinned fixture. */
static gchar *
activity_inner(const gchar *author, gint kind, gint64 when, const gchar *tags, const gchar *content)
{
  g_autoptr(JsonParser) parser = json_parser_new();
  g_assert_true(json_parser_load_from_data(parser, tags, -1, NULL));
  g_autoptr(JsonBuilder) builder = json_builder_new();
  json_builder_begin_object(builder);
  json_builder_set_member_name(builder, "pubkey");
  json_builder_add_string_value(builder, author);
  json_builder_set_member_name(builder, "kind");
  json_builder_add_int_value(builder, kind);
  json_builder_set_member_name(builder, "created_at");
  json_builder_add_int_value(builder, when);
  json_builder_set_member_name(builder, "tags");
  json_builder_add_value(builder, json_node_copy(json_parser_get_root(parser)));
  json_builder_set_member_name(builder, "content");
  json_builder_add_string_value(builder, content);
  json_builder_end_object(builder);
  g_autoptr(JsonNode) node = json_builder_get_root(builder);
  return json_to_string(node, FALSE);
}

static gchar *
activity_envelope(App *app, GhMlsGroup *group, const gchar *inner)
{
  const gchar *group_hex = gh_mls_group_get_group_id(group);
  g_autofree guint8 *bytes = g_malloc(strlen(group_hex) / 2);
  g_assert_true(nostr_hex2bin(bytes, group_hex, strlen(group_hex) / 2));
  MarmotGroupId gid = { .data = bytes, .len = strlen(group_hex) / 2 };
  MarmotOutgoingMessage sent = { 0 };
  g_assert_cmpint(marmot_create_message(gh_mls_service_get_marmot(app->service), &gid,
                                       inner, &sent), ==, MARMOT_OK);
  gchar *json = g_strdup(sent.event_json);
  marmot_outgoing_message_free(&sent);
  return json;
}

static GListModel *
watch_activity(App *app, const gchar *room)
{
  GhConversation *conversation = gh_conversation_store_lookup(app->model, room);
  g_assert_nonnull(conversation);
  return gh_agent_activity_model_watch(gh_conversation_store_get_activity(app->model),
                                       conversation);
}

#define TURN_TAGS "[[\"v\",\"7\"],[\"state\",\"running\"],[\"title\",\"Working\"]," \
                  "[\"harness\",\"openclaw\"],[\"item_id\",\"turn-1\"],[\"seq\",\"8\"]," \
                  "[\"session\",\"session-a\"],[\"fields\",\"{\\\"type\\\":\\\"turn\\\",\\\"body\\\":{\\\"started_by\\\":\\\"user\\\"}}\"]]"

static void
test_activity_codec(void)
{
  g_autoptr(JsonParser) parser = json_parser_new();
  g_autoptr(GError) error = NULL;
  g_assert_true(json_parser_load_from_file(parser, GH_MARMOT_ACTIVITY_FIXTURES "/agents-in-chats-examples.json", &error));
  g_assert_no_error(error);
  JsonObject *fixture = json_node_get_object(json_parser_get_root(parser));
  JsonObject *keys = json_object_get_object_member(fixture, "placeholders");
  JsonArray *examples = json_object_get_array_member(fixture, "examples");
  guint accepted = 0;
  for (guint i = 0; i < json_array_get_length(examples); i++) {
    JsonObject *example = json_array_get_object_element(examples, i);
    const gchar *name = json_object_get_string_member(example, "name");
    const gchar *role = json_object_get_string_member(example, "author");
    const gchar *author = json_object_get_string_member(keys, !strcmp(role, "person") ? "owner" : role);
    gint kind = json_object_get_int_member(example, "kind");
    g_autofree gchar *tags = json_to_string(json_object_get_member(example, "tags"), FALSE);
    g_autofree gchar *inner = activity_inner(author, kind, 1700000000, tags,
                                            json_object_get_string_member(example, "content"));
    g_autoptr(GhMessage) message = gh_message_new_from_mls(hex[ALICE], "abcd", inner, NULL);
    if (kind == 1111) {
      g_assert_null(message);
      continue;
    }
    g_assert_nonnull(message);
    g_autoptr(GhAgentActivityEvent) event = NULL;
    GhMarmotActivityRoute route = gh_agent_activity_marmot_decode(message, 42, &event);
    if (kind == 1202 || !strcmp(name, "old-shape-1201"))
      g_assert_cmpint(route, ==, GH_MARMOT_ACTIVITY_LEGACY); /* never an actionable event */
    else if (kind == 9)
      g_assert_cmpint(route, ==, GH_MARMOT_ACTIVITY_OTHER);
    else if (!strcmp(name, "reasoning") || !json_object_get_boolean_member(example, "readable"))
      g_assert_cmpint(route, ==, GH_MARMOT_ACTIVITY_IGNORE);
    else {
      g_assert_cmpint(route, ==, GH_MARMOT_ACTIVITY_LEDGER);
      g_assert_cmpint(event->mls_epoch.value, ==, 42);
      if (!strcmp(name, "tool-edit-cut"))
        g_assert_true(event->peer_shortened);
      if (!strcmp(name, "item-unknown-type")) {
        g_autoptr(GhAgentActivityPresentation) p = gh_agent_activity_presentation_new(event, event);
        g_assert_cmpint(p->type, ==, GH_AGENT_ACTIVITY_GENERIC);
        g_assert_cmpstr(p->fallback, ==, event->content);
      }
      accepted++;
    }
  }
  g_assert_cmpuint(accepted, ==, 27);

  g_assert_true(json_parser_load_from_file(parser, GH_MARMOT_ACTIVITY_FIXTURES "/application-kind-1210.json", &error));
  g_assert_no_error(error);
  g_autofree gchar *system = json_to_string(json_parser_get_root(parser), FALSE);
  g_assert_null(gh_message_new_from_mls(hex[ALICE], "abcd", system, NULL));
}

static void
test_activity_reducer(void)
{
  GhAgentActivityEvent root = { .backend = GH_AGENT_ACTIVITY_MLS, .kind = 1201,
    .room_key = "abcd", .author = "agent", .root_id = "root", .event_id = "root",
    .type = GH_AGENT_ACTIVITY_TOOL, .state = GH_AGENT_ACTIVITY_DONE, .title = "original",
    .session_id = "session-a", .harness = "openclaw", .turn_id = "turn-a", .wire_seq = 8,
    .created_at = 100, .version = 7, .expires_at = { TRUE, 200 } };
  GhAgentActivityEvent edit = root;
  edit.kind = 1009;
  edit.event_id = "edit-a";
  edit.version = 8;
  edit.state = GH_AGENT_ACTIVITY_RUNNING;
  edit.title = "running again";
  edit.created_at = 101;
  edit.expires_at.value = 150;
  GhAgentActivityEvent tie = edit;
  tie.event_id = "edit-b";
  tie.title = "tie winner";
  g_autoptr(GPtrArray) chain = g_ptr_array_new();
  g_ptr_array_add(chain, &tie);
  g_ptr_array_add(chain, &edit);
  g_autoptr(GhAgentActivityItem) item = gh_agent_activity_item_new(root.backend, root.room_key,
                                                                  root.author, root.event_id);
  g_assert_null(gh_agent_activity_marmot_reduce(item, chain, 110));
  g_ptr_array_add(chain, &root);
  g_autoptr(GhAgentActivityPresentation) p = gh_agent_activity_marmot_reduce(item, chain, 110);
  g_assert_cmpint(p->state, ==, GH_AGENT_ACTIVITY_RUNNING);
  g_assert_cmpstr(p->title, ==, "tie winner");
  g_assert_cmpint(p->created_at, ==, 100);
  g_assert_cmpint(p->wire_seq, ==, 8);
  g_clear_pointer(&p, gh_agent_activity_presentation_free);
  p = gh_agent_activity_marmot_reduce(item, chain, 150);
  g_assert_cmpstr(p->title, ==, "original");
  tie.expires_at.value = 300;
  g_assert_null(gh_agent_activity_marmot_reduce(item, chain, 200));

  GhAgentActivityEvent next = root;
  next.event_id = next.root_id = "second";
  next.turn_id = "turn-b";
  next.version = 9;
  next.wire_seq = 2;
  g_autoptr(GhAgentActivityItem) second = gh_agent_activity_item_new(next.backend, next.room_key,
                                                                    next.author, next.event_id);
  g_ptr_array_add(chain, &next);
  gh_agent_activity_item_replace_presentation(second, gh_agent_activity_marmot_reduce(second, chain, 110));
  gh_agent_activity_item_replace_presentation(item, g_steal_pointer(&p));
  g_autofree gchar *scope1 = gh_agent_activity_item_dup_sequence_scope(item);
  g_autofree gchar *scope2 = gh_agent_activity_item_dup_sequence_scope(second);
  g_assert_nonnull(scope1);
  g_assert_cmpstr(scope1, ==, scope2);
  GhTimelinePlacement placements[] = { { .item = item, .at = 100, .id = "a", .scope = scope1, .seq = 8 },
    { .item = second, .at = 100, .id = "b", .scope = scope2, .seq = 2 } };
  g_autoptr(GArray) input = g_array_new(FALSE, FALSE, sizeof(GhTimelinePlacement));
  g_array_append_vals(input, placements, G_N_ELEMENTS(placements));
  g_autoptr(GPtrArray) sorted = gh_timeline_merge(input);
  g_assert_true(sorted->pdata[0] == second);
  g_assert_true(sorted->pdata[1] == item);
}

static gboolean
message_withdrawn(gpointer data)
{
  return gh_message_get_withdrawn(data);
}

static gboolean
activity_withdrawn(gpointer data)
{
  return g_list_model_get_n_items(data) == 0;
}

/* nostrc-xrza (W25 review M3; convergence.md): a change that lost the
 * group's branch selection does not stay visible as done, and the messages
 * of its branch -- which the other members never saw -- are marked
 * withdrawn. Alice and Bob rename at once; Alice writes on her branch.
 * Carol gets Bob's rename and his message first; then Alice's rename and
 * hers: witnessed alike, Alice's key sorts first, and Carol and Bob follow
 * her branch. Bob's message is withdrawn at both (his own copy too), and
 * stays withdrawn after a restart. */
static void
test_conflict_withdraws_messages(void)
{
  World w;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  g_assert_cmpint(strcmp(hex[ALICE], hex[BOB]), <, 0);   /* Alice's Commit sorts first */
  GhMlsGroup *ga, *gb, *gc;
  g_autofree gchar *room = NULL;
  trio_two_admins(&w, &ga, &gb, &gc, &room);
  ConflictSeen at_carol = { 0 }, at_bob = { 0 }, at_alice = { 0 };
  g_signal_connect(gc, "conflict-resolved", G_CALLBACK(on_conflict), &at_carol);
  g_signal_connect(gb, "conflict-resolved", G_CALLBACK(on_conflict), &at_bob);
  g_signal_connect(ga, "conflict-resolved", G_CALLBACK(on_conflict), &at_alice);

  w.g.withhold_new = TRUE;
  rename_group(bob, gb, "Bob's");
  g_autofree gchar *bob_rename = g_strdup(last_stored_445(&w.g)->id);
  rename_group(alice, ga, "Alice's");
  g_autofree gchar *alice_rename = g_strdup(last_stored_445(&w.g)->id);
  send_text(alice, ga, "alice on her branch");
  StatusWait alice_sent = { alice, room, "alice on her branch" };
  spin_until(sent, &alice_sent, "Alice's message sent");
  g_autofree gchar *alice_message = g_strdup(last_stored_445(&w.g)->id);
  w.g.withhold_new = FALSE;

  wire_relay_release(&w.g, bob_rename);
  NameWait carol_bob = { gc, "Bob's" };
  spin_until(name_is, &carol_bob, "Carol applying Bob's rename");
  send_text(bob, gb, "bob on his branch");
  wait_message(carol, room, "bob on his branch");
  GhMessage *at_carol_msg = find_message(carol, room, "bob on his branch");
  g_assert_false(gh_message_get_withdrawn(at_carol_msg));
  g_assert_cmpuint(at_carol.fired, ==, 0);

  g_autoptr(GListModel) activity = watch_activity(carol, room);
  g_autofree gchar *inner = activity_inner(hex[BOB], 1201, g_get_real_time() / G_USEC_PER_SEC,
                                           TURN_TAGS, "Bob's activity on his branch");
  g_autofree gchar *envelope = activity_envelope(bob, gb, inner);
  g_assert_true(gh_mls_service_test_receive_event(gc, envelope));
  g_assert_cmpuint(g_list_model_get_n_items(activity), ==, 1);

  enable_mls_receive_probe(carol);
  enable_mls_receive_probe(bob);
  g_auto(GhStoreGtkGuard) carol_guard = gh_store_gtk_guard(carol->store);
  g_auto(GhStoreGtkGuard) bob_guard = gh_store_gtk_guard(bob->store);
  wire_relay_release(&w.g, alice_rename);
  wire_relay_release(&w.g, alice_message);
  NameWait carol_alice = { gc, "Alice's" }, bob_alice = { gb, "Alice's" };
  spin_until(name_is, &carol_alice, "Carol following Alice's branch");
  spin_until(name_is, &bob_alice, "Bob following Alice's branch");
  wait_message(carol, room, "alice on her branch");
  wait_message(bob, room, "alice on her branch");
  spin_until(message_withdrawn, at_carol_msg, "Bob's message withdrawn at Carol");
  GhMessage *own = find_message(bob, room, "bob on his branch");
  g_assert_nonnull(own);
  spin_until(message_withdrawn, own, "Bob's message withdrawn at Bob");
  g_assert_false(gh_message_get_withdrawn(find_message(carol, room, "alice on her branch")));
  g_assert_null(find_message(alice, room, "bob on his branch"));   /* never hers to see */
  g_assert_cmpuint(at_carol.fired, ==, 1);
  g_assert_cmpuint(at_carol.withdrawn, ==, 2);
  spin_until(activity_withdrawn, activity, "the committed branch withdrawal in the activity model");
  g_assert_true(at_carol.undone & GH_MLS_UNDONE_NAME);
  g_assert_cmpuint(at_bob.fired, ==, 1);
  g_assert_cmpuint(at_bob.withdrawn, ==, 1);
  g_assert_true(at_bob.undone & GH_MLS_UNDONE_NAME);
  g_assert_cmpuint(at_alice.fired, ==, 0);   /* she never left her branch */

  gh_store_gtk_guard_clear(&bob_guard);
  gh_store_gtk_guard_clear(&carol_guard);

  /* Stored so: listed withdrawn after a restart. */
  g_autofree gchar *rumor = g_strdup(gh_message_get_rumor_id(at_carol_msg));
  gboolean marked = FALSE;
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_store_mls_is_withdrawn(carol->store, gh_mls_group_get_group_id(gc), rumor,
                                          &marked, &error));
  g_assert_no_error(error);
  g_assert_true(marked);
  send_text(carol, gc, "after the conflict");
  wait_message(alice, room, "after the conflict");
  wait_message(bob, room, "after the conflict");
  app_restart(carol);
  g_autoptr(GListModel) after_restart = watch_activity(carol, room);
  g_assert_cmpuint(g_list_model_get_n_items(after_restart), ==, 0);
  GhMessage *restored = find_message(carol, room, "bob on his branch");
  g_assert_nonnull(restored);
  g_assert_true(gh_message_get_withdrawn(restored));
  g_assert_false(gh_message_get_withdrawn(find_message(carol, room, "after the conflict")));
  world_down(&w);
}

static int
deny_owner_seen_deletes(void *data, int action, const char *table, const char *column,
                       const char *db, const char *trigger)
{
  (void)data;
  (void)column;
  (void)db;
  (void)trigger;
  return action == SQLITE_DELETE && g_strcmp0(table, "seen") == 0 ? SQLITE_DENY : SQLITE_OK;
}

static void
test_conflict_restores_messages(void)
{
  World w;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  GhMlsGroup *ga, *gb, *gc;
  g_autofree gchar *room = NULL;
  trio_two_admins(&w, &ga, &gb, &gc, &room);
  enable_mls_receive_probe(carol);

  w.g.withhold_new = TRUE;
  rename_group(bob, gb, "Bob first");
  g_autofree gchar *b1 = g_strdup(last_stored_445(&w.g)->id);
  send_text(bob, gb, "Bob's retained message");
  StatusWait sent_bob = { bob, room, "Bob's retained message" };
  spin_until(sent, &sent_bob, "Bob's first-branch message sent");
  g_autofree gchar *bm = g_strdup(last_stored_445(&w.g)->id);
  rename_group(bob, gb, "Bob returns");
  g_autofree gchar *b2 = g_strdup(last_stored_445(&w.g)->id);

  rename_group(alice, ga, "Alice wins the tie");
  g_autofree gchar *a1 = g_strdup(last_stored_445(&w.g)->id);
  send_text(alice, ga, "Alice's losing message");
  StatusWait sent_alice = { alice, room, "Alice's losing message" };
  spin_until(sent, &sent_alice, "Alice's first-branch message sent");
  g_autofree gchar *am = g_strdup(last_stored_445(&w.g)->id);
  w.g.withhold_new = FALSE;

  wire_relay_release(&w.g, b1);
  wire_relay_release(&w.g, bm);
  wait_message(carol, room, "Bob's retained message");
  GhMessage *message = find_message(carol, room, "Bob's retained message");
  g_assert_false(gh_message_get_withdrawn(message));
  g_autofree gchar *rumor = g_strdup(gh_message_get_rumor_id(message));
  g_autofree gchar *group = g_strdup(gh_mls_group_get_group_id(gc));

  wire_relay_release(&w.g, a1);
  wire_relay_release(&w.g, am);
  spin_until(message_withdrawn, message, "Carol withdrawing Bob's message");
  wait_message(carol, room, "Alice's losing message");
  gboolean withdrawn = FALSE;
  g_assert_true(gh_store_mls_is_withdrawn(carol->store, group, rumor, &withdrawn, NULL));
  g_assert_true(withdrawn);

  sqlite3 *owner = gh_store_get_db(carol->store);
  g_assert_cmpint(sqlite3_set_authorizer(owner, deny_owner_seen_deletes, NULL), ==, SQLITE_OK);
  wire_relay_release(&w.g, b2);
  NameWait returned = { gc, "Bob returns" };
  spin_until(name_is, &returned, "Carol rejoining Bob's deeper branch");
  g_assert_true(gh_store_mls_is_withdrawn(carol->store, group, rumor, &withdrawn, NULL));
  g_assert_false(withdrawn);
  g_assert_false(gh_message_get_withdrawn(message));
  g_assert_true(gh_message_get_withdrawn(find_message(carol, room, "Alice's losing message")));

  g_assert_cmpint(sqlite3_set_authorizer(owner, NULL, NULL), ==, SQLITE_OK);
  app_restart(carol);
  GhMessage *loaded = find_message(carol, room, "Bob's retained message");
  g_assert_nonnull(loaded);
  g_assert_false(gh_message_get_withdrawn(loaded));
  world_down(&w);
}

static void
test_losing_removal_reactivates(void)
{
  World w;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  g_assert_cmpint(strcmp(hex[ALICE], hex[BOB]), <, 0);   /* the order this relies on */
  wait_key_packages(&w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);
  GhMlsGroup *ga = create_group(alice, "Race", (const guint[]){ BOB, CAROL }, 2);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  GhMlsGroup *gb = join(bob, ALICE);
  GhMlsGroup *gc = join(carol, ALICE);
  const gchar *admins[] = { hex[ALICE], hex[BOB], NULL };
  OpWait promoted = { 0 };
  gh_mls_service_set_admins_async(alice->service, ga, admins, NULL, on_changed, &promoted);
  change(alice, &promoted);
  spin_until(became_admin, gb, "Bob becoming an admin");
  GroupWait carol_epoch = { gc, (gint)gh_mls_group_get_epoch(ga) };
  spin_until(epoch_is, &carol_epoch, "Carol in Alice's epoch");
  wait_live(gc);

  enable_mls_receive_probe(carol);

  /* One epoch, neither seeing the other's: Bob removes Carol, Alice renames. */
  w.g.withhold_new = TRUE;
  const gchar *carol_only[] = { hex[CAROL], NULL };
  OpWait removed = { 0 };
  gh_mls_service_remove_members_async(bob->service, gb, carol_only, NULL, on_changed, &removed);
  change(bob, &removed);
  g_autofree gchar *removal = g_strdup(last_stored_445(&w.g)->id);
  OpWait renamed = { 0 };
  gh_mls_service_update_metadata_async(alice->service, ga, "Race won", NULL, NULL, on_changed,
                                       &renamed);
  change(alice, &renamed);
  g_autofree gchar *rename = g_strdup(last_stored_445(&w.g)->id);
  w.g.withhold_new = FALSE;

  /* The losing removal first: removed, still listening. */
  wire_relay_release(&w.g, removal);
  GroupWait ended = { gc, GH_MLS_GROUP_END_REMOVED };
  spin_until(group_end_is, &ended, "Carol removed");
  g_assert_cmpstr(gh_mls_group_get_removed_by(gc), ==, hex[BOB]);
  g_assert_false(gh_mls_group_get_active(gc));
  g_assert_cmpint(gh_mls_group_get_read_state(gc), !=, GH_MLS_READ_IDLE);
  g_autoptr(GError) send_error = NULL;
  g_assert_null(gh_mls_service_send(carol->service, gc, "removed?", &send_error));
  /* Alice writes in her (winning) epoch meanwhile: Carol cannot read it now,
   * and must not skip it. */
  send_text(alice, ga, "sent during the race");
  StatusWait during = { alice, room, "sent during the race" };
  spin_until(sent, &during, "Alice's message sent");
  g_assert_null(find_message(carol, room, "sent during the race"));

  /* Then Alice's winning rename: Carol is a member of that epoch, and reads
   * it again from her cursor. */
  wire_relay_release(&w.g, rename);
  GroupWait back = { gc, GH_MLS_GROUP_END_NONE };
  spin_until(group_end_is, &back, "Carol back in the group");
  g_assert_true(gh_mls_group_get_active(gc));
  g_assert_null(gh_mls_group_get_removed_by(gc));
  NameWait carol_name = { gc, "Race won" }, bob_name = { gb, "Race won" };
  spin_until(name_is, &carol_name, "Carol in the winning epoch");
  spin_until(name_is, &bob_name, "Bob converging on the winning epoch");
  wait_live(gc);
  wait_message(carol, room, "sent during the race");
  send_text(alice, ga, "carol still here");
  wait_message(carol, room, "carol still here");
  send_text(carol, gc, "yes I am");
  wait_message(alice, room, "yes I am");
  wait_message(bob, room, "yes I am");
  g_auto(GStrv) members = gh_mls_group_dup_members(ga);
  g_assert_true(g_strv_contains((const gchar *const *)members, hex[CAROL]));
  world_down(&w);
}

/* W22 review B2: a removal that stays contested (Bob removes Carol; Alice's
 * key sorts lower, so she could still win) turns final once the group has
 * moved on without Carol -- MARMOT_REMOVAL_FINAL_AFTER events she cannot
 * open -- and then Carol stops listening: no subscription, and none after
 * a restart, so nothing since the removal is fetched again. */
static GArray *req_sinces(WireRelay *relay);
static gint64 social_scalar(App *app, const gchar *sql);

static gboolean
group_not_read(gpointer data)
{
  return gh_mls_group_get_read_state(data) == GH_MLS_READ_IDLE;
}

static void
test_contested_removal_stops_listening(void)
{
  World w;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  wait_key_packages(&w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);
  GhMlsGroup *ga = create_group(alice, "Moves on", (const guint[]){ BOB, CAROL }, 2);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  GhMlsGroup *gb = join(bob, ALICE);
  GhMlsGroup *gc = join(carol, ALICE);
  const gchar *admins[] = { hex[ALICE], hex[BOB], NULL };
  OpWait promoted = { 0 };
  gh_mls_service_set_admins_async(alice->service, ga, admins, NULL, on_changed, &promoted);
  change(alice, &promoted);
  spin_until(became_admin, gb, "Bob becoming an admin");
  GroupWait carol_epoch = { gc, (gint)gh_mls_group_get_epoch(ga) };
  spin_until(epoch_is, &carol_epoch, "Carol in Alice's epoch");
  wait_live(gc);
  enable_mls_receive_probe(carol);
  send_text(alice, ga, "before removal");
  wait_message(carol, room, "before removal");
  g_assert_cmpint(social_scalar(carol, "SELECT count(*) FROM mls_messages"), >, 0);

  const gchar *carol_only[] = { hex[CAROL], NULL };
  OpWait removed = { 0 };
  gh_mls_service_remove_members_async(bob->service, gb, carol_only, NULL, on_changed, &removed);
  change(bob, &removed);
  GroupWait ended = { gc, GH_MLS_GROUP_END_REMOVED };
  spin_until(group_end_is, &ended, "Carol removed");
  wait_members(ga, 2);
  g_assert_cmpint(gh_mls_group_get_read_state(gc), !=, GH_MLS_READ_IDLE);   /* contested */
  g_assert_cmpint(social_scalar(carol, "SELECT count(*) FROM mls_messages"), >, 0);

  for (guint i = 0; i < MARMOT_REMOVAL_FINAL_AFTER; i++) {
    g_autofree gchar *text = g_strdup_printf("moving on %u", i);
    send_text(alice, ga, text);
    MessageWait listed = { bob, room, text };
    spin_until(message_listed, &listed, "Bob reading Alice");
  }
  spin_until(group_not_read, gc, "Carol no longer listening");
  g_assert_cmpint(social_scalar(carol, "SELECT count(*) FROM mls_messages"), ==, 0);
  g_assert_cmpint(social_scalar(carol, "SELECT count(*) FROM mls_processed_messages"), >, 0);
  g_assert_cmpint(social_scalar(bob, "SELECT count(*) FROM mls_messages"), >, 0);
  g_assert_cmpint(gh_mls_group_get_end(gc), ==, GH_MLS_GROUP_END_REMOVED);
  g_assert_cmpstr(gh_mls_group_get_removed_by(gc), ==, hex[BOB]);
  g_assert_cmpuint(gh_mls_group_get_unreadable(gc), ==, 0);

  /* A restart does not subscribe again. */
  g_autoptr(GArray) before = req_sinces(&w.g);
  app_restart(carol);
  spin_until(key_package_published, carol, "Carol's service running");
  drain();
  gc = gh_mls_service_lookup(carol->service, room);
  g_assert_cmpint(gh_mls_group_get_end(gc), ==, GH_MLS_GROUP_END_REMOVED);
  g_assert_cmpint(gh_mls_group_get_read_state(gc), ==, GH_MLS_READ_IDLE);
  g_autoptr(GArray) after = req_sinces(&w.g);
  g_assert_cmpuint(after->len, ==, before->len);
  world_down(&w);
}

/* W22 review N5: a removal applied out of the held queue (Carol missed the
 * Commit before it) ends the group mid-pass; the rest of the pass is not
 * held again. */
static void
test_removal_from_held_queue(void)
{
  World w;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *carol = &w.apps[CAROL];
  wait_key_packages(&w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);
  GhMlsGroup *ga = create_group(alice, "Held", (const guint[]){ BOB, CAROL }, 2);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  join(&w.apps[BOB], ALICE);
  GhMlsGroup *gc = join(carol, ALICE);
  wait_live(gc);
  /* Carol's clock a day ahead: held times are bounded by her now, and the
   * message below must stay a minute after the removal. */
  gh_clock_unref(carol->clock);
  carol->clock = gh_clock_new_fake(g_get_real_time() + (gint64)24 * 3600 * G_USEC_PER_SEC);
  app_restart(carol);
  gc = gh_mls_service_lookup(carol->service, room);
  wait_live(gc);
  gint base = (gint)gh_mls_group_get_unreadable(gc);

  set_online(carol, FALSE);
  w.g.withhold_new = TRUE;
  rename_group(alice, ga, "Missed");
  g_autofree gchar *missed = g_strdup(last_stored_445(&w.g)->id);
  w.g.withhold_new = FALSE;
  const gchar *carol_only[] = { hex[CAROL], NULL };
  OpWait removed = { 0 };
  gh_mls_service_remove_members_async(alice->service, ga, carol_only, NULL, on_changed,
                                      &removed);
  change(alice, &removed);
  send_text(alice, ga, "after carol");
  StatusWait sent_wait = { alice, room, "after carol" };
  spin_until(sent, &sent_wait, "the message sent");
  /* Served dated a minute later: it is left for the retry pass after the
   * one that applies the removal (a pass ends with a Commit's second). */
  WireStored *message = last_stored_445(&w.g);
  g_autofree gchar *later = resigned(message->json, real_now() + 60);
  wire_relay_withhold(&w.g, message->id);
  wire_relay_inject(&w.g, later);
  set_online(carol, TRUE);
  wait_unreadable(gc, base + 2);              /* the removal and the message, held */

  wire_relay_release(&w.g, missed);
  GroupWait ended = { gc, GH_MLS_GROUP_END_REMOVED };
  spin_until(group_end_is, &ended, "the held removal applied");
  g_assert_cmpuint(gh_mls_group_get_unreadable(gc), ==, 0);
  g_assert_false(gh_mls_group_get_decrypt_pending(gc));
  g_assert_null(find_message(carol, room, "after carol"));
  world_down(&w);
}

/* The since of every kind-445 REQ the relay received. */
static GArray *
req_sinces(WireRelay *relay)
{
  GArray *out = g_array_new(FALSE, FALSE, sizeof(gint64));
  for (guint i = 0; i < relay->frames->len; i++) {
    WireFrame *frame = g_ptr_array_index(relay->frames, i);
    const gchar *at = frame->inbound && g_str_has_prefix(frame->text, "[\"REQ\"")
                        ? strstr(frame->text, "\"since\":") : NULL;
    if (!at || !strstr(frame->text, "445"))
      continue;
    gint64 since = g_ascii_strtoll(at + strlen("\"since\":"), NULL, 10);
    g_array_append_val(out, since);
  }
  return out;
}

typedef struct {
  App *app;
  GThread *owner;
  GMutex lock;
  GCond cond;
  gint entered;
  gboolean released, complete;
} WelcomeBarrier;

static gboolean
hold_welcome_worker(GhStore *store, gpointer data, GError **error)
{
  (void)error;
  WelcomeBarrier *barrier = data;
  g_assert_true(g_thread_self() != barrier->owner);
  g_assert_cmpuint(gh_store_get_transaction_depth(store), ==, 0);
  g_mutex_lock(&barrier->lock);
  g_atomic_int_set(&barrier->entered, TRUE);
  g_main_context_wakeup(NULL);
  while (!barrier->released)
    g_cond_wait(&barrier->cond, &barrier->lock);
  g_mutex_unlock(&barrier->lock);
  return TRUE;
}

static void
welcome_barrier_done(gpointer data, const GError *error)
{
  WelcomeBarrier *barrier = data;
  g_assert_no_error(error);
  g_assert_true(g_thread_self() == barrier->owner);
  barrier->complete = TRUE;
}

static gboolean
welcome_barrier_entered(gpointer data)
{
  return g_atomic_int_get(&((WelcomeBarrier *)data)->entered);
}

static gboolean
inbox_awaits_welcome_commit(gpointer data)
{
  WelcomeBarrier *barrier = data;
  GhDmInboxCounters counters;
  gh_dm_inbox_get_counters(barrier->app->inbox, &counters);
  return counters.pending > 0 && counters.in_flight == 0;
}

/* M3: a joined group is read from its Welcome's time (not from a fixed
 * window before the accept). Hold Bob's writer queue to distinguish pending
 * delivery from a committed invitation on the real wrapped Welcome path. */
static void
test_join_reads_from_welcome(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  app_enable_store_worker(bob);
  WelcomeBarrier barrier = { .app = bob, .owner = g_thread_self() };
  g_mutex_init(&barrier.lock);
  g_cond_init(&barrier.cond);
  gh_store_submit_read(bob->store, hold_welcome_worker, welcome_barrier_done, &barrier, NULL);
  spin_until(welcome_barrier_entered, &barrier, "the Welcome worker barrier");
  gint64 before = g_get_real_time() / G_USEC_PER_SEC;
  create_group(alice, "Since", (const guint[]){ BOB }, 1);
  spin_until(inbox_awaits_welcome_commit, &barrier, "the queued Welcome");
  g_assert_cmpuint(bob->invites, ==, 0);
  g_autoptr(GPtrArray) before_commit = gh_mls_service_list_invites(bob->service, NULL);
  g_assert_cmpuint(before_commit->len, ==, 0);
  g_mutex_lock(&barrier.lock);
  barrier.released = TRUE;
  g_cond_signal(&barrier.cond);
  g_mutex_unlock(&barrier.lock);
  join(bob, ALICE);
  g_assert_true(barrier.complete);
  g_cond_clear(&barrier.cond);
  g_mutex_clear(&barrier.lock);
  gint64 after = g_get_real_time() / G_USEC_PER_SEC;
  g_autoptr(GArray) sinces = req_sinces(&w.g);
  g_assert_cmpuint(sinces->len, >=, 2);                        /* Alice's and Bob's */
  for (guint i = 0; i < sinces->len; i++) {
    gint64 since = g_array_index(sinces, gint64, i);
    g_assert_cmpint(since, >=, before - GH_MLS_SERVICE_CURSOR_OVERLAP - 5);
    g_assert_cmpint(since, <=, after);
  }
  world_down(&w);
}

typedef struct {
  App *app;
  const gchar *room;
  World *world;
} DeliveryWait;

static gboolean
delivery_has_relay_outcomes(gpointer data)
{
  DeliveryWait *wait = data;
  GhMessage *message = find_message(wait->app, wait->room, "mixed relay outcomes");
  if (!message)
    return FALSE;
  g_autoptr(GPtrArray) targets = gh_mls_service_dup_message_targets(wait->app->service, message);
  if (!targets || targets->len != 3)
    return FALSE;
  gboolean accepted = FALSE, refused = FALSE, pending = FALSE;
  for (guint i = 0; i < targets->len; i++) {
    GhStoreOutboxTarget *target = g_ptr_array_index(targets, i);
    if (g_str_equal(target->relay_url, wait->world->g.url))
      accepted = target->outcome == GH_RELAY_PUBLISH_ACCEPTED;
    else if (g_str_equal(target->relay_url, wait->world->h.url))
      refused = target->outcome == GH_RELAY_PUBLISH_REJECTED &&
                target->ok_prefix == GH_RELAY_OK_PREFIX_BLOCKED;
    else if (g_str_equal(target->relay_url, wait->world->r.url))
      pending = target->outcome == GH_RELAY_PUBLISH_PENDING;
  }
  return accepted && refused && pending && wait->world->r.held_oks->len > 0;
}

static void
test_delivery_relay_outcomes(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  const gchar *relays[] = { w.g.url, w.h.url, w.r.url, NULL };
  GhMlsGroup *group = create_group_on(alice, "Delivery", relays, (const guint[]){ BOB }, 1);
  GhMlsGroup *other = join(bob, ALICE);
  wait_epoch(other, (gint)gh_mls_group_get_epoch(group));
  wait_live(group);
  const gchar *room = gh_mls_group_get_room_id(group);
  w.h.refuse_events = TRUE;
  w.r.hold_oks = TRUE;
  send_text(alice, group, "mixed relay outcomes");
  DeliveryWait wait = { alice, room, &w };
  spin_until(delivery_has_relay_outcomes, &wait, "accepted, refused and unanswered targets");
  wire_relay_release_oks(&w.r);
  wait_message(bob, room, "mixed relay outcomes");
  g_assert_null(gh_mls_service_dup_message_targets(
    bob->service, find_message(bob, room, "mixed relay outcomes")));
  world_down(&w);
}

/* M4: a send whose relay answer was lost is republished after a restart,
 * byte for byte (the same kind 445), and delivered. */
static void
test_send_republished_after_restart(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Resend", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  join(bob, ALICE);

  w.g.close_on_event = TRUE;
  guint tried = w.g.events;
  send_text(alice, ga, "lost answer");
  StatusWait retrying = { alice, room, "lost answer" };
  spin_until(retrying_status, &retrying, "the send left for a retry");
  g_assert_cmpuint(w.g.events, >, tried);
  g_autoptr(GPtrArray) attempts = published(&w.g, 445);
  g_autofree gchar *attempt = event_id_dup(g_ptr_array_index(attempts, attempts->len - 1));
  w.g.close_on_event = FALSE;
  app_restart(alice);
  StoredWait stored = { &w.g, attempt };
  spin_until(relay_stored, &stored, "the same kind 445 republished");
  wait_message(bob, room, "lost answer");
  world_down(&w);
}


typedef struct {
  WireRelay *relay;
  const gchar *id;
  guint at_least;
} OfferWait;

static gboolean offered_times(gpointer data);

/* The first retry after an unanswered round is due within 1.5 x RETRY_MIN_S
 * (15 s, gh-mls-service.c). */
#define RETRY_WAIT_S 23

/* nostrc-jitfg: failed polls and votes retry their stored envelope both on
 * backoff and after restart; only the relay's OK settles the outbox. */
static void
test_poll_vote_retried(gconstpointer data)
{
  gboolean voting = GPOINTER_TO_INT(data);
  World w;
  const guint keys[] = { ALICE, BOB };
  world_fake_clock = TRUE;
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *group = create_group(alice, "Retry poll", (const guint[]){ BOB }, 1);
  join(bob, ALICE);
  wait_live(group);
  const gchar *labels[] = { "Coffee", "Tea" };
  g_autoptr(GError) error = NULL;
  if (!voting)
    w.g.close_on_event = TRUE;
  g_autoptr(GhMessage) poll = gh_mls_service_create_poll(
    alice->service, group, "What to drink?", labels, G_N_ELEMENTS(labels),
    GH_MLS_POLL_SINGLE_CHOICE, 0, &error);
  g_assert_no_error(error);
  g_assert_nonnull(poll);
  g_autoptr(GhMessage) vote = NULL;
  if (voting) {
    StatusWait poll_sent = { alice, gh_mls_group_get_room_id(group), "What to drink?" };
    spin_until(sent, &poll_sent, "the poll sent before voting");
    GhMlsPoll *state = gh_mls_service_lookup_poll(alice->service,
      gh_mls_group_get_group_id(group), gh_message_get_rumor_id(poll));
    g_assert_nonnull(state);
    const gchar *choices[] = { gh_mls_poll_get_option(state, 0)->id };
    w.g.close_on_event = TRUE;
    vote = gh_mls_service_cast_vote(alice->service, group,
      gh_message_get_rumor_id(poll), choices, 1, &error);
    g_assert_no_error(error);
    g_assert_nonnull(vote);
  }
  GhMessage *message = voting ? vote : poll;
  StatusWait retrying = { alice, gh_message_get_room_id(message),
                          gh_message_get_content(message) };
  spin_until(retrying_status, &retrying, "the poll or vote waiting for retry");
  g_autoptr(GPtrArray) attempts = published(&w.g, 445);
  g_autofree gchar *envelope = event_id_dup(g_ptr_array_index(attempts, attempts->len - 1));
  gh_clock_fake_advance(alice->clock, (gint64)RETRY_WAIT_S * G_USEC_PER_SEC);
  OfferWait again = { &w.g, envelope, 2 };
  spin_until(offered_times, &again, "the same poll or vote retried on backoff");
  spin_until(retrying_status, &retrying, "the poll or vote retry unanswered");
  w.g.close_on_event = FALSE;
  app_restart(alice);
  StoredWait stored = { &w.g, envelope };
  spin_until(relay_stored, &stored, "the same poll or vote resumed after restart");
  spin_until(sent, &retrying, "the relay accepted the resumed poll or vote");
  world_down(&w);
}

typedef struct {
  App *app;
  const gchar *group_id;
  const gchar *poll_id;
} WorkerPollWait;

static gboolean
worker_poll_counted(gpointer data)
{
  WorkerPollWait *wait = data;
  GhMlsPoll *poll = gh_mls_service_lookup_poll(wait->app->service, wait->group_id, wait->poll_id);
  return poll && gh_mls_poll_get_option(poll, 0)->votes == 1;
}

/* Polls and votes use inner kinds 1068 and 1018, not the kind-9 text path.
 * Restart through the service's real store/model wiring, not a hand-filled
 * in-memory conversation as the card tests do. */
static void
test_poll_restored_after_restart(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *group = create_group(alice, "Poll restore", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(group));
  g_autofree gchar *group_id = g_strdup(gh_mls_group_get_group_id(group));
  GhMlsGroup *gb = join(bob, ALICE);
  wait_live(gb);
  enable_mls_receive_probe(bob);
  g_assert_true(gh_store_exec(bob->store, "CREATE TRIGGER worker_poll BEFORE INSERT ON messages "
    "WHEN NEW.kind IN (1068,1018) BEGIN SELECT test_mls_receive_on_worker(); END", NULL));

  const gchar *labels[] = { "Coffee", "Tea" };
  g_autoptr(GError) error = NULL;
  g_autoptr(GhMessage) poll = gh_mls_service_create_poll(
    alice->service, group, "What to drink?", labels, G_N_ELEMENTS(labels),
    GH_MLS_POLL_SINGLE_CHOICE, 0, &error);
  g_assert_no_error(error);
  g_assert_nonnull(poll);
  GhMlsPoll *state = gh_mls_service_lookup_poll(
    alice->service, group_id, gh_message_get_rumor_id(poll));
  g_assert_nonnull(state);
  /* Separate publishes can arrive in either order. A voter who has
   * seen the poll has a committed definition before casting a vote. */
  wait_message(bob, room, "What to drink?");
  const gchar *choices[] = { gh_mls_poll_get_option(state, 0)->id };
  g_autoptr(GhMessage) vote = gh_mls_service_cast_vote(
    alice->service, group, gh_message_get_rumor_id(poll), choices, 1, &error);
  g_assert_no_error(error);
  g_assert_nonnull(vote);

  WorkerPollWait received = { bob, group_id, gh_message_get_rumor_id(poll) };
  spin_until(worker_poll_counted, &received, "the committed poll and vote on Bob's worker");
  g_assert_nonnull(find_message(bob, room, "What to drink?"));

  app_restart(alice);
  GhConversation *restored = gh_conversation_store_lookup(alice->model, room);
  g_assert_nonnull(restored);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(restored)), ==, 2);
  gboolean found_poll = FALSE, found_vote = FALSE;
  for (guint i = 0; i < 2; i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(G_LIST_MODEL(restored), i);
    found_poll |= gh_message_get_kind(message) == GH_MLS_POLL_KIND &&
                  g_strcmp0(gh_message_get_rumor_id(message),
                            gh_message_get_rumor_id(poll)) == 0;
    found_vote |= gh_message_get_kind(message) == GH_MLS_POLL_VOTE_KIND &&
                  g_strcmp0(gh_message_get_rumor_id(message),
                            gh_message_get_rumor_id(vote)) == 0;
  }
  g_assert_true(found_poll);
  g_assert_true(found_vote);
  world_down(&w);
}

/* M2: the same text sent to two groups within one second (the store clock
 * frozen here) is two messages: the inner events are tagged with their
 * group, and the store dedups within a group only. */
static void
test_same_text_two_groups(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_fake_clock = TRUE;
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *one = create_group(alice, "One", (const guint[]){ BOB }, 1);
  join(bob, ALICE);
  GhMlsGroup *two = create_group(alice, "Two", (const guint[]){ BOB }, 1);
  join(bob, ALICE);
  g_autofree gchar *room_one = g_strdup(gh_mls_group_get_room_id(one));
  g_autofree gchar *room_two = g_strdup(gh_mls_group_get_room_id(two));
  send_text(alice, one, "ok");
  send_text(alice, two, "ok");
  wait_message(bob, room_one, "ok");
  wait_message(bob, room_two, "ok");
  GhMessage *a = find_message(bob, room_one, "ok"), *b = find_message(bob, room_two, "ok");
  g_assert_cmpint(gh_message_get_created_at(a), ==, gh_message_get_created_at(b));
  g_assert_cmpstr(gh_message_get_rumor_id(a), !=, gh_message_get_rumor_id(b));
  /* Both are Alice's own messages in her two rooms too. */
  g_assert_nonnull(find_message(alice, room_one, "ok"));
  g_assert_nonnull(find_message(alice, room_two, "ok"));
  world_down(&w);
}


static gboolean
message_sent(gpointer data)
{
  return gh_message_get_status(data) == GH_MESSAGE_STATUS_SENT;
}

typedef struct {
  App *app;
  const gchar *group_id;
  const gchar *first_id;
  const gchar *last_id;
} StoredBurstWait;

static gboolean
stored_burst_reached(gpointer data)
{
  StoredBurstWait *wait = data;
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint(sqlite3_prepare_v2(gh_store_get_db(wait->app->store),
    "SELECT count(*) FROM messages m JOIN conversations c ON c.id = m.conversation_id "
    "WHERE c.backend = 3 AND c.backend_key = ? AND "
    "m.backend_msg_id IN (?, ?)", -1, &stmt, NULL), ==, SQLITE_OK);
  sqlite3_bind_text(stmt, 1, wait->group_id, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 2, wait->first_id, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 3, wait->last_id, -1, SQLITE_STATIC);
  g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
  guint count = (guint)sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);
  return count == 2;
}

/* nostrc-2lrz, review W24 M2: libmarmot dates a group's events strictly
 * after each other, within a bounded lead over the clock. A burst of
 * messages, then a Commit, through a group relay that refuses events dated
 * more than a minute ahead (relays do: strfry past 900 s, relayd past 600
 * s): every one is accepted, and Bob reads them all and follows the Commit. */
static void
test_burst_then_commit_accepted(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  w.g.max_future_seconds = 60;
  GhMlsGroup *ga = create_group(alice, "Burst", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  GhMlsGroup *gb = join(bob, ALICE);
  enum { BURST = 90 };
  g_autoptr(GhMessage) first_message = NULL;
  g_autoptr(GhMessage) last_message = NULL;
  for (guint i = 0; i < BURST; i++) {
    g_autofree gchar *text = g_strdup_printf("burst %u", i);
    if (i == 0 || i + 1 == BURST) {
      g_autoptr(GError) error = NULL;
      GhMessage *message = gh_mls_service_send(alice->service, ga, text, &error);
      g_assert_no_error(error);
      g_assert_nonnull(message);
      if (i == 0)
        first_message = message;
      else
        last_message = message;
    } else {
      send_text(alice, ga, text);
    }
  }
  spin_until(message_sent, last_message, "the last message of the burst sent");
  OpWait renamed = { 0 };
  gh_mls_service_update_metadata_async(alice->service, ga, "After the burst", NULL, NULL,
                                       on_changed, &renamed);
  change(alice, &renamed);
  g_assert_cmpuint(w.g.future_refused, ==, 0);
  NameWait bob_name = { gb, "After the burst" };
  spin_until(name_is, &bob_name, "Bob follows the Commit");
  StoredBurstWait received = { bob, gh_message_get_group_id(last_message),
                               gh_message_get_rumor_id(first_message),
                               gh_message_get_rumor_id(last_message) };
  spin_until(stored_burst_reached, &received, "Bob persisting both ends of the burst");
  world_down(&w);
}

static gboolean
is_admin(gpointer data)
{
  return gh_mls_group_get_is_admin(data);
}

/* Review W24 N5: libmarmot refuses a Commit it cannot date within a minute of
 * our clock (MARMOT_ERR_EVENT_RATE): right after applying another member's
 * Commit dated that far ahead, for about a second. Bob applies Alice's
 * rename only as a copy dated a day ahead (the genuine event withheld), and
 * renames at once: the service stages the change again a second later and
 * it goes through, with no error. The refusal needs Bob's rename in the
 * second he applied the copy, so the round repeats until one retry was seen. */
static void
test_change_retried_after_event_rate(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Rate", (const guint[]){ BOB }, 1);
  GhMlsGroup *gb = join(bob, ALICE);
  const gchar *admins[] = { hex[ALICE], hex[BOB], NULL };
  OpWait promoted = { 0 };
  gh_mls_service_set_admins_async(alice->service, ga, admins, NULL, on_changed, &promoted);
  change(alice, &promoted);
  spin_until(is_admin, gb, "Bob becoming an admin");

  guint before = gh_mls_service_test_rate_retries();
  for (guint round = 0; round < 5 && gh_mls_service_test_rate_retries() == before; round++) {
    g_autofree gchar *ahead_name = g_strdup_printf("Ahead %u", round);
    g_autofree gchar *bob_name = g_strdup_printf("Bob's %u", round);
    set_online(bob, FALSE);
    OpWait renamed = { 0 };
    gh_mls_service_update_metadata_async(alice->service, ga, ahead_name, NULL, NULL,
                                         on_changed, &renamed);
    change(alice, &renamed);
    WireStored *genuine = last_stored_445(&w.g);
    wire_relay_withhold(&w.g, genuine->id);
    g_autofree gchar *copy = resigned(genuine->json, real_now() + 24 * 3600);
    wire_relay_inject(&w.g, copy);
    set_online(bob, TRUE);
    NameWait applied = { gb, ahead_name };
    spin_until(name_is, &applied, "Bob applying the copy dated a day ahead");
    OpWait bob_renamed = { 0 };
    gh_mls_service_update_metadata_async(bob->service, gb, bob_name, NULL, NULL, on_changed,
                                         &bob_renamed);
    change(bob, &bob_renamed);
    NameWait seen = { ga, bob_name };
    spin_until(name_is, &seen, "Alice following Bob's rename");
  }
  g_assert_cmpuint(gh_mls_service_test_rate_retries(), >, before);
  world_down(&w);
}

/* §7.10 owner/admin: the creator makes Bob an admin; Bob then invites Carol,
 * who joins and reads. (With libmarmot >= 0.10.0 Carol's join checks every
 * leaf's account proof, the creator's included: this needs the creator's
 * enrollment, review B2.) */
static void
test_second_admin_invites(void)
{
  World w;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  wait_key_packages(&w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(alice, BOB);
  accept_contact(bob, CAROL);
  GhMlsGroup *ga = create_group(alice, "Admins", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  GhMlsGroup *gb = join(bob, ALICE);
  g_assert_false(gh_mls_group_get_is_admin(gb));

  const gchar *admins[] = { hex[ALICE], hex[BOB], NULL };
  OpWait promoted = { 0 };
  gh_mls_service_set_admins_async(alice->service, ga, admins, NULL, on_changed, &promoted);
  change(alice, &promoted);
  spin_until(is_admin, gb, "Bob becoming an admin");
  g_auto(GStrv) listed = gh_mls_group_dup_admins(gb);
  g_assert_cmpuint(g_strv_length(listed), ==, 2);

  /* Only members can be admins. */
  const gchar *stranger[] = { hex[STRANGER], NULL };
  OpWait refused = { 0 };
  gh_mls_service_set_admins_async(alice->service, ga, stranger, NULL, on_changed, &refused);
  spin_until(op_done, &refused, "the refused admin change");
  g_assert_error(refused.error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
  g_clear_error(&refused.error);

  const gchar *carol_only[] = { hex[CAROL], NULL };
  OpWait added = { 0 };
  gh_mls_service_add_members_async(bob->service, gb, carol_only, NULL, on_changed, &added);
  change(bob, &added);
  GhMlsGroup *gc = join(carol, BOB);
  wait_members(ga, 3);
  send_text(carol, gc, "invited by bob");
  wait_message(alice, room, "invited by bob");
  wait_message(bob, room, "invited by bob");
  world_down(&w);
}



/* ---- Catch-up across missed Commits (re-review N1, N2) ------------------------------- */

/* Bob misses k Commits with a message in each new epoch; the relay then
 * gives him that backlog newest first (every event withheld and released in
 * that order, the first Commit last, so the order does not depend on
 * events sharing a second): one catch-up must read every message and end at
 * Alice's epoch. Before re-review N1 the nested retry crashed; before N2
 * events four or more epochs ahead were dropped as junk. */
static void
run_catch_up(guint k)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Catch-up", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  GhMlsGroup *gb = join(bob, ALICE);
  wait_live(gb);
  gint base = (gint)gh_mls_group_get_unreadable(gb);

  set_online(bob, FALSE);
  w.g.withhold_new = TRUE;
  g_autoptr(GPtrArray) backlog = g_ptr_array_new_with_free_func(g_free);  /* c1 m1 c2 m2 ... */
  g_autoptr(GPtrArray) texts = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 1; i <= k; i++) {
    g_autofree gchar *name = g_strdup_printf("Epoch %u", i);
    rename_group(alice, ga, name);
    g_ptr_array_add(backlog, g_strdup(last_stored_445(&w.g)->id));
    gchar *text = g_strdup_printf("in epoch %u", i);
    send_text(alice, ga, text);
    StatusWait done = { alice, room, text };
    spin_until(sent, &done, "a message of the next epoch sent");
    g_ptr_array_add(backlog, g_strdup(last_stored_445(&w.g)->id));
    g_ptr_array_add(texts, text);
  }
  w.g.withhold_new = FALSE;
  set_online(bob, TRUE);
  wait_live(gb);
  for (guint i = backlog->len; i > 1; i--)
    wire_relay_release(&w.g, g_ptr_array_index(backlog, i - 1));   /* newest first */
  wait_unreadable(gb, base + (gint)(2 * k - 1));   /* k-1 Commits, k messages */
  wire_relay_release(&w.g, g_ptr_array_index(backlog, 0));        /* the first Commit */
  for (guint i = 0; i < texts->len; i++)
    wait_text(bob, room, g_ptr_array_index(texts, i));
  wait_epoch(gb, (gint)gh_mls_group_get_epoch(ga));
  g_autofree gchar *last = g_strdup_printf("Epoch %u", k);
  g_assert_cmpstr(gh_mls_group_get_name(gb), ==, last);
  g_assert_cmpint(gh_mls_group_get_unreadable(gb), ==, base);
  send_text(alice, ga, "after the catch-up");
  wait_message(bob, room, "after the catch-up");
  world_down(&w);
}

static void test_catch_up_2(void) { run_catch_up(2); }
static void test_catch_up_4(void) { run_catch_up(4); }
static void test_catch_up_5(void) { run_catch_up(5); }

/* ---- Large backlogs (nostrc-cpwf, nostrc-kzun) ------------------------------------------ */

typedef struct {
  App *app;
  const gchar *room;
  GPtrArray *texts;
  guint next;            /* number of distinct backlog bodies persisted */
} TextsWait;

static gboolean
history_incomplete(gpointer data)
{
  return gh_mls_group_get_history_incomplete(data);
}

static gboolean
texts_listed(gpointer data)
{
  TextsWait *wait = data;
  g_assert_true(g_str_has_prefix(wait->room, GH_MESSAGE_MLS_ROOM_PREFIX));
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint(sqlite3_prepare_v2(gh_store_get_db(wait->app->store),
    "SELECT count(DISTINCT m.body) FROM messages m "
    "JOIN conversations c ON c.id = m.conversation_id "
    "WHERE c.backend = 3 AND c.backend_key = ? AND m.body LIKE 'backlog %'",
    -1, &stmt, NULL), ==, SQLITE_OK);
  sqlite3_bind_text(stmt, 1, wait->room + strlen(GH_MESSAGE_MLS_ROOM_PREFIX),
                    -1, SQLITE_STATIC);
  g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
  wait->next = (guint)sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);
  return wait->next >= wait->texts->len;
}

typedef struct {
  App *app;
  const gchar *room;
  const gchar *text;
} StoredTextWait;

static gboolean
text_stored(gpointer data)
{
  StoredTextWait *wait = data;
  g_assert_true(g_str_has_prefix(wait->room, GH_MESSAGE_MLS_ROOM_PREFIX));
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint(sqlite3_prepare_v2(gh_store_get_db(wait->app->store),
    "SELECT EXISTS(SELECT 1 FROM messages m "
    "JOIN conversations c ON c.id = m.conversation_id "
    "WHERE c.backend = 3 AND c.backend_key = ? AND m.body = ?)",
    -1, &stmt, NULL), ==, SQLITE_OK);
  sqlite3_bind_text(stmt, 1, wait->room + strlen(GH_MESSAGE_MLS_ROOM_PREFIX),
                    -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 2, wait->text, -1, SQLITE_STATIC);
  g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
  gboolean found = sqlite3_column_int(stmt, 0) != 0;
  sqlite3_finalize(stmt);
  return found;
}

#define wait_stored_text(app_, room_, text_) \
  G_STMT_START { StoredTextWait w_ = { (app_), (room_), (text_) }; \
                 spin_until(text_stored, &w_, "message stored"); } G_STMT_END

typedef struct {
  WireRelay *relay;
  const gchar *h;
  guint from;            /* relay->stored index the count starts at */
  guint count;
} StoredCount;

static guint
group_stored(WireRelay *relay, const gchar *h, guint from)
{
  guint n = 0;
  for (guint i = from; i < relay->stored->len; i++) {
    WireStored *stored = g_ptr_array_index(relay->stored, i);
    if (nostr_event_get_kind(stored->event) == 445 && g_strcmp0(h_of(stored), h) == 0)
      n++;
  }
  return n;
}

static gboolean
stored_reached(gpointer data)
{
  StoredCount *wait = data;
  return group_stored(wait->relay, wait->h, wait->from) >= wait->count;
}

typedef struct {
  GPtrArray *texts;      /* every message of the backlog */
  GPtrArray *ids;        /* its kind 445s on the relay, in the order they were made */
  gchar *first_commit;
} Backlog;

static void
backlog_clear(Backlog *backlog)
{
  g_ptr_array_unref(backlog->texts);
  g_ptr_array_unref(backlog->ids);
  g_free(backlog->first_commit);
}

/* While Bob is offline, Alice sends @before messages in the current epoch,
 * then @commits Commits (renames) each followed by @per_epoch messages. Each
 * event is stored by the relay before the next is made, so ids is in the
 * order the events were made. */
static void
make_backlog(World *w, App *alice, GhMlsGroup *ga, const gchar *h, guint before,
             guint commits, guint per_epoch, Backlog *out)
{
  out->texts = g_ptr_array_new_with_free_func(g_free);
  out->ids = g_ptr_array_new_with_free_func(g_free);
  out->first_commit = NULL;
  StoredCount wait = { &w->g, h, w->g.stored->len, 0 };
  guint n = 0;
  for (guint c = 0; c <= commits; c++) {
    if (c > 0) {
      g_autofree gchar *name = g_strdup_printf("Backlog %u", c);
      rename_group(alice, ga, name);
      wait.count++;
      spin_until(stored_reached, &wait, "the Commit stored");
      if (c == 1)
        out->first_commit = g_strdup(last_stored_445(&w->g)->id);
    }
    for (guint i = 0; i < (c == 0 ? before : per_epoch); i++) {
      gchar *text = g_strdup_printf("backlog %u", n++);
      send_text(alice, ga, text);
      g_ptr_array_add(out->texts, text);
      /* One at a time: publishes are asynchronous, and the relay's arrival
       * order must be the sender's ratchet order (re-signed dates follow it). */
      wait.count++;
      spin_until(stored_reached, &wait, "the message stored");
    }
  }
  for (guint i = wait.from; i < w->g.stored->len; i++) {
    WireStored *stored = g_ptr_array_index(w->g.stored, i);
    if (nostr_event_get_kind(stored->event) == 445 && g_strcmp0(h_of(stored), h) == 0)
      g_ptr_array_add(out->ids, g_strdup(stored->id));
  }
  g_assert_cmpuint(out->ids->len, ==, before + commits * (per_epoch + 1));
}

static WireStored *
stored_by_id(WireRelay *relay, const gchar *id)
{
  for (guint i = 0; i < relay->stored->len; i++)
    if (g_str_equal(((WireStored *)g_ptr_array_index(relay->stored, i))->id, id))
      return g_ptr_array_index(relay->stored, i);
  g_assert_not_reached();
}

static void
assert_order_inspection_read_only(App *app, GhMlsGroup *group, Backlog *backlog)
{
  Marmot *m = gh_mls_service_get_marmot(app->service);
  const gchar *hex = gh_mls_group_get_group_id(group);
  g_autofree guint8 *bytes = g_malloc(strlen(hex) / 2);
  g_assert_true(nostr_hex2bin(bytes, hex, strlen(hex) / 2));
  MarmotGroupId gid = { .data = bytes, .len = strlen(hex) / 2 };
  const gchar *labels[] = { "mls_group", "mls_group_parent" };
  uint8_t *before[2] = { NULL, NULL };
  size_t len[2] = { 0, 0 };
  MarmotError errors[2];
  for (guint i = 0; i < 2; i++)
    errors[i] = m->storage->mls_load(m->storage->ctx, labels[i], gid.data, gid.len,
                                    &before[i], &len[i]);
  guint seen = 0;
  MarmotMessageOrder previous = { 0 };
  for (guint i = 0; i < backlog->ids->len; i++) {
    const gchar *json = stored_by_id(&app->world->g, g_ptr_array_index(backlog->ids, i))->json;
    MarmotMessageOrder order;
    if (marmot_inspect_message_order(m, &gid, json, &order) != MARMOT_OK)
      continue; /* the Commit is not an application */
    MarmotMessageOrder again;
    g_assert_cmpint(marmot_inspect_message_order(m, &gid, json, &again), ==, MARMOT_OK);
    g_assert_cmpmem(&again, sizeof(again), &order, sizeof(order));
    if (seen++) {
      g_assert_cmpuint(order.sender_leaf, ==, previous.sender_leaf);
      g_assert_cmpuint(order.epoch, ==, previous.epoch);
      g_assert_cmpuint(order.generation, ==, previous.generation + 1);
    }
    previous = order;
  }
  g_assert_cmpuint(seen, ==, 80);
  for (guint i = 0; i < 2; i++) {
    uint8_t *after = NULL;
    size_t after_len = 0;
    g_assert_cmpint(m->storage->mls_load(m->storage->ctx, labels[i], gid.data, gid.len,
                                         &after, &after_len), ==, errors[i]);
    g_assert_cmpmem(before[i], len[i], after, after_len);
    if (before[i]) sodium_memzero(before[i], len[i]);
    if (after) sodium_memzero(after, after_len);
    free(before[i]);
    free(after);
  }
}

/* A relay may interleave equal-second events arbitrarily. Reversing its
 * arrival order is not sender-generation ordering: 80 exceeds the retained
 * skipped-key window of 32. Run both in the joined epoch and beyond a Commit. */
static void
test_same_second_generations(gconstpointer data)
{
  guint scenario = GPOINTER_TO_UINT(data);
  guint commits = scenario ? 1 : 0;
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Same second", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  g_autofree gchar *h = g_strdup(h_of(last_stored_445(&w.g)));
  join(bob, ALICE);
  gh_clock_unref(bob->clock);
  bob->clock = gh_clock_new_fake(g_get_real_time() + (gint64)24 * 3600 * G_USEC_PER_SEC);
  app_restart(bob);
  GhMlsGroup *gb = gh_mls_service_lookup(bob->service, room);
  wait_live(gb);
  set_online(bob, FALSE);
  w.g.withhold_new = TRUE;
  Backlog backlog;
  make_backlog(&w, alice, ga, h, commits ? 0 : 80, commits, 80, &backlog);
  assert_order_inspection_read_only(alice, ga, &backlog);
  StoredCount tail = { &w.g, h, w.g.stored->len, 1 };
  send_text(alice, ga, "same-second tail");
  /* Publish completion, not a guessed delay. */
  wait_stored_text(alice, room, "same-second tail");
  spin_until(stored_reached, &tail, "tail at relay");
  g_autofree gchar *tail_json = g_strdup(last_stored_445(&w.g)->json);
  w.g.withhold_new = FALSE;
  w.g.same_second_insertion_order = TRUE;
  gint64 second = real_now() + 5;
  for (guint i = 0; i < backlog.ids->len; i++) {
    if (scenario == 2 && i == 0)
      continue; /* place the Commit in the middle of its equal-second apps */
    if (scenario == 2 && i == 41) {
      g_autofree gchar *commit = resigned(stored_by_id(&w.g, backlog.first_commit)->json, second);
      wire_relay_inject(&w.g, commit);
    }
    g_autofree gchar *copy = resigned(stored_by_id(&w.g, g_ptr_array_index(backlog.ids, i))->json,
                                      second);
    wire_relay_inject(&w.g, copy);
  }
  g_autofree gchar *copy = resigned(tail_json, second + 1);
  wire_relay_inject(&w.g, copy);
  set_online(bob, TRUE);
  wait_stored_text(bob, room, "same-second tail");
  wait_live(gb);
  TextsWait all = { bob, room, backlog.texts, 0 };
  g_assert_true(texts_listed(&all));
  backlog_clear(&backlog);
  world_down(&w);
}

/* REQs for kind 445 that page backwards (carry until). */
static guint
paged_reqs(WireRelay *relay)
{
  guint n = 0;
  for (guint i = 0; i < relay->frames->len; i++) {
    WireFrame *frame = g_ptr_array_index(relay->frames, i);
    if (frame->inbound && g_str_has_prefix(frame->text, "[\"REQ\"") &&
        strstr(frame->text, "445") && strstr(frame->text, "\"until\":"))
      n++;
  }
  return n;
}

/* nostrc-cpwf: the group relay caps every REQ's stored answer at 50 (strfry
 * does at 500, whatever the REQ's limit) and Bob, offline, missed 303
 * events: 100 messages of his epoch, then 3 Commits spread over 200 more
 * messages. The relay answers newest first, so the Commit that opens the
 * next epoch is in the oldest part, which a single REQ never gets. Bob's
 * catch-up pages backwards with until, per relay, while the live REQ stays
 * open: every message read, Alice's epoch, nothing held, the cursor past the
 * backlog, and a live message after it. (The backlog is re-signed three
 * events per second, oldest first, so that a relay page never fits in one
 * second; Bob's clock runs a day ahead so those dates are in his past.) */
static void
test_catch_up_past_relay_cap(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  w.g.max_limit = 50;
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Capped", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  g_autofree gchar *h = g_strdup(h_of(last_stored_445(&w.g)));
  join(bob, ALICE);
  gh_clock_unref(bob->clock);
  bob->clock = gh_clock_new_fake(g_get_real_time() + (gint64)24 * 3600 * G_USEC_PER_SEC);
  app_restart(bob);
  GhMlsGroup *gb = gh_mls_service_lookup(bob->service, room);
  wait_live(gb);
  gint base = (gint)gh_mls_group_get_unreadable(gb);

  set_online(bob, FALSE);
  w.g.withhold_new = TRUE;                  /* served only as re-signed below */
  Backlog backlog;
  make_backlog(&w, alice, ga, h, 100, 3, 66, &backlog);
  w.g.withhold_new = FALSE;
  gint64 start = real_now() + 5, newest = 0;
  for (guint i = 0; i < backlog.ids->len; i++) {
    newest = start + i / 3;
    g_autofree gchar *copy = resigned(stored_by_id(&w.g, g_ptr_array_index(backlog.ids, i))->json,
                                      newest);
    wire_relay_inject(&w.g, copy);
  }
  guint paged_before = paged_reqs(&w.g);

  set_online(bob, TRUE);
  TextsWait all = { bob, room, backlog.texts, 0 };
  spin_until(texts_listed, &all, "every message of the backlog");
  wait_epoch(gb, (gint)gh_mls_group_get_epoch(ga));
  g_assert_cmpstr(gh_mls_group_get_name(gb), ==, "Backlog 3");
  wait_live(gb);
  /* Nothing of the backlog is held (applied oldest first). The join's own
   * Add Commit, of its second, may still be: it ages out once the group's
   * epoch is GH_MLS_SERVICE_JUNK_AFTER_EPOCHS past it, and never holds the
   * cursor back meanwhile. */
  g_assert_cmpint(base, <=, 1);
  g_assert_cmpint(gh_mls_group_get_unreadable(gb), <=, base);
  CursorWait moved = { gb, newest };
  spin_until(cursor_reached, &moved, "the cursor past the backlog");
  /* 303 events at 50 a page: the live answer and at least five older pages. */
  g_assert_cmpuint(paged_reqs(&w.g) - paged_before, >=, 5);
  send_text(alice, ga, "after the capped catch-up");
  wait_stored_text(bob, room, "after the capped catch-up");   /* the live REQ */
  backlog_clear(&backlog);
  world_down(&w);
}


/* Review B3: two group relays, each capped at 50 and each holding part of
 * a 303-event backlog: a third only on g, a third only on h, a third on
 * both. The scope deduplicates across relays, so neither relay's share is
 * the whole backlog nor a contiguous part of it. Applied oldest first as one
 * set once both relays have paged it (not one relay's share at a time),
 * every message is read, and the cursor passes the backlog. */
static void
test_catch_up_two_relays_partial(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  w.g.max_limit = 50;
  w.h.max_limit = 50;
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  const gchar *relays[] = { w.g.url, w.h.url, NULL };
  GhMlsGroup *ga = create_group_on(alice, "Two relays", relays, (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  join(bob, ALICE);
  /* g asks for AUTH before it stores a publish: the Add Commit may be on h first. */
  WireStored *any = last_stored_445(&w.g) ? last_stored_445(&w.g) : last_stored_445(&w.h);
  g_assert_nonnull(any);
  g_autofree gchar *h = g_strdup(h_of(any));
  gh_clock_unref(bob->clock);
  bob->clock = gh_clock_new_fake(g_get_real_time() + (gint64)24 * 3600 * G_USEC_PER_SEC);
  app_restart(bob);
  GhMlsGroup *gb = gh_mls_service_lookup(bob->service, room);
  wait_live(gb);
  gint base = (gint)gh_mls_group_get_unreadable(gb);   /* the join's own Add Commit */

  set_online(bob, FALSE);
  w.g.withhold_new = TRUE;                  /* served only as re-signed below */
  w.h.withhold_new = TRUE;
  StoredCount on_h = { &w.h, h, w.h.stored->len, 0 };
  Backlog backlog;
  make_backlog(&w, alice, ga, h, 100, 3, 66, &backlog);
  on_h.count = backlog.ids->len;            /* h has every original too, withheld */
  spin_until(stored_reached, &on_h, "the backlog stored on h");
  w.g.withhold_new = FALSE;
  w.h.withhold_new = FALSE;
  gint64 start = real_now() + 5, newest = 0;
  for (guint i = 0; i < backlog.ids->len; i++) {
    newest = start + i / 3;
    g_autofree gchar *copy = resigned(stored_by_id(&w.g, g_ptr_array_index(backlog.ids, i))->json,
                                      newest);
    if (i % 3 != 1)
      wire_relay_inject(&w.g, copy);
    if (i % 3 != 0)
      wire_relay_inject(&w.h, copy);
  }

  /* Force scope seen-set eviction while the group buffer still owns the ids. */
  gh_relay_scope_test_set_seen_limit(2);
  gh_mls_service_set_backfill_limit(bob->service, 350, 0);
  set_online(bob, TRUE);
  TextsWait all = { bob, room, backlog.texts, 0 };
  spin_until(texts_listed, &all, "every message of the backlog");
  wait_epoch(gb, (gint)gh_mls_group_get_epoch(ga));
  g_assert_cmpstr(gh_mls_group_get_name(gb), ==, "Backlog 3");
  wait_live(gb);
  g_assert_false(gh_mls_group_get_history_incomplete(gb));
  g_assert_cmpint(gh_mls_group_get_unreadable(gb), <=, base);   /* nothing of the backlog */
  CursorWait moved = { gb, newest };
  spin_until(cursor_reached, &moved, "the cursor past the backlog");
  g_assert_cmpuint(paged_reqs(&w.g), >=, 3);   /* each relay held about 200: paged */
  g_assert_cmpuint(paged_reqs(&w.h), >=, 3);
  send_text(alice, ga, "after the two-relay catch-up");
  wait_stored_text(bob, room, "after the two-relay catch-up");
  gh_relay_scope_test_set_seen_limit(0);
  backlog_clear(&backlog);
  world_down(&w);
}

/* Review B4: the stored backfill is bounded. Bob keeps at most 60 events
 * at once and comes back to 100: at the 60th his relay stops paging and
 * counts as answered-incomplete ("history-incomplete", reported honestly),
 * what is stored is applied, the rest of that connection is read as it
 * comes, the read cursor does not move past the gap, and the group keeps
 * reading live messages. The next subscription with room enough completes
 * and only then moves the cursor. (Messages older than the part applied may
 * stay unreadable: the sender's ratchet has moved past libmarmot's window.
 * The default bound is what one honest paging round can deliver.) Dates are
 * re-signed three per second, Bob's clock a day ahead, as in
 * catch-up-past-relay-cap. */
static void
test_backfill_store_bounded(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Bounded", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  g_autofree gchar *h = g_strdup(h_of(last_stored_445(&w.g)));
  join(bob, ALICE);
  gh_clock_unref(bob->clock);
  bob->clock = gh_clock_new_fake(g_get_real_time() + (gint64)24 * 3600 * G_USEC_PER_SEC);
  app_restart(bob);
  GhMlsGroup *gb = gh_mls_service_lookup(bob->service, room);
  wait_live(gb);
  g_assert_false(gh_mls_group_get_history_incomplete(gb));
  gint64 before = gh_mls_group_get_cursor(gb);

  set_online(bob, FALSE);
  w.g.withhold_new = TRUE;                  /* served only as re-signed below */
  Backlog backlog;
  make_backlog(&w, alice, ga, h, 100, 0, 0, &backlog);
  w.g.withhold_new = FALSE;
  gint64 start = real_now() + 5, newest = 0;
  for (guint i = 0; i < backlog.ids->len; i++) {
    newest = start + i / 3;
    g_autofree gchar *copy = resigned(stored_by_id(&w.g, g_ptr_array_index(backlog.ids, i))->json,
                                      newest);
    wire_relay_inject(&w.g, copy);
  }
  gh_mls_service_set_backfill_limit(bob->service, 60, 0);
  set_online(bob, TRUE);
  spin_until(history_incomplete, gb, "the backfill reported incomplete");
  wait_live(gb);
  send_text(alice, ga, "live after the bounded backfill");
  wait_stored_text(bob, room, "live after the bounded backfill");
  g_assert_true(gh_mls_group_get_history_incomplete(gb));
  g_assert_cmpint(gh_mls_group_get_cursor(gb), ==, before);   /* the gap is asked again */
  /* The newest were applied, and no more than the bound: the store is asked,
   * not the room. The room is a window of its newest 30 by (created_at, rumor
   * id), and Alice's backlog shares a second or a few, so "backlog 99" may lie
   * outside it while stored (nostrc-gofet.12). The older 40 arrive after the
   * flush, behind libmarmot's window of skipped keys: unreadable. */
  StoredTextWait newest_applied = { bob, room, "backlog 99" };
  g_assert_true(text_stored(&newest_applied));
  TextsWait applied = { bob, room, backlog.texts, 0 };
  texts_listed(&applied);
  g_assert_cmpuint(applied.next, ==, 60);

  /* The next subscription, with room enough, completes, and only then does
   * the cursor move (past the backlog). */
  gh_mls_service_set_backfill_limit(bob->service, 0, 0);
  set_online(bob, FALSE);
  set_online(bob, TRUE);
  CursorWait moved = { gb, newest };
  spin_until(cursor_reached, &moved, "the cursor moving after a complete backfill");
  g_assert_false(gh_mls_group_get_history_incomplete(gb));
  backlog_clear(&backlog);
  world_down(&w);
}

/* Release the late relay only after the fast relay has applied its round.
 * The fast relay advances to generation 30. The late relay has generations
 * 0..29 and 31..39, still recoverable if processed in MLS order. Reading
 * 39 first (its older envelope date) would erase the first skipped keys. */
static void
test_late_relay_retained_generations(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  const gchar *relays[] = { w.g.url, w.h.url, NULL };
  GhMlsGroup *ga = create_group_on(alice, "Late", relays, (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  join(bob, ALICE);
  GhMlsGroup *gb = gh_mls_service_lookup(bob->service, room);
  wait_live(gb);
  WireStored *first = last_stored_445(&w.g);
  g_assert_nonnull(first);
  g_autofree gchar *h = g_strdup(h_of(first));

  set_online(bob, FALSE);
  w.g.withhold_new = w.h.withhold_new = TRUE;
  Backlog backlog;
  make_backlog(&w, alice, ga, h, 40, 0, 0, &backlog);
  w.g.withhold_new = w.h.withhold_new = FALSE;
  const gint64 at = real_now() + 4;
  for (guint i = 0; i < backlog.ids->len; ++i) {
    const gchar *original = stored_by_id(&w.g, backlog.ids->pdata[i])->json;
    g_autofree gchar *copy = resigned(original, i == 39 ? at - 1 : at + i / 10);
    wire_relay_inject(i == 30 ? &w.g : &w.h, copy);
    if (i == 30)
      wire_relay_inject(&w.h, copy); /* exact duplicate across both relays */
  }
  w.h.late_kind = MARMOT_KIND_GROUP_MESSAGE;
  set_online(bob, TRUE);
  wait_stored_text(bob, room, "backlog 30");
  StoredTextWait older = { bob, room, "backlog 0" };
  g_assert_false(text_stored(&older));

  w.h.late_kind = 0;
  for (guint i = 0; i < w.h.connections->len; ++i) {
    SoupWebsocketConnection *connection = w.h.connections->pdata[i];
    if (soup_websocket_connection_get_state(connection) != SOUP_WEBSOCKET_STATE_OPEN)
      continue;
    GHashTableIter it;
    gpointer id, filters;
    g_hash_table_iter_init(&it, wire_subs(connection));
    while (g_hash_table_iter_next(&it, &id, &filters))
      if (wire_filters_want_kind(filters, MARMOT_KIND_GROUP_MESSAGE))
        wire_answer_req(&w.h, connection, id, filters);
  }
  TextsWait all = { bob, room, backlog.texts, 0 };
  spin_until(texts_listed, &all, "the fast and late relay messages persisted");
  wait_live(gb);
  sqlite3_stmt *duplicate = NULL;
  g_assert_cmpint(sqlite3_prepare_v2(gh_store_get_db(bob->store),
    "SELECT count(*) FROM messages m JOIN conversations c ON c.id = m.conversation_id "
    "WHERE c.backend = 3 AND c.backend_key = ? AND m.body = 'backlog 30'",
    -1, &duplicate, NULL), ==, SQLITE_OK);
  sqlite3_bind_text(duplicate, 1, room + strlen(GH_MESSAGE_MLS_ROOM_PREFIX), -1, SQLITE_STATIC);
  g_assert_cmpint(sqlite3_step(duplicate), ==, SQLITE_ROW);
  g_assert_cmpint(sqlite3_column_int(duplicate, 0), ==, 1);
  sqlite3_finalize(duplicate);
  backlog_clear(&backlog);
  world_down(&w);
}

/* Final review N1 (probe P4): a group on relays g and h; Bob misses 60
 * messages. h serves all but the newest; g, capped at 50, is the only one
 * serving the newest, and then never answers its until page. (Re-signed
 * three per second in the recent past, in the sender's order.) Once h has
 * finished and g has been silent for the quiet period (1 s here), g is
 * given up as incomplete: the stored backlog of both is applied, a live
 * message Alice sends while g's page is out is read, the cursor holds (g
 * never answered) and history-incomplete says so. */
static void
test_stalled_relay_given_up(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  w.g.max_limit = 50;
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  const gchar *relays[] = { w.g.url, w.h.url, NULL };
  GhMlsGroup *ga = create_group_on(alice, "Stalled", relays, (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  join(bob, ALICE);
  WireStored *any = last_stored_445(&w.g) ? last_stored_445(&w.g) : last_stored_445(&w.h);
  g_assert_nonnull(any);
  g_autofree gchar *h = g_strdup(h_of(any));
  GhMlsGroup *gb = gh_mls_service_lookup(bob->service, room);
  wait_live(gb);
  gint64 before = gh_mls_group_get_cursor(gb);
  gh_mls_service_set_backfill_quiet(bob->service, 1000);

  set_online(bob, FALSE);
  w.g.withhold_new = TRUE;                  /* served only as re-signed below */
  w.h.withhold_new = TRUE;
  StoredCount on_h = { &w.h, h, w.h.stored->len, 0 };
  Backlog backlog;
  make_backlog(&w, alice, ga, h, 60, 0, 0, &backlog);
  on_h.count = backlog.ids->len;
  spin_until(stored_reached, &on_h, "the backlog stored on h");
  w.g.withhold_new = FALSE;
  w.h.withhold_new = FALSE;
  /* In the recent past, inside Bob's overlap: the live message below must
   * not be dated before the backlog it follows. */
  gint64 start = real_now() - 25;
  for (guint i = 0; i < backlog.ids->len; i++) {
    g_autofree gchar *copy = resigned(stored_by_id(&w.g, g_ptr_array_index(backlog.ids, i))->json,
                                      start + i / 3);
    wire_relay_inject(&w.g, copy);
    if (i + 1 < backlog.ids->len)
      wire_relay_inject(&w.h, copy);          /* the newest only on g */
  }
  w.g.stall_pages = TRUE;

  set_online(bob, TRUE);
  wait_for_count(&w.g.stalled_reqs, 1);      /* g's page is out, and never answered */
  send_text(alice, ga, "live while g stalls");
  TextsWait all = { bob, room, backlog.texts, 0 };
  spin_until(texts_listed, &all, "every message of the backlog");
  wait_stored_text(bob, room, "live while g stalls");
  spin_until(history_incomplete, gb, "g given up as incomplete");
  wait_live(gb);
  g_assert_cmpint(gh_mls_group_get_cursor(gb), ==, before);   /* g never answered */
  send_text(alice, ga, "live after g was given up");
  wait_stored_text(bob, room, "live after g was given up");
  backlog_clear(&backlog);
  world_down(&w);
}

/* nostrc-iihf (w21-mls-prereqs closing review M1, P5): a busy group whose
 * stalled relay carries the live traffic. g answers the live REQ, then never
 * answers its older page; h has the backlog but serves nothing new, so every
 * live message arrives through g first. Live events must not restart g's
 * quiet period: with a 1 s quiet period and one message every 250 ms for
 * 5 s, the first live message is read while the burst is still going (it
 * used to wait until 1 s after the burst ended). */
typedef struct {
  App *alice;
  GhMlsGroup *group;
  guint sent;
  guint total;
} Burst;

static gboolean
burst_tick(gpointer data)
{
  Burst *burst = data;
  g_autofree gchar *text = g_strdup_printf("burst %u", burst->sent);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhMessage) message = gh_mls_service_send(burst->alice->service, burst->group, text,
                                                     &error);
  g_assert_no_error(error);
  burst->sent++;
  return burst->sent < burst->total ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

static void
test_busy_group_stalled_relay(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  w.g.max_limit = 50;
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  const gchar *relays[] = { w.g.url, w.h.url, NULL };
  GhMlsGroup *ga = create_group_on(alice, "Busy", relays, (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  join(bob, ALICE);
  WireStored *any = last_stored_445(&w.g) ? last_stored_445(&w.g) : last_stored_445(&w.h);
  g_assert_nonnull(any);
  g_autofree gchar *h = g_strdup(h_of(any));
  GhMlsGroup *gb = gh_mls_service_lookup(bob->service, room);
  wait_live(gb);
  gh_mls_service_set_backfill_quiet(bob->service, 1000);

  /* A backlog past g's cap of 50, so g pages; h has all but the newest. */
  set_online(bob, FALSE);
  w.g.withhold_new = TRUE;
  w.h.withhold_new = TRUE;
  StoredCount on_h = { &w.h, h, w.h.stored->len, 0 };
  Backlog backlog;
  make_backlog(&w, alice, ga, h, 60, 0, 0, &backlog);
  on_h.count = backlog.ids->len;
  spin_until(stored_reached, &on_h, "the backlog stored on h");
  w.g.withhold_new = FALSE;
  w.h.withhold_new = FALSE;
  gint64 start = real_now() - 25;
  for (guint i = 0; i < backlog.ids->len; i++) {
    g_autofree gchar *copy = resigned(stored_by_id(&w.g, g_ptr_array_index(backlog.ids, i))->json,
                                      start + i / 3);
    wire_relay_inject(&w.g, copy);
    if (i + 1 < backlog.ids->len)
      wire_relay_inject(&w.h, copy);          /* the newest only on g: g holds the flush */
  }
  w.g.stall_pages = TRUE;                    /* g's older page is never answered */
  w.h.withhold_new = TRUE;                   /* the live traffic comes through g */

  set_online(bob, TRUE);
  wait_for_count(&w.g.stalled_reqs, 1);
  Burst burst = { alice, ga, 0, 20 };
  guint source = g_timeout_add(250, burst_tick, &burst);
  wait_stored_text(bob, room, "burst 0");
  g_assert_cmpuint(burst.sent, <, burst.total);   /* read while the group is still busy */
  if (burst.sent < burst.total)
    g_source_remove(source);
  TextsWait all = { bob, room, backlog.texts, 0 };
  spin_until(texts_listed, &all, "every message of the backlog");
  g_assert_true(gh_mls_group_get_history_incomplete(gb));   /* g given up, cursor held */
  backlog_clear(&backlog);
  world_down(&w);
}

/* nostrc-kzun (after nostrc-dha5): a backlog of more than 200 kind 445s in
 * one stored answer -- 249 messages across 3 Commits, the first Commit
 * withheld and released last, as run_catch_up() does -- reaches the service
 * complete: all 251 served events are held at once (GNostrSubscription's old
 * 200-event queue dropped the oldest of such a burst), then every message
 * is read, the epochs match, nothing is left unreadable and the cursor
 * passes the backlog. (Re-signed three per second, oldest first, with Bob's
 * clock a day ahead, as in catch-up-past-relay-cap: libmarmot keeps 32
 * skipped keys per sender, and a relay's order inside one second is not the
 * sender's, so more than that in one second cannot be read in any order.) */
static void
test_catch_up_over_200(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Over 200", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  g_autofree gchar *h = g_strdup(h_of(last_stored_445(&w.g)));
  join(bob, ALICE);
  gh_clock_unref(bob->clock);
  bob->clock = gh_clock_new_fake(g_get_real_time() + (gint64)24 * 3600 * G_USEC_PER_SEC);
  app_restart(bob);
  GhMlsGroup *gb = gh_mls_service_lookup(bob->service, room);
  wait_live(gb);
  gint base = (gint)gh_mls_group_get_unreadable(gb);

  set_online(bob, FALSE);
  w.g.withhold_new = TRUE;                  /* served only as re-signed below */
  Backlog backlog;
  make_backlog(&w, alice, ga, h, 0, 3, 83, &backlog);
  gint64 start = real_now() + 5, newest = 0;
  g_autofree gchar *first_commit = NULL;
  for (guint i = 0; i < backlog.ids->len; i++) {
    const gchar *id = g_ptr_array_index(backlog.ids, i);
    gboolean first = g_str_equal(id, backlog.first_commit);
    newest = start + i / 3;
    g_autofree gchar *copy = resigned(stored_by_id(&w.g, id)->json, newest);
    w.g.withhold_new = first;               /* the first Commit comes last */
    wire_relay_inject(&w.g, copy);
    if (first)
      first_commit = g_strdup(last_stored_445(&w.g)->id);
  }
  w.g.withhold_new = FALSE;
  guint served = backlog.ids->len - 1;
  g_assert_cmpuint(served, >, 200);
  g_assert_cmpuint(base + served, <=, GH_MLS_SERVICE_MAX_HELD);

  set_online(bob, TRUE);
  wait_live(gb);
  wait_unreadable(gb, base + (gint)served);          /* all of it arrived */
  wire_relay_release(&w.g, first_commit);           /* the first Commit, last */
  TextsWait all = { bob, room, backlog.texts, 0 };
  spin_until(texts_listed, &all, "every message of the backlog");
  wait_epoch(gb, (gint)gh_mls_group_get_epoch(ga));
  g_assert_cmpstr(gh_mls_group_get_name(gb), ==, "Backlog 3");
  g_assert_cmpint(gh_mls_group_get_unreadable(gb), ==, base);   /* none of the backlog */
  send_text(alice, ga, "after the backlog");
  wait_stored_text(bob, room, "after the backlog");
  CursorWait moved = { gb, newest };
  spin_until(cursor_reached, &moved, "the cursor past the backlog");
  backlog_clear(&backlog);
  world_down(&w);
}

/* A group relay that fails during a catch-up may hold what the others lack:
 * until every relay answered, nothing moves the cursor. (Bob's store clock
 * runs a day ahead so that the cursor would visibly move.) */
static void
test_failed_relay_holds_the_cursor(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  const gchar *relays[] = { w.g.url, w.h.url, NULL };
  GhMlsGroup *ga = create_group_on(alice, "Two relays", relays, (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  join(bob, ALICE);
  gh_clock_unref(bob->clock);
  bob->clock = gh_clock_new_fake(g_get_real_time() + (gint64)24 * 3600 * G_USEC_PER_SEC);
  app_restart(bob);
  GhMlsGroup *gb = gh_mls_service_lookup(bob->service, room);
  wait_live(gb);
  gint64 before = gh_mls_group_get_cursor(gb);

  set_online(bob, FALSE);
  w.h.close_on_connect = TRUE;
  send_text(alice, ga, "while h is down");
  StatusWait on_g = { alice, room, "while h is down" };
  spin_until(sent, &on_g, "the message accepted by g");
  /* The same message under a later envelope date (the outer created_at is
   * not covered by MLS): accepted, and it would move the cursor. It is the
   * copy g serves (a backfill is applied oldest first, so with the original
   * served too the original would be read and this copy be a duplicate). */
  WireStored *original = last_stored_445(&w.g);
  g_autofree gchar *later = resigned(original->json, real_now() + 200);
  wire_relay_withhold(&w.g, original->id);
  wire_relay_inject(&w.g, later);
  set_online(bob, TRUE);
  wait_text(bob, room, "while h is down");
  wait_live(gb);
  g_assert_cmpint(gh_mls_group_get_cursor(gb), ==, before);    /* h has not answered */

  w.h.close_on_connect = FALSE;
  set_online(bob, FALSE);
  set_online(bob, TRUE);
  CursorWait moved = { gb, real_now() + 190 };
  spin_until(cursor_reached, &moved, "the cursor moving once every relay answered");
  world_down(&w);
}

/* The Commit that added Bob is on the relay, but Bob joined after it and
 * can never apply it: held, it must not pin his cursor at the join (review
 * N4). Bob's store clock runs a day ahead so that the cursor can move. */
static void
test_join_commit_pins_no_cursor(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Joined", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  gint64 added = real_now();   /* the Add Commit is no later */
  join(bob, ALICE);
  gh_clock_unref(bob->clock);
  bob->clock = gh_clock_new_fake(g_get_real_time() + (gint64)24 * 3600 * G_USEC_PER_SEC);
  app_restart(bob);
  GhMlsGroup *gb = gh_mls_service_lookup(bob->service, room);
  wait_live(gb);

  /* The same message under a later envelope date (as in the test above),
   * the only copy the relay serves to the catch-up. */
  set_online(bob, FALSE);
  send_text(alice, ga, "after the join");
  StatusWait done = { alice, room, "after the join" };
  spin_until(sent, &done, "the message sent");
  WireStored *original = last_stored_445(&w.g);
  g_autofree gchar *later = resigned(original->json, real_now() + 200);
  wire_relay_withhold(&w.g, original->id);
  wire_relay_inject(&w.g, later);
  set_online(bob, TRUE);
  wait_text(bob, room, "after the join");
  CursorWait moved = { gb, real_now() + 190 };
  spin_until(cursor_reached, &moved, "the cursor moving past the join");
  g_assert_cmpint(gh_mls_group_get_cursor(gb), >, added);
  world_down(&w);
}

/* ---- Account proof (review B2) ---------------------------------------------------------- */

#if GH_MLS_SERVICE_ACCOUNT_PROOF
static gboolean
identity_is(gpointer data)
{
  GroupWait *wait = data;   /* group: the service, value: the state */
  return (gint)gh_mls_service_get_identity_state((GhMlsService *)wait->group) == wait->value;
}

#define wait_identity(service_, state_) \
  G_STMT_START { GroupWait iw_ = { (GhMlsGroup *)(service_), (state_) }; \
    spin_until(identity_is, &iw_, "the identity state"); } G_STMT_END

static void
create_attempt(App *app, guint invitee, GError **out_error)
{
  const gchar *relays[] = { app->world->g.url, NULL };
  const gchar *people[] = { hex[invitee], NULL };
  OpWait wait = { 0 };
  gh_mls_service_create_group_async(app->service, "Try", NULL, relays, people, NULL, on_created,
                                    &wait);
  spin_until(op_done, &wait, "the creation attempt");
  if (wait.result)
    g_object_unref(wait.result);
  *out_error = wait.error;
}

static void
count_notify(guint *count)
{
  (*count)++;
}

/* Proof requests (the kind:450 template) can be interleaved with relay AUTH. */
static gboolean
is_proof_request(GDBusMethodInvocation *call)
{
  if (!g_str_equal(g_dbus_method_invocation_get_method_name(call), "SignEvent"))
    return FALSE;
  const gchar *input = NULL, *account = NULL, *app = NULL;
  g_variant_get(g_dbus_method_invocation_get_parameters(call), "(&s&s&s)", &input, &account,
                &app);
  NostrEvent *event = nostr_event_new();
  gboolean proof = nostr_event_deserialize_compact(event, input, NULL) == 1 &&
                   nostr_event_get_kind(event) == 450;
  nostr_event_free(event);
  return proof;
}

static guint
held_proofs(GhTestSigner *signer)
{
  guint n = 0;
  for (guint i = 0; i < signer->held->len; i++)
    if (is_proof_request(g_ptr_array_index(signer->held, i)))
      n++;
  return n;
}

typedef struct {
  GhTestSigner *signer;
  guint n;
} ProofWait;

static gboolean
proofs_held(gpointer data)
{
  ProofWait *wait = data;
  return held_proofs(wait->signer) == wait->n;
}

#define wait_proofs(signer_, n_) \
  G_STMT_START { ProofWait pw_ = { (signer_), (n_) }; \
    spin_until(proofs_held, &pw_, "the proof requests the signer holds"); } G_STMT_END

static GhMlsGroup *
only_group(App *app)
{
  GListModel *groups = G_LIST_MODEL(app->service);
  g_assert_cmpuint(g_list_model_get_n_items(groups), ==, 1);
  g_autoptr(GhMlsGroup) group = g_list_model_get_item(groups, 0);
  return group;   /* the service keeps it */
}

/* libmarmot 0.10.0: each start enrolls the account proof through the
 * signer (the kind:450 template, never published); until the signer
 * answers nothing that needs the proof is made; a decline is honest. */
static void
test_account_proof_enrollment(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  g_assert_cmpint(gh_mls_service_get_identity_state(alice->service), ==,
                  GH_MLS_IDENTITY_ENROLLED);
  accept_contact(alice, BOB);

  /* A restart: a new instance key, so a new proof; the signer waits. */
  w.signer.hold = TRUE;
  app_restart(alice);
  wait_identity(alice->service, GH_MLS_IDENTITY_WAITING);
  g_autoptr(GError) error = NULL;
  create_attempt(alice, BOB, &error);
  g_assert_error(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NOT_ENROLLED);
  g_clear_error(&error);
  g_assert_cmpint(gh_mls_service_get_key_package_state(alice->service), !=,
                  GH_MLS_KEY_PACKAGE_PUBLISHING);
  w.signer.hold = FALSE;
  gh_test_signer_release_all(&w.signer);
  wait_identity(alice->service, GH_MLS_IDENTITY_ENROLLED);
  accept_contact(alice, BOB);   /* an empty room is not stored: the restart forgot it */
  create_group(alice, "Proven", (const guint[]){ BOB }, 1);
  join(&w.apps[BOB], ALICE);

  /* Declined: honest, nothing made, not asked again this start. */
  w.signer.deny = TRUE;
  app_restart(alice);
  wait_identity(alice->service, GH_MLS_IDENTITY_DECLINED);
  create_attempt(alice, BOB, &error);
  g_assert_error(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NOT_ENROLLED);
  g_clear_error(&error);

  /* A reconnect is not a reason to ask again (review N7): two network flaps
   * leave the decline standing, with no new proof request (the signer holds
   * every call, so what was asked can be read; relays still ask for AUTH). */
  guint changes = 0;
  gulong watch = g_signal_connect_swapped(alice->service, "notify::identity-state",
                                          G_CALLBACK(count_notify), &changes);
  w.signer.hold = TRUE;
  GhMlsGroup *proven = only_group(alice);
  for (guint i = 0; i < 2; i++) {
    set_online(alice, FALSE);
    set_online(alice, TRUE);
    wait_live(proven);
  }
  drain();
  g_assert_cmpuint(changes, ==, 0);
  g_assert_cmpuint(held_proofs(&w.signer), ==, 0);
  g_assert_cmpint(gh_mls_service_get_identity_state(alice->service), ==,
                  GH_MLS_IDENTITY_DECLINED);
  /* An explicit retry asks again, once. Expiry is distinct from a decline
   * and still permits a fresh request. */
  g_assert_true(gh_mls_service_retry_identity(alice->service, NULL));
  wait_identity(alice->service, GH_MLS_IDENTITY_WAITING);
  wait_proofs(&w.signer, 1);
  guint proof_index = 0;
  while (proof_index < w.signer.held->len &&
         !is_proof_request(g_ptr_array_index(w.signer.held, proof_index)))
    proof_index++;
  g_assert_cmpuint(proof_index, <, w.signer.held->len);
  g_autoptr(GDBusMethodInvocation) approval = g_ptr_array_steal_index(w.signer.held, proof_index);
  g_dbus_method_invocation_return_dbus_error(approval,
    "org.nostr.Signer.Error.ApprovalTimedOut", "test expiry");
  wait_identity(alice->service, GH_MLS_IDENTITY_EXPIRED);
  g_assert_cmpint(gh_mls_service_get_key_package_state(alice->service), ==,
                  GH_MLS_KEY_PACKAGE_NONE);
  w.signer.deny = FALSE;
  g_assert_true(gh_mls_service_retry_identity(alice->service, NULL));
  wait_identity(alice->service, GH_MLS_IDENTITY_WAITING);
  wait_proofs(&w.signer, 1);
  gh_test_signer_release_all(&w.signer);
  wait_identity(alice->service, GH_MLS_IDENTITY_ENROLLED);
  w.signer.hold = FALSE;
  g_signal_handler_disconnect(alice->service, watch);

  /* A switch while the signer waits: the request dies with the account's
   * generation; coming back asks once more for the new one. */
  w.signer.hold = TRUE;
  app_restart(alice);
  wait_identity(alice->service, GH_MLS_IDENTITY_WAITING);
  wait_proofs(&w.signer, 1);
  g_settings_set_string(alice->settings, "current-npub", npub[STRANGER]);
  gh_account_controller_refresh(alice->accounts);
  wait_identity(alice->service, GH_MLS_IDENTITY_NONE);
  g_settings_set_string(alice->settings, "current-npub", npub[ALICE]);
  gh_account_controller_refresh(alice->accounts);
  wait_identity(alice->service, GH_MLS_IDENTITY_WAITING);
  wait_proofs(&w.signer, 2);
  w.signer.hold = FALSE;
  gh_test_signer_release_all(&w.signer);
  wait_identity(alice->service, GH_MLS_IDENTITY_ENROLLED);

  /* The template is local-only: no relay ever saw a kind 450. */
  WireRelay *relays[] = { &w.e, &w.w, &w.x, &w.g };
  for (guint i = 0; i < G_N_ELEMENTS(relays); i++) {
    g_autoptr(GPtrArray) templates = published(relays[i], 450);
    g_assert_cmpuint(templates->len, ==, 0);
  }
  world_down(&w);
}

#define VERIFIED_ONLY "only-join-verified-mls-groups"

/* `key` runs an older client (MDK 0.8, libmarmot <= 0.9.0): a KeyPackage
 * without the account proof on W. Its event id (transfer full). */
static gchar *
inject_legacy_key_package(World *w, guint key)
{
  MarmotConfig config = marmot_config_default();
  config.allow_unproven_self = true;
  Marmot *legacy = marmot_new_with_config(marmot_storage_memory_new(), &config);
  guint8 pubkey[32];
  g_assert_true(nostr_hex2bin(pubkey, hex[key], sizeof pubkey));
  const char *relays[] = { w->w.url };
  MarmotKeyPackageResult made;
  memset(&made, 0, sizeof made);
  g_assert_cmpint(marmot_create_key_package_unsigned(legacy, pubkey, relays, 1, &made), ==,
                  MARMOT_OK);
  NostrEvent *event = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_compact(event, made.event_json, NULL), ==, 1);
  g_assert_cmpint(nostr_event_sign(event, gh_test_secret[key]), ==, 0);
  char *signed_json = nostr_event_serialize_compact(event);
  gchar *id = event_id_dup(event);
  nostr_event_free(event);
  wire_relay_inject(&w->w, signed_json);
  free(signed_json);
  marmot_key_package_result_free(&made);
  marmot_free(legacy);
  return id;
}

static void
add_member(App *app, GhMlsGroup *group, guint key)
{
  const gchar *people[] = { hex[key], NULL };
  OpWait added = { 0 };
  gh_mls_service_add_members_async(app->service, group, people, NULL, on_changed, &added);
  spin_until(op_done, &added, "the Add");
  g_assert_no_error(added.error);
  g_assert_true(added.ok);
}

typedef struct {
  GhMlsGroup *group;
  guint key;
} IdentityWait;

static gboolean
identity_settled(gpointer data)
{
  IdentityWait *wait = data;
  g_auto(GStrv) members = gh_mls_group_dup_members(wait->group);
  return g_strv_contains((const gchar *const *)members, hex[wait->key]) &&
         gh_mls_group_get_member_identity(wait->group, hex[wait->key], NULL) !=
           GH_MLS_MEMBER_CHECKING;
}

/* What the group says of `key` once it is not CHECKING: `want`, added by
 * `added_by` (0: not known). */
static void
assert_identity(GhMlsGroup *group, guint key, GhMlsMemberIdentity want, guint added_by)
{
  IdentityWait wait = { group, key };
  spin_until(identity_settled, &wait, "the member's identity check");
  g_autofree gchar *by = NULL;
  g_assert_cmpint(gh_mls_group_get_member_identity(group, hex[key], &by), ==, want);
  g_assert_cmpstr(by, ==, added_by ? hex[added_by] : NULL);
}

/* REQs a relay got for `key`'s KeyPackages. */
static guint
key_package_reqs(WireRelay *relay, guint key)
{
  guint n = 0;
  for (guint i = 0; i < relay->frames->len; i++) {
    WireFrame *frame = g_ptr_array_index(relay->frames, i);
    if (frame->inbound && g_str_has_prefix(frame->text, "[\"REQ\"") &&
        strstr(frame->text, "30443") && strstr(frame->text, hex[key]))
      n++;
  }
  return n;
}

static gboolean
change_refused(gpointer data)
{
  return gh_mls_group_get_change_refused(data);
}

static gboolean
change_not_refused(gpointer data)
{
  return !gh_mls_group_get_change_refused(data);
}

/* nostrc-6ukh. A KeyPackage without the account proof (MDK 0.8, libmarmot
 * <= 0.9.0) can be invited by default, and the inviter knows the device
 * from the KeyPackage it used. Only when the account requires proofs is
 * the invitation refused, honestly ("needs an update"), with nothing
 * changed. */
static void
test_unproven_invitee(void)
{
  World w;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  g_autofree gchar *carol_kp = inject_legacy_key_package(&w, CAROL);
  accept_contact(alice, CAROL);

  /* Proofs required: refused before anything is made (nostrc-7gx7). */
  g_settings_set_boolean(alice->settings, VERIFIED_ONLY, TRUE);
  g_autoptr(GError) error = NULL;
  guint g_events = w.g.events;
  create_attempt(alice, CAROL, &error);
  g_assert_error(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NEEDS_UPDATE);
  g_clear_error(&error);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(alice->service)), ==, 0);
  g_assert_cmpuint(w.g.events, ==, g_events);

  /* The default: Carol is invited, and Alice confirmed her device from the
   * KeyPackage she added her with. */
  g_settings_set_boolean(alice->settings, VERIFIED_ONLY, FALSE);
  GhMlsGroup *ga = create_group(alice, "Older app", (const guint[]){ CAROL }, 1);
  wait_members(ga, 2);
  assert_identity(ga, CAROL, GH_MLS_MEMBER_VERIFIED, ALICE);
  g_assert_cmpint(gh_mls_group_get_member_identity(ga, hex[ALICE], NULL), ==,
                  GH_MLS_MEMBER_PROVEN);
  g_assert_cmpuint(gh_mls_group_get_unverified_members(ga), ==, 0);
  world_down(&w);
}

typedef struct { App *app; GhMlsGroup *group; } DeferredWait;
static gboolean
deferred_commit_kept(gpointer data)
{
  DeferredWait *wait = data;
  const gchar *hex_id = gh_mls_group_get_group_id(wait->group);
  g_autofree guint8 *bytes = g_malloc(strlen(hex_id) / 2);
  g_assert_true(nostr_hex2bin(bytes, hex_id, strlen(hex_id) / 2));
  MarmotGroupId gid = { bytes, strlen(hex_id) / 2 };
  size_t order[16], n = 0;
  return marmot_commit_deferred_replay_order(gh_mls_service_get_marmot(wait->app->service),
                                            &gid, order, G_N_ELEMENTS(order), &n) == MARMOT_OK && n > 0;
}

/* The winning local Commit is refused after Bob's losing Add was deferred.
 * The round's clear applies that Add: its new unproven device belongs to
 * Bob's authorship, not our rejected change or an unknown committer. */
static void
test_deferred_add_attributed(void)
{
  World w;
  world_legacy_only = TRUE;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Before deferred Add", (const guint[]){ BOB }, 1);
  GhMlsGroup *gb = join(bob, ALICE);
  const gchar *admins[] = { hex[ALICE], hex[BOB], NULL };
  OpWait promoted = { 0 };
  gh_mls_service_set_admins_async(alice->service, ga, admins, NULL, on_changed, &promoted);
  change(alice, &promoted);
  spin_until(became_admin, gb, "Bob promoted");
  wait_epoch(gb, (gint)gh_mls_group_get_epoch(ga));
  g_autofree gchar *kp = inject_legacy_key_package(&w, CAROL);
  accept_contact(bob, CAROL);
  w.g.withhold_new = TRUE;
  w.g.hold_oks = TRUE;
  PendingWait attempted = { ga, &w.g, w.g.events };
  OpWait ours = { 0 };
  gh_mls_service_update_metadata_async(alice->service, ga, "Refused local change", NULL,
                                       NULL, on_changed, &ours);
  spin_until(pending_and_tried, &attempted, "our local Commit at the relay");
  g_autofree gchar *our_id = pending_commit_id(alice, ga);
  OpWait added = { 0 };
  const gchar *people[] = { hex[CAROL], NULL };
  attempted = (PendingWait){ gb, &w.g, w.g.events };
  gh_mls_service_add_members_async(bob->service, gb, people, NULL, on_changed, &added);
  spin_until(pending_and_tried, &attempted, "Bob's Add at the relay");
  g_autofree gchar *bob_id = pending_commit_id(bob, gb);
  wire_relay_release(&w.g, bob_id);
  DeferredWait deferred = { alice, ga };
  spin_until(deferred_commit_kept, &deferred, "Bob's Add retained behind ours");
  for (guint i = 0; i < w.g.held_oks->len; i++) {
    WireHeldOk *held = g_ptr_array_index(w.g.held_oks, i);
    if (g_str_equal(held->id, our_id))
      wire_send_ok(held->connection, held->id, FALSE, "blocked: local Commit refused");
  }
  spin_until(op_done, &ours, "our refused round completed");
  g_assert_error(ours.error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_REFUSED);
  g_clear_error(&ours.error);
  wait_members(ga, 3);
  assert_identity(ga, CAROL, GH_MLS_MEMBER_UNVERIFIED, BOB);
  w.g.withhold_new = FALSE;
  wire_relay_release_oks(&w.g);
  spin_until(op_done, &added, "Bob's completed Add");
  g_assert_no_error(added.error);
  g_assert_true(added.ok);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  app_restart(alice);
  ga = gh_mls_service_lookup(alice->service, room);
  wait_members(ga, 3);
  assert_identity(ga, CAROL, GH_MLS_MEMBER_UNVERIFIED, BOB);
  world_down(&w);
}

/* Build each snapshot through the real clear API. Report the two in one
 * batch: the final roster alone cannot tell Bob's Add from Carol's Update.
 * Transport/callback handoff is covered by deferred-add-attributed above. */
static void
test_deferred_batch_attribution(void)
{
  World w;
  world_legacy_only = TRUE;
  const guint keys[] = { ALICE, BOB, CAROL };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);
  GhMlsGroup *ga = create_group(alice, "Deferred batch", (const guint[]){ BOB, CAROL }, 2);
  GhMlsGroup *gb = join(bob, ALICE), *gc = join(carol, ALICE);
  const gchar *admins[] = { hex[ALICE], hex[BOB], hex[CAROL], NULL };
  OpWait promoted = { 0 };
  gh_mls_service_set_admins_async(alice->service, ga, admins, NULL, on_changed, &promoted);
  change(alice, &promoted);
  spin_until(became_admin, gb, "Bob promoted");
  spin_until(became_admin, gc, "Carol promoted");
  wait_epoch(gb, (gint)gh_mls_group_get_epoch(ga));
  wait_epoch(gc, (gint)gh_mls_group_get_epoch(ga));
  g_autofree gchar *kp_id = inject_legacy_key_package(&w, STRANGER);
  WireStored *kp = stored_by_id(&w.w, kp_id);
  g_assert_nonnull(kp);
  set_online(alice, FALSE);
  set_online(bob, FALSE);
  set_online(carol, FALSE);
  const gchar *gid_hex = gh_mls_group_get_group_id(ga);
  g_autofree guint8 *bytes = g_malloc(strlen(gid_hex) / 2);
  g_assert_true(nostr_hex2bin(bytes, gid_hex, strlen(gid_hex) / 2));
  MarmotGroupId gid = { bytes, strlen(gid_hex) / 2 };
  Marmot *ma = gh_mls_service_get_marmot(alice->service);
  Marmot *mb = gh_mls_service_get_marmot(bob->service);
  Marmot *mc = gh_mls_service_get_marmot(carol->service);
  MarmotGroupConfig cfg = { .name = "Unpublished local change" };
  char *ours = NULL, *add = NULL, **welcomes = NULL;
  size_t n_welcomes = 0;
  g_assert_cmpint(marmot_update_group_metadata(ma, &gid, &cfg, &ours), ==, MARMOT_OK);
  const char *kps[] = { kp->json };
  g_assert_cmpint(marmot_add_members(mb, &gid, kps, 1, &welcomes, &n_welcomes, &add), ==, MARMOT_OK);
  g_assert_cmpint(marmot_merge_pending_commit(mb, &gid), ==, MARMOT_OK);
  MarmotMessageResult inbound = { 0 };
  g_assert_cmpint(marmot_process_message(mc, add, &inbound), ==, MARMOT_OK);
  marmot_message_result_free(&inbound);
  g_assert_cmpint(marmot_process_message(ma, add, &inbound), ==, MARMOT_ERR_OWN_COMMIT_PENDING);
  marmot_message_result_free(&inbound);
  MarmotMessageResult *first = NULL, *second = NULL;
  size_t n_first = 0, n_second = 0;
  g_assert_cmpint(marmot_clear_pending_commit_with_results(ma, &gid, &first, &n_first), ==, MARMOT_OK);
  g_assert_cmpuint(n_first, ==, 1);
  free(ours);
  ours = NULL;
  g_assert_cmpint(marmot_update_group_metadata(ma, &gid, &cfg, &ours), ==, MARMOT_OK);
  cfg.name = "Carol's later metadata update";
  char *update = NULL;
  g_assert_cmpint(marmot_update_group_metadata(mc, &gid, &cfg, &update), ==, MARMOT_OK);
  g_assert_cmpint(marmot_merge_pending_commit(mc, &gid), ==, MARMOT_OK);
  g_assert_cmpint(marmot_process_message(ma, update, &inbound), ==, MARMOT_ERR_OWN_COMMIT_PENDING);
  marmot_message_result_free(&inbound);
  g_assert_cmpint(marmot_clear_pending_commit_with_results(ma, &gid, &second, &n_second), ==, MARMOT_OK);
  g_assert_cmpuint(n_second, ==, 1);
  g_assert_cmpstr(first[0].commit.committer_pubkey_hex, ==, hex[BOB]);
  g_assert_cmpstr(second[0].commit.committer_pubkey_hex, ==, hex[CAROL]);
  g_assert_cmpuint(second[0].commit.updated_group->epoch, ==, first[0].commit.updated_group->epoch + 1);
  MarmotMessageResult *batch = calloc(2, sizeof(*batch));
  batch[0] = first[0];
  batch[1] = second[0];
  free(first);
  free(second);
  gh_mls_service_test_report_cleared(ga, batch, 2);
  wait_members(ga, 4);
  assert_identity(ga, STRANGER, GH_MLS_MEMBER_UNVERIFIED, BOB);
  marmot_message_results_free(batch, 2);
  for (size_t i = 0; i < n_welcomes; i++)
    free(welcomes[i]);
  free(welcomes);
  free(ours);
  free(add);
  free(update);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  app_restart(alice);
  ga = gh_mls_service_lookup(alice->service, room);
  wait_members(ga, 4);
  assert_identity(ga, STRANGER, GH_MLS_MEMBER_UNVERIFIED, BOB);
  world_down(&w);
}

typedef struct {
  gboolean done;
  GhMlsMemberIdentity identity;
  GError *error;
} VerifyWait;

static gboolean
verify_done_p(gpointer data)
{
  return ((VerifyWait *)data)->done;
}

static void
on_verified(GObject *source, GAsyncResult *result, gpointer data)
{
  VerifyWait *wait = data;
  wait->identity = gh_mls_service_verify_member_finish(GH_MLS_SERVICE(source), result,
                                                       &wait->error);
  wait->done = TRUE;
}

/* The user's Verify of `key` in `group` (W24 review H1). */
static GhMlsMemberIdentity
verify(App *app, GhMlsGroup *group, guint key, GError **error)
{
  VerifyWait wait = { 0 };
  gh_mls_service_verify_member_async(app->service, group, hex[key], NULL, on_verified, &wait);
  spin_until(verify_done_p, &wait, "the Verify");
  if (wait.error)
    g_propagate_error(error, wait.error);
  return wait.identity;
}

/* KeyPackage REQs (kinds 30443/443) naming `key`, on any of the world's
 * relays but the group relay, and on the group relay. */
static guint
all_key_package_reqs(World *w, guint key)
{
  return key_package_reqs(&w->e, key) + key_package_reqs(&w->w, key) +
         key_package_reqs(&w->x, key) + key_package_reqs(&w->g, key);
}

/* nostrc-juhs: the account's own Add can come back from the group relay
 * before that relay's OK, and libmarmot merges it on that echo (reporting no
 * committer: it is ours). The device it added is still the account's
 * addition, as when the OK comes first. */
static void
test_own_commit_echo_before_ok(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  /* Carol's older app joins only an MDK 0.8-format group (nostrc-lf62). */
  world_legacy_only = TRUE;
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Echo first", (const guint[]){ BOB }, 1);
  /* An older client's device: who added it is all the group knows of it. */
  g_autofree gchar *carol_kp = inject_legacy_key_package(&w, CAROL);
  accept_contact(alice, CAROL);

  w.g.hold_oks = TRUE;
  const gchar *people[] = { hex[CAROL], NULL };
  OpWait added = { 0 };
  gh_mls_service_add_members_async(alice->service, ga, people, NULL, on_changed, &added);
  wait_members(ga, 3);          /* merged on the echo */
  g_assert_false(added.done);   /* the relay has not answered */
  assert_identity(ga, CAROL, GH_MLS_MEMBER_VERIFIED, ALICE);

  wire_relay_release_oks(&w.g);
  spin_until(op_done, &added, "the Add");
  g_assert_no_error(added.error);
  g_assert_true(added.ok);
  assert_identity(ga, CAROL, GH_MLS_MEMBER_VERIFIED, ALICE);
  world_down(&w);
}

/* nostrc-6ukh, W24 review H1/M1/N3. Bob (default mode) sees members without
 * the proof that Alice added. With no evidence in hand they are UNVERIFIED,
 * "Added by" Alice, and nothing is looked up by itself: no KeyPackage REQ
 * from Bob at all, and none ever on the group relay. Bob's Verify asks the
 * discovery relays and the person's write relays: Carol, whose KeyPackage
 * is there, is VERIFIED; the stranger's is gone (replaced, deleted), so he
 * stays UNVERIFIED. Messages flow throughout. After a restart the verdicts
 * hold from the store and nothing is asked again. An admin's Remove + Add
 * of Carol's slot is a new device Alice added: Carol's verdict does not
 * carry over to it (only the device's own renewal would). Kind 10051 is
 * never asked for. */
static void
test_unproven_member_identity(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  /* MDK 0.8-format groups only (nostrc-lf62): members without the proof */
  world_legacy_only = TRUE;
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Mixed", (const guint[]){ BOB }, 1);
  GhMlsGroup *gb = join(bob, ALICE);
  g_assert_cmpint(gh_mls_group_get_member_identity(gb, hex[ALICE], NULL), ==,
                  GH_MLS_MEMBER_PROVEN);

  /* Carol and the stranger (older apps) join through Alice's Adds. */
  g_autofree gchar *carol_kp = inject_legacy_key_package(&w, CAROL);
  g_autofree gchar *stranger_kp = inject_legacy_key_package(&w, STRANGER);
  accept_contact(alice, CAROL);
  accept_contact(alice, STRANGER);
  add_member(alice, ga, CAROL);
  add_member(alice, ga, STRANGER);
  guint carol_asked = all_key_package_reqs(&w, CAROL);
  guint stranger_asked = all_key_package_reqs(&w, STRANGER);
  wait_members(gb, 4);
  wait_epoch(gb, (gint)gh_mls_group_get_epoch(ga));
  drain();
  assert_identity(gb, CAROL, GH_MLS_MEMBER_UNVERIFIED, ALICE);
  assert_identity(gb, STRANGER, GH_MLS_MEMBER_UNVERIFIED, ALICE);
  g_assert_cmpuint(gh_mls_group_get_unverified_members(gb), ==, 2);
  assert_identity(ga, CAROL, GH_MLS_MEMBER_VERIFIED, ALICE);   /* her own KeyPackages */
  assert_identity(ga, STRANGER, GH_MLS_MEMBER_VERIFIED, ALICE);
  g_assert_cmpuint(all_key_package_reqs(&w, CAROL), ==, carol_asked);   /* nothing by itself */
  g_assert_cmpuint(all_key_package_reqs(&w, STRANGER), ==, stranger_asked);
  send_text(bob, gb, "despite unverified members");
  wait_text(alice, gh_mls_group_get_room_id(ga), "despite unverified members");

  /* Verify: Carol's KeyPackage matches; the stranger's is gone. */
  g_autoptr(GError) error = NULL;
  g_assert_cmpint(verify(bob, gb, CAROL, &error), ==, GH_MLS_MEMBER_VERIFIED);
  g_assert_no_error(error);
  assert_identity(gb, CAROL, GH_MLS_MEMBER_VERIFIED, ALICE);
  g_assert_cmpuint(key_package_reqs(&w.e, CAROL) + key_package_reqs(&w.w, CAROL), >,
                   carol_asked);
  g_assert_true(client_frames_mention(&w.w, ",443"));      /* the older kind too */
  wire_relay_withhold(&w.w, stranger_kp);
  g_assert_cmpint(verify(bob, gb, STRANGER, &error), ==, GH_MLS_MEMBER_UNVERIFIED);
  g_assert_no_error(error);
  assert_identity(gb, STRANGER, GH_MLS_MEMBER_UNVERIFIED, ALICE);
  g_assert_cmpuint(gh_mls_group_get_unverified_members(gb), ==, 1);
  /* A proven member needs no Verify. */
  verify(bob, gb, ALICE, &error);
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
  g_clear_error(&error);

  /* After a restart: from the store, and nothing asked again. */
  guint asked = all_key_package_reqs(&w, STRANGER) + all_key_package_reqs(&w, CAROL);
  app_restart(bob);
  gb = only_group(bob);
  assert_identity(gb, STRANGER, GH_MLS_MEMBER_UNVERIFIED, ALICE);
  assert_identity(gb, CAROL, GH_MLS_MEMBER_VERIFIED, ALICE);
  wait_live(gb);
  drain();
  g_assert_cmpuint(all_key_package_reqs(&w, STRANGER) + all_key_package_reqs(&w, CAROL), ==,
                   asked);

  /* An admin's Remove + Add of Carol's slot: a new device, added by Alice;
   * Carol's verdict stays with her old key (W24 review B1, M1). */
  g_autofree gchar *replace = forge_replace(alice, ga, CAROL);
  wire_relay_inject(&w.g, replace);
  wait_epoch(gb, (gint)gh_mls_group_get_epoch(ga) + 1);
  assert_identity(gb, CAROL, GH_MLS_MEMBER_UNVERIFIED, ALICE);

  /* Never the group relay, never kind 10051. */
  g_assert_cmpuint(key_package_reqs(&w.g, CAROL) + key_package_reqs(&w.g, STRANGER), ==, 0);

  /* What Bob knew of the stranger's device goes when he leaves (N3). */
  {
    const gchar *gid_hex = gh_mls_group_get_group_id(gb);
    gsize gid_len = strlen(gid_hex) / 2;
    g_autofree guint8 *gid_bytes = g_malloc(gid_len);
    g_assert_true(nostr_hex2bin(gid_bytes, gid_hex, gid_len));
    MarmotGroupId gid = marmot_group_id_new(gid_bytes, gid_len);
    MarmotMemberIdentity *ids = NULL;
    size_t n_ids = 0;
    g_assert_cmpint(marmot_get_group_member_identities(gh_mls_service_get_marmot(bob->service),
                                                       &gid, &ids, &n_ids), ==, MARMOT_OK);
    g_autofree gchar *device = NULL;
    for (size_t i = 0; i < n_ids; i++) {
      g_autofree gchar *account = g_malloc0(65);
      for (guint j = 0; j < 32; j++)
        g_snprintf(account + 2 * j, 3, "%02x", ids[i].account_pubkey[j]);
      if (g_str_equal(account, hex[STRANGER])) {
        device = g_malloc0(65);
        for (guint j = 0; j < 32; j++)
          g_snprintf(device + 2 * j, 3, "%02x", ids[i].signature_key[j]);
      }
    }
    free(ids);
    marmot_group_id_free(&gid);
    g_assert_nonnull(device);
    GhStoreMlsMember record;
    gboolean found = FALSE;
    g_assert_true(gh_store_mls_member_load(bob->store, gid_hex, hex[STRANGER], device,
                                           &record, &found, NULL));
    g_assert_true(found);
    gh_store_mls_member_clear(&record);
    g_autofree gchar *kept_gid = g_strdup(gid_hex);
    /* Leaving (nostrc-2um6) is not leaving yet: the record stays while the
     * group waits for a member to commit Bob's departure. (Alice cannot
     * here: the forged Commit above, made from her state outside her
     * service, moved Bob to an epoch her service never applied.) Leaving
     * again gives up waiting and ends the group on this device. */
    g_assert_true(gh_mls_service_leave(bob->service, gb, &error));
    g_assert_no_error(error);
    g_assert_true(gh_mls_group_get_leaving(gb));
    g_assert_true(gh_store_mls_member_load(bob->store, kept_gid, hex[STRANGER], device,
                                           &record, &found, NULL));
    g_assert_true(found);
    gh_store_mls_member_clear(&record);
    g_assert_true(gh_mls_service_leave(bob->service, gb, &error));
    g_assert_no_error(error);
    g_assert_true(group_ended(gb));
    g_assert_true(gh_store_mls_member_load(bob->store, kept_gid, hex[STRANGER], device,
                                           &record, &found, NULL));
    g_assert_false(found);
  }
  WireRelay *relays[] = { &w.e, &w.w, &w.x, &w.g };
  for (guint i = 0; i < G_N_ELEMENTS(relays); i++)
    g_assert_false(client_frames_mention(relays[i], "10051"));
  world_down(&w);
}

typedef struct {
  WireRelay *relay;
  guint count;
} Kind445Count;

static guint
count_445(WireRelay *relay)
{
  guint n = 0;
  for (guint i = 0; i < relay->stored->len; i++)
    n += nostr_event_get_kind(((WireStored *)g_ptr_array_index(relay->stored, i))->event) == 445;
  return n;
}

static gboolean
more_445(gpointer data)
{
  Kind445Count *wait = data;
  return count_445(wait->relay) > wait->count;
}

/* nostrc-prrl, W24 review L2/L4. Bob and Carol require proofs; Alice
 * (default mode) adds the stranger, whose app can't prove his account. Bob
 * refuses the Commit for good and says so ("change-refused", the cause
 * recorded: proofs required), never that it waits for an earlier change,
 * although Alice's next message, of the new epoch, can't be read. Carol,
 * refusing too, writes on at the old epoch: what Bob reads of it never moves
 * his read cursor past the refused Commit (the store clock frozen here, so
 * only the event's own time could move it), and the refusal survives a
 * restart. Turning the preference off applies the change: the stranger is
 * listed and Alice's message read. */
static void
test_refused_change_honest(void)
{
  World w;
  world_fake_clock = TRUE;
  /* MDK 0.8-format groups only (nostrc-lf62): a member without the proof */
  world_legacy_only = TRUE;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  wait_key_packages(&w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);
  GhMlsGroup *ga = create_group(alice, "Strict", (const guint[]){ BOB, CAROL }, 2);
  GhMlsGroup *gb = join(bob, ALICE);
  GhMlsGroup *gc = join(carol, ALICE);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(gb));
  g_settings_set_boolean(bob->settings, VERIFIED_ONLY, TRUE);
  g_settings_set_boolean(carol->settings, VERIFIED_ONLY, TRUE);
  enable_mls_receive_probe(bob);
  guint64 epoch = gh_mls_group_get_epoch(gb);

  g_autofree gchar *stranger_kp = inject_legacy_key_package(&w, STRANGER);
  accept_contact(alice, STRANGER);
  add_member(alice, ga, STRANGER);
  gint64 refused_at = nostr_event_get_created_at(last_stored_445(&w.g)->event);
  spin_until(change_refused, gb, "Bob refusing the Add");
  spin_until(change_refused, gc, "Carol refusing the Add");
  g_assert_cmpint(gh_mls_group_get_refusal(gb), ==, GH_MLS_REFUSAL_UNPROVEN);
  g_assert_cmpuint(gh_mls_group_get_epoch(gb), ==, epoch);
  wait_members(gb, 3);

  /* Carol at the old epoch, read by Bob as if sent much later (her own
   * copy withheld; the store clocks moved on): the cursor holds. */
  Kind445Count stored = { &w.g, count_445(&w.g) };
  w.g.withhold_new = TRUE;
  send_text(carol, gc, "carol at the old epoch");
  spin_until(more_445, &stored, "Carol's message on the group relay");
  WireStored *original = last_stored_445(&w.g);
  g_assert_true(g_hash_table_contains(w.g.withheld, original->id));
  w.g.withhold_new = FALSE;
  gh_clock_fake_advance(bob->clock, (gint64)2000 * G_USEC_PER_SEC);
  g_autofree gchar *later = resigned(original->json, refused_at + 1000);
  wire_relay_inject(&w.g, later);
  wait_text(bob, room, "carol at the old epoch");
  g_assert_cmpint(gh_mls_group_get_cursor(gb), <=, refused_at);

  send_text(alice, ga, "after the stranger joined");
  wait_unreadable(gb, 1);
  drain();
  g_assert_false(gh_mls_group_get_decrypt_pending(gb));
  g_assert_true(gh_mls_group_get_active(gb));

  /* Kept across a restart, cause and all. */
  app_restart(bob);
  gb = only_group(bob);
  g_assert_true(gh_mls_group_get_change_refused(gb));
  g_assert_cmpint(gh_mls_group_get_refusal(gb), ==, GH_MLS_REFUSAL_UNPROVEN);

  g_settings_set_boolean(bob->settings, VERIFIED_ONLY, FALSE);
  spin_until(change_not_refused, gb, "the refused change applying");
  wait_members(gb, 4);
  wait_text(bob, room, "after the stranger joined");
  assert_identity(gb, STRANGER, GH_MLS_MEMBER_UNVERIFIED, ALICE);
  world_down(&w);
}

/* A leaf whose account proof does not verify is refused in the default
 * mode too (nostrc-7vyi, we6g): Alice's modified client adds a leaf
 * claiming Carol with a proof Alice signed. Bob refuses it for good, says
 * so, and shows nothing as waiting (an unreadable event dated later would
 * otherwise); Alice's next honest change moves the group on and clears it. */
static void
test_forged_member_refused(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  /* MDK 0.8-format groups only (nostrc-lf62): mls-forge.h forges an MDK 0.8 Add */
  world_legacy_only = TRUE;
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Forged", (const guint[]){ BOB }, 1);
  GhMlsGroup *gb = join(bob, ALICE);
  wait_live(gb);
  g_autofree gchar *h = g_strdup(h_of(last_stored_445(&w.g)));
  guint64 epoch = gh_mls_group_get_epoch(gb);
  guint base = gh_mls_group_get_unreadable(gb);

  enable_mls_receive_probe(bob);

  g_autofree gchar *forged = forge_add_with_bad_proof(alice, ga, CAROL, ALICE);
  wire_relay_inject(&w.g, forged);
  spin_until(change_refused, gb, "Bob refusing the forged Add");
  g_assert_cmpint(gh_mls_group_get_refusal(gb), ==, GH_MLS_REFUSAL_BROKEN_PROOF);
  g_assert_cmpuint(gh_mls_group_get_epoch(gb), ==, epoch);
  g_auto(GStrv) members = gh_mls_group_dup_members(gb);
  g_assert_cmpuint(g_strv_length(members), ==, 2);
  g_autofree gchar *later = junk_445(h, 1, real_now() + 30);
  wire_relay_inject(&w.g, later);
  wait_unreadable(gb, base + 1);
  drain();
  g_assert_false(gh_mls_group_get_decrypt_pending(gb));

  rename_group(alice, ga, "Moved on");
  NameWait moved = { gb, "Moved on" };
  spin_until(name_is, &moved, "Bob applying Alice's honest change");
  g_assert_false(gh_mls_group_get_change_refused(gb));
  world_down(&w);
}

/* W24b slice H review L2. In an adopted group (Groundhog's own, between two
 * of its accounts: nostrc-lf62), an admin's Commit libmarmot refuses for good
 * -- here Alice's modified client restating the active lifecycle, a
 * "redundant lifecycle update" MDK refuses too -- is "change-refused",
 * cause "unfollowable", kept across a restart; a non-admin's junk Commit
 * marks nothing. Re-review R4: once every other member (Alice, whose own
 * client never applied it) is read at the same epoch after it, the refusal
 * and its cursor hold are released; the group then moves on as usual. */
static G_GNUC_UNUSED void
test_adopted_change_refused(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Adopted", (const guint[]){ BOB }, 1);
  g_assert_true(gh_mls_group_get_adopted(ga));
  GhMlsGroup *gb = join(bob, ALICE);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  guint64 epoch = gh_mls_group_get_epoch(gb);

  /* Bob (no admin) renames the group from a modified client: Alice drops
   * it, and marks nothing (every member refuses it). */
  static const guint8 profile[] = { 0x04, 'j', 'u', 'n', 'k', 0x00 };
  g_autofree gchar *junk = forge_adopted_update(bob, gb, 0x8001, profile, sizeof profile);
  wire_relay_inject(&w.g, junk);
  send_text(bob, gb, "after bob's junk");
  wait_text(alice, room, "after bob's junk");
  g_assert_false(gh_mls_group_get_change_refused(ga));

  /* Alice's redundant lifecycle update: Bob refuses it for good. */
  static const guint8 active[] = { 0x00 };
  g_autofree gchar *redundant = forge_adopted_update(alice, ga, 0x800c, active, sizeof active);
  NostrEvent *ev = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_compact(ev, redundant, NULL), ==, 1);
  gint64 refused_at = nostr_event_get_created_at(ev);
  nostr_event_free(ev);
  wire_relay_inject(&w.g, redundant);
  spin_until(change_refused, gb, "Bob refusing Alice's lifecycle update");
  g_assert_cmpint(gh_mls_group_get_refusal(gb), ==, GH_MLS_REFUSAL_UNFOLLOWABLE);
  g_assert_cmpuint(gh_mls_group_get_epoch(gb), ==, epoch);
  g_assert_true(gh_mls_group_get_active(gb));

  /* Kept across a restart, cause and all. */
  app_restart(bob);
  gb = only_group(bob);
  g_assert_true(gh_mls_group_get_change_refused(gb));
  g_assert_cmpint(gh_mls_group_get_refusal(gb), ==, GH_MLS_REFUSAL_UNFOLLOWABLE);
  g_assert_cmpint(gh_mls_group_get_cursor(gb), <=, refused_at);

  /* Alice writes at the same epoch, a second later: every member but Bob
   * refused it, so nothing waits behind it any more. */
  g_usleep(1100 * 1000);
  send_text(alice, ga, "alice after her refused change");
  wait_text(bob, room, "alice after her refused change");
  spin_until(change_not_refused, gb, "the refusal released");
  CursorWait past = { gb, refused_at + 1 };
  spin_until(cursor_reached, &past, "the cursor past the refused Commit");

  /* Alice's honest change moves the group on. */
  rename_group(alice, ga, "Moved on");
  NameWait moved = { gb, "Moved on" };
  spin_until(name_is, &moved, "Bob applying Alice's honest change");
  g_assert_false(gh_mls_group_get_change_refused(gb));
  world_down(&w);
}

/* ---- Routing rotation (nostrc-ms4d) ---------------------------------------------------- */

/* Carol (the admin) makes an adopted group on G with Alice and Bob, who
 * join; the group's first address is returned. */
static gchar *
adopted_trio(World *w, GhMlsGroup **ga, GhMlsGroup **gb, GhMlsGroup **gc)
{
  App *alice = &w->apps[ALICE], *bob = &w->apps[BOB], *carol = &w->apps[CAROL];
  wait_key_packages(w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(carol, ALICE);
  accept_contact(carol, BOB);
  *gc = create_group(carol, "Rotating", (const guint[]){ ALICE, BOB }, 2);
  g_assert_true(gh_mls_group_get_adopted(*gc));
  *ga = join(alice, CAROL);
  *gb = join(bob, CAROL);
  wait_live(*gc);
  return g_strdup(h_of(last_stored_445(&w->g)));
}

typedef struct {
  GhMlsGroup *group;
  const gchar *const *want;
  gboolean read;   /* the read relays, else the relays */
} RelaysWait;

static gboolean
relays_are(gpointer data)
{
  RelaysWait *wait = data;
  g_auto(GStrv) have = wait->read ? gh_mls_group_dup_read_relays(wait->group)
                                  : gh_mls_group_dup_relays(wait->group);
  return have && g_strv_equal((const gchar *const *)have, wait->want);
}

#define wait_relays(group_, read_, ...) \
  G_STMT_START { const gchar *want_[] = { __VA_ARGS__, NULL }; \
    RelaysWait rw_ = { (group_), want_, (read_) }; \
    spin_until(relays_are, &rw_, "the group's relays"); } G_STMT_END

/* The two relay URLs of G and H, sorted, for wait_relays(). */
static void
g_and_h(World *w, const gchar **first, const gchar **second)
{
  gboolean g_first = g_strcmp0(w->g.url, w->h.url) < 0;
  *first = g_first ? w->g.url : w->h.url;
  *second = g_first ? w->h.url : w->g.url;
}

static guint
messages_with(App *app, const gchar *room_id, const gchar *text)
{
  GhConversation *room = gh_conversation_store_lookup(app->model, room_id);
  guint n = room ? g_list_model_get_n_items(G_LIST_MODEL(room)) : 0, found = 0;
  for (guint i = 0; i < n; i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(G_LIST_MODEL(room), i);
    found += g_strcmp0(gh_message_get_content(message), text) == 0;
  }
  return found;
}

static gboolean
stored_with_h(WireRelay *relay, const gchar *h)
{
  for (guint i = 0; i < relay->stored->len; i++)
    if (g_strcmp0(h_of(g_ptr_array_index(relay->stored, i)), h) == 0)
      return TRUE;
  return FALSE;
}

/* nostrc-ms4d. Carol, the admin of an adopted group on G, rotates its
 * routing to a new address on H, as MDK's UpdateAppComponents can (her own
 * client then sits at the old epoch, unaware, as a member that has not seen
 * the rotation yet). Alice and Bob follow it mid-conversation: they read
 * the new address on H and publish there only (G never sees the new address,
 * not even in a REQ); they keep reading the old address on G, where Carol's
 * late messages still arrive, and read them; the same MLS message under a
 * second envelope at the new address is shown once; all of it survives
 * Bob's restart. Once the group is two epochs past the old address (Alice
 * leaves and Bob commits it) G is read no more. */
static void
test_routing_rotation(void)
{
  World w;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  GhMlsGroup *ga = NULL, *gb = NULL, *gc = NULL;
  g_autofree gchar *old_h = adopted_trio(&w, &ga, &gb, &gc);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(gb));
  const gchar *first = NULL, *second = NULL;
  g_and_h(&w, &first, &second);
  send_text(alice, ga, "before the rotation");
  wait_text(bob, room, "before the rotation");

  enable_mls_receive_probe(bob);

  guint8 to[32];
  randombytes_buf(to, sizeof to);
  g_autofree gchar *new_h = nostr_bin2hex(to, sizeof to);
  g_autofree gchar *rotation = forge_rotation(carol, gc, to, w.h.url);
  wire_relay_inject(&w.g, rotation);   /* at the prior address, as the spec says */
  wait_relays(ga, FALSE, w.h.url);
  wait_relays(gb, FALSE, w.h.url);
  wait_relays(gb, TRUE, first, second);

  /* Mid-conversation: the new address, on H only. */
  send_text(alice, ga, "after the rotation");
  wait_text(bob, room, "after the rotation");
  g_assert_cmpstr(h_of(last_stored_445(&w.h)), ==, new_h);
  g_assert_false(stored_with_h(&w.g, new_h));
  g_assert_false(client_frames_mention(&w.g, new_h));

  /* Late at the old address: Carol has not applied her rotation. */
  send_text(carol, gc, "carol, late");
  wait_text(bob, room, "carol, late");
  wait_text(alice, room, "carol, late");
  WireStored *late = last_stored_445(&w.g);
  g_assert_cmpstr(h_of(late), ==, old_h);

  /* The same MLS message again, in a new envelope at the new address: one
   * message (dedup by the MLS message, not the event id), nothing held. */
  guint unreadable = gh_mls_group_get_unreadable(gb);
  g_autofree gchar *copy = rewrap_445(carol, gc, late->json, to);
  wire_relay_inject(&w.h, copy);
  send_text(alice, ga, "after the copy");
  wait_text(bob, room, "after the copy");
  drain();
  g_assert_cmpuint(messages_with(bob, room, "carol, late"), ==, 1);
  g_assert_cmpuint(gh_mls_group_get_unreadable(gb), ==, unreadable);

  /* A restart across the rotation: both addresses are read again. */
  app_restart(bob);
  gb = only_group(bob);
  wait_live(gb);
  wait_relays(gb, FALSE, w.h.url);
  wait_relays(gb, TRUE, first, second);
  send_text(carol, gc, "carol, late again");
  wait_text(bob, room, "carol, late again");
  send_text(alice, ga, "after the restart");
  wait_text(bob, room, "after the restart");
  g_assert_cmpuint(messages_with(bob, room, "carol, late"), ==, 1);

  /* Two epochs past the old address: Alice leaves (SelfRemove), Bob
   * commits it; G is read no more. */
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_mls_service_leave(alice->service, ga, &error));
  g_assert_no_error(error);
  wait_members(gb, 2);
  wait_relays(gb, TRUE, w.h.url);
  world_down(&w);
}

/* nostrc-ms4d: an earlier address is read at most
 * GH_MLS_SERVICE_ROUTING_RETAIN_S after the rotation, whatever the epoch;
 * the bound holds across a restart (the store clock is fake here). */
static void
test_routing_retention(void)
{
  World w;
  world_fake_clock = TRUE;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  GhMlsGroup *ga = NULL, *gb = NULL, *gc = NULL;
  g_autofree gchar *old_h = adopted_trio(&w, &ga, &gb, &gc);
  const gchar *first = NULL, *second = NULL;
  g_and_h(&w, &first, &second);
  guint8 to[32];
  randombytes_buf(to, sizeof to);
  g_autofree gchar *rotation = forge_rotation(carol, gc, to, w.h.url);
  wire_relay_inject(&w.g, rotation);
  wait_relays(gb, TRUE, first, second);
  gh_clock_fake_advance(bob->clock, (GH_MLS_SERVICE_ROUTING_RETAIN_S - 60) * G_USEC_PER_SEC);
  drain();
  app_restart(bob);   /* the clock goes on where it was */
  gb = only_group(bob);
  wait_relays(gb, TRUE, first, second);
  gh_clock_fake_advance(bob->clock, (gint64)120 * G_USEC_PER_SEC);
  wait_relays(gb, TRUE, w.h.url);
  wait_relays(gb, FALSE, w.h.url);
  (void)ga;
  world_down(&w);
}

/* nostrc-scki: an invitation to a group at an address (h tag) another group
 * of Bob's already has is refused for good, and says why; it is no longer
 * listed. (The colliding group is planted in Bob's store: two honest groups
 * never share a random address.) */
static void
test_invite_address_taken(void)
{
  World w;
  world_legacy_only = TRUE;   /* an MDK 0.8 group between Groundhog accounts */
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Squatted", (const guint[]){ BOB }, 1);
  spin_until(has_invite, bob, "an invitation");
  g_autofree gchar *wrapper = the_invite(bob, ALICE);

  Marmot *ma = gh_mls_service_get_marmot(alice->service);
  const gchar *gid_hex = gh_mls_group_get_group_id(ga);
  gsize gid_len = strlen(gid_hex) / 2;
  guint8 *gid_bytes = g_malloc(gid_len);
  g_assert_true(nostr_hex2bin(gid_bytes, gid_hex, gid_len));
  MarmotGroupId gid = marmot_group_id_new(gid_bytes, gid_len);
  g_free(gid_bytes);
  MarmotGroup *real = NULL;
  g_assert_cmpint(marmot_get_group(ma, &gid, &real), ==, MARMOT_OK);
  Marmot *mb = gh_mls_service_get_marmot(bob->service);
  MarmotGroup *held = marmot_group_new();
  guint8 other[32];
  randombytes_buf(other, sizeof other);
  held->mls_group_id = marmot_group_id_new(other, sizeof other);
  held->state = MARMOT_GROUP_STATE_ACTIVE;
  memcpy(held->nostr_group_id, real->nostr_group_id, 32);
  g_assert_cmpint(mb->storage->save_group(mb->storage->ctx, held), ==, MARMOT_OK);
  marmot_group_free(held);
  marmot_group_free(real);
  marmot_group_id_free(&gid);

  g_autoptr(GError) error = NULL;
  GhMlsGroup *joined = gh_mls_service_accept_invite(bob->service, wrapper, &error);
  g_assert_null(joined);
  g_assert_error(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_ADDRESS_TAKEN);
  g_clear_error(&error);
  g_autoptr(GPtrArray) invites = gh_mls_service_list_invites(bob->service, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(invites->len, ==, 0);
  world_down(&w);
}

typedef struct {
  App *app;
  GhMlsGroup *group;
} LeaveKindWait;

static gboolean
leaves_by_self_remove(gpointer data)
{
  LeaveKindWait *wait = data;
  return gh_mls_service_leave_kind(wait->app->service, wait->group) == GH_MLS_LEAVE_EVERYONE;
}

/* nostrc-8ndz. Alice makes a group alone and adds Bob and Carol in one Add:
 * as all three apps support SelfRemove, that Add requires it (MDK's
 * creation rule), with no other Commit. Then Carol (no admin) leaves while
 * Alice is offline, and Bob (no admin either) commits her leave: nobody
 * waits for an admin. */
static void
test_self_remove_required(void)
{
  World w;
  world_legacy_only = TRUE;   /* an MDK 0.8 group between Groundhog accounts */
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  wait_key_packages(&w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);
  GhMlsGroup *ga = create_group(alice, "Free to go", (const guint[]){ BOB, CAROL }, 2);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  GhMlsGroup *gb = join(bob, ALICE);
  GhMlsGroup *gc = join(carol, ALICE);
  g_assert_cmpint(gh_mls_service_leave_kind(carol->service, gc), ==, GH_MLS_LEAVE_EVERYONE);
  g_assert_cmpint(gh_mls_service_leave_kind(bob->service, gb), ==, GH_MLS_LEAVE_EVERYONE);
  g_assert_cmpuint(gh_mls_group_get_epoch(ga), ==, 1);   /* the Add only */
  g_assert_cmpuint(count_445(&w.g), ==, 1);

  set_online(alice, FALSE);   /* the only admin is away */
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_mls_service_leave(carol->service, gc, &error));
  g_assert_no_error(error);
  g_assert_false(gh_mls_group_get_leave_via_admin(gc));
  wait_members(gb, 2);
  spin_until(group_ended, gc, "Carol's leave committed by Bob");
  g_assert_cmpint(gh_mls_group_get_end(gc), ==, GH_MLS_GROUP_END_LEFT);
  set_online(alice, TRUE);
  wait_members(ga, 2);
  send_text(alice, ga, "after carol left");
  wait_text(bob, room, "after carol left");
  world_down(&w);
}

#ifdef MARMOT_TEST_HOOKS   /* libmarmot's test-only switch (re-review R3) */
/* `key`'s KeyPackage, published as an app without SelfRemove makes it
 * (libmarmot 0.11.0, MDK before #236). */
static gchar *
inject_key_package_without_self_remove(World *w, guint key)
{
  mls_test_leaf_without_self_remove = TRUE;
  gchar *id = inject_legacy_key_package(w, key);
  mls_test_leaf_without_self_remove = FALSE;
  return id;
}

/* nostrc-zbmb. The stranger's app lacks SelfRemove. Alice's group with Bob
 * requires it, so her Add of the stranger is refused before anything is
 * published, and says why (OpenMLS/MDK members would refuse that Add and the
 * group would split). A group whose first Add includes the stranger stays
 * permissive (MDK's rule: every invitee must support it): Carol's leave
 * there is a Remove request. */
static void
test_invitee_without_self_remove(void)
{
  World w;
  world_legacy_only = TRUE;   /* an MDK 0.8 group between Groundhog accounts */
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  wait_key_packages(&w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);
  accept_contact(alice, STRANGER);
  GhMlsGroup *ga = create_group(alice, "Requires it", (const guint[]){ BOB }, 1);
  GhMlsGroup *gb = join(bob, ALICE);
  g_assert_cmpint(gh_mls_service_leave_kind(bob->service, gb), ==, GH_MLS_LEAVE_EVERYONE);
  g_autofree gchar *stranger_kp = inject_key_package_without_self_remove(&w, STRANGER);
  guint published = count_445(&w.g);
  guint64 epoch = gh_mls_group_get_epoch(ga);
  const gchar *people[] = { hex[STRANGER], NULL };
  OpWait added = { 0 };
  gh_mls_service_add_members_async(alice->service, ga, people, NULL, on_changed, &added);
  spin_until(op_done, &added, "the refused Add");
  g_assert_error(added.error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_INVITEE_UNSUPPORTED);
  g_clear_error(&added.error);
  drain();
  g_assert_cmpuint(count_445(&w.g), ==, published);
  g_assert_cmpuint(gh_mls_group_get_epoch(ga), ==, epoch);
  g_assert_false(gh_mls_group_get_pending_commit(ga));

  /* With the stranger among the first invitees, nothing is required. */
  GhMlsGroup *ga2 = create_group(alice, "Permissive", (const guint[]){ CAROL, STRANGER }, 2);
  (void)ga2;
  GhMlsGroup *gc = join(carol, ALICE);
  g_assert_cmpint(gh_mls_service_leave_kind(carol->service, gc), ==, GH_MLS_LEAVE_ADMINS);
  world_down(&w);
}

#endif

typedef struct {
  GhMlsGroup *group;
  App *app;
  gint64 at;       /* monotonic µs it was first seen requiring SelfRemove */
} Upgraded;

static gboolean
requires_self_remove(App *app, GhMlsGroup *group)
{
  Marmot *m = gh_mls_service_get_marmot(app->service);
  const gchar *gid_hex = gh_mls_group_get_group_id(group);
  gsize len = strlen(gid_hex) / 2;
  g_autofree guint8 *bytes = g_malloc(len);
  g_assert_true(nostr_hex2bin(bytes, gid_hex, len));
  MarmotGroupId gid = marmot_group_id_new(bytes, len);
  bool required = false;
  MarmotError err = marmot_get_self_remove_requirement(m, &gid, &required, NULL);
  marmot_group_id_free(&gid);
  return err == MARMOT_OK && required;
}

static gboolean
both_upgraded(gpointer data)
{
  Upgraded *u = data;
  gboolean all = TRUE;
  for (guint i = 0; i < 2; i++) {
    if (!u[i].at && requires_self_remove(u[i].app, u[i].group) &&
        !gh_mls_group_get_pending_commit(u[i].group))
      u[i].at = g_get_monotonic_time();
    all &= u[i].at != 0;
  }
  return all;
}

typedef struct {
  App *app;
  OpWait renamed;
  gboolean asked;
} RenameOnPending;

/* Review M1: the admin renames the group the moment Groundhog's own
 * upgrade Commit is staged (still out): the rename waits behind it. */
static void
rename_when_pending(GObject *object, GParamSpec *pspec, gpointer data)
{
  (void)pspec;
  RenameOnPending *r = data;
  GhMlsGroup *group = GH_MLS_GROUP(object);
  if (r->asked || !gh_mls_group_get_pending_commit(group))
    return;
  r->asked = TRUE;
  gh_mls_service_update_metadata_async(r->app->service, group, "Renamed meanwhile", NULL, NULL,
                                       on_changed, &r->renamed);
}

/* nostrc-8ndz. Two groups Alice made before the requirement (permissive
 * then, as before 0.12) get it once in the background after the update --
 * not as a burst: the second is committed at least the stagger after the
 * first (both only once caught up). Alice renames the first group while
 * its upgrade Commit is out: the rename is not refused as busy, it is made
 * right after (review M1), and Bob follows both. */
static void
test_background_upgrade(void)
{
  World w;
  world_legacy_only = TRUE;   /* an MDK 0.8 group between Groundhog accounts */
  world_permissive_groups = TRUE;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga1 = create_group(alice, "Old one", (const guint[]){ BOB }, 1);
  GhMlsGroup *gb1 = join(bob, ALICE);
  GhMlsGroup *ga2 = create_group(alice, "Old two", (const guint[]){ BOB }, 1);
  join(bob, ALICE);
  g_autofree gchar *gid1 = g_strdup(gh_mls_group_get_group_id(ga1));
  g_autofree gchar *gid2 = g_strdup(gh_mls_group_get_group_id(ga2));
  g_assert_cmpint(gh_mls_service_leave_kind(bob->service, gb1), ==, GH_MLS_LEAVE_ADMINS);
  g_assert_false(requires_self_remove(alice, ga1));

  /* The update: production behaviour, a short window for the test. */
  gh_mls_service_test_set_permissive_groups(FALSE);
  gh_mls_service_test_set_upgrade_window(300, 600, 2500);
  app_restart(alice);
  ga1 = gh_mls_service_lookup(alice->service, gid1);
  ga2 = gh_mls_service_lookup(alice->service, gid2);
  g_assert_nonnull(ga1);
  g_assert_nonnull(ga2);
  RenameOnPending rename = { alice, { 0 }, FALSE };
  g_signal_connect(ga1, "notify::pending-commit", G_CALLBACK(rename_when_pending), &rename);
  Upgraded upgraded[2] = { { ga1, alice, 0 }, { ga2, alice, 0 } };
  spin_until(both_upgraded, upgraded, "both groups requiring SelfRemove");
  gint64 gap = ABS(upgraded[1].at - upgraded[0].at) / 1000;
  g_test_message("upgrades %" G_GINT64_FORMAT " ms apart", gap);
  g_assert_cmpint(gap, >=, 1800);   /* the stagger, less scheduling slack */
  g_assert_true(rename.asked);
  spin_until(op_done, &rename.renamed, "the rename made behind the upgrade");
  g_assert_no_error(rename.renamed.error);
  g_assert_true(rename.renamed.ok);
  g_signal_handlers_disconnect_by_data(ga1, &rename);
  NameWait renamed = { gb1, "Renamed meanwhile" };
  spin_until(name_is, &renamed, "Bob following the rename");
  LeaveKindWait bob_kind = { bob, gb1 };
  spin_until(leaves_by_self_remove, &bob_kind, "Bob following the upgrade");
  world_down(&w);
}

static gboolean
alice_requires_self_remove(gpointer data)
{
  Upgraded *u = data;
  return requires_self_remove(u->app, u->group) && !gh_mls_group_get_pending_commit(u->group);
}

/* W25 slice M re-review R2. Bob joined Alice's permissive group and became
 * an admin: he never commits the SelfRemove requirement in it (only the
 * device that created a group does), however short the delay -- Alice is
 * offline meanwhile, so nobody does. Once she is back, her own upgrade
 * comes, and Bob follows it. */
static void
test_joined_group_never_upgraded(void)
{
  World w;
  world_legacy_only = TRUE;   /* an MDK 0.8 group between Groundhog accounts */
  world_permissive_groups = TRUE;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Alice's", (const guint[]){ BOB }, 1);
  GhMlsGroup *gb = join(bob, ALICE);
  const gchar *admins[] = { hex[ALICE], hex[BOB], NULL };
  OpWait promoted = { 0 };
  gh_mls_service_set_admins_async(alice->service, ga, admins, NULL, on_changed, &promoted);
  change(alice, &promoted);
  spin_until(is_admin, gb, "Bob becoming an admin");
  g_autofree gchar *gid = g_strdup(gh_mls_group_get_group_id(ga));
  g_assert_false(requires_self_remove(bob, gb));

  /* The update, a short window; Alice is away. */
  set_online(alice, FALSE);
  gh_mls_service_test_set_permissive_groups(FALSE);
  gh_mls_service_test_set_upgrade_window(100, 200, 0);
  app_restart(bob);
  gb = gh_mls_service_lookup(bob->service, gid);
  g_assert_nonnull(gb);
  wait_live(gb);
  g_assert_true(gh_mls_group_get_is_admin(gb));
  guint published = count_445(&w.g);
  gint64 until = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;   /* ten windows */
  while (g_get_monotonic_time() < until)
    g_main_context_iteration(NULL, FALSE);
  g_assert_false(requires_self_remove(bob, gb));
  g_assert_cmpuint(count_445(&w.g), ==, published);
  g_assert_false(gh_mls_group_get_pending_commit(gb));

  /* Alice, who created it, upgrades it once she is back. */
  set_online(alice, TRUE);
  app_restart(alice);
  ga = gh_mls_service_lookup(alice->service, gid);
  g_assert_nonnull(ga);
  Upgraded mine = { ga, alice, 0 };
  spin_until(alice_requires_self_remove, &mine, "Alice's upgrade");
  Upgraded his = { gb, bob, 0 };   /* an admin: he leaves on this device only */
  spin_until(alice_requires_self_remove, &his, "Bob following it");
  g_assert_cmpuint(count_445(&w.g), ==, published + 1);
  world_down(&w);
}

/* W25 slice M re-review R1. A group without the "created here" record (made
 * before the record existed) counts as joined, though Alice made it and
 * holds its creator's leaf: no background upgrade, whatever the tree. */
static void
test_unrecorded_group_never_upgraded(void)
{
  World w;
  world_legacy_only = TRUE;   /* an MDK 0.8 group between Groundhog accounts */
  world_permissive_groups = TRUE;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Older", (const guint[]){ BOB }, 1);
  join(bob, ALICE);
  g_autofree gchar *gid = g_strdup(gh_mls_group_get_group_id(ga));
  /* Forget the record, as a group from before it has none
   * (gh-mls-service.c origin_scope()). */
  gsize len = strlen(gid) / 2;
  g_autofree guint8 *bytes = g_malloc(len);
  g_assert_true(nostr_hex2bin(bytes, gid, len));
  g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
  static const guchar domain[] = "groundhog/mls-origin/v1";
  g_checksum_update(sum, domain, sizeof domain);
  g_checksum_update(sum, bytes, (gssize)len);
  g_autofree gchar *scope = g_strdup_printf("mls/o/%.32s", g_checksum_get_string(sum));
  gint64 origin = 0;
  g_assert_true(gh_store_get_cursor(alice->store, scope, "", &origin, NULL));
  g_assert_cmpint(origin, ==, 1);   /* created here */
  g_assert_true(gh_store_set_cursor(alice->store, scope, "", 0, NULL));

  gh_mls_service_test_set_permissive_groups(FALSE);
  gh_mls_service_test_set_upgrade_window(100, 200, 0);
  app_restart(alice);
  ga = gh_mls_service_lookup(alice->service, gid);
  g_assert_nonnull(ga);
  wait_live(ga);
  guint published = count_445(&w.g);
  gint64 until = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;   /* ten windows */
  while (g_get_monotonic_time() < until)
    g_main_context_iteration(NULL, FALSE);
  g_assert_false(requires_self_remove(alice, ga));
  g_assert_cmpuint(count_445(&w.g), ==, published);
  world_down(&w);
}

/* Review L2. The relay an adopted group left first stops answering (it
 * takes REQs and never ends their stored answer): the group's read cursor
 * moves on regardless, on the current relays' answers. Then it is dead for
 * good (as an admin's reason to drop it usually is): after a few failures
 * in a row it is read no more. */
static void
test_routing_dead_earlier_relay(void)
{
  World w;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  GhMlsGroup *ga = NULL, *gb = NULL, *gc = NULL;
  g_autofree gchar *old_h = adopted_trio(&w, &ga, &gb, &gc);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(gb));
  const gchar *first = NULL, *second = NULL;
  g_and_h(&w, &first, &second);
  guint8 to[32];
  randombytes_buf(to, sizeof to);
  g_autofree gchar *rotation = forge_rotation(carol, gc, to, w.h.url);
  wire_relay_inject(&w.g, rotation);
  wait_relays(gb, TRUE, first, second);

  /* G never answers Bob's next REQ (a reconnect re-subscribes him). */
  w.g.late_kind = MARMOT_KIND_GROUP_MESSAGE;
  w.g.late_ms = 10 * 60 * 1000;
  set_online(bob, FALSE);
  set_online(bob, TRUE);
  wait_live(gb);
  g_usleep(1100 * 1000);   /* a later second than anything before */
  send_text(alice, ga, "while g is silent");
  wait_text(bob, room, "while g is silent");
  gint64 at = nostr_event_get_created_at(last_stored_445(&w.h)->event);
  CursorWait past = { gb, at };
  spin_until(cursor_reached, &past, "the cursor moving on without G's answer");
  {
    g_auto(GStrv) read = gh_mls_group_dup_read_relays(gb);
    g_assert_cmpuint(g_strv_length(read), ==, 2);   /* still read */
  }

  /* G goes down for good. */
  w.g.late_kind = 0;
  w.g.close_on_connect = TRUE;
  for (guint i = 0; i < w.g.connections->len; i++) {
    SoupWebsocketConnection *c = g_ptr_array_index(w.g.connections, i);
    if (soup_websocket_connection_get_state(c) == SOUP_WEBSOCKET_STATE_OPEN)
      soup_websocket_connection_close(c, SOUP_WEBSOCKET_CLOSE_GOING_AWAY, NULL);
  }
  wait_relays(gb, TRUE, w.h.url);
  send_text(alice, ga, "after g was dropped");
  wait_text(bob, room, "after g was dropped");
  world_down(&w);
}
#else
/* libmarmot < 0.10.0 has no account proof: nothing to enroll. */
static void
test_account_proof_enrollment(void)
{
  World w;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  g_assert_cmpint(gh_mls_service_get_identity_state(w.apps[ALICE].service), ==,
                  GH_MLS_IDENTITY_NOT_REQUIRED);
  world_down(&w);
}
#endif

/* An account switch closes every group connection at once; the account
 * coming back reopens them. */
static gboolean
read_idle(gpointer data)
{
  return gh_mls_group_get_read_state(data) == GH_MLS_READ_IDLE;
}

static void
test_account_switch(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Switch", (const guint[]){ BOB }, 1);
  GhMlsGroup *gb = join(bob, ALICE);
  wait_live(ga);
  guint closed = w.g.closed_sockets;
  /* Offline is the same stop as a switch (a generation that does not run). */
  alice->network->available = FALSE;
  g_signal_emit_by_name(alice->network, "network-changed", FALSE);
  g_assert_cmpint(gh_mls_group_get_read_state(ga), ==, GH_MLS_READ_IDLE);
  g_assert_cmpint(gh_mls_service_get_key_package_state(alice->service), ==,
                  GH_MLS_KEY_PACKAGE_NONE);
  g_autoptr(GError) error = NULL;
  g_assert_null(gh_mls_service_send(alice->service, ga, "offline", &error));
  g_assert_error(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_INACTIVE);
  g_clear_error(&error);
  /* The account switch proper: another identity becomes active. */
  alice->network->available = TRUE;
  g_signal_emit_by_name(alice->network, "network-changed", TRUE);
  wait_live(ga);
  g_settings_set_string(alice->settings, "current-npub", npub[STRANGER]);
  gh_account_controller_refresh(alice->accounts);
  spin_until(read_idle, ga, "Alice's group closed by the switch");
  g_assert_cmpuint(w.g.closed_sockets, >, closed);
  g_settings_set_string(alice->settings, "current-npub", npub[ALICE]);
  gh_account_controller_refresh(alice->accounts);
  wait_live(ga);
  send_text(alice, ga, "back again");
  wait_message(bob, gh_mls_group_get_room_id(gb), "back again");
  world_down(&w);
}

typedef struct {
  GhReactionStore *model;
  GhStoreReactions *durable;
} SwitchReactions;

static void
switch_reactions_open(App *app, SwitchReactions *r)
{
  r->model = gh_reaction_store_new();
  r->durable = gh_store_reactions_new(app->store);
  g_assert_true(gh_store_reactions_attach(r->durable, r->model, NULL));
  gh_mls_service_set_reaction_store(app->service, r->model);
}

static void
switch_reactions_close(App *app, SwitchReactions *r)
{
  gh_mls_service_set_reaction_store(app->service, NULL);
  gh_store_reactions_close(r->durable);
  g_clear_object(&r->durable);
  g_clear_object(&r->model);
}

typedef struct {
  GhReactionStore *store;
  const gchar *target;
  guint count;
} ReactionWait;

static gboolean
reaction_count_reached(gpointer data)
{
  ReactionWait *w = data;
  GhReactionSummary *summary = gh_reaction_store_lookup(w->store, w->target);
  return summary && gh_reaction_summary_get_total_count(summary) == w->count;
}

typedef struct {
  WireRelay *relay;
  guint count;
} WrappedWait;

static gboolean
wrapped_count_reached(gpointer data)
{
  WrappedWait *wait = data;
  g_autoptr(GPtrArray) events = published(wait->relay, 445);
  return events->len >= wait->count;
}

static void
test_reactions_after_account_switch(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Reaction switch", (const guint[]){ BOB }, 1);
  GhMlsGroup *gb = join(bob, ALICE);
  wait_live(ga);
  g_autofree gchar *room_id = g_strdup(gh_mls_group_get_room_id(ga));
  SwitchReactions reactions = { 0 };
  switch_reactions_open(alice, &reactions);
  g_autoptr(GhReactionStore) bob_reactions = gh_reaction_store_new();
  gh_mls_service_set_reaction_store(bob->service, bob_reactions);
  send_text(bob, gb, "react to this");
  wait_message(alice, room_id, "react to this");
  GhMessage *target = find_message(alice, room_id, "react to this");
  g_assert_nonnull(target);
  g_autofree gchar *target_id = g_strdup(gh_message_get_rumor_id(target));
  g_autofree gchar *target_sender = g_strdup(gh_message_get_sender(target));
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_mls_service_send_reaction(bob->service, gb, target_id,
                                              target_sender, "9", "👍", &error));
  g_assert_no_error(error);
  ReactionWait one = { reactions.model, target_id, 1 };
  spin_until(reaction_count_reached, &one, "Alice's first MLS reaction");

  g_settings_set_string(alice->settings, "current-npub", npub[STRANGER]);
  gh_account_controller_refresh(alice->accounts);
  spin_until(read_idle, ga, "Alice's group closed by the switch");
  switch_reactions_close(alice, &reactions);
  app_store_down(alice);
  g_autoptr(GPtrArray) before = published(&w.g, 445);
  g_assert_true(gh_mls_service_send_reaction(bob->service, gb, target_id,
                                              target_sender, "9", "🔥", &error));
  g_assert_no_error(error);
  WrappedWait missed = { &w.g, before->len + 1 };
  spin_until(wrapped_count_reached, &missed, "Bob's reaction published while Alice is away");
  g_settings_set_string(alice->settings, "current-npub", npub[ALICE]);
  gh_account_controller_refresh(alice->accounts);
  spin_until(accounts_active, alice->accounts, "Alice active again");
  app_store_up(alice);
  switch_reactions_open(alice, &reactions);
  ga = gh_mls_service_lookup(alice->service, room_id);
  g_assert_nonnull(ga);
  wait_live(ga);
  g_assert_cmpuint(gh_reaction_summary_get_total_count(
    gh_reaction_store_lookup(reactions.model, target_id)), >=, 1);
  ReactionWait missed_reaction = { reactions.model, target_id, 2 };
  spin_until(reaction_count_reached, &missed_reaction,
             "Alice's decrypted reaction missed during the switch");
  target = find_message(alice, room_id, "react to this");
  g_assert_nonnull(target);
  g_assert_true(gh_mls_service_send_reaction(alice->service, ga, target_id,
                                              target_sender, "9", "❤️", &error));
  g_assert_no_error(error);
  ReactionWait three = { reactions.model, target_id, 3 };
  g_assert_true(reaction_count_reached(&three));
  ReactionWait bob_three = { bob_reactions, target_id, 3 };
  spin_until(reaction_count_reached, &bob_three, "Bob's decrypted new reaction");
  gh_mls_service_set_reaction_store(bob->service, NULL);
  switch_reactions_close(alice, &reactions);
  world_down(&w);
}

/* ---- Delete for Me / Delete for Everyone (groundhog/deletion) --------------------------- */

static gboolean
message_unlisted(gpointer data)
{
  return !message_listed(data);
}

typedef struct {
  App *app;
  const gchar *sender;
} MarkerWait;

/* A kept NIP-09 request (a deletion marker) from @sender reached the store. */
static gboolean
marker_kept(gpointer data)
{
  MarkerWait *wait = data;
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint(sqlite3_prepare_v2(gh_store_get_db(wait->app->store),
    "SELECT count(*) FROM reaction_tombstones WHERE sender_pubkey = ?1", -1, &stmt, NULL),
    ==, SQLITE_OK);
  sqlite3_bind_text(stmt, 1, wait->sender, -1, SQLITE_TRANSIENT);
  g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
  gint64 count = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return count > 0;
}

/* Two accounts over the group relay: Alice deletes her message for
 * everyone (a kind-5 MLS application message) and Bob's copy goes; Bob's
 * request for Alice's message deletes nothing at Alice; Bob deletes one for
 * himself only. Nothing comes back after a restart. */
static void
test_delete_messages(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Deletion", (const guint[]){ BOB }, 1);
  GhMlsGroup *gb = join(bob, ALICE);
  wait_live(ga);
  g_autofree gchar *room_id = g_strdup(gh_mls_group_get_room_id(ga));
  send_text(alice, ga, "a typo");
  send_text(alice, ga, "keep this");
  send_text(bob, gb, "bob's aside");
  wait_message(bob, room_id, "a typo");
  wait_message(bob, room_id, "keep this");
  wait_message(alice, room_id, "bob's aside");

  /* Bob asks to delete Alice's message: not his to delete. */
  g_autofree gchar *keep_id = g_strdup(gh_message_get_rumor_id(
    find_message(bob, room_id, "keep this")));
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_mls_service_send_deletion(bob->service, gb, keep_id, &error));
  g_assert_no_error(error);
  MarkerWait forged = { alice, hex[BOB] };
  spin_until(marker_kept, &forged, "Bob's request reached Alice");
  g_assert_nonnull(find_message(alice, room_id, "keep this"));

  wait_live(gb);
  enable_mls_receive_probe(bob);
  SwitchReactions reactions = { 0 };
  switch_reactions_open(bob, &reactions);
  g_assert_true(gh_store_exec(bob->store,
    "CREATE TRIGGER worker_reaction BEFORE INSERT ON reactions "
    "BEGIN SELECT test_mls_receive_on_worker(); END; "
    "CREATE TRIGGER worker_deletion BEFORE DELETE ON messages WHEN OLD.body='a typo' "
    "BEGIN SELECT test_mls_receive_on_worker(); END", NULL));
  g_assert_true(gh_mls_service_send_reaction(alice->service, ga, keep_id, hex[ALICE], "9", "+", &error));
  g_assert_no_error(error);
  ReactionWait reaction = { reactions.model, keep_id, 1 };
  spin_until(reaction_count_reached, &reaction, "the reaction committed on Bob's worker");

  /* Alice deletes hers for everyone: gone here at once, then at Bob's. */
  g_autofree gchar *typo_id = g_strdup(gh_message_get_rumor_id(
    find_message(alice, room_id, "a typo")));
  g_assert_true(gh_mls_service_delete_message(alice->service, ga, typo_id, TRUE, &error));
  g_assert_no_error(error);
  g_assert_null(find_message(alice, room_id, "a typo"));
  MessageWait gone_at_bob = { bob, room_id, "a typo" };
  spin_until(message_unlisted, &gone_at_bob, "Alice's deletion reached Bob");

  /* SQLite resolves the trigger function even when its WHEN is false.
   * Remove the probe before this separate, synchronous local deletion. */
  g_assert_true(gh_store_exec(bob->store, "DROP TRIGGER worker_deletion", NULL));
  /* Bob deletes his copy of one of hers, for himself: Alice keeps it. */
  g_assert_true(gh_mls_service_delete_message(bob->service, gb, keep_id, FALSE, &error));
  g_assert_no_error(error);
  g_assert_null(find_message(bob, room_id, "keep this"));
  send_text(bob, gb, "still here");
  wait_message(alice, room_id, "still here");
  g_assert_nonnull(find_message(alice, room_id, "keep this"));
  g_assert_nonnull(find_message(alice, room_id, "bob's aside"));

  /* Restarted, both read the group again: nothing comes back. */
  switch_reactions_close(bob, &reactions);
  g_assert_true(gh_store_exec(bob->store, "DROP TRIGGER worker_reaction", NULL));
  app_restart(alice);
  app_restart(bob);
  ga = gh_mls_service_lookup(alice->service, room_id);
  gb = gh_mls_service_lookup(bob->service, room_id);
  g_assert_nonnull(ga);
  g_assert_nonnull(gb);
  wait_live(ga);
  wait_live(gb);
  send_text(alice, ga, "after the restart");
  wait_message(bob, room_id, "after the restart");
  g_assert_null(find_message(alice, room_id, "a typo"));
  g_assert_null(find_message(bob, room_id, "a typo"));
  g_assert_null(find_message(bob, room_id, "keep this"));
  g_assert_nonnull(find_message(alice, room_id, "keep this"));
  world_down(&w);
}

/* nostrc-knbkr: the outbox state of @app's one kind-5 request, or -1. */
static gint
request_state(App *app)
{
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint(sqlite3_prepare_v2(gh_store_get_db(app->store),
    "SELECT o.state FROM outbox o JOIN messages m ON m.outbox_id = o.id WHERE m.kind = 5",
    -1, &stmt, NULL), ==, SQLITE_OK);
  gint state = sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
  g_assert_cmpint(sqlite3_step(stmt), !=, SQLITE_ROW);   /* one request */
  sqlite3_finalize(stmt);
  return state;
}

typedef struct {
  App *app;
  gint state;
} RequestWait;

static gboolean
request_in_state(gpointer data)
{
  RequestWait *wait = data;
  return request_state(wait->app) == wait->state;
}

/* The kind 445s @relay was offered, in order (their ids). */
static GPtrArray *
offered_ids(WireRelay *relay)
{
  g_autoptr(GPtrArray) events = published(relay, 445);
  GPtrArray *ids = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; i < events->len; i++)
    g_ptr_array_add(ids, event_id_dup(g_ptr_array_index(events, i)));
  return ids;
}

static guint
count_id(GPtrArray *ids, const gchar *id)
{
  guint n = 0;
  for (guint i = 0; i < ids->len; i++)
    n += g_strcmp0(g_ptr_array_index(ids, i), id) == 0;
  return n;
}

static gboolean
offered_times(gpointer data)
{
  OfferWait *wait = data;
  g_autoptr(GPtrArray) ids = offered_ids(wait->relay);
  return count_id(ids, wait->id) >= wait->at_least;
}

/* nostrc-knbkr: Delete for Everyone in an encrypted group is durable. The
 * group relay loses the answer: the message is gone here at once, the
 * request waits for a retry and is offered again, byte for byte, with
 * backoff; Alice quits with it unsent; after the restart the same kind 445
 * goes out, is settled, and Bob's copy goes. */
static void
test_delete_retried_after_restart(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_fake_clock = TRUE;
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Retry deletion", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  join(bob, ALICE);
  send_text(alice, ga, "regrettable");
  wait_message(bob, room, "regrettable");
  g_autofree gchar *target = g_strdup(gh_message_get_rumor_id(
    find_message(alice, room, "regrettable")));

  /* The relay drops the connection on every EVENT: no answer. A draft in
   * the group stays: a request is not something written there. */
  w.g.close_on_event = TRUE;
  guint tried = w.g.events;
  g_autoptr(GError) error = NULL;
  gint64 conversation_id = 0;
  g_assert_true(gh_store_find_conversation(alice->store, GH_STORE_BACKEND_MLS,
                                           gh_mls_group_get_group_id(ga), &conversation_id,
                                           &error));
  g_assert_true(gh_store_set_draft(alice->store, conversation_id, "half a thought", &error));
  g_assert_true(gh_mls_service_delete_message(alice->service, ga, target, TRUE, &error));
  g_assert_no_error(error);
  g_assert_null(find_message(alice, room, "regrettable"));   /* local: at once */
  {
    g_autofree gchar *draft = NULL;
    g_assert_true(gh_store_get_draft(alice->store, conversation_id, &draft, &error));
    g_assert_cmpstr(draft, ==, "half a thought");
  }
  RequestWait waiting = { alice, GH_STORE_OUTBOX_WAITING_RETRY };
  spin_until(request_in_state, &waiting, "the deletion left for a retry");
  g_assert_cmpuint(w.g.events, >, tried);
  g_autofree gchar *request = NULL;
  {
    g_autoptr(GPtrArray) ids = offered_ids(&w.g);
    request = g_strdup(g_ptr_array_index(ids, ids->len - 1));
    g_assert_cmpuint(count_id(ids, request), ==, 1);
  }
  /* The backoff fires: the same event, offered again (still no answer). */
  gh_clock_fake_advance(alice->clock, (gint64)RETRY_WAIT_S * G_USEC_PER_SEC);
  OfferWait again = { &w.g, request, 2 };
  spin_until(offered_times, &again, "the deletion retried");
  spin_until(request_in_state, &waiting, "the retry unanswered too");
  g_assert_nonnull(find_message(bob, room, "regrettable"));

  /* Quit with it unsent; the relay recovers; after the restart it goes. */
  w.g.close_on_event = FALSE;
  app_restart(alice);
  g_assert_null(find_message(alice, room, "regrettable"));
  StoredWait stored = { &w.g, request };
  spin_until(relay_stored, &stored, "the same deletion republished and stored");
  RequestWait settled = { alice, GH_STORE_OUTBOX_SETTLED };
  spin_until(request_in_state, &settled, "the deletion settled");
  MessageWait gone_at_bob = { bob, room, "regrettable" };
  spin_until(message_unlisted, &gone_at_bob, "the deletion reached Bob");
  world_down(&w);
}

/* nostrc-knbkr: a deletion request still waiting when its group is left is
 * cancelled and never sent: Bob's request loses its answer, he leaves, the
 * relay recovers and his leave goes through, and neither the leave's retries
 * nor a restart republish the request; Alice keeps the message. */
static void
test_delete_not_resent_after_leaving(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Leave first", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  GhMlsGroup *gb = join(bob, ALICE);
  wait_live(ga);
  send_text(bob, gb, "bob says");
  wait_message(alice, room, "bob says");
  StatusWait bob_sent = { bob, room, "bob says" };
  spin_until(sent, &bob_sent, "Bob's message sent");
  g_autofree gchar *target = g_strdup(gh_message_get_rumor_id(
    find_message(bob, room, "bob says")));
  g_assert_cmpint(gh_mls_service_leave_kind(bob->service, gb), ==, GH_MLS_LEAVE_EVERYONE);

  w.g.close_on_event = TRUE;
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_mls_service_delete_message(bob->service, gb, target, TRUE, &error));
  g_assert_no_error(error);
  RequestWait waiting = { bob, GH_STORE_OUTBOX_WAITING_RETRY };
  spin_until(request_in_state, &waiting, "Bob's deletion left for a retry");
  g_autofree gchar *request = NULL;
  {
    g_autoptr(GPtrArray) ids = offered_ids(&w.g);
    request = g_strdup(g_ptr_array_index(ids, ids->len - 1));
  }
  g_assert_true(gh_mls_service_leave(bob->service, gb, &error));
  g_assert_no_error(error);
  g_assert_true(gh_mls_group_get_leaving(gb));
  /* No more requests while leaving. */
  g_assert_false(gh_mls_service_send_deletion(bob->service, gb, target, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
  g_clear_error(&error);

  w.g.close_on_event = FALSE;
  wait_members(ga, 1);
  spin_until(group_ended, gb, "Bob's leave confirmed");
  g_assert_cmpint(gh_mls_group_get_end(gb), ==, GH_MLS_GROUP_END_LEFT);
  RequestWait cancelled = { bob, GH_STORE_OUTBOX_CANCELLED };
  spin_until(request_in_state, &cancelled, "the deletion cancelled with the group");

  app_restart(bob);
  g_assert_cmpint(request_state(bob), ==, GH_STORE_OUTBOX_CANCELLED);
  /* Alice's next message is stored after anything Bob's restart offered. */
  send_text(alice, ga, "after bob");
  StatusWait after = { alice, room, "after bob" };
  spin_until(sent, &after, "Alice's message after Bob left");
  g_autoptr(GPtrArray) ids = offered_ids(&w.g);
  g_assert_cmpuint(count_id(ids, request), ==, 1);   /* the lost first try only */
  StoredWait stored = { &w.g, request };
  g_assert_false(relay_stored(&stored));
  g_assert_nonnull(find_message(alice, room, "bob says"));
  world_down(&w);
}

static gboolean
welcome_waiting_retry(gpointer data)
{
  App *app = data;
  g_autoptr(GArray) ids = gh_store_outbox_list_unfinished(app->store, GH_STORE_BACKEND_MLS, NULL);
  for (guint i = 0; ids && i < ids->len; i++) {
    g_autoptr(GhStoreOutboxEntry) entry =
      gh_store_outbox_load(app->store, g_array_index(ids, gint64, i), NULL);
    if (entry && entry->state == GH_STORE_OUTBOX_WAITING_RETRY && entry->events->len == 1) {
      GhStoreOutboxEvent *event = entry->events->pdata[0];
      if (event->role == GH_STORE_OUTBOX_ROLE_WELCOME_WRAP)
        return TRUE;
    }
  }
  return FALSE;
}

static gboolean
welcome_ok_held(gpointer data)
{
  WireRelay *relay = data;
  return relay->held_oks->len > 0;
}

static void
test_worker_post_commit_welcome(void)
{
  World w;
  world_fake_clock = TRUE;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  wait_key_packages(&w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);
  GhMlsGroup *ga = create_group(alice, "Pending Welcome", (const guint[]){ BOB }, 1);
  GhMlsGroup *gb = join(bob, ALICE);
  const gchar *admins[] = { hex[ALICE], hex[BOB], NULL };
  OpWait promoted = {0};
  gh_mls_service_set_admins_async(alice->service, ga, admins, NULL, on_changed, &promoted);
  change(alice, &promoted);
  spin_until(became_admin, gb, "Bob becoming an admin");
  wait_live(ga);
  wait_live(gb);

  w.x.close_on_event = TRUE;
  const gchar *invitees[] = { hex[CAROL], NULL };
  OpWait added = {0};
  gh_mls_service_add_members_async(alice->service, ga, invitees, NULL, on_changed, &added);
  change(alice, &added);
  wait_members(gb, 3);
  spin_until(welcome_waiting_retry, alice, "the sealed Welcome saved for retry");
  g_autoptr(GPtrArray) prior = published(&w.x, 1059);
  g_assert_cmpuint(prior->len, >, 0);
  g_autofree gchar *saved_wrap = event_id_dup(prior->pdata[prior->len - 1]);

  /* Bob's inbound Commit, not a timer or restart, retries the stored wrap.
   * The publish OK is deliberately outside this store-read phase. */
  enable_mls_receive_probe(alice);
  w.x.close_on_event = FALSE;
  w.x.hold_oks = TRUE;
  g_auto(GhStoreGtkGuard) guard = gh_store_gtk_guard(alice->store);
  rename_group(bob, gb, "Retry the pending Welcome");
  NameWait renamed = { ga, "Retry the pending Welcome" };
  spin_until(name_is, &renamed, "Alice applying the inbound rename");
  spin_until(welcome_ok_held, &w.x, "the stored Welcome offered by the Commit continuation");
  g_autoptr(GPtrArray) retried = published(&w.x, 1059);
  g_autofree gchar *retried_id = event_id_dup(retried->pdata[retried->len - 1]);
  g_assert_cmpstr(retried_id, ==, saved_wrap);
  gh_store_gtk_guard_clear(&guard);
  wire_relay_release_oks(&w.x);
  join(carol, ALICE);
  world_down(&w);
}

static gboolean
pending_chat_stopped(gpointer data)
{
  StatusWait *wait = data;
  GhMessage *message = find_message(wait->app, wait->room_id, wait->text);
  return message && gh_message_get_status(message) == GH_MESSAGE_STATUS_NOT_SENT;
}

/* nostrc-49tse: leaving or removal stops pending chat, but an already
 * accepted message stays sent. Both outcomes survive a restart. */
static void
test_pending_chat_not_sent_when_group_ends(gconstpointer data)
{
  gboolean removed = GPOINTER_TO_INT(data);
  World w;
  if (removed)
    world_fake_clock = TRUE;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "End pending", (const guint[]){ BOB }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  GhMlsGroup *gb = join(bob, ALICE);
  wait_live(ga);
  send_text(bob, gb, "already sent");
  StatusWait accepted = { bob, room, "already sent" };
  spin_until(sent, &accepted, "the earlier message accepted");
  wait_message(alice, room, "already sent");
  w.g.close_on_event = TRUE;
  send_text(bob, gb, "cannot send later");
  StatusWait pending = { bob, room, "cannot send later" };
  spin_until(retrying_status, &pending, "the pending chat awaiting retry");
  g_autoptr(GPtrArray) attempts = published(&w.g, 445);
  g_autofree gchar *envelope = event_id_dup(g_ptr_array_index(attempts, attempts->len - 1));
  g_autoptr(GError) error = NULL;
  g_auto(GhStoreGtkGuard) guard = {0};
  if (removed) {
    enable_mls_receive_probe(bob);
    guard = gh_store_gtk_guard(bob->store);
    w.g.close_on_event = FALSE;
    const gchar *bob_only[] = { hex[BOB], NULL };
    OpWait removal = { 0 };
    gh_mls_service_remove_members_async(alice->service, ga, bob_only, NULL, on_changed,
                                       &removal);
    change(alice, &removal);
  } else {
    g_assert_true(gh_mls_service_leave(bob->service, gb, &error));
    g_assert_no_error(error);
    w.g.close_on_event = FALSE;
  }
  spin_until(group_ended, gb, "the group ended");
  g_assert_cmpint(gh_mls_group_get_end(gb), ==,
                  removed ? GH_MLS_GROUP_END_REMOVED : GH_MLS_GROUP_END_LEFT);
  GhMessage *message = find_message(bob, room, "cannot send later");
  g_assert_nonnull(message);
  g_assert_cmpint(gh_message_get_status(message), ==, GH_MESSAGE_STATUS_NOT_SENT);
  g_assert_true(pending_chat_stopped(&pending));
  g_assert_true(sent(&accepted));
  gh_store_gtk_guard_clear(&guard);
  app_restart(bob);
  message = find_message(bob, room, "cannot send later");
  g_assert_nonnull(message);
  g_assert_cmpint(gh_message_get_status(message), ==, GH_MESSAGE_STATUS_NOT_SENT);
  g_autoptr(GPtrArray) offered = offered_ids(&w.g);
  g_assert_cmpuint(count_id(offered, envelope), ==, 1);
  world_down(&w);
}

/* ---- Leaving (nostrc-2um6) ------------------------------------------------------------- */

typedef struct {
  GPtrArray *left;   /* hex of members reported gone */
} LeftLog;

static void
on_member_left(GhMlsGroup *group, const gchar *pubkey, gpointer data)
{
  (void)group;
  g_ptr_array_add(((LeftLog *)data)->left, g_strdup(pubkey));
}

static gboolean
is_leaving(gpointer data)
{
  return gh_mls_group_get_leaving(data);
}

typedef struct {
  WireRelay *relay;
  guint n;
} StoredAtLeast;

static gboolean
stored_at_least(gpointer data)
{
  StoredAtLeast *count = data;
  return count->relay->stored->len >= count->n;
}

static void
assert_one_departure(App *app, const gchar *room_id, const gchar *who)
{
  GhConversation *room = gh_conversation_store_lookup(app->model, room_id);
  g_assert_nonnull(room);
  g_autoptr(GVariant) departures = gh_conversation_load_departures(room);
  g_assert_nonnull(departures);
  g_assert_cmpuint(g_variant_n_children(departures), ==, 1);
  const gchar *pubkey;
  gint64 at;
  g_variant_get_child(departures, 0, "(&sx)", &pubkey, &at);
  g_assert_cmpstr(pubkey, ==, who);
  g_assert_cmpint(at, >, 0);
}

/* Carol (not an admin) leaves for everyone while Alice and Bob are offline:
 * her leave request survives a restart and is published again; when they
 * come back an admin commits it after the jitter, both report "member-left",
 * Carol's group ends as LEFT for good, and the two go on. Alice, an admin,
 * can only leave on this device (admins step down first).
 *
 * The MDK 0.8 variant keeps a permissive group (world_permissive_groups):
 * it is about the Remove-request path, which the app still takes in MDK 0.8
 * groups made before 0.12 and in those whose first invitee lacked SelfRemove
 * (nostrc-8ndz); self-remove-required covers the SelfRemove path of the
 * app's own MDK 0.8 groups. */
static void
member_leaves(gboolean legacy)
{
  World w;
  world_legacy_only = legacy;
  world_permissive_groups = legacy;   /* the Remove-request path (below) */
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  /* An adopted group (nostrc-lf62): every member supports SelfRemove, so
   * Carol's own leave proposal, which any member commits; an MDK 0.8 group
   * Groundhog made: a Remove request an admin commits (review M1). */
  const gboolean adopted = GH_MLS_ADOPTED_KEY_PACKAGES && !legacy;
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  wait_key_packages(&w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);
  GhMlsGroup *ga = create_group(alice, "Leavers", (const guint[]){ BOB, CAROL }, 2);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  GhMlsGroup *gb = join(bob, ALICE);
  GhMlsGroup *gc = join(carol, ALICE);
  wait_live(ga);
  LeftLog alice_log = { g_ptr_array_new_with_free_func(g_free) };
  LeftLog bob_log = { g_ptr_array_new_with_free_func(g_free) };
  g_signal_connect(ga, "member-left", G_CALLBACK(on_member_left), &alice_log);
  g_signal_connect(gb, "member-left", G_CALLBACK(on_member_left), &bob_log);

  g_assert_cmpint(gh_mls_service_leave_kind(alice->service, ga), ==, GH_MLS_LEAVE_DEVICE_ADMIN);
  g_assert_cmpint(gh_mls_group_get_adopted(ga), ==, adopted);
  g_assert_cmpint(gh_mls_service_leave_kind(carol->service, gc), ==,
                  adopted ? GH_MLS_LEAVE_EVERYONE : GH_MLS_LEAVE_ADMINS);

  set_online(alice, FALSE);
  set_online(bob, FALSE);
  StoredAtLeast proposal_kept = { &w.g, w.g.stored->len + 1 };
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_mls_service_leave(carol->service, gc, &error));
  g_assert_no_error(error);
  g_assert_true(gh_mls_group_get_leaving(gc));
  g_assert_cmpint(gh_mls_group_get_leave_via_admin(gc), ==, !adopted);
  g_assert_true(gh_mls_group_get_active(gc));
  g_assert_cmpint(gh_mls_service_leave_kind(carol->service, gc), ==,
                  GH_MLS_LEAVE_DEVICE_WAITING);
  g_assert_null(gh_mls_service_send(carol->service, gc, "still here?", &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
  g_clear_error(&error);

  spin_until(stored_at_least, &proposal_kept, "the relay keeping Carol's proposal");

  /* The leave request is durable: after a restart it is still Leaving. */
  app_restart(carol);
  gc = gh_mls_service_lookup(carol->service, room);
  g_assert_nonnull(gc);
  spin_until(is_leaving, gc, "Carol still leaving after a restart");

  /* Stop the Commit echo on both relays. Alice can update only from OK;
   * peers must wait for the actual Commit. */
  w.g.withhold_new = w.h.withhold_new = TRUE;
  set_online(alice, TRUE);
  wait_members(ga, 2);
  assert_one_departure(alice, room, hex[CAROL]);
  w.g.withhold_new = w.h.withhold_new = FALSE;
  WireStored *departure = last_stored_445(&w.g);
  wire_relay_release(&w.g, departure->id);
  wire_relay_release(&w.h, departure->id);
  set_online(bob, TRUE);
  wait_members(gb, 2);
  spin_until(group_ended, gc, "Carol's leave confirmed");
  g_assert_cmpint(gh_mls_group_get_end(gc), ==, GH_MLS_GROUP_END_LEFT);
  g_assert_false(gh_mls_group_get_leaving(gc));
  g_assert_null(gh_mls_group_get_removed_by(gc));
  g_assert_cmpuint(alice_log.left->len, ==, 1);
  g_assert_cmpstr(g_ptr_array_index(alice_log.left, 0), ==, hex[CAROL]);
  g_assert_cmpuint(bob_log.left->len, ==, 1);
  g_assert_cmpstr(g_ptr_array_index(bob_log.left, 0), ==, hex[CAROL]);
  g_assert_cmpuint(gh_mls_group_get_epoch(ga), ==, gh_mls_group_get_epoch(gb));

  assert_one_departure(alice, room, hex[CAROL]);
  assert_one_departure(bob, room, hex[CAROL]);
  assert_one_departure(carol, room, hex[CAROL]);
  /* Deliver the same Commit again, then a chat message on that relay as a
   * barrier. Neither an own relay echo nor a received duplicate adds a row. */
  wire_broadcast(&w.g, last_stored_445(&w.g));
  send_text(alice, ga, "after carol left");
  wait_message(bob, room, "after carol left");
  assert_one_departure(bob, room, hex[CAROL]);
  send_text(bob, gb, "bob after carol left");
  wait_message(alice, room, "bob after carol left");
  drain();
  g_assert_null(find_message(carol, room, "after carol left"));

  /* The leaver's history survives the final end and a restart. */
  app_restart(carol);
  gc = gh_mls_service_lookup(carol->service, room);
  g_assert_cmpint(gh_mls_group_get_end(gc), ==, GH_MLS_GROUP_END_LEFT);
  g_assert_false(gh_mls_group_get_active(gc));

  assert_one_departure(carol, room, hex[CAROL]);

  /* An admin's Leave is on this device only, and says so. */
  g_assert_true(gh_mls_service_leave(alice->service, ga, &error));
  g_assert_no_error(error);
  g_assert_cmpint(gh_mls_group_get_end(ga), ==, GH_MLS_GROUP_END_LEFT_DEVICE);
  g_assert_false(gh_mls_group_get_leaving(ga));
  g_signal_handlers_disconnect_by_data(ga, &alice_log);
  g_signal_handlers_disconnect_by_data(gb, &bob_log);
  g_ptr_array_unref(alice_log.left);
  g_ptr_array_unref(bob_log.left);
  world_down(&w);
}

#if GH_MLS_ADOPTED_KEY_PACKAGES
static void
admin_leaves(gboolean transfer)
{
  World w;
  world_up(&w, TRIO, 2);
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_key_packages(&w, TRIO, 2);
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Admin departure", (const guint[]){ BOB }, 1);
  GhMlsGroup *gb = join(bob, ALICE);
  wait_live(ga);

  if (!transfer) {
    const gchar *admins[] = { hex[ALICE], hex[BOB], NULL };
    OpWait promoted = {0};
    gh_mls_service_set_admins_async(alice->service, ga, admins, NULL, on_changed, &promoted);
    change(alice, &promoted);
    spin_until(became_admin, gb, "Bob becoming an admin");
  }

  guint64 epoch = gh_mls_group_get_epoch(ga);
  OpWait leave = {0};
  gh_mls_service_step_down_and_leave_async(alice->service, ga, transfer ? hex[BOB] : NULL,
                                           on_changed, &leave);
  change(alice, &leave);
  g_assert_false(gh_mls_group_get_is_admin(ga));
  g_assert_false(gh_mls_group_get_leave_via_admin(ga));
  spin_until(group_ended, ga, "admin departure confirmed");
  g_assert_cmpint(gh_mls_group_get_end(ga), ==, GH_MLS_GROUP_END_LEFT);
  wait_members(gb, 1);
  g_assert_true(gh_mls_group_get_is_admin(gb));
  g_assert_cmpuint(gh_mls_group_get_epoch(gb), ==, epoch + 2);
  g_auto(GStrv) members = gh_mls_group_dup_members(gb);
  g_assert_cmpstr(members[0], ==, hex[BOB]);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(gb));
  assert_one_departure(bob, room, hex[ALICE]);
  app_restart(bob);
  gb = gh_mls_service_lookup(bob->service, room);
  g_assert_nonnull(gb);
  wait_live(gb);   /* relay backfill has completed */
  assert_one_departure(bob, room, hex[ALICE]);
  world_down(&w);
}

static void test_coadmin_leaves(void) { admin_leaves(FALSE); }
static void test_last_admin_leaves(void) { admin_leaves(TRUE); }
#endif

static void
test_member_leaves(void)
{
  member_leaves(FALSE);
}

static void
test_member_leaves_legacy(void)
{
  member_leaves(TRUE);
}

static gboolean
group_left(gpointer data)
{
  return gh_mls_group_get_end(data) == GH_MLS_GROUP_END_LEFT;
}

typedef struct {
  GhMlsGroup *group;
  guint n;
} HeldMore;

static gboolean
held_more(gpointer data)
{
  HeldMore *wait = data;
  return gh_mls_group_get_unreadable(wait->group) >= wait->n;
}

static gboolean
leave_failed(gpointer data)
{
  return gh_mls_group_get_leave_failed(data);
}

/* nostrc-2um6 review H1: Bob, an admin who could commit Carol's leave,
 * receives Alice's Commit of it before the leave itself (here: withheld on
 * G until Bob caught up). He keeps the Commit, applies it once the proposal
 * arrives, and publishes no competing Commit of his own. */
static void
test_commit_before_proposal(gconstpointer data)
{
  World w;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  wait_key_packages(&w, TRIO, G_N_ELEMENTS(TRIO));
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);
  GhMlsGroup *ga = create_group(alice, "Reordered", (const guint[]){ BOB, CAROL }, 2);
  GhMlsGroup *gb = join(bob, ALICE);
  GhMlsGroup *gc = join(carol, ALICE);
  const gchar *admins[] = { hex[ALICE], hex[BOB], NULL };
  OpWait promoted = { 0 };
  gh_mls_service_set_admins_async(alice->service, ga, admins, NULL, on_changed, &promoted);
  change(alice, &promoted);
  spin_until(is_admin, gb, "Bob becoming an admin");
  wait_epoch(gc, (gint)gh_mls_group_get_epoch(ga));

  if (GPOINTER_TO_INT(data)) {
    enable_mls_receive_probe(bob);
    /* Observe the first actual proposal insert. Both connections need
     * the function at statement-prepare time, even for unrelated labels. */
    g_assert_cmpint(sqlite3_create_function(gh_store_get_db(bob->store),
      "test_mls_receive_on_worker", 0, SQLITE_UTF8 | SQLITE_INNOCUOUS, bob,
      mls_receive_worker_probe, NULL, NULL), ==, SQLITE_OK);
    g_assert_true(gh_store_exec(bob->store, "CREATE TABLE test_proposal_writer (worker INTEGER);"
      "CREATE TRIGGER worker_proposal AFTER INSERT ON mls_kv "
      "WHEN NEW.label='mls_group_proposal_slot' "
      "BEGIN INSERT INTO test_proposal_writer VALUES(test_mls_receive_on_worker()); END", NULL));
  }

  set_online(bob, FALSE);
  StoredAtLeast on_g = { &w.g, w.g.stored->len + 1 };
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_mls_service_leave(carol->service, gc, &error));
  g_assert_no_error(error);
  spin_until(stored_at_least, &on_g, "Carol's leave on G");
  g_autofree gchar *proposal_id = g_strdup(last_stored_445(&w.g)->id);
  wait_members(ga, 2);   /* Alice commits it */
  spin_until(group_left, gc, "Carol's leave committed");

  /* Bob comes back to the Commit alone, and catches up completely (within
   * one catch-up, Groundhog applies events oldest first anyway): the
   * Commit is held, waiting for its proposal. */
  wire_relay_withhold(&w.g, proposal_id);
  guint64 before = gh_mls_group_get_epoch(gb);
  HeldMore more = { gb, gh_mls_group_get_unreadable(gb) + 1 };
  set_online(bob, TRUE);
  wait_live(gb);
  spin_until(held_more, &more, "Bob holding the Commit");
  g_assert_cmpuint(gh_mls_group_get_epoch(gb), ==, before);
  guint stored = w.g.stored->len;
  guint held = gh_mls_group_get_unreadable(gb);

  g_auto(GhStoreGtkGuard) guard = {0};
  if (GPOINTER_TO_INT(data))
    guard = gh_store_gtk_guard(bob->store);
  wire_relay_release(&w.g, proposal_id);
  wait_members(gb, 2);
  g_assert_cmpuint(gh_mls_group_get_epoch(gb), ==, gh_mls_group_get_epoch(ga));
  wait_unreadable(gb, (gint)held - 1);   /* the held pass finished after applying the Commit */
  gh_store_gtk_guard_clear(&guard);
  if (GPOINTER_TO_INT(data)) {
    sqlite3_stmt *stmt = NULL;
    g_assert_cmpint(sqlite3_prepare_v2(gh_store_get_db(bob->store),
      "SELECT worker FROM test_proposal_writer ORDER BY rowid LIMIT 1",
      -1, &stmt, NULL), ==, SQLITE_OK);
    g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
    g_assert_cmpint(sqlite3_column_int(stmt, 0), ==, 1);
    sqlite3_finalize(stmt);
  }
  /* Past Bob's longest jitter: still no Commit of his. */
  gint64 until = g_get_monotonic_time() +
                 (GH_MLS_SERVICE_DEPARTURE_JITTER_MIN_MS + 4 * GH_MLS_SERVICE_DEPARTURE_JITTER_PER_MEMBER_MS +
                  1000) * 1000;
  while (g_get_monotonic_time() < until)
    g_main_context_iteration(NULL, FALSE);
  g_assert_cmpuint(w.g.stored->len, ==, stored);
  send_text(bob, gb, "after the reorder");
  wait_message(alice, gh_mls_group_get_room_id(ga), "after the reorder");
  world_down(&w);
}

/* nostrc-2um6 review L3: Carol's leave cannot go on once Alice makes her an
 * admin (admins cannot leave this way): the leave is dropped, the group
 * says so, and Carol can send again. */
static void
test_leave_failed(void)
{
  World w;
  const guint keys[] = { ALICE, CAROL };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *carol = &w.apps[CAROL];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  accept_contact(alice, CAROL);
  GhMlsGroup *ga = create_group(alice, "Promoted", (const guint[]){ CAROL }, 1);
  g_autofree gchar *room = g_strdup(gh_mls_group_get_room_id(ga));
  GhMlsGroup *gc = join(carol, ALICE);
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_mls_service_leave(carol->service, gc, &error));
  g_assert_true(gh_mls_group_get_leaving(gc));
  enable_mls_receive_probe(carol);
  g_auto(GhStoreGtkGuard) guard = gh_store_gtk_guard(carol->store);
  const gchar *admins[] = { hex[ALICE], hex[CAROL], NULL };
  OpWait promoted = { 0 };
  gh_mls_service_set_admins_async(alice->service, ga, admins, NULL, on_changed, &promoted);
  change(alice, &promoted);
  spin_until(leave_failed, gc, "Carol's leave dropped");
  gh_store_gtk_guard_clear(&guard);
  g_assert_false(gh_mls_group_get_leaving(gc));
  g_assert_true(gh_mls_group_get_active(gc));
  send_text(carol, gc, "staying after all");
  wait_message(alice, room, "staying after all");
  /* Leaving again clears it: an admin now, on this device only. */
  g_assert_cmpint(gh_mls_service_leave_kind(carol->service, gc), ==, GH_MLS_LEAVE_DEVICE_ADMIN);
  g_assert_true(gh_mls_service_leave(carol->service, gc, &error));
  g_assert_false(gh_mls_group_get_leave_failed(gc));
  g_assert_cmpint(gh_mls_group_get_end(gc), ==, GH_MLS_GROUP_END_LEFT_DEVICE);
  world_down(&w);
}

static gint64
social_scalar(App *app, const gchar *sql)
{
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint(sqlite3_prepare_v2(gh_store_get_db(app->store), sql, -1, &stmt, NULL), ==, SQLITE_OK);
  g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
  gint64 value = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return value;
}

static void
social_hide(App *app, const gchar *name, const gchar *value)
{
  GError *error = NULL;
  g_assert_true(gh_store_exec(app->store, "DELETE FROM social_mutes", &error));
  if (name) {
    sqlite3_stmt *stmt = NULL;
    g_assert_cmpint(sqlite3_prepare_v2(gh_store_get_db(app->store),
      "INSERT INTO social_mutes(entry_key,tag_name,value,position,is_private) VALUES(?1,?1,?2,0,1)",
      -1, &stmt, NULL), ==, SQLITE_OK);
    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, value, -1, SQLITE_STATIC);
    g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_DONE);
    sqlite3_finalize(stmt);
  }
  GhMessagePolicy *policy = gh_conversation_store_get_policy(app->model);
  g_assert_nonnull(policy);
  g_assert_true(gh_message_policy_refresh(policy, &error));
  g_assert_no_error(error);
  while (gh_message_policy_is_updating(policy)) {
    g_assert_null(gh_message_policy_get_error(policy));
    g_main_context_iteration(NULL, TRUE);
  }
}

static gboolean
social_welcome_declined(gpointer data)
{
  return social_scalar(data, "SELECT count(*) FROM mls_processed_welcomes WHERE state=2") > 0;
}

static void
test_hidden_inviter(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  accept_contact(alice, BOB);
  social_hide(bob, "p", hex[ALICE]);
  app_enable_store_worker(bob);
  GhMlsGroup *group = create_group(alice, "No hidden invitation", (const guint[]){ BOB }, 1);
  spin_until(social_welcome_declined, bob, "hidden Welcome processed as declined");
  g_assert_cmpuint(bob->invites, ==, 0);
  g_autoptr(GPtrArray) invites = gh_mls_service_list_invites(bob->service, NULL);
  g_assert_cmpuint(invites->len, ==, 0);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(bob->service)), ==, 0);
  g_assert_cmpint(social_scalar(bob, "SELECT count(*) FROM mls_welcomes"), ==, 0);
  g_assert_cmpint(social_scalar(bob, "SELECT count(*) FROM seen WHERE ns=1"), >, 0);
  social_hide(bob, NULL, NULL);
  drain();
  g_assert_cmpuint(bob->invites, ==, 0);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(bob->service)), ==, 0);
  g_assert_nonnull(group); /* borrowed from Alice's service */
  world_down(&w);
}

typedef struct { App *app; gint64 before; } SocialProcessed;
static gboolean
social_processed(gpointer data)
{
  SocialProcessed *wait = data;
  return social_scalar(wait->app, "SELECT count(*) FROM mls_processed_messages") > wait->before;
}

static void
test_hide_preserves_ratchet_and_commits(void)
{
  World w;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  accept_contact(alice, BOB);
  GhMlsGroup *ga = create_group(alice, "Hide test", (const guint[]){ BOB }, 1);
  GhMlsGroup *gb = join(bob, ALICE);
  const gchar *room = gh_mls_group_get_room_id(ga);
  social_hide(bob, "p", hex[ALICE]);
  SocialProcessed dropped = { bob, social_scalar(bob, "SELECT count(*) FROM mls_processed_messages") };
  send_text(alice, ga, "discarded by author policy");
  spin_until(social_processed, &dropped, "hidden application ratchet step");
  g_assert_null(find_message(bob, room, "discarded by author policy"));
  g_assert_cmpint(social_scalar(bob, "SELECT count(*) FROM messages WHERE body='discarded by author policy'"), ==, 0);
  guint64 epoch = gh_mls_group_get_epoch(gb);
  OpWait changed = { 0 };
  gh_mls_service_update_metadata_async(alice->service, ga, "Control still advances", NULL, NULL, on_changed, &changed);
  change(alice, &changed);
  NameWait name = { gb, "Control still advances" };
  spin_until(name_is, &name, "hidden author's metadata Commit");
  g_assert_cmpuint(gh_mls_group_get_epoch(gb), >, epoch);
  social_hide(bob, NULL, NULL);
  send_text(alice, ga, "readable after dropped generation");
  wait_message(bob, room, "readable after dropped generation");
  g_assert_null(find_message(bob, room, "discarded by author policy"));
  social_hide(bob, "word", "quiet");
  SocialProcessed retained = { bob, social_scalar(bob, "SELECT count(*) FROM mls_processed_messages") };
  send_text(alice, ga, "quiet retained payload");
  spin_until(social_processed, &retained, "retained hidden application ratchet step");
  g_assert_null(find_message(bob, room, "quiet retained payload"));
  g_assert_cmpint(social_scalar(bob, "SELECT count(*) FROM messages WHERE body='quiet retained payload' AND social_hidden=1"), ==, 1);
  social_hide(bob, NULL, NULL);
  g_assert_nonnull(find_message(bob, room, "quiet retained payload"));
  world_down(&w);
}

typedef struct { GListModel *activity; guint calls; } ActivityCommit;

static int
veto_activity_commit(void *data)
{
  ActivityCommit *commit = data;
  commit->calls++;
  g_assert_cmpuint(g_list_model_get_n_items(commit->activity), ==, 0);
  return 1;
}

static gboolean
worker_activity_listed(gpointer data)
{
  return g_list_model_get_n_items(data) == 1;
}

typedef struct {
  GListModel *model;
  const gchar *title;
} ActivityTitleWait;

static gboolean
activity_title_is(gpointer data)
{
  ActivityTitleWait *wait = data;
  g_autoptr(GhAgentActivityItem) item = g_list_model_get_item(wait->model, 0);
  return item && g_strcmp0(gh_agent_activity_item_get_presentation(item)->title, wait->title) == 0;
}

static void
test_activity_receive(void)
{
  World w;
  world_up(&w, TRIO, G_N_ELEMENTS(TRIO));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  GhMlsGroup *ga, *gb, *gc;
  g_autofree gchar *room = NULL;
  trio_two_admins(&w, &ga, &gb, &gc, &room);
  const gchar *group = gh_mls_group_get_group_id(gb);
  gint64 now = g_get_real_time() / G_USEC_PER_SEC;
  g_autoptr(GListModel) model = watch_activity(bob, room);
  g_autofree gchar *inner = activity_inner(hex[ALICE], 1201, now, TURN_TAGS, "Turn root");
  g_autofree gchar *envelope = activity_envelope(alice, ga, inner);
  gint64 processed = social_scalar(bob, "SELECT count(*) FROM mls_processed_messages");
  ActivityCommit commit = { .activity = model };
  sqlite3 *db = gh_store_get_db(bob->store);
  sqlite3_commit_hook(db, veto_activity_commit, &commit);
  g_test_expect_message(NULL, G_LOG_LEVEL_MESSAGE, "*could not store an encrypted group event*");
  g_assert_false(gh_mls_service_test_receive_event(gb, envelope));
  g_test_assert_expected_messages();
  sqlite3_commit_hook(db, NULL, NULL);
  g_assert_cmpuint(commit.calls, ==, 1);
  g_assert_cmpuint(g_list_model_get_n_items(model), ==, 0);
  g_assert_cmpint(social_scalar(bob, "SELECT count(*) FROM agent_activity_events"), ==, 0);
  g_assert_cmpint(social_scalar(bob, "SELECT count(*) FROM mls_processed_messages"), ==, processed);

  /* The same event must still decrypt and commit: neither the generation
   * nor the processed-envelope mark escaped the rolled-back transaction. */
  wait_live(gb);
  enable_mls_receive_probe(bob);
  g_assert_true(gh_store_exec(bob->store, "CREATE TRIGGER worker_activity BEFORE INSERT "
    "ON agent_activity_events BEGIN SELECT test_mls_receive_on_worker(); END", NULL));
  wire_relay_inject(&w.g, envelope);
  spin_until(worker_activity_listed, model, "the committed activity on Bob's worker");
  g_autoptr(GhAgentActivityItem) item = g_list_model_get_item(model, 0);
  const gchar *root = gh_agent_activity_item_get_root_id(item);
  g_assert_cmpstr(gh_agent_activity_item_get_presentation(item)->title, ==, "Working");
  g_autoptr(GPtrArray) rows = gh_store_agent_activity_query_chain(bob->store, GH_STORE_BACKEND_MLS,
    group, hex[ALICE], root, now, NULL);
  g_assert_nonnull(rows);
  g_assert_cmpuint(rows->len, ==, 1);
  GhStoreAgentActivityRow *row = rows->pdata[0];
  g_assert_true(row->has_mls_epoch);
  g_assert_cmpuint(row->mls_epoch, ==, gh_mls_group_get_epoch(gb));

  g_autofree gchar *edit_tags = g_strdup_printf(
    "[[\"e\",\"%s\"],[\"v\",\"8\"],[\"state\",\"done\"],[\"title\",\"Done\"],[\"harness\",\"openclaw\"],"
    "[\"seq\",\"9\"],[\"item_id\",\"turn-1\"],[\"fields\",\"{\\\"type\\\":\\\"turn\\\",\\\"body\\\":{\\\"started_by\\\":\\\"user\\\"}}\"]]", root);
  g_autofree gchar *edit = activity_inner(hex[ALICE], 1009, now, edit_tags, "Turn revision");
  g_autofree gchar *edit_envelope = activity_envelope(alice, ga, edit);
  wire_relay_inject(&w.g, edit_envelope);
  ActivityTitleWait edited_title = { model, "Done" };
  spin_until(activity_title_is, &edited_title, "the committed activity revision on Bob's worker");
  g_autoptr(GhAgentActivityItem) edited = g_list_model_get_item(model, 0);
  g_assert_true(edited == item);
  g_assert_cmpstr(gh_agent_activity_item_get_presentation(item)->title, ==, "Done");
  g_assert_cmpint(social_scalar(bob, "SELECT count(*) FROM messages WHERE kind IN (1201,1009)"), ==, 0);

  const struct { gint kind; const gchar *tags, *content; } examples[] = {
    { 1201, "[[\"v\",\"bad\"]]", "{\"text\":\"must not fall back\"}" },
    { 1201, "[[\"status\",\"working\"]]", "{\"text\":\"legacy status\"}" },
    { 1202, "[[\"operation\",\"tool\"]]", "{\"text\":\"legacy operation\"}" },
    { 1200, "[]", "hidden stream" },
    { 9, "[[\"turn\",\"turn-1\"],[\"phase\",\"commentary\"]]", "ordinary commentary" },
  };
  for (guint i = 0; i < G_N_ELEMENTS(examples); i++) {
    g_autofree gchar *payload = activity_inner(hex[ALICE], examples[i].kind, now,
      examples[i].tags, examples[i].content);
    g_autofree gchar *event = activity_envelope(alice, ga, payload);
    g_assert_true(gh_mls_service_test_receive_event(gb, event));
  }
  g_assert_cmpuint(g_list_model_get_n_items(model), ==, 1);
  g_assert_cmpint(social_scalar(bob, "SELECT count(*) FROM messages WHERE kind=1201"), ==, 1);
  g_assert_cmpint(social_scalar(bob, "SELECT count(*) FROM messages WHERE kind=1202"), ==, 1);
  g_assert_nonnull(find_message(bob, room, "ordinary commentary"));
  app_restart(bob);
  g_autoptr(GListModel) restored = watch_activity(bob, room);
  g_assert_cmpuint(g_list_model_get_n_items(restored), ==, 1);
  g_autoptr(GhAgentActivityItem) replay = g_list_model_get_item(restored, 0);
  g_assert_cmpstr(gh_agent_activity_item_get_presentation(replay)->title, ==, "Done");
  GhConversation *conversation = gh_conversation_store_lookup(bob->model, room);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 3);
  world_down(&w);
}

static void
test_stale_welcome(void)
{
  World w;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_key_packages(&w, keys, G_N_ELEMENTS(keys));
  GhNip17Message welcome = { .account_pubkey = hex[BOB] };
  g_autoptr(GError) error = NULL;
  g_assert_false(gh_mls_service_test_receive_welcome(alice->service, &welcome, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error(&error);
  welcome.account_pubkey = hex[ALICE];
  set_online(alice, FALSE);
  g_assert_false(gh_mls_service_test_receive_welcome(alice->service, &welcome, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error(&error);
  g_autoptr(GPtrArray) invites = gh_mls_service_list_invites(alice->service, &error);
  g_assert_no_error(error);
  g_assert_nonnull(invites);
  g_assert_cmpuint(invites->len, ==, 0);
  world_down(&w);
}

int
main(int argc, char **argv)
{
  g_test_init(&argc, &argv, NULL);
  mls_world_init();
  g_test_add_func("/groundhog/mls-service/key-packages", test_key_packages);
  g_test_add_data_func("/groundhog/mls-service/cancel-create-lookup", GINT_TO_POINTER(0), test_cancel_invitee_lookup);
  g_test_add_data_func("/groundhog/mls-service/cancel-add-lookup", GINT_TO_POINTER(1), test_cancel_invitee_lookup);
  g_test_add_data_func("/groundhog/mls-service/offline-create-lookup", GINT_TO_POINTER(3), test_cancel_invitee_lookup);
  g_test_add_func("/groundhog/mls-service/network-flap-not-account-change", test_network_flap_is_not_account_change);
  g_test_add_data_func("/groundhog/mls-service/round-create-failure", GUINT_TO_POINTER(1), test_round_launch_failure);
  g_test_add_data_func("/groundhog/mls-service/round-urls-failure", GUINT_TO_POINTER(2), test_round_launch_failure);
  g_test_add_data_func("/groundhog/mls-service/round-start-failure", GUINT_TO_POINTER(3), test_round_launch_failure);
#if GH_MLS_ADOPTED_KEY_PACKAGES
  g_test_add_func("/groundhog/mls-service/create-in-format", test_create_in_format);
#endif
  g_test_add_func("/groundhog/mls-service/worker-eose-upgrade-eligibility",
                  test_worker_eose_upgrade_eligibility);
  g_test_add_data_func("/groundhog/mls-service/worker-live-receive", GINT_TO_POINTER(FALSE),
                       test_receive_worker);
  g_test_add_data_func("/groundhog/mls-service/worker-backfill-receive", GINT_TO_POINTER(TRUE),
                       test_receive_worker);
  g_test_add_func("/groundhog/mls-service/departure-window-worker", test_departure_window_worker);
  g_test_add_func("/groundhog/mls-service/group-lifecycle", test_group_lifecycle);
  g_test_add_func("/groundhog/mls-service/group-lifecycle-legacy", test_group_lifecycle_legacy);
  g_test_add_func("/groundhog/mls-service/member-leaves", test_member_leaves);
  g_test_add_func("/groundhog/mls-service/member-leaves-legacy", test_member_leaves_legacy);
  g_test_add_data_func("/groundhog/mls-service/commit-before-proposal", NULL,
                       test_commit_before_proposal);
  g_test_add_data_func("/groundhog/mls-service/commit-before-proposal-worker", GINT_TO_POINTER(TRUE),
                       test_commit_before_proposal);
  g_test_add_func("/groundhog/mls-service/leave-failed", test_leave_failed);
  g_test_add_func("/groundhog/mls-service/restart-mid-commit", test_restart_mid_commit);
  g_test_add_func("/groundhog/mls-service/account-switch", test_account_switch);
  g_test_add_func("/groundhog/mls-service/reactions-after-account-switch",
                  test_reactions_after_account_switch);
  g_test_add_func("/groundhog/mls-service/delete-messages", test_delete_messages);
  g_test_add_func("/groundhog/mls-service/delete-retried-after-restart",
                  test_delete_retried_after_restart);
  g_test_add_func("/groundhog/mls-service/delete-not-resent-after-leaving",
                  test_delete_not_resent_after_leaving);
  g_test_add_func("/groundhog/mls-service/future-replay-moves-no-cursor",
                  test_future_replay_moves_no_cursor);
  g_test_add_func("/groundhog/mls-service/held-until-commit", test_held_until_commit);
  g_test_add_func("/groundhog/mls-service/junk-does-not-evict", test_junk_does_not_evict);
  g_test_add_func("/groundhog/mls-service/decrypt-pending-honest", test_decrypt_pending_honest);
  g_test_add_func("/groundhog/mls-service/retained-commit-retries-held",
                  test_retained_commit_retries_held);
  g_test_add_func("/groundhog/mls-service/branch-event-outlives-commits",
                  test_branch_event_outlives_commits);
  g_test_add_func("/groundhog/mls-service/capacity-refusal-held-not-junk",
                  test_capacity_refusal_held_not_junk);
  g_test_add_func("/groundhog/mls-service/conflict-restores-messages", test_conflict_restores_messages);
  g_test_add_func("/groundhog/mls-agent-activity/withdrawal", test_conflict_withdraws_messages);
  g_test_add_func("/groundhog/mls-agent-activity/codec", test_activity_codec);
  g_test_add_func("/groundhog/mls-agent-activity/reducer", test_activity_reducer);
  g_test_add_func("/groundhog/mls-agent-activity/receive", test_activity_receive);
  g_test_add_func("/groundhog/mls-service/losing-removal-reactivates",
                  test_losing_removal_reactivates);
  g_test_add_func("/groundhog/mls-service/removal-from-held-queue", test_removal_from_held_queue);
  g_test_add_func("/groundhog/mls-service/contested-removal-stops-listening",
                  test_contested_removal_stops_listening);
  g_test_add_func("/groundhog/mls-service/join-reads-from-welcome",
                  test_join_reads_from_welcome);
  g_test_add_func("/groundhog/mls-service/delivery-relay-outcomes", test_delivery_relay_outcomes);
  g_test_add_func("/groundhog/mls-service/send-republished-after-restart",
                  test_send_republished_after_restart);
  g_test_add_data_func("/groundhog/mls-service/poll-retried", GINT_TO_POINTER(FALSE), test_poll_vote_retried);
  g_test_add_data_func("/groundhog/mls-service/vote-retried", GINT_TO_POINTER(TRUE), test_poll_vote_retried);
  g_test_add_data_func("/groundhog/mls-service/pending-chat-not-sent-when-group-ends",
                       GINT_TO_POINTER(FALSE), test_pending_chat_not_sent_when_group_ends);
  g_test_add_func("/groundhog/mls-service/worker-post-commit-welcome", test_worker_post_commit_welcome);
  g_test_add_data_func("/groundhog/mls-service/pending-chat-not-sent-when-removed",
                       GINT_TO_POINTER(TRUE), test_pending_chat_not_sent_when_group_ends);
  g_test_add_func("/groundhog/mls-service/poll-restored-after-restart",
                  test_poll_restored_after_restart);
  g_test_add_func("/groundhog/mls-service/same-text-two-groups", test_same_text_two_groups);
  g_test_add_func("/groundhog/mls-service/burst-then-commit-accepted",
                  test_burst_then_commit_accepted);
  g_test_add_func("/groundhog/mls-service/change-retried-after-event-rate",
                  test_change_retried_after_event_rate);
  g_test_add_func("/groundhog/mls-service/second-admin-invites", test_second_admin_invites);
  g_test_add_func("/groundhog/mls-service/catch-up-2-commits", test_catch_up_2);
  g_test_add_func("/groundhog/mls-service/catch-up-4-commits", test_catch_up_4);
  g_test_add_func("/groundhog/mls-service/catch-up-5-commits", test_catch_up_5);
  g_test_add_func("/groundhog/mls-service/catch-up-past-relay-cap", test_catch_up_past_relay_cap);
  g_test_add_func("/groundhog/mls-service/catch-up-two-relays-partial",
                  test_catch_up_two_relays_partial);
  g_test_add_func("/groundhog/mls-service/backfill-store-bounded", test_backfill_store_bounded);
  g_test_add_func("/groundhog/mls-service/late-relay-retained-generations", test_late_relay_retained_generations);
  g_test_add_func("/groundhog/mls-service/stalled-relay-given-up", test_stalled_relay_given_up);
  g_test_add_func("/groundhog/mls-service/busy-group-stalled-relay",
                  test_busy_group_stalled_relay);
  g_test_add_func("/groundhog/mls-service/stale-welcome", test_stale_welcome);
  g_test_add_data_func("/groundhog/mls-service/same-second-generations", GUINT_TO_POINTER(0), test_same_second_generations);
  g_test_add_data_func("/groundhog/mls-service/same-second-after-commit", GUINT_TO_POINTER(1), test_same_second_generations);
  g_test_add_data_func("/groundhog/mls-service/same-second-mixed-held-backfill", GUINT_TO_POINTER(2), test_same_second_generations);
  g_test_add_func("/groundhog/mls-service/catch-up-over-200", test_catch_up_over_200);
  g_test_add_func("/groundhog/mls-service/join-commit-pins-no-cursor",
                  test_join_commit_pins_no_cursor);
  g_test_add_func("/groundhog/mls-service/failed-relay-holds-the-cursor",
                  test_failed_relay_holds_the_cursor);
  g_test_add_func("/groundhog/mls-service/account-proof-enrollment",
                  test_account_proof_enrollment);
#if GH_MLS_SERVICE_ACCOUNT_PROOF
  g_test_add_func("/groundhog/mls-service/deferred-add-attributed", test_deferred_add_attributed);
  g_test_add_func("/groundhog/mls-service/deferred-batch-attribution", test_deferred_batch_attribution);
  g_test_add_func("/groundhog/mls-service/unproven-member-identity",
                  test_unproven_member_identity);
  g_test_add_func("/groundhog/mls-service/own-commit-echo-before-ok",
                  test_own_commit_echo_before_ok);
  g_test_add_func("/groundhog/mls-service/refused-change-honest", test_refused_change_honest);
  g_test_add_func("/groundhog/mls-service/forged-member-refused", test_forged_member_refused);
#if GH_MLS_ADOPTED_KEY_PACKAGES
  g_test_add_func("/groundhog/mls-service/adopted-change-refused", test_adopted_change_refused);
  g_test_add_func("/groundhog/mls-service/routing-rotation", test_routing_rotation);
  g_test_add_func("/groundhog/mls-service/routing-retention", test_routing_retention);
#endif
  g_test_add_func("/groundhog/mls-service/invite-address-taken", test_invite_address_taken);
  g_test_add_func("/groundhog/mls-service/self-remove-required", test_self_remove_required);
#ifdef MARMOT_TEST_HOOKS
  g_test_add_func("/groundhog/mls-service/invitee-without-self-remove",
                  test_invitee_without_self_remove);
#endif
  g_test_add_func("/groundhog/mls-service/background-upgrade", test_background_upgrade);
  g_test_add_func("/groundhog/mls-service/joined-group-never-upgraded",
                  test_joined_group_never_upgraded);
  g_test_add_func("/groundhog/mls-service/unrecorded-group-never-upgraded",
                  test_unrecorded_group_never_upgraded);
  g_test_add_func("/groundhog/mls-service/routing-dead-earlier-relay",
                  test_routing_dead_earlier_relay);
  g_test_add_func("/groundhog/mls-service/unproven-invitee",
                  test_unproven_invitee);
#endif
  g_test_add_func("/groundhog/mls-service/hidden-inviter-declined", test_hidden_inviter);
  g_test_add_func("/groundhog/mls-service/hide-preserves-ratchet-and-commits", test_hide_preserves_ratchet_and_commits);
#if GH_MLS_ADOPTED_KEY_PACKAGES
  g_test_add_func("/groundhog/mls-service/coadmin-leaves", test_coadmin_leaves);
  g_test_add_func("/groundhog/mls-service/last-admin-leaves", test_last_admin_leaves);
#endif
  gint rc = g_test_run();
  mls_world_finish();
  return rc;
}
