/* Included after the shared Buzz search, edit, and event-driven wait helpers. */
static void
forum_loop(GMainLoop *loop)
{
  g_autoptr(GSource) watchdog = g_timeout_source_new_seconds(10);
  g_source_set_callback(watchdog, workflow_deadline, loop, NULL);
  g_source_attach(watchdog, NULL);
  g_main_loop_run(loop);
  g_source_destroy(watchdog);
}

static void
forum_wait_for_write(Nip29Relay *relay)
{
  if (!relay->buzz_forum_pending) {
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    relay->buzz_forum_wait = loop;
    forum_loop(loop);
    relay->buzz_forum_wait = NULL;
  }
  g_assert_nonnull(relay->buzz_forum_pending);
}

static void
forum_answer(Nip29Relay *relay, gboolean accept)
{
  NostrEvent *event = g_steal_pointer(&relay->buzz_forum_pending);
  nip29_ok(relay, relay->buzz_forum_connection, event, accept, accept ? "" : "restricted: fixture refusal");
  g_clear_object(&relay->buzz_forum_connection);
  if (accept)
    g_ptr_array_add(relay->events, event); /* no echo: acceptance must come from OK */
  else
    nostr_event_free(event);
}

static void
forum_expect_op(GhNip29Op *op, GhNip29OpResult result)
{
  OpWait wait = { op, result };
  workflow_wait(op, "notify::result", G_CALLBACK(workflow_property_changed), op_is, &wait);
}

typedef struct {
  GhConversation *conversation;
  const gchar *id;
  gboolean present;
} ForumRow;

static gboolean
forum_row_is(gpointer data)
{
  ForumRow *row = data;
  return !!gh_conversation_lookup_message(row->conversation, row->id) == row->present;
}

static void
forum_expect_row(GhConversation *conversation, const gchar *id, gboolean present)
{
  ForumRow row = { conversation, id, present };
  workflow_wait(conversation, "items-changed", G_CALLBACK(workflow_items_changed), forum_row_is, &row);
}

static void
forum_score(GhNip29Room *room, const gchar *target, gint64 score, gint own)
{
  gint64 actual = 0;
  gint direction = 0;
  g_assert_true(gh_nip29_room_forum_tally(room, target, &actual, &direction));
  g_assert_cmpint(actual, ==, score);
  g_assert_cmpint(direction, ==, own);
}

typedef struct { GMainLoop *loop; gboolean done, ok; GError *error; } ForumRead;

static void
forum_read_done(GObject *source, GAsyncResult *result, gpointer data)
{
  ForumRead *read = data;
  read->ok = gh_nip29_room_load_thread_finish(GH_NIP29_ROOM(source), result, &read->error);
  read->done = TRUE;
  g_main_loop_quit(read->loop);
}

typedef struct { GMainLoop *loop; BuzzSearchWait wait; } ForumSearch;

static void
forum_search_done(GObject *source, GAsyncResult *result, gpointer data)
{
  ForumSearch *search = data;
  buzz_search_done(source, result, &search->wait);
  g_main_loop_quit(search->loop);
}

typedef struct { GMainLoop *loop; BuzzSaveWait wait; } ForumEdit;

static void
forum_edit_done(GObject *source, GAsyncResult *result, gpointer data)
{
  ForumEdit *edit = data;
  buzz_edit_saved(source, result, &edit->wait);
  g_main_loop_quit(edit->loop);
}

static void
forum_edit(GhBuzzWorkspace *workspace, GhNip29Room *room, GhConversation *model,
           Nip29Relay *relay, NostrEvent *original)
{
  const gchar *id = nip29_event_id(original);
  g_assert_true(gh_message_can_buzz_edit(gh_conversation_lookup_message(model, id)));
  g_autofree gchar *head = buzz_edit_envelope(original, NULL);
  relay->buzz_edit_head_json = head;
  g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
  ForumEdit edit = { .loop = loop };
  gh_buzz_workspace_save_edit_async(workspace, room, id, NULL, "Edited forum text", FALSE,
                                   NULL, forum_edit_done, &edit);
  if (!edit.wait.done)
    forum_loop(loop);
  relay->buzz_edit_head_json = NULL;
  g_assert_true(edit.wait.done);
  g_assert_no_error(edit.wait.error);
  g_assert_nonnull(edit.wait.op);
  forum_expect_op(edit.wait.op, GH_NIP29_OP_ACCEPTED);
  BuzzEditWait visible = { model, id, "Edited forum text", gh_nip29_op_get_event_id(edit.wait.op) };
  workflow_wait(room, "buzz-projection-changed", G_CALLBACK(workflow_progress), buzz_edit_visible, &visible);
  g_object_unref(edit.wait.op);
  g_free(edit.wait.review_id);
  g_free(edit.wait.review_body);
}

