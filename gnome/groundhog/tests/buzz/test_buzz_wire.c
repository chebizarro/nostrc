#include "gh-buzz-wire.h"

#include <jansson.h>
#include <nostr-kinds.h>
#include <stdlib.h>
#include <string.h>

/* Reduced fixtures from block/buzz 88e740075fea7a088ade2eb8abd8ee4f1444e2a4.
 * Identifiers and prose are fixture values; no signed event is rewritten.
 * Negative fixtures exercise the local fail-closed decoding boundary. */
#define CHANNEL "a0b1c2d3-1234-4321-8765-0123456789ab"
#define ROOT "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
#define ROOT_UP "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
#define PARENT "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
#define H "[\"h\",\"" CHANNEL "\"]"

G_DEFINE_AUTOPTR_CLEANUP_FUNC(NostrEvent, nostr_event_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(NostrTags, nostr_tags_free)

static NostrEvent *
fixture(int kind, const gchar *content, const gchar *tag_json)
{
  json_auto_t *list = json_loads(tag_json, 0, NULL);
  g_assert_true(json_is_array(list));
  NostrTags *tags = nostr_tags_new(0);
  size_t i;
  json_t *row;
  json_array_foreach(list, i, row) {
    NostrTag *tag = nostr_tag_new(json_string_value(json_array_get(row, 0)), NULL);
    for (size_t j = 1; j < json_array_size(row); j++)
      nostr_tag_append(tag, json_string_value(json_array_get(row, j)));
    nostr_tags_append(tags, tag);
  }
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, kind);
  nostr_event_set_content(event, content);
  nostr_event_set_tags(event, tags);
  return event;
}

static void
assert_tags(NostrTags *tags, const gchar *expected)
{
  char *raw = nostr_tags_to_json(tags);
  g_assert_nonnull(raw);
  json_auto_t *actual = json_loads(raw, 0, NULL);
  free(raw);
  json_auto_t *wanted = json_loads(expected, 0, NULL);
  g_assert_true(json_equal(actual, wanted));
}

static void
test_auth(void)
{
  /* buzz-auth/src/nip42.rs:19-33; bridge.rs:703-712; auth.rs:349,731;
   * nip_fi_session.rs:156. Signer refusal is not a peer wire string. */
  g_assert_true(gh_buzz_wire_auth_origin_matches("wss://nos.lol:8443/", "wss://nos.lol:8443"));
  g_assert_true(gh_buzz_wire_auth_origin_matches("ws://localhost:3000", "ws://127.0.0.1:3000/"));
  g_assert_false(gh_buzz_wire_auth_origin_matches("ws://nos.lol:8443", "wss://nos.lol:8443"));
  g_assert_false(gh_buzz_wire_auth_origin_matches("wss://nos.lol", "wss://nos.lol:8443"));
  g_assert_false(gh_buzz_wire_auth_origin_matches("wss://nos.lol/room", "wss://nos.lol/room"));
  g_assert_false(gh_buzz_wire_auth_origin_matches("wss://nos.lol", "wss://evil.example@nos.lol"));
  g_assert_cmpint(gh_buzz_wire_auth_refusal("restricted: not a relay member"), ==, GH_BUZZ_AUTH_NOT_MEMBER);
  g_assert_cmpint(gh_buzz_wire_auth_refusal("auth-required: verification failed"), ==, GH_BUZZ_AUTH_VERIFICATION_FAILED);
  g_assert_cmpint(gh_buzz_wire_auth_refusal("restricted: authorization denied"), ==, GH_BUZZ_AUTH_FEDERATED_DENIAL);
  g_assert_cmpint(gh_buzz_wire_auth_refusal("auth-required: authentication already failed"), ==, GH_BUZZ_AUTH_OTHER);
}

