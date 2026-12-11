/* Uses the same isolated account, fake clock and authenticated relay as W3. */
#include "gh-store-buzz.h"
#include "gh-buzz-workspace-private.h"
#define READ_OTHER "00000000-0000-4000-a000-000000000001"
#define READ_ANCHOR "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
#define READ_ROOT "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
#define READ_REPLY "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"
#define READ_NEW "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd"

static const gchar read_first[] =
  "{\"channels\":[{\"channel_id\":\"" READ_OTHER "\",\"unread\":true,\"mentions\":99,"
  "\"latest_id\":null,\"read_through_id\":null,\"threads\":[]}],\"next_cursor\":\"" READ_OTHER "\"}";
static const gchar read_rows[] =
  "{\"channels\":[{\"channel_id\":\"" BUZZ_CHAN "\",\"unread\":true,\"mentions\":3,"
  "\"latest_id\":\"" READ_ANCHOR "\",\"read_through_id\":null,\"extension\":123,\"threads\":["
  "{\"root_id\":\"" READ_ROOT "\",\"unread\":true,\"mentions\":2,"
  "\"latest_id\":\"" READ_REPLY "\",\"read_through_id\":null}]}],\"next_cursor\":null}";

static void
read_release(Nip29Relay *relay)
{
  g_assert_nonnull(relay->buzz_pending_read);
  soup_server_message_unpause(relay->buzz_pending_read);
  g_clear_object(&relay->buzz_pending_read);
}

static GhBuzzWorkspace *
read_fixture(BuzzFixture *f, gboolean enabled)
{
  buzz_up(f);
  f->relay.buzz_member = TRUE;
  f->relay.buzz_read_v1 = enabled;
  f->relay.buzz_read_sidebar = read_rows;
  Nip29TestGroup *chat = nip29_add_group(&f->relay, BUZZ_CHAN, "Main");
  nip29_set_member(&f->relay, chat, hex_alice, NULL);
  nip29_set_member(&f->relay, chat, hex_bob, NULL);
  return buzz_add(f);
}

static gboolean
read_rows_ready(gpointer data)
{
  g_autoptr(GPtrArray) rows = gh_buzz_workspace_read_rows(data, BUZZ_CHAN);
  return rows && rows->len == 2;
}

static GPtrArray *
read_intents(BuzzFixture *f)
{
  g_autoptr(GError) error = NULL;
  GPtrArray *intents = gh_store_buzz_list_intents(f->core.store, f->relay.url, 10, NULL, &error);
  g_assert_no_error(error);
  return intents;
}

static void
read_test_fallback(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = read_fixture(&f, FALSE);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  BuzzCountWait wait = {gh_buzz_workspace_get_channels(workspace), 1};
  gh_test_spin_until(buzz_count_is, &wait);
  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_CHAN);
  wait_read(room, GH_NIP29_READ_LIVE);
  g_assert_false(gh_buzz_workspace_read_sync_supported(workspace));
  g_assert_null(gh_buzz_workspace_read_rows(workspace, BUZZ_CHAN));
  gh_buzz_workspace_mark_through(workspace, BUZZ_CHAN, NULL, READ_ANCHOR);
  gh_buzz_workspace_refresh_read_state(workspace);
  live_post(&f.relay, KEY_BOB, BUZZ_CHAN, "local unread");
  TextWait text = { &f.core, room, "local unread" };
  gh_test_spin_until(text_listed, &text);
  g_autoptr(GhConversation) conversation = gh_nip29_room_dup_buzz_conversation(room);
  g_assert_cmpuint(gh_conversation_get_unread_count(conversation), ==, 1);
  g_assert_cmpuint(f.relay.buzz_read_gets, ==, 0);
  g_assert_cmpuint(f.relay.buzz_read_posts, ==, 0);
  buzz_down(&f);
}

