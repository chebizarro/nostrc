/* Uses the real Workspace, signer, durable outbox and WebSocket dispatcher. */
#include "gh-buzz-admin.h"

static void
test_admin_completed(GObject *source, GAsyncResult *result, gpointer data)
{
  LeaveWait *wait = data;
  wait->op = gh_buzz_admin_operation_finish(GH_BUZZ_WORKSPACE(source), result, &wait->error);
  wait->done = TRUE;
}

static GhNip29Op *
test_admin_create(GhBuzzWorkspace *workspace, const gchar *name, const gchar *about,
                  const gchar *type, gboolean private_channel, gboolean unlisted,
                  gboolean admin_adds, gchar **id, GError **error)
{
  LeaveWait wait = {0};
  gh_buzz_admin_create_async(workspace, name, about, type, private_channel, unlisted, admin_adds,
                            test_admin_completed, &wait);
  g_assert_false(wait.done);
  gh_test_spin_until(leave_commit_done, &wait);
  if (wait.error)
    g_propagate_error(error, wait.error);
  *id = wait.op ? g_strdup(gh_nip29_op_get_group_id(wait.op)) : NULL;
  return wait.op;
}

static GhNip29Op *
test_admin_delete(GhBuzzWorkspace *workspace, GhNip29Room *room, GError **error)
{
  LeaveWait wait = {0};
  gh_buzz_admin_delete_async(workspace, room, test_admin_completed, &wait);
  g_assert_false(wait.done);
  gh_test_spin_until(leave_commit_done, &wait);
  if (wait.error)
    g_propagate_error(error, wait.error);
  return wait.op;
}

static void
community_roster(Nip29Relay *relay, const gchar *own_role, const gchar *other_role)
{
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("-", NULL));
  nostr_tags_append(tags, nostr_tag_new("member", hex_alice, own_role, NULL));
  if (other_role)
    nostr_tags_append(tags, nostr_tag_new("member", hex_bob, other_role, NULL));
  nip29_store(relay, nip29_relay_sign(relay, GH_BUZZ_KIND_ROSTER, tags, NULL));
}

static GhBuzzWorkspace *
community_setup(BuzzFixture *f, const gchar *role)
{
  buzz_up(f);
  f->relay.buzz_community = f->relay.buzz_member = TRUE;
  community_roster(&f->relay, role, NULL);
  GhBuzzWorkspace *workspace = buzz_add(f);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  g_assert_cmpstr(gh_buzz_admin_workspace_role(workspace), ==, role);
  return workspace;
}

static void
community_done_test(GObject *source, GAsyncResult *result, gpointer data)
{
  ClaimWait *wait = data;
  wait->ok = gh_buzz_admin_community_finish(GH_BUZZ_WORKSPACE(source), result, &wait->error);
  wait->done = TRUE;
}

static gboolean
community_got_command(gpointer data)
{
  return ((Nip29Relay *)data)->buzz_community_connection != NULL;
}

typedef struct { GhBuzzWorkspace *workspace; const gchar *key, *role; } CommunityRoleWait;
static gboolean
community_role_is(gpointer data)
{
  CommunityRoleWait *wait = data;
  return g_strcmp0(gh_buzz_workspace_get_member_role(wait->workspace, wait->key), wait->role) == 0;
}