typedef struct {
  GPtrArray *rows;
  GError *error;
  gboolean done, partial;
} ForumThreadResult;

static void
forum_thread_ready(GObject *source, GAsyncResult *result, gpointer data)
{
  ForumThreadResult *thread = data;
  thread->rows = gh_nip29_room_read_stored_thread_finish(GH_NIP29_ROOM(source), result,
                                                        &thread->partial, &thread->error);
  thread->done = TRUE;
}

static gboolean
forum_thread_done(gpointer data)
{
  return ((ForumThreadResult *)data)->done;
}

static int
deny_owner_thread_reads(void *data, int action, const char *table, const char *column,
                        const char *db, const char *trigger)
{
  (void)data;
  (void)column;
  (void)db;
  (void)trigger;
  return action == SQLITE_READ && g_strcmp0(table, "messages") == 0 ? SQLITE_DENY : SQLITE_OK;
}

static void
buzz_test_forum(gconstpointer worker)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  if (worker) {
    g_autoptr(GBytes) key = fixture_key();
    g_assert_true(gh_store_enable_worker(f.core.store, key, NULL));
  }
  f.relay.buzz_member = f.relay.buzz_forum = f.relay.buzz_search = f.relay.buzz_edits = TRUE;
  f.relay.buzz_forum_hold = TRUE;
  g_object_set_data(G_OBJECT(f.relay.server), BUZZ_CHAN, "forum");
  g_object_set_data(G_OBJECT(f.relay.server), BUZZ_DM, "forum");
  Nip29TestGroup *group = nip29_add_group(&f.relay, BUZZ_CHAN, "Forum");
  Nip29TestGroup *other = nip29_add_group(&f.relay, BUZZ_DM, "Other forum");
  nip29_set_member(&f.relay, group, hex_alice, NULL);
  nip29_set_member(&f.relay, group, hex_bob, NULL);
  nip29_set_member(&f.relay, other, hex_alice, NULL);
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  BuzzWait ready = { workspace, GH_BUZZ_READY };
  workflow_wait(workspace, "notify::state", G_CALLBACK(workflow_property_changed), buzz_state_is, &ready);
  BuzzCountWait rooms = { G_LIST_MODEL(f.core.service), 2 };
  workflow_wait(rooms.model, "items-changed", G_CALLBACK(workflow_items_changed), buzz_count_is, &rooms);
  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_CHAN);
  g_autoptr(GhNip29Room) foreign = gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_DM);
  g_assert_true(gh_nip29_room_get_buzz_forum(room));
  g_assert_true(gh_nip29_room_get_buzz_forum(foreign));
  RoomWait live = { room, GH_NIP29_READ_LIVE };
  workflow_wait(room, "notify::read-state", G_CALLBACK(workflow_property_changed), read_is, &live);
  live.room = foreign;
  workflow_wait(foreign, "notify::read-state", G_CALLBACK(workflow_property_changed), read_is, &live);
  GhConversation *model = gh_conversation_store_lookup(f.core.model, gh_nip29_room_get_room_id(room));
  GhConversation *other_model = gh_conversation_store_lookup(f.core.model, gh_nip29_room_get_room_id(foreign));
  g_assert_nonnull(model);
  g_assert_nonnull(other_model);

  g_autoptr(GError) error = NULL;
  NostrTag *imeta = nostr_tag_new("imeta",
    "url /media/0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef.png",
    "m image/png", NULL);
  g_autoptr(GhNip29Op) post = gh_nip29_room_send_buzz_media(room, NULL, NULL,
    "<b>Post title</b>\nPost body", FALSE, imeta, &error);
  g_assert_no_error(error);
  g_assert_nonnull(post);
  const gchar *root = gh_nip29_op_get_event_id(post);
  forum_wait_for_write(&f.relay);
  g_assert_cmpint(nostr_event_get_kind(f.relay.buzz_forum_pending), ==, 45001);
  g_assert_null(gh_conversation_lookup_message(model, root));
  forum_answer(&f.relay, TRUE);
  forum_expect_op(post, GH_NIP29_OP_ACCEPTED);
  forum_expect_row(model, root, TRUE);
  g_assert_null(nip29_last_received(&f.relay, 9));
  NostrEvent *post_wire = nip29_forum_target(&f.relay, root);
  g_assert_nonnull(post_wire);

  g_assert_cmpuint(gh_message_count_buzz_attachments(gh_conversation_lookup_message(model, root)), ==, 1);
  g_autoptr(GhNip29Op) comment = gh_nip29_room_send_buzz_media(room, root, root, "Comment", FALSE, imeta, &error);
  nostr_tag_free(imeta);
  g_assert_no_error(error);
  g_assert_nonnull(comment);
  const gchar *comment_id = gh_nip29_op_get_event_id(comment);
  forum_wait_for_write(&f.relay);
  g_assert_cmpint(nostr_event_get_kind(f.relay.buzz_forum_pending), ==, 45003);
  g_assert_null(gh_conversation_lookup_message(model, comment_id));
  forum_answer(&f.relay, TRUE);
  forum_expect_op(comment, GH_NIP29_OP_ACCEPTED);
  forum_expect_row(model, comment_id, TRUE);
  GhMessage *message = gh_conversation_lookup_message(model, comment_id);
  g_assert_cmpstr(gh_message_get_buzz_parent(message), ==, root);
  g_assert_cmpstr(gh_message_get_buzz_root(message), ==, root);
  g_assert_cmpuint(gh_message_count_buzz_attachments(message), ==, 1);
  g_assert_null(nip29_last_received(&f.relay, 9));
  ForumThreadResult thread = { 0 };
  sqlite3 *owner = gh_store_get_db(f.core.store);
  if (worker)
    g_assert_cmpint(sqlite3_set_authorizer(owner, deny_owner_thread_reads, NULL), ==, SQLITE_OK);
  g_auto(GhStoreGtkGuard) guard = worker ? gh_store_gtk_guard(f.core.store) : (GhStoreGtkGuard){0};
  gh_nip29_room_read_stored_thread_async(room, root, FALSE, NULL, forum_thread_ready, &thread);
  gh_test_spin_until(forum_thread_done, &thread);
  gh_store_gtk_guard_clear(&guard);
  if (worker)
    g_assert_cmpint(sqlite3_set_authorizer(owner, NULL, NULL), ==, SQLITE_OK);
  g_assert_no_error(thread.error);
  g_assert_false(thread.partial);
  g_autoptr(GPtrArray) rows = thread.rows;
  g_assert_cmpuint(rows->len, ==, 2);

  g_assert_null(gh_nip29_room_send_thread_reply(foreign, root, root, "wrong room", FALSE, NULL));
  g_assert_null(gh_nip29_room_forum_vote(foreign, root, 1, NULL));
  g_autoptr(GhNip29Op) vote = gh_nip29_room_forum_vote(room, root, 1, &error);
  g_assert_no_error(error);
  g_assert_nonnull(vote);
  forum_wait_for_write(&f.relay);
  forum_score(room, root, 0, 0);
  forum_answer(&f.relay, FALSE);
  forum_expect_op(vote, GH_NIP29_OP_REJECTED);
  forum_score(room, root, 0, 0);
  g_autoptr(GhNip29Op) up = gh_nip29_room_forum_vote(room, root, 1, &error);
  g_assert_no_error(error);
  g_assert_nonnull(up);
  forum_wait_for_write(&f.relay);
  forum_score(room, root, 0, 0);
  forum_answer(&f.relay, TRUE);
  forum_expect_op(up, GH_NIP29_OP_ACCEPTED);
  forum_score(room, root, 1, 1);
  g_autoptr(GhNip29Op) down = gh_nip29_room_forum_vote(room, root, -1, &error);
  g_assert_no_error(error);
  g_assert_nonnull(down);
  forum_wait_for_write(&f.relay);
  forum_score(room, root, 1, 1);
  forum_answer(&f.relay, TRUE);
  forum_expect_op(down, GH_NIP29_OP_ACCEPTED);
  forum_score(room, root, -1, -1);

  gint64 at = gh_clock_get_unix(f.core.clock);
  NostrEvent *early_post = buzz_thread_event(45001, at - 3, BUZZ_CHAN, "Late target", NULL, NULL, NULL);
  g_autofree gchar *early_id = g_strdup(nip29_event_id(early_post));
  NostrEvent *a = buzz_edit_signed(45002, at - 1, BUZZ_CHAN, early_id, "+", FALSE, KEY_BOB);
  NostrEvent *b = buzz_edit_signed(45002, at - 1, BUZZ_CHAN, early_id, "-", FALSE, KEY_BOB);
  gboolean a_wins = strcmp(nip29_event_id(a), nip29_event_id(b)) > 0;
  nip29_store(&f.relay, a_wins ? a : b); /* deliver winner then loser */
  nip29_store(&f.relay, a_wins ? b : a);
  NostrEvent *early_comment = buzz_thread_event(45003, at - 2, BUZZ_CHAN, "Early comment", early_id, early_id, NULL);
  g_autofree gchar *early_comment_id = g_strdup(nip29_event_id(early_comment));
  nip29_store(&f.relay, early_comment);
  nip29_store(&f.relay, early_post);
  forum_expect_row(model, early_comment_id, TRUE);
  forum_score(room, early_id, a_wins ? 1 : -1, 0);

  nip29_store(&f.relay, buzz_edit_signed(45002, at + 1, BUZZ_DM, root, "+", FALSE, KEY_ALICE));
  NostrEvent *cross = buzz_thread_event(45003, at + 1, BUZZ_DM, "Cross-channel", root, root, NULL);
  g_autofree gchar *cross_id = g_strdup(nip29_event_id(cross));
  nip29_store(&f.relay, cross);
  NostrEvent *legacy = buzz_thread_event(9, at + 2, BUZZ_DM, "Legacy chat", NULL, NULL, NULL);
  g_autofree gchar *legacy_id = g_strdup(nip29_event_id(legacy));
  nip29_store(&f.relay, legacy);
  forum_expect_row(other_model, legacy_id, TRUE);
  g_assert_null(gh_conversation_lookup_message(other_model, cross_id));
  forum_score(foreign, root, 0, 0);

  g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
  NostrEvent *history = buzz_thread_event(45003, at - 5, BUZZ_CHAN, "Stored only", root, comment_id, NULL);
  g_autofree gchar *history_id = g_strdup(nip29_event_id(history));
  g_ptr_array_add(f.relay.events, history); /* no live EVENT */
  g_assert_null(gh_conversation_lookup_message(model, history_id));
  ForumRead read = { .loop = loop };
  guint closed_before = f.relay.closed_reqs;
  f.relay.buzz_forum_late_auth = TRUE;
  gh_nip29_room_load_thread_async(room, root, NULL, forum_read_done, &read);
  if (!read.done)
    forum_loop(loop);
  g_assert_true(read.done);
  g_assert_no_error(read.error);
  g_assert_true(read.ok);
  g_assert_cmpuint(f.relay.closed_reqs, >, closed_before);
  f.relay.buzz_forum_late_auth = FALSE;
  g_autoptr(GhMessage) historical = gh_nip29_room_get_thread_message(room, history_id, &error);
  g_assert_no_error(error);
  g_assert_nonnull(historical);
  g_assert_cmpstr(gh_message_get_buzz_parent(historical), ==, comment_id);
  g_assert_cmpstr(gh_message_get_buzz_root(historical), ==, root);

  ForumSearch search = { .loop = loop };
  guint before = g_list_model_get_n_items(G_LIST_MODEL(model));
  f.relay.buzz_search_wait = loop;
  gh_buzz_workspace_search_async(workspace, room, "post", NULL, forum_search_done, &search);
  if (!f.relay.buzz_search_reqs)
    forum_loop(loop);
  f.relay.buzz_search_wait = NULL;
  g_assert_cmpuint(f.relay.buzz_search_reqs, ==, 1);
  json_auto_t *frame = json_loads(g_ptr_array_index(f.relay.req_frames, f.relay.req_frames->len - 1), 0, NULL);
  json_t *filter = json_array_get(frame, 2);
  json_t *kinds = json_object_get(filter, "kinds");
  g_assert_cmpuint(json_array_size(kinds), ==, 2);
  g_assert_cmpint(json_integer_value(json_array_get(kinds, 0)), ==, 45001);
  g_assert_cmpint(json_integer_value(json_array_get(kinds, 1)), ==, 45003);
  g_assert_cmpstr(json_string_value(json_array_get(json_object_get(filter, "#h"), 0)), ==, BUZZ_CHAN);
  NostrEvent *comment_wire = nip29_forum_target(&f.relay, comment_id);
  buzz_search_event(&f.relay, post_wire);
  buzz_search_event(&f.relay, comment_wire);
  buzz_search_event(&f.relay, legacy);
  NostrEvent *bad = buzz_thread_event(45001, at - 1, BUZZ_CHAN, "Tampered", NULL, NULL, NULL);
  nostr_event_set_content(bad, "Modified after signing");
  buzz_search_event(&f.relay, bad);
  nostr_event_free(bad);
  buzz_search_frame(&f.relay, "EOSE", "");
  if (!search.wait.done)
    forum_loop(loop);
  g_assert_true(search.wait.done);
  g_assert_no_error(search.wait.error);
  g_assert_nonnull(search.wait.hits);
  g_assert_cmpuint(search.wait.hits->len, ==, 2);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, before);
  g_ptr_array_unref(search.wait.hits);

  forum_edit(workspace, room, model, &f.relay, comment_wire);
  forum_edit(workspace, room, model, &f.relay, post_wire);
  g_autoptr(GhNip29Op) delete_comment = gh_nip29_room_forum_delete(room, comment_id, &error);
  g_assert_no_error(error);
  g_assert_nonnull(delete_comment);
  forum_expect_op(delete_comment, GH_NIP29_OP_ACCEPTED);
  forum_expect_row(model, comment_id, FALSE);
  g_autoptr(GhNip29Op) delete_post = gh_nip29_room_forum_delete(room, root, &error);
  g_assert_no_error(error);
  g_assert_nonnull(delete_post);
  forum_expect_op(delete_post, GH_NIP29_OP_ACCEPTED);
  forum_expect_row(model, root, FALSE);
  buzz_down(&f);
}
