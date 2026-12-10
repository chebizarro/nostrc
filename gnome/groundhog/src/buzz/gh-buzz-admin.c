#include "gh-buzz-admin.h"

#include <jansson.h>
#include <nostr-kinds.h>
#include <stdlib.h>
#include <string.h>

G_DEFINE_AUTOPTR_CLEANUP_FUNC(NostrEvent, nostr_event_free)

static const gchar *const fields[] = {
  "name", "about", "topic", "purpose", "visibility", "unlisted", "admin_adds",
  "join_role", "ttl", "auto_join", "archived"
};
G_STATIC_ASSERT(G_N_ELEMENTS(fields) == GH_BUZZ_ADMIN_N_FIELDS);

const gchar *
gh_buzz_admin_workspace_role(GhBuzzWorkspace *workspace)
{
  return gh_buzz_workspace_get_state(workspace) == GH_BUZZ_READY ?
    gh_buzz_workspace_get_member_role(workspace, gh_buzz_workspace_get_account(workspace)) : NULL;
}

static gboolean
is_role(const gchar *actual, const gchar *expected)
{
  return g_strcmp0(actual, expected) == 0;
}

static gboolean
privileged(const gchar *role)
{
  return is_role(role, "owner") || is_role(role, "admin");
}

static const gchar *
actor_role(GhBuzzWorkspace *workspace, GhNip29Room *room)
{
  g_autoptr(GhNip29Room) current = gh_buzz_workspace_dup_channel_room(workspace,
    gh_nip29_room_get_group_id(room));
  return current == room ? gh_nip29_room_get_buzz_role(room, gh_buzz_workspace_get_account(workspace)) : NULL;
}

static gboolean
decode(GhNip29Room *room, NostrEvent **event, GhBuzzChannel *channel)
{
  *event = gh_nip29_room_dup_buzz_snapshot(room, NOSTR_KIND_SIMPLE_GROUP_METADATA);
  return *event && gh_buzz_wire_channel(*event, channel);
}

gboolean
gh_buzz_admin_can_create(GhBuzzWorkspace *workspace)
{
  return gh_buzz_admin_workspace_role(workspace) != NULL;
}

gboolean
gh_buzz_admin_can_edit(GhBuzzWorkspace *workspace, GhNip29Room *room, GhBuzzAdminField field)
{
  const gchar *role = actor_role(workspace, room);
  if (field == GH_BUZZ_ADMIN_AUTO_JOIN) {
    g_autoptr(NostrEvent) event = NULL;
    GhBuzzChannel channel = {0};
    return role && privileged(gh_buzz_admin_workspace_role(workspace)) &&
      decode(room, &event, &channel) && is_role(channel.type, "stream") &&
      channel.is_public && !channel.archived && !channel.admin_adds;
  }
  if (field == GH_BUZZ_ADMIN_TOPIC || field == GH_BUZZ_ADMIN_PURPOSE)
    return role && !is_role(role, "guest") && !gh_nip29_room_get_buzz_read_only(room);
  if (field == GH_BUZZ_ADMIN_UNLISTED &&
      !gh_buzz_workspace_supports_extension(workspace, "buzz-unlisted-channels"))
    return FALSE;
  if (field == GH_BUZZ_ADMIN_ADMIN_ADDS &&
      !gh_buzz_workspace_supports_extension(workspace, "buzz-admin-adds"))
    return FALSE;
  return privileged(role);
}

gboolean
gh_buzz_admin_can_delete(GhBuzzWorkspace *workspace, GhNip29Room *room)
{
  return is_role(actor_role(workspace, room), "owner");
}

gboolean
gh_buzz_admin_can_add(GhBuzzWorkspace *workspace, GhNip29Room *room)
{
  const gchar *role = actor_role(workspace, room);
  g_autoptr(NostrEvent) event = NULL;
  GhBuzzChannel channel = {0};
  return role && decode(room, &event, &channel) && !channel.archived &&
    (privileged(role) || (!channel.admin_adds && (is_role(role, "member") || is_role(role, "bot"))));
}

