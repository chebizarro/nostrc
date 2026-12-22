#include "agent-activity-fixture.h"
#include "fake-gtk-notifications.h"
#include "gh-agent-live-inbox.h"
#include "gh-dm-inbox.h"
#include "gh-nip17-inbox.h"
#include "gh-notifier.h"
#include "gh-store-conversations.h"
#include "gh-nip46-session.h"
#include "gh-test-signer.h"
#ifdef GH_LIVE_TEST_CALLS
#include "gh-call-signalling.h"
#include "gh-inbox-lookup.h"
#endif
#include <glib/gstdio.h>
#include <nostr/nip59/nip59.h>
#include <nostr-tag.h>
#include <sqlite3.h>

#define DISCOVERY "wss://live-discovery.test.invalid"
#define INBOX_A "wss://live-a.test.invalid"
#define INBOX_B "wss://live-b.test.invalid"
#define BUNKER "wss://live-bunker.test.invalid"
#define CANARY "private-reasoning-not-a-notification-27456"
#define ROOT_TEXT "Checking build inputs."
#define NOW (G_GINT64_CONSTANT(1797782433) * G_USEC_PER_SEC)

#define DRAIN() while (g_main_context_iteration(NULL, FALSE)) {}

typedef struct {
  GhRelayScope *scope;
  gchar *url, *filter, *auth_id;
  guint retries;
  gboolean closed;
} Req;

typedef struct {
  GhTestBus bus;
  GhTestSigner signer;
  GSettings *settings;
  GhAccountController *accounts;
  GhAccountRelays *relays;
  GhAgentLiveInbox *inbox;
  GhClock *clock;
  GPtrArray *reqs;
  JsonParser *vectors;
  gchar *account, *author, *room;
  guint64 generation;
  guint list_serial;
} Fixture;

static GLogWriterOutput
check_log(GLogLevelFlags level, const GLogField *fields, gsize count, gpointer data)
{
  (void)data;
  for (gsize i = 0; i < count; i++) {
    if (fields[i].value && fields[i].length != 0) {
      g_assert_null(g_strstr_len(fields[i].value, fields[i].length, CANARY));
      g_assert_null(g_strstr_len(fields[i].value, fields[i].length, ROOT_TEXT));
    }
  }
  return g_log_writer_default(level, fields, count, NULL);
}

static void
req_free(gpointer data)
{
  Req *r = data;
  gh_relay_scope_unref(r->scope);
  g_free(r->url);
  g_free(r->filter);
  g_free(r->auth_id);
  g_free(r);
}

static gpointer
open_req(GhRelayScope *scope, const gchar *url, const NostrFilters *filters,
         gpointer data, GError **error)
{
  (void)error;
  Fixture *f = data;
  g_assert_cmpuint(filters->count, ==, 1);
  Req *r = g_new0(Req, 1);
  r->scope = gh_relay_scope_ref(scope);
  r->url = g_strdup(url);
  r->filter = nostr_filter_serialize_compact(&filters->filters[0]);
  g_ptr_array_add(f->reqs, r);
  return r;
}

static void
close_req(gpointer handle, gpointer data)
{
  (void)data;
  ((Req *)handle)->closed = TRUE;
}

static gboolean
send_auth(gpointer handle, const gchar *json, gpointer data, GError **error)
{
  (void)error;
  Fixture *f = data;
  Req *r = handle;
  NostrEvent *event = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_signed(event, json, NULL), ==, NOSTR_EVENT_VALIDATION_OK);
  g_assert_cmpint(nostr_event_validate(event, NULL), ==, NOSTR_EVENT_VALIDATION_OK);
  g_assert_cmpint(nostr_event_get_kind(event), ==, 22242);
  g_assert_cmpstr(nostr_event_get_pubkey(event), ==, f->account);
  g_free(r->auth_id);
  r->auth_id = g_strdup(event->id);
  nostr_event_free(event);
  return TRUE;
}

static void
retry_req(gpointer handle, gpointer data)
{
  (void)data;
  ((Req *)handle)->retries++;
}

static const GhRelayTransport transport = { open_req, close_req };
static const GhRelayAuthTransport auth_transport = { send_auth, retry_req };

static Req *
find_req(Fixture *f, const gchar *url, const gchar *filter_part)
{
  for (guint i = f->reqs->len; i > 0; i--) {
    Req *r = f->reqs->pdata[i - 1];
    if (!r->closed && !g_strcmp0(r->url, url) && (!filter_part || strstr(r->filter, filter_part)))
      return r;
  }
  return NULL;
}

static Req *
live_req(Fixture *f, const gchar *url)
{
  Req *r = find_req(f, url, "\"limit\":0");
  g_assert_nonnull(r);
  g_autofree gchar *expected = g_strdup_printf("{\"kinds\":[21059],\"#p\":[\"%s\"],\"limit\":0}", f->account);
  g_autoptr(JsonParser) a = json_parser_new();
  g_autoptr(JsonParser) b = json_parser_new();
  g_assert_true(json_parser_load_from_data(a, r->filter, -1, NULL));
  g_assert_true(json_parser_load_from_data(b, expected, -1, NULL));
  g_assert_true(json_node_equal(json_parser_get_root(a), json_parser_get_root(b)));
  return r;
}

