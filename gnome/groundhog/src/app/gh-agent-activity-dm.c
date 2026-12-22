#include "gh-agent-activity-dm.h"
#include "gh-message.h"

#include <json-glib/json-glib.h>
#include <string.h>

G_DEFINE_QUARK(gh-agent-activity-dm-error, gh_agent_activity_dm_error)

enum { ROOT_KIND = 1201, REVISION_KIND = 1009 };

static gboolean
hex_id(const gchar *text)
{
  return text && strlen(text) == 64 && strspn(text, "0123456789abcdef") == 64;
}

static const gchar *
string_node(JsonNode *node)
{
  return node && json_node_get_value_type(node) == G_TYPE_STRING
    ? json_node_get_string(node) : NULL;
}

static gboolean
integer_node(JsonNode *node, gint64 *value)
{
  if (!node || json_node_get_value_type(node) != G_TYPE_INT64)
    return FALSE;
  *value = json_node_get_int(node);
  return TRUE;
}

static gboolean
has_no_null(JsonNode *node)
{
  if (JSON_NODE_HOLDS_NULL(node))
    return FALSE;
  if (JSON_NODE_HOLDS_OBJECT(node)) {
    JsonObjectIter iter;
    JsonNode *child;
    json_object_iter_init(&iter, json_node_get_object(node));
    while (json_object_iter_next(&iter, NULL, &child))
      if (!has_no_null(child))
        return FALSE;
  } else if (JSON_NODE_HOLDS_ARRAY(node)) {
    JsonArray *array = json_node_get_array(node);
    for (guint i = 0; i < json_array_get_length(array); i++)
      if (!has_no_null(json_array_get_element(array, i)))
        return FALSE;
  }
  return TRUE;
}

static JsonObject *
parse_object(JsonParser *parser, const gchar *json)
{
  if (!json || !g_utf8_validate(json, -1, NULL))
    return NULL;
  /* JSON-GLib presents strings as NUL-terminated: never accept a decoded
   * NUL that could make a tag name, counter or identity compare as a prefix. */
  for (const gchar *p = json; *p; p++) {
    if (*p != '\\')
      continue;
    if (g_str_has_prefix(p, "\\u0000"))
      return NULL;
    if (p[1])
      p++;
  }
  if (!json_parser_load_from_data(parser, json, -1, NULL))
    return NULL;
  JsonNode *root = json_parser_get_root(parser);
  return root && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : NULL;
}

static gint
choice(const gchar *value, const gchar *const *choices, guint len)
{
  for (guint i = 0; i < len; i++)
    if (!g_strcmp0(value, choices[i]))
      return (gint)i;
  return -1;
}

static gboolean
read_string(JsonObject *object, const gchar *key, gboolean required, gchar **out)
{
  JsonNode *node = json_object_get_member(object, key);
  if (!node)
    return !required;
  const gchar *text = string_node(node);
  if (!text || !g_utf8_validate(text, -1, NULL))
    return FALSE;
  *out = g_strdup(text);
  return TRUE;
}

static gboolean
read_duration(JsonObject *body, GhAgentActivityOptionalInt *out)
{
  JsonNode *duration = json_object_get_member(body, "duration_ms");
  out->present = duration != NULL;
  return !duration || (integer_node(duration, &out->value) && out->value >= 0);
}

static gboolean
read_body(GhAgentActivityEvent *event, JsonObject *body)
{
  static const gchar *const tools[] = { "command", "edit", "read", "search", "fetch",
                                       "mcp", "subagent", "other" };
  static const gchar *const step_states[] = { "pending", "running", "done" };
  GhAgentActivityFields *f = &event->fields;
  switch (event->type) {
  case GH_AGENT_ACTIVITY_TURN:
    return read_string(body, "started_by", TRUE, &f->started_by) &&
           g_str_equal(f->started_by, "user") && read_duration(body, &f->duration_ms);
  case GH_AGENT_ACTIVITY_TOOL:
    /* Only these fields leave raw_json. Host output, diffs, errors and other
     * unrecognized keys cannot become presentation fields. */
    return read_string(body, "kind", TRUE, &f->tool_kind) &&
           choice(f->tool_kind, tools, G_N_ELEMENTS(tools)) >= 0 &&
           read_string(body, "name", TRUE, &f->tool_name) &&
           read_string(body, "command", FALSE, &f->command) &&
           read_string(body, "path", FALSE, &f->path) &&
           read_string(body, "query", FALSE, &f->query) && read_duration(body, &f->duration_ms);
  case GH_AGENT_ACTIVITY_PLAN: {
    JsonNode *entries = json_object_get_member(body, "entries");
    if (!entries || !JSON_NODE_HOLDS_ARRAY(entries) ||
        !read_string(body, "text", FALSE, &f->note))
      return FALSE;
    f->entries = g_ptr_array_new_with_free_func((GDestroyNotify)gh_agent_activity_step_free);
    JsonArray *array = json_node_get_array(entries);
    for (guint i = 0; i < json_array_get_length(array); i++) {
      JsonNode *node = json_array_get_element(array, i);
      if (!JSON_NODE_HOLDS_OBJECT(node))
        return FALSE;
      JsonObject *entry = json_node_get_object(node);
      gint state = choice(string_node(json_object_get_member(entry, "state")),
                          step_states, G_N_ELEMENTS(step_states));
      GhAgentActivityStep *step = g_new0(GhAgentActivityStep, 1);
      g_ptr_array_add(f->entries, step);
      if (state < 0 || !read_string(entry, "text", TRUE, &step->text))
        return FALSE;
      step->state = state;
    }
    return TRUE;
  }
  default:
    return FALSE;
  }
}