gboolean
gh_buzz_admin_can_remove(GhBuzzWorkspace *workspace, GhNip29Room *room, const gchar *pubkey)
{
  const gchar *role = actor_role(workspace, room);
  const gchar *target = pubkey ? gh_nip29_room_get_buzz_role(room, pubkey) : NULL;
  return privileged(role) && !gh_nip29_room_get_buzz_read_only(room) && target &&
    !is_role(pubkey, gh_buzz_workspace_get_account(workspace)) &&
    (is_role(role, "owner") || !is_role(target, "owner"));
}

gchar *
gh_buzz_admin_dup_field(GhNip29Room *room, GhBuzzAdminField field)
{
  g_autoptr(NostrEvent) event = NULL;
  GhBuzzChannel channel = {0};
  if (field >= GH_BUZZ_ADMIN_N_FIELDS || !decode(room, &event, &channel))
    return NULL;
  switch (field) {
  case GH_BUZZ_ADMIN_VISIBILITY: return g_strdup(channel.is_private ? "private" : "open");
  case GH_BUZZ_ADMIN_UNLISTED: return g_strdup(channel.unlisted ? "true" : "false");
  case GH_BUZZ_ADMIN_ADMIN_ADDS: return g_strdup(channel.admin_adds ? "true" : "false");
  case GH_BUZZ_ADMIN_AUTO_JOIN: return g_strdup(channel.auto_join ? "true" : "false");
  case GH_BUZZ_ADMIN_ARCHIVED: return g_strdup(channel.archived ? "true" : "false");
  case GH_BUZZ_ADMIN_JOIN_ROLE: return g_strdup(channel.join_role ? channel.join_role : "member");
  default: break;
  }
  const NostrTags *tags = nostr_event_get_tags(event);
  for (gsize i = 0; tags && i < nostr_tags_size(tags); i++) {
    const NostrTag *tag = nostr_tags_get(tags, i);
    if (nostr_tag_size(tag) >= 2 && is_role(nostr_tag_get(tag, 0), fields[field]))
      return g_strdup(nostr_tag_get(tag, 1));
  }
  return g_strdup("");
}

static gboolean
valid_field(GhBuzzAdminField field, const gchar *value)
{
  if (!value || !g_utf8_validate(value, -1, NULL))
    return FALSE;
  switch (field) {
  case GH_BUZZ_ADMIN_NAME: {
    g_autofree gchar *name = g_strdup(value);
    return *g_strstrip(name) != '\0';
  }
  case GH_BUZZ_ADMIN_VISIBILITY: return is_role(value, "open") || is_role(value, "private");
  case GH_BUZZ_ADMIN_JOIN_ROLE: return is_role(value, "member") || is_role(value, "guest");
  case GH_BUZZ_ADMIN_UNLISTED: case GH_BUZZ_ADMIN_ADMIN_ADDS:
  case GH_BUZZ_ADMIN_ARCHIVED: case GH_BUZZ_ADMIN_AUTO_JOIN:
    return is_role(value, "true") || is_role(value, "false");
  case GH_BUZZ_ADMIN_TTL:
    return !*value || g_ascii_string_to_signed(value, 10, 1, G_MAXINT32, NULL, NULL);
  default: return TRUE;
  }
}

static GhNip29Op *
fail(GError **error, GIOErrorEnum code, const gchar *detail)
{
  g_set_error_literal(error, G_IO_ERROR, code, detail);
  return NULL;
}

static GhNip29Op *
send(GhBuzzWorkspace *workspace, const gchar *id, gint kind, NostrTags *tags, GError **error)
{
  g_autoptr(NostrEvent) event = gh_buzz_wire_channel_command(kind, id, tags);
  return event ? gh_buzz_workspace_enqueue_admin(workspace, id, event, error) :
    fail(error, G_IO_ERROR_INVALID_ARGUMENT, "Invalid channel command");
}

