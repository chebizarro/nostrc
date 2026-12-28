/* Included by the NIP-29 service driver to share its isolated store/signer. */
#include "gh-buzz-service.h"
#include "gh-relay-net.h"

#define BUZZ_CHAN "8feee0a5-9027-4500-ad45-3fd9006f1abc"
#define BUZZ_DM "8feee0a5-9027-4500-ad45-3fd9006f1abd"

typedef struct {
  Fixture core;
  Nip29Relay relay;
  GhNetSession *network;
  GhBuzzService *service;
} BuzzFixture;

static void
buzz_up_with_reactions(BuzzFixture *f, Nip29Reactions *reactions)
{
  fixture_up(&f->core);
  if (reactions) {
    service_down(&f->core);
    nip29_reactions_open(&f->core, reactions);
    service_up(&f->core);
  }
  g_settings_set_boolean(f->core.settings, "allow-local-network", TRUE);
  f->network = gh_net_session_new(f->core.settings);
  gh_relay_net_install(f->network);
  buzz_relay_init(&f->relay);
  g_autoptr(GhNetHttp) http = gh_net_http_new(f->core.settings);
  g_autoptr(GError) error = NULL;
  f->service = gh_buzz_service_new(f->core.store, f->core.accounts, f->core.service, http, &error);
  g_assert_no_error(error);
  g_assert_nonnull(f->service);
}

static void
buzz_up(BuzzFixture *f)
{
  buzz_up_with_reactions(f, NULL);
}

static void
buzz_down(BuzzFixture *f)
{
  gh_test_release(f->service);
  fixture_down(&f->core);
  nip29_relay_clear(&f->relay);
  gh_relay_net_install(NULL);
  g_object_unref(f->network);
}

typedef struct { GhBuzzWorkspace *workspace; GhBuzzWorkspaceState state; } BuzzWait;
static gboolean
buzz_state_is(gpointer data)
{
  BuzzWait *wait = data;
  return gh_buzz_workspace_get_state(wait->workspace) == wait->state;
}

static void
buzz_wait_state(GhBuzzWorkspace *workspace, GhBuzzWorkspaceState state)
{
  BuzzWait wait = {workspace, state};
  gh_test_spin_until(buzz_state_is, &wait);
}

static GhBuzzWorkspace *
buzz_add(BuzzFixture *f)
{
  g_autoptr(GError) error = NULL;
  GhBuzzWorkspace *workspace = gh_buzz_service_add_workspace(f->service, f->relay.url, &error);
  g_assert_no_error(error);
  g_assert_nonnull(workspace);
  return workspace;
}

typedef struct { gboolean done, ok; GError *error; } ClaimWait;
static void
buzz_claim_done(GObject *source, GAsyncResult *result, gpointer data)
{
  ClaimWait *wait = data;
  wait->ok = gh_buzz_workspace_claim_finish(GH_BUZZ_WORKSPACE(source), result, &wait->error);
  wait->done = TRUE;
}

static gboolean buzz_claim_finished(gpointer data) { return ((ClaimWait *)data)->done; }

typedef struct { GListModel *model; guint n; } BuzzCountWait;
static gboolean
buzz_count_is(gpointer data)
{
  BuzzCountWait *wait = data;
  return g_list_model_get_n_items(wait->model) == wait->n;
}