static void
publish_list(Fixture *f, guint key)
{
  Req *r = find_req(f, DISCOVERY, NULL);
  g_assert_nonnull(r);
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, 10050);
  nostr_event_set_created_at(event, gh_clock_get_unix(f->clock) + ++f->list_serial);
  nostr_event_set_content(event, "");
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("relay", INBOX_A, NULL));
  nostr_tags_append(tags, nostr_tag_new("relay", INBOX_B, NULL));
  nostr_event_set_tags(event, tags);
  g_assert_cmpint(nostr_event_sign(event, gh_test_secret[key]), ==, 0);
  g_autofree gchar *json = nostr_event_serialize_compact(event);
  nostr_event_free(event);
  gh_relay_scope_event(r->scope, r->url, json);
  gh_relay_scope_eose(r->scope, r->url);
}

static GPtrArray *
list_keys(gpointer data, GError **error)
{
  (void)data;
  (void)error;
  GPtrArray *items = g_ptr_array_new_with_free_func((GDestroyNotify)gh_identity_info_free);
  for (guint key = 1; key <= 3; key++) {
    GhIdentityInfo *info = g_new0(GhIdentityInfo, 1);
    info->npub = gh_test_npub(key);
    g_ptr_array_add(items, info);
  }
  return items;
}

static gboolean
listed(gpointer data)
{
  return !gh_account_controller_is_listing(data);
}

static gint64
fake_now(gpointer data)
{
  return gh_clock_get_real_time(((Fixture *)data)->clock);
}

static void
fixture_up(Fixture *f, gconstpointer data)
{
  (void)data;
  gh_test_bus_up(&f->bus);
  gh_test_signer_up(&f->bus, &f->signer);
  f->clock = gh_clock_new_fake(NOW);
  f->reqs = g_ptr_array_new_with_free_func(req_free);
  f->vectors = activity_fixture();
  f->account = gh_test_pub(2);
  f->author = gh_test_pub(1);
  f->room = g_strjoin(",", f->author, f->account, NULL);
  f->settings = g_settings_new("org.nostr.Groundhog");
  const gchar *sources[] = { DISCOVERY, NULL };
  g_settings_set_strv(f->settings, "discovery-relays", sources);
  g_settings_set_string(f->settings, "signer-method", "auto");
  g_settings_set_int(f->settings, "backend-migration-version", 1);
  g_settings_set_string(f->settings, "current-backend", "grotto");
  g_settings_set_boolean(f->settings, "private-agent-activity", TRUE);
  g_autofree gchar *npub = gh_test_npub(2);
  g_settings_set_string(f->settings, "current-npub", npub);
  f->accounts = gh_account_controller_new_full(f->settings, f->bus.client, list_keys, NULL);
  gh_test_spin_until(listed, f->accounts);
  g_assert_true(gh_account_controller_can_call_signer(f->accounts));
  f->relays = gh_account_relays_new(f->accounts, f->settings, &transport, f);
  publish_list(f, 2);
  GhAgentLiveInboxOptions options = { &transport, &auth_transport, fake_now, f };
  f->inbox = gh_agent_live_inbox_new(f->accounts, f->relays, &options);
  f->generation = gh_account_controller_get_generation(f->accounts);
  gh_agent_live_inbox_bind(f->inbox, f->generation, TRUE);
}

static void
fixture_down(Fixture *f, gconstpointer data)
{
  (void)data;
  gh_agent_live_inbox_bind(f->inbox, 0, FALSE);
  gh_test_release(f->inbox);
  gh_test_release(f->relays);
  gh_test_release(f->accounts);
  GhTestSenders check = { &f->bus, &f->signer };
  gh_test_spin_until(gh_test_signer_senders_closed, &check);
  gh_test_signer_down(&f->bus, &f->signer);
  g_ptr_array_unref(f->reqs);
  g_object_unref(f->settings);
  g_object_unref(f->vectors);
  gh_clock_unref(f->clock);
  g_free(f->account);
  g_free(f->author);
  g_free(f->room);
  gh_test_bus_down(&f->bus);
}

static void
assert_mode(Fixture *f, GhAgentActivityMode mode)
{
  gboolean enabled = g_settings_get_boolean(f->settings, "private-agent-activity");
  g_assert_cmpint(gh_agent_live_inbox_get_mode(f->inbox, f->generation, enabled), ==, mode);
  gboolean healthy = FALSE;
  g_object_get(f->inbox, "healthy", &healthy, NULL);
  g_assert_cmpint(healthy, ==, mode == GH_AGENT_ACTIVITY_SUMMARY_LIVE);
}