static void
test_snapshots(void)
{
  /* buzz-db store/channel.rs:1019-1080 and relay_members.rs:1203-1224; NIP-DV. */
  g_autoptr(NostrEvent) channel = fixture(NOSTR_KIND_SIMPLE_GROUP_METADATA, "",
    "[[\"d\",\"" CHANNEL "\"],[\"name\",\"general\"],[\"t\",\"stream\"],[\"t\",\"label\"],[\"P\",\"" ROOT
    "\"],[\"created_at\",\"1700000000\"],[\"join_role\",\"member\"],[\"public\"],[\"unlisted\"]]");
  GhBuzzChannel parsed;
  g_assert_true(gh_buzz_wire_channel(channel, &parsed));
  g_assert_cmpstr(parsed.id, ==, CHANNEL);
  g_assert_true(parsed.unlisted);
  nostr_tags_append(nostr_event_get_tags(channel), nostr_tag_new("d", CHANNEL, NULL));
  g_assert_false(gh_buzz_wire_channel(channel, &parsed));

  g_autoptr(NostrEvent) roster = fixture(GH_BUZZ_KIND_ROSTER, "", "[[\"-\"],"
    "[\"member\",\"" ROOT "\",\"owner\"],[\"member\",\"" PARENT "\",\"future\"],"
    "[\"member\",\"not-a-key\",\"admin\"]]");
  g_autoptr(GHashTable) members = gh_buzz_wire_roster(roster);
  g_assert_nonnull(members);
  g_assert_cmpuint(g_hash_table_size(members), ==, 2);
  g_assert_cmpstr(g_hash_table_lookup(members, ROOT), ==, "owner");
  g_assert_cmpstr(g_hash_table_lookup(members, PARENT), ==, "member");
  g_autoptr(NostrEvent) unprotected = fixture(GH_BUZZ_KIND_ROSTER, "", "[]");
  g_assert_null(gh_buzz_wire_roster(unprotected));

  g_autoptr(NostrEvent) hide = fixture(GH_BUZZ_KIND_DM_VISIBILITY, "",
    "[[\"d\",\"" ROOT "\"],[\"p\",\"" ROOT "\"]," H "]");
  g_autoptr(GHashTable) hidden = gh_buzz_wire_hidden_dms(hide, ROOT);
  g_assert_nonnull(hidden);
  g_assert_true(g_hash_table_contains(hidden, CHANNEL));
  g_assert_null(gh_buzz_wire_hidden_dms(hide, PARENT));
  nostr_tags_append(nostr_event_get_tags(hide), nostr_tag_new("h", "../bad", NULL));
  g_assert_null(gh_buzz_wire_hidden_dms(hide, ROOT));
}

static void
test_dm(void)
{
  /* SDK builders.rs:2076-2137; CLI dms.rs:121; command_executor.rs:674,934. */
  const gchar *peers[] = { PARENT, ROOT_UP, NULL };
  g_autoptr(NostrEvent) open = gh_buzz_wire_dm_open(peers, GH_BUZZ_DM_HISTORY_DEFAULT);
  g_assert_nonnull(open);
  g_assert_cmpint(nostr_event_get_kind(open), ==, GH_BUZZ_KIND_DM_OPEN);
  g_assert_cmpstr(nostr_event_get_content(open), ==, "");
  assert_tags(nostr_event_get_tags(open), "[[\"p\",\"" ROOT "\"],[\"p\",\"" PARENT "\"]]");
  const gchar *duplicate[] = { ROOT, ROOT_UP, NULL };
  g_assert_null(gh_buzz_wire_dm_open(duplicate, GH_BUZZ_DM_HISTORY_DEFAULT));
  g_assert_null(gh_buzz_wire_dm_open(peers, GH_BUZZ_DM_HISTORY_AGENTS));
  g_autoptr(NostrEvent) add = gh_buzz_wire_dm_add(CHANNEL, ROOT, GH_BUZZ_DM_HISTORY_ASK);
  g_assert_nonnull(add);
  g_assert_cmpint(nostr_event_get_kind(add), ==, GH_BUZZ_KIND_DM_ADD);
  assert_tags(nostr_event_get_tags(add), "[" H ",[\"p\",\"" ROOT "\"],[\"history\",\"ask\"]]");
  g_assert_null(gh_buzz_wire_dm_add(CHANNEL, ROOT, -1));
  g_autoptr(NostrEvent) hide = gh_buzz_wire_dm_hide(CHANNEL);
  g_assert_nonnull(hide);
  g_assert_cmpint(nostr_event_get_kind(hide), ==, GH_BUZZ_KIND_DM_HIDE);
  g_assert_cmpstr(nostr_event_get_content(hide), ==, "");
  assert_tags(nostr_event_get_tags(hide), "[" H "]");
  g_assert_null(gh_buzz_wire_dm_hide("/not-a-uuid"));
  gboolean created = TRUE;
  g_autofree gchar *id = gh_buzz_wire_dm_response("response:{\"channel_id\":\"" CHANNEL
    "\",\"created\":false}", &created);
  g_assert_cmpstr(id, ==, CHANNEL);
  g_assert_false(created);
  g_assert_null(gh_buzz_wire_dm_response("duplicate: already processed", NULL));
  g_assert_null(gh_buzz_wire_dm_response("needs-choice: history", NULL));
  g_assert_null(gh_buzz_wire_dm_response("response:{\"channel_id\":\"" CHANNEL
    "\",\"created\":true,\"created\":false}", NULL));
  g_assert_null(gh_buzz_wire_dm_response("response:{\"channel_id\":\"" CHANNEL
    "\",\"created\":0}", NULL));
}

