/* Exercises the real Workspace/sign/publish/lookup path on the loopback relay. */
#define BUZZ_MOVED "8feee0a5-9027-4500-ad45-3fd9006f1abe"

typedef struct {
  gboolean done, ok;
  GError *error;
  GhBuzzChannelItem *item;
} DmWait;

static gboolean dm_done(gpointer data) { return ((DmWait *)data)->done; }

static void
dm_result(GObject *source, GAsyncResult *result, gpointer data)
{
  DmWait *wait = data;
  wait->ok = gh_buzz_workspace_dm_finish(GH_BUZZ_WORKSPACE(source), result, &wait->item, &wait->error);
  wait->done = TRUE;
}

static GhBuzzChannelItem *
dm_call(GhBuzzWorkspace *ws, const gchar *id, const gchar *peer, GhBuzzDmHistory history)
{
  DmWait wait = {0};
  const gchar *peers[] = {peer, NULL};
  gh_buzz_workspace_dm_async(ws, id, peer ? peers : NULL, history, NULL, dm_result, &wait);
  gh_test_spin_until(dm_done, &wait);
  g_assert_no_error(wait.error);
  g_assert_true(wait.ok);
  return wait.item;
}

static void
dm_fixture(BuzzFixture *f)
{
  buzz_up(f);
  f->relay.buzz_member = TRUE;
  f->relay.buzz_dm_open_id = BUZZ_DM;
  f->relay.buzz_dm_moved_id = BUZZ_MOVED;
  const gchar *roster[] = {hex_alice, hex_bob, hex_carol, NULL};
  buzz_dm_roster(&f->relay, roster);
}

static void
assert_dm_result(GhBuzzChannelItem *item, const gchar *id)
{
  g_assert_nonnull(item);
  g_assert_cmpstr(gh_buzz_channel_item_get_metadata(item)->id, ==, id);
  g_autoptr(GhNip29Room) room = gh_buzz_channel_item_dup_room(item);
  g_assert_nonnull(room);
  g_assert_true(gh_nip29_room_get_buzz_dm(room));
}

static void
buzz_test_dm_commands(void)
{
  BuzzFixture f = {0};
  dm_fixture(&f);
  g_autoptr(GhBuzzWorkspace) ws = buzz_add(&f);
  buzz_wait_state(ws, GH_BUZZ_READY);
  g_assert_null(gh_buzz_workspace_dup_dm(ws, BUZZ_DM));
  g_autoptr(GhBuzzChannelItem) dm = dm_call(ws, NULL, hex_bob, GH_BUZZ_DM_HISTORY_DEFAULT);
  assert_dm_result(dm, BUZZ_DM);
  g_auto(GStrv) original = gh_buzz_dm_dup_members(dm);
  g_assert_cmpuint(g_strv_length(original), ==, 2);
  g_assert_cmpuint(f.relay.buzz_dm_commands, ==, 1);

  DmWait ask = {0};
  const gchar *addition[] = {hex_carol, NULL};
  gh_buzz_workspace_dm_async(ws, BUZZ_DM, addition, GH_BUZZ_DM_HISTORY_ASK, NULL, dm_result, &ask);
  gh_test_spin_until(dm_done, &ask);
  g_assert_error(ask.error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK);
  g_clear_error(&ask.error);
  g_assert_null(ask.item);
  g_assert_cmpuint(f.relay.buzz_dm_commands, ==, 2);
  g_auto(GStrv) unchanged = gh_buzz_dm_dup_members(dm);
  g_assert_true(g_strv_equal((const gchar *const *)unchanged, (const gchar *const *)original));

  g_autoptr(GhBuzzChannelItem) moved = dm_call(ws, BUZZ_DM, hex_carol, GH_BUZZ_DM_HISTORY_DEFAULT);
  assert_dm_result(moved, BUZZ_MOVED);
  g_auto(GStrv) grown = gh_buzz_dm_dup_members(moved);
  g_assert_cmpuint(g_strv_length(grown), ==, 3);
  g_autoptr(GhBuzzChannelItem) original_dm = gh_buzz_workspace_dup_dm(ws, BUZZ_DM);
  g_assert_nonnull(original_dm);
  g_autoptr(GhBuzzChannelItem) included = dm_call(ws, BUZZ_DM, hex_carol, GH_BUZZ_DM_HISTORY_INCLUDE);
  assert_dm_result(included, BUZZ_DM);
  g_auto(GStrv) shared = gh_buzz_dm_dup_members(included);
  g_assert_true(g_strv_equal((const gchar *const *)grown, (const gchar *const *)shared));
  g_assert_cmpuint(f.relay.buzz_dm_commands, ==, 4);
  buzz_down(&f);
}

