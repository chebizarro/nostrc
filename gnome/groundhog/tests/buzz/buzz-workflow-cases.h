/* Included by test_nip29_service.c; uses the opt-in Buzz relay driver. */
static NostrEvent *
buzz_workflow_fixture(Nip29Relay *relay, gint kind, gint64 at, const gchar *key,
                      gboolean marked, gboolean duplicate, const gchar *content)
{
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("h", BUZZ_CHAN, NULL));
  nostr_tags_append(tags, nostr_tag_new("p", hex_alice, "", "owner", NULL));
  nostr_tags_append(tags, nostr_tag_new("buzz:workflow-owner", hex_alice, NULL));
  if (marked)
    nostr_tags_append(tags, nostr_tag_new("buzz:workflow", "true", NULL));
  if (duplicate)
    nostr_tags_append(tags, nostr_tag_new("buzz:workflow", "true", NULL));
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, kind);
  nostr_event_set_created_at(event, at ? at : nip29_now(relay));
  nostr_event_set_content(event, content);
  nostr_event_set_tags(event, tags);
  g_assert_cmpint(nostr_event_sign(event, key ? key : relay->sk), ==, 0);
  return event;
}

typedef struct {
  GMainLoop *loop;
  GSourceFunc reached;
  gpointer data;
} WorkflowWait;

static void
workflow_progress(WorkflowWait *wait)
{
  if (wait->reached(wait->data))
    g_main_loop_quit(wait->loop);
}

static void
workflow_property_changed(GObject *object, GParamSpec *property, WorkflowWait *wait)
{
  (void)object;
  (void)property;
  workflow_progress(wait);
}

static void
workflow_items_changed(GListModel *model, guint position, guint removed, guint added,
                       WorkflowWait *wait)
{
  (void)model;
  (void)position;
  (void)removed;
  (void)added;
  workflow_progress(wait);
}

static gboolean
workflow_deadline(gpointer data)
{
  g_main_loop_quit(data);
  return G_SOURCE_REMOVE;
}

static void
workflow_wait(gpointer object, const gchar *signal, GCallback callback,
              GSourceFunc reached, gpointer data)
{
  if (reached(data))
    return;
  g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
  WorkflowWait wait = {loop, reached, data};
  gulong handler = g_signal_connect(object, signal, callback, &wait);
  g_autoptr(GSource) watchdog = g_timeout_source_new_seconds(10);
  g_source_set_callback(watchdog, workflow_deadline, loop, NULL);
  g_source_attach(watchdog, NULL);
  g_main_loop_run(loop);
  g_source_destroy(watchdog);
  g_signal_handler_disconnect(object, handler);
  g_assert_true(reached(data));
}