static void
read_test_paging_and_outcomes(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = read_fixture(&f, TRUE);
  f.relay.buzz_read_first_page = read_first;
  gh_test_spin_until(read_rows_ready, workspace);
  g_assert_cmpuint(f.relay.buzz_read_gets, ==, 2);
  g_assert_cmpstr(f.relay.buzz_read_query, ==, "limit=1&cursor=" READ_OTHER);
  g_assert_null(gh_buzz_workspace_read_rows(workspace, READ_OTHER));
  g_autoptr(GPtrArray) rows = gh_buzz_workspace_read_rows(workspace, BUZZ_CHAN);
  const GhStoreBuzzReadRow *channel = g_ptr_array_index(rows, 0), *thread = g_ptr_array_index(rows, 1);
  g_assert_cmpstr(channel->root_id, ==, "");
  g_assert_cmpint(channel->mentions, ==, 3);
  g_assert_cmpstr(thread->root_id, ==, READ_ROOT);
  g_assert_cmpint(thread->mentions, ==, 2);
  g_assert_cmpint(thread->unread, ==, 1);

  f.relay.buzz_hold_read = TRUE;
  f.relay.buzz_read_outcomes = "{\"outcomes\":[{\"status\":\"unknown\",\"retryable\":true}]}";
  gh_buzz_workspace_mark_through(workspace, BUZZ_CHAN, READ_ROOT, READ_ANCHOR);
  gh_buzz_workspace_mark_through(workspace, BUZZ_CHAN, NULL, READ_ANCHOR);
  g_autoptr(GPtrArray) pending = read_intents(&f);
  g_assert_cmpuint(pending->len, ==, 1); /* persisted before signing/sending */
  g_assert_cmpstr(((GhStoreBuzzReadIntent *)g_ptr_array_index(pending, 0))->root_id, ==, "");
  wait_count(&f.relay.buzz_read_posts, 1);
  g_assert_nonnull(strstr(f.relay.buzz_read_body, READ_ANCHOR));
  g_assert_null(strstr(f.relay.buzz_read_body, "root_id"));
  gh_buzz_workspace_mark_through(workspace, BUZZ_CHAN, READ_ROOT, READ_REPLY);
  f.relay.buzz_hold_read = FALSE;
  f.relay.buzz_read_outcomes = "{\"outcomes\":[{\"status\":\"blocked\"}]}";
  read_release(&f.relay);
  wait_count(&f.relay.buzz_read_posts, 2);
  g_assert_nonnull(strstr(f.relay.buzz_read_body, READ_ROOT));
  g_assert_nonnull(strstr(f.relay.buzz_read_body, READ_REPLY));
  wait_count(&f.relay.buzz_read_gets, 3);
  g_assert_cmpstr(f.relay.buzz_read_query, ==, "channel_ids=" BUZZ_CHAN);
  g_clear_pointer(&pending, g_ptr_array_unref);
  pending = read_intents(&f);
  g_assert_cmpuint(pending->len, ==, 1);
  g_assert_cmpstr(((GhStoreBuzzReadIntent *)g_ptr_array_index(pending, 0))->message_id, ==, READ_ANCHOR);

  /* Restart the actual account store and services, not just the request loop. */
  gh_test_release(g_steal_pointer(&f.service));
  g_clear_object(&workspace);
  restart(&f.core);
  g_autoptr(GhNetHttp) http = gh_net_http_new(f.core.settings);
  f.relay.buzz_read_first_page = NULL;
  f.relay.buzz_read_outcomes = "{\"outcomes\":[{\"status\":\"invalid\"}]}";
  f.service = gh_buzz_service_new(f.core.store, f.core.accounts, f.core.service, http, NULL);
  g_assert_nonnull(f.service);
  workspace = gh_buzz_service_lookup_workspace(f.service, f.relay.url);
  g_assert_nonnull(workspace);
  wait_count(&f.relay.buzz_read_posts, 3);
  g_assert_nonnull(strstr(f.relay.buzz_read_body, READ_ANCHOR));
  wait_count(&f.relay.buzz_read_gets, 5);
  g_clear_pointer(&pending, g_ptr_array_unref);
  pending = read_intents(&f);
  g_assert_cmpuint(pending->len, ==, 0);

  GhStoreBuzzReadIntent intent = {.channel_id = BUZZ_CHAN, .message_id = READ_NEW,
                                 .queued_at = gh_clock_get_real_time(f.core.clock)};
  g_assert_true(gh_store_buzz_queue_read(f.core.store, f.relay.url, &intent, NULL));
  g_assert_true(gh_buzz_service_remove_workspace(f.service, workspace, NULL));
  g_clear_pointer(&pending, g_ptr_array_unref);
  pending = read_intents(&f);
  g_assert_cmpuint(pending->len, ==, 0);
  buzz_down(&f);
}