static gboolean
has_authenticated_sub(gpointer data)
{
  return ((Nip29Relay *)data)->subs->len > 0;
}

static void
buzz_test_dm_visibility(void)
{
  BuzzFixture f = {0};
  dm_fixture(&f);
  Nip29TestGroup *relay_dm = buzz_dm_room(&f.relay, BUZZ_DM);
  nip29_set_member(&f.relay, relay_dm, hex_alice, NULL);
  nip29_set_member(&f.relay, relay_dm, hex_bob, NULL);
  NostrTags *wrong_viewer = nostr_tags_new(0);
  nostr_tags_append(wrong_viewer, nostr_tag_new("d", hex_bob, NULL));
  nostr_tags_append(wrong_viewer, nostr_tag_new("p", hex_alice, NULL));
  nip29_store(&f.relay, nip29_relay_sign(&f.relay, 30622, wrong_viewer, NULL));
  f.relay.hold_eose = TRUE;
  g_autoptr(GhBuzzWorkspace) ws = buzz_add(&f);
  gh_test_spin_until(has_authenticated_sub, &f.relay);
  g_assert_null(gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_DM));
  g_assert_cmpuint(g_list_model_get_n_items(gh_buzz_workspace_get_dms(ws)), ==, 0);
  g_assert_cmpuint(f.relay.subs->len, ==, 1);
  Nip29Sub *sub = g_ptr_array_index(f.relay.subs, 0);
  g_autofree gchar *eose = g_strdup_printf("[\"EOSE\",\"%s\"]", sub->sub_id);
  f.relay.hold_eose = FALSE;
  nip29_send(sub->connection, eose);
  buzz_wait_state(ws, GH_BUZZ_READY);
  g_assert_false(gh_buzz_workspace_get_dm_visibility_ready(ws));
  g_assert_null(gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_DM));
  buzz_dm_visibility(&f.relay, hex_alice, NULL);
  BuzzCountWait visible = {gh_buzz_workspace_get_dms(ws), 1};
  gh_test_spin_until(buzz_count_is, &visible);
  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_DM);
  g_assert_nonnull(room);
  wait_read(room, GH_NIP29_READ_LIVE);

  /* Receipt alone cannot hide. The later snapshot can; no membership or
   * subscription is dropped, and a received message does not unhide. */
  f.relay.buzz_dm_hold_visibility = TRUE;
  DmWait hide = {0};
  gh_buzz_workspace_dm_async(ws, BUZZ_DM, NULL, GH_BUZZ_DM_HISTORY_DEFAULT, NULL, dm_result, &hide);
  wait_count(&f.relay.buzz_dm_commands, 1);
  g_assert_false(hide.done);
  g_assert_true(buzz_count_is(&visible));
  buzz_dm_visibility(&f.relay, hex_bob, BUZZ_DM);
  buzz_dm_visibility(&f.relay, hex_alice, BUZZ_DM);
  gh_test_spin_until(dm_done, &hide);
  g_assert_true(hide.ok);
  g_assert_null(hide.item);
  g_assert_true(gh_buzz_workspace_dm_is_hidden(ws, BUZZ_DM));
  g_assert_cmpuint(g_list_model_get_n_items(visible.model), ==, 0);
  member_post(&f.relay, KEY_BOB, BUZZ_DM, "Message while hidden");
  wait_messages(f.core.model, gh_nip29_room_get_room_id(room), 1);
  g_assert_cmpuint(g_list_model_get_n_items(visible.model), ==, 0);

  gh_test_release(g_steal_pointer(&f.service));
  restart(&f.core);
  g_clear_object(&room);
  g_autoptr(GhNetHttp) http = gh_net_http_new(f.core.settings);
  g_autoptr(GError) error = NULL;
  f.service = gh_buzz_service_new(f.core.store, f.core.accounts, f.core.service, http, &error);
  g_assert_no_error(error);
  g_clear_object(&ws);
  ws = gh_buzz_service_lookup_workspace(f.service, f.relay.url);
  g_assert_nonnull(ws);
  BuzzCountWait adopted = {G_LIST_MODEL(f.core.service), 1};
  gh_test_spin_until(buzz_count_is, &adopted);
  g_assert_true(gh_buzz_workspace_dm_is_hidden(ws, BUZZ_DM));
  visible.model = gh_buzz_workspace_get_dms(ws);
  g_assert_cmpuint(g_list_model_get_n_items(visible.model), ==, 0);
  g_autoptr(GhBuzzChannelItem) reopened = dm_call(ws, NULL, hex_bob, GH_BUZZ_DM_HISTORY_DEFAULT);
  assert_dm_result(reopened, BUZZ_DM);
  gh_test_spin_until(buzz_count_is, &visible);
  g_assert_false(gh_buzz_workspace_dm_is_hidden(ws, BUZZ_DM));
  buzz_down(&f);
}

