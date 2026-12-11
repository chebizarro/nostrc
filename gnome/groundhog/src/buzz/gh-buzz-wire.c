#include "gh-buzz-wire.h"

#include <jansson.h>
#include <nostr-kinds.h>
#include <stdlib.h>
#include <string.h>

#define BODY_MAX (64 * 1024)
#define JSON_MAX (256 * 1024)

static gboolean
is_hex(const gchar *s)
{
  return s && strlen(s) == 64 && strspn(s, "0123456789abcdefABCDEF") == 64;
}

static void
copy_hex(gchar out[65], const gchar *s)
{
  for (gsize i = 0; i < 64; i++)
    out[i] = g_ascii_tolower(s[i]);
  out[64] = '\0';
}

static gboolean
is_uuid(const gchar *s)
{
  return s && g_uuid_string_is_valid(s) && !strpbrk(s, "ABCDEF");
}

static gboolean
kind_is(const NostrEvent *event, int kind)
{
  return event && nostr_event_get_kind(event) == kind;
}

static const gchar *
tag_at(const NostrTag *tag, gsize index)
{
  return tag && index < nostr_tag_size(tag) ? nostr_tag_get(tag, index) : NULL;
}

static const NostrTag *
single_tag(const NostrEvent *event, const gchar *key)
{
  const NostrTags *tags = nostr_event_get_tags(event);
  const NostrTag *found = NULL;
  for (gsize i = 0; tags && i < nostr_tags_size(tags); i++) {
    const NostrTag *tag = nostr_tags_get(tags, i);
    if (g_strcmp0(tag_at(tag, 0), key) != 0)
      continue;
    if (found)
      return NULL;
    found = tag;
  }
  return found;
}

static const NostrTag *
first_tag(const NostrEvent *event, const gchar *key)
{
  const NostrTags *tags = nostr_event_get_tags(event);
  for (gsize i = 0; tags && i < nostr_tags_size(tags); i++) {
    const NostrTag *tag = nostr_tags_get(tags, i);
    if (g_strcmp0(tag_at(tag, 0), key) == 0)
      return tag;
  }
  return NULL;
}

static const gchar *
single_value(const NostrEvent *event, const gchar *key)
{
  const NostrTag *tag = single_tag(event, key);
  return tag ? tag_at(tag, 1) : NULL;
}

static gchar *
auth_origin(const gchar *url)
{
  if (!url || strpbrk(url, "\\\r\n\t "))
    return NULL;
  const gchar *colon = strstr(url, "://");
  const gchar *suffix = colon ? strpbrk(colon + 3, "/?#") : NULL;
  if (!colon || (suffix && strspn(suffix, "/") != strlen(suffix)))
    return NULL;
  g_autoptr(GUri) uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
  if (!uri)
    return NULL;
  const gchar *scheme = g_uri_get_scheme(uri), *host = g_uri_get_host(uri);
  const gchar *path = g_uri_get_path(uri);
  if ((!g_str_equal(scheme, "ws") && !g_str_equal(scheme, "wss")) || !host || !*host ||
      g_uri_get_userinfo(uri) || g_uri_get_query(uri) || g_uri_get_fragment(uri) ||
      strspn(path, "/") != strlen(path))
    return NULL;
  g_autofree gchar *lower = g_ascii_strdown(host, -1);
  if (g_str_equal(lower, "localhost") || g_str_equal(lower, "::1"))
    host = "127.0.0.1";
  else
    host = lower;
  gint port = g_uri_get_port(uri);
  if (port == (g_str_equal(scheme, "ws") ? 80 : 443))
    port = -1;
  return g_uri_join(G_URI_FLAGS_NONE, scheme, NULL, host, port, "", NULL, NULL);
}

gboolean
gh_buzz_wire_auth_origin_matches(const gchar *connected, const gchar *tag)
{
  g_autofree gchar *a = auth_origin(connected);
  g_autofree gchar *b = auth_origin(tag);
  return a && b && g_str_equal(a, b);
}

GhBuzzAuthRefusal
gh_buzz_wire_auth_refusal(const gchar *reason)
{
  if (g_strcmp0(reason, "restricted: not a relay member") == 0)
    return GH_BUZZ_AUTH_NOT_MEMBER;
  if (g_strcmp0(reason, "auth-required: verification failed") == 0)
    return GH_BUZZ_AUTH_VERIFICATION_FAILED;
  if (g_strcmp0(reason, "restricted: authorization denied") == 0)
    return GH_BUZZ_AUTH_FEDERATED_DENIAL;
  return GH_BUZZ_AUTH_OTHER;
}

