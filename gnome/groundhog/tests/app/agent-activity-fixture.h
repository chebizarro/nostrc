#pragma once

#include "gh-agent-activity-dm.h"
#include <json-glib/json-glib.h>

static inline JsonParser *
activity_fixture(void)
{
  JsonParser *parser = json_parser_new();
  g_autoptr(GError) error = NULL;
  g_assert_true(json_parser_load_from_file(parser, GH_AGENT_ACTIVITY_FIXTURE, &error));
  g_assert_no_error(error);
  return parser;
}

static inline JsonArray *
activity_vectors(JsonParser *parser, guint attempt)
{
  JsonObject *root = json_node_get_object(json_parser_get_root(parser));
  JsonObject *a = json_array_get_object_element(json_object_get_array_member(root, "attempts"), attempt);
  return json_object_get_array_member(a, "vectors");
}

static inline JsonObject *
activity_rumor(JsonObject *vector)
{
  return json_object_get_object_member(vector, "rumor");
}

static inline const gchar *
activity_recipient(JsonObject *vector)
{
  return json_array_get_string_element(json_object_get_array_member(vector, "wrapTo"), 0);
}

static inline GhAgentActivityEvent *
activity_parse(JsonObject *vector, GError **error)
{
  JsonObject *rumor = activity_rumor(vector);
  g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
  json_node_set_object(node, rumor);
  g_autofree gchar *json = json_to_string(node, FALSE);
  return gh_agent_activity_dm_parse(json, json_object_get_string_member(rumor, "pubkey"),
                                    activity_recipient(vector), error);
}

static inline GhAgentActivityEvent *
activity_valid(JsonObject *vector)
{
  g_autoptr(GError) error = NULL;
  GhAgentActivityEvent *event = activity_parse(vector, &error);
  g_assert_no_error(error);
  g_assert_nonnull(event);
  return event;
}