static void
eose(Req *r)
{
  gh_relay_scope_eose(r->scope, r->url);
}

static void
notice(Req *r, GhRelayNotice what, const gchar *detail)
{
  gh_relay_scope_notice(r->scope, r->url, what, NULL, FALSE, detail);
}

typedef struct {
  guint vector; /* index in the summary+live attempt; 2 = root, 5 = end */
  const gchar *root, *content, *fields, *state, *version;
  gint64 at_offset;
  guint outer, sender, receiver;
  const gchar *until; /* NULL keeps fixture, "" removes it */
  gboolean duplicate_until;
} Wire;

static JsonArray *
copy_tag(JsonArray *tag, const gchar *replacement)
{
  JsonArray *out = json_array_new();
  for (guint j = 0; j < json_array_get_length(tag); j++)
    json_array_add_string_element(out, j == 1 && replacement ? replacement :
      json_array_get_string_element(tag, j));
  return out;
}

static gchar *
wrap_vector(Fixture *f, Wire w, gchar **id)
{
  JsonObject *vector = json_array_get_object_element(activity_vectors(f->vectors, 1), w.vector);
  JsonObject *base = activity_rumor(vector);
  g_autofree gchar *sender = gh_test_pub(w.sender ? w.sender : 1);
  g_autofree gchar *receiver = gh_test_pub(w.receiver ? w.receiver : 2);
  g_autoptr(JsonObject) obj = json_object_new();
  json_object_set_string_member(obj, "pubkey", sender);
  json_object_set_int_member(obj, "kind", json_object_get_int_member(base, "kind"));
  gint64 created = json_object_get_int_member(base, "created_at") + w.at_offset;
  json_object_set_int_member(obj, "created_at", created);
  json_object_set_string_member(obj, "content", w.content ? w.content :
    json_object_get_string_member(base, "content"));
  JsonArray *tags = json_array_new();
  JsonArray *old = json_object_get_array_member(base, "tags");
  for (guint i = 0; i < json_array_get_length(old); i++) {
    JsonArray *tag = json_array_get_array_element(old, i);
    const gchar *name = json_array_get_string_element(tag, 0);
    const gchar *replacement = NULL;
    if (g_str_equal(name, "p")) replacement = receiver;
    if (g_str_equal(name, "e")) replacement = w.root;
    if (g_str_equal(name, "state")) replacement = w.state;
    if (g_str_equal(name, "v")) replacement = w.version;
    if (g_str_equal(name, "fields")) replacement = w.fields;
    if (g_str_equal(name, "live_until")) {
      if (w.until && !*w.until) continue;
      replacement = w.until;
      if (w.duplicate_until) json_array_add_array_element(tags, copy_tag(tag, replacement));
    }
    json_array_add_array_element(tags, copy_tag(tag, replacement));
  }
  json_object_set_array_member(obj, "tags", tags);
  g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
  json_node_set_object(node, obj);
  g_autofree gchar *unsigned_json = json_to_string(node, FALSE);
  NostrEvent *rumor = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_unsigned(rumor, unsigned_json, NULL), ==, NOSTR_EVENT_VALIDATION_OK);
  rumor->id = nostr_event_get_id(rumor);
  if (id) *id = g_strdup(rumor->id);
  g_autofree gchar *plain = nostr_event_serialize_compact(rumor);
  nostr_event_free(rumor);
  guint8 sk[32], pk[32], ephemeral[32];
  const gchar *secret = gh_test_secret[w.sender ? w.sender : 1];
  g_assert_true(nostr_hex2bin(sk, secret, sizeof sk));
  g_assert_true(nostr_hex2bin(pk, receiver, sizeof pk));
  g_assert_true(nostr_hex2bin(ephemeral, gh_test_secret[4], sizeof ephemeral));
  g_autofree gchar *cipher = NULL;
  g_assert_cmpint(nostr_nip44_encrypt_v2(sk, pk, (const guint8 *)plain, strlen(plain), &cipher), ==, 0);
  NostrEvent *seal = nostr_event_new();
  nostr_event_set_kind(seal, 13);
  nostr_event_set_content(seal, cipher);
  nostr_event_set_created_at(seal, created);
  nostr_event_set_tags(seal, nostr_tags_new(0));
  g_assert_cmpint(nostr_event_sign(seal, secret), ==, 0);
  NostrEvent *wrap = nostr_nip59_wrap_with_key(seal, receiver, ephemeral);
  g_assert_nonnull(wrap);
  nostr_event_free(seal);
  nostr_event_set_kind(wrap, w.outer ? w.outer : 21059);
  g_assert_cmpint(nostr_event_sign(wrap, gh_test_secret[4]), ==, 0);
  gchar *out = nostr_event_serialize_compact(wrap);
  nostr_event_free(wrap);
  return out;
}

static void
deliver(Req *r, const gchar *json)
{
  gh_relay_scope_event(r->scope, r->url, json);
}