gboolean
gh_buzz_wire_channel(const NostrEvent *event, GhBuzzChannel *out)
{
  if (!kind_is(event, NOSTR_KIND_SIMPLE_GROUP_METADATA) || !out)
    return FALSE;
  const NostrTag *type_tag = first_tag(event, "t"); /* subsequent t tags are labels */
  const gchar *created = single_value(event, "created_at");
  GhBuzzChannel channel = {
    .id = single_value(event, "d"), .name = single_value(event, "name"),
    .type = type_tag ? tag_at(type_tag, 1) : NULL,
    .join_role = single_value(event, "join_role"), .creator = single_value(event, "P"),
    .is_public = first_tag(event, "public") != NULL,
    .is_private = first_tag(event, "private") != NULL,
    .restricted = first_tag(event, "restricted") != NULL,
    .closed = first_tag(event, "closed") != NULL,
    .hidden = first_tag(event, "hidden") != NULL,
    .unlisted = first_tag(event, "unlisted") != NULL,
    .admin_adds = first_tag(event, "admin_adds") != NULL,
    .auto_join = first_tag(event, "auto_join") != NULL,
    .archived = first_tag(event, "archived") != NULL,
  };
  const gchar *types[] = { "stream", "forum", "dm", "workflow", "system", NULL };
  if (!created || !g_ascii_string_to_signed(created, 10, 0, G_MAXINT64, &channel.created_at, NULL) ||
      !is_hex(channel.creator) || !is_uuid(channel.id) || !channel.name || !*channel.name || !channel.type ||
      !g_strv_contains(types, channel.type) || channel.is_public == channel.is_private ||
      (g_strcmp0(channel.join_role, "member") != 0 && g_strcmp0(channel.join_role, "guest") != 0))
    return FALSE;
  *out = channel;
  return TRUE;
}

GHashTable *
gh_buzz_wire_roster(const NostrEvent *event)
{
  if (!kind_is(event, GH_BUZZ_KIND_ROSTER))
    return NULL;
  const NostrTag *protected = single_tag(event, "-");
  if (!protected || tag_at(protected, 1) ||
      g_strcmp0(nostr_event_get_content(event), "") != 0)
    return NULL;
  GHashTable *roster = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  const NostrTags *tags = nostr_event_get_tags(event);
  for (gsize i = 0; i < nostr_tags_size(tags); i++) {
    const NostrTag *tag = nostr_tags_get(tags, i);
    const gchar *pk = tag_at(tag, 1);
    if (g_strcmp0(tag_at(tag, 0), "member") != 0 || !is_hex(pk))
      continue;
    g_autofree gchar *key = g_ascii_strdown(pk, -1);
    const gchar *role = tag_at(tag, 2);
    const gchar *known = g_strcmp0(role, "owner") == 0 ? "owner" :
                         g_strcmp0(role, "admin") == 0 ? "admin" : "member";
    const gchar *prior = g_hash_table_lookup(roster, key);
    /* Conflicting duplicates must never elevate the displayed role. */
    g_hash_table_replace(roster, g_steal_pointer(&key),
                         (gpointer)(prior && !g_str_equal(prior, known) ? "member" : known));
  }
  return roster;
}

GHashTable *
gh_buzz_wire_hidden_dms(const NostrEvent *event, const gchar *viewer)
{
  if (!kind_is(event, GH_BUZZ_KIND_DM_VISIBILITY) || !is_hex(viewer) ||
      g_strcmp0(single_value(event, "p"), viewer) != 0 ||
      g_strcmp0(single_value(event, "d"), viewer) != 0 ||
      g_strcmp0(nostr_event_get_content(event), "") != 0)
    return NULL;
  g_autoptr(GHashTable) hidden = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  const NostrTags *tags = nostr_event_get_tags(event);
  for (gsize i = 0; i < nostr_tags_size(tags); i++) {
    const NostrTag *tag = nostr_tags_get(tags, i);
    if (g_strcmp0(tag_at(tag, 0), "h") != 0)
      continue;
    const gchar *id = tag_at(tag, 1);
    if (!is_uuid(id) || tag_at(tag, 2))
      return NULL;
    g_hash_table_add(hidden, g_strdup(id));
  }
  return g_steal_pointer(&hidden);
}