static void
buzz_admin_test_community_roster(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = community_setup(&f, "owner");
  ClaimWait wait = {0};
  f.relay.buzz_community_hold_ok = TRUE;
  gh_buzz_admin_community_async(workspace, GH_BUZZ_KIND_RELAY_ADD, hex_bob, "member", community_done_test, &wait);
  gh_test_spin_until(community_got_command, &f.relay);
  g_assert_false(wait.done);
  g_assert_null(gh_buzz_workspace_get_member_role(workspace, hex_bob));
  ClaimWait duplicate = {0};
  gh_buzz_admin_community_async(workspace, GH_BUZZ_KIND_RELAY_ROLE, hex_bob, "admin", community_done_test, &duplicate);
  gh_test_spin_until(buzz_claim_finished, &duplicate);
  g_assert_error(duplicate.error, G_IO_ERROR, G_IO_ERROR_PENDING);
  g_clear_error(&duplicate.error);
  buzz_community_answer(&f.relay, f.relay.buzz_community_connection, f.relay.buzz_community_event);
  g_clear_object(&f.relay.buzz_community_connection);
  f.relay.buzz_community_hold_ok = FALSE;
  gh_test_spin_until(buzz_claim_finished, &wait);
  g_assert_no_error(wait.error);
  g_assert_true(wait.ok);
  g_assert_cmpint(nostr_event_get_kind(f.relay.buzz_community_event), ==, GH_BUZZ_KIND_RELAY_ADD);
  g_assert_cmpstr(nip29_tag_value(f.relay.buzz_community_event, "p"), ==, hex_bob);
  g_assert_cmpstr(nip29_tag_value(f.relay.buzz_community_event, "role"), ==, "member");
  g_assert_null(gh_buzz_workspace_get_member_role(workspace, hex_bob));
  community_roster(&f.relay, "owner", "member");
  CommunityRoleWait role = { workspace, hex_bob, "member" };
  gh_test_spin_until(community_role_is, &role);

  wait = (ClaimWait){0};
  gh_buzz_admin_community_async(workspace, GH_BUZZ_KIND_RELAY_ROLE, hex_bob, "admin", community_done_test, &wait);
  gh_test_spin_until(buzz_claim_finished, &wait);
  g_assert_no_error(wait.error);
  g_assert_true(wait.ok);
  g_assert_cmpstr(nip29_tag_value(f.relay.buzz_community_event, "role"), ==, "admin");
  g_assert_true(community_role_is(&role));
  community_roster(&f.relay, "owner", "admin");
  role.role = "admin";
  gh_test_spin_until(community_role_is, &role);

  wait = (ClaimWait){0};
  gh_buzz_admin_community_async(workspace, GH_BUZZ_KIND_RELAY_REMOVE, hex_bob, NULL, community_done_test, &wait);
  gh_test_spin_until(buzz_claim_finished, &wait);
  g_assert_no_error(wait.error);
  g_assert_true(wait.ok);
  g_assert_null(nip29_tag_value(f.relay.buzz_community_event, "role"));
  g_assert_true(community_role_is(&role));
  community_roster(&f.relay, "owner", NULL);
  role.role = NULL;
  gh_test_spin_until(community_role_is, &role);

  for (int kind = GH_BUZZ_KIND_RELAY_REMOVE; kind <= GH_BUZZ_KIND_RELAY_ROLE; kind++) {
    wait = (ClaimWait){0};
    gh_buzz_admin_community_async(workspace, kind, hex_alice, "member", community_done_test, &wait);
    gh_test_spin_until(buzz_claim_finished, &wait);
    g_assert_error(wait.error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    g_assert_nonnull(strstr(wait.error->message, kind == GH_BUZZ_KIND_RELAY_REMOVE ?
      "cannot remove yourself" : "cannot change your own role"));
    g_clear_error(&wait.error);
    g_assert_cmpstr(gh_buzz_admin_workspace_role(workspace), ==, "owner");
  }
  buzz_down(&f);
}

static gboolean
community_icon_read_held(gpointer data)
{
  return ((Nip29Relay *)data)->held_nip11->len > 0;
}

static void
buzz_admin_test_community_icon(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = community_setup(&f, "admin");
  const gchar *url = "https://nos.lol/icon.png";
  ClaimWait wait = {0};
  f.relay.hold_nip11 = TRUE;
  gh_buzz_admin_community_async(workspace, GH_BUZZ_KIND_RELAY_ICON, NULL, url, community_done_test, &wait);
  gh_test_spin_until(community_icon_read_held, &f.relay);
  g_assert_false(wait.done);
  g_assert_null(gh_buzz_workspace_get_icon(workspace));
  g_assert_cmpstr(nip29_tag_value(f.relay.buzz_community_event, "icon"), ==, url);
  nip29_release_nip11(&f.relay);
  gh_test_spin_until(buzz_claim_finished, &wait);
  g_assert_no_error(wait.error);
  g_assert_cmpstr(gh_buzz_workspace_get_icon(workspace), ==, url);
  wait = (ClaimWait){0};
  gh_buzz_admin_community_async(workspace, GH_BUZZ_KIND_RELAY_ICON, NULL, "", community_done_test, &wait);
  gh_test_spin_until(buzz_claim_finished, &wait);
  g_assert_no_error(wait.error);
  g_assert_null(gh_buzz_workspace_get_icon(workspace));

  /* Real W8 upload on an admitted loopback origin, then publish its verified
   * descriptor rather than a user-entered or locally synthesized URL. */
  g_autoptr(GhBuzzMedia) media = gh_buzz_workspace_dup_media(workspace);
  g_assert_nonnull(media);
  gsize size;
  g_autofree guint8 *png = g_base64_decode(media_png, &size);
  g_autoptr(GBytes) contents = g_bytes_new_static(png, size);
  g_autofree gchar *origin = gh_nip11_document_url(f.relay.url, NULL);
  origin[strlen(origin) - 1] = '\0';
  g_autofree gchar *hash = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, contents);
  BuzzMediaServer server = { .body = contents, .origin = origin, .hash = hash };
  soup_server_add_handler(f.relay.server, "/media", buzz_media_http, &server, NULL);
  gchar dir[] = "w12-icon-XXXXXX";
  g_assert_nonnull(g_mkdtemp(dir));
  g_autofree gchar *path = g_build_filename(dir, "icon.png", NULL);
  g_assert_true(g_file_set_contents(path, (const gchar *)png, size, NULL));
  g_autoptr(GFile) file = g_file_new_for_path(path);
  BuzzMediaResult upload = {0};
  gh_buzz_media_upload_async(media, NULL, file, NULL, buzz_media_uploaded, &upload);
  gh_test_spin_until(buzz_media_done, &upload);
  g_assert_no_error(upload.error);
  g_autoptr(GhBuzzMediaDescriptor) descriptor = upload.descriptor;
  g_assert_nonnull(descriptor);
  g_assert_cmpuint(server.puts, ==, 1);
  wait = (ClaimWait){0};
  gh_buzz_admin_community_uploaded_icon_async(workspace, descriptor->url, community_done_test, &wait);
  gh_test_spin_until(buzz_claim_finished, &wait);
  g_assert_no_error(wait.error);
  g_assert_cmpstr(nip29_tag_value(f.relay.buzz_community_event, "icon"), ==, descriptor->url);
  g_assert_cmpstr(gh_buzz_workspace_get_icon(workspace), ==, descriptor->url);
  g_assert_cmpint(g_remove(path), ==, 0);
  g_assert_cmpint(g_rmdir(dir), ==, 0);
  buzz_down(&f);
}

