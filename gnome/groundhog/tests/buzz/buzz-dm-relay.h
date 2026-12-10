/* Opt-in W5 rules. Included by nip29-relay.h after the fixture primitives. */
#include <jansson.h>
static G_GNUC_UNUSED void
buzz_dm_visibility(Nip29Relay *relay, const gchar *viewer, const gchar *hidden)
{
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("d", viewer, NULL));
  nostr_tags_append(tags, nostr_tag_new("p", viewer, NULL));
  if (hidden)
    nostr_tags_append(tags, nostr_tag_new("h", hidden, NULL));
  nip29_store(relay, nip29_relay_sign(relay, 30622, tags, NULL));
}

static G_GNUC_UNUSED void
buzz_dm_roster(Nip29Relay *relay, const gchar *const *keys)
{
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("-", NULL));
  for (guint i = 0; keys[i]; i++)
    nostr_tags_append(tags, nostr_tag_new("member", keys[i], "member", NULL));
  nip29_store(relay, nip29_relay_sign(relay, 13534, tags, NULL));
}

static Nip29TestGroup *
buzz_dm_room(Nip29Relay *relay, const gchar *id)
{
  Nip29TestGroup *group = g_hash_table_lookup(relay->groups, id);
  if (!group) {
    g_object_set_data_full(G_OBJECT(relay->server), id, g_strdup("dm"), g_free);
    group = nip29_add_group(relay, id, "Direct chat");
    group->private_ = group->closed = group->restricted = TRUE;
  }
  return group;
}

static void
buzz_dm_command(Nip29Relay *relay, SoupWebsocketConnection *connection, NostrEvent *event, gint kind)
{
  const gchar *viewer = nostr_event_get_pubkey(event);
  const gchar *channel = nip29_tag_value(event, "h");
  const gchar *history = nip29_tag_value(event, "history");
  NostrTags *tags = nostr_event_get_tags(event);
  g_assert_cmpstr(nostr_event_get_content(event), ==, "");
  relay->buzz_dm_commands++;
  if (kind == 41012) {
    g_assert_nonnull(channel);
    g_assert_cmpuint(nostr_tags_size(tags), ==, 1);
    if (!relay->buzz_dm_hold_visibility)
      buzz_dm_visibility(relay, viewer, channel);
    nip29_ok(relay, connection, event, TRUE, "{}");
    nostr_event_free(event);
    return;
  }
  const gchar *id = relay->buzz_dm_open_id;
  gboolean created = FALSE;
  if (kind == 41010) {
    g_assert_null(channel);
    g_assert_null(history);
    created = !g_hash_table_contains(relay->groups, id);
    Nip29TestGroup *target = buzz_dm_room(relay, id);
    g_hash_table_add(target->members, g_strdup(viewer));
    const gchar *previous = NULL;
    for (gsize i = 0; i < nostr_tags_size(tags); i++) {
      const NostrTag *tag = nostr_tags_get(tags, i);
      g_assert_cmpstr(nostr_tag_get_key(tag), ==, "p");
      const gchar *peer = nostr_tag_get_value(tag);
      g_assert_cmpstr(peer, !=, viewer);
      if (previous)
        g_assert_cmpstr(previous, <, peer);
      previous = peer;
      g_hash_table_add(target->members, g_strdup(peer));
    }
    nip29_publish_state(relay, target);
    if (!created)
      buzz_dm_visibility(relay, viewer, NULL);
  } else {
    g_assert_nonnull(channel);
    const gchar *peer = nip29_tag_value(event, "p");
    g_assert_nonnull(peer);
    g_assert_cmpuint(nostr_tags_size(tags), ==, history ? 3 : 2);
    if (g_strcmp0(history, "ask") == 0) {
      nip29_ok(relay, connection, event, FALSE, "needs-choice: history");
      nostr_event_free(event);
      return;
    }
    Nip29TestGroup *origin = g_hash_table_lookup(relay->groups, channel);
    g_assert_nonnull(origin);
    id = history ? channel : relay->buzz_dm_moved_id;
    if (history)
      g_assert_cmpstr(history, ==, "include");
    g_assert_nonnull(id);
    created = !g_hash_table_contains(relay->groups, id);
    Nip29TestGroup *target = history ? origin : buzz_dm_room(relay, id);
    if (target != origin) {
      GHashTableIter it;
      gpointer key;
      g_hash_table_iter_init(&it, origin->members);
      while (g_hash_table_iter_next(&it, &key, NULL))
        g_hash_table_add(target->members, g_strdup(key));
    }
    g_hash_table_add(target->members, g_strdup(peer));
    nip29_publish_state(relay, target);
  }
  /* An unrelated OK advertises a different channel. It cannot be used. */
  nip29_send(connection,
    "[\"OK\",\"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff\",true,"
    "\"response:{\\\"channel_id\\\":\\\"9feee0a5-9027-4500-ad45-3fd9006f1abc\\\",\\\"created\\\":false}\"]");
  if (relay->buzz_dm_lose_ok) {
    soup_websocket_connection_close(connection, SOUP_WEBSOCKET_CLOSE_GOING_AWAY, "lost result");
  } else {
    g_autofree gchar *message = g_strdup_printf("response:{\"channel_id\":\"%s\",\"created\":%s}",
                                               id, created ? "true" : "false");
    json_auto_t *frame = json_pack("[ssbs]", "OK", nip29_event_id(event), TRUE,
                                   relay->buzz_dm_result ? relay->buzz_dm_result : message);
    gchar *json = json_dumps(frame, JSON_COMPACT);
    nip29_send(connection, json);
    free(json);
  }
  nostr_event_free(event);
}