static NostrEvent *
new_event(int kind, const gchar *content, NostrTags *tags)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, kind);
  nostr_event_set_content(event, content);
  nostr_event_set_tags(event, tags);
  return event;
}

static void
add_history(NostrTags *tags, GhBuzzDmHistory history)
{
  const gchar *values[] = { NULL, "include", "ask", "agents" };
  if (history != GH_BUZZ_DM_HISTORY_DEFAULT)
    nostr_tags_append(tags, nostr_tag_new("history", values[history], NULL));
}

NostrEvent *
gh_buzz_wire_dm_open(const gchar *const *peers, GhBuzzDmHistory history)
{
  if (!peers || (history != GH_BUZZ_DM_HISTORY_DEFAULT && history != GH_BUZZ_DM_HISTORY_INCLUDE))
    return NULL;
  gchar keys[8][65];
  gchar *sorted[8];
  gsize n = 0;
  for (; peers[n]; n++) {
    if (n == G_N_ELEMENTS(keys) || !is_hex(peers[n]))
      return NULL;
    copy_hex(keys[n], peers[n]);
    gsize j = n;
    while (j && strcmp(sorted[j - 1], keys[n]) > 0) {
      sorted[j] = sorted[j - 1];
      j--;
    }
    sorted[j] = keys[n];
  }
  if (!n)
    return NULL;
  for (gsize i = 1; i < n; i++) {
    if (g_str_equal(sorted[i - 1], sorted[i]))
      return NULL;
  }
  NostrTags *tags = nostr_tags_new(0);
  for (gsize i = 0; i < n; i++)
    nostr_tags_append(tags, nostr_tag_new("p", sorted[i], NULL));
  add_history(tags, history);
  return new_event(GH_BUZZ_KIND_DM_OPEN, "", tags);
}

NostrEvent *
gh_buzz_wire_dm_add(const gchar *channel, const gchar *peer, GhBuzzDmHistory history)
{
  if (!is_uuid(channel) || !is_hex(peer) || (guint)history > GH_BUZZ_DM_HISTORY_AGENTS)
    return NULL;
  g_autofree gchar *key = g_ascii_strdown(peer, -1);
  NostrTags *tags = nostr_tags_new(2, nostr_tag_new("h", channel, NULL),
                                    nostr_tag_new("p", key, NULL));
  add_history(tags, history);
  return new_event(GH_BUZZ_KIND_DM_ADD, "", tags);
}

NostrEvent *
gh_buzz_wire_channel_command(gint kind, const gchar *channel, NostrTags *tags)
{
  switch (kind) {
  case NOSTR_KIND_SIMPLE_GROUP_CREATE_GROUP:
  case NOSTR_KIND_SIMPLE_GROUP_EDIT_METADATA:
  case NOSTR_KIND_SIMPLE_GROUP_ADD_USER:
  case NOSTR_KIND_SIMPLE_GROUP_REMOVE_USER:
  case NOSTR_KIND_SIMPLE_GROUP_DELETE_GROUP:
    if (is_uuid(channel)) {
      nostr_tags_append(tags, nostr_tag_new("h", channel, NULL));
      return new_event(kind, "", tags);
    }
    break;
  default:
    break;
  }
  nostr_tags_free(tags);
  return NULL;
}

NostrEvent *
gh_buzz_wire_dm_hide(const gchar *channel)
{
  return is_uuid(channel) ? new_event(GH_BUZZ_KIND_DM_HIDE, "",
    nostr_tags_new(1, nostr_tag_new("h", channel, NULL))) : NULL;
}

static json_t *
load_object(const gchar *s, gsize limit)
{
  if (!s || strlen(s) > limit)
    return NULL;
  json_t *object = json_loads(s, JSON_REJECT_DUPLICATES, NULL);
  if (json_is_object(object))
    return object;
  json_decref(object);
  return NULL;
}

gchar *
gh_buzz_wire_dm_response(const gchar *message, gboolean *created)
{
  if (!message || !g_str_has_prefix(message, "response:"))
    return NULL;
  json_auto_t *object = load_object(message + strlen("response:"), 1024);
  const gchar *id = json_string_value(json_object_get(object, "channel_id"));
  const json_t *flag = json_object_get(object, "created");
  if (!is_uuid(id) || !json_is_boolean(flag))
    return NULL;
  if (created)
    *created = json_is_true(flag);
  return g_strdup(id);
}