static void
send_vector(Fixture *f, Req *r, Wire w, gchar **id)
{
  g_autofree gchar *json = wrap_vector(f, w, id);
  deliver(r, json);
}

typedef struct { GListModel *feed; guint count; } WaitCount;

static gboolean
feed_count(gpointer data)
{
  WaitCount *wait = data;
  return g_list_model_get_n_items(wait->feed) == wait->count;
}

static void
wait_for_count(GListModel *feed, guint count)
{
  WaitCount wait = { feed, count };
  gh_test_spin_until(feed_count, &wait);
}

static void
test_vectors(Fixture *f, gconstpointer data)
{
  (void)data;
  Req *a = live_req(f, INBOX_A);
  Req *b = live_req(f, INBOX_B);
  g_assert_true(a->scope != b->scope);
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY);
  g_autoptr(GListModel) feed = gh_agent_live_inbox_get_room_feed(f->inbox, f->room);
  guint calls = f->signer.methods->len;
  g_autofree gchar *root = NULL;
  g_autofree gchar *raw = wrap_vector(f, (Wire){ .vector = 2 }, &root);
  deliver(a, raw);
  gh_test_signer_assert_no_calls_since(&f->signer, calls);
  eose(b);
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY_LIVE);
  deliver(b, raw); /* identical pre-EOSE receipt on A does not suppress B */
  wait_for_count(feed, 1);
  g_autoptr(GhAgentActivityItem) first = g_list_model_get_item(feed, 0);
  const GhAgentActivityPresentation *p = gh_agent_activity_item_get_presentation(first);
  g_assert_cmpstr(p->fallback, ==, ROOT_TEXT);
  g_assert_false(p->provisional);
  g_assert_cmpint(p->live_deadline, ==, NOW + 5 * G_USEC_PER_SEC);
  send_vector(f, b, (Wire){ .vector = 5, .root = root }, NULL); /* frozen done fixture */
  wait_for_count(feed, 0);
  g_assert_null(gh_agent_activity_item_get_presentation(first));

  /* Provisional v=3, then the v=1 root supplies the authoritative placement.
   * A second segment in the same turn starts at v=1 independently. */
  g_autofree gchar *segment = NULL;
  g_autofree gchar *anchor = wrap_vector(f, (Wire){ .vector = 2, .at_offset = 1 }, &segment);
  send_vector(f, b, (Wire){ .vector = 5, .root = segment, .version = "3", .state = "running",
    .content = CANARY, .until = "1797782600" }, NULL);
  wait_for_count(feed, 1);
  g_autoptr(GhAgentActivityItem) provisional = g_list_model_get_item(feed, 0);
  p = gh_agent_activity_item_get_presentation(provisional);
  g_assert_true(p->provisional);
  g_assert_cmpint(p->live_deadline, ==, NOW + 15 * G_USEC_PER_SEC);
  deliver(b, anchor);
  g_autofree gchar *second_id = NULL;
  send_vector(f, b, (Wire){ .vector = 2, .at_offset = 2, .content = "Second segment",
    .until = "1797782600" }, &second_id);
  wait_for_count(feed, 2); /* receipt barrier for the preceding root */
  g_autoptr(GhAgentActivityItem) same = g_list_model_get_item(feed, 0);
  g_assert_true(same == provisional);
  p = gh_agent_activity_item_get_presentation(same);
  g_assert_cmpstr(p->fallback, ==, CANARY);
  g_assert_false(p->provisional);
  g_assert_cmpstr(p->anchor_id, ==, segment);
  send_vector(f, b, (Wire){ .vector = 5, .root = segment, .version = "4" }, NULL);
  wait_for_count(feed, 1);
  g_assert_null(gh_agent_activity_item_get_presentation(provisional));
  g_autoptr(GhAgentActivityItem) second = g_list_model_get_item(feed, 0);
  g_assert_cmpstr(gh_agent_activity_item_get_root_id(second), ==, second_id);
  send_vector(f, b, (Wire){ .vector = 5, .root = segment, .version = "2", .state = "running",
    .content = CANARY }, NULL);
  /* An accepted barrier proves the lower-ranked distinct rumor did not
   * resurrect the completed segment. This item hits the wire TTL first. */
  send_vector(f, b, (Wire){ .vector = 2, .at_offset = 3 }, NULL);
  wait_for_count(feed, 2);
  g_assert_cmpstr(gh_agent_activity_item_get_root_id(second), ==, second_id);
  gh_clock_fake_advance(f->clock, 5 * G_USEC_PER_SEC);
  DRAIN();
  g_assert_cmpuint(g_list_model_get_n_items(feed), ==, 1);
  gh_clock_fake_set_real_time(f->clock, NOW + 15 * G_USEC_PER_SEC);
  DRAIN();
  g_assert_cmpuint(g_list_model_get_n_items(feed), ==, 0);
  g_assert_null(gh_agent_activity_item_get_presentation(second));
}

