#include "gh-auth-policy.h"
/* NIP-29 group service (charter §8.2 G20a; qp24.12 acceptance): the same h
 * on two relays isolated, admin vs non-admin, pending join then admission,
 * final denial and closed groups, duplicate, partial member lists,
 * AUTH/CLOSED, restart restore and the outbox resume, plus the NIP-11 relay
 * key fetch.
 *
 * Harnesses: local NIP-29 relays (nip29-relay.h: libsoup WebSocket + NIP-11,
 * relay-signed 39000-39003, membership-enforced writes, join policies, admin
 * rules, NIP-42), the real gnostr relay transports, real SQLCipher stores
 * (test hooks) in private directories, a real account controller with the
 * mock org.nostr.Signer on the private test bus (gh-test-signer.h), a fake
 * GNetworkMonitor and a fake GhClock that starts at the real time (the relay
 * signs with real timestamps). Waits iterate the main context; their
 * deadlines are failure bounds only. */
#include "gh-nip11.h"
#include "gh-net-session.h"
#include "gh-nip29-service.h"
#include "gh-relay-deny-policy.h"
#include "gh-nip29-template.h"
#include "gh-store-nip29.h"
#include "gh-store-conversations.h"
#include "gh-store-reactions.h"
#include "gh-reaction-store.h"
#include "gh-conversation-private.h"
#include "gh-test-signer.h"
#include "nip29-relay.h"
#include "../gh-test-port.h"

#include <nostr-kinds.h>
#include <glib/gstdio.h>
#include <sqlite3.h>

#define STORE_ID "7d0c2a51-3b8e-4f6a-9c1d-2e4f5a6b7c8d"
#define KEY_ALICE 1
#define KEY_BOB   2
#define KEY_CAROL 3

static gchar *hex_alice, *hex_bob, *hex_carol, *npub_alice, *npub_bob;
static GhTestBus shared_bus;

/* ---- helpers --------------------------------------------------------------- */

static void
drain(void)
{
  while (g_main_context_iteration(NULL, FALSE))
    ;
}

static void
rm_rf(const gchar *path)
{
  if (g_file_test(path, G_FILE_TEST_IS_DIR) && !g_file_test(path, G_FILE_TEST_IS_SYMLINK)) {
    GDir *dir = g_dir_open(path, 0, NULL);
    const gchar *name;
    while (dir && (name = g_dir_read_name(dir))) {
      g_autofree gchar *child = g_build_filename(path, name, NULL);
      rm_rf(child);
    }
    if (dir)
      g_dir_close(dir);
    g_rmdir(path);
  } else {
    g_unlink(path);
  }
}

/* ---- fake GNetworkMonitor ------------------------------------------------------ */

#define FAKE_TYPE_MONITOR (fake_monitor_get_type())
G_DECLARE_FINAL_TYPE(FakeMonitor, fake_monitor, FAKE, MONITOR, GObject)

struct _FakeMonitor {
  GObject parent_instance;
  gboolean available;
};

enum { MONITOR_PROP_0, MONITOR_PROP_AVAILABLE, MONITOR_PROP_METERED, MONITOR_PROP_CONNECTIVITY };

static gboolean
fake_monitor_initable_init(GInitable *initable, GCancellable *cancellable, GError **error)
{
  (void)initable; (void)cancellable; (void)error;
  return TRUE;
}

static void
fake_monitor_initable_iface_init(GInitableIface *iface)
{
  iface->init = fake_monitor_initable_init;
}

static gboolean
fake_monitor_can_reach(GNetworkMonitor *monitor, GSocketConnectable *connectable,
                       GCancellable *cancellable, GError **error)
{
  (void)monitor; (void)connectable; (void)cancellable; (void)error;
  return TRUE;
}

static void
fake_monitor_iface_init(GNetworkMonitorInterface *iface)
{
  iface->can_reach = fake_monitor_can_reach;
}

G_DEFINE_FINAL_TYPE_WITH_CODE(FakeMonitor, fake_monitor, G_TYPE_OBJECT,
  G_IMPLEMENT_INTERFACE(G_TYPE_INITABLE, fake_monitor_initable_iface_init)
  G_IMPLEMENT_INTERFACE(G_TYPE_NETWORK_MONITOR, fake_monitor_iface_init))

static void
fake_monitor_get_property(GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
  FakeMonitor *self = FAKE_MONITOR(object);
  switch (prop_id) {
  case MONITOR_PROP_AVAILABLE: g_value_set_boolean(value, self->available); break;
  case MONITOR_PROP_METERED: g_value_set_boolean(value, FALSE); break;
  case MONITOR_PROP_CONNECTIVITY: g_value_set_enum(value, G_NETWORK_CONNECTIVITY_FULL); break;
  default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
  }
}

static void
fake_monitor_class_init(FakeMonitorClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->get_property = fake_monitor_get_property;
  g_object_class_override_property(object_class, MONITOR_PROP_AVAILABLE, "network-available");
  g_object_class_override_property(object_class, MONITOR_PROP_METERED, "network-metered");
  g_object_class_override_property(object_class, MONITOR_PROP_CONNECTIVITY, "connectivity");
}

static void
fake_monitor_init(FakeMonitor *self)
{
  self->available = TRUE;
}

/* ---- fixture ------------------------------------------------------------------ */

typedef struct {
  GhTestSigner mock;
  GSettings *settings;
  GhAccountController *accounts;
  GhClock *clock;
  gchar *data_dir;
  GhStore *store;
  GhConversationStore *model;
  FakeMonitor *network;
  GhNip29Service *service;
  GhReactionStore *reaction_store; /* optional test-bound reaction sink */
  const GhRelayTransport *scope_transport;
  gpointer scope_data;
} Fixture;

static GPtrArray *
fake_list(gpointer data, GError **error)
{
  (void)data; (void)error;
  GPtrArray *ids = g_ptr_array_new_with_free_func((GDestroyNotify)gh_identity_info_free);
  const gchar *npubs[] = { npub_alice, npub_bob };
  for (guint i = 0; i < G_N_ELEMENTS(npubs); i++) {
    GhIdentityInfo *info = g_new0(GhIdentityInfo, 1);
    info->npub = g_strdup(npubs[i]);
    info->label = g_strdup(i ? "Bob" : "Alice");
    g_ptr_array_add(ids, info);
  }
  return ids;
}

static gboolean
listed(gpointer data)
{
  return gh_account_controller_get_state(data) != GH_ACCOUNT_STATE_DISCOVERING;
}

static GBytes *
fixture_key(void)
{
  guint8 key[GH_STORE_KEY_SIZE];
  for (guint i = 0; i < sizeof key; i++)
    key[i] = (guint8)(0x29 ^ i);
  return g_bytes_new(key, sizeof key);
}

static GhStore *
store_open(const gchar *data_dir, GhClock *clock)
{
  g_autoptr(GBytes) bytes = fixture_key();
  GhStoreConfig config = { data_dir, hex_alice, NULL, NULL, clock };
  g_autoptr(GError) error = NULL;
  GhStore *store = gh_store_open_with_key(&config, bytes, STORE_ID, GH_STORE_OPEN_CREATE, &error);
  g_assert_no_error(error);
  g_assert_nonnull(store);
  return store;
}

static void
service_up(Fixture *f)
{
  GhNip29ServiceConfig config = {
    .store = f->store,
    .accounts = f->accounts,
    .conversations = f->model,
    .network = G_NETWORK_MONITOR(f->network),
    .scope_transport = f->scope_transport,
    .scope_transport_data = f->scope_data,
    .publish_deadline = 10,
    .settings = f->settings,
    .reactions = f->reaction_store,
  };
  g_autoptr(GError) error = NULL;
  f->service = gh_nip29_service_new(&config, &error);
  g_assert_no_error(error);
  g_assert_nonnull(f->service);
}

static void
model_up(Fixture *f)
{
  f->model = gh_conversation_store_new();
  gh_conversation_store_set_account(f->model, hex_alice, NULL, NULL, NULL);
}

static void
fixture_up(Fixture *f)
{
  memset(f, 0, sizeof *f);
  gh_test_signer_up(&shared_bus, &f->mock);
  f->settings = g_settings_new("org.nostr.Groundhog");
  g_settings_set_string(f->settings, "signer-method", "auto");
  g_settings_set_string(f->settings, "current-npub", npub_alice);
  f->accounts = gh_account_controller_new_full(f->settings, shared_bus.client, fake_list, NULL);
  gh_test_spin_until(listed, f->accounts);
  g_assert_cmpint(gh_account_controller_get_state(f->accounts), ==, GH_ACCOUNT_STATE_ACTIVE);
  f->clock = gh_clock_new_fake(g_get_real_time());
  f->data_dir = g_dir_make_tmp("groundhog-nip29-XXXXXX", NULL);
  f->store = store_open(f->data_dir, f->clock);
  f->network = g_object_new(FAKE_TYPE_MONITOR, NULL);
  model_up(f);
  service_up(f);
}

static void
service_down(Fixture *f)
{
  if (f->service)
    gh_test_release(g_steal_pointer(&f->service));
}

/* A restart: the service goes, the store closes, and both come back over a
 * new, empty conversation model. */
static void
restart(Fixture *f)
{
  service_down(f);
  drain();
  gh_store_close(f->store);
  g_clear_object(&f->model);
  f->store = store_open(f->data_dir, f->clock);
  model_up(f);
  service_up(f);
}

static void
fixture_down(Fixture *f)
{
  service_down(f);
  gh_test_release(f->accounts);
  GhTestSenders check = { &shared_bus, &f->mock };
  gh_test_spin_until(gh_test_signer_senders_closed, &check);
  drain();
  g_clear_object(&f->model);
  g_object_unref(f->network);
  g_object_unref(f->settings);
  gh_store_close(f->store);
  gh_clock_unref(f->clock);
  gh_test_signer_down(&shared_bus, &f->mock);
  rm_rf(f->data_dir);
  g_free(f->data_dir);
}

/* ---- waits ---------------------------------------------------------------------- */

typedef struct {
  GhNip29Room *room;
  gint value;
} RoomWait;

static gboolean
join_is(gpointer data)
{
  RoomWait *wait = data;
  return (gint)gh_nip29_room_get_join_state(wait->room) == wait->value;
}

static gboolean
read_is(gpointer data)
{
  RoomWait *wait = data;
  return (gint)gh_nip29_room_get_read_state(wait->room) == wait->value;
}

static gboolean
members_is(gpointer data)
{
  RoomWait *wait = data;
  return (gint)gh_nip29_room_get_members_state(wait->room) == wait->value;
}

#define wait_join(room, state) \
  G_STMT_START { RoomWait w_ = { (room), (state) }; gh_test_spin_until(join_is, &w_); } G_STMT_END
#define wait_read(room, state) \
  G_STMT_START { RoomWait w_ = { (room), (state) }; gh_test_spin_until(read_is, &w_); } G_STMT_END
#define wait_members(room, state) \
  G_STMT_START { RoomWait w_ = { (room), (state) }; gh_test_spin_until(members_is, &w_); } G_STMT_END

typedef struct {
  GhNip29Room *room;
  const gchar *name;
} NameWait;

static gboolean
name_is(gpointer data)
{
  NameWait *wait = data;
  return g_strcmp0(gh_nip29_room_get_name(wait->room), wait->name) == 0;
}

#define wait_name(room, text) \
  G_STMT_START { NameWait w_ = { (room), (text) }; gh_test_spin_until(name_is, &w_); } G_STMT_END

typedef struct {
  GhNip29Op *op;
  GhNip29OpResult result;
} OpWait;

static gboolean
op_is(gpointer data)
{
  OpWait *wait = data;
  return gh_nip29_op_get_result(wait->op) == wait->result;
}

#define wait_op(op, value) \
  G_STMT_START { OpWait w_ = { (op), (value) }; gh_test_spin_until(op_is, &w_); } G_STMT_END

typedef struct {
  GhNip29Op *op;
  GhClock *clock;
  gboolean retried;
} OkWait;

/* The relay's OK arrived. A publish whose connection dropped before its OK
 * is retried on the store's (fake) clock: time is moved to the retry, as it
 * would pass, and the relay then answers "duplicate:" for the event it has. */
static gboolean
relay_ok(gpointer data)
{
  OkWait *wait = data;
  GhNip29OpResult result = gh_nip29_op_get_result(wait->op);
  if (result == GH_NIP29_OP_RETRYING) {
    wait->retried = TRUE;
    gint64 deadline = gh_clock_fake_get_next_deadline(wait->clock);
    if (deadline >= 0)
      gh_clock_fake_advance(wait->clock,
                            MAX(deadline - gh_clock_get_monotonic_time(wait->clock), 0));
    return FALSE;
  }
  return result == GH_NIP29_OP_ACCEPTED || (wait->retried && result == GH_NIP29_OP_DUPLICATE);
}

#define wait_relay_ok(fixture, operation) \
  G_STMT_START { \
    OkWait w_ = { (operation), (fixture)->clock, FALSE }; \
    gh_test_spin_until(relay_ok, &w_); \
  } G_STMT_END

/* Every operation of the outbox has its final answer. */
static gboolean
ops_settled(gpointer data)
{
  g_autoptr(GPtrArray) ops = gh_nip29_outbox_dup_ops(data);
  for (guint i = 0; i < ops->len; i++)
    if (!gh_nip29_op_result_is_final(gh_nip29_op_get_result(g_ptr_array_index(ops, i))))
      return FALSE;
  return TRUE;
}

typedef struct {
  const guint *counter;
  guint at_least;
} CountWait;

static gboolean
count_reached(gpointer data)
{
  CountWait *wait = data;
  return *wait->counter >= wait->at_least;
}

#define wait_count(counter, n) \
  G_STMT_START { CountWait w_ = { (counter), (n) }; gh_test_spin_until(count_reached, &w_); } G_STMT_END

typedef struct {
  GhConversationStore *model;
  const gchar *room_id;
  guint n;
} MessagesWait;

static gboolean
messages_reached(gpointer data)
{
  MessagesWait *wait = data;
  GhConversation *conversation = gh_conversation_store_lookup(wait->model, wait->room_id);
  return conversation && g_list_model_get_n_items(G_LIST_MODEL(conversation)) >= wait->n;
}

#define wait_messages(model, room_id, count) \
  G_STMT_START { MessagesWait w_ = { (model), (room_id), (count) }; \
                 gh_test_spin_until(messages_reached, &w_); } G_STMT_END

typedef struct {
  GhStore *store;
  const gchar *room_id;
  guint n;
} StoredMessagesWait;

static gboolean
stored_messages_reached(gpointer data)
{
  StoredMessagesWait *wait = data;
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(gh_store_get_db(wait->store),
    "SELECT count(*) FROM messages m JOIN conversations c ON c.id = m.conversation_id "
    "WHERE c.backend = 2 AND c.backend_key = ?", -1, &stmt, NULL);
  g_assert_cmpint(rc, ==, SQLITE_OK);
  sqlite3_bind_text(stmt, 1, wait->room_id, -1, SQLITE_STATIC);
  g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
  guint count = (guint)sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);
  return count >= wait->n;
}

#define wait_stored(store, room_id, count) \
  G_STMT_START { StoredMessagesWait w_ = { (store), (room_id), (count) }; \
                 gh_test_spin_until(stored_messages_reached, &w_); } G_STMT_END

typedef struct {
  GhNip29Room *room;
  const gchar *pubkey;
} MemberWait;

static gboolean
member_listed(gpointer data)
{
  MemberWait *wait = data;
  const GhNip29Group *group = gh_nip29_room_get_group(wait->room);
  return group && gh_nip29_group_lookup_member(group, wait->pubkey) == GH_NIP29_MEMBERSHIP_LISTED;
}

static gboolean
member_gone(gpointer data)
{
  return !member_listed(data);
}

static gboolean
admins_known(gpointer data)
{
  const GhNip29Group *group = gh_nip29_room_get_group(data);
  return group && gh_nip29_group_get_snapshot_id(group, 39001, NULL) &&
         gh_nip29_group_get_snapshot_id(group, 39003, NULL);
}

static GhNip29Room *
join(Fixture *f, Nip29Relay *relay, const gchar *group_id, const gchar *code)
{
  g_autoptr(GError) error = NULL;
  GhNip29Room *room = gh_nip29_service_join(f->service, relay->url, group_id, NULL, code, &error);
  g_assert_no_error(error);
  g_assert_nonnull(room);
  return room;
}

/* A member's message: history (dated an hour ago) before the test's join,
 * live (dated now) after it. */
static NostrEvent *
post_at(Nip29Relay *relay, guint key, const gchar *group_id, const gchar *text, gint64 at)
{
  NostrEvent *event = nip29_member_event(gh_test_secret[key], 9, at, group_id, text);
  nip29_store(relay, event);
  return event; /* owned by the relay */
}
#define member_post(relay, key, group, text) post_at((relay), (key), (group), (text), nip29_past(relay))
#define live_post(relay, key, group, text) post_at((relay), (key), (group), (text), nip29_now(relay))

static GhConversation *
room_conversation(Fixture *f, GhNip29Room *room)
{
  return gh_conversation_store_lookup(f->model, gh_nip29_room_get_room_id(room));
}

/* ---- NIP-11 -------------------------------------------------------------------- */

typedef struct {
  gchar *key;
  GError *error;
  gboolean done;
} Fetch;

static void
on_fetched(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  Fetch *fetch = data;
  fetch->key = gh_nip11_fetch_relay_key_finish(result, &fetch->error);
  fetch->done = TRUE;
}

static gboolean
fetch_done(gpointer data)
{
  return ((Fetch *)data)->done;
}

static void
fetch_key(GhNetHttp *http, const gchar *url, Fetch *fetch)
{
  memset(fetch, 0, sizeof *fetch);
  gh_nip11_fetch_relay_key_async(http, url, NULL, on_fetched, fetch);
  gh_test_spin_until(fetch_done, fetch);
}