gboolean
gh_buzz_wire_admin_ok(int kind, gboolean accepted, const gchar *message)
{
  return kind >= GH_BUZZ_KIND_RELAY_ADD && kind <= GH_BUZZ_KIND_RELAY_ICON &&
         accepted && g_strcmp0(message, "") == 0;
}

gboolean
gh_buzz_wire_thread(const NostrEvent *event, GhBuzzThread *out)
{
  if (!event || !out)
    return FALSE;
  GhBuzzThread result = { 0 };
  const NostrTags *tags = nostr_event_get_tags(event);
  for (gsize i = 0; tags && i < nostr_tags_size(tags); i++) {
    const NostrTag *tag = nostr_tags_get(tags, i);
    const gchar *key = tag_at(tag, 0), *value = tag_at(tag, 1);
    if (g_strcmp0(key, "broadcast") == 0 && g_strcmp0(value, "1") == 0)
      result.broadcast = TRUE;
    if (g_strcmp0(key, "e") != 0)
      continue;
    const gchar *marker = tag_at(tag, 3);
    if (!marker)
      continue;
    gchar *slot = g_ascii_strcasecmp(marker, "root") == 0 ? result.root :
                  g_ascii_strcasecmp(marker, "reply") == 0 ? result.parent : NULL;
    if (!slot)
      continue;
    if (!is_hex(value) || (*slot && g_ascii_strcasecmp(slot, value) != 0))
      return FALSE;
    copy_hex(slot, value);
  }
  if (!*result.root && *result.parent)
    strcpy(result.root, result.parent);
  if (*result.root && !*result.parent)
    return FALSE;
  *out = result;
  return TRUE;
}

static gboolean
append_thread_tags(NostrTags *tags, const gchar *root, const gchar *parent, gboolean broadcast)
{
  if ((root || parent) && (!is_hex(root) || !is_hex(parent)))
    return FALSE;
  if (root) {
    g_autofree gchar *r = g_ascii_strdown(root, -1);
    g_autofree gchar *p = g_ascii_strdown(parent, -1);
    if (!g_str_equal(r, p))
      nostr_tags_append(tags, nostr_tag_new("e", r, "", "root", NULL));
    nostr_tags_append(tags, nostr_tag_new("e", p, "", "reply", NULL));
  }
  if (broadcast)
    nostr_tags_append(tags, nostr_tag_new("broadcast", "1", NULL));
  return TRUE;
}

NostrTags *
gh_buzz_wire_thread_tags(const gchar *root, const gchar *parent, gboolean broadcast)
{
  NostrTags *tags = nostr_tags_new(0);
  if (append_thread_tags(tags, root, parent, broadcast))
    return tags;
  nostr_tags_free(tags);
  return NULL;
}

gboolean
gh_buzz_wire_edit(const NostrEvent *event, GhBuzzEdit *out)
{
  if (!kind_is(event, GH_BUZZ_KIND_EDIT) || !out)
    return FALSE;
  GhBuzzEdit result = { .channel = single_value(event, "h"), .body = nostr_event_get_content(event) };
  if (!is_uuid(result.channel) || !result.body || strlen(result.body) > BODY_MAX ||
      !g_utf8_validate(result.body, -1, NULL))
    return FALSE;
  const NostrTags *tags = nostr_event_get_tags(event);
  for (gsize i = 0; i < nostr_tags_size(tags); i++) {
    const NostrTag *tag = nostr_tags_get(tags, i);
    const gchar *key = tag_at(tag, 0), *value = tag_at(tag, 1);
    if (g_strcmp0(key, "e") == 0 && is_hex(value)) {
      copy_hex(result.target, value);
      *out = result;
      return TRUE;
    }
  }
  return FALSE;
}

NostrEvent *
gh_buzz_wire_build_edit(const gchar *channel, const gchar *target, const gchar *body,
                       const NostrTags *media)
{
  if (!is_uuid(channel) || !is_hex(target) || !body || strlen(body) > BODY_MAX ||
      !g_utf8_validate(body, -1, NULL))
    return NULL;
  g_autofree gchar *id = g_ascii_strdown(target, -1);
  NostrTags *tags = nostr_tags_new(2, nostr_tag_new("h", channel, NULL),
                                    nostr_tag_new("e", id, NULL));
  for (gsize i = 0; media && i < nostr_tags_size(media); i++) {
    const NostrTag *tag = nostr_tags_get(media, i);
    const gchar *key = tag_at(tag, 0);
    if (g_strcmp0(key, "imeta") == 0 || g_strcmp0(key, "emoji") == 0) {
      NostrTag *copy = nostr_tag_new(key, NULL);
      for (gsize j = 1; j < nostr_tag_size(tag); j++)
        nostr_tag_append(copy, tag_at(tag, j));
      nostr_tags_append(tags, copy);
    }
  }
  return new_event(GH_BUZZ_KIND_EDIT, body, tags);
}

