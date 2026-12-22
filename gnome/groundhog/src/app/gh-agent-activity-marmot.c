#include "gh-agent-activity-marmot.h"
#include "gh-agent-event.h"

#include <json-glib/json-glib.h>
#include <nostr-event.h>
#include <nostr-tag.h>
#include <string.h>

static const gchar *
string_value(JsonNode *node)
{
  if (!node || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
    return NULL;
  const gchar *s = json_node_get_string(node);
  return s && g_utf8_validate(s, -1, NULL) ? s : NULL;
}

static gboolean
hex_id(const gchar *s)
{
  return s && strlen(s) == 64 && strspn(s, "0123456789abcdef") == 64;
}

static gint
choice(const gchar *value, const gchar *const *choices)
{
  for (gint i = 0; choices[i]; i++)
    if (!g_strcmp0(choices[i], value))
      return i;
  return -1;
}

/* Marmot permits extra elements on ordinary tags and treats a named tag
 * without a second element as present with an empty value. */
static const gchar *
single(NostrTags *tags, const gchar *key, gboolean *valid)
{
  const gchar *value = NULL;
  for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    if (!g_strcmp0(nostr_tag_get_key(tag), key)) {
      if (value)
        *valid = FALSE;
      value = nostr_tag_get_value(tag);
      if (!value)
        value = "";
      if (!g_utf8_validate(value, -1, NULL))
        *valid = FALSE;
    }
  }
  return value;
}

static gboolean
optional_text(JsonObject *body, const gchar *key, gchar **out)
{
  JsonNode *node = json_object_get_member(body, key);
  if (!node || JSON_NODE_HOLDS_NULL(node))
    return TRUE;
  const gchar *text = string_value(node);
  if (!text)
    return FALSE;
  *out = g_strdup(text);
  return TRUE;
}

static gboolean
read_duration(JsonObject *body, GhAgentActivityOptionalInt *duration)
{
  JsonNode *node = json_object_get_member(body, "duration_ms");
  if (!node || JSON_NODE_HOLDS_NULL(node))
    return TRUE;
  if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_INT64 ||
      json_node_get_int(node) < 0)
    return FALSE;
  *duration = (GhAgentActivityOptionalInt){ TRUE, json_node_get_int(node) };
  return TRUE;
}

static GhAgentActivityType
read_body(const gchar *type, JsonNode *node, GhAgentActivityFields *out)
{
  if (!node || !JSON_NODE_HOLDS_OBJECT(node))
    return GH_AGENT_ACTIVITY_GENERIC;
  JsonObject *body = json_node_get_object(node);
  if (!strcmp(type, "turn")) {
    static const gchar *const starters[] = { "user", "agent", "control", NULL };
    const gchar *starter = string_value(json_object_get_member(body, "started_by"));
    if (choice(starter, starters) >= 0 && read_duration(body, &out->duration_ms)) {
      out->started_by = g_strdup(starter);
      return GH_AGENT_ACTIVITY_TURN;
    }
  } else if (!strcmp(type, "tool")) {
    static const gchar *const kinds[] = {
      "command", "edit", "read", "search", "fetch", "mcp", "subagent", "other", NULL,
    };
    const gchar *kind = string_value(json_object_get_member(body, "kind"));
    const gchar *name = string_value(json_object_get_member(body, "name"));
    if (choice(kind, kinds) >= 0 && name &&
        optional_text(body, "command", &out->command) && optional_text(body, "path", &out->path) &&
        optional_text(body, "query", &out->query) && read_duration(body, &out->duration_ms)) {
      out->tool_kind = g_strdup(kind);
      out->tool_name = g_strdup(name);
      return GH_AGENT_ACTIVITY_TOOL;
    }
  } else if (!strcmp(type, "plan") && optional_text(body, "text", &out->note)) {
    JsonNode *entries = json_object_get_member(body, "entries");
    if (!entries)
      return GH_AGENT_ACTIVITY_PLAN;
    if (!JSON_NODE_HOLDS_ARRAY(entries))
      return GH_AGENT_ACTIVITY_GENERIC;
    static const gchar *const states[] = { "pending", "running", "done", NULL };
    JsonArray *array = json_node_get_array(entries);
    out->entries = g_ptr_array_new_with_free_func((GDestroyNotify)gh_agent_activity_step_free);
    for (guint i = 0; i < json_array_get_length(array); i++) {
      JsonNode *entry = json_array_get_element(array, i);
      if (!JSON_NODE_HOLDS_OBJECT(entry))
        return GH_AGENT_ACTIVITY_GENERIC;
      JsonObject *step = json_node_get_object(entry);
      const gchar *text = string_value(json_object_get_member(step, "text"));
      gint state = choice(string_value(json_object_get_member(step, "state")), states);
      if (!text || state < 0)
        return GH_AGENT_ACTIVITY_GENERIC;
      GhAgentActivityStep *copy = g_new0(GhAgentActivityStep, 1);
      copy->text = g_strdup(text);
      copy->state = state;
      g_ptr_array_add(out->entries, copy);
    }
    return GH_AGENT_ACTIVITY_PLAN;
  }
  return GH_AGENT_ACTIVITY_GENERIC;
}