static void
buzz_test_dm_unconfirmed(void)
{
  BuzzFixture f = {0};
  dm_fixture(&f);
  g_autoptr(GhBuzzWorkspace) ws = buzz_add(&f);
  buzz_wait_state(ws, GH_BUZZ_READY);
  f.relay.buzz_dm_lose_ok = TRUE;
  g_autoptr(GhBuzzChannelItem) dm = dm_call(ws, NULL, hex_bob, GH_BUZZ_DM_HISTORY_DEFAULT);
  assert_dm_result(dm, BUZZ_DM);
  g_assert_cmpuint(f.relay.buzz_dm_commands, ==, 1);
  f.relay.buzz_dm_lose_ok = FALSE;
  f.relay.buzz_dm_result = "duplicate: already processed";
  g_autoptr(GhBuzzChannelItem) duplicate = dm_call(ws, NULL, hex_bob, GH_BUZZ_DM_HISTORY_DEFAULT);
  assert_dm_result(duplicate, BUZZ_DM);
  g_assert_cmpuint(f.relay.buzz_dm_commands, ==, 2);
  Nip29TestGroup *other = buzz_dm_room(&f.relay, BUZZ_MOVED);
  nip29_set_member(&f.relay, other, hex_alice, NULL);
  nip29_set_member(&f.relay, other, hex_bob, NULL);
  f.relay.buzz_dm_result = "response:{broken";
  DmWait ambiguous = {0};
  const gchar *peers[] = {hex_bob, NULL};
  gh_buzz_workspace_dm_async(ws, NULL, peers, GH_BUZZ_DM_HISTORY_DEFAULT, NULL, dm_result, &ambiguous);
  gh_test_spin_until(dm_done, &ambiguous);
  g_assert_error(ambiguous.error, G_IO_ERROR, G_IO_ERROR_FAILED);
  g_clear_error(&ambiguous.error);
  g_assert_null(ambiguous.item);
  const gchar *unknown = "71a5a2d8-c130-40b2-8cc7-144fb3652dce";
  g_autofree gchar *result = g_strdup_printf("response:{\"channel_id\":\"%s\",\"created\":true}", unknown);
  f.relay.buzz_dm_result = result;
  DmWait no_evidence = {0};
  gh_buzz_workspace_dm_async(ws, NULL, peers, GH_BUZZ_DM_HISTORY_DEFAULT, NULL, dm_result, &no_evidence);
  gh_test_spin_until(dm_done, &no_evidence);
  g_assert_error(no_evidence.error, G_IO_ERROR, G_IO_ERROR_FAILED);
  g_clear_error(&no_evidence.error);
  g_assert_null(no_evidence.item);
  g_assert_null(gh_nip29_service_lookup(f.core.service, f.relay.url, unknown));
  g_assert_cmpuint(f.relay.buzz_dm_commands, ==, 4);
  buzz_down(&f);
}

static void
buzz_test_dm_signer_cancel(void)
{
  BuzzFixture f = {0};
  dm_fixture(&f);
  g_autoptr(GhBuzzWorkspace) ws = buzz_add(&f);
  buzz_wait_state(ws, GH_BUZZ_READY);
  f.core.mock.hold = TRUE;
  HeldWait held = {&f.core.mock, 1};
  DmWait wait = {0};
  const gchar *peers[] = {hex_bob, NULL};
  gh_buzz_workspace_dm_async(ws, NULL, peers, GH_BUZZ_DM_HISTORY_DEFAULT, NULL, dm_result, &wait);
  gh_test_spin_until(signer_held, &held);
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_account_controller_select(f.core.accounts, npub_bob, &error));
  g_assert_no_error(error);
  gh_test_spin_until(dm_done, &wait);
  g_assert_error(wait.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error(&wait.error);
  g_assert_null(wait.item);
  f.core.mock.hold = FALSE;
  gh_test_signer_release_all(&f.core.mock);
  drain();
  g_assert_cmpuint(f.relay.buzz_dm_commands, ==, 0);
  buzz_down(&f);
}
