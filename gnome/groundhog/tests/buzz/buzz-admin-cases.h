/* Uses the real Workspace, signer, durable outbox and WebSocket dispatcher. */
#include "gh-buzz-admin.h"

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
  g_autofree gchar *id = NULL;
  g_autoptr(GhNip29Op) op = gh_buzz_admin_create(workspace, "New Room", "Description", "forum",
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
  op = gh_buzz_admin_create(workspace, "Duplicate", NULL, "stream", FALSE, FALSE, FALSE, &id, &error);
  g_assert_no_error(error);
  g_assert_nonnull(op);
  wait_op(op, GH_NIP29_OP_REJECTED);
  g_assert_true(gh_buzz_admin_duplicate_name(gh_nip29_op_get_relay_message(op)));
  g_assert_cmpuint(g_list_model_get_n_items(rooms.model), ==, 1);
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
  op = gh_buzz_admin_delete(workspace, room, &error);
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
  g_assert_null(gh_buzz_admin_delete(workspace, room, &error));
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