typedef struct { gboolean done; GhAgentActivityEvent *event; GError *error; } Unwrap;
static void
unwrap_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  Unwrap *u = data;
  u->event = gh_nip17_unwrap_live_finish(result, &u->error);
  u->done = TRUE;
}

static gboolean
unwrap_finished(gpointer data)
{
  return ((Unwrap *)data)->done;
}

static void
test_validation(Fixture *f, gconstpointer data)
{
  (void)data;
  const Wire invalid[] = {
    { .vector = 2, .outer = 1059 },
    { .vector = 0 }, /* turn */
    { .vector = 1 }, /* tool */
    { .vector = 4 }, /* plan */
    { .vector = 2, .sender = 2 },
    { .vector = 2, .receiver = 3 },
    { .vector = 2, .until = "" },
    { .vector = 2, .duplicate_until = TRUE },
    { .vector = 2, .until = "01797782438" },
    { .vector = 5, .content = CANARY },
  };
  for (guint i = 0; i < G_N_ELEMENTS(invalid); i++) {
    g_autofree gchar *wrap = wrap_vector(f, invalid[i], NULL);
    Unwrap u = { 0 };
    gh_nip17_unwrap_live_async(f->accounts, wrap, NULL, unwrap_done, &u);
    gh_test_spin_until(unwrap_finished, &u);
    g_assert_null(u.event);
    g_assert_nonnull(u.error);
    g_clear_error(&u.error);
  }
  Req *a = live_req(f, INBOX_A);
  eose(a);
  g_autoptr(GListModel) feed = gh_agent_live_inbox_get_room_feed(f->inbox, f->room);
  send_vector(f, a, (Wire){ .vector = 2, .until = "1797782433", .content = CANARY }, NULL);
  send_vector(f, a, (Wire){ .vector = 2 }, NULL);
  wait_for_count(feed, 1);
  g_autoptr(GhAgentActivityItem) item = g_list_model_get_item(feed, 0);
  g_assert_cmpstr(gh_agent_activity_item_get_presentation(item)->fallback, ==, ROOT_TEXT);
}

static gboolean
auth_sent(gpointer data)
{
  return ((Req *)data)->auth_id != NULL;
}

static gboolean
retried(gpointer data)
{
  return ((Req *)data)->retries > 0;
}

static void
test_readiness(Fixture *f, gconstpointer data)
{
  (void)data;
  Req *a = live_req(f, INBOX_A);
  guint opens = f->reqs->len;
  eose(a);
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY_LIVE);
  gh_relay_scope_auth_challenge(a->scope, a->url, "fixture-auth");
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY_LIVE);
  notice(a, GH_RELAY_NOTICE_CLOSED, "auth-required: fixture");
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY); /* even while CLOSED is held by AUTH */
  eose(a);
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY);
  gh_test_spin_until(auth_sent, a);
  gh_relay_scope_notice(a->scope, a->url, GH_RELAY_NOTICE_OK, a->auth_id, TRUE, "");
  g_assert_cmpuint(a->retries, ==, 1);
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY);
  eose(a);
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY_LIVE);
  notice(a, GH_RELAY_NOTICE_CLOSED, "not-supported: fixture");
  eose(a); /* stale EOSE on a closed REQ */
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY);
  DRAIN();
  g_assert_cmpuint(a->retries, ==, 1);
  g_assert_cmpuint(f->reqs->len, ==, opens);
  notice(a, GH_RELAY_NOTICE_DISCONNECTED, NULL);
  eose(a);
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY_LIVE);

  notice(a, GH_RELAY_NOTICE_CLOSED, "auth-required: fixture"); /* CLOSED before challenge */
  g_clear_pointer(&a->auth_id, g_free);
  gh_relay_scope_auth_challenge(a->scope, a->url, "fixture-refusal");
  gh_test_spin_until(auth_sent, a);
  gh_relay_scope_notice(a->scope, a->url, GH_RELAY_NOTICE_OK, a->auth_id, FALSE, "blocked: fixture");
  g_assert_cmpuint(a->retries, ==, 1);
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY);
  notice(a, GH_RELAY_NOTICE_DISCONNECTED, NULL);
  eose(a);
  a->retries = 0;
  notice(a, GH_RELAY_NOTICE_CLOSED, GH_RELAY_CLOSED_OVERFLOW_PREFIX " fixture");
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY);
  eose(a);
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY);
  gh_test_spin_until(retried, a);
  eose(a);
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY_LIVE);
  g_settings_set_boolean(f->settings, "private-agent-activity", FALSE);
  gh_agent_live_inbox_bind(f->inbox, f->generation, FALSE);
  g_assert_true(a->closed);
  assert_mode(f, GH_AGENT_ACTIVITY_NONE);
}

static gboolean
signer_held(gpointer data)
{
  return ((Fixture *)data)->signer.held->len != 0;
}

typedef struct { GListModel *feed; const gchar *text; } WaitText;