static void
buzz_test_admission(void)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  Nip29TestGroup *chat = nip29_add_group(&f.relay, BUZZ_CHAN, "Main");
  nip29_set_member(&f.relay, chat, hex_alice, NULL);
  g_object_set_data(G_OBJECT(f.relay.server), BUZZ_DM, "dm");
  Nip29TestGroup *dm = nip29_add_group(&f.relay, BUZZ_DM, "Private direct chat");
  nip29_set_member(&f.relay, dm, hex_alice, NULL);
  buzz_dm_visibility(&f.relay, hex_alice, BUZZ_DM);
  for (guint i = 0; i < 17; i++) {
    g_autofree gchar *id = g_strdup_printf("8feee0a5-9027-4500-ad45-%012u", i);
    Nip29TestGroup *extra = nip29_add_group(&f.relay, id, "Extra channel");
    nip29_set_member(&f.relay, extra, hex_alice, NULL);
  }
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  buzz_wait_state(workspace, GH_BUZZ_INVITE_REQUIRED);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(f.core.service)), ==, 0);
  ClaimWait claim = {0};
  gh_buzz_workspace_claim_async(workspace, "v2.fixture", NULL, FALSE, NULL, buzz_claim_done, &claim);
  gh_test_spin_until(buzz_claim_finished, &claim);
  g_assert_no_error(claim.error);
  g_assert_true(claim.ok);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  BuzzCountWait rooms = {G_LIST_MODEL(f.core.service), 19};
  gh_test_spin_until(buzz_count_is, &rooms);
  g_assert_cmpuint(f.relay.buzz_claims, ==, 1);
  g_assert_cmpuint(f.relay.auth_ok, >=, 3);
  g_assert_cmpuint(f.relay.auth_pubkeys->len, >, f.relay.auth_ok);
  g_assert_cmpuint(g_list_model_get_n_items(gh_buzz_workspace_get_dms(workspace)), ==, 0);
  g_autoptr(GhNip29Room) hidden_dm = gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_DM);
  g_assert_nonnull(hidden_dm);
  g_assert_true(gh_nip29_room_get_buzz_dm(hidden_dm));
  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_CHAN);
  g_assert_nonnull(room);
  g_assert_true(gh_nip29_room_get_buzz_access(room));
  g_assert_false(gh_buzz_workspace_can_search(workspace, room)); /* no advertised NIP-50 */
  for (guint i = 0; i < rooms.n; i++) {
    g_autoptr(GhNip29Room) subscribed = g_list_model_get_item(G_LIST_MODEL(f.core.service), i);
    wait_read(subscribed, GH_NIP29_READ_LIVE);
  }

  f.relay.buzz_member = FALSE;
  gh_buzz_workspace_retry(workspace);
  buzz_wait_state(workspace, GH_BUZZ_ACCESS_REMOVED);
  g_assert_false(gh_nip29_room_get_buzz_access(room));
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(f.core.service)), ==, 0);
  buzz_down(&f);
}

static void
buzz_test_unsupported(void)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  f.relay.nip11_no_key = TRUE;
  g_autoptr(GError) error = NULL;
  g_autofree gchar *path = g_strconcat(f.relay.url, "/nostr", NULL);
  g_assert_null(gh_buzz_service_add_workspace(f.service, path, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  buzz_wait_state(workspace, GH_BUZZ_UNSUPPORTED);
  g_assert_cmpuint(f.relay.auth_pubkeys->len, ==, 0);
  g_assert_cmpuint(f.relay.reqs, ==, 0);
  buzz_down(&f);
}

static void
buzz_test_policy_claim(void)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  f.relay.buzz_policy = "{\"unexpected\": true}";
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  buzz_wait_state(workspace, GH_BUZZ_INVITE_REQUIRED);
  ClaimWait unknown = {0};
  gh_buzz_workspace_claim_async(workspace, "v2.fixture", NULL, FALSE, NULL, buzz_claim_done, &unknown);
  gh_test_spin_until(buzz_claim_finished, &unknown);
  g_assert_error(unknown.error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
  g_clear_error(&unknown.error);
  g_assert_cmpuint(f.relay.buzz_claims, ==, 0);
  buzz_wait_state(workspace, GH_BUZZ_INVITE_REQUIRED);

  f.relay.buzz_policy = "{\"policy\":{\"terms_markdown\":\"terms\",\"privacy_markdown\":null,"
                        "\"age_attestation_required\":true,\"version\":\"w3\"}}";
  f.relay.buzz_require_receipt = TRUE;
  ClaimWait claim = {0};
  gh_buzz_workspace_claim_async(workspace, "v2.fixture", "w3", TRUE, NULL, buzz_claim_done, &claim);
  gh_test_spin_until(buzz_claim_finished, &claim);
  g_assert_no_error(claim.error);
  g_assert_true(claim.ok);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  g_assert_cmpuint(f.relay.buzz_accepts, ==, 1);
  g_assert_cmpuint(f.relay.buzz_claims, ==, 1);
  buzz_down(&f);
}

static gboolean
buzz_http_held(gpointer data)
{
  return ((Nip29Relay *)data)->buzz_pending_claim != NULL;
}

static void
buzz_test_remove_claim(void)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  f.relay.buzz_hold_claim = TRUE;
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  buzz_wait_state(workspace, GH_BUZZ_INVITE_REQUIRED);
  ClaimWait claim = {0};
  gh_buzz_workspace_claim_async(workspace, "v2.fixture", NULL, FALSE, NULL, buzz_claim_done, &claim);
  gh_test_spin_until(buzz_http_held, &f.relay);
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_buzz_service_remove_workspace(f.service, workspace, &error));
  g_assert_no_error(error);
  gh_test_spin_until(buzz_claim_finished, &claim);
  g_assert_error(claim.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error(&claim.error);
  g_assert_null(gh_buzz_service_lookup_workspace(f.service, f.relay.url));
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(f.service)), ==, 0);
  buzz_down(&f);
}

