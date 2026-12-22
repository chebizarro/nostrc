#include "agent-activity-fixture.h"

#include <string.h>

#define HEX_X "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
#define HEX_Y "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
#define HEX_Z "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"

static JsonArray *
tags(JsonObject *vector)
{
  return json_object_get_array_member(activity_rumor(vector), "tags");
}

static void
add_tag(JsonObject *vector, const gchar *name, const gchar *value, const gchar *third)
{
  JsonArray *tag = json_array_new();
  json_array_add_string_element(tag, name);
  if (value)
    json_array_add_string_element(tag, value);
  if (third)
    json_array_add_string_element(tag, third);
  json_array_add_array_element(tags(vector), tag);
}

static void
remove_tag(JsonObject *vector, const gchar *name)
{
  JsonArray *array = tags(vector);
  for (guint i = json_array_get_length(array); i > 0; i--) {
    JsonArray *tag = json_array_get_array_element(array, i - 1);
    if (g_str_equal(json_array_get_string_element(tag, 0), name))
      json_array_remove_element(array, i - 1);
  }
}

static void
set_tag(JsonObject *vector, const gchar *name, const gchar *value)
{
  remove_tag(vector, name);
  if (value)
    add_tag(vector, name, value, NULL);
}

static GhAgentActivityItem *
item_for(const GhAgentActivityEvent *event)
{
  return gh_agent_activity_item_new(event->backend, event->room_key, event->author, event->root_id);
}

static GhAgentActivityPresentation *
reduce(GhAgentActivityItem *item, const GhAgentActivityDmContext *context,
       GhAgentActivityEvent *const *events, guint n)
{
  g_autoptr(GPtrArray) array = g_ptr_array_new();
  for (guint i = 0; i < n; i++)
    g_ptr_array_add(array, events[i]);
  return gh_agent_activity_dm_reduce(item, array, context);
}
#define REDUCE(item, context, ...) reduce(item, context, (GhAgentActivityEvent *[]){ __VA_ARGS__ }, \
    G_N_ELEMENTS(((GhAgentActivityEvent *[]){ __VA_ARGS__ })))