gboolean
gh_buzz_wire_moderated_target(const NostrEvent *event, gchar target[65])
{
  if (!kind_is(event, GH_BUZZ_KIND_SYSTEM) || !is_uuid(single_value(event, "h")))
    return FALSE;
  json_auto_t *object = load_object(nostr_event_get_content(event), BODY_MAX);
  const gchar *type = json_string_value(json_object_get(object, "type"));
  const gchar *id = json_string_value(json_object_get(object, "target_event_id"));
  if (g_strcmp0(type, "message_deleted") != 0 || !is_hex(id))
    return FALSE;
  copy_hex(target, id);
  return TRUE;
}

gboolean
gh_buzz_wire_editable(const NostrEvent *event)
{
  if (kind_is(event, 9) || kind_is(event, GH_BUZZ_KIND_FORUM_POST) ||
      kind_is(event, GH_BUZZ_KIND_FORUM_COMMENT))
    return TRUE;
  if (!kind_is(event, GH_BUZZ_KIND_RICH))
    return FALSE;
  json_auto_t *object = load_object(nostr_event_get_content(event), JSON_MAX);
  return json_object_size(object) == 1 && json_is_string(json_object_get(object, "content"));
}

gchar *
gh_buzz_wire_rich_text(const NostrEvent *event)
{
  if (!kind_is(event, GH_BUZZ_KIND_RICH))
    return NULL;
  json_auto_t *object = load_object(nostr_event_get_content(event), JSON_MAX);
  return g_strdup(json_string_value(json_object_get(object, "content")));
}

gchar *
gh_buzz_wire_presence(const NostrEvent *event)
{
  if (!kind_is(event, GH_BUZZ_KIND_PRESENCE))
    return NULL;
  const NostrTags *tags = nostr_event_get_tags(event);
  for (gsize i = 0; tags && i < nostr_tags_size(tags); i++)
    if (g_strcmp0(tag_at(nostr_tags_get(tags, i), 0), "h") == 0)
      return NULL;
  const gchar *status = nostr_event_get_content(event);
  /* Buzz also consumes the legacy JSON form but fans out the unmodified
   * event. Decode it here so a legacy offline clears the same state. */
  json_auto_t *legacy = status && *status == '{' ? load_object(status, JSON_MAX) : NULL;
  const gchar *decoded = json_string_value(json_object_get(legacy, "status"));
  if (decoded)
    status = decoded;
  if (!status || !g_utf8_validate(status, -1, NULL))
    return NULL;
  /* The relay stores bare statuses capped at 128 bytes but broadcasts the
   * original signed content. Keep the same UTF-8 boundary for local use. */
  const gchar *end = NULL;
  if (strlen(status) > 128 && !g_utf8_validate(status, 128, &end))
    return g_strndup(status, end - status);
  return g_strndup(status, 128);
}

NostrEvent *
gh_buzz_wire_typing(const gchar *channel, const gchar *root, const gchar *parent)
{
  if (!is_uuid(channel))
    return NULL;
  NostrTags *tags = nostr_tags_new(1, nostr_tag_new("h", channel, NULL));
  if (append_thread_tags(tags, root, parent, FALSE))
    return new_event(GH_BUZZ_KIND_TYPING, "", tags);
  nostr_tags_free(tags);
  return NULL;
}

gboolean
gh_buzz_wire_vote(const NostrEvent *event, gchar target[65], gint *direction)
{
  if (!kind_is(event, GH_BUZZ_KIND_FORUM_VOTE) || !target || !direction ||
      !is_uuid(single_value(event, "h")))
    return FALSE;
  const gchar *id = single_value(event, "e"), *body = nostr_event_get_content(event);
  if (!is_hex(id) || (g_strcmp0(body, "+") != 0 && g_strcmp0(body, "-") != 0))
    return FALSE;
  copy_hex(target, id);
  *direction = *body == '+' ? 1 : -1;
  return TRUE;
}