static void
read_test_live_and_stale_ack(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = read_fixture(&f, TRUE);
  gh_test_spin_until(read_rows_ready, workspace);
  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_CHAN);
  wait_read(room, GH_NIP29_READ_LIVE);
  live_post(&f.relay, KEY_BOB, BUZZ_CHAN, "eligible live arrival");
  wait_count(&f.relay.buzz_read_gets, 2);
  g_assert_cmpstr(f.relay.buzz_read_query, ==, "channel_ids=" BUZZ_CHAN);

  f.relay.buzz_hold_read = TRUE;
  f.relay.buzz_read_outcomes = "{\"outcomes\":[{\"status\":\"applied\"}],\"channels\":[{\"channel_id\":\""
    BUZZ_CHAN "\",\"unread\":false,\"mentions\":0,\"latest_id\":\"" READ_ANCHOR
    "\",\"read_through_id\":\"" READ_ANCHOR "\",\"threads\":[]}]}";
  gh_buzz_workspace_mark_through(workspace, BUZZ_CHAN, NULL, READ_ANCHOR);
  wait_count(&f.relay.buzz_read_posts, 1);
  g_autoptr(GPtrArray) intents = read_intents(&f);
  g_assert_cmpuint(intents->len, ==, 1);
  const GhStoreBuzzReadIntent *sent = g_ptr_array_index(intents, 0);
  /* Replace the durable operand while a response for the old one is held. */
  GhStoreBuzzReadIntent replacement = {.channel_id = BUZZ_CHAN, .message_id = READ_NEW,
                                       .queued_at = sent->queued_at + 1};
  g_assert_true(gh_store_buzz_queue_read(f.core.store, f.relay.url, &replacement, NULL));
  f.relay.buzz_read_outcomes = "{\"outcomes\":[{\"status\":\"applied\"}]}";
  read_release(&f.relay);
  wait_count(&f.relay.buzz_read_posts, 2);
  g_assert_nonnull(strstr(f.relay.buzz_read_body, READ_NEW));
  g_clear_pointer(&intents, g_ptr_array_unref);
  intents = read_intents(&f);
  g_assert_cmpuint(intents->len, ==, 1);
  g_assert_cmpstr(((GhStoreBuzzReadIntent *)g_ptr_array_index(intents, 0))->message_id, ==, READ_NEW);
  g_autoptr(GPtrArray) rows = gh_buzz_workspace_read_rows(workspace, BUZZ_CHAN);
  g_assert_nonnull(rows);
  g_assert_cmpuint(rows->len, ==, 2);
  g_assert_cmpint(((GhStoreBuzzReadRow *)g_ptr_array_index(rows, 0))->mentions, ==, 3);
  f.relay.buzz_hold_read = FALSE;
  read_release(&f.relay);
  wait_count(&f.relay.buzz_read_gets, 3);
  g_clear_pointer(&intents, g_ptr_array_unref);
  intents = read_intents(&f);
  g_assert_cmpuint(intents->len, ==, 0);

  /* Re-admission with the capability withdrawn drops the projections and
   * stops uploading previously queued anchors. */
  g_assert_true(gh_store_buzz_queue_read(f.core.store, f.relay.url, &replacement, NULL));
  f.relay.buzz_read_v1 = FALSE;
  gh_buzz_workspace_retry(workspace);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  g_assert_false(gh_buzz_workspace_read_sync_supported(workspace));
  g_assert_null(gh_buzz_workspace_read_rows(workspace, BUZZ_CHAN));
  g_clear_pointer(&intents, g_ptr_array_unref);
  intents = read_intents(&f);
  g_assert_cmpuint(intents->len, ==, 0);
  g_assert_cmpuint(f.relay.buzz_read_posts, ==, 2);
  buzz_down(&f);
}