static void
test_threads(void)
{
  /* SDK builders.rs:179-191; relay ingest.rs:1288-1290. A quote isn't a reply. */
  g_autoptr(NostrEvent) direct = fixture(NOSTR_KIND_SIMPLE_GROUP_CHAT_MESSAGE, "reply",
    "[" H ",[\"e\",\"" ROOT "\",\"\",\"reply\"]]");
  GhBuzzThread thread;
  g_assert_true(gh_buzz_wire_thread(direct, &thread));
  g_assert_cmpstr(thread.root, ==, ROOT);
  g_assert_cmpstr(thread.parent, ==, ROOT);
  g_assert_false(thread.broadcast);
  g_autoptr(NostrEvent) nested = fixture(GH_BUZZ_KIND_FORUM_COMMENT, "reply",
    "[" H ",[\"E\",\"" PARENT "\",\"\",\"root\"],[\"e\",\"" ROOT_UP "\",\"\",\"RoOt\"],[\"e\",\"" PARENT "\",\"\",\"REPLY\"],"
    "[\"broadcast\",\"1\"]]");
  g_assert_true(gh_buzz_wire_thread(nested, &thread));
  g_assert_cmpstr(thread.root, ==, ROOT);
  g_assert_cmpstr(thread.parent, ==, PARENT);
  g_assert_true(thread.broadcast);
  g_autoptr(NostrTags) built = gh_buzz_wire_thread_tags(ROOT_UP, PARENT, TRUE);
  assert_tags(built, "[[\"e\",\"" ROOT "\",\"\",\"root\"],"
                    "[\"e\",\"" PARENT "\",\"\",\"reply\"],[\"broadcast\",\"1\"]]");
  g_autoptr(NostrEvent) quote = fixture(NOSTR_KIND_SIMPLE_GROUP_CHAT_MESSAGE, "quote",
    "[[\"q\",\"" ROOT "\"],[\"e\",\"" PARENT "\"],[\"broadcast\",\"true\"]]");
  g_assert_true(gh_buzz_wire_thread(quote, &thread));
  g_assert_cmpstr(thread.parent, ==, "");
  g_assert_false(thread.broadcast);
  nostr_tags_append(nostr_event_get_tags(nested), nostr_tag_new("e", ROOT, "", "reply", NULL));
  g_assert_false(gh_buzz_wire_thread(nested, &thread));
  g_assert_null(gh_buzz_wire_thread_tags("bad", PARENT, FALSE));
}