NostrEvent *
gh_buzz_wire_workflow_trigger(const gchar *workflow)
{
  return is_uuid(workflow) ? new_event(GH_BUZZ_KIND_WORKFLOW_TRIGGER, "",
    nostr_tags_new(1, nostr_tag_new("d", workflow, NULL))) : NULL;
}

NostrEvent *
gh_buzz_wire_workflow_approval(const gchar *token_hash, gboolean approve, const gchar *note)
{
  if (!is_hex(token_hash) || (note && (!g_utf8_validate(note, -1, NULL) || strlen(note) > BODY_MAX)))
    return NULL;
  g_autofree gchar *hash = g_ascii_strdown(token_hash, -1);
  return new_event(approve ? GH_BUZZ_KIND_APPROVAL_GRANT : GH_BUZZ_KIND_APPROVAL_DENY,
                   note ? note : "", nostr_tags_new(1, nostr_tag_new("d", hash, NULL)));
}

void
gh_buzz_policy_clear(GhBuzzPolicy *policy)
{
  g_clear_pointer(&policy->terms, g_free);
  g_clear_pointer(&policy->privacy, g_free);
  g_clear_pointer(&policy->version, g_free);
  policy->age_required = FALSE;
}

gboolean
gh_buzz_wire_join_policy(const gchar *json, GhBuzzPolicy *out)
{
  json_auto_t *doc = load_object(json, JSON_MAX);
  if (!doc || !out)
    return FALSE;
  if (json_object_size(doc) == 0) {
    *out = (GhBuzzPolicy){ 0 };
    return TRUE;
  }
  json_t *policy = json_object_get(doc, "policy");
  const json_t *terms = json_object_get(policy, "terms_markdown");
  const json_t *privacy = json_object_get(policy, "privacy_markdown");
  const gchar *version = json_string_value(json_object_get(policy, "version"));
  const json_t *age = json_object_get(policy, "age_attestation_required");
  if (json_object_size(doc) != 1 || json_object_size(policy) != 4 ||
      !(json_is_string(terms) || json_is_null(terms)) ||
      !(json_is_string(privacy) || json_is_null(privacy)) ||
      !version || !*version || !json_is_boolean(age))
    return FALSE;
  *out = (GhBuzzPolicy){ g_strdup(json_string_value(terms)), g_strdup(json_string_value(privacy)),
                        g_strdup(version), json_is_true(age) };
  return TRUE;
}

static gchar *
dump_body(json_t *object)
{
  if (!object)
    return NULL;
  char *raw = json_dumps(object, JSON_COMPACT);
  json_decref(object);
  gchar *copy = raw && strlen(raw) <= JSON_MAX ? g_strdup(raw) : NULL;
  free(raw);
  return copy;
}

gchar *
gh_buzz_wire_mark_through(const GhBuzzReadIntent *intents, gsize count)
{
  if (!intents || !count || count > 100)
    return NULL;
  json_auto_t *rows = json_array();
  for (gsize i = 0; i < count; i++) {
    const GhBuzzReadIntent *intent = &intents[i];
    if (!is_uuid(intent->channel) || !is_hex(intent->message) ||
        (intent->root && !is_hex(intent->root)))
      return NULL;
    g_autofree gchar *message = g_ascii_strdown(intent->message, -1);
    g_autofree gchar *root = intent->root ? g_ascii_strdown(intent->root, -1) : NULL;
    json_auto_t *target = root ? json_pack("{s:s,s:s}", "channel_id", intent->channel, "root_id", root) :
                                 json_pack("{s:s}", "channel_id", intent->channel);
    if (!target || json_array_append_new(rows, json_pack("{s:s,s:O,s:s}",
        "type", "mark_through", "target", target, "message_id", message)) < 0)
      return NULL;
  }
  return dump_body(json_pack("{s:O}", "intents", rows));
}

gchar *
gh_buzz_wire_accept_policy(const gchar *code, const gchar *version, gboolean age_confirmed)
{
  if (!code || !*code || !version || !*version)
    return NULL;
  return dump_body(json_pack("{s:s,s:s,s:b}", "code", code, "policy_version", version,
                             "age_confirmed", age_confirmed));
}

gchar *
gh_buzz_wire_policy_receipt(const gchar *json)
{
  json_auto_t *doc = load_object(json, JSON_MAX);
  const gchar *receipt = json_string_value(json_object_get(doc, "receipt"));
  return receipt && *receipt ? g_strdup(receipt) : NULL;
}