static void
buzz_test_startup_and_resume(void)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  f.relay.buzz_member = TRUE;
  Nip29TestGroup *chat = nip29_add_group(&f.relay, BUZZ_CHAN, "Main");
  nip29_set_member(&f.relay, chat, hex_alice, NULL);
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  BuzzCountWait rooms = {G_LIST_MODEL(f.core.service), 1};
  gh_test_spin_until(buzz_count_is, &rooms);
  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_CHAN);
  wait_read(room, GH_NIP29_READ_LIVE);
  f.core.mock.hold = TRUE;
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNip29Op) op = gh_nip29_service_send(f.core.service, room, "queued while leaving",
                                                 &error);
  g_assert_no_error(error);
  g_assert_nonnull(op);
  HeldWait held = {&f.core.mock, 1};
  gh_test_spin_until(signer_held, &held);
  g_autofree gchar *event_id = g_strdup(gh_nip29_op_get_event_id(op));
  g_clear_object(&op);
  g_clear_object(&room);

  guint reqs = f.relay.reqs;
  guint published = f.relay.events_seen;
  gh_test_release(g_steal_pointer(&f.service));
  restart(&f.core);
  drain();
  g_assert_cmpuint(f.relay.reqs, ==, reqs);
  g_assert_cmpuint(f.relay.events_seen, ==, published);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(f.core.service)), ==, 0);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(f.core.model)), ==, 0);
  g_assert_true(gh_nip29_service_is_managed(f.core.service, f.relay.url));
  g_assert_cmpuint(f.core.mock.held->len, ==, 1);

  f.core.mock.hold = FALSE;
  gh_test_signer_release_all(&f.core.mock); /* stale answer after restart */
  g_autoptr(GhNetHttp) http = gh_net_http_new(f.core.settings);
  f.service = gh_buzz_service_new(f.core.store, f.core.accounts, f.core.service, http, &error);
  g_assert_no_error(error);
  g_autoptr(GhBuzzWorkspace) restored = gh_buzz_service_lookup_workspace(f.service, f.relay.url);
  g_assert_nonnull(restored);
  buzz_wait_state(restored, GH_BUZZ_READY);
  wait_count(&f.relay.events_seen, published + 1);
  g_autoptr(GPtrArray) ops = gh_nip29_outbox_dup_ops(gh_nip29_service_get_outbox(f.core.service));
  g_assert_cmpuint(ops->len, ==, 1);
  wait_relay_ok(&f.core, g_ptr_array_index(ops, 0));
  NostrEvent *sent = nip29_last_received(&f.relay, 9);
  g_assert_nonnull(sent);
  g_assert_cmpstr(nip29_event_id(sent), ==, event_id);
  nostr_event_free(sent);
  buzz_down(&f);
}