GhNip29Op *
gh_buzz_admin_create(GhBuzzWorkspace *workspace, const gchar *name, const gchar *about,
                    const gchar *type, gboolean private_channel, gboolean unlisted,
                    gboolean admin_adds, gchar **id, GError **error)
{
  *id = NULL;
  if (!gh_buzz_admin_can_create(workspace) ||
      (unlisted && !gh_buzz_workspace_supports_extension(workspace, "buzz-unlisted-channels")) ||
      (admin_adds && !gh_buzz_workspace_supports_extension(workspace, "buzz-admin-adds")))
    return fail(error, G_IO_ERROR_PERMISSION_DENIED, "Channel creation is not available");
  if (!valid_field(GH_BUZZ_ADMIN_NAME, name) || (about && !valid_field(GH_BUZZ_ADMIN_ABOUT, about)) ||
      (!is_role(type, "stream") && !is_role(type, "forum")))
    return fail(error, G_IO_ERROR_INVALID_ARGUMENT, "Invalid channel name or type");
  g_autofree gchar *uuid = g_uuid_string_random();
  NostrTags *tags = nostr_tags_new(3, nostr_tag_new("name", name, NULL),
    nostr_tag_new("visibility", private_channel ? "private" : "open", NULL),
    nostr_tag_new("channel_type", type, NULL));
  if (about && *about)
    nostr_tags_append(tags, nostr_tag_new("about", about, NULL));
  if (unlisted)
    nostr_tags_append(tags, nostr_tag_new("unlisted", "true", NULL));
  if (admin_adds)
    nostr_tags_append(tags, nostr_tag_new("admin_adds", "true", NULL));
  GhNip29Op *op = send(workspace, uuid, NOSTR_KIND_SIMPLE_GROUP_CREATE_GROUP, tags, error);
  if (op)
    *id = g_steal_pointer(&uuid);
  return op;
}

GhNip29Op *
gh_buzz_admin_patch(GhBuzzWorkspace *workspace, GhNip29Room *room,
                   const GhBuzzChannelPatch *patch, GError **error)
{
  NostrTags *tags = nostr_tags_new(0);
  for (guint i = 0; i < GH_BUZZ_ADMIN_N_FIELDS; i++) {
    const gchar *value = patch->value[i];
    if (!value)
      continue;
    g_autofree gchar *before = gh_buzz_admin_dup_field(room, i);
    if (is_role(before, value))
      continue;
    if (!valid_field(i, value)) {
      nostr_tags_free(tags);
      return fail(error, G_IO_ERROR_INVALID_ARGUMENT, "Invalid channel setting");
    }
    if (!gh_buzz_admin_can_edit(workspace, room, i)) {
      nostr_tags_free(tags);
      return fail(error, G_IO_ERROR_PERMISSION_DENIED, "Channel settings access changed");
    }
    nostr_tags_append(tags, nostr_tag_new(fields[i], value, NULL));
  }
  if (!nostr_tags_size(tags)) {
    nostr_tags_free(tags);
    return fail(error, G_IO_ERROR_INVALID_ARGUMENT, "No channel settings changed");
  }
  return send(workspace, gh_nip29_room_get_group_id(room), NOSTR_KIND_SIMPLE_GROUP_EDIT_METADATA,
              tags, error);
}

GhNip29Op *
gh_buzz_admin_delete(GhBuzzWorkspace *workspace, GhNip29Room *room, GError **error)
{
  if (!gh_buzz_admin_can_delete(workspace, room))
    return fail(error, G_IO_ERROR_PERMISSION_DENIED, "Only a channel owner can delete it");
  return send(workspace, gh_nip29_room_get_group_id(room), NOSTR_KIND_SIMPLE_GROUP_DELETE_GROUP,
              nostr_tags_new(0), error);
}

