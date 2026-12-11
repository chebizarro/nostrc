/* Included beside the other Buzz service cases in the private relay driver. */
#include "gh-buzz-wire.h"

static NostrEvent *
buzz_thread_event(gint kind, gint64 at, const gchar *channel, const gchar *text,
                  const gchar *root, const gchar *parent, const gchar *quote)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, kind);
  nostr_event_set_created_at(event, at);
  nostr_event_set_content(event, text);
  NostrTags *tags = gh_buzz_wire_thread_tags(root, parent, FALSE);
  g_assert_nonnull(tags);
  nostr_tags_append(tags, nostr_tag_new("h", channel, NULL));
  if (quote)
    nostr_tags_append(tags, nostr_tag_new("q", quote, NULL));
  nostr_event_set_tags(event, tags);
  g_assert_cmpint(nostr_event_sign(event, gh_test_secret[KEY_BOB]), ==, 0);
  return event;
}

static void
buzz_thread_done(GObject *source, GAsyncResult *result, gpointer data)
{
  ClaimWait *wait = data;
  wait->ok = gh_nip29_room_load_thread_finish(GH_NIP29_ROOM(source), result, &wait->error);
  wait->done = TRUE;
}

static void
buzz_thread_fetch(GhNip29Room *room, const gchar *root)
{
  ClaimWait wait = {0};
  gh_nip29_room_load_thread_async(room, root, NULL, buzz_thread_done, &wait);
  gh_test_spin_until(buzz_claim_finished, &wait);
  g_assert_no_error(wait.error);
  g_assert_true(wait.ok);
}

typedef struct { Nip29Relay *relay; const gchar *root; Nip29Sub *held; } ThreadHeld;

static gboolean
buzz_thread_lookup_held(gpointer data)
{
  ThreadHeld *wait = data;
  for (guint i = 0; i < wait->relay->subs->len; i++) {
    Nip29Sub *sub = g_ptr_array_index(wait->relay->subs, i);
    if (sub->filters->count != 1)
      continue;
    const NostrFilter *filter = &sub->filters->filters[0];
    char *json = nostr_filter_serialize_compact(filter);
    gboolean match = json && strstr(json, "\"ids\"") && strstr(json, wait->root);
    free(json);
    if (match) {
      wait->held = sub;
      return TRUE;
    }
  }
  return FALSE;
}

static void
buzz_thread_committed(GhConversationStore *store, GhMessage *message, guint *count)
{
  (void)store;
  (void)message;
  (*count)++;
}