static void
test_edit_rich(void)
{
  /* SDK builders.rs:467-490; relay ingest.rs:1549-1600; effective-message-edits.md.
   * The renderer's string projection: buzz-app useSearchMessages.ts:52-73.
   * Ingest's 40002 routing is not a validator for this client-side schema. */
  g_autoptr(NostrEvent) edit = fixture(GH_BUZZ_KIND_EDIT, "full replacement",
    "[" H ",[\"e\",\"bad\"],[\"E\",\"" PARENT "\"],[\"e\",\"" ROOT_UP "\"],[\"imeta\",\"url /media/a.png\"]]");
  GhBuzzEdit parsed;
  g_assert_true(gh_buzz_wire_edit(edit, &parsed));
  g_assert_cmpstr(parsed.target, ==, ROOT);
  g_assert_cmpstr(parsed.body, ==, "full replacement");
  g_autoptr(NostrEvent) empty = gh_buzz_wire_build_edit(CHANNEL, ROOT_UP, "", NULL);
  g_assert_true(gh_buzz_wire_edit(empty, &parsed));
  g_assert_cmpstr(parsed.body, ==, "");
  assert_tags(nostr_event_get_tags(empty), "[" H ",[\"e\",\"" ROOT "\"]]");
  g_autoptr(NostrEvent) copied = gh_buzz_wire_build_edit(CHANNEL, ROOT, "body", nostr_event_get_tags(edit));
  assert_tags(nostr_event_get_tags(copied), "[" H ",[\"e\",\"" ROOT "\"],[\"imeta\",\"url /media/a.png\"]]");
  g_autofree gchar *oversize = g_strnfill(65537, 'x');
  g_assert_null(gh_buzz_wire_build_edit(CHANNEL, ROOT, oversize, NULL));
  nostr_event_set_content(edit, oversize);
  g_assert_false(gh_buzz_wire_edit(edit, &parsed));

  g_autoptr(NostrEvent) rich = fixture(GH_BUZZ_KIND_RICH,
    "{\"content\":\"<img> https://nos.lol/\"}", "[" H "]");
  g_assert_true(gh_buzz_wire_editable(rich));
  g_autofree gchar *text = gh_buzz_wire_rich_text(rich);
  g_assert_cmpstr(text, ==, "<img> https://nos.lol/");
  nostr_event_set_content(rich, "{\"content\":\"text\",\"unknown\":true}");
  g_assert_false(gh_buzz_wire_editable(rich));
  const gchar *invalid[] = { "[\"text\"]", "{\"content\":13}", "{\"content\":\"hi\\u0000tail\"}",
    "{\"content\":\"good\",\"content\":\"bad\"}", "{\"content\":\"ok\"} tail" };
  for (gsize i = 0; i < G_N_ELEMENTS(invalid); i++) {
    nostr_event_set_content(rich, invalid[i]);
    g_assert_null(gh_buzz_wire_rich_text(rich));
  }
}

static void
test_ephemeral_forum(void)
{
  /* SDK builders.rs:2143-2155 and 547-562; relay event.rs:1080-1095,
   * 1307-1335; ingest.rs:1604-1639. */
  g_autoptr(NostrEvent) presence = fixture(GH_BUZZ_KIND_PRESENCE, "away", "[[\"status\",\"away\"]]");
  g_autofree gchar *away = gh_buzz_wire_presence(presence);
  g_assert_cmpstr(away, ==, "away");
  nostr_event_set_content(presence, "working <not markup>");
  g_autofree gchar *custom = gh_buzz_wire_presence(presence);
  g_assert_cmpstr(custom, ==, "working <not markup>");
  nostr_event_set_content(presence, "offline");
  g_autofree gchar *offline = gh_buzz_wire_presence(presence);
  g_assert_cmpstr(offline, ==, "offline");
  nostr_event_set_content(presence, "{\"status\":\"offline\"}");
  g_autofree gchar *legacy = gh_buzz_wire_presence(presence);
  g_assert_cmpstr(legacy, ==, "offline");
  g_autofree gchar *prefix = g_strnfill(127, 'x');
  g_autofree gchar *long_status = g_strconcat(prefix, "é", NULL);
  nostr_event_set_content(presence, long_status);
  g_autofree gchar *capped = gh_buzz_wire_presence(presence);
  g_assert_cmpstr(capped, ==, prefix);
  nostr_event_set_tags(presence, nostr_tags_new(1, nostr_tag_new("h", NULL)));
  g_assert_null(gh_buzz_wire_presence(presence));
  g_autoptr(NostrEvent) typing = gh_buzz_wire_typing(CHANNEL, ROOT, ROOT);
  g_assert_nonnull(typing);
  g_assert_cmpint(nostr_event_get_kind(typing), ==, GH_BUZZ_KIND_TYPING);
  g_assert_cmpstr(nostr_event_get_content(typing), ==, "");
  assert_tags(nostr_event_get_tags(typing), "[" H ",[\"e\",\"" ROOT "\",\"\",\"reply\"]]");
  g_assert_null(gh_buzz_wire_typing(CHANNEL, ROOT, NULL));
  g_autoptr(NostrEvent) vote = fixture(GH_BUZZ_KIND_FORUM_VOTE, "-", "[" H ",[\"e\",\"" ROOT "\"]]");
  gchar target[65];
  gint direction;
  g_assert_true(gh_buzz_wire_vote(vote, target, &direction));
  g_assert_cmpstr(target, ==, ROOT);
  g_assert_cmpint(direction, ==, -1);
  nostr_event_set_content(vote, "");
  g_assert_false(gh_buzz_wire_vote(vote, target, &direction));
}