static gboolean
feed_text(gpointer data)
{
  WaitText *wait = data;
  g_autoptr(GhAgentActivityItem) item = g_list_model_get_item(wait->feed, 0);
  const GhAgentActivityPresentation *p = item ? gh_agent_activity_item_get_presentation(item) : NULL;
  return p && !g_strcmp0(p->fallback, wait->text);
}

static void
test_queue(Fixture *f, gconstpointer data)
{
  (void)data;
  Req *a = live_req(f, INBOX_A);
  eose(a);
  g_autoptr(GListModel) feed = gh_agent_live_inbox_get_room_feed(f->inbox, f->room);
  f->signer.hold = TRUE;
  g_autofree gchar *root = NULL;
  send_vector(f, a, (Wire){ .vector = 2 }, &root);
  gh_test_spin_until(signer_held, f);
  guint calls = f->signer.methods->len;
  for (guint i = 2; i <= 66; i++) {
    g_autofree gchar *version = g_strdup_printf("%u", i);
    send_vector(f, a, (Wire){ .vector = 5, .root = root, .state = "running", .version = version,
      .content = version }, NULL);
  }
  gh_test_signer_assert_no_calls_since(&f->signer, calls);
  f->signer.hold = FALSE;
  gh_test_signer_release_all(&f->signer);
  WaitText last = { feed, "65" };
  gh_test_spin_until(feed_text, &last);
  /* 1 remaining decrypt for the root, 2 each for the 64 waiting wraps. */
  g_assert_cmpuint(f->signer.methods->len, ==, calls + 1 + 2 * 64);
  gh_test_signer_assert_no_calls_since(&f->signer, f->signer.methods->len);
  g_assert_true(feed_text(&last));
}

static void
test_epoch(Fixture *f, gconstpointer data)
{
  (void)data;
  Req *a = live_req(f, INBOX_A);
  Req *b = live_req(f, INBOX_B);
  eose(a);
  eose(b);
  g_autoptr(GListModel) feed = gh_agent_live_inbox_get_room_feed(f->inbox, f->room);
  g_autofree gchar *first = wrap_vector(f, (Wire){ .vector = 2 }, NULL);
  deliver(a, first);
  wait_for_count(feed, 1);
  notice(a, GH_RELAY_NOTICE_DISCONNECTED, NULL);
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY_LIVE);
  g_assert_cmpuint(g_list_model_get_n_items(feed), ==, 0);
  deliver(b, first);
  /* Same rumor, different envelope: must not resurrect the cleared item. */
  send_vector(f, b, (Wire){ .vector = 2 }, NULL);
  send_vector(f, b, (Wire){ .vector = 2, .at_offset = 1 }, NULL);
  wait_for_count(feed, 1);
  g_autoptr(GhAgentActivityItem) item = g_list_model_get_item(feed, 0);
  g_assert_cmpint(gh_agent_activity_item_get_presentation(item)->created_at, ==,
    json_object_get_int_member(activity_rumor(json_array_get_object_element(
      activity_vectors(f->vectors, 1), 2)), "created_at") + 1);

  f->signer.hold = TRUE;
  send_vector(f, b, (Wire){ .vector = 2, .at_offset = 2, .content = CANARY }, NULL);
  gh_test_spin_until(signer_held, f);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *npub = gh_test_npub(3);
  g_assert_true(gh_account_controller_select(f->accounts, npub, &error));
  g_assert_no_error(error);
  g_assert_true(b->closed);
  g_assert_null(gh_agent_activity_item_get_presentation(item));
  g_assert_cmpuint(g_list_model_get_n_items(feed), ==, 0);
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY);
  f->signer.hold = FALSE;
  gh_test_signer_release_all(&f->signer);
  g_free(f->account);
  f->account = gh_test_pub(3);
  publish_list(f, 3);
  f->generation = gh_account_controller_get_generation(f->accounts);
  gh_agent_live_inbox_bind(f->inbox, f->generation, TRUE);
  a = live_req(f, INBOX_A);
  eose(a);
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY_LIVE);
  g_autofree gchar *room = g_strjoin(",", f->author, f->account, NULL);
  g_autoptr(GListModel) new_feed = gh_agent_live_inbox_get_room_feed(f->inbox, room);
  send_vector(f, a, (Wire){ .vector = 2, .receiver = 3 }, NULL);
  wait_for_count(new_feed, 1);
  g_assert_cmpuint(g_list_model_get_n_items(feed), ==, 0);
  gh_agent_live_inbox_network_changed(f->inbox);
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY);
  g_assert_cmpuint(g_list_model_get_n_items(new_feed), ==, 0);
}