static void
test_fixtures(void)
{
  guint count = 0;
  g_autoptr(JsonParser) parser = activity_fixture();
  for (guint attempt = 0; attempt < 2; attempt++) {
    JsonArray *vectors = activity_vectors(parser, attempt);
    g_autoptr(GPtrArray) events = g_ptr_array_new_with_free_func((GDestroyNotify)gh_agent_activity_event_free);
    for (guint i = 0; i < json_array_get_length(vectors); i++) {
      JsonObject *vector = json_array_get_object_element(vectors, i);
      if (json_object_get_int_member(vector, "outerKind") != 1059)
        continue;
      g_ptr_array_add(events, activity_valid(vector));
      count++;
    }
    GhAgentActivityEvent *turn_root = g_ptr_array_index(events, 0);
    GhAgentActivityEvent *tool_root = g_ptr_array_index(events, 1);
    GhAgentActivityEvent *tool_done = g_ptr_array_index(events, 2);
    GhAgentActivityEvent *turn_done = g_ptr_array_index(events, events->len - 1);
    g_autoptr(GhAgentActivityItem) turn = item_for(turn_root);
    g_autoptr(GhAgentActivityItem) tool = item_for(tool_root);
    g_autoptr(GhAgentActivityPresentation) working = REDUCE(turn, NULL, turn_root);
    g_assert_cmpstr(working->title, ==, "Turn");
    g_assert_cmpstr(working->fields.started_by, ==, "user");
    g_assert_cmpint(working->state, ==, GH_AGENT_ACTIVITY_RUNNING);
    g_assert_true(working->outcome_unknown);
    g_autoptr(GhAgentActivityPresentation) tool_working = REDUCE(tool, NULL, tool_root);
    g_assert_cmpint(tool_working->state, ==, GH_AGENT_ACTIVITY_RUNNING);
    g_assert_cmpstr(tool_working->fields.tool_name, ==, "Exec");
    g_assert_cmpstr(tool_working->fields.command, ==, attempt ? "npm run build" : NULL);
    g_autoptr(GhAgentActivityPresentation) tool_final = REDUCE(tool, NULL, tool_root, tool_done);
    g_assert_cmpint(tool_final->state, ==, GH_AGENT_ACTIVITY_DONE);
    g_assert_cmpstr(tool_final->fields.tool_kind, ==, "command");
    g_assert_cmpstr(tool_final->fields.command, ==, attempt ? "npm run build" : NULL);
    g_assert_cmpint(tool_final->fields.duration_ms.present, ==, attempt == 1);
    if (attempt)
      g_assert_cmpint(tool_final->fields.duration_ms.value, ==, 3000);
    g_assert_cmpint(tool_final->wire_seq, ==, 2);
    g_assert_cmpint(tool_final->created_at, ==, attempt ? 1797782422 : 1797782402);
    g_autoptr(GhAgentActivityPresentation) turn_final = REDUCE(turn, NULL, turn_root, turn_done);
    g_assert_cmpint(turn_final->state, ==, GH_AGENT_ACTIVITY_DONE);
    g_assert_false(turn_final->outcome_unknown);
    g_assert_cmpint(turn_final->fields.duration_ms.value, ==, 8000);
    g_assert_cmpint(turn_final->wire_seq, ==, 1);
    if (attempt) {
      GhAgentActivityEvent *plan_root = g_ptr_array_index(events, 3);
      g_autoptr(GhAgentActivityItem) plan = item_for(plan_root);
      g_autoptr(GhAgentActivityPresentation) card = REDUCE(plan, NULL, plan_root);
      g_assert_cmpint(card->state, ==, GH_AGENT_ACTIVITY_RUNNING);
      g_assert_cmpstr(card->title, ==, "Plan");
      g_assert_true(card->peer_shortened);
      g_assert_cmpint(plan_root->cuts[GH_AGENT_ACTIVITY_CUT_PLAN].value, ==, 161);
      g_assert_cmpuint(card->fields.entries->len, ==, 3);
      GhAgentActivityStep *build = g_ptr_array_index(card->fields.entries, 0);
      GhAgentActivityStep *check = g_ptr_array_index(card->fields.entries, 1);
      GhAgentActivityStep *report = g_ptr_array_index(card->fields.entries, 2);
      g_assert_cmpstr(build->text, ==, "Build");
      g_assert_cmpint(build->state, ==, GH_AGENT_ACTIVITY_STEP_DONE);
      g_assert_cmpstr(check->text, ==, "Check");
      g_assert_cmpint(check->state, ==, GH_AGENT_ACTIVITY_STEP_RUNNING);
      g_assert_cmpint(report->state, ==, GH_AGENT_ACTIVITY_STEP_PENDING);
      g_assert_cmpint(g_utf8_strlen(report->text, -1), ==, 160);
      g_assert_true(g_str_has_suffix(report->text, "…"));
    }
  }
  g_assert_cmpuint(count, ==, 9);
}

static void
assert_invalid(JsonObject *vector, GhAgentActivityDmError code)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GhAgentActivityEvent) event = activity_parse(vector, &error);
  g_assert_null(event);
  g_assert_error(error, GH_AGENT_ACTIVITY_DM_ERROR, (gint)code);
}

