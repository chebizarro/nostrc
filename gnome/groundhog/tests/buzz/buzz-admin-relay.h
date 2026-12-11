/* Opt-in channel commands; the generic NIP-29 replacement rule stays intact. */
static void
buzz_admin_notice(Nip29Relay *relay, gint kind, const gchar *id, const gchar *actor)
{
  const gchar *type = g_object_get_data(G_OBJECT(relay->server), id);
  nip29_store(relay, nip29_relay_sign(relay, kind, nostr_tags_new(3,
    nostr_tag_new("h", id, NULL), nostr_tag_new("p", actor, NULL),
    nostr_tag_new("t", type ? type : "stream", NULL)), NULL));
}

static void
buzz_admin_answer(Nip29Relay *relay, SoupWebsocketConnection *connection, NostrEvent *event,
                  gboolean accepted, const gchar *message)
{
  g_ptr_array_add(relay->ok_messages, g_strdup_printf("%d %s %s", nostr_event_get_kind(event),
                                                      accepted ? "true" : "false", message));
  json_auto_t *frame = json_pack("[ssbs]", "OK", nip29_event_id(event), accepted, message);
  gchar *wire = json_dumps(frame, JSON_COMPACT);
  nip29_send(connection, wire);
  free(wire);
}

static void
buzz_community_answer(Nip29Relay *relay, SoupWebsocketConnection *connection, NostrEvent *event)
{
  gint kind = nostr_event_get_kind(event);
  gboolean self = g_strcmp0(nip29_tag_value(event, "p"), nostr_event_get_pubkey(event)) == 0;
  if (self && (kind == 9031 || kind == 9032)) {
    buzz_admin_answer(relay, connection, event, FALSE, kind == 9031 ?
      "invalid: cannot remove yourself" : "invalid: cannot change your own role");
    return;
  }
  if (kind == 9033) {
    const gchar *url = nip29_tag_value(event, "icon");
    g_free(relay->buzz_community_icon);
    relay->buzz_community_icon = *url ? g_strdup(url) : NULL;
  }
  /* Tests release the authoritative roster independently of the OK. */
  buzz_admin_answer(relay, connection, event, TRUE, "");
}

static gboolean
buzz_community_handle(Nip29Relay *relay, SoupWebsocketConnection *connection, NostrEvent *event)
{
  gint kind = nostr_event_get_kind(event);
  if (kind < 9030 || kind > 9033)
    return FALSE;
  g_assert_cmpstr(nostr_event_get_content(event), ==, "");
  g_assert_null(nip29_tag_value(event, "h"));
  g_assert_nonnull(nip29_tag_value(event, kind == 9033 ? "icon" : "p"));
  g_clear_pointer(&relay->buzz_community_event, nostr_event_free);
  relay->buzz_community_event = event;
  if (relay->buzz_community_hold_ok)
    g_set_object(&relay->buzz_community_connection, connection);
  else
    buzz_community_answer(relay, connection, event);
  return TRUE;
}

static void
buzz_admin_extra(Nip29TestGroup *group, const gchar *key, const gchar *value)
{
  for (guint i = 0; i < group->extra_tags->len; i++) {
    GStrv tag = g_ptr_array_index(group->extra_tags, i);
    if (g_str_equal(tag[0], key)) {
      g_ptr_array_remove_index(group->extra_tags, i);
      break;
    }
  }
  if (*value && !g_str_equal(value, "false")) {
    GStrv tag = g_new0(gchar *, 3);
    tag[0] = g_strdup(key);
    tag[1] = g_strdup(value);
    g_ptr_array_add(group->extra_tags, tag);
  }
}

static void
buzz_admin_delete_state(Nip29Relay *relay, const gchar *id, const gchar *actor)
{
  for (guint i = relay->events->len; i > 0; i--) {
    NostrEvent *snapshot = g_ptr_array_index(relay->events, i - 1);
    if (g_strcmp0(nip29_tag_value(snapshot, "d"), id) == 0)
      g_ptr_array_remove_index(relay->events, i - 1);
  }
  g_hash_table_remove(relay->groups, id);
  buzz_admin_notice(relay, 44101, id, actor);
}