static void
test_nip11(void)
{
  Nip29Relay relay;
  nip29_relay_init(&relay);
  /* Through GhNetHttp, the one HTTP client, in the configured network mode. */
  g_autoptr(GSettings) settings = g_settings_new("org.nostr.Groundhog");
  g_settings_set_string(settings, "network-mode", "system");
  g_autoptr(GhNetHttp) http = gh_net_http_new(settings);
  Fetch fetch;
  fetch_key(http, relay.url, &fetch);
  g_assert_no_error(fetch.error);
  g_assert_cmpstr(fetch.key, ==, relay.pk);
  g_free(fetch.key);
  g_assert_cmpuint(relay.nip11_gets, ==, 1);

  relay.nip11_no_key = TRUE;
  fetch_key(http, relay.url, &fetch);
  g_assert_error(fetch.error, GH_NIP11_ERROR, GH_NIP11_ERROR_NO_KEY);
  g_clear_error(&fetch.error);
  relay.nip11_no_key = FALSE;

  /* A redirect is never followed, to this host or another. */
  relay.nip11_redirect = TRUE;
  fetch_key(http, relay.url, &fetch);
  g_assert_error(fetch.error, G_IO_ERROR, G_IO_ERROR_FAILED);
  g_clear_error(&fetch.error);
  relay.nip11_redirect = FALSE;

  relay.nip11_huge = TRUE;
  fetch_key(http, relay.url, &fetch);
  g_assert_error(fetch.error, G_IO_ERROR, G_IO_ERROR_MESSAGE_TOO_LARGE);
  g_clear_error(&fetch.error);
  relay.nip11_huge = FALSE;

  /* Tor mode with no Tor listening: an error, never a direct connection
   * (G09; the Tor path itself is tested in tests/net). */
  guint gets = relay.nip11_gets;
  g_autofree gchar *nowhere = g_strdup_printf("127.0.0.1:%u", gh_test_refused_port());
  g_settings_set_string(settings, "tor-socks-address", nowhere);
  g_settings_set_string(settings, "network-mode", "tor");
  fetch_key(http, relay.url, &fetch);
  g_assert_nonnull(fetch.error);
  g_clear_error(&fetch.error);
  g_assert_cmpuint(relay.nip11_gets, ==, gets);
  g_settings_reset(settings, "network-mode");
  g_settings_reset(settings, "tor-socks-address");

  /* A ws:// relay off loopback: no plaintext fetch, nothing is sent. */
  fetch_key(http, "ws://groups.example.org/relay", &fetch);
  g_assert_error(fetch.error, GH_NIP11_ERROR, GH_NIP11_ERROR_PLAINTEXT);
  g_clear_error(&fetch.error);

  g_autoptr(GError) error = NULL;
  g_autofree gchar *secure = gh_nip11_document_url("wss://groups.example.org/nip29", &error);
  g_assert_cmpstr(secure, ==, "https://groups.example.org/nip29");
  g_autofree gchar *plain = gh_nip11_document_url("ws://127.0.0.1:7777", &error);
  g_assert_cmpstr(plain, ==, "http://127.0.0.1:7777/");
  g_assert_null(gh_nip11_document_url("ws://groups.example.org", &error));
  g_assert_error(error, GH_NIP11_ERROR, GH_NIP11_ERROR_PLAINTEXT);
  g_clear_error(&error);
  g_assert_null(gh_nip11_document_url("https://example.org", &error));
  g_assert_error(error, GH_NIP11_ERROR, GH_NIP11_ERROR_INVALID_URL);
  g_clear_error(&error);
  g_assert_null(gh_nip11_document_url("wss://user:pw@example.org", &error));
  g_clear_error(&error);

  /* "self" only: the admin's "pubkey" is never the relay key (W15 review
   * non-blocking #4), whether "self" is missing or malformed. */
  g_autofree gchar *self_key = gh_nip11_parse_relay_key(
    "{\"self\":\"AAAA" "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
    "\"pubkey\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\"}", -1, &error);
  g_assert_cmpstr(self_key, ==, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
  g_assert_null(gh_nip11_parse_relay_key(
    "{\"pubkey\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\"}", -1, &error));
  g_assert_error(error, GH_NIP11_ERROR, GH_NIP11_ERROR_NO_KEY);
  g_clear_error(&error);
  g_assert_null(gh_nip11_parse_relay_key(
    "{\"self\":\"nope\",\"pubkey\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\"}",
    -1, &error));
  g_assert_error(error, GH_NIP11_ERROR, GH_NIP11_ERROR_NO_KEY);
  g_clear_error(&error);
  g_assert_null(gh_nip11_parse_relay_key("[1,2]", -1, &error));
  g_assert_error(error, GH_NIP11_ERROR, GH_NIP11_ERROR_MALFORMED);
  nip29_relay_clear(&relay);
}

static gboolean
key_decided(gpointer data)
{
  return gh_nip29_room_get_relay_key_state(data) != GH_NIP29_RELAY_KEY_UNKNOWN;
}

/* A relay whose NIP-11 names only an administrator's "pubkey" (here Bob, a
 * member) and no "self": the relay key is unavailable, so nothing is
 * pinned, Bob cannot speak for the group, and its state stays unverified
 * (held) rather than trusted to a person (W15 review non-blocking #4). */
static void
test_nip11_admin_pubkey_only(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  relay.nip11_pubkey_only = TRUE;
  relay.nip11_pubkey_only_key = hex_bob;
  Nip29TestGroup *group = nip29_add_group(&relay, "pizza", "Pizza Lovers");
  nip29_set_member(&relay, group, hex_bob, NULL);
  g_autoptr(GhNip29Room) room = join(&f, &relay, "pizza", NULL);
  gh_test_spin_until(key_decided, room);
  g_assert_cmpint(gh_nip29_room_get_relay_key_state(room), ==, GH_NIP29_RELAY_KEY_UNAVAILABLE);
  g_assert_null(gh_nip29_room_get_group(room));
  wait_read(room, GH_NIP29_READ_LIVE);
  drain();
  /* The relay's 39000 arrived but was not admitted without a verified key. */
  g_assert_null(gh_nip29_room_get_group(room));
  g_assert_cmpstr(gh_nip29_room_get_name(room), !=, "Pizza Lovers");
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* ---- outcome classes ------------------------------------------------------------ */

static void
test_classify(void)
{
  g_assert_cmpint(gh_nip29_classify_answer(9, GH_RELAY_PUBLISH_ACCEPTED, GH_RELAY_OK_PREFIX_NONE,
                                           "", 1), ==, GH_NIP29_OP_ACCEPTED);
  g_assert_cmpint(gh_nip29_classify_answer(9, GH_RELAY_PUBLISH_ACCEPTED,
                                           GH_RELAY_OK_PREFIX_DUPLICATE, "duplicate: have it", 1),
                  ==, GH_NIP29_OP_DUPLICATE);
  g_assert_cmpint(gh_nip29_classify_answer(9, GH_RELAY_PUBLISH_REJECTED,
                                           GH_RELAY_OK_PREFIX_DUPLICATE, "duplicate: have it", 1),
                  ==, GH_NIP29_OP_DUPLICATE);
  g_assert_cmpint(gh_nip29_classify_answer(9021, GH_RELAY_PUBLISH_REJECTED,
                                           GH_RELAY_OK_PREFIX_DUPLICATE,
                                           "duplicate: already a member", 1),
                  ==, GH_NIP29_OP_DUPLICATE);
  g_assert_cmpint(gh_nip29_classify_answer(9021, GH_RELAY_PUBLISH_REJECTED,
                                           GH_RELAY_OK_PREFIX_RESTRICTED,
                                           "restricted: your request is Pending approval", 1),
                  ==, GH_NIP29_OP_PENDING_APPROVAL);
  /* Prefix-less "waiting for review" is pending too, not a transient error. */
  g_assert_cmpint(gh_nip29_classify_answer(9021, GH_RELAY_PUBLISH_REJECTED,
                                           GH_RELAY_OK_PREFIX_NONE, "an admin will review it", 1),
                  ==, GH_NIP29_OP_PENDING_APPROVAL);
  /* Only a join request can be pending. */
  g_assert_cmpint(gh_nip29_classify_answer(9, GH_RELAY_PUBLISH_REJECTED,
                                           GH_RELAY_OK_PREFIX_RESTRICTED,
                                           "restricted: pending approval", 1),
                  ==, GH_NIP29_OP_REJECTED);
  g_assert_cmpint(gh_nip29_classify_answer(9021, GH_RELAY_PUBLISH_REJECTED,
                                           GH_RELAY_OK_PREFIX_BLOCKED, "blocked: no", 1),
                  ==, GH_NIP29_OP_REJECTED);
  g_assert_cmpint(gh_nip29_classify_answer(9, GH_RELAY_PUBLISH_REJECTED,
                                           GH_RELAY_OK_PREFIX_RATE_LIMITED, "rate-limited: slow",
                                           5), ==, GH_NIP29_OP_RETRYING);
  g_assert_cmpint(gh_nip29_classify_answer(9, GH_RELAY_PUBLISH_REJECTED, GH_RELAY_OK_PREFIX_ERROR,
                                           "error: oops", 1), ==, GH_NIP29_OP_RETRYING);
  g_assert_cmpint(gh_nip29_classify_answer(9, GH_RELAY_PUBLISH_REJECTED, GH_RELAY_OK_PREFIX_ERROR,
                                           "error: oops", GH_MESSAGE_STATUS_ERROR_ATTEMPTS),
                  ==, GH_NIP29_OP_REJECTED);
  g_assert_cmpint(gh_nip29_classify_answer(9, GH_RELAY_PUBLISH_CONNECTION_FAILED,
                                           GH_RELAY_OK_PREFIX_NONE, NULL, 9),
                  ==, GH_NIP29_OP_RETRYING);
  g_assert_cmpint(gh_nip29_classify_answer(9, GH_RELAY_PUBLISH_AUTH_REQUIRED,
                                           GH_RELAY_OK_PREFIX_AUTH_REQUIRED,
                                           "auth-required: members only", 1),
                  ==, GH_NIP29_OP_NOT_SENT);
  g_assert_cmpint(gh_nip29_op_result_to_message_status(GH_NIP29_OP_ACCEPTED, TRUE), ==,
                  GH_MESSAGE_STATUS_SENT);
  g_assert_cmpint(gh_nip29_op_result_to_message_status(GH_NIP29_OP_QUEUED, FALSE), ==,
                  GH_MESSAGE_STATUS_QUEUED_OFFLINE);
  g_assert_cmpint(gh_nip29_op_result_to_message_status(GH_NIP29_OP_REJECTED, TRUE), ==,
                  GH_MESSAGE_STATUS_NOT_SENT);
}

/* ---- join, read and write ----------------------------------------------------------- */

static void
test_join_open_group_and_chat(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "pizza", "Pizza Lovers");
  nip29_set_member(&relay, group, hex_bob, NULL);
  NostrEvent *hello = member_post(&relay, KEY_BOB, "pizza", "hello, pizza people");
  /* Nothing is asked of a group relay before the user joins a group on it. */
  drain();
  g_assert_cmpuint(relay.nip11_gets, ==, 0);
  g_assert_cmpuint(relay.reqs, ==, 0);

  g_autoptr(GhNip29Room) room = join(&f, &relay, "pizza", NULL);
  g_assert_cmpint(gh_nip29_room_get_join_state(room), ==, GH_NIP29_JOIN_REQUESTING);
  /* Listed as a conversation before its first message. */
  GhConversation *conversation = room_conversation(&f, room);
  g_assert_nonnull(conversation);
  g_assert_cmpint(gh_conversation_get_backend(conversation), ==, GH_CONVERSATION_BACKEND_NIP29);
  g_assert_false(gh_conversation_get_is_request(conversation));
  g_assert_null(gh_conversation_get_peers(conversation)[0]);

  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_name(room, "Pizza Lovers");
  g_assert_cmpint(gh_nip29_room_get_relay_key_state(room), ==, GH_NIP29_RELAY_KEY_PINNED);
  g_assert_cmpuint(relay.nip11_gets, ==, 1);
  g_assert_cmpstr(gh_nip29_group_get_relay_pubkey(gh_nip29_room_get_group(room)), ==, relay.pk);
  wait_read(room, GH_NIP29_READ_LIVE);
  wait_messages(f.model, gh_nip29_room_get_room_id(room), 1);
  g_assert_cmpstr(gh_conversation_get_title(conversation), ==, "Pizza Lovers");
  g_assert_cmpuint(gh_conversation_get_unread_count(conversation), ==, 0); /* joined history */

  /* A chat message: listed at once, carries h and `previous`, and is
   * accepted by the group relay. */
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) stored = gh_store_nip29_list_groups(f.store, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(stored->len, ==, 1);
  gint64 stored_id = ((GhStoreNip29Group *)g_ptr_array_index(stored, 0))->conversation_id;
  g_assert_true(gh_store_set_draft(f.store, stored_id, "hi all", &error));
  g_autoptr(GhNip29Op) op = gh_nip29_service_send(f.service, room, "hi all", &error);
  g_autofree gchar *draft = NULL;
  g_assert_true(gh_store_get_draft(f.store, stored_id, &draft, &error));
  g_assert_null(draft); /* cleared at enqueue, not at relay acknowledgement */
  g_assert_no_error(error);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 2);
  wait_relay_ok(&f, op);
  GhMessage *echo = gh_conversation_store_lookup_message(f.model, gh_nip29_op_get_event_id(op));
  g_assert_nonnull(echo);
  g_assert_true(gh_message_is_self(echo));
  g_assert_cmpint(gh_message_get_status(echo), ==, GH_MESSAGE_STATUS_SENT);
  NostrEvent *sent = nip29_last_received(&relay, 9);
  g_assert_nonnull(sent);
  g_assert_cmpstr(nip29_tag_value(sent, "h"), ==, "pizza");
  /* `previous` cites events seen from the group (the relay checked each one
   * exists): Bob's history and the relay's 9000 admitting the account. */
  NostrTag *previous = nip29_tag_find(sent, "previous");
  g_assert_nonnull(previous);
  gboolean cites_hello = FALSE;
  for (size_t i = 1; i < nostr_tag_size(previous); i++)
    cites_hello |= g_str_has_prefix(nip29_event_id(hello), nostr_tag_get(previous, i));
  g_assert_true(cites_hello);
  g_assert_cmpstr(nip29_event_id(sent), ==, gh_nip29_op_get_event_id(op));
  nostr_event_free(sent);

  /* A live message after EOSE; our own event comes back without a copy. */
  live_post(&relay, KEY_BOB, "pizza", "welcome!");
  wait_messages(f.model, gh_nip29_room_get_room_id(room), 3);
  drain();
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 3);
  g_assert_cmpuint(gh_conversation_get_unread_count(conversation), ==, 1);
  /* Nothing here asked to sign in. */
  g_assert_cmpuint(relay.auth_pubkeys->len, ==, 0);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* The same group id on two relays: two groups, two rooms, nothing shared,
 * and one relay's signed state is not admitted by the other's group. */
static void
test_same_id_two_relays_isolated(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay a, b;
  nip29_relay_init(&a);
  nip29_relay_init(&b);
  Nip29TestGroup *group_a = nip29_add_group(&a, "pizza", "Pizza on A");
  Nip29TestGroup *group_b = nip29_add_group(&b, "pizza", "Pizza on B");
  nip29_set_member(&a, group_a, hex_bob, NULL);
  nip29_set_member(&b, group_b, hex_bob, NULL);
  member_post(&a, KEY_BOB, "pizza", "only on A");
  member_post(&b, KEY_BOB, "pizza", "only on B");

  g_autoptr(GhNip29Room) room_a = join(&f, &a, "pizza", NULL);
  g_autoptr(GhNip29Room) room_b = join(&f, &b, "pizza", NULL);
  g_assert_true(room_a != room_b);
  g_assert_cmpstr(gh_nip29_room_get_room_id(room_a), !=, gh_nip29_room_get_room_id(room_b));
  wait_join(room_a, GH_NIP29_JOIN_MEMBER);
  wait_join(room_b, GH_NIP29_JOIN_MEMBER);
  wait_name(room_a, "Pizza on A");
  wait_name(room_b, "Pizza on B");
  wait_messages(f.model, gh_nip29_room_get_room_id(room_a), 1);
  wait_messages(f.model, gh_nip29_room_get_room_id(room_b), 1);
  wait_read(room_a, GH_NIP29_READ_LIVE);
  wait_read(room_b, GH_NIP29_READ_LIVE);
  GhConversation *conversation_a = room_conversation(&f, room_a);
  GhConversation *conversation_b = room_conversation(&f, room_b);
  g_assert_true(conversation_a != conversation_b);
  g_autoptr(GhMessage) first_a = g_list_model_get_item(G_LIST_MODEL(conversation_a), 0);
  g_autoptr(GhMessage) first_b = g_list_model_get_item(G_LIST_MODEL(conversation_b), 0);
  g_assert_cmpstr(gh_message_get_content(first_a), ==, "only on A");
  g_assert_cmpstr(gh_message_get_content(first_b), ==, "only on B");
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation_a)), ==, 1);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation_b)), ==, 1);

  /* A's relay-signed metadata replayed on B (a fork's state) is not B's. */
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("d", "pizza", NULL));
  nostr_tags_append(tags, nostr_tag_new("name", "Hijacked", NULL));
  nip29_store(&b, nip29_relay_sign(&a, 39000, tags, NULL));
  /* B's group asks B's NIP-11 again (once), finds the same key, drops it. */
  wait_count(&b.nip11_gets, 2);
  drain();
  g_assert_cmpstr(gh_nip29_room_get_name(room_b), ==, "Pizza on B");
  g_assert_cmpstr(gh_nip29_room_get_name(room_a), ==, "Pizza on A");
  g_assert_cmpstr(gh_nip29_group_get_relay_pubkey(gh_nip29_room_get_group(room_b)), ==, b.pk);

  /* A message on A never reaches B's room. */
  live_post(&a, KEY_BOB, "pizza", "second on A");
  wait_messages(f.model, gh_nip29_room_get_room_id(room_a), 2);
  drain();
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation_b)), ==, 1);
  fixture_down(&f);
  nip29_relay_clear(&a);
  nip29_relay_clear(&b);
}

static void
test_pending_then_admission(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "garden", "Gardeners");
  group->join_policy = NIP29_JOIN_PENDING;
  nip29_set_member(&relay, group, hex_carol, "admin");

  g_autoptr(GhNip29Room) room = join(&f, &relay, "garden", NULL);
  wait_join(room, GH_NIP29_JOIN_PENDING);
  g_assert_nonnull(strstr(gh_nip29_room_get_detail(room), "pending approval"));
  g_assert_true(g_hash_table_contains(group->pending, hex_alice));
  wait_read(room, GH_NIP29_READ_LIVE);
  /* The admin admits the request: a relay-signed 9000 and a new 39002. */
  nip29_admit(&relay, group, hex_alice);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  MemberWait listed_wait = { room, hex_alice };
  gh_test_spin_until(member_listed, &listed_wait);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