static void
read_test_create_and_leave(void)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  f.relay.buzz_member = f.relay.buzz_admin = f.relay.buzz_read_v1 = TRUE;
  f.relay.buzz_admin_hold_state = TRUE;
  const gchar *keys[] = { hex_alice, NULL };
  buzz_dm_roster(&f.relay, keys);
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  wait_count(&f.relay.buzz_read_gets, 1);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *id = NULL;
  g_autoptr(GhNip29Op) create = gh_buzz_admin_create(workspace, "Read-state room", NULL, "stream",
    TRUE, FALSE, FALSE, &id, &error);
  g_assert_no_error(error);
  g_assert_nonnull(create);
  wait_op(create, GH_NIP29_OP_ACCEPTED);
  g_assert_cmpuint(f.relay.buzz_read_gets, ==, 1);
  g_assert_null(gh_buzz_workspace_dup_channel_room(workspace, id));
  Nip29TestGroup *group = g_hash_table_lookup(f.relay.groups, id);
  nip29_publish_state(&f.relay, group);
  buzz_admin_notice(&f.relay, 44100, id, hex_alice);
  wait_count(&f.relay.buzz_read_gets, 2);
  g_autofree gchar *query = g_strdup_printf("channel_ids=%s", id);
  g_assert_cmpstr(f.relay.buzz_read_query, ==, query);
  g_autoptr(GhNip29Room) room = gh_buzz_workspace_dup_channel_room(workspace, id);
  g_assert_nonnull(room);
  gint64 store_id = gh_nip29_room_get_store_id(room);
  g_assert_true(gh_buzz_workspace_set_read_sync(workspace, FALSE, &error));
  GhStoreBuzzReadRow row = {.unread = 1, .latest_id = READ_ANCHOR};
  GhStoreBuzzReadIntent intent = {.channel_id = id, .message_id = READ_ANCHOR,
    .queued_at = gh_clock_get_real_time(f.core.clock)};
  g_assert_true(gh_store_buzz_put_read_row(f.core.store, store_id, &row, &error));
  g_assert_true(gh_store_buzz_queue_read(f.core.store, f.relay.url, &intent, &error));
  g_assert_no_error(error);
  f.relay.buzz_admin_hold_state = FALSE;
  g_autoptr(GhNip29Op) leave = gh_nip29_service_leave(f.core.service, room, NULL, &error);
  g_assert_no_error(error);
  g_assert_nonnull(leave);
  wait_op(leave, GH_NIP29_OP_ACCEPTED);
  g_assert_false(gh_nip29_room_get_buzz_access(room));
  g_autoptr(GPtrArray) intents = read_intents(&f);
  g_autoptr(GPtrArray) rows = gh_store_buzz_list_read_rows(f.core.store, store_id, 26, NULL, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(intents->len, ==, 0);
  g_assert_cmpuint(rows->len, ==, 0);
  buzz_down(&f);
}

static gboolean
read_room_revoked(gpointer data)
{
  return !gh_nip29_room_get_buzz_access(data);
}

