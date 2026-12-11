/* Included by the NIP-29 integration driver, after the thread fixture helpers. */
typedef struct {
  GPtrArray *hits;
  GError *error;
  gboolean done;
} BuzzSearchWait;

static void
buzz_search_done(GObject *source, GAsyncResult *result, gpointer data)
{
  BuzzSearchWait *wait = data;
  wait->hits = gh_buzz_workspace_search_finish(GH_BUZZ_WORKSPACE(source), result, &wait->error);
  wait->done = TRUE;
}

static gboolean buzz_search_done_pred(gpointer data) { return ((BuzzSearchWait *)data)->done; }

typedef struct { Nip29Relay *relay; guint count; } BuzzSearchReq;
static gboolean buzz_search_req_pred(gpointer data)
{
  BuzzSearchReq *req = data;
  return req->relay->buzz_search_reqs >= req->count;
}

static void
buzz_search_frame(Nip29Relay *relay, const gchar *type, const gchar *tail)
{
  g_autofree gchar *frame = g_strdup_printf("[\"%s\",\"%s\"%s]", type, relay->buzz_search_id, tail);
  nip29_send(relay->buzz_search_connection, frame);
}

static void
buzz_search_event(Nip29Relay *relay, NostrEvent *event)
{
  g_autofree gchar *wire = nip29_event_json(event);
  g_autofree gchar *tail = g_strconcat(",", wire, NULL);
  buzz_search_frame(relay, "EVENT", tail);
}

static gboolean
buzz_search_history_saved(gpointer data)
{
  g_autoptr(GPtrArray) groups = gh_store_nip29_list_groups(data, NULL);
  return groups && groups->len == 1 &&
    strstr(((GhStoreNip29Group *)g_ptr_array_index(groups, 0))->state_json, "\"backfilled\":true");
}

static gchar *
buzz_search_read_state(GhStore *store, gint64 conversation_id)
{
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint(sqlite3_prepare_v2(gh_store_get_db(store),
    "SELECT quote(last_read_msg)||':'||read_seq||':'||admit_seq FROM conversations WHERE id=?1",
    -1, &stmt, NULL), ==, SQLITE_OK);
  sqlite3_bind_int64(stmt, 1, conversation_id);
  g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
  gchar *state = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));
  sqlite3_finalize(stmt);
  return state;
}