static void
buzz_test_workflow_output(void)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  f.relay.buzz_member = TRUE;
  g_object_set_data(G_OBJECT(f.relay.server), BUZZ_CHAN, "workflow");
  Nip29TestGroup *group = nip29_add_group(&f.relay, BUZZ_CHAN, "Workflow channel");
  nip29_set_member(&f.relay, group, hex_alice, NULL);
  nip29_set_member(&f.relay, group, hex_bob, NULL);
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  BuzzWait ready = { workspace, GH_BUZZ_READY };
  workflow_wait(workspace, "notify::state", G_CALLBACK(workflow_property_changed),
                buzz_state_is, &ready);
  BuzzCountWait rooms = { G_LIST_MODEL(f.core.service), 1 };
  workflow_wait(rooms.model, "items-changed", G_CALLBACK(workflow_items_changed),
                buzz_count_is, &rooms);
  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_CHAN);
  g_assert_nonnull(room);
  RoomWait live = { room, GH_NIP29_READ_LIVE };
  workflow_wait(room, "notify::read-state", G_CALLBACK(workflow_property_changed), read_is, &live);
  GhConversation *model = gh_conversation_store_lookup(f.core.model, gh_nip29_room_get_room_id(room));
  g_assert_nonnull(model);

  const gchar *literal = "<b>literal workflow output</b>";
  NostrEvent *output = buzz_workflow_fixture(&f.relay, 9, 0, NULL, TRUE, FALSE, literal);
  NostrEvent *lookalike = buzz_workflow_fixture(&f.relay, 9, 0, gh_test_secret[KEY_BOB], TRUE, FALSE, literal);
  NostrEvent *unmarked = buzz_workflow_fixture(&f.relay, 9, 0, NULL, FALSE, FALSE, literal);
  NostrEvent *duplicate = buzz_workflow_fixture(&f.relay, 9, 0, NULL, TRUE, TRUE, literal);
  g_autofree gchar *output_id = g_strdup(nip29_event_id(output));
  g_autofree gchar *lookalike_id = g_strdup(nip29_event_id(lookalike));
  g_autofree gchar *unmarked_id = g_strdup(nip29_event_id(unmarked));
  g_autofree gchar *duplicate_id = g_strdup(nip29_event_id(duplicate));
  g_autofree gchar *wire = nostr_event_serialize_compact(output);
  g_autoptr(GhMessage) unscoped = gh_message_new_from_buzz_event(hex_alice, f.relay.url, wire, NULL);
  g_assert_nonnull(unscoped);
  g_assert_null(gh_message_get_buzz_workflow_owner(unscoped));
  *strstr(wire, "literal workflow output") = 'L';
  g_assert_null(gh_message_new_from_managed_buzz_event(hex_alice, f.relay.url, wire, f.relay.pk, NULL));

  const gint forged_kinds[] = { 46001, 46002, 46003, 46004, 46005, 46006, 46007,
                                46010, 46011, 46012 };
  g_autoptr(GPtrArray) forged_ids = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; i < G_N_ELEMENTS(forged_kinds); i++) {
    NostrEvent *forgery = buzz_workflow_fixture(&f.relay, forged_kinds[i], 0, gh_test_secret[KEY_BOB],
                                                TRUE, FALSE, "Forged workflow state");
    g_ptr_array_add(forged_ids, g_strdup(nip29_event_id(forgery)));
    g_autofree gchar *forgery_wire = nostr_event_serialize_compact(forgery);
    g_assert_null(gh_message_new_from_managed_buzz_event(hex_alice, f.relay.url, forgery_wire,
                                                        f.relay.pk, NULL));
    nip29_store(&f.relay, forgery);
  }
  nip29_store(&f.relay, output);
  nip29_store(&f.relay, lookalike);
  nip29_store(&f.relay, unmarked);
  nip29_store(&f.relay, duplicate);
  BuzzCountWait messages = { G_LIST_MODEL(model), 4 };
  workflow_wait(messages.model, "items-changed", G_CALLBACK(workflow_items_changed),
                buzz_count_is, &messages);
  for (guint i = 0; i < forged_ids->len; i++)
    g_assert_null(gh_conversation_lookup_message(model, g_ptr_array_index(forged_ids, i)));

  GhMessage *verified = gh_conversation_lookup_message(model, output_id);
  g_assert_cmpstr(gh_message_get_buzz_workflow_owner(verified), ==, hex_alice);
  g_assert_cmpstr(gh_message_get_sender(verified), ==, f.relay.pk);
  g_assert_cmpstr(gh_message_get_content(verified), ==, literal);
  GhMessage *ordinary = gh_conversation_lookup_message(model, lookalike_id);
  g_assert_null(gh_message_get_buzz_workflow_owner(ordinary));
  g_assert_cmpstr(gh_message_get_sender(ordinary), ==, hex_bob);
  g_assert_null(gh_message_get_buzz_workflow_owner(gh_conversation_lookup_message(model, unmarked_id)));
  g_assert_null(gh_message_get_buzz_workflow_owner(gh_conversation_lookup_message(model, duplicate_id)));

  g_assert_false(gh_message_can_buzz_edit(verified));
  const gint64 at = gh_clock_get_unix(f.core.clock);
  NostrEvent *forgery = buzz_edit_signed(40003, at, BUZZ_CHAN, output_id, "forged edit", FALSE, KEY_BOB);
  g_autofree gchar *edit_wire = nip29_event_json(forgery);
  g_assert_true(gh_nip29_room_apply_buzz_edit_head(room, edit_wire, NULL));
  nip29_store(&f.relay, forgery);
  NostrEvent *ordinary_edit = buzz_edit_signed(40003, at, BUZZ_CHAN, lookalike_id,
                                              "ordinary replacement", FALSE, KEY_BOB);
  g_autofree gchar *edit_id = g_strdup(nip29_event_id(ordinary_edit));
  nip29_store(&f.relay, ordinary_edit);
  BuzzEditWait edit_wait = {model, lookalike_id, "ordinary replacement", edit_id};
  gh_test_spin_until(buzz_edit_visible, &edit_wait);
  g_assert_null(gh_message_get_buzz_workflow_owner(ordinary));
  g_assert_cmpstr(gh_message_get_content(verified), ==, literal);
  g_assert_null(gh_message_get_buzz_edit_id(verified));
  g_autoptr(GhMessage) before = g_object_ref(verified);
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_nip29_service_reset_latest(f.core.service, model, &error));
  g_assert_no_error(error);
  verified = gh_conversation_lookup_message(model, output_id);
  g_assert_true(verified != before);
  g_assert_cmpstr(gh_message_get_buzz_workflow_owner(verified), ==, hex_alice);
  g_assert_null(gh_message_get_buzz_workflow_owner(gh_conversation_lookup_message(model, lookalike_id)));
  buzz_down(&f);
}