static void
read_test_removed_during_sign(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = read_fixture(&f, TRUE);
  gh_test_spin_until(read_rows_ready, workspace);
  g_autoptr(GhNip29Room) room = gh_buzz_workspace_dup_channel_room(workspace, BUZZ_CHAN);
  wait_read(room, GH_NIP29_READ_LIVE);
  f.core.mock.hold = TRUE;
  HeldWait held = {&f.core.mock, 1};
  gh_buzz_workspace_mark_through(workspace, BUZZ_CHAN, NULL, READ_ANCHOR);
  gh_test_spin_until(signer_held, &held);
  Nip29TestGroup *group = g_hash_table_lookup(f.relay.groups, BUZZ_CHAN);
  g_hash_table_remove(group->members, hex_alice);
  nip29_publish_state(&f.relay, group);
  buzz_admin_notice(&f.relay, 44101, BUZZ_CHAN, hex_alice);
  gh_test_spin_until(read_room_revoked, room);
  f.core.mock.hold = FALSE;
  gh_test_signer_release_all(&f.core.mock);
  gh_buzz_workspace_refresh_read_state(workspace);
  wait_count(&f.relay.buzz_read_gets, 2);
  g_assert_cmpuint(f.relay.buzz_read_posts, ==, 0);
  g_autoptr(GPtrArray) intents = read_intents(&f);
  g_assert_cmpuint(intents->len, ==, 0);
  buzz_down(&f);
}

static void
read_test_offline_membership_loss(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = read_fixture(&f, TRUE);
  gh_test_spin_until(read_rows_ready, workspace);
  g_autoptr(GhNip29Room) room = gh_buzz_workspace_dup_channel_room(workspace, BUZZ_CHAN);
  gint64 store_id = gh_nip29_room_get_store_id(room);
  f.relay.buzz_hold_read = TRUE;
  gh_buzz_workspace_refresh_read_state(workspace);
  wait_count(&f.relay.buzz_read_gets, 2);
  gh_buzz_workspace_mark_through(workspace, BUZZ_CHAN, NULL, READ_ANCHOR);
  gh_buzz_workspace_suspend(workspace);
  f.relay.buzz_hold_read = FALSE;
  read_release(&f.relay);
  g_autoptr(GPtrArray) before = read_intents(&f);
  g_assert_cmpuint(before->len, ==, 1); /* suspension alone is not removal */
  Nip29TestGroup *group = g_hash_table_lookup(f.relay.groups, BUZZ_CHAN);
  g_hash_table_remove(group->members, hex_alice);
  nip29_publish_state(&f.relay, group); /* no live removal notice seen */
  gh_buzz_workspace_retry(workspace);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  wait_count(&f.relay.buzz_read_gets, 3);
  g_autoptr(GPtrArray) intents = read_intents(&f);
  g_autoptr(GPtrArray) rows = gh_store_buzz_list_read_rows(f.core.store, store_id, 26, NULL, NULL);
  g_assert_cmpuint(intents->len, ==, 0);
  g_assert_cmpuint(rows->len, ==, 0);
  g_assert_cmpuint(f.relay.buzz_read_posts, ==, 0);
  buzz_down(&f);
}

static void read_changed(GhBuzzWorkspace *workspace, guint *changes) { (void)workspace; ++*changes; }