typedef struct { gboolean done; GhBuzzInvites *result; GError *error; } InviteWait;
static void
community_invites_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  InviteWait *wait = data;
  wait->result = gh_buzz_http_invites_finish(result, &wait->error);
  wait->done = TRUE;
}

static gboolean community_invites_finished(gpointer data) { return ((InviteWait *)data)->done; }
static gboolean community_invites_held(gpointer data) { return ((Nip29Relay *)data)->buzz_invites_pending != NULL; }

static void
buzz_admin_test_community_invites(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = community_setup(&f, "admin");
  const gchar *id = "2b985763-9019-43d1-9df5-a7a2c26d470f";
  const gchar *code = "v2.AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
  g_autofree gchar *url = gh_nip11_document_url(f.relay.url, NULL);
  g_autofree gchar *link = g_strdup_printf("%sinvite/%s", url, code);
  g_autofree gchar *mint = g_strdup_printf("{\"invite_id\":\"%s\",\"code\":\"%s\",\"url\":\"%s\","
    "\"expires_at\":null,\"max_uses\":3,\"uses_remaining\":3}", id, code, link);
  InviteWait wait = {0};
  gh_buzz_http_invite_mint_async(workspace, 0, 3, TRUE, FALSE, NULL, community_invites_done, &wait);
  gh_test_spin_until(community_invites_finished, &wait);
  g_assert_error(wait.error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
  g_clear_error(&wait.error);
  g_assert_cmpuint(f.relay.buzz_invites_posts, ==, 0);
  wait = (InviteWait){0};
  f.relay.buzz_invites_response = mint;
  gh_buzz_http_invite_mint_async(workspace, 0, 3, TRUE, TRUE, NULL, community_invites_done, &wait);
  gh_test_spin_until(community_invites_finished, &wait);
  g_assert_no_error(wait.error);
  g_assert_nonnull(wait.result);
  g_assert_true(g_strcmp0(wait.result->link, link) == 0);
  gh_buzz_invites_free(wait.result);
  json_auto_t *request = json_loads(f.relay.buzz_invites_body, JSON_REJECT_DUPLICATES, NULL);
  g_assert_true(json_is_true(json_object_get(request, "never_expires")));
  g_assert_true(json_is_true(json_object_get(request, "confirm_never_expires")));
  g_assert_cmpint(json_integer_value(json_object_get(request, "max_uses")), ==, 3);
  g_assert_null(json_object_get(request, "ttl_secs"));

  g_autofree gchar *cursor = g_strdup_printf("1000000_%s", id);
  g_autofree gchar *list = g_strdup_printf("{\"invites\":[{\"id\":\"%s\",\"created_by\":\"%s\","
    "\"created_at\":1,\"expires_at\":null,\"max_uses\":3,\"use_count\":1,\"revoked_at\":null,"
    "\"status\":\"active\",\"code\":\"%s\"}],\"next_before\":\"%s\"}", id, hex_alice, code, cursor);
  f.relay.buzz_invites_response = list;
  wait = (InviteWait){0};
  gh_buzz_http_invite_list_async(workspace, NULL, NULL, community_invites_done, &wait);
  gh_test_spin_until(community_invites_finished, &wait);
  g_assert_no_error(wait.error);
  g_assert_null(wait.result->link);
  g_assert_cmpuint(wait.result->rows->len, ==, 1);
  GhBuzzInviteRow *row = g_ptr_array_index(wait.result->rows, 0);
  g_assert_cmpstr(row->id, ==, id);
  g_assert_cmpint(row->use_count, ==, 1);
  g_assert_cmpstr(wait.result->next_before, ==, cursor);
  gh_buzz_invites_free(wait.result);
  wait = (InviteWait){0};
  f.relay.buzz_invites_response = NULL;
  gh_buzz_http_invite_list_async(workspace, cursor, NULL, community_invites_done, &wait);
  gh_test_spin_until(community_invites_finished, &wait);
  g_assert_no_error(wait.error);
  g_assert_cmpuint(wait.result->rows->len, ==, 0);
  g_autofree gchar *query = g_strconcat("before=", cursor, NULL);
  g_assert_cmpstr(f.relay.buzz_invites_query, ==, query);
  gh_buzz_invites_free(wait.result);

  g_autofree gchar *revoked = g_strdup_printf("{\"id\":\"%s\",\"revoked_at\":2}", id);
  f.relay.buzz_invites_response = revoked;
  wait = (InviteWait){0};
  gh_buzz_http_invite_revoke_async(workspace, id, NULL, community_invites_done, &wait);
  gh_test_spin_until(community_invites_finished, &wait);
  g_assert_no_error(wait.error);
  g_assert_nonnull(wait.result);
  g_clear_pointer(&request, json_decref);
  request = json_loads(f.relay.buzz_invites_body, JSON_REJECT_DUPLICATES, NULL);
  g_assert_cmpuint(json_object_size(request), ==, 1);
  g_assert_cmpstr(json_string_value(json_object_get(request, "id")), ==, id);
  gh_buzz_invites_free(wait.result);

  f.relay.buzz_invites_status = 403;
  f.relay.buzz_invites_response = mint; /* Even an erroneous body must not reveal its secret. */
  wait = (InviteWait){0};
  gh_buzz_http_invite_list_async(workspace, NULL, NULL, community_invites_done, &wait);
  gh_test_spin_until(community_invites_finished, &wait);
  g_assert_error(wait.error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_assert_true(strstr(wait.error->message, code) == NULL);
  g_clear_error(&wait.error);
  g_assert_null(wait.result);

  f.relay.buzz_invites_status = 200;
  f.relay.buzz_invites_hold = TRUE;
  wait = (InviteWait){0};
  gh_buzz_http_invite_mint_async(workspace, 60, 0, FALSE, FALSE, NULL, community_invites_done, &wait);
  gh_test_spin_until(community_invites_held, &f.relay);
  g_assert_false(wait.done);
  community_roster(&f.relay, "member", NULL);
  CommunityRoleWait role = { workspace, hex_alice, "member" };
  gh_test_spin_until(community_role_is, &role);
  soup_server_message_unpause(f.relay.buzz_invites_pending);
  g_clear_object(&f.relay.buzz_invites_pending);
  gh_test_spin_until(community_invites_finished, &wait);
  g_assert_null(wait.result);
  g_assert_error(wait.error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_clear_error(&wait.error);

  wait = (InviteWait){0};
  gh_buzz_http_invite_list_async(workspace, NULL, NULL, community_invites_done, &wait);
  gh_test_spin_until(community_invites_finished, &wait);
  g_assert_error(wait.error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_clear_error(&wait.error);
  g_assert_cmpuint(f.relay.buzz_invites_gets, ==, 3);
  g_assert_cmpuint(f.relay.buzz_invites_posts, ==, 3);
  ClaimWait denied = {0};
  gh_buzz_admin_community_async(workspace, GH_BUZZ_KIND_RELAY_ADD, hex_bob, NULL, community_done_test, &denied);
  gh_test_spin_until(buzz_claim_finished, &denied);
  g_assert_error(denied.error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_clear_error(&denied.error);
  g_assert_null(f.relay.buzz_community_event);
  buzz_down(&f);
}

static GhBuzzWorkspace *
buzz_admin_setup(BuzzFixture *f)
{
  buzz_up(f);
  f->relay.buzz_member = f->relay.buzz_admin = TRUE;
  g_autofree gchar *dave = gh_test_pub(4);
  const gchar *keys[] = { hex_alice, hex_bob, hex_carol, dave, NULL };
  buzz_dm_roster(&f->relay, keys);
  GhBuzzWorkspace *workspace = buzz_add(f);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  g_assert_true(gh_buzz_admin_can_create(workspace));
  return workspace;
}

static void
buzz_admin_test_create(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = buzz_admin_setup(&f);
  buzz_begin_held_discovery(&f, workspace);
  f.relay.hold_eose = FALSE;
  f.relay.buzz_admin_hold_state = TRUE;
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) key = fixture_key();
  g_assert_true(gh_store_enable_worker(f.core.store, key, &error));
  g_assert_no_error(error);
  sqlite3 *db = gh_store_get_db(f.core.store);
  guint owner_writes = 0;
  g_assert_cmpint(sqlite3_set_authorizer(db, deny_owner_lifecycle_write, &owner_writes), ==, SQLITE_OK);
  g_autofree gchar *id = NULL;
  g_autoptr(GhNip29Op) op = test_admin_create(workspace, "New Room", "Description", "forum",
    TRUE, FALSE, FALSE, &id, &error);
  g_assert_no_error(error);
  g_assert_nonnull(op);
  g_assert_true(g_uuid_string_is_valid(id));
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(f.core.service)), ==, 0);
  wait_op(op, GH_NIP29_OP_ACCEPTED);
  g_assert_null(gh_buzz_workspace_dup_channel_room(workspace, id));
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(f.core.service)), ==, 0);

  /* A correlated OK and a completed named read don't create a room. */
  BuzzReadResult unverified = {0};
  gh_buzz_workspace_lookup_channel_async(workspace, id, NULL, buzz_lookup_done, &unverified);
  gh_test_spin_until(buzz_read_done, &unverified);
  g_assert_error(unverified.error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
  g_clear_error(&unverified.error);
  g_assert_cmpuint(g_list_model_get_n_items(gh_buzz_workspace_get_channels(workspace)), ==, 0);

  Nip29TestGroup *group = g_hash_table_lookup(f.relay.groups, id);
  nip29_publish_state(&f.relay, group);
  buzz_admin_notice(&f.relay, 44100, id, hex_alice);
  BuzzCountWait rooms = { G_LIST_MODEL(f.core.service), 1 };
  gh_test_spin_until(buzz_count_is, &rooms);
  g_autoptr(GhNip29Room) room = gh_buzz_workspace_dup_channel_room(workspace, id);
  g_assert_nonnull(room);
  g_assert_cmpstr(gh_nip29_room_get_name(room), ==, "New Room");
  g_assert_true(gh_buzz_admin_can_delete(workspace, room));

  g_clear_object(&op);
  g_clear_pointer(&id, g_free);
  op = test_admin_create(workspace, "Duplicate", NULL, "stream", FALSE, FALSE, FALSE, &id, &error);
  g_assert_no_error(error);
  g_assert_nonnull(op);
  wait_op(op, GH_NIP29_OP_REJECTED);
  g_assert_true(gh_buzz_admin_duplicate_name(gh_nip29_op_get_relay_message(op)));
  g_assert_cmpuint(g_list_model_get_n_items(rooms.model), ==, 1);

  g_clear_object(&op);
  op = test_admin_delete(workspace, room, &error);
  g_assert_no_error(error);
  g_assert_nonnull(op);
  wait_op(op, GH_NIP29_OP_ACCEPTED);
  g_assert_true(gh_nip29_room_get_buzz_access(room)); /* relay receipt is not state */
  buzz_admin_delete_state(&f.relay, gh_nip29_room_get_group_id(room), hex_alice);
  rooms.n = 0;
  gh_test_spin_until(buzz_count_is, &rooms);
  g_assert_false(gh_nip29_room_get_buzz_access(room));
  g_assert_cmpuint(owner_writes, ==, 0);
  g_assert_cmpint(sqlite3_set_authorizer(db, NULL, NULL), ==, SQLITE_OK);
  buzz_down(&f);
}

typedef struct { GhNip29Room *room; GhBuzzAdminField field; const gchar *expected; } AdminFieldWait;
static gboolean
buzz_admin_field_matches(gpointer data)
{
  AdminFieldWait *wait = data;
  g_autofree gchar *value = gh_buzz_admin_dup_field(wait->room, wait->field);
  return g_strcmp0(value, wait->expected) == 0;
}

typedef struct { GhNip29Room *room; const gchar *key; gboolean listed; } AdminMemberWait;
static gboolean
buzz_admin_member_matches(gpointer data)
{
  AdminMemberWait *wait = data;
  const GhNip29Group *group = gh_nip29_room_get_group(wait->room);
  return group && ((gh_nip29_group_lookup_member(group, wait->key) == GH_NIP29_MEMBERSHIP_LISTED) == wait->listed);
}

static void
buzz_admin_count_person(const gchar *key, GhBuzzPersonOutcome outcome, const gchar *reason, gpointer data)
{
  guint *counts = data;
  counts[outcome]++;
  if (outcome == GH_BUZZ_PERSON_ADDED)
    g_assert_cmpstr(key, ==, hex_bob);
  else if (outcome == GH_BUZZ_PERSON_ALREADY) {
    g_autofree gchar *dave = gh_test_pub(4);
    g_assert_cmpstr(key, ==, dave);
  } else if (outcome == GH_BUZZ_PERSON_REJECTED) {
    g_assert_cmpstr(key, ==, hex_carol);
    g_assert_cmpstr(reason, ==, "fixture policy");
  }
}

static void
buzz_admin_test_settings(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = buzz_admin_setup(&f);
  Nip29TestGroup *group = nip29_add_group(&f.relay, BUZZ_CHAN, "Before");
  group->about = g_strdup("Keep this");
  nip29_set_member(&f.relay, group, hex_alice, "owner");
  buzz_admin_notice(&f.relay, 44100, BUZZ_CHAN, hex_alice);
  BuzzCountWait rooms = { G_LIST_MODEL(f.core.service), 1 };
  gh_test_spin_until(buzz_count_is, &rooms);
  g_autoptr(GhNip29Room) room = gh_buzz_workspace_dup_channel_room(workspace, BUZZ_CHAN);
  wait_read(room, GH_NIP29_READ_LIVE);
  g_autoptr(GError) error = NULL;
  f.relay.buzz_admin_hold_state = TRUE;
  GhBuzzChannelPatch patch = { .value[GH_BUZZ_ADMIN_NAME] = "After", .value[GH_BUZZ_ADMIN_ABOUT] = "Keep this" };
  g_autoptr(GhNip29Op) op = gh_buzz_admin_patch(workspace, room, &patch, &error);
  g_assert_no_error(error);
  g_assert_nonnull(op);
  wait_op(op, GH_NIP29_OP_ACCEPTED);
  g_assert_cmpstr(gh_nip29_room_get_name(room), ==, "Before");
  g_autoptr(NostrEvent) wire = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_signed(wire, gh_nip29_op_get_signed_json(op), NULL), ==,
                  NOSTR_EVENT_VALIDATION_OK);
  g_assert_cmpuint(nostr_tags_size(nostr_event_get_tags(wire)), ==, 2);
  g_assert_cmpstr(nip29_tag_value(wire, "h"), ==, BUZZ_CHAN);
  g_assert_cmpstr(nip29_tag_value(wire, "name"), ==, "After");
  nip29_publish_state(&f.relay, group);
  AdminFieldWait renamed = { room, GH_BUZZ_ADMIN_NAME, "After" };
  gh_test_spin_until(buzz_admin_field_matches, &renamed);
  g_autofree gchar *about = gh_buzz_admin_dup_field(room, GH_BUZZ_ADMIN_ABOUT);
  g_assert_cmpstr(about, ==, "Keep this");

  g_clear_object(&op);
  g_autofree gchar *dave = gh_test_pub(4);
  nip29_set_member(&f.relay, group, dave, NULL);
  AdminMemberWait dave_listed = { room, dave, TRUE };
  gh_test_spin_until(buzz_admin_member_matches, &dave_listed);
  const gchar *people[] = { hex_bob, hex_carol, dave, NULL };
  op = gh_buzz_admin_add(workspace, room, people, "member", &error);
  g_assert_no_error(error);
  g_assert_nonnull(op);
  wait_op(op, GH_NIP29_OP_ACCEPTED);
  guint counts[4] = {0};
  g_assert_true(gh_buzz_admin_member_results(gh_nip29_op_get_relay_message(op), buzz_admin_count_person, counts));
  g_assert_cmpuint(counts[GH_BUZZ_PERSON_ADDED], ==, 1);
  g_assert_cmpuint(counts[GH_BUZZ_PERSON_REJECTED], ==, 1);
  g_assert_cmpuint(counts[GH_BUZZ_PERSON_ALREADY], ==, 1);
  AdminMemberWait bob = { room, hex_bob, FALSE };
  g_assert_true(buzz_admin_member_matches(&bob));
  nip29_publish_state(&f.relay, group);
  bob.listed = TRUE;
  gh_test_spin_until(buzz_admin_member_matches, &bob);

  f.relay.buzz_admin_hold_state = FALSE;
  g_clear_object(&op);
  op = gh_buzz_admin_remove(workspace, room, hex_bob, &error);
  g_assert_no_error(error);
  g_assert_nonnull(op);
  wait_op(op, GH_NIP29_OP_ACCEPTED);
  bob.listed = FALSE;
  gh_test_spin_until(buzz_admin_member_matches, &bob);

  f.relay.buzz_admin_hold_state = TRUE;
  g_clear_object(&op);
  GhBuzzChannelPatch archive = { .value[GH_BUZZ_ADMIN_ARCHIVED] = "true" };
  op = gh_buzz_admin_patch(workspace, room, &archive, &error);
  g_assert_no_error(error);
  g_assert_nonnull(op);
  wait_op(op, GH_NIP29_OP_ACCEPTED);
  g_assert_false(gh_nip29_room_get_buzz_read_only(room));
  nip29_publish_state(&f.relay, group);
  AdminFieldWait archived = { room, GH_BUZZ_ADMIN_ARCHIVED, "true" };
  gh_test_spin_until(buzz_admin_field_matches, &archived);
  g_assert_true(gh_nip29_room_get_buzz_read_only(room));

  f.relay.buzz_admin_hold_state = FALSE;
  g_clear_object(&op);
  archive.value[GH_BUZZ_ADMIN_ARCHIVED] = "false";
  op = gh_buzz_admin_patch(workspace, room, &archive, &error);
  g_assert_no_error(error);
  g_assert_nonnull(op);
  wait_op(op, GH_NIP29_OP_ACCEPTED);
  archived.expected = "false";
  gh_test_spin_until(buzz_admin_field_matches, &archived);
  g_assert_false(gh_nip29_room_get_buzz_read_only(room));

  g_clear_object(&op);
  f.relay.buzz_admin_hold_state = TRUE;
  op = test_admin_delete(workspace, room, &error);
  g_assert_no_error(error);
  g_assert_nonnull(op);
  wait_op(op, GH_NIP29_OP_ACCEPTED);
  g_assert_true(gh_nip29_room_get_buzz_access(room));
  buzz_admin_delete_state(&f.relay, BUZZ_CHAN, hex_alice);
  rooms.n = 0;
  gh_test_spin_until(buzz_count_is, &rooms);
  g_assert_false(gh_nip29_room_get_buzz_access(room));
  BuzzReadResult missing = {0};
  gh_buzz_workspace_lookup_channel_async(workspace, BUZZ_CHAN, NULL, buzz_lookup_done, &missing);
  gh_test_spin_until(buzz_read_done, &missing);
  g_assert_error(missing.error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
  g_clear_error(&missing.error);
  g_assert_cmpuint(g_list_model_get_n_items(gh_buzz_workspace_get_channels(workspace)), ==, 0);
  buzz_down(&f);
}

static gboolean
buzz_admin_actor_demoted(gpointer data)
{
  return g_strcmp0(gh_nip29_room_get_buzz_role(data, hex_alice), "member") == 0;
}

static void
buzz_admin_test_non_admin(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = buzz_admin_setup(&f);
  Nip29TestGroup *group = nip29_add_group(&f.relay, BUZZ_CHAN, "Before");
  nip29_set_member(&f.relay, group, hex_alice, "owner");
  buzz_admin_notice(&f.relay, 44100, BUZZ_CHAN, hex_alice);
  BuzzCountWait rooms = { G_LIST_MODEL(f.core.service), 1 };
  gh_test_spin_until(buzz_count_is, &rooms);
  g_autoptr(GhNip29Room) room = gh_buzz_workspace_dup_channel_room(workspace, BUZZ_CHAN);
  g_assert_nonnull(room);
  g_autoptr(GError) error = NULL;
  GhBuzzChannelPatch patch = { .value[GH_BUZZ_ADMIN_NAME] = "Forbidden" };
  wait_read(room, GH_NIP29_READ_LIVE);
  f.core.mock.hold = TRUE;
  g_autoptr(GhNip29Op) pending = gh_buzz_admin_patch(workspace, room, &patch, &error);
  g_assert_no_error(error);
  g_assert_nonnull(pending);
  HeldWait held = { &f.core.mock, 1 };
  gh_test_spin_until(signer_held, &held);
  g_hash_table_remove(group->admins, hex_alice);
  nip29_publish_state(&f.relay, group);
  gh_test_spin_until(buzz_admin_actor_demoted, room);
  f.core.mock.hold = FALSE;
  gh_test_signer_release_all(&f.core.mock);
  wait_op(pending, GH_NIP29_OP_QUEUED);
  g_assert_null(gh_nip29_op_get_signed_json(pending));
  g_assert_true(gh_nip29_outbox_cancel(gh_nip29_service_get_outbox(f.core.service), pending, &error));
  g_assert_no_error(error);
  g_assert_null(nip29_last_received(&f.relay, 9002));
  g_assert_null(gh_buzz_admin_patch(workspace, room, &patch, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_clear_error(&error);
  g_assert_null(test_admin_delete(workspace, room, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_clear_error(&error);
  g_assert_true(gh_buzz_admin_can_edit(workspace, room, GH_BUZZ_ADMIN_TOPIC));
  patch.value[GH_BUZZ_ADMIN_NAME] = NULL;
  patch.value[GH_BUZZ_ADMIN_TOPIC] = "A proposal";
  f.relay.buzz_admin_refusal = "restricted: not allowed";
  g_autoptr(GhNip29Op) op = gh_buzz_admin_patch(workspace, room, &patch, &error);
  g_assert_no_error(error);
  g_assert_nonnull(op);
  wait_op(op, GH_NIP29_OP_REJECTED);
  g_autofree gchar *topic = gh_buzz_admin_dup_field(room, GH_BUZZ_ADMIN_TOPIC);
  g_assert_cmpstr(topic, ==, "");
  buzz_down(&f);
}