static void
test_tag_mutations(void)
{
  const gchar *required[] = { "v", "state", "title", "harness", "item_id", "seq", "turn", "fields", "activity_request" };
  for (guint i = 0; i < G_N_ELEMENTS(required); i++) {
    g_autoptr(JsonParser) parser = activity_fixture();
    JsonObject *root = json_array_get_object_element(activity_vectors(parser, 0), 0);
    add_tag(root, required[i], "extra", NULL);
    assert_invalid(root, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
    remove_tag(root, required[i]);
    assert_invalid(root, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
  }
  const gchar *invalid_numbers[] = { "9223372036854775808", "+1", "-1", "01", " 1", "1 ", "0", "" };
  for (guint i = 0; i < G_N_ELEMENTS(invalid_numbers); i++) {
    g_autoptr(JsonParser) parser = activity_fixture();
    JsonObject *rev = json_array_get_object_element(activity_vectors(parser, 0), 2);
    set_tag(rev, "v", invalid_numbers[i]);
    assert_invalid(rev, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
    set_tag(rev, "v", "9223372036854775807");
    set_tag(rev, "seq", invalid_numbers[i]);
    assert_invalid(rev, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
    set_tag(rev, "seq", "9223372036854775807");
    g_autoptr(GhAgentActivityEvent) valid = activity_valid(rev);
    g_assert_cmpint(valid->version, ==, G_MAXINT64);
    g_assert_cmpint(valid->wire_seq, ==, G_MAXINT64);
  }
  g_autoptr(JsonParser) parser = activity_fixture();
  JsonObject *root = json_array_get_object_element(activity_vectors(parser, 0), 0);
  JsonObject *rev = json_array_get_object_element(activity_vectors(parser, 0), 2);
  set_tag(root, "v", "2");
  assert_invalid(root, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
  set_tag(root, "v", "1");
  set_tag(root, "activity_request", "g" "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
  assert_invalid(root, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
  g_autofree gchar *uppercase = g_ascii_strup(HEX_X, -1);
  set_tag(root, "activity_request", uppercase);
  assert_invalid(root, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
  set_tag(root, "activity_request", HEX_X);
  set_tag(root, "harness", "OpenClaw");
  assert_invalid(root, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
  set_tag(root, "harness", "openclaw");
  set_tag(root, "state", "complete");
  assert_invalid(root, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
  set_tag(root, "state", "waiting");
  g_autoptr(GhAgentActivityEvent) nonmatrix = activity_valid(root);
  g_assert_cmpint(nonmatrix->state, ==, GH_AGENT_ACTIVITY_WAITING);
  add_tag(root, "e", HEX_X, NULL);
  assert_invalid(root, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
  add_tag(rev, "e", HEX_X, NULL);
  assert_invalid(rev, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
  remove_tag(rev, "e");
  assert_invalid(rev, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
  add_tag(rev, "e", HEX_X, "root");
  assert_invalid(rev, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
}

static void
test_cut_mutations(void)
{
  g_autoptr(JsonParser) parser = activity_fixture();
  JsonObject *vector = json_array_get_object_element(activity_vectors(parser, 0), 0);
  add_tag(vector, "cut", "text", "08");
  assert_invalid(vector, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
  remove_tag(vector, "cut");
  add_tag(vector, "cut", "output", "8");
  assert_invalid(vector, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
  remove_tag(vector, "cut");
  JsonArray *cut = json_array_new();
  json_array_add_string_element(cut, "cut");
  json_array_add_string_element(cut, "text");
  json_array_add_int_element(cut, 8);
  json_array_add_array_element(tags(vector), cut);
  assert_invalid(vector, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
  remove_tag(vector, "cut");
  add_tag(vector, "cut", "text", "8");
  add_tag(vector, "cut", "text", "9");
  assert_invalid(vector, GH_AGENT_ACTIVITY_DM_ERROR_TAGS);
}

static void
test_fields_and_size(void)
{
  g_autoptr(JsonParser) parser = activity_fixture();
  JsonObject *vector = json_array_get_object_element(activity_vectors(parser, 0), 1);
  const gchar *invalid[] = { "{", "[]", "{\"type\":null}", "{\"type\":\"future\",\"body\":{}}",
    "{\"type\":\"tool\",\"body\":[]}", "{\"type\":\"tool\",\"body\":{\"kind\":\"bad\",\"name\":\"n\"}}",
    "{\"type\":\"tool\",\"body\":{\"kind\":\"edit\",\"name\":\"n\",\"path\":null}}",
    "{\"type\":\"turn\",\"body\":{}}",
    "{\"type\":\"plan\",\"body\":{\"entries\":[{\"text\":\"x\",\"state\":\"no\"}]}}" };
  for (guint i = 0; i < G_N_ELEMENTS(invalid); i++) {
    set_tag(vector, "fields", invalid[i]);
    assert_invalid(vector, GH_AGENT_ACTIVITY_DM_ERROR_FIELDS);
  }
  set_tag(vector, "fields", "{\"type\":\"reasoning\",\"body\":{}}");
  add_tag(vector, "expiration", "2000000000", NULL);
  assert_invalid(vector, GH_AGENT_ACTIVITY_DM_ERROR_CARRIER);
  set_tag(vector, "fields", "{\"type\":\"tool\",\"body\":{\"kind\":\"command\",\"name\":\"Exec\","
    "\"command\":\"echo hi\",\"output\":\"secret\",\"changes\":[],\"input\":{},\"cwd\":\"secret\","
    "\"exit_code\":99,\"error\":\"secret\",\"unknown\":\"secret\"}}");
  set_tag(vector, "title", "Exec\342\200\256");
  g_autofree gchar *large = g_strnfill(40000, 'x');
  json_object_set_string_member(activity_rumor(vector), "content", large);
  g_autoptr(GhAgentActivityEvent) valid = activity_valid(vector);
  g_autoptr(GhAgentActivityItem) item = item_for(valid);
  g_autoptr(GhAgentActivityPresentation) p = REDUCE(item, NULL, valid);
  g_assert_cmpstr(p->title, ==, "Exec");
  g_assert_cmpstr(p->fields.tool_name, ==, "Exec");
  g_assert_cmpstr(p->fields.command, ==, "echo hi");
  g_assert_null(p->fields.path);
  g_assert_null(p->fields.query);
  g_assert_null(p->fallback);
  g_assert_cmpuint(strlen(valid->content), ==, 40000);
  add_tag(vector, "live_until", "2000000000", NULL);
  assert_invalid(vector, GH_AGENT_ACTIVITY_DM_ERROR_CARRIER);
}

static void
test_scope(void)
{
  g_autoptr(JsonParser) parser = activity_fixture();
  JsonObject *vector = json_array_get_object_element(activity_vectors(parser, 0), 0);
  g_autoptr(GhAgentActivityEvent) valid = activity_valid(vector);
  g_autoptr(GError) error = NULL;
  g_assert_null(gh_agent_activity_dm_parse(valid->raw_json, HEX_X, activity_recipient(vector), &error));
  g_assert_error(error, GH_AGENT_ACTIVITY_DM_ERROR, GH_AGENT_ACTIVITY_DM_ERROR_SCOPE);
  g_clear_error(&error);
  g_assert_null(gh_agent_activity_dm_parse(valid->raw_json, valid->author, HEX_X, &error));
  g_assert_error(error, GH_AGENT_ACTIVITY_DM_ERROR, GH_AGENT_ACTIVITY_DM_ERROR_SCOPE);
  g_clear_error(&error);
  g_autoptr(GhAgentActivityEvent) self_copy = gh_agent_activity_dm_parse(valid->raw_json, valid->author, valid->author, &error);
  g_assert_no_error(error);
  g_assert_cmpstr(self_copy->room_key, ==, valid->room_key);
  add_tag(vector, "p", activity_recipient(vector), NULL);
  assert_invalid(vector, GH_AGENT_ACTIVITY_DM_ERROR_SCOPE);
  remove_tag(vector, "p");
  add_tag(vector, "p", valid->author, NULL);
  assert_invalid(vector, GH_AGENT_ACTIVITY_DM_ERROR_SCOPE);
}

static GhAgentActivityEvent *
revision(const gchar *id, const gchar *version, gint64 created, const gchar *state,
         const gchar *title, const gchar *detail)
{
  g_autoptr(JsonParser) parser = activity_fixture();
  JsonObject *rev = json_array_get_object_element(activity_vectors(parser, 1), 3);
  json_object_set_string_member(activity_rumor(rev), "id", id);
  json_object_set_int_member(activity_rumor(rev), "created_at", created);
  set_tag(rev, "v", version);
  set_tag(rev, "state", state);
  set_tag(rev, "title", title);
  set_tag(rev, "seq", "999");
  g_autofree gchar *fields = g_strdup_printf("{\"type\":\"tool\",\"body\":{\"kind\":\"command\","
    "\"name\":\"Exec\",\"command\":\"%s\",\"duration_ms\":42}}", detail);
  set_tag(rev, "fields", fields);
  return activity_valid(rev);
}

static void
notify(GObject *item, GParamSpec *pspec, gpointer data)
{
  (void)item;
  (void)pspec;
  (*(guint *)data)++;
}

static void
test_fold_and_replay(void)
{
  g_autoptr(JsonParser) parser = activity_fixture();
  g_autoptr(GhAgentActivityEvent) root = activity_valid(json_array_get_object_element(activity_vectors(parser, 1), 1));
  g_autoptr(GhAgentActivityEvent) running = revision(HEX_X, "7", 1797782440, "running", "Regression", "wrong detail");
  g_autoptr(GhAgentActivityEvent) done = revision(HEX_Y, "3", 1797782430, "done", "Terminal", "final detail");
  g_autoptr(GhAgentActivityItem) item = item_for(root);
  guint changes = 0;
  g_signal_connect(item, "notify::presentation", G_CALLBACK(notify), &changes);
  GhAgentActivityEvent *events[] = { root, running, done };
  for (guint i = 0; i < 3; i++) {
    for (guint j = 0; j < 3; j++) {
      if (i == j)
        continue;
      gh_agent_activity_item_replace_presentation(item,
        REDUCE(item, NULL, events[i], events[j], events[3-i-j], done));
      const GhAgentActivityPresentation *p = gh_agent_activity_item_get_presentation(item);
      g_assert_false(p->provisional);
      g_assert_cmpint(p->state, ==, GH_AGENT_ACTIVITY_DONE);
      g_assert_cmpstr(p->fields.command, ==, "final detail");
      g_assert_cmpstr(p->title, ==, "Terminal");
      g_assert_cmpint(p->fields.duration_ms.value, ==, 42);
      g_assert_cmpint(p->wire_seq, ==, 2);
    }
  }
  g_assert_cmpuint(changes, ==, 1);
  g_autoptr(GhAgentActivityEvent) older = revision(HEX_Z, "3", 1797782429, "failed", "Older", "wrong");
  g_autoptr(GhAgentActivityEvent) same_second = revision(HEX_X, "3", 1797782430, "failed", "Lower ID", "wrong");
  g_autoptr(GhAgentActivityPresentation) tie = REDUCE(item, NULL, root, older, same_second, done);
  g_assert_cmpstr(tie->title, ==, "Terminal");
}

static void
test_provisional_scope_and_distinct_rows(void)
{
  g_autoptr(JsonParser) parser = activity_fixture();
  JsonArray *vectors = activity_vectors(parser, 1);
  g_autoptr(GhAgentActivityEvent) root = activity_valid(json_array_get_object_element(vectors, 1));
  g_autoptr(GhAgentActivityEvent) real = activity_valid(json_array_get_object_element(vectors, 3));
  g_autoptr(GhAgentActivityItem) item = item_for(real);
  JsonObject *mut = json_array_get_object_element(vectors, 3);
  json_object_set_string_member(activity_rumor(mut), "id", HEX_X);
  json_object_set_int_member(activity_rumor(mut), "created_at", 1797782420);
  set_tag(mut, "v", "99");
  set_tag(mut, "turn", "other turn");
  g_autoptr(GhAgentActivityEvent) wrong_turn = activity_valid(mut);
  g_autoptr(GhAgentActivityPresentation) orphan = REDUCE(item, NULL, real, wrong_turn);
  g_assert_true(orphan->provisional);
  g_assert_cmpstr(orphan->anchor_id, ==, HEX_X);
  g_assert_cmpstr(orphan->turn_id, ==, "other turn");
  gh_agent_activity_item_replace_presentation(item, g_steal_pointer(&orphan));

  set_tag(mut, "turn", root->turn_id);
  json_object_set_string_member(activity_rumor(mut), "id", HEX_Y);
  set_tag(mut, "activity_request", HEX_X);
  g_autoptr(GhAgentActivityEvent) wrong_request = activity_valid(mut);
  set_tag(mut, "activity_request", root->request_id);
  json_object_set_string_member(activity_rumor(mut), "id", HEX_Z);
  add_tag(mut, "p", HEX_X, NULL);
  g_autoptr(GhAgentActivityEvent) wrong_roster = activity_valid(mut);
  g_autoptr(GhAgentActivityPresentation) fixed = REDUCE(item, NULL, wrong_turn, wrong_request, real, wrong_roster, root);
  g_assert_false(fixed->provisional);
  g_assert_cmpstr(fixed->turn_id, ==, root->turn_id);
  g_assert_cmpstr(fixed->anchor_id, ==, root->event_id);
  g_assert_cmpint(fixed->wire_seq, ==, 2);
  g_assert_cmpint(fixed->fields.duration_ms.value, ==, 3000);
  gh_agent_activity_item_replace_presentation(item, g_steal_pointer(&fixed));
  g_assert_cmpstr(gh_agent_activity_item_get_root_id(item), ==, root->event_id);

  JsonObject *mut_root = json_array_get_object_element(vectors, 1);
  json_object_set_string_member(activity_rumor(mut_root), "id", HEX_Y);
  set_tag(mut_root, "title", "Another item");
  g_autoptr(GhAgentActivityEvent) same_item_id = activity_valid(mut_root);
  g_assert_cmpstr(same_item_id->item_id, ==, root->item_id);
  g_autoptr(GhAgentActivityItem) separate = item_for(same_item_id);
  g_autoptr(GhAgentActivityPresentation) other = REDUCE(separate, NULL, root, same_item_id, real);
  g_assert_cmpstr(other->title, ==, "Another item");
  g_assert_cmpint(other->state, ==, GH_AGENT_ACTIVITY_RUNNING);

  /* A replacement cannot attach to a root with an incompatible item/type,
   * nor to a chain under the id of a prior revision. */
  const gchar *recipient = activity_recipient(mut);
  remove_tag(mut, "p");
  add_tag(mut, "p", recipient, NULL);
  set_tag(mut, "item_id", "different item");
  g_autoptr(GhAgentActivityEvent) wrong_item = activity_valid(mut);
  g_autoptr(GhAgentActivityPresentation) keep_root = REDUCE(item, NULL, root, wrong_item);
  g_assert_cmpint(keep_root->state, ==, GH_AGENT_ACTIVITY_RUNNING);
  set_tag(mut, "item_id", root->item_id);
  set_tag(mut, "fields", "{\"type\":\"turn\",\"body\":{\"started_by\":\"user\"}}");
  g_autoptr(GhAgentActivityEvent) wrong_type = activity_valid(mut);
  g_autoptr(GhAgentActivityPresentation) keep_type = REDUCE(item, NULL, root, wrong_type);
  g_assert_cmpint(keep_type->type, ==, GH_AGENT_ACTIVITY_TOOL);
  g_assert_cmpint(keep_type->state, ==, GH_AGENT_ACTIVITY_RUNNING);
  set_tag(mut, "e", real->event_id);
  g_autoptr(GhAgentActivityEvent) wrong_root = activity_valid(mut);
  g_assert_null(REDUCE(item, NULL, wrong_root));
}

static void
test_outcome_unknown(void)
{
  g_autoptr(JsonParser) parser = activity_fixture();
  JsonArray *vectors = activity_vectors(parser, 0);
  g_autoptr(GhAgentActivityEvent) turn_root = activity_valid(json_array_get_object_element(vectors, 0));
  g_autoptr(GhAgentActivityEvent) tool_root = activity_valid(json_array_get_object_element(vectors, 1));
  g_autoptr(GhAgentActivityEvent) tool_done = activity_valid(json_array_get_object_element(vectors, 2));
  g_autoptr(GhAgentActivityEvent) turn_done = activity_valid(json_array_get_object_element(vectors, 3));
  g_autoptr(GhAgentActivityItem) turn = item_for(turn_root);
  g_autoptr(GhAgentActivityItem) tool = item_for(tool_root);
  g_autoptr(GHashTable) live = g_hash_table_new(g_str_hash, g_str_equal);
  g_hash_table_add(live, tool_root->event_id);
  GhAgentActivityDmContext context = { .post_eose_ids = live, .turn = turn };
  g_autoptr(GhAgentActivityPresentation) active = REDUCE(tool, &context, tool_root);
  g_assert_false(active->outcome_unknown);
  gh_agent_activity_item_replace_presentation(turn, REDUCE(turn, &context, turn_done));
  g_autoptr(GhAgentActivityPresentation) still_active = REDUCE(tool, &context, tool_root);
  g_assert_false(still_active->outcome_unknown); /* provisional turn is not authoritative */
  gh_agent_activity_item_replace_presentation(turn, REDUCE(turn, &context, turn_root, turn_done));
  g_autoptr(GhAgentActivityPresentation) stale = REDUCE(tool, &context, tool_root);
  g_assert_true(stale->outcome_unknown);
  g_assert_cmpint(stale->state, ==, GH_AGENT_ACTIVITY_RUNNING);
  g_autoptr(GhAgentActivityPresentation) settled = REDUCE(tool, &context, tool_root, tool_done);
  g_assert_false(settled->outcome_unknown);
  g_assert_cmpint(settled->state, ==, GH_AGENT_ACTIVITY_DONE);

  JsonObject *rerun = json_array_get_object_element(vectors, 1);
  json_object_set_string_member(activity_rumor(rerun), "id", HEX_Z);
  set_tag(rerun, "turn", "rerun of same request");
  g_autoptr(GhAgentActivityEvent) new_tool = activity_valid(rerun);
  g_autoptr(GhAgentActivityItem) new_item = item_for(new_tool);
  g_hash_table_add(live, new_tool->event_id);
  g_autoptr(GhAgentActivityPresentation) separate = REDUCE(new_item, &context, new_tool, tool_root);
  g_assert_false(separate->outcome_unknown);
  g_assert_cmpstr(separate->turn_id, ==, "rerun of same request");
}

int
main(int argc, char **argv)
{
  g_test_init(&argc, &argv, NULL);
  g_test_add_func("/activity/dm/fixtures", test_fixtures);
  g_test_add_func("/activity/dm/tags", test_tag_mutations);
  g_test_add_func("/activity/dm/cut", test_cut_mutations);
  g_test_add_func("/activity/dm/fields-and-size", test_fields_and_size);
  g_test_add_func("/activity/dm/scope", test_scope);
  g_test_add_func("/activity/dm/fold-and-replay", test_fold_and_replay);
  g_test_add_func("/activity/dm/provisional-scope", test_provisional_scope_and_distinct_rows);
  g_test_add_func("/activity/dm/outcome-unknown", test_outcome_unknown);
  return g_test_run();
}