static void
buzz_test_lost_response(void)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  f.relay.buzz_hold_claim = TRUE;
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  buzz_wait_state(workspace, GH_BUZZ_INVITE_REQUIRED);
  ClaimWait claim = {0};
  g_autoptr(GCancellable) cancel = g_cancellable_new();
  gh_buzz_workspace_claim_async(workspace, "v2.fixture", NULL, FALSE, cancel, buzz_claim_done, &claim);
  gh_test_spin_until(buzz_http_held, &f.relay);
  g_cancellable_cancel(cancel);
  gh_test_spin_until(buzz_claim_finished, &claim);
  g_assert_error(claim.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error(&claim.error);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  g_assert_cmpuint(f.relay.buzz_claims, ==, 1);
  buzz_down(&f);
}

static void
buzz_test_eose_not_authority(void)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  f.relay.require_auth = FALSE; /* dishonest NIP-11, public EOSE */
  Nip29TestGroup *chat = nip29_add_group(&f.relay, BUZZ_CHAN, "Main");
  nip29_set_member(&f.relay, chat, hex_alice, NULL);
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  buzz_wait_state(workspace, GH_BUZZ_AUTH_REFUSED);
  g_assert_cmpuint(f.relay.auth_ok, ==, 0);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(f.core.service)), ==, 0);
  buzz_down(&f);
}

typedef struct {
  gboolean done;
  GError *error;
} BuzzReadResult;

static gboolean
buzz_read_done(gpointer data)
{
  return ((BuzzReadResult *)data)->done;
}

static void
buzz_refresh_done(GObject *source, GAsyncResult *result, gpointer data)
{
  BuzzReadResult *read = data;
  gh_buzz_workspace_refresh_channels_finish(GH_BUZZ_WORKSPACE(source), result, &read->error);
  read->done = TRUE;
}

static void
buzz_lookup_done(GObject *source, GAsyncResult *result, gpointer data)
{
  BuzzReadResult *read = data;
  g_autoptr(GhBuzzChannelItem) item =
    gh_buzz_workspace_lookup_channel_finish(GH_BUZZ_WORKSPACE(source), result, &read->error);
  read->done = TRUE;
}

typedef struct {
  Nip29Relay *relay;
  gboolean named;
  SoupWebsocketConnection *connection;
} BuzzCatalog;

static gboolean
buzz_catalog_received(gpointer data)
{
  BuzzCatalog *catalog = data;
  for (guint i = 0; i < catalog->relay->subs->len; i++) {
    Nip29Sub *sub = g_ptr_array_index(catalog->relay->subs, i);
    if (sub->filters->count == (catalog->named ? 2 : 1) &&
        nostr_filter_kinds_get(&sub->filters->filters[0], 0) == NOSTR_KIND_SIMPLE_GROUP_METADATA) {
      catalog->connection = sub->connection;
      return TRUE;
    }
  }
  return FALSE;
}

static gboolean
buzz_only_live(gpointer data)
{
  return ((Nip29Relay *)data)->subs->len == 1;
}

static void
buzz_begin_held_discovery(BuzzFixture *f, GhBuzzWorkspace *workspace)
{
  /* Empty catalog: wait for the initial round to settle before withholding
   * EOSE on the next subscription. Only the roster/notice scope stays live. */
  BuzzReadResult initial = {0};
  gh_buzz_workspace_refresh_channels_async(workspace, NULL, buzz_refresh_done, &initial);
  gh_test_spin_until(buzz_read_done, &initial);
  g_assert_no_error(initial.error);
  gh_test_spin_until(buzz_only_live, &f->relay);
  f->relay.hold_eose = TRUE;
}

static gboolean
buzz_socket_closed(gpointer data)
{
  return soup_websocket_connection_get_state(data) == SOUP_WEBSOCKET_STATE_CLOSED;
}