static void
read_test_retry_and_switch(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = read_fixture(&f, TRUE);
  gh_test_spin_until(read_rows_ready, workspace);
  f.relay.buzz_hold_read = TRUE;
  f.relay.buzz_read_status = 429;
  f.relay.buzz_read_retry = "7";
  guint changes = 0;
  gulong handler = g_signal_connect(workspace, "read-state-changed", G_CALLBACK(read_changed), &changes);
  gh_buzz_workspace_refresh_read_state(workspace);
  wait_count(&f.relay.buzz_read_gets, 2);
  read_release(&f.relay);
  wait_count(&changes, 1);
  g_assert_null(gh_buzz_workspace_read_rows(workspace, BUZZ_CHAN));
  gh_buzz_workspace_refresh_read_state(workspace);
  gh_clock_fake_advance(f.core.clock, 7 * G_USEC_PER_SEC - 1000);
  drain();
  g_assert_cmpuint(f.relay.buzz_read_gets, ==, 2);
  f.relay.buzz_read_status = 503;
  g_autoptr(GDateTime) deadline = g_date_time_new_from_unix_utc(
    (gh_clock_get_real_time(f.core.clock) + 1000) / G_USEC_PER_SEC + 9);
  g_autofree gchar *http_date = soup_date_time_to_string(deadline, SOUP_DATE_HTTP);
  f.relay.buzz_read_retry = http_date;
  gh_clock_fake_advance(f.core.clock, 1000);
  wait_count(&f.relay.buzz_read_gets, 3);
  read_release(&f.relay);
  wait_count(&changes, 2);
  gh_clock_fake_advance(f.core.clock, 9 * G_USEC_PER_SEC - 1000);
  drain();
  g_assert_cmpuint(f.relay.buzz_read_gets, ==, 3);
  f.relay.buzz_read_status = 200;
  f.relay.buzz_read_retry = NULL;
  gh_clock_fake_advance(f.core.clock, 1000);
  wait_count(&f.relay.buzz_read_gets, 4);
  g_assert_true(gh_account_controller_select(f.core.accounts, npub_bob, NULL));
  buzz_wait_state(workspace, GH_BUZZ_OFFLINE);
  read_release(&f.relay);
  drain();
  g_assert_cmpuint(changes, ==, 2);
  g_assert_null(gh_buzz_workspace_read_rows(workspace, BUZZ_CHAN));
  g_signal_handler_disconnect(workspace, handler);
  buzz_down(&f);
}

static gboolean
edit_read_snapshot_ready(gpointer data)
{
  g_autoptr(GPtrArray) rows = gh_buzz_workspace_read_rows(data, BUZZ_CHAN);
  return rows && rows->len == 1;
}

static void
read_test_edit_does_not_refresh(void)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  f.relay.buzz_member = f.relay.buzz_read_v1 = TRUE;
  Nip29TestGroup *group = nip29_add_group(&f.relay, BUZZ_CHAN, "Read edits");
  nip29_set_member(&f.relay, group, hex_alice, NULL);
  gint64 now = gh_clock_get_unix(f.core.clock);
  NostrEvent *original = buzz_edit_signed(9, now - 1, BUZZ_CHAN, NULL, "original", FALSE, KEY_BOB);
  g_autofree gchar *id = g_strdup(nip29_event_id(original));
  g_autofree gchar *sidebar = g_strdup_printf(
    "{\"channels\":[{\"channel_id\":\"" BUZZ_CHAN "\",\"unread\":false,\"mentions\":0,"
    "\"latest_id\":\"%s\",\"read_through_id\":\"%s\",\"threads\":[]}],\"next_cursor\":null}", id, id);
  f.relay.buzz_read_sidebar = sidebar;
  nip29_store(&f.relay, original);
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  gh_test_spin_until(edit_read_snapshot_ready, workspace);
  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_CHAN);
  g_assert_nonnull(room);
  wait_read(room, GH_NIP29_READ_LIVE);
  g_autoptr(GhConversation) conversation = gh_nip29_room_dup_buzz_conversation(room);
  BuzzEditWait visible = {conversation, id, "original", NULL};
  gh_test_spin_until(buzz_edit_visible, &visible);
  gh_conversation_mark_read(conversation);
  guint gets = f.relay.buzz_read_gets;
  NostrEvent *edit = buzz_edit_signed(40003, now, BUZZ_CHAN, id, "changed", FALSE, KEY_BOB);
  g_autofree gchar *edit_id = g_strdup(nip29_event_id(edit));
  nip29_store(&f.relay, edit);
  visible.body = "changed";
  visible.edit = edit_id;
  gh_test_spin_until(buzz_edit_visible, &visible);
  gh_buzz_workspace_mark_through(workspace, BUZZ_CHAN, NULL, id);
  g_autoptr(GPtrArray) intents = read_intents(&f);
  g_assert_cmpuint(intents->len, ==, 0);
  g_assert_cmpuint(f.relay.buzz_read_gets, ==, gets);
  g_assert_cmpuint(f.relay.buzz_read_posts, ==, 0);
  g_assert_cmpuint(gh_conversation_get_unread_count(conversation), ==, 0);
  buzz_down(&f);
}