static GhAgentActivityEvent *
parse_dm(const gchar *rumor_json, const gchar *author,
         const gchar *account, gboolean live, GError **error)
{
  enum { V, STATE, TITLE, HARNESS, ITEM, SEQ, TURN, FIELDS, REQUEST, N_REQUIRED };
  static const gchar *const required[] = {
    "v", "state", "title", "harness", "item_id", "seq", "turn", "fields", "activity_request"
  };
  static const gchar *const states[] = { "running", "waiting", "done", "failed", "declined", "cancelled" };
  static const gchar *const types[] = { "turn", "tool", "plan" };
  static const gchar *const cut_fields[] = { "text", "plan", "entries", "command", "path", "query" };
  const gchar *values[N_REQUIRED] = { NULL };
  const gchar *root_id = NULL;
  g_autoptr(JsonParser) parser = json_parser_new();
  g_autoptr(JsonParser) fields_parser = json_parser_new();
  g_autoptr(GhAgentActivityEvent) event = g_new0(GhAgentActivityEvent, 1);
  if (live)
    event->type = GH_AGENT_ACTIVITY_REASONING; /* wipe even on parser failure */
  g_autoptr(GPtrArray) recipients = g_ptr_array_new();
  g_autoptr(GHashTable) seen_p = g_hash_table_new(g_str_hash, g_str_equal);
  GhAgentActivityDmError category = GH_AGENT_ACTIVITY_DM_ERROR_RUMOR;
  const gchar *reason = "Invalid authenticated activity rumor";
  JsonObject *rumor = parse_object(parser, rumor_json);
  if (!rumor)
    goto invalid;
  const gchar *id = string_node(json_object_get_member(rumor, "id"));
  const gchar *sender = string_node(json_object_get_member(rumor, "pubkey"));
  JsonNode *tags_node = json_object_get_member(rumor, "tags");
  gint64 kind;
  if (!hex_id(id) || !read_string(rumor, "content", TRUE, &event->content) ||
      json_object_has_member(rumor, "sig") ||
      !integer_node(json_object_get_member(rumor, "kind"), &kind) ||
      !integer_node(json_object_get_member(rumor, "created_at"), &event->created_at) ||
      event->created_at <= 0 || !tags_node || !JSON_NODE_HOLDS_ARRAY(tags_node))
    goto invalid;
  if (kind != ROOT_KIND && kind != REVISION_KIND)
    goto carrier;
  if (!hex_id(author) || !hex_id(account) || g_strcmp0(author, sender) ||
      (live && g_str_equal(author, account)))
    goto scope;

  JsonArray *tags = json_node_get_array(tags_node);
  category = GH_AGENT_ACTIVITY_DM_ERROR_TAGS;
  reason = "Invalid activity tags";
  for (guint i = 0; i < json_array_get_length(tags); i++) {
    JsonNode *node = json_array_get_element(tags, i);
    if (!JSON_NODE_HOLDS_ARRAY(node))
      goto invalid;
    JsonArray *tag = json_node_get_array(node);
    guint n = json_array_get_length(tag);
    if (!n)
      continue;
    for (guint j = 0; j < n; j++) {
      const gchar *s = string_node(json_array_get_element(tag, j));
      if (!s || !g_utf8_validate(s, -1, NULL))
        goto invalid;
    }
    const gchar *name = json_array_get_string_element(tag, 0);
    const gchar *value = n >= 2 ? json_array_get_string_element(tag, 1) : NULL;
    gint key = choice(name, required, G_N_ELEMENTS(required));
    if (key >= 0) {
      if (n != 2 || values[key])
        goto invalid;
      values[key] = value;
    } else if (g_str_equal(name, "p")) {
      if (!hex_id(value) || g_str_equal(value, author) || recipients->len >= GH_MESSAGE_MAX_RECIPIENTS ||
          !g_hash_table_add(seen_p, (gpointer)value))
        goto scope;
      g_ptr_array_add(recipients, (gpointer)value);
    } else if (g_str_equal(name, "e")) {
      if (kind != REVISION_KIND || root_id || n != 2 || !hex_id(value) || g_str_equal(value, id))
        goto invalid;
      root_id = value;
    } else if (g_str_equal(name, "cut")) {
      gint field = choice(value, cut_fields, G_N_ELEMENTS(cut_fields));
      if (n != 3 || field < 0 || event->cuts[field].present ||
          !gh_agent_activity_decimal(json_array_get_string_element(tag, 2), &event->cuts[field].value))
        goto invalid;
      event->cuts[field].present = TRUE;
    } else if (g_str_equal(name, "live_until")) {
      if (!live)
        goto carrier;
      if (n != 2 || event->live_until.present ||
          !gh_agent_activity_decimal(value, &event->live_until.value) ||
          event->live_until.value <= 0)
        goto invalid;
      event->live_until.present = TRUE;
    }
  }
  if (!recipients->len || (!g_str_equal(account, author) && !g_hash_table_contains(seen_p, account)))
    goto scope;
  for (guint i = 0; i < N_REQUIRED; i++)
    if (!values[i])
      goto invalid;
  gint state = choice(values[STATE], states, G_N_ELEMENTS(states));
  if (!gh_agent_activity_decimal(values[V], &event->version) || event->version <= 0 ||
      !gh_agent_activity_decimal(values[SEQ], &event->wire_seq) || event->wire_seq <= 0 ||
      (kind == ROOT_KIND ? event->version != 1 : !root_id) || state < 0 ||
      !hex_id(values[REQUEST]) || !g_str_equal(values[HARNESS], "openclaw") ||
      !*values[ITEM] || !*values[TURN])
    goto invalid;

  category = GH_AGENT_ACTIVITY_DM_ERROR_FIELDS;
  reason = "Invalid DM activity fields";
  JsonObject *fields = parse_object(fields_parser, values[FIELDS]);
  if (!fields)
    goto invalid;
  const gchar *type = string_node(json_object_get_member(fields, "type"));
  gboolean reasoning = !g_strcmp0(type, "reasoning");
  if (reasoning != live)
    goto carrier;
  JsonNode *body = json_object_get_member(fields, "body");
  if (!body || !JSON_NODE_HOLDS_OBJECT(body) || !has_no_null(body))
    goto invalid;
  if (live) {
    if (!event->live_until.present || json_object_get_size(json_node_get_object(body)) ||
        strlen(event->content) > 2048 ||
        (state == GH_AGENT_ACTIVITY_DONE && (kind != REVISION_KIND || *event->content)))
      goto invalid;
  } else {
    gint display_type = choice(type, types, G_N_ELEMENTS(types));
    if (display_type < 0)
      goto invalid;
    event->type = display_type;
    if (!read_body(event, json_node_get_object(body)))
      goto invalid;
  }

  event->backend = GH_AGENT_ACTIVITY_NIP17;
  event->event_id = g_strdup(id);
  event->root_id = g_strdup(root_id ? root_id : id);
  event->author = g_strdup(author);
  event->room_key = gh_message_room_key_for_roster(author, recipients, NULL);
  if (!live)
    event->raw_json = g_strdup(rumor_json);
  event->kind = kind;
  event->wire_type = g_strdup(type);
  event->state = state;
  if (!live)
    event->title = g_strdup(values[TITLE]);
  event->harness = g_strdup(values[HARNESS]);
  event->item_id = g_strdup(values[ITEM]);
  event->turn_id = g_strdup(values[TURN]);
  event->request_id = g_strdup(values[REQUEST]);
  return g_steal_pointer(&event);

scope:
  category = GH_AGENT_ACTIVITY_DM_ERROR_SCOPE;
  reason = "Activity author or recipient scope does not match";
  goto invalid;
carrier:
  category = GH_AGENT_ACTIVITY_DM_ERROR_CARRIER;
  reason = "Activity type does not match the DM carrier";
invalid:
  g_set_error_literal(error, GH_AGENT_ACTIVITY_DM_ERROR, category, reason);
  return NULL;
}