static void
buzz_test_thread_paths(void)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  f.relay.buzz_member = TRUE;
  Nip29TestGroup *group = nip29_add_group(&f.relay, BUZZ_CHAN, "Thread channel");
  nip29_set_member(&f.relay, group, hex_alice, NULL);
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  BuzzCountWait rooms = { G_LIST_MODEL(f.core.service), 1 };
  gh_test_spin_until(buzz_count_is, &rooms);
  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_CHAN);
  g_assert_nonnull(room);
  wait_read(room, GH_NIP29_READ_LIVE);
  const gchar *room_id = gh_nip29_room_get_room_id(room);
  GhConversation *model = gh_conversation_store_lookup(f.core.model, room_id);
  g_assert_nonnull(model);
  const gint64 now = gh_clock_get_unix(f.core.clock);
  const gchar *literal = "<b>must be literal</b>";
  NostrEvent *rich = buzz_thread_event(40002, now, BUZZ_CHAN,
    "{\"content\":\"<b>must be literal</b>\"}", NULL, NULL, NULL);
  g_autofree gchar *root = g_strdup(nip29_event_id(rich));
  NostrEvent *bad = buzz_thread_event(40002, now + 1, BUZZ_CHAN, "{\"content\":15}", NULL, NULL, root);
  g_autofree gchar *bad_id = g_strdup(nip29_event_id(bad));
  nip29_store(&f.relay, rich);
  nip29_store(&f.relay, bad);
  BuzzCountWait messages = { G_LIST_MODEL(model), 2 };
  gh_test_spin_until(buzz_count_is, &messages);
  GhMessage *rich_row = gh_conversation_lookup_message(model, root);
  GhMessage *bad_row = gh_conversation_lookup_message(model, bad_id);
  g_assert_cmpstr(gh_message_get_content(rich_row), ==, literal);
  g_assert_cmpstr(gh_message_get_content(bad_row), ==, "Unsupported rich message");
  g_assert_cmpstr(gh_message_get_reply_to_id(bad_row), ==, root);
  g_assert_null(gh_message_get_buzz_parent(bad_row));
  g_assert_true(gh_message_is_buzz_top_level(bad_row));
  g_assert_null(gh_message_new_from_nip29_event(hex_alice, f.relay.url,
    gh_message_get_rumor_json(rich_row), NULL));

  guint committed = 0;
  g_signal_connect(f.core.model, "message-committed", G_CALLBACK(buzz_thread_committed), &committed);
  guint unread = gh_conversation_get_unread_count(model);
  /* Archive-only fixtures: don't fan out through the existing live REQ. */
  g_autofree gchar *parent = NULL;
  for (guint i = 0; i < 35; i++) {
    NostrEvent *child = buzz_thread_event(9, now - 100 + i, BUZZ_CHAN, "Older reply", root, root, NULL);
    if (i == 0)
      parent = g_strdup(nip29_event_id(child));
    g_ptr_array_add(f.relay.events, child);
  }
  NostrEvent *nested = buzz_thread_event(9, now - 35, BUZZ_CHAN, "Legacy parent-only reply",
                                         parent, parent, NULL);
  g_autofree gchar *nested_id = g_strdup(nip29_event_id(nested));
  g_ptr_array_add(f.relay.events, nested);
  NostrEvent *foreign = buzz_thread_event(9, now - 30, BUZZ_DM, "Wrong channel", root, root, NULL);
  g_autofree gchar *foreign_id = g_strdup(nip29_event_id(foreign));
  g_ptr_array_add(f.relay.events, foreign);
  buzz_thread_fetch(room, root);
  gboolean partial;
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) thread = gh_nip29_room_list_thread(room, root, &partial, &error);
  g_assert_no_error(error);
  g_assert_false(partial);
  g_assert_cmpuint(thread->len, ==, 37);
  g_assert_cmpstr(gh_message_get_rumor_id(g_ptr_array_index(thread, 0)), ==, root);
  g_assert_cmpstr(gh_message_get_rumor_id(g_ptr_array_index(thread, 36)), ==, nested_id);
  g_assert_null(gh_nip29_room_get_thread_message(room, foreign_id, NULL));
  g_assert_cmpuint(gh_conversation_get_unread_count(model), ==, unread);
  g_assert_cmpuint(committed, ==, 0);
  buzz_thread_fetch(room, root);
  g_assert_cmpuint(gh_conversation_get_unread_count(model), ==, unread);
  g_assert_cmpuint(committed, ==, 0);

  g_assert_null(gh_nip29_room_send_thread_reply(room, root, foreign_id, "Wrong room", FALSE, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
  g_clear_error(&error);
  g_autoptr(GhNip29Op) send = gh_nip29_room_send_thread_reply(room, root, nested_id, "Nested", FALSE, &error);
  g_assert_no_error(error);
  g_assert_nonnull(send);
  wait_relay_ok(&f.core, send);
  NostrEvent *out = nip29_last_received(&f.relay, 9);
  GhBuzzThread relation;
  g_assert_true(gh_buzz_wire_thread(out, &relation));
  g_assert_cmpstr(relation.root, ==, root);
  g_assert_cmpstr(relation.parent, ==, nested_id);
  g_assert_false(relation.broadcast);
  nostr_event_free(out);
  g_autofree gchar *sent_id = g_strdup(gh_nip29_op_get_event_id(send));
  g_clear_object(&send);
  send = gh_nip29_room_send_thread_reply(room, root, root, "Broadcast", TRUE, &error);
  g_assert_no_error(error);
  g_assert_nonnull(send);
  wait_relay_ok(&f.core, send);
  out = nip29_last_received(&f.relay, 9);
  g_assert_true(gh_buzz_wire_thread(out, &relation));
  g_assert_cmpstr(relation.root, ==, root);
  g_assert_cmpstr(relation.parent, ==, root);
  g_assert_true(relation.broadcast);
  nostr_event_free(out);
  g_autofree gchar *broadcast_id = g_strdup(gh_nip29_op_get_event_id(send));
  g_autoptr(GhMessage) broadcast = gh_nip29_room_get_thread_message(room, broadcast_id, &error);
  g_assert_no_error(error);
  g_assert_true(gh_message_is_buzz_top_level(broadcast));
  g_clear_object(&send);

  const gchar *missing = "baaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
  NostrEvent *gap = buzz_thread_event(9, now - 200, BUZZ_CHAN, "Missing intermediate parent", root, missing, NULL);
  g_autofree gchar *gap_id = g_strdup(nip29_event_id(gap));
  g_ptr_array_add(f.relay.events, gap);
  buzz_thread_fetch(room, root);
  g_clear_pointer(&thread, g_ptr_array_unref);
  thread = gh_nip29_room_list_thread(room, root, &partial, &error);
  g_assert_no_error(error);
  g_assert_true(partial);
  g_assert_cmpstr(gh_message_get_rumor_id(g_ptr_array_index(thread, 1)), ==, gap_id);
  NostrEvent *orphan = buzz_thread_event(9, now - 10, BUZZ_CHAN, "Retained child", missing, missing, NULL);
  g_ptr_array_add(f.relay.events, orphan);
  buzz_thread_fetch(room, missing);
  g_autoptr(GPtrArray) orphan_thread = gh_nip29_room_list_thread(room, missing, &partial, &error);
  g_assert_no_error(error);
  g_assert_true(partial);
  g_assert_cmpuint(orphan_thread->len, ==, 1);
  g_assert_cmpstr(gh_message_get_buzz_parent(g_ptr_array_index(orphan_thread, 0)), ==, missing);

  NostrEvent *held_root = buzz_thread_event(9, now - 5, BUZZ_CHAN, "Held root", NULL, NULL, NULL);
  g_autofree gchar *held_id = g_strdup(nip29_event_id(held_root));
  g_ptr_array_add(f.relay.events, held_root);
  f.relay.hold_eose = TRUE;
  ClaimWait cancelled = {0};
  g_autoptr(GCancellable) cancel = g_cancellable_new();
  gh_nip29_room_load_thread_async(room, held_id, cancel, buzz_thread_done, &cancelled);
  ThreadHeld held = { &f.relay, held_id, NULL };
  gh_test_spin_until(buzz_thread_lookup_held, &held);
  g_assert_null(gh_nip29_room_get_thread_message(room, held_id, NULL));
  g_autofree gchar *eose = g_strdup_printf("[\"EOSE\",\"%s\"]", held.held->sub_id);
  g_cancellable_cancel(cancel);
  nip29_send(held.held->connection, eose);
  gh_test_spin_until(buzz_claim_finished, &cancelled);
  g_assert_error(cancelled.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error(&cancelled.error);
  g_assert_null(gh_nip29_room_get_thread_message(room, held_id, NULL));
  f.relay.hold_eose = FALSE;

  /* An inclusive until cursor cannot safely cross a capped single second. */
  for (guint i = 0; i < 35; i++) {
    g_autofree gchar *text = g_strdup_printf("Dense reply %u", i);
    g_ptr_array_add(f.relay.events, buzz_thread_event(9, now - 20, BUZZ_CHAN, text,
                                                     missing, missing, NULL));
  }
  ClaimWait dense = {0};
  gh_nip29_room_load_thread_async(room, missing, NULL, buzz_thread_done, &dense);
  gh_test_spin_until(buzz_claim_finished, &dense);
  g_assert_false(dense.ok);
  g_assert_error(dense.error, G_IO_ERROR, G_IO_ERROR_PARTIAL_INPUT);
  g_clear_error(&dense.error);

  g_clear_object(&workspace);
  g_clear_object(&room);
  gh_test_release(g_steal_pointer(&f.service));
  for (guint i = f.relay.events->len; i > 0; i--)
    if (nostr_event_get_kind(g_ptr_array_index(f.relay.events, i - 1)) == 9 ||
        nostr_event_get_kind(g_ptr_array_index(f.relay.events, i - 1)) == 40002)
      g_ptr_array_remove_index(f.relay.events, i - 1);
  restart(&f.core);
  g_autoptr(GhNetHttp) http = gh_net_http_new(f.core.settings);
  f.service = gh_buzz_service_new(f.core.store, f.core.accounts, f.core.service, http, &error);
  g_assert_no_error(error);
  workspace = gh_buzz_service_lookup_workspace(f.service, f.relay.url);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  rooms.model = G_LIST_MODEL(f.core.service);
  gh_test_spin_until(buzz_count_is, &rooms);
  room = gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_CHAN);
  wait_read(room, GH_NIP29_READ_LIVE);
  g_autoptr(GhMessage) restored = gh_nip29_room_get_thread_message(room, sent_id, &error);
  g_assert_no_error(error);
  g_assert_cmpstr(gh_message_get_buzz_parent(restored), ==, nested_id);
  g_autoptr(GhMessage) restored_root = gh_nip29_room_get_thread_message(room, root, &error);
  g_assert_no_error(error);
  g_assert_cmpstr(gh_message_get_content(restored_root), ==, literal);
  g_clear_pointer(&thread, g_ptr_array_unref);
  thread = gh_nip29_room_list_thread(room, root, &partial, &error);
  g_assert_no_error(error);
  g_assert_true(partial);
  g_assert_cmpstr(gh_message_get_rumor_id(g_ptr_array_index(thread, 1)), ==, gap_id);
  g_assert_true(gh_message_is_buzz_history(g_ptr_array_index(thread, 1)));
  buzz_down(&f);
}