gchar *
gh_buzz_wire_claim(const gchar *code, const gchar *receipt)
{
  if (!code || !*code || (receipt && !*receipt))
    return NULL;
  return dump_body(receipt ? json_pack("{s:s,s:s}", "code", code, "policy_receipt", receipt) :
                             json_pack("{s:s}", "code", code));
}

gboolean
gh_buzz_wire_claim_result(const gchar *json, gboolean *already_member)
{
  json_auto_t *doc = load_object(json, JSON_MAX);
  const gchar *status = json_string_value(json_object_get(doc, "status"));
  gboolean already = g_strcmp0(status, "already_member") == 0;
  if (!already && g_strcmp0(status, "joined") != 0)
    return FALSE;
  if (already_member)
    *already_member = already;
  return TRUE;
}

static const gchar *
field(const json_t *object, const gchar *key)
{
  return json_string_value(json_object_get(object, key));
}

static gboolean
uint_value(const json_t *value)
{
  return json_is_integer(value) && json_integer_value(value) >= 0;
}

static gboolean
nullable_uint(const json_t *object, const gchar *key)
{
  const json_t *value = json_object_get(object, key);
  return json_is_null(value) || uint_value(value);
}

static gboolean
nullable_id(const json_t *object, const gchar *key)
{
  const json_t *value = json_object_get(object, key);
  return json_is_null(value) || is_hex(json_string_value(value));
}

static gboolean
read_position(const json_t *row)
{
  return json_is_boolean(json_object_get(row, "unread")) &&
         uint_value(json_object_get(row, "mentions")) &&
         nullable_id(row, "latest_id") && nullable_id(row, "read_through_id");
}

static gboolean
sidebar_rows(const json_t *list)
{
  if (!json_is_array(list) || json_array_size(list) > 100)
    return FALSE;
  size_t i, j;
  json_t *row, *thread;
  json_array_foreach(list, i, row) {
    const json_t *threads = json_object_get(row, "threads");
    if (!is_uuid(field(row, "channel_id")) ||
        !read_position(row) || !json_is_array(threads) || json_array_size(threads) > 25)
      return FALSE;
    json_array_foreach(threads, j, thread) {
      if (!read_position(thread) ||
          !is_hex(field(thread, "root_id")) || !json_is_true(json_object_get(thread, "unread")))
        return FALSE;
    }
  }
  return TRUE;
}

static gboolean
read_outcomes(const json_t *doc)
{
  const json_t *list = json_object_get(doc, "outcomes");
  const json_t *channels = json_object_get(doc, "channels");
  if (!json_is_array(list) ||
      json_array_size(list) == 0 || json_array_size(list) > 100 ||
      (channels && !sidebar_rows(channels)))
    return FALSE;
  size_t i;
  json_t *row;
  json_array_foreach(list, i, row) {
    const gchar *status = field(row, "status");
    if (g_strcmp0(status, "unknown") == 0) {
      if (!json_is_true(json_object_get(row, "retryable")))
        return FALSE;
    } else if (!status ||
               (strcmp(status, "applied") && strcmp(status, "blocked") && strcmp(status, "invalid"))) {
      return FALSE;
    }
  }
  return TRUE;
}

static gboolean
read_capability(const json_t *doc)
{
  const json_t *kinds = json_object_get(doc, "eligible_kinds");
  json_int_t channels = json_integer_value(json_object_get(doc, "max_channels"));
  json_int_t intents = json_integer_value(json_object_get(doc, "max_intents"));
  if (json_object_size(doc) != 6 || json_integer_value(json_object_get(doc, "version")) != 1 ||
      g_strcmp0(field(doc, "base_path"), "/buzz/v1") != 0 ||
      json_integer_value(json_object_get(doc, "retention_seconds")) <= 0 ||
      channels < 1 || channels > 20 || intents < 1 || intents > 100 || json_array_size(kinds) != 4)
    return FALSE;
  for (size_t i = 0; i < 4; i++) {
    const json_t *kind = json_array_get(kinds, i);
    if (!uint_value(kind) || json_integer_value(kind) > 65535)
      return FALSE;
  }
  return TRUE;
}