GhAgentActivityEvent *
gh_agent_activity_dm_parse(const gchar *rumor_json, const gchar *author,
                           const gchar *account, GError **error)
{
  return parse_dm(rumor_json, author, account, FALSE, error);
}

GhAgentActivityEvent *
gh_agent_activity_dm_parse_live(const gchar *rumor_json, const gchar *author,
                                const gchar *account, GError **error)
{
  return parse_dm(rumor_json, author, account, TRUE, error);
}

static gboolean
in_chain(const GhAgentActivityItem *item, const GhAgentActivityEvent *event)
{
  return event->backend == GH_AGENT_ACTIVITY_NIP17 &&
    !g_strcmp0(gh_agent_activity_item_get_room_key(item), event->room_key) &&
    !g_strcmp0(gh_agent_activity_item_get_author(item), event->author) &&
    !g_strcmp0(gh_agent_activity_item_get_root_id(item), event->root_id);
}

static gint
chronological(const GhAgentActivityEvent *a, const GhAgentActivityEvent *b)
{
  if (a->created_at != b->created_at)
    return a->created_at > b->created_at ? 1 : -1;
  return strcmp(a->event_id, b->event_id);
}

static gint
rank(const GhAgentActivityEvent *a, const GhAgentActivityEvent *b)
{
  if (a->version != b->version)
    return a->version > b->version ? 1 : -1;
  return chronological(a, b);
}