/* GLib's normal fatal-log path can enter a debugger breakpoint rather
 * than exit (seen on macOS). GTest subprocess mode exits nonzero on a
 * fatal log, and the parent reports a failed case without trapping again. */
static gboolean
buzz_discovery_in_child(void)
{
  if (g_test_subprocess())
    return TRUE;
  g_test_trap_subprocess(NULL, 30 * G_USEC_PER_SEC,
                         G_TEST_SUBPROCESS_INHERIT_STDOUT | G_TEST_SUBPROCESS_INHERIT_STDERR);
  if (!g_test_trap_has_passed())
    g_test_fail_printf("Workspace discovery subprocess failed");
  return FALSE;
}

static void
buzz_test_catalog_disconnect(void)
{
  if (!buzz_discovery_in_child())
    return;
  BuzzFixture f = {0};
  buzz_up(&f);
  f.relay.buzz_member = TRUE;
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  buzz_begin_held_discovery(&f, workspace);

  BuzzReadResult refresh = {0};
  BuzzCatalog catalog = { .relay = &f.relay };
  gh_buzz_workspace_refresh_channels_async(workspace, NULL, buzz_refresh_done, &refresh);
  gh_test_spin_until(buzz_catalog_received, &catalog);
  g_assert_false(refresh.done);
  g_assert_false(gh_buzz_workspace_get_discovery_incomplete(workspace));

  /* The directory and membership sockets both lack EOSE. Losing just the
   * directory must finish the refresh without waiting for the other socket. */
  /* Let libsoup detach its poll sources before closing the owned stream.
   * The WebSocket close sends no EOSE and still exercises DISCONNECTED. */
  soup_websocket_connection_close(catalog.connection, SOUP_WEBSOCKET_CLOSE_GOING_AWAY, NULL);
  gh_test_spin_until(buzz_read_done, &refresh);
  g_assert_error(refresh.error, G_IO_ERROR, G_IO_ERROR_FAILED);
  g_clear_error(&refresh.error);
  g_assert_true(gh_buzz_workspace_get_discovery_incomplete(workspace));
  g_assert_cmpint(gh_buzz_workspace_get_state(workspace), ==, GH_BUZZ_READY);
  buzz_down(&f);
}

static void
buzz_test_cancel_discovery(void)
{
  if (!buzz_discovery_in_child())
    return;
  BuzzFixture f = {0};
  buzz_up(&f);
  f.relay.buzz_member = TRUE;
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  buzz_begin_held_discovery(&f, workspace);

  BuzzReadResult refresh = {0};
  BuzzCatalog catalog = { .relay = &f.relay };
  g_autoptr(GCancellable) refresh_cancel = g_cancellable_new();
  gh_buzz_workspace_refresh_channels_async(workspace, refresh_cancel, buzz_refresh_done, &refresh);
  gh_test_spin_until(buzz_catalog_received, &catalog);
  g_assert_false(refresh.done);
  g_cancellable_cancel(refresh_cancel);
  gh_test_spin_until(buzz_read_done, &refresh);
  g_assert_error(refresh.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error(&refresh.error);
  gh_test_spin_until(buzz_socket_closed, catalog.connection);

  BuzzReadResult lookup = {0};
  BuzzCatalog named = { .relay = &f.relay, .named = TRUE };
  g_autoptr(GCancellable) lookup_cancel = g_cancellable_new();
  gh_buzz_workspace_lookup_channel_async(workspace, BUZZ_CHAN, lookup_cancel, buzz_lookup_done, &lookup);
  gh_test_spin_until(buzz_catalog_received, &named);
  g_assert_false(lookup.done);
  g_cancellable_cancel(lookup_cancel);
  gh_test_spin_until(buzz_read_done, &lookup);
  g_assert_error(lookup.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error(&lookup.error);
  gh_test_spin_until(buzz_socket_closed, named.connection);
  buzz_down(&f);
}