typedef struct {
  gboolean done;
  gboolean ok;
  GError *error;
} ForgetResult;

static void
forget_done(GObject *service, GAsyncResult *result, gpointer data)
{
  ForgetResult *out = data;
  out->ok = gh_nip29_service_forget_finish(GH_NIP29_SERVICE(service), result, &out->error);
  out->done = TRUE;
}

static gboolean
forget_completed(gpointer data)
{
  return ((ForgetResult *)data)->done;
}

static gint
deny_owner_group_delete(gpointer data, gint action, const gchar *table,
                        const gchar *column, const gchar *db, const gchar *trigger)
{
  (void)data; (void)column; (void)db; (void)trigger;
  return action == SQLITE_DELETE && g_strcmp0(table, "nip29_groups") == 0
    ? SQLITE_DENY : SQLITE_OK;
}

static void
test_denied_and_closed(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *vip = nip29_add_group(&relay, "vip", "VIP");
  vip->join_policy = NIP29_JOIN_DENY;
  Nip29TestGroup *club = nip29_add_group(&relay, "club", "The Club");
  club->closed = TRUE;
  g_ptr_array_add(club->invites, g_strdup("SECRET-1"));
  nip29_publish_state(&relay, club);

  g_autoptr(GhNip29Room) denied = join(&f, &relay, "vip", NULL);
  wait_join(denied, GH_NIP29_JOIN_DENIED);
  g_assert_cmpstr(gh_nip29_room_get_detail(denied), ==, "blocked: you may not join this group");

  g_autoptr(GhNip29Room) closed = join(&f, &relay, "club", NULL);
  wait_join(closed, GH_NIP29_JOIN_CLOSED);
  g_assert_true(gh_nip29_room_get_is_closed(closed));
  /* Nothing is read from a group the account is not in. */
  wait_read(closed, GH_NIP29_READ_IDLE);

  /* With the invite code the same group admits the account. */
  g_autoptr(GhNip29Room) again = join(&f, &relay, "club", "SECRET-1");
  g_assert_true(again == closed);
  wait_join(closed, GH_NIP29_JOIN_MEMBER);
  NostrEvent *request = nip29_last_received(&relay, 9021);
  g_assert_cmpstr(nip29_tag_value(request, "code"), ==, "SECRET-1");
  nostr_event_free(request);

  /* A group that is not joined can be forgotten; one that is, cannot. */
  g_autoptr(GError) error = NULL;
  g_assert_false(gh_nip29_service_forget(f.service, closed, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
  g_clear_error(&error);
  g_autoptr(GBytes) key = fixture_key();
  g_assert_true(gh_store_enable_worker(f.store, key, &error));
  g_assert_no_error(error);
  sqlite3 *db = gh_store_get_db(f.store);
  sqlite3_set_authorizer(db, deny_owner_group_delete, NULL);
  ForgetResult result = { 0 };
  gh_nip29_service_forget_async(f.service, denied, forget_done, &result);
  g_assert_nonnull(room_conversation(&f, denied));
  gh_test_spin_until(forget_completed, &result);
  g_assert_no_error(result.error);
  g_assert_true(result.ok);
  sqlite3_set_authorizer(db, NULL, NULL);
  g_autoptr(GPtrArray) rows = gh_store_nip29_list_groups(f.store, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(rows->len, ==, 1);
  g_assert_cmpstr(((GhStoreNip29Group *)g_ptr_array_index(rows, 0))->group_id, ==, "club");
  g_assert_null(room_conversation(&f, denied));
  g_autoptr(GhNip29Room) gone = gh_nip29_service_lookup(f.service, relay.url, "vip");
  g_assert_null(gone);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* How often the quoted group id appears in a REQ frame. */
static guint
req_mentions(const gchar *frame, const gchar *group_id)
{
  g_autofree gchar *quoted = g_strdup_printf("\"%s\"", group_id);
  guint n = 0;
  for (const gchar *at = strstr(frame, quoted); at; at = strstr(at + 1, quoted))
    n++;
  return n;
}

/* The relay's latest answered REQ no longer asks for "club". */
static gboolean
club_dropped(gpointer data)
{
  Nip29Relay *relay = data;
  return relay->req_frames->len > 0 &&
         req_mentions(g_ptr_array_index(relay->req_frames, relay->req_frames->len - 1),
                      "club") == 0;
}

/* The held REQ that asks for "pub" (the rebuilt one), or NULL. */
static Nip29HeldReq *
held_for_pub(Nip29Relay *relay)
{
  for (guint i = 0; i < relay->held_reqs->len; i++) {
    Nip29HeldReq *held = g_ptr_array_index(relay->held_reqs, i);
    if (req_mentions(held->text, "pub") > 0)
      return held;
  }
  return NULL;
}

static gboolean
pub_asked(gpointer data)
{
  return held_for_pub(data) != NULL;
}

static gboolean
nothing_subscribed(gpointer data)
{
  return ((Nip29Relay *)data)->subs->len == 0;
}

/* nostrc-kfso: the relay's refusal (OK false, on the publish connection)
 * comes before the group state that says the group is closed (on the REQ's
 * connection). The refused room is DENIED at first and reads nothing of the
 * group but its 39000-39003 until that REQ's answer ends: the state makes it
 * CLOSED, and after the EOSE the group is no longer asked for. A group
 * joined meanwhile rebuilds the REQ with the refused group's state only. */
static void
test_refused_before_state(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *club = nip29_add_group(&relay, "club", "The Club");
  club->closed = TRUE;
  nip29_publish_state(&relay, club);
  nip29_add_group(&relay, "pub", "The Pub");
  relay.hold_reqs = TRUE;

  g_autoptr(GhNip29Room) closed = join(&f, &relay, "club", NULL);
  wait_join(closed, GH_NIP29_JOIN_DENIED);
  g_assert_false(gh_nip29_room_get_is_closed(closed));
  g_assert_cmpint(gh_nip29_room_get_read_state(closed), ==, GH_NIP29_READ_IDLE);
  g_assert_cmpstr(gh_nip29_room_get_detail(closed), ==, "restricted: this group is closed");
  /* Its REQ stays: the answer to it carries the state. */
  wait_count(&relay.held_reqs->len, 1);

  g_autoptr(GhNip29Room) open = join(&f, &relay, "pub", NULL);
  gh_test_spin_until(pub_asked, &relay);
  Nip29HeldReq *rebuilt = held_for_pub(&relay);
  g_assert_cmpuint(req_mentions(rebuilt->text, "club"), ==, 1); /* #d of 39000-39003 only */
  g_assert_cmpuint(req_mentions(rebuilt->text, "pub"), >, 1);   /* state and messages */

  nip29_release_reqs(&relay);
  wait_join(closed, GH_NIP29_JOIN_CLOSED);
  g_assert_true(gh_nip29_room_get_is_closed(closed));
  g_assert_cmpstr(gh_nip29_room_get_detail(closed), ==, "restricted: this group is closed");
  gh_test_spin_until(club_dropped, &relay);
  g_assert_cmpint(gh_nip29_room_get_read_state(closed), ==, GH_NIP29_READ_IDLE);
  wait_join(open, GH_NIP29_JOIN_MEMBER);
  wait_read(open, GH_NIP29_READ_LIVE);
  wait_name(open, "The Pub");
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* The relay key comes last (nostrc-kfso): the closed group's 39000 came
 * before the REQ's EOSE but is held back without a key; the refusal left the
 * group unread. When the key arrives the held state is admitted all the
 * same, and the refusal is CLOSED. */
static void
test_refused_state_after_eose(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *club = nip29_add_group(&relay, "club", "The Club");
  club->closed = TRUE;
  nip29_publish_state(&relay, club);
  relay.hold_nip11 = TRUE;

  g_autoptr(GhNip29Room) closed = join(&f, &relay, "club", NULL);
  wait_join(closed, GH_NIP29_JOIN_DENIED);
  wait_count(&relay.nip11_gets, 1);
  wait_count(&relay.reqs, 1);
  /* The REQ answered and closed: nothing of the group is read any more. */
  gh_test_spin_until(nothing_subscribed, &relay);
  g_assert_false(gh_nip29_room_get_is_closed(closed));
  g_assert_cmpint(gh_nip29_room_get_relay_key_state(closed), ==, GH_NIP29_RELAY_KEY_UNKNOWN);

  nip29_release_nip11(&relay);
  wait_join(closed, GH_NIP29_JOIN_CLOSED);
  g_assert_true(gh_nip29_room_get_is_closed(closed));
  g_assert_cmpint(gh_nip29_room_get_relay_key_state(closed), ==, GH_NIP29_RELAY_KEY_PINNED);
  g_assert_cmpint(gh_nip29_room_get_read_state(closed), ==, GH_NIP29_READ_IDLE);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* "duplicate:" is accepted, never an error: a join of a member is MEMBER. */
static void
test_duplicate(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "old-friends", "Old friends");
  nip29_set_member(&relay, group, hex_alice, NULL);
  g_autoptr(GhNip29Room) room = join(&f, &relay, "old-friends", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  g_assert_null(gh_nip29_room_get_detail(room));
  g_autoptr(GPtrArray) ops = gh_nip29_outbox_dup_ops(gh_nip29_service_get_outbox(f.service));
  g_assert_cmpuint(ops->len, ==, 1);
  wait_op(g_ptr_array_index(ops, 0), GH_NIP29_OP_DUPLICATE);
  g_assert_cmpstr(gh_nip29_op_get_relay_message(g_ptr_array_index(ops, 0)), ==,
                  "duplicate: already a member");
  /* Joining a member group again sends nothing. */
  g_autoptr(GhNip29Room) same = join(&f, &relay, "old-friends", NULL);
  g_assert_true(same == room);
  g_autoptr(GPtrArray) after = gh_nip29_outbox_dup_ops(gh_nip29_service_get_outbox(f.service));
  g_assert_cmpuint(after->len, ==, 1);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

static void
test_admin_and_non_admin(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *kitchen = nip29_add_group(&relay, "kitchen", "Kitchen");
  g_ptr_array_add(kitchen->extra_tags, g_strsplit("x-rules|no pineapple", "|", -1));
  nip29_set_member(&relay, kitchen, hex_alice, "admin");
  nip29_set_member(&relay, kitchen, hex_bob, NULL);
  Nip29TestGroup *diner = nip29_add_group(&relay, "diner", "Diner");
  nip29_set_member(&relay, diner, hex_carol, "admin");
  nip29_set_member(&relay, diner, hex_alice, NULL);
  Nip29TestGroup *cafe = nip29_add_group(&relay, "cafe", "Cafe");
  nip29_set_member(&relay, cafe, hex_carol, "admin");
  nip29_set_member(&relay, cafe, hex_alice, "moderator");
  NostrEvent *spam = member_post(&relay, KEY_BOB, "kitchen", "buy pineapple");
  g_autofree gchar *spam_id = g_strdup(nip29_event_id(spam));

  g_autoptr(GhNip29Room) kitchen_room = join(&f, &relay, "kitchen", NULL);
  g_autoptr(GhNip29Room) diner_room = join(&f, &relay, "diner", NULL);
  g_autoptr(GhNip29Room) cafe_room = join(&f, &relay, "cafe", NULL);
  wait_join(kitchen_room, GH_NIP29_JOIN_MEMBER);
  wait_join(diner_room, GH_NIP29_JOIN_MEMBER);
  wait_join(cafe_room, GH_NIP29_JOIN_MEMBER);
  gh_test_spin_until(admins_known, kitchen_room);
  gh_test_spin_until(admins_known, diner_room);
  gh_test_spin_until(admins_known, cafe_room);
  wait_messages(f.model, gh_nip29_room_get_room_id(kitchen_room), 1);
  /* The member lists can admit the account before its 9021s are answered:
   * let them be, so that "nothing is sent" counts from a settled relay. */
  gh_test_spin_until(ops_settled, gh_nip29_service_get_outbox(f.service));

  /* Non-admin: refused locally, nothing is signed or sent. */
  guint received = relay.received->len;
  guint signs = f.mock.calls;
  g_autoptr(GError) error = NULL;
  g_assert_cmpint(gh_nip29_room_check_permission(diner_room, NOSTR_PERMISSION_PUT_USER), ==,
                  GH_NIP29_AUTHZ_DENIED_NOT_ADMIN);
  g_assert_null(gh_nip29_service_put_user(f.service, diner_room, hex_bob, NULL, NULL, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_clear_error(&error);
  drain();
  g_assert_cmpuint(relay.received->len, ==, received);
  g_assert_cmpuint(f.mock.calls, ==, signs);

  /* Unknown role capabilities: attempted, the relay refuses, nothing
   * changes locally. */
  g_assert_cmpint(gh_nip29_room_check_permission(cafe_room, NOSTR_PERMISSION_PUT_USER), ==,
                  GH_NIP29_AUTHZ_UNKNOWN_POLICY);
  g_autoptr(GhNip29Op) refused = gh_nip29_service_put_user(f.service, cafe_room, hex_bob, NULL,
                                                           NULL, &error);
  g_assert_no_error(error);
  wait_op(refused, GH_NIP29_OP_REJECTED);
  g_assert_cmpstr(gh_nip29_op_get_relay_message(refused), ==,
                  "restricted: you are not allowed to do that");
  g_assert_cmpint(gh_nip29_group_lookup_member(gh_nip29_room_get_group(cafe_room), hex_bob), ==,
                  GH_NIP29_MEMBERSHIP_UNKNOWN);

  /* With the relay's role policy the moderator's rights are known. */
  GhNip29RolePolicy *policy = gh_nip29_role_policy_new();
  const nostr_permission_t all[] = { NOSTR_PERMISSION_PUT_USER, NOSTR_PERMISSION_REMOVE_USER,
                                     NOSTR_PERMISSION_EDIT_METADATA,
                                     NOSTR_PERMISSION_DELETE_EVENT,
                                     NOSTR_PERMISSION_CREATE_INVITE };
  const nostr_permission_t delete_only[] = { NOSTR_PERMISSION_DELETE_EVENT };
  g_assert_true(gh_nip29_role_policy_set_role(policy, "admin", all, G_N_ELEMENTS(all), NULL));
  g_assert_true(gh_nip29_role_policy_set_role(policy, "moderator", delete_only, 1, NULL));
  gh_nip29_service_set_role_policy(f.service, relay.url, policy);
  g_assert_cmpint(gh_nip29_room_check_permission(cafe_room, NOSTR_PERMISSION_PUT_USER), ==,
                  GH_NIP29_AUTHZ_DENIED_BY_POLICY);
  g_assert_null(gh_nip29_service_put_user(f.service, cafe_room, hex_bob, NULL, NULL, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_clear_error(&error);
  g_assert_cmpint(gh_nip29_room_check_permission(cafe_room, NOSTR_PERMISSION_DELETE_EVENT), ==,
                  GH_NIP29_AUTHZ_ALLOWED);

  /* Admin: every operation goes through and the relay's state follows. */
  g_assert_cmpint(gh_nip29_room_check_permission(kitchen_room, NOSTR_PERMISSION_PUT_USER), ==,
                  GH_NIP29_AUTHZ_ALLOWED);
  const gchar *const roles[] = { "moderator", NULL };
  g_autoptr(GhNip29Op) put = gh_nip29_service_put_user(f.service, kitchen_room, hex_carol, roles,
                                                       "welcome", &error);
  g_assert_no_error(error);
  wait_relay_ok(&f, put);
  MemberWait carol = { kitchen_room, hex_carol };
  gh_test_spin_until(member_listed, &carol);

  g_autoptr(GhNip29Metadata) metadata =
    gh_nip29_group_dup_metadata(gh_nip29_room_get_group(kitchen_room));
  g_free(metadata->name);
  metadata->name = g_strdup("Test Kitchen");
  g_autoptr(GhNip29Op) edit = gh_nip29_service_edit_metadata(f.service, kitchen_room, metadata,
                                                             NULL, &error);
  g_assert_no_error(error);
  wait_relay_ok(&f, edit);
  NostrEvent *edit_event = nip29_last_received(&relay, 9002);
  g_assert_cmpstr(nip29_tag_value(edit_event, "x-rules"), ==, "no pineapple"); /* kept */
  nostr_event_free(edit_event);
  wait_name(kitchen_room, "Test Kitchen");
  g_assert_cmpstr(gh_conversation_get_title(room_conversation(&f, kitchen_room)), ==,
                  "Test Kitchen");

  g_autoptr(GhNip29Op) removed = gh_nip29_service_delete_event(f.service, kitchen_room, spam_id,
                                                               "spam", &error);
  g_assert_no_error(error);
  wait_relay_ok(&f, removed);
  /* The deleted message leaves the room (and is never cited again). */
  g_assert_null(gh_conversation_store_lookup_message(f.model, spam_id));
  g_autoptr(GhNip29Op) invite = gh_nip29_service_create_invite(f.service, kitchen_room,
                                                               "KITCHEN-2", NULL, &error);
  g_assert_no_error(error);
  wait_relay_ok(&f, invite);
  g_assert_cmpstr(g_ptr_array_index(kitchen->invites, kitchen->invites->len - 1), ==, "KITCHEN-2");
  g_autoptr(GhNip29Op) kick = gh_nip29_service_remove_user(f.service, kitchen_room, hex_carol,
                                                           NULL, &error);
  g_assert_no_error(error);
  wait_relay_ok(&f, kick);
  gh_test_spin_until(member_gone, &carol);
  /* The moderator deletes in the cafe (ALLOWED by the policy). */
  NostrEvent *cafe_spam = live_post(&relay, KEY_CAROL, "cafe", "oops");
  g_autoptr(GhNip29Op) moderate = gh_nip29_service_delete_event(
    f.service, cafe_room, nip29_event_id(cafe_spam), NULL, &error);
  g_assert_no_error(error);
  wait_relay_ok(&f, moderate);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* nostrc-i1sk: the role policy comes from the relay's own NIP-11
 * "software" (fetched with its key), so a groups_relay admin's rights are
 * ALLOWED without any caller policy; what the software does not grant is
 * DENIED_BY_POLICY, and a role it does not define stays unknown. */
static void
test_role_policy_from_nip11(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  relay.nip11_software = "https://github.com/verse-pbc/groups_relay";
  Nip29TestGroup *kitchen = nip29_add_group(&relay, "kitchen", "Kitchen");
  nip29_set_member(&relay, kitchen, hex_alice, "admin");
  Nip29TestGroup *cafe = nip29_add_group(&relay, "cafe", "Cafe");
  nip29_set_member(&relay, cafe, hex_carol, "admin");
  nip29_set_member(&relay, cafe, hex_alice, "moderator");

  g_autoptr(GhNip29Room) kitchen_room = join(&f, &relay, "kitchen", NULL);
  g_autoptr(GhNip29Room) cafe_room = join(&f, &relay, "cafe", NULL);
  wait_join(kitchen_room, GH_NIP29_JOIN_MEMBER);
  wait_join(cafe_room, GH_NIP29_JOIN_MEMBER);
  gh_test_spin_until(admins_known, kitchen_room);
  gh_test_spin_until(admins_known, cafe_room);
  g_assert_cmpuint(relay.nip11_gets, ==, 1);

  const nostr_permission_t granted[] = { NOSTR_PERMISSION_PUT_USER, NOSTR_PERMISSION_REMOVE_USER,
                                         NOSTR_PERMISSION_EDIT_METADATA,
                                         NOSTR_PERMISSION_DELETE_EVENT,
                                         NOSTR_PERMISSION_CREATE_INVITE };
  for (gsize i = 0; i < G_N_ELEMENTS(granted); i++)
    g_assert_cmpint(gh_nip29_room_check_permission(kitchen_room, granted[i]), ==,
                    GH_NIP29_AUTHZ_ALLOWED);
  g_assert_cmpint(gh_nip29_room_check_permission(kitchen_room, NOSTR_PERMISSION_UPDATE_PIN_LIST),
                  ==, GH_NIP29_AUTHZ_DENIED_BY_POLICY);
  g_assert_cmpint(gh_nip29_room_check_permission(cafe_room, NOSTR_PERMISSION_DELETE_EVENT), ==,
                  GH_NIP29_AUTHZ_UNKNOWN_POLICY);

  /* ALLOWED is acted on: the operation is signed, sent and accepted. */
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNip29Op) put = gh_nip29_service_put_user(f.service, kitchen_room, hex_carol, NULL,
                                                       NULL, &error);
  g_assert_no_error(error);
  wait_relay_ok(&f, put);
  MemberWait carol = { kitchen_room, hex_carol };
  gh_test_spin_until(member_listed, &carol);

  /* A caller's policy for the relay wins; clearing it restores the learnt one. */
  GhNip29RolePolicy *policy = gh_nip29_role_policy_new();
  const nostr_permission_t delete_only[] = { NOSTR_PERMISSION_DELETE_EVENT };
  g_assert_true(gh_nip29_role_policy_set_role(policy, "admin", delete_only, 1, NULL));
  gh_nip29_service_set_role_policy(f.service, relay.url, policy);
  g_assert_cmpint(gh_nip29_room_check_permission(kitchen_room, NOSTR_PERMISSION_PUT_USER), ==,
                  GH_NIP29_AUTHZ_DENIED_BY_POLICY);
  gh_nip29_service_set_role_policy(f.service, relay.url, NULL);
  g_assert_cmpint(gh_nip29_room_check_permission(kitchen_room, NOSTR_PERMISSION_PUT_USER), ==,
                  GH_NIP29_AUTHZ_ALLOWED);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* A 39002 that does not list the account is never "not a member". */
static void
test_partial_member_list(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "crowd", "Big crowd");
  group->partial_members = TRUE;
  nip29_set_member(&relay, group, hex_carol, "admin");
  nip29_set_member(&relay, group, hex_bob, NULL);
  g_autoptr(GhNip29Room) room = join(&f, &relay, "crowd", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_members(room, GH_NIP29_MEMBERS_PARTIAL);
  MemberWait carol = { room, hex_carol };
  gh_test_spin_until(member_listed, &carol);
  g_assert_true(g_hash_table_contains(group->members, hex_alice));
  g_assert_cmpint(gh_nip29_group_lookup_member(gh_nip29_room_get_group(room), hex_alice), ==,
                  GH_NIP29_MEMBERSHIP_UNKNOWN);
  g_assert_cmpint(gh_nip29_group_lookup_member(gh_nip29_room_get_group(room), hex_bob), ==,
                  GH_NIP29_MEMBERSHIP_UNKNOWN);
  drain();
  g_assert_cmpint(gh_nip29_room_get_join_state(room), ==, GH_NIP29_JOIN_MEMBER);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* A private group relay demands NIP-42 AUTH: reads and writes sign in as the
 * account (§4.3 GROUP); a relay that refuses the sign-in is shown as such. */
static void
test_auth_and_closed(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay, refusing;
  nip29_relay_init(&relay);
  nip29_relay_init(&refusing);
  relay.require_auth = TRUE;
  refusing.require_auth = TRUE;
  refusing.refuse_auth = TRUE;
  Nip29TestGroup *secret = nip29_add_group(&relay, "secret", "Secret society");
  secret->private_ = TRUE;
  nip29_set_member(&relay, secret, hex_bob, NULL);
  member_post(&relay, KEY_BOB, "secret", "members only");
  nip29_add_group(&refusing, "locked", "Locked");

  g_autoptr(GhNip29Room) room = join(&f, &relay, "secret", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_read(room, GH_NIP29_READ_LIVE);
  wait_messages(f.model, gh_nip29_room_get_room_id(room), 1);
  g_assert_true(gh_nip29_room_get_is_private(room));
  g_assert_cmpuint(relay.closed_reqs, >=, 1);
  g_assert_cmpuint(relay.auth_ok, >=, 2); /* the REQ and the join, each on its connection */
  for (guint i = 0; i < relay.auth_pubkeys->len; i++)
    g_assert_cmpstr(g_ptr_array_index(relay.auth_pubkeys, i), ==, hex_alice);

  g_autoptr(GhNip29Room) locked = join(&f, &refusing, "locked", NULL);
  wait_join(locked, GH_NIP29_JOIN_NOT_SENT);
  g_assert_nonnull(strstr(gh_nip29_room_get_detail(locked), "auth-required"));
  fixture_down(&f);
  nip29_relay_clear(&relay);
  nip29_relay_clear(&refusing);
}

typedef struct {
  GhTestSigner *mock;
  guint held;
} HeldWait;

static gboolean
signer_held(gpointer data)
{
  HeldWait *wait = data;
  return wait->mock->held->len >= wait->held;
}

/* Restart restores joined groups (state, verified snapshots, messages, key)
 * without asking NIP-11 again, and resumes from the sync cursor. */
static void
test_restart_restores(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "pizza", "Pizza Lovers");
  nip29_set_member(&relay, group, hex_bob, NULL);
  member_post(&relay, KEY_BOB, "pizza", "before the restart");
  g_autoptr(GhNip29Room) room = join(&f, &relay, "pizza", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_name(room, "Pizza Lovers");
  wait_read(room, GH_NIP29_READ_LIVE);
  wait_messages(f.model, gh_nip29_room_get_room_id(room), 1);
  g_autofree gchar *room_id = g_strdup(gh_nip29_room_get_room_id(room));
  g_clear_object(&room);
  guint gets = relay.nip11_gets;
  guint reqs = relay.reqs;

  restart(&f);
  g_autoptr(GhNip29Room) restored = gh_nip29_service_lookup(f.service, relay.url, "pizza");
  g_assert_nonnull(restored);
  g_assert_cmpint(gh_nip29_room_get_join_state(restored), ==, GH_NIP29_JOIN_MEMBER);
  g_assert_cmpstr(gh_nip29_room_get_name(restored), ==, "Pizza Lovers");
  g_assert_cmpint(gh_nip29_room_get_relay_key_state(restored), ==, GH_NIP29_RELAY_KEY_PINNED);
  g_assert_cmpint(gh_nip29_room_get_members_state(restored), ==, GH_NIP29_MEMBERS_PARTIAL);
  GhConversation *conversation = gh_conversation_store_lookup(f.model, room_id);
  g_assert_nonnull(conversation);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 1);
  g_assert_cmpstr(gh_conversation_get_title(conversation), ==, "Pizza Lovers");
  g_assert_cmpuint(gh_conversation_get_unread_count(conversation), ==, 0);
  wait_count(&relay.reqs, reqs + 1);
  wait_read(restored, GH_NIP29_READ_LIVE);
  g_assert_cmpuint(relay.nip11_gets, ==, gets);
  const gchar *req = g_ptr_array_index(relay.req_frames, relay.req_frames->len - 1);
  g_assert_nonnull(strstr(req, "\"since\""));
  /* It stays subscribed: a new message arrives. */
  live_post(&relay, KEY_BOB, "pizza", "after the restart");
  wait_messages(f.model, room_id, 2);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

typedef struct {
  GhReactionStore *model;
  GhStoreReactions *durable;
} Nip29Reactions;

static void
nip29_reactions_open(Fixture *f, Nip29Reactions *r)
{
  r->model = gh_reaction_store_new();
  r->durable = gh_store_reactions_new(f->store);
  g_assert_true(gh_store_reactions_attach(r->durable, r->model, NULL));
  f->reaction_store = r->model;
}

static void
nip29_reactions_close(Fixture *f, Nip29Reactions *r)
{
  f->reaction_store = NULL;
  gh_store_reactions_close(r->durable);
  g_clear_object(&r->durable);
  g_clear_object(&r->model);
}

static guint
nip29_reaction_count(Nip29Reactions *r, const gchar *target_id)
{
  GhReactionSummary *summary = gh_reaction_store_lookup(r->model, target_id);
  return summary ? gh_reaction_summary_get_total_count(summary) : 0;
}

typedef struct {
  Nip29Reactions *reactions;
  const gchar *target_id;
  guint count;
} Nip29ReactionWait;

static gboolean
nip29_reaction_reached(gpointer data)
{
  Nip29ReactionWait *wait = data;
  return nip29_reaction_count(wait->reactions, wait->target_id) == wait->count;
}

static void
post_peer_reaction(Nip29Relay *relay, const gchar *target_id,
                   const gchar *emoji, gint64 created_at)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, NOSTR_KIND_REACTION);
  nostr_event_set_created_at(event, created_at);
  nostr_event_set_content(event, emoji);
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("h", "switch-reactions", NULL));
  nostr_tags_append(tags, nostr_tag_new("e", target_id, NULL));
  nostr_event_set_tags(event, tags);
  g_assert_cmpint(nostr_event_sign(event, gh_test_secret[KEY_BOB]), ==, 0);
  nip29_store(relay, event);
}

static gboolean
alice_active(gpointer data)
{
  GhAccountController *accounts = data;
  return gh_account_controller_get_state(accounts) == GH_ACCOUNT_STATE_ACTIVE &&
         g_strcmp0(gh_account_controller_get_active_npub(accounts), npub_alice) == 0;
}

static gboolean
bob_active(gpointer data)
{
  GhAccountController *accounts = data;
  return gh_account_controller_get_state(accounts) == GH_ACCOUNT_STATE_ACTIVE &&
         g_strcmp0(gh_account_controller_get_active_npub(accounts), npub_bob) == 0;
}

static void
test_reactions_after_account_switch(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Reactions reactions = { 0 };
  service_down(&f);
  nip29_reactions_open(&f, &reactions);
  service_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "switch-reactions", "Reactions");
  nip29_set_member(&relay, group, hex_bob, NULL);
  member_post(&relay, KEY_BOB, "switch-reactions", "react to this");
  g_autoptr(GhNip29Room) room = join(&f, &relay, "switch-reactions", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_read(room, GH_NIP29_READ_LIVE);
  g_autofree gchar *room_id = g_strdup(gh_nip29_room_get_room_id(room));
  wait_messages(f.model, room_id, 1);
  GhConversation *conversation = gh_conversation_store_lookup(f.model, room_id);
  g_assert_nonnull(conversation);
  g_autoptr(GhMessage) message = g_list_model_get_item(G_LIST_MODEL(conversation), 0);
  g_assert_nonnull(message);
  g_autofree gchar *target_id = g_strdup(gh_message_get_rumor_id(message));
  g_autofree gchar *target_pubkey = g_strdup(gh_message_get_sender(message));
  g_autoptr(GBytes) key = fixture_key();
  g_assert_true(gh_store_enable_worker(f.store, key, NULL));
  g_auto(GhStoreGtkGuard) guard = gh_store_gtk_guard(f.store);
  post_peer_reaction(&relay, target_id, "👍", nip29_now(&relay));
  Nip29ReactionWait first_wait = { &reactions, target_id, 1 };
  gh_test_spin_until(nip29_reaction_reached, &first_wait);
  /* The reaction checkpoint is independent of the chat cursor. */
  live_post(&relay, KEY_BOB, "switch-reactions", "newer chat cursor");
  wait_messages(f.model, room_id, 2);
  gh_store_gtk_guard_clear(&guard);
  g_autoptr(GError) error = NULL;

  g_settings_set_string(f.settings, "current-npub", npub_bob);
  gh_account_controller_refresh(f.accounts);
  gh_test_spin_until(bob_active, f.accounts);
  g_assert_cmpint(gh_nip29_room_get_read_state(room), ==, GH_NIP29_READ_IDLE);
  service_down(&f);
  nip29_reactions_close(&f, &reactions);
  drain();
  gh_store_close(f.store);
  g_clear_object(&f.model);
  post_peer_reaction(&relay, target_id, "🔥", nip29_now(&relay));
  g_settings_set_string(f.settings, "current-npub", npub_alice);
  gh_account_controller_refresh(f.accounts);
  gh_test_spin_until(alice_active, f.accounts);
  f.store = store_open(f.data_dir, f.clock);
  model_up(&f);
  nip29_reactions_open(&f, &reactions);
  service_up(&f);
  g_assert_cmpuint(nip29_reaction_count(&reactions, target_id), ==, 1);
  g_clear_object(&room);
  room = gh_nip29_service_lookup(f.service, relay.url, "switch-reactions");
  g_assert_nonnull(room);
  wait_read(room, GH_NIP29_READ_LIVE);
  Nip29ReactionWait missed_wait = { &reactions, target_id, 2 };
  gh_test_spin_until(nip29_reaction_reached, &missed_wait);
  g_autoptr(GhNip29Op) second = gh_nip29_service_send_reaction(f.service, room, target_id,
                    target_pubkey, "9", "❤️", reactions.model, &error);
  g_assert_nonnull(second);
  g_assert_no_error(error);
  wait_op(second, GH_NIP29_OP_ACCEPTED);
  g_assert_cmpuint(nip29_reaction_count(&reactions, target_id), ==, 3);
  service_down(&f);
  nip29_reactions_close(&f, &reactions);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* The since of the last REQ's group message filter (0: none). */
static gint64
last_since(Nip29Relay *relay)
{
  g_assert_cmpuint(relay->req_frames->len, >, 0);
  const gchar *req = g_ptr_array_index(relay->req_frames, relay->req_frames->len - 1);
  const gchar *since = strstr(req, "\"since\":");
  return since ? g_ascii_strtoll(since + strlen("\"since\":"), NULL, 10) : 0;
}

/* The since-cursor moves only past what is stored with nothing missing
 * before it (W15 review non-blocking #1): a backfill cut off before its EOSE
 * (the connection dropped, or the app quit) leaves it where it was, so the
 * next REQ asks for that stretch again instead of skipping it for good;
 * the backfill's EOSE then commits it. */
static void
test_cursor_waits_for_eose(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "pizza", "Pizza Lovers");
  nip29_set_member(&relay, group, hex_bob, NULL);
  NostrEvent *first = member_post(&relay, KEY_BOB, "pizza", "an hour ago");
  const gint64 first_at = nostr_event_get_created_at(first);
  g_autoptr(GhNip29Room) room = join(&f, &relay, "pizza", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_read(room, GH_NIP29_READ_LIVE);
  g_autofree gchar *room_id = g_strdup(gh_nip29_room_get_room_id(room));
  wait_messages(f.model, room_id, 1);
  g_clear_object(&room);

  /* A message while the app is away (stored, not pushed live). */
  NostrEvent *later = nip29_member_event(gh_test_secret[KEY_BOB], 9, nip29_now(&relay), "pizza",
                                         "while you were away");
  const gint64 later_at = nostr_event_get_created_at(later);
  g_ptr_array_add(relay.events, later);

  /* The next REQ asks from the first backfill's EOSE; this backfill stores
   * the new message but is cut off before its EOSE. */
  relay.hold_eose = TRUE;
  guint reqs = relay.reqs;
  restart(&f);
  wait_count(&relay.reqs, reqs + 1);
  g_assert_cmpint(last_since(&relay), ==, first_at - GH_NIP29_SERVICE_CURSOR_OVERLAP);
  wait_messages(f.model, room_id, 2);
  g_autoptr(GhNip29Room) cut = gh_nip29_service_lookup(f.service, relay.url, "pizza");
  g_assert_cmpint(gh_nip29_room_get_read_state(cut), ==, GH_NIP29_READ_SYNCING);
  g_clear_object(&cut);

  /* So the next REQ still asks from before that stretch. */
  relay.hold_eose = FALSE;
  reqs = relay.reqs;
  restart(&f);
  wait_count(&relay.reqs, reqs + 1);
  g_assert_cmpint(last_since(&relay), ==, first_at - GH_NIP29_SERVICE_CURSOR_OVERLAP);
  g_autoptr(GhNip29Room) whole = gh_nip29_service_lookup(f.service, relay.url, "pizza");
  wait_read(whole, GH_NIP29_READ_LIVE);
  g_clear_object(&whole);

  /* That backfill ended with EOSE: the cursor moved to what it stored. */
  reqs = relay.reqs;
  restart(&f);
  wait_count(&relay.reqs, reqs + 1);
  g_assert_cmpint(last_since(&relay), ==, later_at - GH_NIP29_SERVICE_CURSOR_OVERLAP);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

typedef struct {
  GhRelayScope *scope;
  gint64 since;
} WorkerScope;

static gpointer
worker_scope_open(GhRelayScope *scope, const gchar *url, const NostrFilters *filters,
                  gpointer data, GError **error)
{
  (void)url;
  (void)error;
  WorkerScope *tap = data;
  g_clear_pointer(&tap->scope, gh_relay_scope_unref);
  tap->scope = gh_relay_scope_ref(scope);
  tap->since = 0;
  for (size_t i = 0; i < filters->count; i++)
    tap->since = MAX(tap->since, nostr_filter_get_since_i64(&filters->filters[i]));
  return tap;
}

static void
worker_scope_close(gpointer handle, gpointer data)
{
  g_assert_true(handle == data);
}

static void
count_worker_message(GhConversationStore *model, GhConversation *room, GhMessage *message,
                     gpointer data)
{
  (void)model;
  (void)room;
  (void)message;
  (*(guint *)data)++;
}

static gint64
stored_group_position(GhStore *store, const gchar *field)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) groups = gh_store_nip29_list_groups(store, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(groups->len, ==, 1);
  GhStoreNip29Group *group = g_ptr_array_index(groups, 0);
  json_t *record = json_loads(group->state_json, 0, NULL);
  g_assert_nonnull(record);
  json_t *cursor = json_object_get(record, field);
  g_assert_true(json_is_integer(cursor));
  gint64 result = json_integer_value(cursor);
  json_decref(record);
  return result;
}

static gint64
stored_group_cursor(GhStore *store)
{
  return stored_group_position(store, "cursor");
}

typedef struct {
  gboolean done;
  gint64 cursor;
  const gchar *field;
} RoomSaveBarrier;

static gboolean
read_saved_room_cursor(GhStore *store, gpointer data, GError **error)
{
  (void)error;
  RoomSaveBarrier *barrier = data;
  barrier->cursor = stored_group_position(store, barrier->field ? barrier->field : "cursor");
  return TRUE;
}

static void
room_cursor_read_done(gpointer data, const GError *error)
{
  g_assert_no_error(error);
  ((RoomSaveBarrier *)data)->done = TRUE;
}

static gboolean
room_cursor_read_complete(gpointer data)
{
  return ((RoomSaveBarrier *)data)->done;
}

static void
test_live_worker(gconstpointer data)
{
  gboolean fail_write = (GPOINTER_TO_INT(data) & 1) != 0;
  gboolean catchup = (GPOINTER_TO_INT(data) & 2) != 0;
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "pizza", "Pizza Lovers");
  nip29_set_member(&relay, group, hex_bob, NULL);
  g_autoptr(GhNip29Room) room = join(&f, &relay, "pizza", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_read(room, GH_NIP29_READ_LIVE);
  g_clear_object(&room);
  service_down(&f);
  g_autoptr(GBytes) key = fixture_key();
  g_assert_true(gh_store_enable_worker(f.store, key, NULL));
  static const GhRelayTransport transport = { worker_scope_open, worker_scope_close };
  WorkerScope tap = { 0 };
  f.scope_transport = &transport;
  f.scope_data = &tap;
  service_up(&f);
  room = gh_nip29_service_lookup(f.service, relay.url, "pizza");
  g_assert_nonnull(room);
  g_assert_nonnull(tap.scope);
  if (!catchup) {
    gh_relay_scope_eose(tap.scope, relay.url);
    wait_read(room, GH_NIP29_READ_LIVE);
  }
  drain();
  gint64 baseline = stored_group_cursor(f.store);
  guint published = 0;
  g_signal_connect(f.model, "message-added", G_CALLBACK(count_worker_message), &published);

  if (fail_write) {
    g_assert_true(gh_store_exec(f.store, "CREATE TRIGGER fail_live_insert BEFORE INSERT ON messages "
      "BEGIN SELECT RAISE(ABORT, 'test live admission failure'); END", NULL));
    g_test_expect_message(NULL, G_LOG_LEVEL_WARNING, "*could not store a group message*");
  }
  gint64 at = nip29_now(&relay);
  NostrEvent *post = nip29_member_event(gh_test_secret[KEY_BOB], 9, at, "pizza", "worker message");
  g_autofree gchar *id = g_strdup(nip29_event_id(post));
  NostrEvent *remove = nip29_relay_sign(&relay, NOSTR_KIND_SIMPLE_GROUP_DELETE_EVENT,
    nostr_tags_new(2, nostr_tag_new("h", "pizza", NULL), nostr_tag_new("e", id, NULL)), NULL);
  g_autofree gchar *post_json = nostr_event_serialize_compact(post);
  g_autofree gchar *remove_json = nostr_event_serialize_compact(remove);
  nostr_event_free(post);
  nostr_event_free(remove);

  /* Hold the SQLite writer while dispatching the ordered frames directly
   * through the scope. Neither publication nor the later notices can settle. */
  g_assert_true(gh_store_begin(f.store, NULL));
  g_auto(GhStoreGtkGuard) guard = gh_store_gtk_guard(f.store);
  gh_relay_scope_event(tap.scope, relay.url, post_json);
  gh_relay_scope_event(tap.scope, relay.url, remove_json);
  if (catchup)
    gh_relay_scope_eose(tap.scope, relay.url);
  else
    gh_relay_scope_notice(tap.scope, relay.url, GH_RELAY_NOTICE_DISCONNECTED, NULL, FALSE, NULL);
  g_assert_cmpuint(published, ==, 0);

  g_assert_cmpint(gh_nip29_room_get_read_state(room), ==,
                  catchup ? GH_NIP29_READ_SYNCING : GH_NIP29_READ_LIVE);
  gh_store_gtk_guard_clear(&guard);
  g_assert_cmpint(stored_group_cursor(f.store), ==, baseline);
  gh_store_rollback(f.store);

  guard = gh_store_gtk_guard(f.store);
  wait_read(room, catchup ? GH_NIP29_READ_LIVE : GH_NIP29_READ_DISCONNECTED);
  gh_store_gtk_guard_clear(&guard);
  if (fail_write)
    g_test_assert_expected_messages();
  g_assert_cmpuint(published, ==, fail_write ? 0 : 1);
  g_assert_null(gh_conversation_store_lookup_message(f.model, id));
  drain();
  gint64 settled = fail_write ? baseline : at;
  RoomSaveBarrier barrier = { 0 };
  gh_store_submit_read(f.store, read_saved_room_cursor, room_cursor_read_done, &barrier, NULL);
  gh_test_spin_until(room_cursor_read_complete, &barrier);
  g_assert_cmpint(barrier.cursor, ==, settled);
  g_assert_cmpint(stored_group_cursor(f.store), ==, settled);
  g_clear_object(&room);
  service_down(&f);
  service_up(&f);
  g_assert_cmpint(tap.since, ==, settled ? settled - GH_NIP29_SERVICE_CURSOR_OVERLAP : 0);
  fixture_down(&f);
  gh_relay_scope_unref(tap.scope);
  nip29_relay_clear(&relay);
}

typedef struct {
  guint settled;
} WorkerHistoryResult;

static void
hold_history_writer(GhConversationStore *model, GhConversation *room, GhMessage *message,
                    gpointer data)
{
  (void)model;
  (void)room;
  (void)message;
  g_assert_true(gh_store_begin(data, NULL));
}

static void
on_worker_history_page(GhNip29Room *room, gboolean committed, gpointer data)
{
  (void)room;
  WorkerHistoryResult *result = data;
  result->settled = committed ? 1 : 2;
}

static void
test_history_worker(gconstpointer data)
{
  gboolean fail_checkpoint = GPOINTER_TO_INT(data) == 1;
  gboolean overlap = GPOINTER_TO_INT(data) == 2;
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "pizza", "Pizza Lovers");
  nip29_set_member(&relay, group, hex_bob, NULL);
  g_autoptr(GhNip29Room) room = join(&f, &relay, "pizza", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_read(room, GH_NIP29_READ_LIVE);
  g_clear_object(&room);
  service_down(&f);
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) records = gh_store_nip29_list_groups(f.store, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(records->len, ==, 1);
  GhStoreNip29Group *record = g_ptr_array_index(records, 0);
  gint64 at = nip29_now(&relay);
  json_t *seed = json_loads(record->state_json, 0, NULL);
  g_assert_nonnull(seed);
  json_object_set_new(seed, "oldest_until", json_integer(at + 1));
  json_object_set_new(seed, "history_state", json_string("incomplete"));
  char *seed_record = json_dumps(seed, JSON_COMPACT);
  json_decref(seed);
  g_assert_true(gh_store_nip29_save_group(f.store, record->relay_url, record->group_id,
    record->relay_pubkey, seed_record, record->title, NULL, &error));
  free(seed_record);
  g_assert_no_error(error);
  g_autoptr(GBytes) key = fixture_key();
  g_assert_true(gh_store_enable_worker(f.store, key, NULL));
  static const GhRelayTransport transport = { worker_scope_open, worker_scope_close };
  WorkerScope tap = { 0 };
  f.scope_transport = &transport;
  f.scope_data = &tap;
  service_up(&f);
  room = gh_nip29_service_lookup(f.service, relay.url, "pizza");
  GhConversation *conversation = room_conversation(&f, room);
  g_assert_nonnull(conversation);
  g_assert_nonnull(tap.scope);
  GhRelayScope *live_scope = gh_relay_scope_ref(tap.scope);
  WorkerHistoryResult result = {0};
  guint published = 0;
  g_signal_connect(room, "history-page", G_CALLBACK(on_worker_history_page), &result);
  g_signal_connect(f.model, "message-added", G_CALLBACK(count_worker_message), &published);
  if (overlap)
    g_signal_connect(f.model, "message-added", G_CALLBACK(hold_history_writer), f.store);
  g_assert_true(gh_nip29_service_load_older(f.service, conversation, 1, NULL, &error));
  g_assert_no_error(error);
  g_assert_true(gh_nip29_room_history_pending(room));
  if (fail_checkpoint) {
    g_assert_true(gh_store_exec(f.store, "CREATE TRIGGER fail_history_edge BEFORE UPDATE ON nip29_groups "
      "WHEN json_extract(OLD.snapshot_json, '$.oldest_until') != "
      "json_extract(NEW.snapshot_json, '$.oldest_until') "
      "BEGIN SELECT RAISE(ABORT, 'test history checkpoint failure'); END", NULL));
    g_test_expect_message(NULL, G_LOG_LEVEL_WARNING, "*could not commit a group history page*");
  }
  NostrEvent *post = nip29_member_event(gh_test_secret[KEY_BOB], 9, at, "pizza", "worker history");
  g_autofree gchar *json = nostr_event_serialize_compact(post);
  nostr_event_free(post);

  g_assert_true(gh_store_begin(f.store, NULL));
  g_auto(GhStoreGtkGuard) guard = gh_store_gtk_guard(f.store);
  gh_relay_scope_event(tap.scope, relay.url, json);
  gh_relay_scope_eose(tap.scope, relay.url);
  g_assert_cmpuint(published, ==, 0);
  g_assert_cmpuint(result.settled, ==, 0);
  g_assert_true(gh_nip29_room_history_pending(room));
  gh_store_gtk_guard_clear(&guard);
  gh_store_rollback(f.store);

  /* The overlap case intentionally grabs the writer in a fixture signal
   * handler. The ordinary and rollback cases guard the complete page. */
  if (overlap) {
    wait_count(&published, 1);
    /* Admission has committed and its completion has submitted the page's
     * position. The signal handler is holding the writer for that job. */
    g_assert_cmpuint(result.settled, ==, 0);
    gh_relay_scope_eose(live_scope, relay.url);
    gh_store_rollback(f.store);
  }
  guard = gh_store_gtk_guard(f.store);
  wait_count(&result.settled, 1);
  gh_store_gtk_guard_clear(&guard);
  if (fail_checkpoint)
    g_test_assert_expected_messages();
  g_assert_cmpuint(result.settled, ==, fail_checkpoint ? 2 : 1);
  g_assert_cmpuint(published, ==, 1);
  g_clear_pointer(&records, g_ptr_array_unref);
  records = gh_store_nip29_list_groups(f.store, &error);
  g_assert_no_error(error);
  record = g_ptr_array_index(records, 0);
  json_t *snapshot = json_loads(record->state_json, 0, NULL);
  g_assert_nonnull(snapshot);
  g_assert_cmpint(g_strcmp0(json_string_value(json_object_get(snapshot, "history_state")),
                            "complete") == 0, ==, overlap);
  g_assert_cmpint(json_integer_value(json_object_get(snapshot, "oldest_until")), ==,
                  fail_checkpoint ? at + 1 : at);
  json_decref(snapshot);
  gh_relay_scope_unref(live_scope);
  fixture_down(&f);
  gh_relay_scope_unref(tap.scope);
  nip29_relay_clear(&relay);
}

/* A join queued while the signer waits survives a restart: the signer is
 * asked again (it was never signed) and the request then goes out. */
static void
test_onion_operation_in_system_mode(void)
{
  Fixture f;
  fixture_up(&f);
  g_autoptr(GhNetSession) previous = gh_net_session_dup_default();
  g_autoptr(GhNetSession) session = gh_net_session_new(NULL);
  gh_net_session_set_default(session);
  const gchar *url = "wss://example.onion";
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNip29GroupKey) key = gh_nip29_group_key_new(url, "pizza", &error);
  g_assert_no_error(error);
  gint64 id = 0;
  g_assert_true(gh_store_nip29_save_group(f.store, url, "pizza", "", NULL, NULL, &id, &error));
  GhNip29TemplateContext context = { .author_pubkey = hex_alice,
                                    .created_at = gh_clock_get_unix(f.clock) };
  g_autofree gchar *json = gh_nip29_template_chat(key, &context, "kept locally", &error);
  g_assert_no_error(error);
  GhNip29Outbox *outbox = gh_nip29_service_get_outbox(f.service);
  g_autoptr(GhNip29Op) op = gh_nip29_outbox_enqueue(outbox, id, json, &error);
  g_assert_no_error(error);
  g_assert_nonnull(op);
  wait_op(op, GH_NIP29_OP_NOT_SENT);
  g_assert_nonnull(strstr(gh_nip29_op_get_relay_message(op), "through Tor"));
  g_assert_null(gh_nip29_op_get_signed_json(op));
  g_assert_true(gh_nip29_op_get_can_retry(op));
  g_assert_cmpint(gh_nip29_op_get_next_attempt_at(op), ==, 0);
  gh_net_session_set_default(previous);
  fixture_down(&f);
}

static void
test_outbox_resumes_after_restart(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  nip29_add_group(&relay, "later", "Later");
  f.mock.hold = TRUE;
  g_autoptr(GhNip29Room) room = join(&f, &relay, "later", NULL);
  HeldWait held = { &f.mock, 1 };
  gh_test_spin_until(signer_held, &held);
  g_autoptr(GPtrArray) ops = gh_nip29_outbox_dup_ops(gh_nip29_service_get_outbox(f.service));
  g_assert_cmpuint(ops->len, ==, 1);
  g_assert_cmpint(gh_nip29_op_get_result(g_ptr_array_index(ops, 0)), ==,
                  GH_NIP29_OP_WAITING_FOR_SIGNER);
  g_autofree gchar *event_id = g_strdup(gh_nip29_op_get_event_id(g_ptr_array_index(ops, 0)));
  g_clear_pointer(&ops, g_ptr_array_unref);
  g_clear_object(&room);
  g_assert_cmpuint(relay.events_seen, ==, 0);

  restart(&f);
  held.held = 2;
  gh_test_spin_until(signer_held, &held);
  f.mock.hold = FALSE;
  gh_test_signer_release_all(&f.mock);
  g_autoptr(GhNip29Room) restored = gh_nip29_service_lookup(f.service, relay.url, "later");
  wait_join(restored, GH_NIP29_JOIN_MEMBER);
  NostrEvent *request = nip29_last_received(&relay, 9021);
  g_assert_cmpstr(nip29_event_id(request), ==, event_id); /* the stored event, not a new one */
  nostr_event_free(request);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* A newly joined group must page its first read, not just cursor-based
 * reconnects. The relay answers newest first and caps each REQ at 25. */
static void
test_first_read_history_paged_and_persisted(gconstpointer worker)
{
  Fixture f;
  fixture_up(&f);
  if (worker) {
    g_autoptr(GBytes) key = fixture_key();
    g_assert_true(gh_store_enable_worker(f.store, key, NULL));
  }
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "first-read", "History");
  nip29_set_member(&relay, group, hex_bob, NULL);
  for (guint i = 0; i < 120; i++) {
    g_autofree gchar *text = g_strdup_printf("first-read %u", i);
    g_ptr_array_add(relay.events,
                    nip29_member_event(gh_test_secret[KEY_BOB], 9, nip29_now(&relay),
                                       "first-read", text));
  }
  relay.max_limit = 25;
  g_autoptr(GhNip29Room) room = join(&f, &relay, "first-read", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  g_autofree gchar *room_id = g_strdup(gh_nip29_room_get_room_id(room));
  wait_stored(f.store, room_id, 120);
  wait_read(room, GH_NIP29_READ_LIVE);
  guint paged = 0;
  for (guint i = 0; i < relay.req_frames->len; i++)
    paged += strstr(g_ptr_array_index(relay.req_frames, i), "\"until\":") != NULL;
  g_assert_cmpuint(paged, >=, 4);

  restart(&f);
  GhConversation *conversation = gh_conversation_store_lookup(f.model, room_id);
  g_assert_nonnull(conversation);
  gh_conversation_window_set_active(conversation, TRUE);
  g_autoptr(GError) error = NULL;
  while (gh_conversation_get_has_older(conversation)) {
    guint loaded = 0;
    g_assert_true(gh_nip29_service_load_older(f.service, conversation,
                                               GH_STORE_NIP29_PAGE_SIZE, &loaded, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(loaded, >, 0);
  }
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 120);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* A capped relay holds more messages than one 16-page live backfill can
 * cover. The store receives them while the inactive model stays bounded;
 * Earlier Messages reaches the remainder over a historical REQ. */
static void
test_history_past_live_page_budget(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "long-history", "Long History");
  nip29_set_member(&relay, group, hex_bob, NULL);
  const guint total = GH_NIP29_SERVICE_MAX_PAGES * 25 + 30;
  for (guint i = 0; i < total; i++) {
    g_autofree gchar *text = g_strdup_printf("history %u", i);
    g_ptr_array_add(relay.events,
                    nip29_member_event(gh_test_secret[KEY_BOB], 9, nip29_now(&relay),
                                       "long-history", text));
  }
  relay.max_limit = 25;
  g_autoptr(GhNip29Room) room = join(&f, &relay, "long-history", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_read(room, GH_NIP29_READ_LIVE);
  GhConversation *conversation = room_conversation(&f, room);
  g_assert_nonnull(conversation);

  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) groups = gh_store_nip29_list_groups(f.store, &error);
  g_assert_no_error(error);
  gint64 conversation_id = 0;
  for (guint i = 0; i < groups->len; i++) {
    GhStoreNip29Group *record = g_ptr_array_index(groups, i);
    if (g_strcmp0(record->group_id, "long-history") == 0)
      conversation_id = record->conversation_id;
  }
  g_assert_cmpint(conversation_id, >, 0);
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint(sqlite3_prepare_v2(gh_store_get_db(f.store),
    "SELECT count(*) FROM messages WHERE conversation_id = ?", -1, &stmt, NULL), ==, SQLITE_OK);
  sqlite3_bind_int64(stmt, 1, conversation_id);
  g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
  guint stored = (guint)sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);
  guint listed = g_list_model_get_n_items(G_LIST_MODEL(conversation));
  g_test_message("history: relay=%u stored=%u listed=%u", total, stored, listed);
  g_assert_cmpuint(listed, <=, GH_CONVERSATION_WINDOW_OPEN);
  g_assert_cmpuint(stored, >=, listed);
  g_assert_cmpuint(stored, <=, total);
  if (stored < total) {
    g_assert_true(gh_conversation_get_has_older(conversation));
    gh_conversation_window_set_active(conversation, TRUE);
    for (guint page = 0; page < 30; page++) {
      guint loaded = 0;
      g_assert_true(gh_nip29_service_load_older(f.service, conversation,
                                                 GH_STORE_NIP29_PAGE_SIZE, &loaded, &error));
      if (loaded == 0)
        break; /* persisted history exhausted; network history starts */
    }
    g_assert_no_error(error);
    wait_stored(f.store, gh_nip29_room_get_room_id(room), total);
  }
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), <=,
                   GH_CONVERSATION_WINDOW_MAX);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* A restart in the middle of a historical batch keeps only EOSE-committed
 * pages; the next request resumes from that old edge, not the live cursor. */
static void
test_history_resumes_after_restart(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "resume-history", "History");
  nip29_set_member(&relay, group, hex_bob, NULL);
  const guint total = 850;
  for (guint i = 0; i < total; i++) {
    g_autofree gchar *text = g_strdup_printf("resume history %u", i);
    g_ptr_array_add(relay.events,
                    nip29_member_event(gh_test_secret[KEY_BOB], 9, nip29_now(&relay),
                                       "resume-history", text));
  }
  relay.max_limit = 25;
  g_autoptr(GhNip29Room) room = join(&f, &relay, "resume-history", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_read(room, GH_NIP29_READ_LIVE);
  g_autofree gchar *room_id = g_strdup(gh_nip29_room_get_room_id(room));
  GhConversation *conversation = room_conversation(&f, room);
  g_assert_nonnull(conversation);
  g_assert_true(gh_conversation_get_has_older(conversation));
  g_autoptr(GError) error = NULL;
  guint loaded = 0;
  gh_conversation_window_set_active(conversation, TRUE);
  for (guint page = 0; page < 30 && gh_conversation_get_floor(conversation, NULL, NULL); page++) {
    g_assert_true(gh_nip29_service_load_older(f.service, conversation,
                                               GH_STORE_NIP29_PAGE_SIZE, &loaded, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(loaded, >, 0);
  }
  g_assert_false(gh_conversation_get_floor(conversation, NULL, NULL));
  g_assert_true(gh_nip29_service_load_older(f.service, conversation,
                                             GH_STORE_NIP29_PAGE_SIZE, &loaded, &error));
  g_assert_no_error(error);
  wait_stored(f.store, room_id, 520);
  g_clear_object(&room); /* the service may now cancel a page without EOSE */
  restart(&f);
  room = gh_nip29_service_lookup(f.service, relay.url, "resume-history");
  g_assert_nonnull(room);
  conversation = room_conversation(&f, room);
  g_assert_nonnull(conversation);
  gh_conversation_window_set_active(conversation, TRUE);
  while (gh_conversation_get_floor(conversation, NULL, NULL)) {
    loaded = 0;
    g_assert_true(gh_nip29_service_load_older(f.service, conversation,
                                               GH_STORE_NIP29_PAGE_SIZE, &loaded, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(loaded, >, 0);
  }
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), <=,
                   GH_CONVERSATION_WINDOW_MAX);
  g_assert_true(gh_conversation_get_has_older(conversation));
  guint before = relay.req_frames->len;
  g_assert_true(gh_nip29_service_load_older(f.service, conversation,
                                             GH_STORE_NIP29_PAGE_SIZE, &loaded, &error));
  g_assert_no_error(error);
  wait_stored(f.store, room_id, total);
  g_assert_cmpuint(relay.req_frames->len, >, before);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

static gboolean
history_is_partial(gpointer data)
{
  return gh_conversation_get_history_partial(data);
}

static void
test_history_same_second_partial(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "tied-history", "History");
  nip29_set_member(&relay, group, hex_bob, NULL);
  gint64 at = nip29_past(&relay);
  for (guint i = 0; i < 30; i++) {
    g_autofree gchar *text = g_strdup_printf("tied %u", i);
    g_ptr_array_add(relay.events,
                    nip29_member_event(gh_test_secret[KEY_BOB], 9, at,
                                       "tied-history", text));
  }
  relay.max_limit = 25;
  g_autoptr(GhNip29Room) room = join(&f, &relay, "tied-history", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_read(room, GH_NIP29_READ_LIVE);
  GhConversation *conversation = room_conversation(&f, room);
  g_assert_nonnull(conversation);
  g_autofree gchar *room_id = g_strdup(gh_nip29_room_get_room_id(room));
  wait_stored(f.store, room_id, 25);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), <=,
                   GH_CONVERSATION_WINDOW_OPEN);
  g_assert_true(gh_conversation_get_has_older(conversation));
  gh_conversation_window_set_active(conversation, TRUE);
  g_autoptr(GError) error = NULL;
  while (gh_conversation_get_floor(conversation, NULL, NULL)) {
    guint loaded = 0;
    g_assert_true(gh_nip29_service_load_older(f.service, conversation,
                                               GH_STORE_NIP29_PAGE_SIZE, &loaded, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(loaded, >, 0);
  }
  g_assert_true(gh_nip29_service_load_older(f.service, conversation,
                                             GH_STORE_NIP29_PAGE_SIZE, NULL, &error));
  g_assert_no_error(error);
  gh_test_spin_until(history_is_partial, conversation);
  g_assert_false(gh_conversation_get_has_older(conversation));
  g_clear_object(&room);
  restart(&f);
  conversation = gh_conversation_store_lookup(f.model, room_id);
  g_assert_nonnull(conversation);
  g_assert_true(gh_conversation_get_history_partial(conversation));
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

static void
test_history_cancel_keeps_position(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "cancel-history", "History");
  nip29_set_member(&relay, group, hex_bob, NULL);
  for (guint i = 0; i < 430; i++) {
    g_autofree gchar *text = g_strdup_printf("cancel history %u", i);
    g_ptr_array_add(relay.events,
                    nip29_member_event(gh_test_secret[KEY_BOB], 9, nip29_now(&relay),
                                       "cancel-history", text));
  }
  relay.max_limit = 25;
  g_autoptr(GhNip29Room) room = join(&f, &relay, "cancel-history", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_read(room, GH_NIP29_READ_LIVE);
  g_autofree gchar *room_id = g_strdup(gh_nip29_room_get_room_id(room));
  GhConversation *conversation = room_conversation(&f, room);
  g_assert_nonnull(conversation);
  gh_conversation_window_set_active(conversation, TRUE);
  g_autoptr(GError) error = NULL;
  for (guint page = 0; page < 30 && gh_conversation_get_floor(conversation, NULL, NULL); page++) {
    guint loaded = 0;
    g_assert_true(gh_nip29_service_load_older(f.service, conversation,
                                               GH_STORE_NIP29_PAGE_SIZE, &loaded, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(loaded, >, 0);
  }
  g_assert_false(gh_conversation_get_floor(conversation, NULL, NULL));
  relay.hold_eose = TRUE;
  guint before = relay.req_frames->len;
  g_assert_true(gh_nip29_service_load_older(f.service, conversation,
                                             GH_STORE_NIP29_PAGE_SIZE, NULL, &error));
  g_assert_no_error(error);
  wait_count(&relay.req_frames->len, before + 1);
  g_clear_object(&room);
  restart(&f); /* cancels the in-flight page without committing it */
  g_autoptr(GPtrArray) groups = gh_store_nip29_list_groups(f.store, &error);
  g_assert_no_error(error);
  gboolean unchanged = FALSE;
  for (guint i = 0; i < groups->len; i++) {
    GhStoreNip29Group *record = g_ptr_array_index(groups, i);
    if (g_strcmp0(record->group_id, "cancel-history") == 0)
      unchanged = record->state_json &&
                  strstr(record->state_json, "\"oldest_until\":0") != NULL;
  }
  g_assert_true(unchanged);
  relay.hold_eose = FALSE;
  room = gh_nip29_service_lookup(f.service, relay.url, "cancel-history");
  g_assert_nonnull(room);
  conversation = room_conversation(&f, room);
  g_assert_nonnull(conversation);
  gh_conversation_window_set_active(conversation, TRUE);
  while (gh_conversation_get_floor(conversation, NULL, NULL)) {
    guint loaded = 0;
    g_assert_true(gh_nip29_service_load_older(f.service, conversation,
                                               GH_STORE_NIP29_PAGE_SIZE, &loaded, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(loaded, >, 0);
  }
  g_assert_true(gh_nip29_service_load_older(f.service, conversation,
                                             GH_STORE_NIP29_PAGE_SIZE, NULL, &error));
  g_assert_no_error(error);
  wait_stored(f.store, room_id, 430);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* nostrc-cpwf (nostrc-x055): a relay that caps every REQ's stored answer (at
 * 25 here; strfry at 500) and answers newest first. Back after 120 messages,
 * the room's backfill is paged backwards with until, per filter, while the
 * live REQ stays open: every message arrives, the room is LIVE only after
 * the paging, and the cursor then moves past all of it. */
static void
test_backfill_paged_past_relay_cap(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "pizza", "Pizza Lovers");
  nip29_set_member(&relay, group, hex_bob, NULL);
  member_post(&relay, KEY_BOB, "pizza", "before");
  g_autoptr(GhNip29Room) room = join(&f, &relay, "pizza", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_read(room, GH_NIP29_READ_LIVE);
  g_autofree gchar *room_id = g_strdup(gh_nip29_room_get_room_id(room));
  wait_messages(f.model, room_id, 1);
  g_clear_object(&room);

  const guint away = 120;
  gint64 newest = 0;
  for (guint i = 0; i < away; i++) {
    g_autofree gchar *text = g_strdup_printf("while away %u", i);
    NostrEvent *event = nip29_member_event(gh_test_secret[KEY_BOB], 9, nip29_now(&relay),
                                           "pizza", text);
    newest = nostr_event_get_created_at(event);
    g_ptr_array_add(relay.events, event);
  }
  relay.max_limit = 25;
  guint frames = relay.req_frames->len;
  restart(&f);
  wait_stored(f.store, room_id, 1 + away);
  g_autoptr(GhNip29Room) back = gh_nip29_service_lookup(f.service, relay.url, "pizza");
  wait_read(back, GH_NIP29_READ_LIVE);
  guint paged = 0;
  for (guint i = frames; i < relay.req_frames->len; i++)
    paged += strstr(g_ptr_array_index(relay.req_frames, i), "\"until\":") != NULL;
  g_assert_cmpuint(paged, >=, away / 25);
  /* Still live on the REQ that was open throughout. */
  live_post(&relay, KEY_BOB, "pizza", "live again");
  wait_stored(f.store, room_id, 2 + away);
  g_clear_object(&back);

  /* That backfill was complete: the next REQ asks from its newest. */
  frames = relay.req_frames->len;
  restart(&f);
  wait_count(&relay.req_frames->len, frames + 1);
  const gchar *req = g_ptr_array_index(relay.req_frames, frames);
  const gchar *since = strstr(req, "\"since\":");
  g_assert_nonnull(since);
  g_assert_cmpint(g_ascii_strtoll(since + strlen("\"since\":"), NULL, 10), >=,
                  newest - GH_NIP29_SERVICE_CURSOR_OVERLAP);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* Review B1 (probe P2): a relay caps every answer at 25 and holds 30 group
 * messages in one second, so paging cannot fetch them all and the EOSE is
 * incomplete. The cursor must then hold for the rest of that REQ: a live
 * message afterwards must not move it past the unfetched stretch, and the
 * next REQ asks from where the last complete backfill ended. */
static void
test_incomplete_backfill_holds_cursor(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "pizza", "Pizza Lovers");
  nip29_set_member(&relay, group, hex_bob, NULL);
  NostrEvent *first = member_post(&relay, KEY_BOB, "pizza", "before");
  const gint64 first_at = nostr_event_get_created_at(first);
  g_autoptr(GhNip29Room) room = join(&f, &relay, "pizza", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_read(room, GH_NIP29_READ_LIVE);
  g_autofree gchar *room_id = g_strdup(gh_nip29_room_get_room_id(room));
  wait_messages(f.model, room_id, 1);
  g_clear_object(&room);

  const gint64 burst = nip29_now(&relay);
  for (guint i = 0; i < 30; i++) {
    g_autofree gchar *text = g_strdup_printf("burst %u", i);
    g_ptr_array_add(relay.events,
                    nip29_member_event(gh_test_secret[KEY_BOB], 9, burst, "pizza", text));
  }
  relay.max_limit = 25;
  restart(&f);
  g_autoptr(GhNip29Room) back = gh_nip29_service_lookup(f.service, relay.url, "pizza");
  wait_read(back, GH_NIP29_READ_LIVE);
  wait_messages(f.model, room_id, 1 + 25);
  GhConversation *conversation = gh_conversation_store_lookup(f.model, room_id);
  guint stored = g_list_model_get_n_items(G_LIST_MODEL(conversation));
  g_assert_true(gh_conversation_get_history_partial(conversation));
  g_assert_cmpuint(stored, <, 1 + 30);                 /* genuinely incomplete */
  live_post(&relay, KEY_BOB, "pizza", "live after the gap");
  wait_messages(f.model, room_id, stored + 1);
  g_clear_object(&back);

  guint frames = relay.req_frames->len;
  restart(&f);
  wait_count(&relay.req_frames->len, frames + 1);
  const gchar *req = g_ptr_array_index(relay.req_frames, frames);
  const gchar *since = strstr(req, "\"since\":");
  g_assert_nonnull(since);
  gint64 asked = g_ascii_strtoll(since + strlen("\"since\":"), NULL, 10);
  g_assert_cmpint(asked, ==, first_at - GH_NIP29_SERVICE_CURSOR_OVERLAP);
  g_assert_cmpint(asked, <=, burst);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

typedef struct {
  gboolean done;
  GhNip29Op *op;
  GError *error;
} LeaveWait;

static void
leave_queued(GObject *source, GAsyncResult *result, gpointer data)
{
  LeaveWait *wait = data;
  wait->op = gh_nip29_service_leave_finish(GH_NIP29_SERVICE(source), result, &wait->error);
  wait->done = TRUE;
}

static gboolean
leave_commit_done(gpointer data)
{
  return ((LeaveWait *)data)->done;
}

static int
deny_owner_lifecycle_write(void *data, int action, const char *table, const char *column,
                            const char *db, const char *trigger)
{
  (void)column; (void)db; (void)trigger;
  if ((action == SQLITE_INSERT &&
       (g_strcmp0(table, "nip29_groups") == 0 || g_strcmp0(table, "outbox") == 0 ||
        g_strcmp0(table, "outbox_events") == 0 || g_strcmp0(table, "outbox_targets") == 0)) ||
      (action == SQLITE_UPDATE &&
       (g_strcmp0(table, "outbox") == 0 || g_strcmp0(table, "outbox_targets") == 0))) {
    ++*(guint *)data;
    return SQLITE_DENY;
  }
  return SQLITE_OK;
}

static void
test_lifecycle_worker(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  relay.allow_create = TRUE;
  nip29_add_group(&relay, "join-worker", "Join worker");
  nip29_add_group(&relay, "abort-worker", "Abort worker");
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) key = fixture_key();
  g_assert_true(gh_store_enable_worker(f.store, key, &error));
  g_assert_no_error(error);
  g_assert_true(gh_store_exec(f.store,
    "CREATE TRIGGER fail_worker_join BEFORE INSERT ON outbox WHEN NEW.rumor_json LIKE '%abort-worker%' "
    "BEGIN SELECT RAISE(ABORT, 'fixture write failure'); END", &error));

  sqlite3 *db = gh_store_get_db(f.store);
  guint owner_inserts = 0;
  g_assert_cmpint(sqlite3_set_authorizer(db, deny_owner_lifecycle_write, &owner_inserts), ==, SQLITE_OK);
  g_autoptr(GhNip29Room) abort = join(&f, &relay, "abort-worker", NULL);
  wait_join(abort, GH_NIP29_JOIN_NOT_SENT);
  g_assert_null(gh_nip29_service_lookup(f.service, relay.url, "abort-worker"));
  g_autoptr(GPtrArray) rows = gh_store_nip29_list_groups(f.store, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(rows->len, ==, 0);
  g_assert_null(nip29_last_received(&relay, NOSTR_KIND_SIMPLE_GROUP_JOIN_REQUEST));

  g_autoptr(GhNip29Room) room = join(&f, &relay, "join-worker", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  g_autoptr(GhNip29Room) created = gh_nip29_service_create_group(f.service, relay.url,
                                                                "new-worker", NULL, &error);
  g_assert_no_error(error);
  g_assert_nonnull(created);
  wait_join(created, GH_NIP29_JOIN_MEMBER);

  LeaveWait wait = { 0 };
  gh_nip29_service_leave_async(f.service, room, "leaving", leave_queued, &wait);
  g_assert_false(wait.done);
  gh_test_spin_until(leave_commit_done, &wait);
  g_assert_no_error(wait.error);
  g_autoptr(GhNip29Op) leave = wait.op;
  g_assert_nonnull(leave);
  wait_join(room, GH_NIP29_JOIN_LEFT);
  g_assert_cmpuint(owner_inserts, ==, 0);
  g_assert_cmpint(sqlite3_set_authorizer(db, NULL, NULL), ==, SQLITE_OK);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

typedef struct {
  gboolean done;
  gboolean ok;
  guint loaded;
  GError *error;
} TimelineWait;

static void
timeline_loaded(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  TimelineWait *wait = data;
  wait->ok = g_task_propagate_boolean(G_TASK(result), &wait->error);
  wait->loaded = GPOINTER_TO_UINT(g_task_get_task_data(G_TASK(result)));
  wait->done = TRUE;
}

static gboolean
timeline_done(gpointer data)
{
  return ((TimelineWait *)data)->done;
}

static guint
load_timeline(Fixture *f, GhConversation *conversation, GhStoreNip29PageDirection direction)
{
  TimelineWait wait = { 0 };
  g_assert_true(gh_nip29_service_try_page_worker(f->service, conversation, direction, NULL,
                                                 timeline_loaded, &wait));
  g_assert_false(wait.done);
  gh_test_spin_until(timeline_done, &wait);
  g_assert_no_error(wait.error);
  g_assert_true(wait.ok);
  return wait.loaded;
}

static int
deny_owner_timeline(void *data, int action, const char *table, const char *column,
                    const char *db, const char *trigger)
{
  (void)data; (void)db; (void)trigger;
  return action == SQLITE_READ && g_strcmp0(table, "messages") == 0 &&
         g_strcmp0(column, "raw_json") == 0 ? SQLITE_DENY : SQLITE_OK;
}

static void
test_timeline_worker(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "page-worker", "Worker pages");
  nip29_set_member(&relay, group, hex_bob, NULL);
  gint64 at = nip29_past(&relay);
  post_at(&relay, KEY_BOB, "page-worker", "first page", at);
  post_at(&relay, KEY_BOB, "page-worker", "second page", at + 1);
  g_autoptr(GhNip29Room) room = join(&f, &relay, "page-worker", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_read(room, GH_NIP29_READ_LIVE);
  wait_messages(f.model, gh_nip29_room_get_room_id(room), 2);
  GhConversation *conversation = room_conversation(&f, room);
  g_autoptr(GhMessage) first = g_list_model_get_item(G_LIST_MODEL(conversation), 0);
  g_autoptr(GhMessage) second = g_list_model_get_item(G_LIST_MODEL(conversation), 1);
  g_assert_nonnull(first);
  g_assert_nonnull(second);
  g_autoptr(GBytes) key = fixture_key();
  g_assert_true(gh_store_enable_worker(f.store, key, NULL));

  sqlite3 *db = gh_store_get_db(f.store);
  g_assert_cmpint(sqlite3_set_authorizer(db, deny_owner_timeline, NULL), ==, SQLITE_OK);
  g_auto(GhStoreGtkGuard) guard = gh_store_gtk_guard(f.store);
  gh_conversation_window_clear(conversation);
  g_assert_cmpuint(load_timeline(&f, conversation, GH_STORE_NIP29_PAGE_LATEST), ==, 2);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 2);

  gh_conversation_window_clear(conversation);
  g_autoptr(GPtrArray) one = g_ptr_array_new();
  g_ptr_array_add(one, first);
  gh_conversation_window_add_newer(conversation, one, TRUE);
  g_assert_cmpuint(load_timeline(&f, conversation, GH_STORE_NIP29_PAGE_NEWER), ==, 1);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 2);

  gh_conversation_window_clear(conversation);
  one->pdata[0] = second;
  GhConversationState tail = {
    .accepted = TRUE, .has_older = TRUE, .floor_created_at = gh_message_get_created_at(second),
    .floor_id = gh_message_get_rumor_id(second),
  };
  gh_conversation_restore(conversation, one, &tail);
  g_assert_cmpuint(load_timeline(&f, conversation, GH_STORE_NIP29_PAGE_OLDER), ==, 1);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 2);
  gh_store_gtk_guard_clear(&guard);
  g_assert_cmpint(sqlite3_set_authorizer(db, NULL, NULL), ==, SQLITE_OK);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

static void
test_leave_and_removed(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  nip29_add_group(&relay, "bye", "Goodbyes");
  Nip29TestGroup *strict = nip29_add_group(&relay, "strict", "Strict");
  g_autoptr(GhNip29Room) room = join(&f, &relay, "bye", NULL);
  g_autoptr(GhNip29Room) kicked = join(&f, &relay, "strict", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_join(kicked, GH_NIP29_JOIN_MEMBER);
  wait_read(kicked, GH_NIP29_READ_LIVE);

  g_autoptr(GError) error = NULL;
  g_autoptr(GhNip29Op) leave = gh_nip29_service_leave(f.service, room, "moving on", &error);
  g_assert_no_error(error);
  g_assert_cmpint(gh_nip29_room_get_join_state(room), ==, GH_NIP29_JOIN_LEAVING);
  wait_relay_ok(&f, leave);
  wait_join(room, GH_NIP29_JOIN_LEFT);
  wait_read(room, GH_NIP29_READ_IDLE);
  g_assert_null(gh_nip29_service_send(f.service, room, "still here?", &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED);
  g_clear_error(&error);

  /* An admin (here the relay) removes the account from the other group. */
  nip29_remove(&relay, strict, hex_alice, "spam");
  wait_join(kicked, GH_NIP29_JOIN_REMOVED);
  g_assert_cmpstr(gh_nip29_room_get_detail(kicked), ==, "spam");
  drain();
  g_assert_cmpint(gh_nip29_room_get_join_state(room), ==, GH_NIP29_JOIN_LEFT);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* ---- Delete for Me / Delete for Everyone (groundhog/deletion) --------------------------- */

/* The room's listed message with this text, or NULL. */
static GhMessage *
listed_text(Fixture *f, GhNip29Room *room, const gchar *text)
{
  GhConversation *conversation = room_conversation(f, room);
  guint n = conversation ? g_list_model_get_n_items(G_LIST_MODEL(conversation)) : 0;
  for (guint i = 0; i < n; i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(G_LIST_MODEL(conversation), i);
    if (g_strcmp0(gh_message_get_content(message), text) == 0)
      return message; /* the room keeps it */
  }
  return NULL;
}

typedef struct {
  Fixture *f;
  GhNip29Room *room;
  const gchar *text;
} TextWait;

static gboolean
text_listed(gpointer data)
{
  TextWait *wait = data;
  return listed_text(wait->f, wait->room, wait->text) != NULL;
}

static gboolean
text_unlisted(gpointer data)
{
  return !text_listed(data);
}

/* A member's signed kind-5 NIP-09 request naming @event_id, into the group. */
static void
member_deletes(Nip29Relay *relay, guint key, const gchar *group_id, const gchar *event_id)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, 5);
  nostr_event_set_created_at(event, nip29_now(relay));
  nostr_event_set_content(event, "");
  nostr_event_set_tags(event, nostr_tags_new(2, nostr_tag_new("h", group_id, NULL),
                                             nostr_tag_new("e", event_id, NULL)));
  g_assert_cmpint(nostr_event_sign(event, gh_test_secret[key]), ==, 0);
  nip29_store(relay, event);
}

typedef struct {
  GhStore *store;
  const gchar *sender;
} MarkerWait;

static gboolean
marker_kept(gpointer data)
{
  MarkerWait *wait = data;
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint(sqlite3_prepare_v2(gh_store_get_db(wait->store),
    "SELECT count(*) FROM reaction_tombstones WHERE sender_pubkey = ?1", -1, &stmt, NULL),
    ==, SQLITE_OK);
  sqlite3_bind_text(stmt, 1, wait->sender, -1, SQLITE_TRANSIENT);
  g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
  gint64 count = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return count > 0;
}

static gboolean
relay_has_deletion(gpointer data)
{
  NostrEvent *event = nip29_last_received(data, 5);
  if (event)
    nostr_event_free(event);
  return event != NULL;
}

/* Two accounts in a group on a local NIP-29 relay that honours NIP-09:
 * Alice (Groundhog) deletes her message for everyone (a kind 5 to the
 * relay, which deletes its copy) and Bob's for herself only; Bob's own
 * request deletes his message at Alice's, his request for hers deletes
 * nothing, and his request that comes before its message keeps the message
 * out (nostrc-419wf). Nothing comes back after a restart's backfill. */
static void
test_delete_messages(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "pizza", "Pizza Lovers");
  nip29_set_member(&relay, group, hex_bob, NULL);
  NostrEvent *old_note = member_post(&relay, KEY_BOB, "pizza", "bob's old note");
  g_autofree gchar *old_note_id = g_strdup(nip29_event_id(old_note));
  g_autoptr(GhNip29Room) room = join(&f, &relay, "pizza", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_read(room, GH_NIP29_READ_LIVE);
  TextWait old_wait = { &f, room, "bob's old note" };
  gh_test_spin_until(text_listed, &old_wait);

  g_autoptr(GError) error = NULL;
  g_autoptr(GhNip29Op) oops = gh_nip29_service_send(f.service, room, "oops", &error);
  g_assert_no_error(error);
  wait_relay_ok(&f, oops);
  g_autoptr(GhNip29Op) mine = gh_nip29_service_send(f.service, room, "keep mine", &error);
  g_assert_no_error(error);
  wait_relay_ok(&f, mine);
  g_autofree gchar *oops_id = g_strdup(gh_nip29_op_get_event_id(oops));
  g_autofree gchar *mine_id = g_strdup(gh_nip29_op_get_event_id(mine));

  /* Delete for Everyone: gone here at once; the relay gets a kind 5 naming
   * it and deletes its copy; a later message cites only what is there. */
  g_assert_true(gh_nip29_service_delete_message(f.service, room, oops_id, TRUE, &error));
  g_assert_no_error(error);
  g_assert_null(listed_text(&f, room, "oops"));
  gh_test_spin_until(relay_has_deletion, &relay);
  NostrEvent *request = nip29_last_received(&relay, 5);
  g_assert_cmpstr(nip29_tag_value(request, "e"), ==, oops_id);
  g_assert_cmpstr(nip29_tag_value(request, "h"), ==, "pizza");
  g_assert_cmpstr(nostr_event_get_pubkey(request), ==, hex_alice);
  nostr_event_free(request);
  gh_test_spin_until(ops_settled, gh_nip29_service_get_outbox(f.service));
  g_assert_false(nip29_stored(&relay, oops_id));
  g_autoptr(GhNip29Op) after = gh_nip29_service_send(f.service, room, "after the delete",
                                                     &error);
  g_assert_no_error(error);
  wait_relay_ok(&f, after);
  g_assert_cmpint(gh_nip29_op_get_result(after), ==, GH_NIP29_OP_ACCEPTED);

  /* Bob deletes his own message: it goes here too. His request for
   * Alice's message is not his to make: hers stays. */
  NostrEvent *never = live_post(&relay, KEY_BOB, "pizza", "never mind");
  g_autofree gchar *never_id = g_strdup(nip29_event_id(never));
  TextWait never_wait = { &f, room, "never mind" };
  gh_test_spin_until(text_listed, &never_wait);
  g_autoptr(GBytes) key = fixture_key();
  g_assert_true(gh_store_enable_worker(f.store, key, NULL));
  g_auto(GhStoreGtkGuard) guard = gh_store_gtk_guard(f.store);
  member_deletes(&relay, KEY_BOB, "pizza", mine_id);
  member_deletes(&relay, KEY_BOB, "pizza", never_id);
  gh_test_spin_until(text_unlisted, &never_wait);
  g_assert_nonnull(listed_text(&f, room, "keep mine"));

  /* A request that comes before its message (another relay was faster,
   * or the relay serves them out of order): the message stays out. */
  NostrEvent *late = nip29_member_event(gh_test_secret[KEY_BOB], 9, nip29_now(&relay), "pizza",
                                        "deleted before it came");
  g_autofree gchar *late_id = g_strdup(nip29_event_id(late));
  member_deletes(&relay, KEY_BOB, "pizza", late_id);
  nip29_store(&relay, late);
  live_post(&relay, KEY_BOB, "pizza", "after the late one");
  TextWait after_late = { &f, room, "after the late one" };
  gh_test_spin_until(text_listed, &after_late);
  g_assert_null(listed_text(&f, room, "deleted before it came"));

  gh_store_gtk_guard_clear(&guard);

  MarkerWait marker = { f.store, hex_bob };
  g_assert_true(marker_kept(&marker));

  /* Delete for Me of Bob's message: here only; the relay keeps it. */
  g_assert_true(gh_nip29_service_delete_message(f.service, room, old_note_id, FALSE, &error));
  g_assert_no_error(error);
  g_assert_null(listed_text(&f, room, "bob's old note"));
  g_assert_true(nip29_stored(&relay, old_note_id));
  guint deletions = 0;
  for (guint i = 0; i < relay.received->len; i++)
    deletions += strstr(g_ptr_array_index(relay.received, i), "\"kind\":5") != NULL;
  g_assert_cmpuint(deletions, ==, 1); /* only Alice's one for everyone */

  /* After a restart the group is read again: nothing deleted comes back. */
  g_clear_object(&room);
  restart(&f);
  GListModel *list = G_LIST_MODEL(f.service);
  g_assert_cmpuint(g_list_model_get_n_items(list), ==, 1);
  room = g_list_model_get_item(list, 0);
  wait_read(room, GH_NIP29_READ_LIVE);
  live_post(&relay, KEY_BOB, "pizza", "after the restart");
  TextWait restarted = { &f, room, "after the restart" };
  gh_test_spin_until(text_listed, &restarted);
  g_assert_null(listed_text(&f, room, "bob's old note"));
  g_assert_null(listed_text(&f, room, "oops"));
  g_assert_null(listed_text(&f, room, "never mind"));
  g_assert_null(listed_text(&f, room, "deleted before it came"));
  g_assert_nonnull(listed_text(&f, room, "keep mine"));
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

typedef struct { GhStore *store; const gchar *id; } HiddenSeen;
static gboolean
hidden_event_seen(gpointer data)
{
  HiddenSeen *wait = data;
  gboolean seen = FALSE;
  GError *error = NULL;
  g_assert_true(gh_store_seen_contains(wait->store, GH_STORE_SEEN_NIP29_EVENT, wait->id, &seen, &error));
  g_assert_no_error(error);
  return seen;
}

static void
test_hide_admission(void)
{
  Fixture f;
  fixture_up(&f);
  g_autoptr(GhStoreConversations) messages = gh_store_conversations_new(f.store);
  GError *error = NULL;
  g_assert_true(gh_store_conversations_attach(messages, f.model, 0, &error));
  GhMessagePolicy *policy = gh_conversation_store_get_policy(f.model);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "hide-test", "Retained group name");
  nip29_set_member(&relay, group, hex_alice, NULL);
  nip29_set_member(&relay, group, hex_bob, NULL);
  g_autoptr(GhNip29Room) room = join(&f, &relay, "hide-test", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_read(room, GH_NIP29_READ_LIVE);
  g_autofree gchar *hide = g_strdup_printf("INSERT INTO social_mutes(entry_key,tag_name,value,position,is_private) VALUES('p','p','%s',0,1)", hex_bob);
  g_assert_true(gh_store_exec(f.store, hide, &error));
  g_assert_true(gh_message_policy_refresh(policy, &error));
  NostrEvent *drop = live_post(&relay, KEY_BOB, "hide-test", "discarded payload");
  g_autofree gchar *drop_id = nostr_event_get_id(drop);
  HiddenSeen seen = { f.store, drop_id };
  gh_test_spin_until(hidden_event_seen, &seen);
  g_assert_false(stored_messages_reached(&(StoredMessagesWait){ f.store, gh_nip29_room_get_room_id(room), 1 }));
  g_assert_true(gh_store_exec(f.store, "DELETE FROM social_mutes; INSERT INTO social_mutes(entry_key,tag_name,value,position,is_private) VALUES('word','word','quiet',0,1)", &error));
  g_assert_true(gh_message_policy_refresh(policy, &error));
  while (gh_message_policy_is_updating(policy)) g_main_context_iteration(NULL, TRUE);
  live_post(&relay, KEY_BOB, "hide-test", "quiet retained payload");
  wait_stored(f.store, gh_nip29_room_get_room_id(room), 1);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(room_conversation(&f, room))), ==, 0);
  g_assert_true(gh_store_exec(f.store, "DELETE FROM social_mutes", &error));
  g_assert_true(gh_message_policy_refresh(policy, &error));
  while (gh_message_policy_is_updating(policy)) g_main_context_iteration(NULL, TRUE);
  GhConversation *conversation = room_conversation(&f, room);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 1);
  g_autoptr(GhMessage) restored = g_list_model_get_item(G_LIST_MODEL(conversation), 0);
  g_assert_cmpstr(gh_message_get_content(restored), ==, "quiet retained payload");
  g_assert_cmpstr(gh_nip29_room_get_name(room), ==, "Retained group name");
  g_assert_no_error(error);
  gh_store_conversations_close(messages);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

static void
test_nip11_local_denial(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  nip29_add_group(&relay, "denied", "Denied key fetch");
  const gchar *denied[] = { relay.url, NULL };
  GhRelayDenyPolicy *policy = gh_relay_deny_policy_get_default();
  guint64 generation = gh_account_controller_get_generation(f.accounts);
  gh_relay_deny_policy_bind(policy, generation, denied);
  /* Deliberately leave the test's real direct relay transport installed: this
   * isolates the NIP-11 gate from the independently tested socket boundary. */
  g_autoptr(GhNip29Room) room = join(&f, &relay, "denied", NULL);
  wait_read(room, GH_NIP29_READ_LIVE);
  drain();
  g_assert_cmpuint(relay.nip11_gets, ==, 0);
  g_assert_null(gh_nip29_room_get_group(room));
  gh_relay_deny_policy_bind(policy, generation, NULL);
  restart(&f);
  wait_count(&relay.nip11_gets, 1); /* positive control: the same endpoint is usable */
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

#ifdef GH_TEST_BUZZ
#include "../buzz/buzz-service-cases.h"
#include "../buzz/buzz-presence-cases.h"
#include "../buzz/buzz-dm-cases.h"
#include "../buzz/buzz-thread-cases.h"
#include "../buzz/buzz-edit-cases.h"
#include "../buzz/buzz-media-cases.h"
#include "../buzz/buzz-admin-cases.h"
#include "../buzz/buzz-read-state-cases.h"
#include "../buzz/buzz-search-cases.h"
#include "../buzz/buzz-workflow-cases.h"
#include "../buzz/buzz-forum-cases.h"
#endif
#ifdef GH_TEST_BUZZ_UI
#include "nostrc-test-gdk-frame.h"
#include "../buzz/test_buzz_ui.c"
#endif

static void
test_reply_events_and_multi_member(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  Nip29TestGroup *group = nip29_add_group(&relay, "dev", "Developers");
  nip29_set_member(&relay, group, hex_bob, NULL);
  nip29_set_member(&relay, group, hex_carol, NULL);
  /* History: Bob posts, Carol replies to Bob with q/e/p/previous tags. */
  NostrEvent *bob1 = member_post(&relay, KEY_BOB, "dev", "anyone around?");
  const gchar *bob1_id = nip29_event_id(bob1);
  NostrEvent *carol_reply = nip29_member_reply(gh_test_secret[KEY_CAROL],
                                                nip29_past(&relay), "dev",
                                                "yes, I'm here!",
                                                bob1_id, hex_bob, bob1_id);
  nip29_store(&relay, carol_reply);
  const gchar *carol_reply_id = nip29_event_id(carol_reply);

  /* Alice joins. Both history messages (Bob's and Carol's reply) appear. */
  g_autoptr(GhNip29Room) room = join(&f, &relay, "dev", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_name(room, "Developers");
  wait_read(room, GH_NIP29_READ_LIVE);
  g_autofree gchar *room_id = g_strdup(gh_nip29_room_get_room_id(room));
  wait_messages(f.model, room_id, 2);
  GhConversation *conversation = room_conversation(&f, room);
  g_assert_nonnull(conversation);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 2);
  /* Both messages are from other members, not self. */
  g_autoptr(GhMessage) m0 = g_list_model_get_item(G_LIST_MODEL(conversation), 0);
  g_autoptr(GhMessage) m1 = g_list_model_get_item(G_LIST_MODEL(conversation), 1);
  g_assert_false(gh_message_is_self(m0));
  g_assert_false(gh_message_is_self(m1));
  /* Verify both are signed (came from the relay, not local echo). */
  g_assert_true(gh_message_is_signed(m0));
  g_assert_true(gh_message_is_signed(m1));

  /* A live reply from Bob to Carol's reply, with previous tag. */
  NostrEvent *bob_live = nip29_member_reply(gh_test_secret[KEY_BOB],
                                             nip29_now(&relay), "dev",
                                             "glad you are here!",
                                             carol_reply_id, hex_carol,
                                             carol_reply_id);
  nip29_store(&relay, bob_live);
  wait_messages(f.model, room_id, 3);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 3);
  g_assert_cmpuint(gh_conversation_get_unread_count(conversation), ==, 1);

  /* Kinds 10, 11, 12: a threaded reply (10) and a thread (11). */
  NostrEvent *thread_reply = nip29_member_event(gh_test_secret[KEY_CAROL], 10,
                                                 nip29_now(&relay), "dev",
                                                 "threaded reply");
  nip29_store(&relay, thread_reply);
  NostrEvent *thread_post = nip29_member_event(gh_test_secret[KEY_BOB], 11,
                                                nip29_now(&relay), "dev",
                                                "thread opener");
  nip29_store(&relay, thread_post);
  NostrEvent *reply_k12 = nip29_member_event(gh_test_secret[KEY_CAROL], 12,
                                              nip29_now(&relay), "dev",
                                              "simple reply kind 12");
  nip29_store(&relay, reply_k12);
  wait_messages(f.model, room_id, 6);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 6);

  /* Restart: all messages survive. */
  g_clear_object(&room);
  restart(&f);
  g_autoptr(GhNip29Room) restored = gh_nip29_service_lookup(f.service, relay.url, "dev");
  g_assert_nonnull(restored);
  g_assert_cmpint(gh_nip29_room_get_join_state(restored), ==, GH_NIP29_JOIN_MEMBER);
  GhConversation *restored_conversation = gh_conversation_store_lookup(f.model, room_id);
  g_assert_nonnull(restored_conversation);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(restored_conversation)), ==, 6);
  wait_read(restored, GH_NIP29_READ_LIVE);

  /* A live message from Bob after restart (backfill + live). */
  live_post(&relay, KEY_BOB, "dev", "after restart");
  wait_messages(f.model, room_id, 7);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(restored_conversation)), ==, 7);
  fixture_down(&f);
  nip29_relay_clear(&relay);
}

/* nostrc-qole: when a relay refuses AUTH after a restart (or the signer was
 * not ready at subscription time), rooms go AUTH_REQUIRED and the user sees
 * only their own messages from local echo.  When the account's auth state
 * changes for that relay URL -- e.g. the signer becomes available, or an
 * external service triggers AUTH on the same relay -- on_auth_state_changed
 * rebuilds the subscription and the room recovers to LIVE, receiving other
 * members' messages that arrived while it was stuck. */
static void
test_auth_recovery_on_state_change(void)
{
  Fixture f;
  fixture_up(&f);
  Nip29Relay relay;
  nip29_relay_init(&relay);
  relay.require_auth = TRUE;
  /* AUTH accepted initially: Alice can join and see Bob's message. */
  Nip29TestGroup *group = nip29_add_group(&relay, "secret", "Secret Room");
  group->private_ = TRUE;
  nip29_set_member(&relay, group, hex_bob, NULL);
  member_post(&relay, KEY_BOB, "secret", "hello from bob");

  g_autoptr(GhNip29Room) room = join(&f, &relay, "secret", NULL);
  wait_join(room, GH_NIP29_JOIN_MEMBER);
  wait_read(room, GH_NIP29_READ_LIVE);
  g_autofree gchar *room_id = g_strdup(gh_nip29_room_get_room_id(room));
  wait_messages(f.model, room_id, 1);
  g_clear_object(&room);

  /* The relay now refuses AUTH (simulates a transient policy change, or the
   * signer becoming unavailable on the next connection). */
  relay.refuse_auth = TRUE;
  /* A message Bob posts while Alice's subscription is about to break. */
  NostrEvent *missed = nip29_member_event(gh_test_secret[KEY_BOB], 9,
                                          nip29_now(&relay), "secret",
                                          "missed while stuck");
  g_ptr_array_add(relay.events, missed);

  /* Restart: the room is restored (join=MEMBER) but the subscription's AUTH
   * fails -- the relay refuses -- so the room goes AUTH_REQUIRED. */
  restart(&f);
  g_autoptr(GhNip29Room) stuck = gh_nip29_service_lookup(f.service, relay.url, "secret");
  g_assert_nonnull(stuck);
  g_assert_cmpint(gh_nip29_room_get_join_state(stuck), ==, GH_NIP29_JOIN_MEMBER);
  wait_read(stuck, GH_NIP29_READ_AUTH_REQUIRED);

  /* The missed message is NOT visible: the subscription was dead. */
  GhConversation *conversation = gh_conversation_store_lookup(f.model, room_id);
  g_assert_nonnull(conversation);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 1);

  /* Fix the relay and trigger recovery: emit account-state-changed for the
   * relay URL.  In production this fires when the signer becomes available
   * after a prior failure, or when another service triggers AUTH on the
   * same relay.  The handler sees AUTH_REQUIRED rooms and resubscribes. */
  relay.refuse_auth = FALSE;
  GhAuthPolicy *policy = gh_auth_policy_get_for_accounts(f.accounts);
  g_signal_emit_by_name(policy, "account-state-changed", relay.url);

  /* Recovery: AUTH succeeds, the room goes LIVE, missed message arrives. */
  wait_read(stuck, GH_NIP29_READ_LIVE);
  wait_messages(f.model, room_id, 2);
  conversation = gh_conversation_store_lookup(f.model, room_id);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 2);

  /* Live messages also work after recovery. */
  live_post(&relay, KEY_BOB, "secret", "live after recovery");
  wait_messages(f.model, room_id, 3);

  /* Verify the recovered messages are from Bob (not self, and signed). */
  g_autoptr(GhMessage) m1 = g_list_model_get_item(G_LIST_MODEL(conversation), 1);
  g_assert_false(gh_message_is_self(m1));
  g_assert_true(gh_message_is_signed(m1));

  fixture_down(&f);
  nip29_relay_clear(&relay);
}

int
main(int argc, char **argv)
{
#ifdef GH_TEST_BUZZ_UI
  gboolean buzz_gui = argc == 2 && g_str_equal(argv[1], "--buzz-gui");
  if (buzz_gui) {
    argc = 1;
    argv[1] = NULL;
    if (!gtk_init_check()) {
      g_print("No GTK display for the Buzz Workspace UI test\n");
      return 77;
    }
    adw_init();
  }
#endif
  g_test_init(&argc, &argv, NULL);
  hex_alice = gh_test_pub(KEY_ALICE);
  hex_bob = gh_test_pub(KEY_BOB);
  hex_carol = gh_test_pub(KEY_CAROL);
  npub_alice = gh_test_npub(KEY_ALICE);
  npub_bob = gh_test_npub(KEY_BOB);
#ifdef GH_TEST_BUZZ_UI
  if (buzz_gui) {
    /* Repository GUI-test guard for GTK’s known Quartz frame-clock noise. */
    nostrc_test_tolerate_gdk_frame_warning();
    gh_test_bus_up_beside_gtk(&shared_bus);
    g_test_add_func("/groundhog/buzz-ui/core", test_buzz_ui);
    g_test_add_func("/groundhog/buzz-ui/forum", buzz_test_forum_ui);
    goto run;
  }
#endif
  gh_test_bus_up(&shared_bus);
  g_test_add_func("/groundhog/nip29-service/nip11", test_nip11);
  g_test_add_func("/groundhog/nip29-service/nip11-admin-pubkey-only",
                  test_nip11_admin_pubkey_only);
  g_test_add_func("/groundhog/nip29-service/classify", test_classify);
  g_test_add_func("/groundhog/nip29-service/join-and-chat", test_join_open_group_and_chat);
  g_test_add_func("/groundhog/nip29-service/same-id-two-relays", test_same_id_two_relays_isolated);
  g_test_add_func("/groundhog/nip29-service/pending-then-admission", test_pending_then_admission);
  g_test_add_func("/groundhog/nip29-service/denied-and-closed", test_denied_and_closed);
  g_test_add_func("/groundhog/nip29-service/refused-before-state", test_refused_before_state);
  g_test_add_func("/groundhog/nip29-service/refused-state-after-eose",
                  test_refused_state_after_eose);
  g_test_add_func("/groundhog/nip29-service/duplicate", test_duplicate);
  g_test_add_func("/groundhog/nip29-service/admin-and-non-admin", test_admin_and_non_admin);
  g_test_add_func("/groundhog/nip29-service/role-policy-from-nip11",
                  test_role_policy_from_nip11);
  g_test_add_func("/groundhog/nip29-service/partial-member-list", test_partial_member_list);
  g_test_add_func("/groundhog/nip29-service/auth-and-closed", test_auth_and_closed);
  g_test_add_func("/groundhog/nip29-service/restart-restores", test_restart_restores);
  g_test_add_func("/groundhog/nip29-service/reactions-after-account-switch",
                  test_reactions_after_account_switch);
  g_test_add_func("/groundhog/nip29-service/onion-in-system-mode", test_onion_operation_in_system_mode);
  g_test_add_func("/groundhog/nip29-service/outbox-resumes", test_outbox_resumes_after_restart);
  g_test_add_func("/groundhog/nip29-service/cursor-waits-for-eose", test_cursor_waits_for_eose);
  g_test_add_data_func("/groundhog/nip29-service/worker-moderation-order", GINT_TO_POINTER(FALSE),
                       test_live_worker);
  g_test_add_data_func("/groundhog/nip29-service/worker-history-page", GINT_TO_POINTER(FALSE),
                       test_history_worker);
  g_test_add_data_func("/groundhog/nip29-service/worker-history-checkpoint-rollback", GINT_TO_POINTER(1),
                       test_history_worker);
  g_test_add_data_func("/groundhog/nip29-service/worker-history-catchup-overlap", GINT_TO_POINTER(2),
                       test_history_worker);
  g_test_add_data_func("/groundhog/nip29-service/worker-catchup-moderation-order", GINT_TO_POINTER(2),
                       test_live_worker);
  g_test_add_data_func("/groundhog/nip29-service/worker-catchup-cursor-rollback", GINT_TO_POINTER(3),
                       test_live_worker);
  g_test_add_data_func("/groundhog/nip29-service/worker-cursor-rollback", GINT_TO_POINTER(TRUE),
                       test_live_worker);
  g_test_add_data_func("/groundhog/nip29-service/first-read-history-paged-and-persisted", NULL,
                       test_first_read_history_paged_and_persisted);
  g_test_add_data_func("/groundhog/nip29-service/worker-first-read-history-paged-and-persisted",
                       GINT_TO_POINTER(TRUE), test_first_read_history_paged_and_persisted);
  g_test_add_func("/groundhog/nip29-service/history-past-live-page-budget",
                  test_history_past_live_page_budget);
  g_test_add_func("/groundhog/nip29-service/history-resumes-after-restart",
                  test_history_resumes_after_restart);
  g_test_add_func("/groundhog/nip29-service/history-same-second-partial",
                  test_history_same_second_partial);
  g_test_add_func("/groundhog/nip29-service/history-cancel-keeps-position",
                  test_history_cancel_keeps_position);
  g_test_add_func("/groundhog/nip29-service/backfill-paged-past-relay-cap",
                   test_backfill_paged_past_relay_cap);
  g_test_add_func("/groundhog/nip29-service/incomplete-backfill-holds-cursor",
                  test_incomplete_backfill_holds_cursor);
  g_test_add_func("/groundhog/nip29-service/timeline-worker", test_timeline_worker);
  g_test_add_func("/groundhog/nip29-service/lifecycle-worker", test_lifecycle_worker);
  g_test_add_func("/groundhog/nip29-service/leave-and-removed", test_leave_and_removed);
  g_test_add_func("/groundhog/nip29-service/delete-messages", test_delete_messages);
  g_test_add_func("/groundhog/nip29-service/hide-admission", test_hide_admission);
  g_test_add_func("/groundhog/nip29-service/nip11-local-denial", test_nip11_local_denial);
#ifdef GH_TEST_BUZZ
  g_test_add_func("/groundhog/buzz-admin/create", buzz_admin_test_create);
  g_test_add_func("/groundhog/buzz-admin/settings", buzz_admin_test_settings);
  g_test_add_func("/groundhog/buzz-admin/non-admin", buzz_admin_test_non_admin);
  g_test_add_func("/groundhog/buzz-admin/community-roster", buzz_admin_test_community_roster);
  g_test_add_func("/groundhog/buzz-admin/community-icon", buzz_admin_test_community_icon);
  g_test_add_func("/groundhog/buzz-admin/community-invites", buzz_admin_test_community_invites);
  g_test_add_func("/groundhog/buzz-service/ephemeral/sharing", buzz_test_ephemeral_sharing);
  g_test_add_func("/groundhog/buzz-service/ephemeral/receive", buzz_test_ephemeral_receive);
  g_test_add_func("/groundhog/buzz-service/ephemeral/defaults", buzz_test_ephemeral_defaults);
  g_test_add_func("/groundhog/buzz-service/admission", buzz_test_admission);
  g_test_add_func("/groundhog/buzz-service/thread-paths", buzz_test_thread_paths);
  g_test_add_func("/groundhog/buzz-service/edit-fold", buzz_test_edit_fold);
  g_test_add_func("/groundhog/buzz-service/live-control-worker", buzz_test_live_control_worker);
  g_test_add_func("/groundhog/buzz-service/edit-visibility-worker", buzz_test_edit_visibility_worker);
  g_test_add_func("/groundhog/buzz-service/edit-save", buzz_test_edit_save);
  g_test_add_func("/groundhog/buzz-service/edit-archive", buzz_test_edit_archive);
  g_test_add_func("/groundhog/buzz-read-state/edit-no-refresh", read_test_edit_does_not_refresh);
  g_test_add_func("/groundhog/buzz-read-state/fallback", read_test_fallback);
  g_test_add_func("/groundhog/buzz-read-state/create-leave", read_test_create_and_leave);
  g_test_add_func("/groundhog/buzz-read-state/removed-during-sign", read_test_removed_during_sign);
  g_test_add_func("/groundhog/buzz-read-state/offline-membership-loss", read_test_offline_membership_loss);
  g_test_add_func("/groundhog/buzz-read-state/paging-outcomes", read_test_paging_and_outcomes);
  g_test_add_func("/groundhog/buzz-read-state/live-stale-ack", read_test_live_and_stale_ack);
  g_test_add_func("/groundhog/buzz-read-state/retry-switch", read_test_retry_and_switch);
  g_test_add_func("/groundhog/buzz-service/search", buzz_test_search);
  g_test_add_data_func("/groundhog/buzz-forum/round-trip", NULL, buzz_test_forum);
  g_test_add_data_func("/groundhog/buzz-forum/worker-round-trip", GINT_TO_POINTER(TRUE),
                       buzz_test_forum);
  g_test_add_func("/groundhog/buzz-workflow/output", buzz_test_workflow_output);
  g_test_add_func("/groundhog/buzz-service/unsupported", buzz_test_unsupported);
  g_test_add_func("/groundhog/buzz-service/startup-resume", buzz_test_startup_and_resume);
  g_test_add_func("/groundhog/buzz-service/unauthenticated-eose", buzz_test_eose_not_authority);
  g_test_add_func("/groundhog/buzz-service/catalog-disconnect", buzz_test_catalog_disconnect);
  g_test_add_func("/groundhog/buzz-service/discovery-cancel", buzz_test_cancel_discovery);
  g_test_add_func("/groundhog/buzz-service/dm/commands", buzz_test_dm_commands);
  g_test_add_func("/groundhog/buzz-service/dm/visibility", buzz_test_dm_visibility);
  g_test_add_func("/groundhog/buzz-service/dm/unconfirmed", buzz_test_dm_unconfirmed);
  g_test_add_func("/groundhog/buzz-service/dm/signer-cancel", buzz_test_dm_signer_cancel);
  g_test_add_func("/groundhog/buzz-http-media/claim/policy", buzz_test_policy_claim);
  g_test_add_func("/groundhog/buzz-http-media/claim/remove", buzz_test_remove_claim);
  g_test_add_func("/groundhog/buzz-http-media/claim/lost-response", buzz_test_lost_response);
  g_test_add_func("/groundhog/buzz-http-media/media/transfer", buzz_test_media);
#endif
#ifdef GH_TEST_BUZZ_UI
run:;
#endif
  g_test_add_func("/groundhog/nip29-service/reply-events-and-multi-member",
                  test_reply_events_and_multi_member);
  g_test_add_func("/groundhog/nip29-service/auth-recovery-on-state-change",
                  test_auth_recovery_on_state_change);
  gint rc = g_test_run();
  gh_test_bus_down(&shared_bus);
  g_free(hex_alice);
  g_free(hex_bob);
  g_free(hex_carol);
  g_free(npub_alice);
  g_free(npub_bob);
  return rc;
}