GhAgentActivityPresentation *
gh_agent_activity_dm_reduce(const GhAgentActivityItem *item, const GPtrArray *events,
                            const GhAgentActivityDmContext *context)
{
  if (gh_agent_activity_item_get_backend(item) != GH_AGENT_ACTIVITY_NIP17)
    return NULL;
  const GhAgentActivityEvent *anchor = NULL;
  for (guint i = 0; i < events->len; i++) {
    const GhAgentActivityEvent *e = g_ptr_array_index(events, i);
    if (!in_chain(item, e))
      continue;
    if (e->kind == ROOT_KIND && g_str_equal(e->event_id, e->root_id)) {
      anchor = e;
      break;
    }
    if (e->kind == REVISION_KIND && (!anchor || chronological(e, anchor) < 0))
      anchor = e;
  }
  if (!anchor)
    return NULL;

  /* With no root the earliest receipt by wire (time, ID) establishes the
   * provisional identity as well as placement. No cross-cohort terminal fold.
   * Canonical identical IDs have identical contents, so replay is a no-op. */
  const GhAgentActivityEvent *winner = anchor;
  const GhAgentActivityEvent *terminal = NULL;
  for (guint i = 0; i < events->len; i++) {
    const GhAgentActivityEvent *e = g_ptr_array_index(events, i);
    if (!in_chain(item, e) || (e != anchor && e->kind != REVISION_KIND) ||
        e->type != anchor->type || g_strcmp0(e->item_id, anchor->item_id) ||
        g_strcmp0(e->turn_id, anchor->turn_id) || g_strcmp0(e->request_id, anchor->request_id))
      continue;
    if (rank(e, winner) > 0)
      winner = e;
    if (gh_agent_activity_state_is_terminal(e->state) && (!terminal || rank(e, terminal) > 0))
      terminal = e;
  }
  if (anchor->type == GH_AGENT_ACTIVITY_TOOL && terminal)
    winner = terminal;

  GhAgentActivityPresentation *p = gh_agent_activity_presentation_new(anchor, winner);
  if ((p->type == GH_AGENT_ACTIVITY_TURN || p->type == GH_AGENT_ACTIVITY_TOOL) &&
      !gh_agent_activity_state_is_terminal(p->state)) {
    p->outcome_unknown = !context || !context->post_eose_ids ||
      !g_hash_table_contains(context->post_eose_ids, winner->event_id);
    if (!p->outcome_unknown && p->type == GH_AGENT_ACTIVITY_TOOL && context->turn &&
        gh_agent_activity_item_get_backend(context->turn) == GH_AGENT_ACTIVITY_NIP17 &&
        !g_strcmp0(gh_agent_activity_item_get_room_key(context->turn), anchor->room_key) &&
        !g_strcmp0(gh_agent_activity_item_get_author(context->turn), anchor->author)) {
      const GhAgentActivityPresentation *turn = gh_agent_activity_item_get_presentation(context->turn);
      p->outcome_unknown = turn && turn->type == GH_AGENT_ACTIVITY_TURN && !turn->provisional &&
        gh_agent_activity_state_is_terminal(turn->state) &&
        !g_strcmp0(turn->request_id, p->request_id) && !g_strcmp0(turn->turn_id, p->turn_id);
    }
  }
  return p;
}