static void
test_remote(Fixture *f, gconstpointer data)
{
  (void)data;
  g_autoptr(GError) error = NULL;
  const gchar *urls[] = { BUNKER, NULL };
  g_autoptr(GhNip46Session) session = gh_nip46_session_new(gh_test_secret[4], f->author,
    urls, &transport, NULL, NULL, NULL, f, &error);
  g_assert_no_error(error);
  g_assert_nonnull(session);
  g_autofree gchar *npub = gh_test_npub(1);
  g_assert_true(gh_account_controller_adopt_remote(f->accounts, npub, session, &error));
  g_assert_no_error(error);
  Req *bunker = find_req(f, BUNKER, NULL);
  g_assert_nonnull(bunker);
  eose(bunker);
  f->generation = gh_account_controller_get_generation(f->accounts);
  gh_account_controller_set_remote_storage_ready(f->accounts, f->generation, TRUE);
  g_assert_true(gh_account_controller_can_call_signer(f->accounts));
  g_assert_cmpint(gh_account_controller_get_active_backend(f->accounts), ==, GH_SIGNER_BACKEND_NIP46);
  publish_list(f, 1);
  gh_agent_live_inbox_bind(f->inbox, f->generation, TRUE);
  g_assert_null(find_req(f, INBOX_A, "\"limit\":0"));
  assert_mode(f, GH_AGENT_ACTIVITY_SUMMARY);
  g_autofree gchar *local = gh_test_npub(2);
  g_assert_true(gh_account_controller_select_backend(f->accounts, GH_SIGNER_BACKEND_GROTTO, local, &error));
  g_assert_no_error(error);
  g_clear_object(&session);
}

static gboolean
durable_skipped(gpointer data)
{
  GhDmInboxCounters counters;
  gh_dm_inbox_get_counters(data, &counters);
  return counters.skipped > 0;
}

static void
remove_tree(const gchar *directory)
{
  GDir *dir = g_dir_open(directory, 0, NULL);
  g_assert_nonnull(dir);
  for (const gchar *name; (name = g_dir_read_name(dir));) {
    g_autofree gchar *path = g_build_filename(directory, name, NULL);
    if (g_file_test(path, G_FILE_TEST_IS_DIR))
      remove_tree(path);
    else
      g_assert_cmpint(g_unlink(path), ==, 0);
  }
  g_dir_close(dir);
  g_assert_cmpint(g_rmdir(directory), ==, 0);
}

static GBytes *
file_bytes(const gchar *path)
{
  gchar *bytes = NULL;
  gsize size = 0;
  g_autoptr(GError) error = NULL;
  g_assert_true(g_file_get_contents(path, &bytes, &size, &error));
  g_assert_no_error(error);
  return g_bytes_new_take(bytes, size);
}

#ifdef GH_LIVE_TEST_CALLS
static void
unexpected_call(GhCallSignalling *call, const gchar *json, gpointer data)
{
  (void)call;
  (void)json;
  (void)data;
  g_assert_not_reached();
}
#endif