GhNip29Op *
gh_buzz_admin_add(GhBuzzWorkspace *workspace, GhNip29Room *room, const gchar *const *people,
                 const gchar *role, GError **error)
{
  const gchar *actor = actor_role(workspace, room);
  if (!gh_buzz_admin_can_add(workspace, room) ||
      (role && !is_role(role, "member") && !is_role(role, "guest") &&
       !(privileged(actor) && is_role(role, "admin")) &&
       !(is_role(actor, "owner") && is_role(role, "owner"))))
    return fail(error, G_IO_ERROR_PERMISSION_DENIED, "Channel member management access changed");
  NostrTags *tags = nostr_tags_new(0);
  g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
  for (guint i = 0; people && people[i]; i++) {
    if (i >= 100 || !gh_buzz_workspace_get_member_role(workspace, people[i]) ||
        is_role(people[i], gh_buzz_workspace_get_account(workspace)) ||
        !g_hash_table_add(seen, (gpointer)people[i])) {
      nostr_tags_free(tags);
      return fail(error, G_IO_ERROR_INVALID_ARGUMENT, "Invalid Workspace participants");
    }
    nostr_tags_append(tags, nostr_tag_new("p", people[i], role, NULL));
  }
  if (!nostr_tags_size(tags)) {
    nostr_tags_free(tags);
    return fail(error, G_IO_ERROR_INVALID_ARGUMENT, "Select at least one person");
  }
  return send(workspace, gh_nip29_room_get_group_id(room), NOSTR_KIND_SIMPLE_GROUP_ADD_USER,
              tags, error);
}

GhNip29Op *
gh_buzz_admin_remove(GhBuzzWorkspace *workspace, GhNip29Room *room, const gchar *pubkey,
                    GError **error)
{
  if (!gh_buzz_admin_can_remove(workspace, room, pubkey))
    return fail(error, G_IO_ERROR_PERMISSION_DENIED, "Channel member management access changed");
  return send(workspace, gh_nip29_room_get_group_id(room), NOSTR_KIND_SIMPLE_GROUP_REMOVE_USER,
              nostr_tags_new(1, nostr_tag_new("p", pubkey, NULL)), error);
}

gboolean
gh_buzz_admin_member_results(const gchar *message, GhBuzzPersonResult report, gpointer data)
{
  if (message && g_str_has_prefix(message, "invalid: "))
    message += strlen("invalid: ");
  if (!gh_buzz_wire_json_shape(GH_BUZZ_JSON_MEMBER_RESULTS, message))
    return FALSE;
  json_auto_t *value = json_loads(message + strlen("members: "), JSON_REJECT_DUPLICATES, NULL);
  if (!value)
    return FALSE;
  const gchar *const names[] = { "added", "updated", "already_member" };
  size_t i, j;
  json_t *person, *group;
  for (guint n = 0; n < G_N_ELEMENTS(names); n++)
    json_array_foreach(json_object_get(value, names[n]), i, person)
      report(json_string_value(person), (GhBuzzPersonOutcome)n, NULL, data);
  json_array_foreach(json_object_get(value, "rejected"), i, group)
    json_array_foreach(json_object_get(group, "pubkeys"), j, person)
      report(json_string_value(person), GH_BUZZ_PERSON_REJECTED,
             json_string_value(json_object_get(group, "reason")), data);
  return TRUE;
}

gboolean
gh_buzz_admin_patch_matches(GhNip29Room *room, GhNip29Op *op)
{
  const gchar *wire = gh_nip29_op_get_signed_json(op);
  g_autoptr(NostrEvent) event = nostr_event_new();
  if (gh_nip29_op_get_kind(op) != NOSTR_KIND_SIMPLE_GROUP_EDIT_METADATA || !wire ||
      nostr_event_deserialize_signed(event, wire, NULL) != NOSTR_EVENT_VALIDATION_OK)
    return FALSE;
  const NostrTags *tags = nostr_event_get_tags(event);
  for (gsize i = 0; tags && i < nostr_tags_size(tags); i++) {
    const NostrTag *tag = nostr_tags_get(tags, i);
    const gchar *key = nostr_tag_get_key(tag);
    if (is_role(key, "h"))
      continue;
    guint field = 0;
    while (field < G_N_ELEMENTS(fields) && !is_role(fields[field], key))
      field++;
    g_autofree gchar *observed = gh_buzz_admin_dup_field(room, field);
    if (!observed || !is_role(observed, nostr_tag_get_value(tag)))
      return FALSE;
  }
  return TRUE;
}