static gboolean
buzz_admin_handle(Nip29Relay *relay, SoupWebsocketConnection *connection, NostrEvent *event)
{
  gint kind = nostr_event_get_kind(event);
  if (kind != 9000 && kind != 9001 && kind != 9002 && kind != 9007 && kind != 9008)
    return FALSE;
  const gchar *id = nip29_tag_value(event, "h");
  const gchar *actor = nostr_event_get_pubkey(event);
  g_assert_nonnull(id);
  g_assert_true(g_uuid_string_is_valid(id));
  if (relay->buzz_admin_refusal) {
    buzz_admin_answer(relay, connection, event, FALSE, relay->buzz_admin_refusal);
    nostr_event_free(event);
    return TRUE;
  }
  Nip29TestGroup *group = g_hash_table_lookup(relay->groups, id);
  if (kind == 9007) {
    g_assert_null(group);
    const gchar *name = nip29_tag_value(event, "name");
    if (g_strcmp0(name, "Duplicate") == 0) {
      buzz_admin_answer(relay, connection, event, FALSE,
                        "invalid: an open channel named \"Duplicate\" already exists");
      nostr_event_free(event);
      return TRUE;
    }
    group = nip29_add_group(relay, id, name);
    group->about = g_strdup(nip29_tag_value(event, "about"));
    g_object_set_data_full(G_OBJECT(relay->server), id,
      g_strdup(nip29_tag_value(event, "channel_type")), g_free);
    group->private_ = g_strcmp0(nip29_tag_value(event, "visibility"), "private") == 0;
    g_hash_table_add(group->members, g_strdup(actor));
    g_hash_table_replace(group->admins, g_strdup(actor), g_strdup("owner"));
  } else {
    g_assert_nonnull(group);
    g_assert_true(g_hash_table_contains(group->members, actor));
  }
  g_autofree gchar *report = NULL;
  if (kind == 9002) {
    const gchar *name = nip29_tag_value(event, "name"), *about = nip29_tag_value(event, "about");
    if (name) { g_free(group->name); group->name = g_strdup(name); }
    if (about) { g_free(group->about); group->about = g_strdup(about); }
    const gchar *visibility = nip29_tag_value(event, "visibility");
    if (visibility)
      group->private_ = g_str_equal(visibility, "private");
    const gchar *fields[] = { "archived", "topic", "purpose", "ttl", "unlisted", "admin_adds", "auto_join" };
    for (guint i = 0; i < G_N_ELEMENTS(fields); i++) {
      const gchar *value = nip29_tag_value(event, fields[i]);
      if (value)
        buzz_admin_extra(group, fields[i], value);
    }
  } else if (kind == 9000) {
    json_auto_t *object = json_object();
    json_t *added = json_array(), *already = json_array(), *rejected = json_array();
    json_object_set_new(object, "added", added);
    json_object_set_new(object, "already_member", already);
    json_object_set_new(object, "rejected", rejected);
    NostrTags *tags = nostr_event_get_tags(event);
    guint n = 0;
    for (gsize i = 0; i < nostr_tags_size(tags); i++) {
      const NostrTag *tag = nostr_tags_get(tags, i);
      if (g_strcmp0(nostr_tag_get_key(tag), "p") != 0)
        continue;
      const gchar *key = nostr_tag_get_value(tag);
      n++;
      if (g_hash_table_contains(group->members, key))
        json_array_append_new(already, json_string(key));
      else if (n == 2)
        json_array_append_new(rejected, json_pack("{s:s,s:[s]}", "reason", "fixture policy", "pubkeys", key));
      else {
        g_hash_table_add(group->members, g_strdup(key));
        json_array_append_new(added, json_string(key));
      }
    }
    if (n > 1) {
      if (!json_array_size(added)) json_object_del(object, "added");
      if (!json_array_size(already)) json_object_del(object, "already_member");
      if (!json_array_size(rejected)) json_object_del(object, "rejected");
      gchar *json = json_dumps(object, JSON_COMPACT);
      report = g_strdup_printf("members: %s", json);
      free(json);
    }
  } else if (kind == 9001) {
    const gchar *key = nip29_tag_value(event, "p");
    g_hash_table_remove(group->members, key);
    g_hash_table_remove(group->admins, key);
  }
  buzz_admin_answer(relay, connection, event, TRUE, report ? report : "");
  if (!relay->buzz_admin_hold_state) {
    if (kind == 9008) {
      buzz_admin_delete_state(relay, id, actor);
    } else {
      nip29_publish_state(relay, group);
      if (kind == 9007)
        buzz_admin_notice(relay, 44100, id, actor);
    }
  }
  nostr_event_free(event);
  return TRUE;
}