static void
test_persistence(Fixture *f, gconstpointer data)
{
  (void)data;
  g_autoptr(GError) error = NULL;
  g_autofree gchar *directory = g_dir_make_tmp("groundhog-live-audit-XXXXXX", &error);
  g_assert_no_error(error);
  GhStoreConfig config = { .data_dir = directory, .account_pubkey = f->account, .clock = f->clock };
  guint8 key[GH_STORE_KEY_SIZE] = { 42 };
  g_autoptr(GBytes) key_bytes = g_bytes_new_static(key, sizeof key);
  GhStore *db = gh_store_open_with_key(&config, key_bytes,
    "93fece32-512b-4345-9293-deb83ff3cff3", GH_STORE_OPEN_CREATE, &error);
  g_assert_no_error(error);
  g_assert_nonnull(db);
  g_autofree gchar *wal_path = g_strconcat(gh_store_get_path(db), "-wal", NULL);
  g_autoptr(GhConversationStore) conversations = gh_conversation_store_new();
  g_autoptr(GhStoreConversations) messages = gh_store_conversations_new(db);
  FakeGtkNotifications *notifications = fake_gtk_notifications_new(f->bus.owner);
  g_autoptr(GApplication) app = g_application_new("org.nostr.GroundhogTest.LiveAudit", G_APPLICATION_DEFAULT_FLAGS);
  g_assert_true(g_application_register(app, NULL, &error));
  g_assert_no_error(error);
  g_settings_set_boolean(f->settings, "notifications-enabled", TRUE);
  g_settings_set_string(f->settings, "notification-privacy", "preview");
  GhNotifierConfig notify = { .settings = f->settings, .conversations = conversations, .clock = f->clock };
  g_autoptr(GhNotifier) notifier = gh_notifier_new(app, &notify);
  g_assert_true(gh_store_conversations_attach(messages, conversations, 0, &error));
  g_assert_no_error(error);
  GhDmInbox *dm = gh_dm_inbox_new(f->accounts, f->relays, conversations, directory,
                                  &transport, &auth_transport, f);
  Req *durable = find_req(f, INBOX_A, "[1059]");
  g_assert_nonnull(durable);
  eose(durable);
#ifdef GH_LIVE_TEST_CALLS
  g_autofree gchar *trace = g_build_filename(directory, "call-trace", NULL);
  g_setenv("GROUNDHOG_CALL_TRACE", trace, TRUE);
  gh_relay_scope_set_default_transport(&transport, &auth_transport, f);
  g_autoptr(GhInboxLookup) resolver = gh_inbox_lookup_new(f->accounts, f->settings, NULL, NULL);
  GhCallSignalling *call = gh_call_signalling_new(f->accounts, f->relays,
    GH_INBOX_RESOLVER(resolver), f->settings);
  g_unsetenv("GROUNDHOG_CALL_TRACE");
  gh_relay_scope_set_default_transport(NULL, NULL, NULL);
  Req *calls = find_req(f, INBOX_A, "\"limit\":128");
  g_assert_nonnull(calls);
  g_assert_true(calls->scope != live_req(f, INBOX_A)->scope);
  g_autoptr(JsonParser) filter = json_parser_new();
  g_assert_true(json_parser_load_from_data(filter, calls->filter, -1, NULL));
  JsonObject *obj = json_node_get_object(json_parser_get_root(filter));
  g_assert_cmpint(json_array_get_int_element(json_object_get_array_member(obj, "kinds"), 0), ==, 21059);
  g_assert_cmpstr(json_array_get_string_element(json_object_get_array_member(obj, "#p"), 0), ==, f->account);
  gint64 since = json_object_get_int_member(obj, "since");
  g_assert_cmpint(since, >=, g_get_real_time() / G_USEC_PER_SEC - 65);
  g_assert_cmpint(since, <=, g_get_real_time() / G_USEC_PER_SEC - 60);
  g_signal_connect(call, "event", G_CALLBACK(unexpected_call), NULL);
#endif
  DRAIN();
  gint changes = sqlite3_total_changes(gh_store_get_db(db));
  g_autoptr(GBytes) db_before = file_bytes(gh_store_get_path(db));
  g_autoptr(GBytes) wal_before = file_bytes(wal_path);
  Req *live = live_req(f, INBOX_A);
  eose(live);
  g_autoptr(GListModel) feed = gh_agent_live_inbox_get_room_feed(f->inbox, f->room);
  g_autofree gchar *wire = wrap_vector(f, (Wire){ .vector = 2, .content = CANARY }, NULL);
#ifdef GH_LIVE_TEST_CALLS
  eose(calls);
  deliver(calls, wire); /* same ephemeral kind, but not a signed call event */
#endif
  deliver(live, wire);
  wait_for_count(feed, 1);
  g_autoptr(GhAgentActivityItem) item = g_list_model_get_item(feed, 0);
  g_assert_cmpstr(gh_agent_activity_item_get_presentation(item)->fallback, ==, CANARY);
  send_vector(f, durable, (Wire){ .vector = 2, .content = CANARY, .outer = 1059 }, NULL);
  gh_test_spin_until(durable_skipped, dm);
  DRAIN();
  fake_gtk_notifications_sync(notifications, g_application_get_dbus_connection(app));
  g_assert_cmpuint(fake_gtk_notifications_get_calls(notifications)->len, ==, 0);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversations)), ==, 0);
  g_assert_cmpint(sqlite3_total_changes(gh_store_get_db(db)), ==, changes);
  g_autoptr(GBytes) db_after = file_bytes(gh_store_get_path(db));
  g_autoptr(GBytes) wal_after = file_bytes(wal_path);
  g_assert_true(g_bytes_equal(db_before, db_after));
  g_assert_true(g_bytes_equal(wal_before, wal_after));
#ifdef GH_LIVE_TEST_CALLS
  g_assert_false(g_file_test(trace, G_FILE_TEST_EXISTS));
  gh_call_signalling_stop(call);
  gh_test_release(call);
#endif
  gh_test_release(dm);
  g_clear_object(&notifier);
  fake_gtk_notifications_free(notifications);
  gh_store_conversations_close(messages);
  gh_store_close(db);
  remove_tree(directory);
}

int
main(int argc, char **argv)
{
  g_setenv("GNOTIFICATION_BACKEND", "gtk", TRUE);
  g_test_init(&argc, &argv, NULL);
  g_log_set_writer_func(check_log, NULL, NULL);
  g_test_add("/activity/live/vectors-and-ttl", Fixture, NULL, fixture_up, test_vectors, fixture_down);
  g_test_add("/activity/live/validation", Fixture, NULL, fixture_up, test_validation, fixture_down);
  g_test_add("/activity/live/readiness", Fixture, NULL, fixture_up, test_readiness, fixture_down);
  g_test_add("/activity/live/queue", Fixture, NULL, fixture_up, test_queue, fixture_down);
  g_test_add("/activity/live/epoch", Fixture, NULL, fixture_up, test_epoch, fixture_down);
  g_test_add("/activity/live/remote", Fixture, NULL, fixture_up, test_remote, fixture_down);
  g_test_add("/activity/live/persistence", Fixture, NULL, fixture_up, test_persistence, fixture_down);
  return g_test_run();
}