static void
test_invite_policy(void)
{
  /* Relay api/invites.rs:140-174,248-274,635-643,719-724; api/mod.rs:26. */
  GhBuzzPolicy policy = { 0 };
  g_assert_true(gh_buzz_wire_join_policy("{}", &policy));
  g_assert_null(policy.version);
  g_assert_true(gh_buzz_wire_join_policy("{\"policy\":{\"terms_markdown\":\"Terms\","
    "\"privacy_markdown\":\"Privacy\",\"age_attestation_required\":true,\"version\":\"v1\"}}", &policy));
  g_assert_true(policy.age_required);
  g_assert_cmpstr(policy.terms, ==, "Terms");
  g_autofree gchar *accept = gh_buzz_wire_accept_policy("v2.fixture", policy.version, TRUE);
  g_assert_cmpstr(accept, ==, "{\"code\":\"v2.fixture\",\"policy_version\":\"v1\",\"age_confirmed\":true}");
  gh_buzz_policy_clear(&policy);
  /* config.rs:77-86 uses Option<String>; unset documents serialize as null. */
  g_assert_true(gh_buzz_wire_join_policy("{\"policy\":{\"terms_markdown\":null,"
    "\"privacy_markdown\":\"Privacy\",\"age_attestation_required\":false,\"version\":\"v2\"}}", &policy));
  g_assert_null(policy.terms);
  g_assert_cmpstr(policy.privacy, ==, "Privacy");
  g_assert_cmpstr(policy.version, ==, "v2");
  gh_buzz_policy_clear(&policy);
  g_assert_false(gh_buzz_wire_join_policy("{\"policy\":null}", &policy));
  g_assert_false(gh_buzz_wire_join_policy("{\"policy\":{\"version\":\"v1\"}}", &policy));
  g_autofree gchar *receipt = gh_buzz_wire_policy_receipt("{\"receipt\":\"fixture-receipt\"}");
  g_assert_cmpstr(receipt, ==, "fixture-receipt");
  g_assert_null(gh_buzz_wire_policy_receipt("{\"error\":\"join_policy_not_configured\"}"));
  g_autofree gchar *claim = gh_buzz_wire_claim("v2.fixture", receipt);
  g_assert_cmpstr(claim, ==, "{\"code\":\"v2.fixture\",\"policy_receipt\":\"fixture-receipt\"}");
  gboolean already = FALSE;
  g_assert_true(gh_buzz_wire_claim_result("{\"status\":\"already_member\"}", &already));
  g_assert_true(already);
  g_assert_false(gh_buzz_wire_claim_result("{\"status\":\"accepted\"}", NULL));
}