static GhAgentActivityEvent *
decode(GhMessage *message, NostrTags *tags, guint64 epoch)
{
  static const gchar *const states[] = { "running", "waiting", "done", "failed", "declined", "cancelled", NULL };
  gboolean valid = TRUE;
  const gchar *v = single(tags, "v", &valid);
  const gchar *seq = single(tags, "seq", &valid);
  gint state = choice(single(tags, "state", &valid), states);
  const gchar *title = single(tags, "title", &valid);
  const gchar *harness = single(tags, "harness", &valid);
  const gchar *item_id = single(tags, "item_id", &valid);
  const gchar *session = single(tags, "session", &valid);
  const gchar *turn = single(tags, "turn", &valid);
  const gchar *started_by = single(tags, "started_by", &valid);
  const gchar *fields = single(tags, "fields", &valid);
  gint kind = gh_message_get_kind(message);
  const gchar *target = kind == 1009 ? single(tags, "e", &valid) : gh_message_get_rumor_id(message);
  const gchar *content = gh_message_get_content(message);
  gint64 version, wire_seq;
  if (!valid || !title || !harness || !*harness || !item_id || !*item_id || state < 0 ||
      !hex_id(target) || (started_by && !hex_id(started_by)) || !fields ||
      !g_utf8_validate(content, -1, NULL) || epoch > G_MAXINT64 ||
      !gh_agent_activity_decimal(v, &version) || version < 1 ||
      !gh_agent_activity_decimal(seq, &wire_seq) || wire_seq < 1)
    return NULL;
  gboolean shortened = FALSE;
  for (size_t i = 0; i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    const gchar *key = nostr_tag_get_key(tag);
    if (!g_strcmp0(key, "settles") && !hex_id(nostr_tag_get_value(tag)))
      return NULL;
    gint64 count;
    if (!g_strcmp0(key, "cut") && nostr_tag_size(tag) >= 3 &&
        gh_agent_activity_decimal(nostr_tag_get(tag, 2), &count))
      shortened = TRUE;
  }
  g_autoptr(JsonParser) parser = json_parser_new();
  if (!json_parser_load_from_data(parser, fields, -1, NULL))
    return NULL;
  JsonNode *root = json_parser_get_root(parser);
  if (!root || !JSON_NODE_HOLDS_OBJECT(root))
    return NULL;
  JsonObject *object = json_node_get_object(root);
  const gchar *type = string_value(json_object_get_member(object, "type"));
  if (!type || !*type || !strcmp(type, "reasoning"))
    return NULL;

  GhAgentActivityEvent *event = g_new0(GhAgentActivityEvent, 1);
  event->backend = GH_AGENT_ACTIVITY_MLS;
  event->event_id = g_strdup(gh_message_get_rumor_id(message));
  event->root_id = g_strdup(target);
  event->raw_json = g_strdup(gh_message_get_rumor_json(message));
  event->author = g_strdup(gh_message_get_sender(message));
  event->room_key = g_strdup(gh_message_get_group_id(message));
  event->kind = kind;
  event->type = read_body(type, json_object_get_member(object, "body"), &event->fields);
  event->wire_type = g_strdup(type);
  event->state = state;
  event->title = g_strdup(title);
  event->harness = g_strdup(harness);
  event->item_id = g_strdup(item_id);
  event->session_id = g_strdup(session);
  event->turn_id = g_strdup(turn ? turn : ""); /* ledger's required column */
  event->content = g_strdup(content);
  event->version = version;
  event->wire_seq = wire_seq;
  event->created_at = gh_message_get_created_at(message);
  event->peer_shortened = shortened;
  gint64 expiration = gh_message_get_expires_at(message);
  event->expires_at = (GhAgentActivityOptionalInt){ expiration > 0, expiration };
  event->mls_epoch = (GhAgentActivityOptionalInt){ TRUE, (gint64)epoch };
  return event;
}