gboolean
gh_buzz_admin_allows_command(GhBuzzWorkspace *workspace, GhNip29Room *room, const gchar *wire)
{
  /* The account, UUID and event ID are separately checked by the outbox. */
  g_autoptr(NostrEvent) event = nostr_event_new();
  if (!wire || nostr_event_deserialize_unsigned(event, wire, NULL) != NOSTR_EVENT_VALIDATION_OK)
    return FALSE;
  gint kind = nostr_event_get_kind(event);
  if (kind == NOSTR_KIND_SIMPLE_GROUP_CREATE_GROUP &&
      (!gh_buzz_admin_can_create(workspace) || !g_uuid_string_is_valid(gh_nip29_room_get_group_id(room))))
    return FALSE;
  if (kind == NOSTR_KIND_SIMPLE_GROUP_DELETE_GROUP)
    return gh_buzz_admin_can_delete(workspace, room);
  if (kind == NOSTR_KIND_SIMPLE_GROUP_ADD_USER && !gh_buzz_admin_can_add(workspace, room))
    return FALSE;
  const NostrTags *tags = nostr_event_get_tags(event);
  gboolean create_name = FALSE, create_type = FALSE, create_visibility = FALSE;
  for (gsize i = 0; tags && i < nostr_tags_size(tags); i++) {
    const NostrTag *tag = nostr_tags_get(tags, i);
    const gchar *key = nostr_tag_get_key(tag), *value = nostr_tag_get_value(tag);
    if (is_role(key, "h"))
      continue;
    if (!value)
      return FALSE;
    switch (kind) {
    case NOSTR_KIND_SIMPLE_GROUP_CREATE_GROUP:
      if (is_role(key, "name"))
        create_name = valid_field(GH_BUZZ_ADMIN_NAME, value);
      else if (is_role(key, "channel_type"))
        create_type = is_role(value, "stream") || is_role(value, "forum");
      else if (is_role(key, "visibility"))
        create_visibility = valid_field(GH_BUZZ_ADMIN_VISIBILITY, value);
      if ((is_role(key, "unlisted") && !gh_buzz_workspace_supports_extension(workspace, "buzz-unlisted-channels")) ||
          (is_role(key, "admin_adds") && !gh_buzz_workspace_supports_extension(workspace, "buzz-admin-adds")))
        return FALSE;
      break;
    case NOSTR_KIND_SIMPLE_GROUP_EDIT_METADATA: {
      guint field = 0;
      while (field < G_N_ELEMENTS(fields) && !is_role(fields[field], key))
        field++;
      if (field == G_N_ELEMENTS(fields) || !valid_field(field, value) ||
          !gh_buzz_admin_can_edit(workspace, room, field))
        return FALSE;
      break;
    }
    case NOSTR_KIND_SIMPLE_GROUP_ADD_USER: {
      const gchar *role = nostr_tag_size(tag) >= 3 ? nostr_tag_get(tag, 2) : NULL;
      if (!is_role(key, "p") || !gh_buzz_workspace_get_member_role(workspace, value) ||
          (is_role(role, "owner") && !gh_buzz_admin_can_delete(workspace, room)) ||
          (is_role(role, "admin") && !privileged(actor_role(workspace, room))))
        return FALSE;
      break;
    }
    case NOSTR_KIND_SIMPLE_GROUP_REMOVE_USER: {
      const gchar *role = actor_role(workspace, room), *target = gh_nip29_room_get_buzz_role(room, value);
      /* The target may disappear before the correlated OK reaches us. The
       * signed removal may still settle if the actor remains authorized. */
      if (!is_role(key, "p") || !privileged(role) || gh_nip29_room_get_buzz_read_only(room) ||
          (!is_role(role, "owner") && is_role(target, "owner")))
        return FALSE;
      break;
    }
    default:
      return FALSE;
    }
  }
  return kind != NOSTR_KIND_SIMPLE_GROUP_CREATE_GROUP || (create_name && create_type && create_visibility);
}

gboolean
gh_buzz_admin_duplicate_name(const gchar *message)
{
  return message && g_str_has_prefix(message, "invalid: an open channel named ") &&
    g_str_has_suffix(message, " already exists");
}