static gboolean
invite_rows(const json_t *doc)
{
  const json_t *list = json_object_get(doc, "invites");
  const json_t *cursor = json_object_get(doc, "next_before");
  if (!json_is_array(list) || !(json_is_null(cursor) || json_is_string(cursor)))
    return FALSE;
  size_t i;
  json_t *row;
  json_array_foreach(list, i, row) {
    if (!is_uuid(field(row, "id")) || !is_hex(field(row, "created_by")) ||
        !json_is_integer(json_object_get(row, "created_at")) ||
        !nullable_uint(row, "expires_at") || !nullable_uint(row, "max_uses") ||
        !nullable_uint(row, "revoked_at") || !uint_value(json_object_get(row, "use_count")) ||
        !field(row, "status"))
      return FALSE;
  }
  return TRUE;
}

static gboolean
member_keys(const json_t *list, GHashTable *seen)
{
  if (!json_is_array(list) || !json_array_size(list))
    return FALSE;
  size_t i;
  json_t *key;
  json_array_foreach(list, i, key) {
    const gchar *hex = json_string_value(key);
    if (!is_hex(hex) || g_hash_table_size(seen) == 100 ||
        !g_hash_table_add(seen, g_ascii_strdown(hex, -1)))
      return FALSE;
  }
  return TRUE;
}

static gboolean
member_results(const json_t *doc)
{
  g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  const gchar *keys[] = { "added", "updated", "already_member" };
  guint recognized = 0;
  for (guint k = 0; k < G_N_ELEMENTS(keys); k++) {
    json_t *list = json_object_get(doc, keys[k]);
    if (list) {
      if (!member_keys(list, seen))
        return FALSE;
      recognized++;
    }
  }
  json_t *rejected = json_object_get(doc, "rejected");
  if (rejected) {
    if (!json_is_array(rejected) || !json_array_size(rejected))
      return FALSE;
    size_t i;
    json_t *group;
    json_array_foreach(rejected, i, group)
      if (!field(group, "reason") || !member_keys(json_object_get(group, "pubkeys"), seen))
        return FALSE;
    recognized++;
  }
  return recognized == json_object_size(doc) && g_hash_table_size(seen) != 0;
}

gboolean
gh_buzz_wire_json_shape(GhBuzzJsonShape shape, const gchar *wire)
{
  if (shape == GH_BUZZ_JSON_MEMBER_RESULTS) {
    if (!wire || !g_str_has_prefix(wire, "members: "))
      return FALSE;
    wire += strlen("members: ");
  }
  gsize limit = (shape == GH_BUZZ_JSON_SIDEBAR || shape == GH_BUZZ_JSON_READ_OUTCOMES)
    ? 1024 * 1024 : JSON_MAX;
  json_auto_t *doc = load_object(wire, limit);
  if (!doc)
    return FALSE;
  switch (shape) {
  case GH_BUZZ_JSON_API_ERROR:
    return json_object_size(doc) == 1 && field(doc, "error") && *field(doc, "error");
  case GH_BUZZ_JSON_INVITE_MINT:
    return is_uuid(field(doc, "invite_id")) && field(doc, "code") && field(doc, "url") &&
           nullable_uint(doc, "expires_at") && nullable_uint(doc, "max_uses") &&
           nullable_uint(doc, "uses_remaining");
  case GH_BUZZ_JSON_INVITE_LIST:
    return invite_rows(doc);
  case GH_BUZZ_JSON_INVITE_REVOKE:
    return is_uuid(field(doc, "id")) && uint_value(json_object_get(doc, "revoked_at"));
  case GH_BUZZ_JSON_MEMBER_RESULTS:
    return member_results(doc);
  case GH_BUZZ_JSON_READ_CAPABILITY:
    return read_capability(doc);
  case GH_BUZZ_JSON_SIDEBAR: {
    const json_t *cursor = json_object_get(doc, "next_cursor");
    return sidebar_rows(json_object_get(doc, "channels")) &&
           (json_is_null(cursor) || is_uuid(json_string_value(cursor)));
  }
  case GH_BUZZ_JSON_READ_OUTCOMES:
    return read_outcomes(doc);
  case GH_BUZZ_JSON_MEDIA:
    return field(doc, "url") && is_hex(field(doc, "sha256")) && field(doc, "type") &&
           uint_value(json_object_get(doc, "size")) && uint_value(json_object_get(doc, "uploaded"));
  case GH_BUZZ_JSON_EFFECTIVE_EDIT: {
    const json_t *edit = json_object_get(doc, "edit");
    return json_integer_value(json_object_get(doc, "effective_edit")) == 1 &&
           json_is_object(json_object_get(doc, "original")) &&
           (json_is_null(edit) || json_is_object(edit));
  }
  }
  return FALSE;
}