GhMarmotActivityRoute
gh_agent_activity_marmot_decode(GhMessage *message, guint64 epoch, GhAgentActivityEvent **out)
{
  if (out)
    *out = NULL;
  gint kind = gh_message_get_kind(message);
  if (kind == GH_AGENT_STREAM_START_KIND)
    return GH_MARMOT_ACTIVITY_IGNORE;
  if (kind != GH_AGENT_ACTIVITY_KIND && kind != GH_AGENT_OPERATION_KIND && kind != 1009)
    return GH_MARMOT_ACTIVITY_OTHER;

  NostrEvent *inner = nostr_event_new();
  GhMarmotActivityRoute route = GH_MARMOT_ACTIVITY_IGNORE;
  if (inner && nostr_event_deserialize_unsigned(inner, gh_message_get_rumor_json(message), NULL) ==
               NOSTR_EVENT_VALIDATION_OK) {
    NostrTags *tags = (NostrTags *)nostr_event_get_tags(inner);
    gboolean valid = TRUE;
    gboolean claimed = single(tags, "fields", &valid) || single(tags, "v", &valid) ||
                       single(tags, "item_id", &valid);
    if (!claimed && kind != 1009)
      route = GH_MARMOT_ACTIVITY_LEGACY;
    else if (claimed && kind != GH_AGENT_OPERATION_KIND) {
      if (out)
        *out = decode(message, tags, epoch);
      if (!out || *out)
        route = GH_MARMOT_ACTIVITY_LEDGER;
    }
  }
  if (inner)
    nostr_event_free(inner);
  return route;
}

static gboolean
eligible(const GhAgentActivityItem *item, const GhAgentActivityEvent *event, gint64 now)
{
  return event->backend == GH_AGENT_ACTIVITY_MLS &&
    !g_strcmp0(event->room_key, gh_agent_activity_item_get_room_key(item)) &&
    !g_strcmp0(event->author, gh_agent_activity_item_get_author(item)) &&
    !g_strcmp0(event->root_id, gh_agent_activity_item_get_root_id(item)) &&
    (!event->expires_at.present || event->expires_at.value > now);
}

GhAgentActivityPresentation *
gh_agent_activity_marmot_reduce(const GhAgentActivityItem *item, GPtrArray *events, gint64 now)
{
  const GhAgentActivityEvent *root = NULL;
  for (guint i = 0; i < events->len; i++) {
    const GhAgentActivityEvent *event = events->pdata[i];
    if (event->kind == GH_AGENT_ACTIVITY_KIND && eligible(item, event, now)) {
      root = event;
      break;
    }
  }
  if (!root)
    return NULL; /* unavailable, expired or withdrawn roots never project an edit */
  const GhAgentActivityEvent *winner = root;
  for (guint i = 0; i < events->len; i++) {
    const GhAgentActivityEvent *event = events->pdata[i];
    if (event->kind != 1009 || event->version <= root->version || !eligible(item, event, now))
      continue;
    if (event->version > winner->version || (event->version == winner->version &&
        (event->created_at > winner->created_at || (event->created_at == winner->created_at &&
         strcmp(event->event_id, winner->event_id) > 0))))
      winner = event;
  }
  return gh_agent_activity_presentation_new(root, winner);
}