static void
test_workflow_and_read_intents(void)
{
  /* SDK builders.rs:2033-2060; command_executor.rs:1219-1263,
   * 1424-1453 and 1536ff. The executor still has a TODO for emitting 46010;
   * don't infer that a hash or approver on an arbitrary event grants action.
   * The NIP-98 caller signs the exact encoded path and query (buzz_v1/auth.rs:99-102). */
  g_autoptr(NostrEvent) trigger = gh_buzz_wire_workflow_trigger(CHANNEL);
  g_assert_nonnull(trigger);
  g_assert_cmpint(nostr_event_get_kind(trigger), ==, GH_BUZZ_KIND_WORKFLOW_TRIGGER);
  assert_tags(nostr_event_get_tags(trigger), "[[\"d\",\"" CHANNEL "\"]]");
  g_assert_null(gh_buzz_wire_workflow_trigger(ROOT));
  g_autoptr(NostrEvent) deny = gh_buzz_wire_workflow_approval(ROOT_UP, FALSE, "no");
  g_assert_nonnull(deny);
  g_assert_cmpint(nostr_event_get_kind(deny), ==, GH_BUZZ_KIND_APPROVAL_DENY);
  g_assert_cmpstr(nostr_event_get_content(deny), ==, "no");
  assert_tags(nostr_event_get_tags(deny), "[[\"d\",\"" ROOT "\"]]");
  g_assert_null(gh_buzz_wire_workflow_approval(CHANNEL, TRUE, NULL));

  const GhBuzzReadIntent intents[] = { { CHANNEL, NULL, ROOT }, { CHANNEL, ROOT_UP, PARENT } };
  g_autofree gchar *wire = gh_buzz_wire_mark_through(intents, G_N_ELEMENTS(intents));
  g_assert_cmpstr(wire, ==, "{\"intents\":[{\"type\":\"mark_through\",\"target\":{\"channel_id\":\""
    CHANNEL "\"},\"message_id\":\"" ROOT "\"},{\"type\":\"mark_through\",\"target\":{\"channel_id\":\""
    CHANNEL "\",\"root_id\":\"" ROOT "\"},\"message_id\":\"" PARENT "\"}]}");
  const GhBuzzReadIntent malformed = { CHANNEL, "", ROOT };
  g_assert_null(gh_buzz_wire_mark_through(&malformed, 1));
  g_assert_null(gh_buzz_wire_mark_through(intents, 0));
}