static void
buzz_test_search(void)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  f.relay.buzz_member = f.relay.buzz_search = TRUE;
  f.relay.max_limit = 3;
  Nip29TestGroup *group = nip29_add_group(&f.relay, BUZZ_CHAN, "Search channel");
  nip29_set_member(&f.relay, group, hex_alice, NULL);
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  BuzzCountWait rooms = { G_LIST_MODEL(f.core.service), 1 };
  gh_test_spin_until(buzz_count_is, &rooms);
  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_CHAN);
  g_assert_nonnull(room);
  wait_read(room, GH_NIP29_READ_LIVE);
  g_assert_true(gh_buzz_workspace_can_search(workspace, room));
  GhConversation *model = gh_conversation_store_lookup(f.core.model, gh_nip29_room_get_room_id(room));
  guint unread = gh_conversation_get_unread_count(model);
  guint messages = g_list_model_get_n_items(G_LIST_MODEL(model));
  gh_test_spin_until(buzz_search_history_saved, f.core.store);
  g_autoptr(GPtrArray) before = gh_store_nip29_list_groups(f.core.store, NULL);
  g_assert_cmpuint(before->len, ==, 1);
  gint64 conversation_id = ((GhStoreNip29Group *)g_ptr_array_index(before, 0))->conversation_id;
  g_autofree gchar *read_before = buzz_search_read_state(f.core.store, conversation_id);
  guint committed = 0;
  g_signal_connect(f.core.model, "message-committed", G_CALLBACK(buzz_thread_committed), &committed);
  gint64 now = gh_clock_get_unix(f.core.clock);
  NostrEvent *first = buzz_thread_event(40002, now - 100, BUZZ_CHAN,
    "{\"content\":\"<b>term (rich)</b>\"}", NULL, NULL, NULL);
  NostrEvent *second = buzz_thread_event(9, now - 1, BUZZ_CHAN, "term (chat)", NULL, NULL, NULL);
  NostrEvent *third = buzz_thread_event(9, now - 2, BUZZ_CHAN, "term (third)", NULL, NULL, NULL);
  NostrEvent *extra = buzz_thread_event(9, now - 3, BUZZ_CHAN, "term (over limit)", NULL, NULL, NULL);
  NostrEvent *wrong = buzz_thread_event(9, now, BUZZ_DM, "term (other room)", NULL, NULL, NULL);
  NostrEvent *bad = buzz_thread_event(9, now, BUZZ_CHAN, "term (invalid signature)", NULL, NULL, NULL);
  nostr_event_set_sig(bad, "1111111111111111111111111111111111111111111111111111111111111111"
                           "1111111111111111111111111111111111111111111111111111111111111111");
  NostrEvent *diff = buzz_thread_event(40008, now, BUZZ_CHAN, "term (diff)", NULL, NULL, NULL);
  BuzzSearchWait wait = {0};
  BuzzSearchReq req = { &f.relay, 1 };
  gh_buzz_workspace_search_async(workspace, room, "term", NULL, buzz_search_done, &wait);
  gh_test_spin_until(buzz_search_req_pred, &req);
  json_auto_t *frame = json_loads(g_ptr_array_index(f.relay.req_frames, f.relay.req_frames->len - 1), 0, NULL);
  json_t *filter = json_array_get(frame, 2);
  g_assert_cmpuint(json_array_size(frame), ==, 3);
  g_assert_cmpuint(json_object_size(filter), ==, 4);
  g_assert_cmpstr(json_string_value(json_object_get(filter, "search")), ==, "term");
  g_assert_cmpint(json_integer_value(json_object_get(filter, "limit")), ==, 3);
  json_t *kinds = json_object_get(filter, "kinds");
  g_assert_cmpuint(json_array_size(kinds), ==, 2);
  g_assert_cmpint(json_integer_value(json_array_get(kinds, 0)), ==, 9);
  g_assert_cmpint(json_integer_value(json_array_get(kinds, 1)), ==, 40002);
  json_t *channels = json_object_get(filter, "#h");
  g_assert_cmpuint(json_array_size(channels), ==, 1);
  g_assert_cmpstr(json_string_value(json_array_get(channels, 0)), ==, BUZZ_CHAN);
  g_assert_false(wait.done);
  buzz_search_event(&f.relay, wrong);
  buzz_search_event(&f.relay, bad);
  buzz_search_event(&f.relay, diff);
  buzz_search_event(&f.relay, first);
  buzz_search_event(&f.relay, first);
  buzz_search_event(&f.relay, second);
  buzz_search_event(&f.relay, third);
  buzz_search_event(&f.relay, extra);
  buzz_search_frame(&f.relay, "EOSE", "");
  gh_test_spin_until(buzz_search_done_pred, &wait);
  g_assert_no_error(wait.error);
  g_assert_cmpuint(wait.hits->len, ==, 3);
  g_assert_cmpstr(gh_message_get_rumor_id(g_ptr_array_index(wait.hits, 0)), ==, nip29_event_id(first));
  g_assert_cmpstr(gh_message_get_content(g_ptr_array_index(wait.hits, 0)), ==, "<b>term (rich)</b>");
  g_assert_cmpstr(gh_message_get_rumor_id(g_ptr_array_index(wait.hits, 1)), ==, nip29_event_id(second));
  g_assert_cmpstr(gh_message_get_rumor_id(g_ptr_array_index(wait.hits, 2)), ==, nip29_event_id(third));
  g_clear_pointer(&wait.hits, g_ptr_array_unref);

  req.count++;
  wait.done = FALSE;
  gh_buzz_workspace_search_async(workspace, room, "interrupted", NULL, buzz_search_done, &wait);
  gh_test_spin_until(buzz_search_req_pred, &req);
  buzz_search_event(&f.relay, first);
  buzz_search_frame(&f.relay, "CLOSED", ",\"error: search failed\"");
  gh_test_spin_until(buzz_search_done_pred, &wait);
  g_assert_null(wait.hits);
  g_assert_error(wait.error, G_IO_ERROR, G_IO_ERROR_FAILED);
  g_clear_error(&wait.error);

  req.count++;
  wait.done = FALSE;
  gh_buzz_workspace_search_async(workspace, room, "disconnect", NULL, buzz_search_done, &wait);
  gh_test_spin_until(buzz_search_req_pred, &req);
  soup_websocket_connection_close(f.relay.buzz_search_connection, SOUP_WEBSOCKET_CLOSE_GOING_AWAY, NULL);
  gh_test_spin_until(buzz_search_done_pred, &wait);
  g_assert_null(wait.hits);
  g_assert_error(wait.error, G_IO_ERROR, G_IO_ERROR_FAILED);
  g_clear_error(&wait.error);

  req.count++;
  wait.done = FALSE;
  g_autoptr(GCancellable) cancel = g_cancellable_new();
  gh_buzz_workspace_search_async(workspace, room, "no reply", cancel, buzz_search_done, &wait);
  gh_test_spin_until(buzz_search_req_pred, &req);
  g_assert_false(wait.done);
  g_cancellable_cancel(cancel);
  gh_test_spin_until(buzz_search_done_pred, &wait);
  g_assert_null(wait.hits);
  g_assert_error(wait.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error(&wait.error);

  g_autoptr(GPtrArray) after = gh_store_nip29_list_groups(f.core.store, NULL);
  g_assert_cmpuint(after->len, ==, 1);
  g_assert_cmpstr(((GhStoreNip29Group *)g_ptr_array_index(before, 0))->state_json, ==,
                  ((GhStoreNip29Group *)g_ptr_array_index(after, 0))->state_json);
  g_autofree gchar *read_after = buzz_search_read_state(f.core.store, conversation_id);
  g_assert_cmpstr(read_after, ==, read_before);
  g_assert_cmpuint(gh_conversation_get_unread_count(model), ==, unread);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, messages);
  g_assert_cmpuint(committed, ==, 0);
  g_assert_null(gh_nip29_room_get_thread_message(room, nip29_event_id(first), NULL));
  g_assert_null(gh_nip29_room_get_thread_message(room, nip29_event_id(second), NULL));

  req.count++;
  wait.done = FALSE;
  gh_buzz_workspace_search_async(workspace, room, "access removed", NULL, buzz_search_done, &wait);
  gh_test_spin_until(buzz_search_req_pred, &req);
  g_autoptr(GError) remove_error = NULL;
  g_assert_true(gh_buzz_service_remove_workspace(f.service, workspace, &remove_error));
  g_assert_no_error(remove_error);
  gh_test_spin_until(buzz_search_done_pred, &wait);
  g_assert_null(wait.hits);
  g_assert_error(wait.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error(&wait.error);
  g_assert_false(gh_buzz_workspace_can_search(workspace, room));
  nostr_event_free(first);
  nostr_event_free(second);
  nostr_event_free(third);
  nostr_event_free(extra);
  nostr_event_free(wrong);
  nostr_event_free(bad);
  nostr_event_free(diff);
  g_clear_object(&room);
  g_clear_object(&workspace);
  buzz_down(&f);
}