static void
test_structured_responses(void)
{
  /* invites.rs:512-530; invites/manage.rs:110-127,185-192;
   * side_effects.rs:2118-2142 (only nonempty result lists emitted);
   * nip11.rs:108-121; buzz_v1/handlers.rs:159-215;
   * buzz-cli client.rs:20-43; docs/effective-message-edits.md:22-31. */
  /* ingest.rs:3301-3308 emits OK true with an empty message for each
   * relay-admin kind. In particular 9033 updates the icon, not the roster. */
  const int admin[] = { GH_BUZZ_KIND_RELAY_ADD, GH_BUZZ_KIND_RELAY_REMOVE,
                        GH_BUZZ_KIND_RELAY_ROLE, GH_BUZZ_KIND_RELAY_ICON };
  for (gsize i = 0; i < G_N_ELEMENTS(admin); i++) {
    g_assert_true(gh_buzz_wire_admin_ok(admin[i], TRUE, ""));
    g_assert_false(gh_buzz_wire_admin_ok(admin[i], FALSE, ""));
    g_assert_false(gh_buzz_wire_admin_ok(admin[i], TRUE, "response:{}"));
  }
  const struct { GhBuzzJsonShape shape; const gchar *ok, *bad; } cases[] = {
    { GH_BUZZ_JSON_API_ERROR, "{\"error\":\"join_policy_not_configured\"}", "{\"error\":[]}" },
    { GH_BUZZ_JSON_INVITE_MINT, "{\"invite_id\":\"" CHANNEL "\",\"code\":\"v2.fixture\","
      "\"url\":\"https://nos.lol/invite/v2.fixture\",\"expires_at\":null,\"max_uses\":2,\"uses_remaining\":2}",
      "{\"invite_id\":\"bad\",\"code\":\"v2.fixture\"}" },
    { GH_BUZZ_JSON_INVITE_LIST, "{\"invites\":[{\"id\":\"" CHANNEL "\",\"created_by\":\"" ROOT
      "\",\"created_at\":1700000000,\"expires_at\":null,\"max_uses\":null,\"use_count\":0,"
      "\"revoked_at\":null,\"status\":\"active\"}],\"next_before\":null}", "{\"invites\":[null],\"next_before\":null}" },
    { GH_BUZZ_JSON_INVITE_REVOKE, "{\"id\":\"" CHANNEL "\",\"revoked_at\":1700000000}", "{\"revoked\":true}" },
    { GH_BUZZ_JSON_MEMBER_RESULTS, "members: {\"added\":[\"" ROOT "\"],\"rejected\":["
      "{\"reason\":\"refused\",\"pubkeys\":[\"" PARENT "\"]}]}",
      "members: {\"added\":[\"" ROOT "\"],\"updated\":[\"" ROOT_UP "\"]}" },
    { GH_BUZZ_JSON_READ_CAPABILITY, "{\"version\":1,\"base_path\":\"/buzz/v1\","
      "\"retention_seconds\":2592000,\"max_channels\":20,\"max_intents\":100,\"eligible_kinds\":[9,40002,45001,45003]}",
      "{\"version\":1,\"base_path\":\"//evil.example\",\"retention_seconds\":2592000,"
      "\"max_channels\":20,\"max_intents\":100,\"eligible_kinds\":[9,40002,45001,45003]}" },
    { GH_BUZZ_JSON_SIDEBAR, "{\"channels\":[{\"channel_id\":\"" CHANNEL "\",\"unread\":true,\"mentions\":1,"
      "\"read_through_id\":null,\"latest_id\":\"" ROOT "\",\"threads\":[{\"root_id\":\"" ROOT "\","
      "\"unread\":true,\"mentions\":1,\"read_through_id\":null,\"latest_id\":\"" PARENT "\"}]}],"
      "\"next_cursor\":null,\"future_extension\":2}",
      "{\"channels\":[],\"next_cursor\":2}" },
    { GH_BUZZ_JSON_READ_OUTCOMES, "{\"outcomes\":[{\"status\":\"applied\"},{\"status\":\"unknown\",\"retryable\":true}],\"channels\":[]}",
      "{\"outcomes\":[{\"status\":\"unrecognized\"}]}" },
    { GH_BUZZ_JSON_MEDIA, "{\"url\":\"https://nos.lol/media/" ROOT ".png\",\"sha256\":\"" ROOT "\","
      "\"size\":123,\"type\":\"image/png\",\"uploaded\":1700000000}",
      "{\"url\":\"/media/bad\",\"sha256\":\"bad\",\"size\":-1,\"type\":\"image/png\",\"uploaded\":1700000000}" },
    { GH_BUZZ_JSON_EFFECTIVE_EDIT, "{\"effective_edit\":1,\"original\":{\"kind\":9},\"edit\":null}",
      "[{\"kind\":9}]" },
  };
  for (gsize i = 0; i < G_N_ELEMENTS(cases); i++) {
    g_test_message("response shape %d", cases[i].shape);
    g_assert_true(gh_buzz_wire_json_shape(cases[i].shape, cases[i].ok));
    g_assert_false(gh_buzz_wire_json_shape(cases[i].shape, cases[i].bad));
  }
}

int
main(int argc, char **argv)
{
  g_test_init(&argc, &argv, NULL);
  g_test_add_func("/buzz/wire/auth", test_auth);
  g_test_add_func("/buzz/wire/snapshots", test_snapshots);
  g_test_add_func("/buzz/wire/dm", test_dm);
  g_test_add_func("/buzz/wire/threads", test_threads);
  g_test_add_func("/buzz/wire/edit-rich", test_edit_rich);
  g_test_add_func("/buzz/wire/ephemeral-forum", test_ephemeral_forum);
  g_test_add_func("/buzz/wire/invite-policy", test_invite_policy);
  g_test_add_func("/buzz/wire/structured-responses", test_structured_responses);
  g_test_add_func("/buzz/wire/workflow-and-read-intents", test_workflow_and_read_intents);
  return g_test_run();
}
