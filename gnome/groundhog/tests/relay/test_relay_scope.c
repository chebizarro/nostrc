#include "gh-relay-scope.h"
#include "fake-auth-signer.h"

#include <gio/gio.h>
#include <nostr-event.h>
#include <string.h>
#include <stdlib.h>

typedef struct {
  GPtrArray *opened;
  GPtrArray *closed;
  guint events;
  guint eose;
  guint auth;
  guint closed_notices;
  guint ok;
  guint disconnected;
  guint refused;
  gboolean last_backfill;
  gboolean last_accepted;
  gboolean last_incomplete;
  gchar *last_url;
  gchar *last_detail;
  GPtrArray *scopes;         /* optional: every scope opened (borrowed) */
} Fixture;

#define OTHER_AUTH_ID "1111111111111111111111111111111111111111111111111111111111111111"

static gpointer
fake_open(GhRelayScope *scope, const gchar *url, const NostrFilters *filters,
          gpointer data, GError **error)
{
  (void)scope;
  (void)filters;
  (void)error;
  Fixture *fixture = data;
  g_ptr_array_add(fixture->opened, g_strdup(url));
  if (fixture->scopes)
    g_ptr_array_add(fixture->scopes, scope);
  return g_strdup(url); /* one simulated REQ destination per open */
}

static void
fake_close(gpointer handle, gpointer data)
{
  Fixture *fixture = data;
  g_ptr_array_add(fixture->closed, g_strdup(handle));
  g_free(handle);
}

static const GhRelayTransport fake_transport = {
  .open = fake_open,
  .close = fake_close,
};

static void
on_update(GhRelayScope *scope, const GhRelayUpdate *update, gpointer data)
{
  (void)scope;
  Fixture *fixture = data;
  g_free(fixture->last_url);
  g_free(fixture->last_detail);
  fixture->last_url = g_strdup(update->url);
  fixture->last_detail = g_strdup(update->detail);
  switch (update->notice) {
  case GH_RELAY_NOTICE_EVENT:
    fixture->events++;
    fixture->last_backfill = update->backfill;
    g_assert_nonnull(update->event_id);
    break;
  case GH_RELAY_NOTICE_EOSE:
    fixture->eose++;
    fixture->last_incomplete = update->incomplete;
    break;
  case GH_RELAY_NOTICE_AUTH: fixture->auth++; break;
  case GH_RELAY_NOTICE_AUTH_REFUSED: fixture->refused++; break;
  case GH_RELAY_NOTICE_RELAY_NOTICE: break;
  case GH_RELAY_NOTICE_CLOSED: fixture->closed_notices++; break;
  case GH_RELAY_NOTICE_OK:
    fixture->ok++;
    fixture->last_accepted = update->accepted;
    break;
  case GH_RELAY_NOTICE_DISCONNECTED: fixture->disconnected++; break;
  case GH_RELAY_NOTICE_ERROR: g_assert_not_reached();
  }
}

static gchar *
signed_json_at(const gchar *content, gint64 created_at)
{
  NostrEvent *event = nostr_event_new();
  g_assert_nonnull(event);
  nostr_event_set_created_at(event, created_at);
  nostr_event_set_kind(event, 1);
  nostr_event_set_content(event, content);
  g_assert_cmpint(nostr_event_sign(event,
    "0000000000000000000000000000000000000000000000000000000000000001"), ==, 0);
  char *json = nostr_event_serialize_compact(event);
  g_assert_nonnull(json);
  gchar *copy = g_strdup(json);
  free(json);
  nostr_event_free(event);
  return copy;
}

static gchar *
signed_json(const gchar *content)
{
  return signed_json_at(content, 1700000000);
}

static void
fixture_clear(Fixture *fixture)
{
  g_ptr_array_unref(fixture->opened);
  g_ptr_array_unref(fixture->closed);
  g_free(fixture->last_url);
  g_free(fixture->last_detail);
}

static void
test_destinations_late_add_and_generation(void)
{
  Fixture dm = { .opened = g_ptr_array_new_with_free_func(g_free),
                 .closed = g_ptr_array_new_with_free_func(g_free) };
  Fixture group = { .opened = g_ptr_array_new_with_free_func(g_free),
                    .closed = g_ptr_array_new_with_free_func(g_free) };
  GhRelayScope *dm_scope = gh_relay_scope_new_with_transport(41,
    nostr_filters_new(), &fake_transport, &dm, on_update, &dm);
  GhRelayScope *group_scope = gh_relay_scope_new_with_transport(41,
    nostr_filters_new(), &fake_transport, &group, on_update, &group);
  g_assert_true(gh_relay_scope_add_url(dm_scope, "wss://nos.lol", NULL));
  g_assert_true(gh_relay_scope_add_url(group_scope, "wss://relay.nostr.band", NULL));
  gh_relay_scope_start(dm_scope);
  gh_relay_scope_start(group_scope);
  g_assert_cmpuint(dm.opened->len, ==, 1);
  g_assert_cmpstr(g_ptr_array_index(dm.opened, 0), ==, "wss://nos.lol");
  g_assert_cmpuint(group.opened->len, ==, 1);
  g_assert_cmpstr(g_ptr_array_index(group.opened, 0), ==,
                  "wss://relay.nostr.band");
  /* A relay added after the first REQ receives only this scope's REQ. */
  g_assert_true(gh_relay_scope_add_url(dm_scope, "wss://relay.example", NULL));
  g_assert_cmpuint(dm.opened->len, ==, 2);
  g_assert_cmpstr(g_ptr_array_index(dm.opened, 1), ==, "wss://relay.example");
  g_assert_cmpuint(group.opened->len, ==, 1);
  g_assert_true(gh_relay_scope_add_url(dm_scope, "wss://relay.example", NULL));
  g_assert_cmpuint(dm.opened->len, ==, 2);

  g_autofree gchar *first = signed_json("first");
  g_autofree gchar *second = signed_json("second");
  g_autofree gchar *third = signed_json("third");
  gh_relay_scope_event(dm_scope, "wss://relay.nostr.band", first);
  gh_relay_scope_event(dm_scope, "wss://nos.lol", "{bad json");
  g_assert_cmpuint(dm.events, ==, 0);
  gh_relay_scope_event(dm_scope, "wss://nos.lol", first);
  g_assert_cmpuint(dm.events, ==, 1);
  g_assert_true(dm.last_backfill);
  gh_relay_scope_event(dm_scope, "wss://relay.example", first);
  g_assert_cmpuint(dm.events, ==, 1); /* duplicate across two URLs */
  gh_relay_scope_eose(dm_scope, "wss://nos.lol");
  g_assert_cmpuint(dm.eose, ==, 1);
  gh_relay_scope_event(dm_scope, "wss://nos.lol", second);
  g_assert_cmpuint(dm.events, ==, 2);
  g_assert_false(dm.last_backfill);
  gh_relay_scope_eose(dm_scope, "wss://relay.example");
  g_assert_cmpuint(dm.eose, ==, 2);
  gh_relay_scope_notice(dm_scope, "wss://relay.example",
                         GH_RELAY_NOTICE_DISCONNECTED, NULL, FALSE, NULL);
  g_assert_cmpuint(dm.disconnected, ==, 1);
  gh_relay_scope_event(dm_scope, "wss://relay.example", third);
  g_assert_cmpuint(dm.events, ==, 3);
  g_assert_true(dm.last_backfill);
  gh_relay_scope_eose(dm_scope, "wss://relay.example");
  g_assert_cmpuint(dm.eose, ==, 3);
  gh_relay_scope_notice(dm_scope, "wss://nos.lol", GH_RELAY_NOTICE_AUTH,
                         NULL, FALSE, "auth needed");
  gh_relay_scope_notice(dm_scope, "wss://nos.lol", GH_RELAY_NOTICE_CLOSED,
                         NULL, FALSE, "restricted: denied");
  gh_relay_scope_notice(dm_scope, "wss://relay.example", GH_RELAY_NOTICE_OK,
                         "event-id", TRUE, "stored locally");
  g_assert_cmpuint(dm.auth, ==, 1);
  g_assert_cmpuint(dm.closed_notices, ==, 1);
  g_assert_cmpuint(dm.ok, ==, 1);
  g_assert_true(dm.last_accepted); /* explicitly relay-local, not upstream */
  g_assert_cmpstr(dm.last_detail, ==, "stored locally");
  gh_relay_scope_cancel(dm_scope);
  g_assert_cmpuint(gh_relay_scope_get_generation(dm_scope), ==, 42);
  g_assert_cmpuint(dm.closed->len, ==, 2);
  gh_relay_scope_event(dm_scope, "wss://nos.lol", first);
  gh_relay_scope_eose(dm_scope, "wss://nos.lol");
  gh_relay_scope_notice(dm_scope, "wss://nos.lol", GH_RELAY_NOTICE_OK,
                         "event-id", TRUE, NULL);
  g_assert_cmpuint(dm.events, ==, 3);
  g_assert_cmpuint(dm.eose, ==, 3);
  g_assert_cmpuint(dm.ok, ==, 1);
  g_autoptr(GError) error = NULL;
  g_assert_false(gh_relay_scope_add_url(dm_scope, "wss://new.example", &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  gh_relay_scope_unref(dm_scope);
  gh_relay_scope_unref(group_scope);
  fixture_clear(&dm);
  fixture_clear(&group);
}

static void
test_url_bound(void)
{
  Fixture fixture = { .opened = g_ptr_array_new_with_free_func(g_free),
                      .closed = g_ptr_array_new_with_free_func(g_free) };
  GhRelayScope *scope = gh_relay_scope_new_with_transport(1,
    nostr_filters_new(), &fake_transport, &fixture, on_update, &fixture);
  g_autoptr(GError) error = NULL;
  const gchar *invalid[] = { "https://nos.lol", "ws://", "wss://user@nos.lol" };
  for (gsize i = 0; i < G_N_ELEMENTS(invalid); i++) {
    g_assert_false(gh_relay_scope_add_url(scope, invalid[i], &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);
  }
  for (guint i = 0; i < 16; i++) {
    g_autofree gchar *url = g_strdup_printf("wss://relay%u.example", i);
    g_assert_true(gh_relay_scope_add_url(scope, url, &error));
  }
  g_assert_false(gh_relay_scope_add_url(scope, "wss://overflow.example", &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE);
  gh_relay_scope_start(scope);
  g_assert_cmpuint(fixture.opened->len, ==, 16);
  gh_relay_scope_unref(scope);
  fixture_clear(&fixture);
}

/* ---- NIP-42 against a recording transport ---- */

#define AUTH_URL "wss://auth.example"
#define OTHER_URL "wss://other.example"
#define NONE_URL "wss://none.example"

typedef struct {
  Fixture base;            /* first: fake_open/fake_close see a Fixture */
  GPtrArray *sent_auth;    /* signed AUTH event JSON, in order */
  GPtrArray *sent_urls;    /* the handle (URL) each was sent on */
  guint resubscribes;
  gboolean send_fails;
  FakeSigner signer;
} AuthFixture;

static gboolean
record_send_auth(gpointer handle, const gchar *signed_event_json, gpointer data,
                 GError **error)
{
  AuthFixture *fixture = data;
  if (fixture->send_fails) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BROKEN_PIPE, "socket gone");
    return FALSE;
  }
  g_ptr_array_add(fixture->sent_auth, g_strdup(signed_event_json));
  g_ptr_array_add(fixture->sent_urls, g_strdup(handle));
  return TRUE;
}

static void
record_resubscribe(gpointer handle, gpointer data)
{
  AuthFixture *fixture = data;
  (void)handle;
  fixture->resubscribes++;
}

static const GhRelayAuthTransport record_auth_transport = {
  .send_auth = record_send_auth,
  .resubscribe = record_resubscribe,
};

static void
on_auth_update(GhRelayScope *scope, const GhRelayUpdate *update, gpointer data)
{
  AuthFixture *fixture = data;
  if (update->notice != GH_RELAY_NOTICE_ERROR)
    on_update(scope, update, &fixture->base);
}

static void
auth_fixture_init(AuthFixture *fixture, FakeSignMode sign_mode)
{
  memset(fixture, 0, sizeof *fixture);
  fixture->base.opened = g_ptr_array_new_with_free_func(g_free);
  fixture->base.closed = g_ptr_array_new_with_free_func(g_free);
  fixture->sent_auth = g_ptr_array_new_with_free_func(g_free);
  fixture->sent_urls = g_ptr_array_new_with_free_func(g_free);
  fixture->signer.mode = sign_mode;
}

/* Every scope here HAS an account signer, so tests show it is used only
 * where the caller chose ACCOUNT for that URL. */
static GhRelayScope *
auth_scope_new(AuthFixture *fixture, FakeSignMode sign_mode, GhRelayAuthMode mode,
               gboolean with_auth_transport)
{
  auth_fixture_init(fixture, sign_mode);
  GhRelayScope *scope = gh_relay_scope_new_with_transport(7, nostr_filters_new(),
    &fake_transport, fixture, on_auth_update, fixture);
  if (with_auth_transport)
    gh_relay_scope_set_auth_transport(scope, &record_auth_transport);
  g_autoptr(GhRelayAuthSigner) signer = fake_signer_new(&fixture->signer, 7, NULL);
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_relay_scope_set_account_signer(scope, signer, &error));
  g_assert_true(gh_relay_scope_add_url(scope, AUTH_URL, NULL));
  g_assert_true(gh_relay_scope_set_url_auth(scope, AUTH_URL, mode, &error));
  g_assert_no_error(error);
  gh_relay_scope_start(scope);
  return scope;
}

static void
auth_fixture_clear(AuthFixture *fixture)
{
  g_ptr_array_unref(fixture->sent_auth);
  g_ptr_array_unref(fixture->sent_urls);
  fake_signer_clear(&fixture->signer);
  fixture_clear(&fixture->base);
}

/* The id of AUTH event @index, after checking it is the signed 22242 for
 * its relay and @challenge. */
static gchar *
auth_id_at(AuthFixture *fixture, guint index, const gchar *challenge)
{
  g_assert_cmpuint(index, <, fixture->sent_auth->len);
  gchar id[65] = {0};
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_relay_auth_verify_signed(g_ptr_array_index(fixture->sent_auth, index),
                                            g_ptr_array_index(fixture->sent_urls, index),
                                            challenge, NULL,
                                            g_get_real_time() / G_USEC_PER_SEC,
                                            id, &error));
  g_assert_no_error(error);
  assert_auth_from_session_template(g_ptr_array_index(fixture->sent_auth, index));
  return g_strdup(id);
}

static gchar *
last_auth_id(AuthFixture *fixture, const gchar *challenge)
{
  return auth_id_at(fixture, fixture->sent_auth->len - 1, challenge);
}

static void
closed_auth_required_on(GhRelayScope *scope, const gchar *url)
{
  gh_relay_scope_notice(scope, url, GH_RELAY_NOTICE_CLOSED, NULL, FALSE,
                         "auth-required: members only");
}

static void
closed_auth_required(GhRelayScope *scope)
{
  closed_auth_required_on(scope, AUTH_URL);
}

/* Challenge, then the refused REQ: one AUTH as the account, the REQ is
 * re-issued on the relay's OK, and neither the held CLOSED nor the AUTH OK
 * is reported. The retried REQ refused again for the same challenge is
 * reported, with no second AUTH, and a later challenge does not restart it. */
static void
test_auth_retries_req_once(void)
{
  AuthFixture fixture;
  GhRelayScope *scope = auth_scope_new(&fixture, FAKE_SIGN_OK, GH_RELAY_AUTH_ACCOUNT, TRUE);
  gh_relay_scope_auth_challenge(scope, AUTH_URL, "challenge-1");
  g_assert_cmpuint(fixture.base.auth, ==, 1);
  drain_pending();
  g_assert_cmpuint(fixture.signer.calls, ==, 0); /* lazy: nothing asked yet */

  closed_auth_required(scope);
  g_assert_cmpuint(fixture.base.closed_notices, ==, 0);
  iterate_until(&fixture.sent_auth->len, 1);
  g_assert_cmpuint(fixture.signer.calls, ==, 1);
  g_assert_nonnull(strstr(fixture.signer.last_unsigned, "22242"));
  g_autofree gchar *id = last_auth_id(&fixture, "challenge-1");
  g_autofree gchar *account = fake_account_pubkey();
  g_autofree gchar *signed_as = auth_event_pubkey(g_ptr_array_index(fixture.sent_auth, 0));
  g_assert_cmpstr(signed_as, ==, account);

  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_OK, OTHER_AUTH_ID,
                         TRUE, "");
  g_assert_cmpuint(fixture.resubscribes, ==, 0);
  g_assert_cmpuint(fixture.base.ok, ==, 1); /* not ours: reported */
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_OK, id, TRUE, "");
  g_assert_cmpuint(fixture.resubscribes, ==, 1);
  g_assert_cmpuint(fixture.base.ok, ==, 1);
  g_assert_cmpuint(fixture.base.closed_notices, ==, 0);
  gh_relay_scope_eose(scope, AUTH_URL);
  g_assert_cmpuint(fixture.base.eose, ==, 1);

  closed_auth_required(scope);
  g_assert_cmpuint(fixture.base.closed_notices, ==, 1);
  g_assert_cmpstr(fixture.base.last_detail, ==, "auth-required: members only");
  gh_relay_scope_auth_challenge(scope, AUTH_URL, "challenge-2");
  drain_pending();
  g_assert_cmpuint(fixture.signer.calls, ==, 1);
  g_assert_cmpuint(fixture.sent_auth->len, ==, 1);
  g_assert_cmpuint(fixture.resubscribes, ==, 1);
  gh_relay_scope_unref(scope);
  auth_fixture_clear(&fixture);
}

/* A CLOSED before any challenge is reported at once; the challenge that
 * follows still earns the single authenticated retry. */
static void
test_auth_challenge_after_closed(void)
{
  AuthFixture fixture;
  GhRelayScope *scope = auth_scope_new(&fixture, FAKE_SIGN_OK, GH_RELAY_AUTH_ACCOUNT, TRUE);
  closed_auth_required(scope);
  g_assert_cmpuint(fixture.base.closed_notices, ==, 1);
  gh_relay_scope_auth_challenge(scope, AUTH_URL, "late");
  iterate_until(&fixture.sent_auth->len, 1);
  g_autofree gchar *id = last_auth_id(&fixture, "late");
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_OK, id, TRUE, "");
  g_assert_cmpuint(fixture.resubscribes, ==, 1);
  g_assert_cmpuint(fixture.base.closed_notices, ==, 1);
  gh_relay_scope_unref(scope);
  auth_fixture_clear(&fixture);
}

/* Refused signing, a signed event that fails local verification, a failed
 * AUTH write and the relay's OK false all end in the relay's CLOSED, with
 * no REQ retry. Only the verified event is ever handed to the transport. */
static void
test_auth_failures_report_closed(void)
{
  const FakeSignMode local[] = { FAKE_SIGN_DENY, FAKE_SIGN_WRONG_CHALLENGE,
                                 FAKE_SIGN_WRONG_RELAY, FAKE_SIGN_BAD_SIG };
  for (gsize i = 0; i < G_N_ELEMENTS(local); i++) {
    AuthFixture fixture;
    GhRelayScope *scope = auth_scope_new(&fixture, local[i], GH_RELAY_AUTH_ACCOUNT, TRUE);
    gh_relay_scope_auth_challenge(scope, AUTH_URL, "challenge");
    closed_auth_required(scope);
    iterate_until(&fixture.base.closed_notices, 1);
    g_assert_cmpuint(fixture.signer.calls, ==, 1);
    g_assert_cmpuint(fixture.sent_auth->len, ==, 0);
    g_assert_cmpuint(fixture.resubscribes, ==, 0);
    g_assert_cmpstr(fixture.base.last_detail, ==, "auth-required: members only");
    gh_relay_scope_unref(scope);
    auth_fixture_clear(&fixture);
  }

  AuthFixture write;
  GhRelayScope *scope = auth_scope_new(&write, FAKE_SIGN_OK, GH_RELAY_AUTH_ACCOUNT, TRUE);
  write.send_fails = TRUE;
  gh_relay_scope_auth_challenge(scope, AUTH_URL, "challenge");
  closed_auth_required(scope);
  iterate_until(&write.base.closed_notices, 1);
  g_assert_cmpuint(write.signer.calls, ==, 1);
  gh_relay_scope_unref(scope);
  auth_fixture_clear(&write);

  /* The relay refusing an EPHEMERAL AUTH is terminal: never escalated to
   * the account. */
  const GhRelayAuthMode refused_modes[] = { GH_RELAY_AUTH_ACCOUNT, GH_RELAY_AUTH_EPHEMERAL };
  for (gsize i = 0; i < G_N_ELEMENTS(refused_modes); i++) {
    AuthFixture refused;
    scope = auth_scope_new(&refused, FAKE_SIGN_OK, refused_modes[i], TRUE);
    gh_relay_scope_auth_challenge(scope, AUTH_URL, "challenge");
    closed_auth_required(scope);
    iterate_until(&refused.sent_auth->len, 1);
    g_autofree gchar *id = last_auth_id(&refused, "challenge");
    gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_OK, id, FALSE,
                           "restricted: not on the list");
    g_assert_cmpuint(refused.base.closed_notices, ==, 1);
    g_assert_cmpstr(refused.base.last_detail, ==, "auth-required: members only");
    g_assert_cmpuint(refused.base.ok, ==, 0);
    g_assert_cmpuint(refused.resubscribes, ==, 0);
    drain_pending();
    g_assert_cmpuint(refused.sent_auth->len, ==, 1);
    g_assert_cmpuint(refused.signer.calls, ==, refused_modes[i] == GH_RELAY_AUTH_ACCOUNT ? 1 : 0);
    gh_relay_scope_unref(scope);
    auth_fixture_clear(&refused);
  }
}

/* A second matched refusal on this socket is not new membership evidence.
 * A transport disconnect resets the evidence boundary. */
static void
test_first_auth_refusal_per_connection(void)
{
  AuthFixture fixture;
  GhRelayScope *scope = auth_scope_new(&fixture, FAKE_SIGN_OK, GH_RELAY_AUTH_EPHEMERAL, TRUE);
  static const gchar *const challenges[] = { "first", "same-socket", "new-socket" };
  for (guint i = 0; i < G_N_ELEMENTS(challenges); i++) {
    if (i == 2)
      gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_DISCONNECTED, NULL, FALSE, NULL);
    gh_relay_scope_auth_challenge(scope, AUTH_URL, challenges[i]);
    closed_auth_required(scope);
    iterate_until(&fixture.sent_auth->len, i + 1);
    g_autofree gchar *id = last_auth_id(&fixture, challenges[i]);
    gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_OK, OTHER_AUTH_ID, FALSE,
                          "unrelated OK");
    g_assert_cmpuint(fixture.base.refused, ==, i == 0 ? 0 : 1);
    gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_OK, id, FALSE,
                          "restricted: not a relay member");
    g_assert_cmpuint(fixture.base.refused, ==, i == 2 ? 2 : 1);
    g_assert_cmpuint(fixture.base.closed_notices, ==, i + 1);
  }
  gh_relay_scope_unref(scope);
  auth_fixture_clear(&fixture);
}

/* NONE (the default, even with an account signer present) or no AUTH
 * transport: nothing is signed and the CLOSED is reported as before. */
static void
test_auth_off_is_unchanged(void)
{
  for (guint variant = 0; variant < 2; variant++) {
    AuthFixture fixture;
    GhRelayScope *scope = auth_scope_new(&fixture, FAKE_SIGN_OK,
                                         variant == 0 ? GH_RELAY_AUTH_NONE
                                                      : GH_RELAY_AUTH_ACCOUNT,
                                         variant == 0);
    gh_relay_scope_auth_challenge(scope, AUTH_URL, "challenge");
    closed_auth_required(scope);
    g_assert_cmpuint(fixture.base.auth, ==, 1);
    g_assert_cmpuint(fixture.base.closed_notices, ==, 1);
    drain_pending();
    g_assert_cmpuint(fixture.signer.calls, ==, 0);
    g_assert_cmpuint(fixture.sent_auth->len, ==, 0);
    gh_relay_scope_unref(scope);
    auth_fixture_clear(&fixture);
  }
}

/* One scope, three URLs, three identity choices: the account key signs
 * only for the ACCOUNT URL, the EPHEMERAL URL gets an unrelated key, and
 * the default URL gets nothing. */
static void
test_auth_identity_per_url(void)
{
  AuthFixture fixture;
  auth_fixture_init(&fixture, FAKE_SIGN_OK);
  GhRelayScope *scope = gh_relay_scope_new_with_transport(7, nostr_filters_new(),
    &fake_transport, &fixture, on_auth_update, &fixture);
  gh_relay_scope_set_auth_transport(scope, &record_auth_transport);
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_relay_scope_add_url(scope, AUTH_URL, NULL));
  g_assert_true(gh_relay_scope_add_url(scope, OTHER_URL, NULL));
  g_assert_true(gh_relay_scope_add_url(scope, NONE_URL, NULL));
  /* ACCOUNT needs the account signer; unknown URLs are refused. */
  g_assert_false(gh_relay_scope_set_url_auth(scope, AUTH_URL, GH_RELAY_AUTH_ACCOUNT, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_clear_error(&error);
  g_assert_false(gh_relay_scope_set_url_auth(scope, "wss://absent.example",
                                             GH_RELAY_AUTH_EPHEMERAL, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
  g_clear_error(&error);
  g_autoptr(GhRelayAuthSigner) signer = fake_signer_new(&fixture.signer, 7, NULL);
  g_assert_true(gh_relay_scope_set_account_signer(scope, signer, NULL));
  g_assert_true(gh_relay_scope_set_url_auth(scope, AUTH_URL, GH_RELAY_AUTH_ACCOUNT, NULL));
  g_assert_true(gh_relay_scope_set_url_auth(scope, OTHER_URL, GH_RELAY_AUTH_EPHEMERAL, NULL));
  gh_relay_scope_start(scope);

  const gchar *urls[] = { AUTH_URL, OTHER_URL, NONE_URL };
  for (gsize i = 0; i < G_N_ELEMENTS(urls); i++) {
    gh_relay_scope_auth_challenge(scope, urls[i], "challenge");
    closed_auth_required_on(scope, urls[i]);
  }
  iterate_until(&fixture.sent_auth->len, 2);
  drain_pending();
  g_assert_cmpuint(fixture.sent_auth->len, ==, 2);
  g_assert_cmpuint(fixture.signer.calls, ==, 1);          /* the ACCOUNT URL only */
  g_assert_cmpuint(fixture.base.closed_notices, ==, 1);   /* the NONE URL */
  g_assert_cmpstr(fixture.base.last_url, ==, NONE_URL);
  g_autofree gchar *account = fake_account_pubkey();
  for (guint i = 0; i < 2; i++) {
    g_autofree gchar *id = auth_id_at(&fixture, i, "challenge");
    g_autofree gchar *pubkey = auth_event_pubkey(g_ptr_array_index(fixture.sent_auth, i));
    if (g_strcmp0(g_ptr_array_index(fixture.sent_urls, i), AUTH_URL) == 0)
      g_assert_cmpstr(pubkey, ==, account);
    else
      g_assert_cmpstr(pubkey, !=, account);
  }
  gh_relay_scope_unref(scope);
  auth_fixture_clear(&fixture);
}

/* EPHEMERAL: each connection authenticates with a new key, never the
 * account's; the account signer is never asked. */
static void
test_auth_ephemeral_fresh_per_connection(void)
{
  AuthFixture fixture;
  GhRelayScope *scope = auth_scope_new(&fixture, FAKE_SIGN_OK, GH_RELAY_AUTH_EPHEMERAL, TRUE);
  g_autofree gchar *account = fake_account_pubkey();
  for (guint connection = 0; connection < 2; connection++) {
    g_autofree gchar *challenge = g_strdup_printf("challenge-%u", connection);
    gh_relay_scope_auth_challenge(scope, AUTH_URL, challenge);
    closed_auth_required(scope);
    iterate_until(&fixture.sent_auth->len, connection + 1);
    g_autofree gchar *id = last_auth_id(&fixture, challenge);
    gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_OK, id, TRUE, "");
    g_assert_cmpuint(fixture.resubscribes, ==, connection + 1);
    /* The connection drops; the transport redials. */
    gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_DISCONNECTED, NULL, FALSE, NULL);
  }
  g_autofree gchar *first = auth_event_pubkey(g_ptr_array_index(fixture.sent_auth, 0));
  g_autofree gchar *second = auth_event_pubkey(g_ptr_array_index(fixture.sent_auth, 1));
  g_assert_cmpstr(first, !=, second);
  g_assert_cmpstr(first, !=, account);
  g_assert_cmpstr(second, !=, account);
  g_assert_cmpuint(fixture.signer.calls, ==, 0);
  g_assert_cmpuint(fixture.base.closed_notices, ==, 0);
  gh_relay_scope_unref(scope);
  auth_fixture_clear(&fixture);
}

/* Cancelling the scope, losing the connection, or switching the URL's
 * identity while the signer is still working drops the AUTH: its operation
 * is cancelled, and its late result is neither sent nor used. */
static void
test_auth_dropped_while_signing(void)
{
  for (guint variant = 0; variant < 3; variant++) {
    AuthFixture fixture;
    GhRelayScope *scope = auth_scope_new(&fixture, FAKE_SIGN_HOLD, GH_RELAY_AUTH_ACCOUNT, TRUE);
    gh_relay_scope_auth_challenge(scope, AUTH_URL, "challenge");
    closed_auth_required(scope);
    iterate_until(&fixture.signer.calls, 1);
    if (variant == 0)
      gh_relay_scope_cancel(scope);
    else if (variant == 1)
      gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_DISCONNECTED,
                             NULL, FALSE, NULL);
    else
      g_assert_true(gh_relay_scope_set_url_auth(scope, AUTH_URL, GH_RELAY_AUTH_NONE, NULL));
    g_assert_true(fake_signer_release(&fixture.signer));
    drain_pending();
    g_assert_cmpuint(fixture.sent_auth->len, ==, 0);
    g_assert_cmpuint(fixture.base.closed_notices, ==, variant == 2 ? 1 : 0);
    g_assert_cmpuint(fixture.resubscribes, ==, 0);
    gh_relay_scope_unref(scope);
    auth_fixture_clear(&fixture);
  }
}

/* A new challenge while the AUTH is being signed: the attempt for the old
 * challenge is dropped (its late signature is never sent) and the held REQ
 * is answered with one AUTH for the new challenge, then re-issued once. */
static void
test_auth_rechallenge_while_signing(void)
{
  AuthFixture fixture;
  GhRelayScope *scope = auth_scope_new(&fixture, FAKE_SIGN_HOLD, GH_RELAY_AUTH_ACCOUNT, TRUE);
  gh_relay_scope_auth_challenge(scope, AUTH_URL, "challenge-1");
  closed_auth_required(scope);
  iterate_until(&fixture.signer.calls, 1);
  gh_relay_scope_auth_challenge(scope, AUTH_URL, "challenge-2");
  g_assert_true(fake_signer_release(&fixture.signer)); /* cancelled: never sent */
  iterate_until(&fixture.signer.calls, 2);
  g_assert_nonnull(strstr(fixture.signer.last_unsigned, "challenge-2"));
  g_assert_cmpuint(fixture.sent_auth->len, ==, 0);
  g_assert_false(fake_signer_release(&fixture.signer));
  iterate_until(&fixture.sent_auth->len, 1);
  g_autofree gchar *id = last_auth_id(&fixture, "challenge-2");
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_OK, id, TRUE, "");
  g_assert_cmpuint(fixture.resubscribes, ==, 1);
  g_assert_cmpuint(fixture.base.closed_notices, ==, 0);
  drain_pending();
  g_assert_cmpuint(fixture.sent_auth->len, ==, 1);
  gh_relay_scope_unref(scope);
  auth_fixture_clear(&fixture);

  /* Re-challenged after the AUTH was sent: the relay's late OK for the
   * superseded AUTH is ours, so it is neither reported nor acted on. */
  scope = auth_scope_new(&fixture, FAKE_SIGN_OK, GH_RELAY_AUTH_ACCOUNT, TRUE);
  gh_relay_scope_auth_challenge(scope, AUTH_URL, "challenge-1");
  closed_auth_required(scope);
  iterate_until(&fixture.sent_auth->len, 1);
  g_autofree gchar *superseded = last_auth_id(&fixture, "challenge-1");
  gh_relay_scope_auth_challenge(scope, AUTH_URL, "challenge-2");
  iterate_until(&fixture.sent_auth->len, 2);
  g_autofree gchar *current = last_auth_id(&fixture, "challenge-2");
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_OK, superseded, TRUE, "");
  g_assert_cmpuint(fixture.base.ok, ==, 0);
  g_assert_cmpuint(fixture.resubscribes, ==, 0);
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_OK, current, TRUE, "");
  g_assert_cmpuint(fixture.base.ok, ==, 0);
  g_assert_cmpuint(fixture.resubscribes, ==, 1);
  g_assert_cmpuint(fixture.base.closed_notices, ==, 0);
  gh_relay_scope_unref(scope);
  auth_fixture_clear(&fixture);
}

/* A signer of another generation is refused up front; one revoked with its
 * generation afterwards signs nothing, and the CLOSED is reported. */
/* ---- older pages on the live connection (nostrc-qp24.4.11) ---- */

static GArray *page_opens;   /* the sub of every open_sub, in order */
static GArray *page_closes;  /* the sub of every close_sub, in order */

static gboolean
record_open_sub(gpointer handle, guint sub, const NostrFilters *filters, gpointer data,
                GError **error)
{
  (void)handle;
  (void)filters;
  (void)data;
  (void)error;
  g_assert_cmpuint(sub, !=, 0);
  g_array_append_val(page_opens, sub);
  return TRUE;
}

static void
record_close_sub(gpointer handle, guint sub, gpointer data)
{
  (void)handle;
  (void)data;
  g_array_append_val(page_closes, sub);
}

static const GhRelaySubTransport record_sub_transport = {
  .open_sub = record_open_sub,
  .close_sub = record_close_sub,
};

typedef struct {
  guint events;
  guint eose;
  guint closed;
  guint disconnected;
  gboolean last_authenticated;
} PageLog;

static void
on_page(GhRelayPage *page, const GhRelayUpdate *update, gpointer data)
{
  (void)page;
  PageLog *log = data;
  switch (update->notice) {
  case GH_RELAY_NOTICE_EVENT:
    log->events++;
    g_assert_true(update->backfill);
    g_assert_true(update->stored);
    log->last_authenticated = update->authenticated;
    break;
  case GH_RELAY_NOTICE_EOSE: log->eose++; break;
  case GH_RELAY_NOTICE_CLOSED: log->closed++; break;
  case GH_RELAY_NOTICE_DISCONNECTED: log->disconnected++; break;
  default: g_assert_not_reached();
  }
}

static guint
last_sub(GArray *subs)
{
  g_assert_cmpuint(subs->len, >, 0);
  return g_array_index(subs, guint, subs->len - 1);
}

/* A page is a second REQ on the URL's connection with a sub of its own: its
 * answer is its own (not the live REQ's delivery), it needs no AUTH of its
 * own on an authenticated connection, a refusal before AUTH is held for the
 * connection's single AUTH and only that page is re-issued, and it ends
 * with the connection: its late frames reach nobody. */
static void
test_page_on_live_connection(void)
{
  page_opens = g_array_new(FALSE, FALSE, sizeof(guint));
  page_closes = g_array_new(FALSE, FALSE, sizeof(guint));
  g_autoptr(GError) error = NULL;
  PageLog log = { 0 };

  AuthFixture plain;
  GhRelayScope *scope = auth_scope_new(&plain, FAKE_SIGN_OK, GH_RELAY_AUTH_ACCOUNT, TRUE);
  g_assert_null(gh_relay_scope_open_page(scope, AUTH_URL, nostr_filters_new(), on_page, &log,
                                         &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
  g_clear_error(&error);
  gh_relay_scope_unref(scope);
  auth_fixture_clear(&plain);

  AuthFixture fixture;
  scope = auth_scope_new(&fixture, FAKE_SIGN_OK, GH_RELAY_AUTH_ACCOUNT, TRUE);
  gh_relay_scope_set_sub_transport(scope, &record_sub_transport);
  g_assert_null(gh_relay_scope_open_page(scope, OTHER_URL, nostr_filters_new(), on_page, &log,
                                         &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
  g_clear_error(&error);

  /* The live REQ authenticates the connection, once. */
  gh_relay_scope_auth_challenge(scope, AUTH_URL, "challenge-1");
  closed_auth_required(scope);
  iterate_until(&fixture.sent_auth->len, 1);
  g_autofree gchar *id = last_auth_id(&fixture, "challenge-1");
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_OK, id, TRUE, "");
  g_assert_cmpuint(fixture.resubscribes, ==, 1);
  g_autofree gchar *shared = signed_json_at("shared", 1700000000);
  g_autofree gchar *older = signed_json_at("older", 1699990000);
  gh_relay_scope_event(scope, AUTH_URL, shared);
  gh_relay_scope_eose(scope, AUTH_URL);
  g_assert_cmpuint(fixture.base.events, ==, 1);

  GhRelayPage *page = gh_relay_scope_open_page(scope, AUTH_URL, nostr_filters_new(), on_page,
                                               &log, &error);
  g_assert_no_error(error);
  g_assert_nonnull(page);
  guint first = last_sub(page_opens);
  gh_relay_scope_sub_event(scope, AUTH_URL, first, shared);     /* the live REQ had it too */
  gh_relay_scope_sub_event(scope, AUTH_URL, first, shared);     /* once per page */
  gh_relay_scope_sub_event(scope, AUTH_URL, first + 1, older);  /* no such page */
  gh_relay_scope_sub_eose(scope, AUTH_URL, first);
  g_assert_cmpuint(log.events, ==, 1);
  g_assert_true(log.last_authenticated);
  g_assert_cmpuint(log.eose, ==, 1);
  g_assert_cmpuint(fixture.base.events, ==, 1);
  g_assert_cmpuint(fixture.base.eose, ==, 1);
  /* Refused on the authenticated connection: reported, never a second AUTH. */
  gh_relay_scope_sub_closed(scope, AUTH_URL, first, "auth-required: members only");
  g_assert_cmpuint(log.closed, ==, 1);
  g_assert_cmpuint(fixture.base.closed_notices, ==, 0);
  drain_pending();
  g_assert_cmpuint(fixture.sent_auth->len, ==, 1);
  g_assert_cmpuint(fixture.signer.calls, ==, 1);
  gh_relay_page_close(page);
  g_assert_cmpuint(page_closes->len, ==, 1);

  /* A new connection: a page refused before AUTH is held for the one AUTH,
   * then that page alone is re-issued under its own sub. */
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_DISCONNECTED, NULL, FALSE, NULL);
  PageLog held = { 0 };
  page = gh_relay_scope_open_page(scope, AUTH_URL, nostr_filters_new(), on_page, &held, &error);
  g_assert_no_error(error);
  guint second = last_sub(page_opens);
  g_assert_cmpuint(second, >, first);
  gh_relay_scope_auth_challenge(scope, AUTH_URL, "challenge-2");
  gh_relay_scope_sub_closed(scope, AUTH_URL, second, "auth-required: members only");
  g_assert_cmpuint(held.closed, ==, 0);
  iterate_until(&fixture.sent_auth->len, 2);
  g_autofree gchar *id2 = last_auth_id(&fixture, "challenge-2");
  guint opens = page_opens->len;
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_OK, id2, TRUE, "");
  g_assert_cmpuint(page_opens->len, ==, opens + 1);
  g_assert_cmpuint(last_sub(page_opens), ==, second);
  g_assert_cmpuint(fixture.resubscribes, ==, 1);   /* the live REQ was not refused */
  g_assert_cmpuint(held.closed, ==, 0);
  gh_relay_scope_sub_eose(scope, AUTH_URL, second);
  g_assert_cmpuint(held.eose, ==, 1);

  /* The connection drops: the page is over and its late frames are dropped. */
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_DISCONNECTED, NULL, FALSE, NULL);
  g_assert_cmpuint(held.disconnected, ==, 1);
  gh_relay_scope_sub_event(scope, AUTH_URL, second, older);
  gh_relay_scope_sub_eose(scope, AUTH_URL, second);
  gh_relay_scope_sub_closed(scope, AUTH_URL, second, "error: late");
  g_assert_cmpuint(held.events, ==, 0);
  g_assert_cmpuint(held.eose, ==, 1);
  g_assert_cmpuint(held.closed, ==, 0);
  guint closes = page_closes->len;
  gh_relay_page_close(page);
  g_assert_cmpuint(page_closes->len, ==, closes);   /* no CLOSE on a gone connection */

  /* Cancelling the scope ends a page without a callback; the page keeps the
   * scope alive until it is closed. */
  PageLog last = { 0 };
  page = gh_relay_scope_open_page(scope, AUTH_URL, nostr_filters_new(), on_page, &last, &error);
  g_assert_no_error(error);
  gh_relay_scope_cancel(scope);
  gh_relay_scope_sub_event(scope, AUTH_URL, last_sub(page_opens), older);
  gh_relay_scope_unref(scope);
  gh_relay_page_close(page);
  g_assert_cmpuint(last.events + last.disconnected + last.closed + last.eose, ==, 0);
  auth_fixture_clear(&fixture);
  g_array_unref(page_opens);
  g_array_unref(page_closes);
}

static void
test_auth_generation_bound(void)
{
  FakeSigner fake = { .mode = FAKE_SIGN_OK };
  GhRelayScope *scope = gh_relay_scope_new_with_transport(7, nostr_filters_new(),
    &fake_transport, NULL, NULL, NULL);
  g_autoptr(GhRelayAuthSigner) stale = fake_signer_new(&fake, 6, NULL);
  g_autoptr(GError) error = NULL;
  g_assert_false(gh_relay_scope_set_account_signer(scope, stale, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  gh_relay_scope_unref(scope);

  AuthFixture fixture;
  auth_fixture_init(&fixture, FAKE_SIGN_OK);
  GCancellable *generation = g_cancellable_new();
  scope = gh_relay_scope_new_with_transport(7, nostr_filters_new(),
    &fake_transport, &fixture, on_auth_update, &fixture);
  gh_relay_scope_set_auth_transport(scope, &record_auth_transport);
  g_autoptr(GhRelayAuthSigner) signer = fake_signer_new(&fixture.signer, 7, generation);
  g_assert_true(gh_relay_scope_set_account_signer(scope, signer, NULL));
  g_assert_true(gh_relay_scope_add_url(scope, AUTH_URL, NULL));
  g_assert_true(gh_relay_scope_set_url_auth(scope, AUTH_URL, GH_RELAY_AUTH_ACCOUNT, NULL));
  gh_relay_scope_start(scope);
  g_cancellable_cancel(generation); /* the account switched */
  g_assert_true(gh_relay_auth_signer_is_revoked(signer));
  gh_relay_scope_auth_challenge(scope, AUTH_URL, "challenge");
  closed_auth_required(scope);
  g_assert_cmpuint(fixture.base.closed_notices, ==, 1);
  drain_pending();
  g_assert_cmpuint(fixture.signer.calls, ==, 0);
  gh_relay_scope_unref(scope);
  g_object_unref(generation);
  auth_fixture_clear(&fixture);
  fake_signer_clear(&fake);
}

/* ---- Backfill paging (nostrc-cpwf) ---- */

#define PAGED_URL "wss://paged.example"

static void
deliver_n(GhRelayScope *scope, guint n, gint64 newest, guint *serial)
{
  for (guint i = 0; i < n; i++) {
    g_autofree gchar *content = g_strdup_printf("event %u", (*serial)++);
    g_autofree gchar *json = signed_json_at(content, newest - i);
    gh_relay_scope_event(scope, PAGED_URL, json);
  }
}

/* The URL's EOSE waits for its older pages; a page that fails ends paging
 * with an incomplete EOSE; a disconnect cancels the page in flight and
 * reports no EOSE (the next REQ starts a new round); a short answer is
 * complete at once; a filter with its own limit is never paged. */
static void
test_paging_failure_and_disconnect(void)
{
  Fixture fixture = { .opened = g_ptr_array_new_with_free_func(g_free),
                      .closed = g_ptr_array_new_with_free_func(g_free),
                      .scopes = g_ptr_array_new() };
  NostrFilters *filters = nostr_filters_new();
  NostrFilter *open_filter = nostr_filter_new();
  const int kinds[] = { 1 };
  nostr_filter_set_kinds(open_filter, kinds, 1);
  nostr_filter_set_since_i64(open_filter, 1000);
  g_assert_true(nostr_filters_add(filters, open_filter));
  nostr_filter_free(open_filter);
  NostrFilter *newest_only = nostr_filter_new();
  const int other[] = { 7 };
  nostr_filter_set_kinds(newest_only, other, 1);
  nostr_filter_set_limit(newest_only, 5);
  g_assert_true(nostr_filters_add(filters, newest_only));
  nostr_filter_free(newest_only);
  GhRelayScope *scope = gh_relay_scope_new_with_transport(1, filters, &fake_transport, &fixture,
                                                          on_update, &fixture);
  gh_relay_scope_set_backfill_paging(scope, 100, 8);
  g_assert_cmpint(nostr_filter_get_limit(&filters->filters[0]), ==, 100);  /* the live REQ */
  g_assert_cmpint(nostr_filter_get_limit(&filters->filters[1]), ==, 5);    /* its own */
  g_assert_true(gh_relay_scope_add_url(scope, PAGED_URL, NULL));
  gh_relay_scope_start(scope);
  guint serial = 0;

  /* A full-looking answer: EOSE held back, one older page opened. */
  deliver_n(scope, GH_RELAY_PAGE_MIN_CAP, 5000, &serial);
  gh_relay_scope_eose(scope, PAGED_URL);
  g_assert_cmpuint(fixture.eose, ==, 0);
  drain_pending();
  g_assert_cmpuint(fixture.eose, ==, 0);
  g_assert_cmpuint(fixture.scopes->len, ==, 2);
  GhRelayScope *page = g_ptr_array_index(fixture.scopes, 1);
  deliver_n(page, 1, 4000, &serial);
  g_assert_cmpuint(fixture.events, ==, GH_RELAY_PAGE_MIN_CAP + 1);
  g_assert_true(fixture.last_backfill);
  gh_relay_scope_notice(page, PAGED_URL, GH_RELAY_NOTICE_CLOSED, NULL, FALSE, "error: gone");
  g_assert_cmpuint(fixture.closed_notices, ==, 0);   /* a page's, not the URL's */
  drain_pending();
  g_assert_cmpuint(fixture.eose, ==, 1);
  g_assert_true(fixture.last_incomplete);
  g_assert_cmpuint(fixture.closed->len, ==, 1);       /* the page's connection */

  /* Reconnect, short answer: complete at once, no page. */
  gh_relay_scope_notice(scope, PAGED_URL, GH_RELAY_NOTICE_DISCONNECTED, NULL, FALSE, NULL);
  deliver_n(scope, GH_RELAY_PAGE_MIN_CAP - 1, 6000, &serial);
  gh_relay_scope_eose(scope, PAGED_URL);
  drain_pending();
  g_assert_cmpuint(fixture.eose, ==, 2);
  g_assert_false(fixture.last_incomplete);
  g_assert_cmpuint(fixture.scopes->len, ==, 2);

  /* Reconnect, full answer, then the connection drops mid-paging. */
  gh_relay_scope_notice(scope, PAGED_URL, GH_RELAY_NOTICE_DISCONNECTED, NULL, FALSE, NULL);
  deliver_n(scope, GH_RELAY_PAGE_MIN_CAP, 7000, &serial);
  gh_relay_scope_eose(scope, PAGED_URL);
  drain_pending();
  g_assert_cmpuint(fixture.scopes->len, ==, 3);
  gh_relay_scope_notice(scope, PAGED_URL, GH_RELAY_NOTICE_DISCONNECTED, NULL, FALSE, NULL);
  g_assert_cmpuint(fixture.closed->len, ==, 2);       /* that page is cancelled */
  drain_pending();
  g_assert_cmpuint(fixture.eose, ==, 2);

  /* A filter with its own limit is never paged, however full. */
  for (guint i = 0; i < GH_RELAY_PAGE_MIN_CAP; i++) {
    NostrEvent *event = nostr_event_new();
    nostr_event_set_created_at(event, 8000 - i);
    nostr_event_set_kind(event, 7);
    g_autofree gchar *content = g_strdup_printf("reaction %u", i);
    nostr_event_set_content(event, content);
    g_assert_cmpint(nostr_event_sign(event,
      "0000000000000000000000000000000000000000000000000000000000000001"), ==, 0);
    char *json = nostr_event_serialize_compact(event);
    gh_relay_scope_event(scope, PAGED_URL, json);
    free(json);
    nostr_event_free(event);
  }
  gh_relay_scope_eose(scope, PAGED_URL);
  drain_pending();
  g_assert_cmpuint(fixture.eose, ==, 3);
  g_assert_cmpuint(fixture.scopes->len, ==, 3);

  gh_relay_scope_unref(scope);
  g_ptr_array_unref(fixture.scopes);
  fixture_clear(&fixture);
}

/* Review B2. An honest relay (probe P1): since 1000, it holds 5 events at
 * t=6000 and 25 at t=5000 and sends all of them. The step page {until 5000}
 * brings the same 25 again, fewer than the 30 of the live answer: complete,
 * not a stepped-over second. A relay capped at 25 holding 30 events in one
 * second returns 25 on every page: still stepped over, still incomplete. */
static void
deliver_at(GhRelayScope *scope, guint n, gint64 at, guint first)
{
  for (guint i = 0; i < n; i++) {
    g_autofree gchar *content = g_strdup_printf("event %u", first + i);
    g_autofree gchar *json = signed_json_at(content, at);
    gh_relay_scope_event(scope, PAGED_URL, json);
  }
}

static GhRelayScope *
paging_scope(Fixture *fixture)
{
  NostrFilters *filters = nostr_filters_new();
  NostrFilter *filter = nostr_filter_new();
  const int kinds[] = { 1 };
  nostr_filter_set_kinds(filter, kinds, 1);
  nostr_filter_set_since_i64(filter, 1000);
  g_assert_true(nostr_filters_add(filters, filter));
  nostr_filter_free(filter);
  GhRelayScope *scope = gh_relay_scope_new_with_transport(1, filters, &fake_transport, fixture,
                                                          on_update, fixture);
  gh_relay_scope_set_backfill_paging(scope, 500, 64);
  g_assert_true(gh_relay_scope_add_url(scope, PAGED_URL, NULL));
  gh_relay_scope_start(scope);
  return scope;
}

static void
test_paging_same_second(void)
{
  /* Honest: everything held, 25 of it in the window's oldest second. */
  Fixture honest = { .opened = g_ptr_array_new_with_free_func(g_free),
                     .closed = g_ptr_array_new_with_free_func(g_free),
                     .scopes = g_ptr_array_new() };
  GhRelayScope *scope = paging_scope(&honest);
  deliver_at(scope, 5, 6000, 0);
  deliver_at(scope, 25, 5000, 5);
  gh_relay_scope_eose(scope, PAGED_URL);
  drain_pending();
  g_assert_cmpuint(honest.scopes->len, ==, 2);
  GhRelayScope *page = g_ptr_array_index(honest.scopes, 1);
  deliver_at(page, 25, 5000, 5);                      /* {until 5000}: the same 25 */
  gh_relay_scope_eose(page, PAGED_URL);
  drain_pending();
  g_assert_cmpuint(honest.eose, ==, 1);
  g_assert_false(honest.last_incomplete);
  g_assert_cmpuint(honest.scopes->len, ==, 2);         /* no stepped-over page */
  g_assert_cmpuint(honest.events, ==, 30);
  gh_relay_scope_unref(scope);
  g_ptr_array_unref(honest.scopes);
  fixture_clear(&honest);

  /* Capped at 25 with 30 in one second: every page brings 25, the most any
   * answer brought, and gets no older: stepped over, incomplete. */
  Fixture capped = { .opened = g_ptr_array_new_with_free_func(g_free),
                     .closed = g_ptr_array_new_with_free_func(g_free),
                     .scopes = g_ptr_array_new() };
  scope = paging_scope(&capped);
  deliver_at(scope, 25, 5000, 0);
  gh_relay_scope_eose(scope, PAGED_URL);
  drain_pending();
  g_assert_cmpuint(capped.scopes->len, ==, 2);
  page = g_ptr_array_index(capped.scopes, 1);
  deliver_at(page, 25, 5000, 0);
  gh_relay_scope_eose(page, PAGED_URL);
  drain_pending();
  g_assert_cmpuint(capped.eose, ==, 0);                /* stepped: one more page */
  g_assert_cmpuint(capped.scopes->len, ==, 3);
  page = g_ptr_array_index(capped.scopes, 2);          /* {until 4999}: nothing */
  gh_relay_scope_eose(page, PAGED_URL);
  drain_pending();
  g_assert_cmpuint(capped.eose, ==, 1);
  g_assert_true(capped.last_incomplete);
  gh_relay_scope_unref(scope);
  g_ptr_array_unref(capped.scopes);
  fixture_clear(&capped);
}

/* Review B4, in the scope. A page answered with more than
 * GH_RELAY_PAGE_OVERRUN times its limit ignores the limit: it ends as a
 * failed page (incomplete), and what it sends afterwards is dropped. A
 * caller that ends a URL's backfill (gh_relay_scope_end_backfill()) cancels
 * the page in flight, gets no EOSE for the round, later events are live,
 * and the live REQ's own late EOSE is ignored. */
static void
test_paging_overrun_and_end(void)
{
  Fixture fixture = { .opened = g_ptr_array_new_with_free_func(g_free),
                      .closed = g_ptr_array_new_with_free_func(g_free),
                      .scopes = g_ptr_array_new() };
  NostrFilters *filters = nostr_filters_new();
  NostrFilter *filter = nostr_filter_new();
  const int kinds[] = { 1 };
  nostr_filter_set_kinds(filter, kinds, 1);
  nostr_filter_set_since_i64(filter, 1000);
  g_assert_true(nostr_filters_add(filters, filter));
  nostr_filter_free(filter);
  GhRelayScope *scope = gh_relay_scope_new_with_transport(1, filters, &fake_transport, &fixture,
                                                          on_update, &fixture);
  gh_relay_scope_set_backfill_paging(scope, 10, 8);
  g_assert_true(gh_relay_scope_add_url(scope, PAGED_URL, NULL));
  gh_relay_scope_start(scope);
  guint serial = 0;
  deliver_n(scope, 10, 9000, &serial);
  gh_relay_scope_eose(scope, PAGED_URL);
  drain_pending();
  g_assert_cmpuint(fixture.scopes->len, ==, 2);
  GhRelayScope *page = g_ptr_array_index(fixture.scopes, 1);
  deliver_n(page, GH_RELAY_PAGE_OVERRUN * 10 + 5, 8000, &serial);
  g_assert_cmpuint(fixture.events, ==, 10 + GH_RELAY_PAGE_OVERRUN * 10);
  drain_pending();
  g_assert_cmpuint(fixture.eose, ==, 1);
  g_assert_true(fixture.last_incomplete);

  /* A new round (reconnect); the caller ends it while a page is in flight. */
  gh_relay_scope_notice(scope, PAGED_URL, GH_RELAY_NOTICE_DISCONNECTED, NULL, FALSE, NULL);
  deliver_n(scope, 10, 7000, &serial);
  gh_relay_scope_eose(scope, PAGED_URL);
  drain_pending();
  g_assert_cmpuint(fixture.scopes->len, ==, 3);
  guint closed = fixture.closed->len;
  gh_relay_scope_end_backfill(scope, PAGED_URL);
  g_assert_cmpuint(fixture.closed->len, ==, closed + 1);   /* the page is cancelled */
  deliver_n(scope, 1, 9500, &serial);
  g_assert_false(fixture.last_backfill);                  /* live from now on */
  gh_relay_scope_eose(scope, PAGED_URL);                  /* late: ignored */
  drain_pending();
  g_assert_cmpuint(fixture.eose, ==, 1);
  g_assert_cmpuint(fixture.scopes->len, ==, 3);

  gh_relay_scope_unref(scope);
  g_ptr_array_unref(fixture.scopes);
  fixture_clear(&fixture);
}

/* Final review N2 (probe P3): a relay capped at 20 holds 60 stored events
 * (3001-3060) and sends one live event (9000) before its EOSE, as khatru
 * does, so the live answer has 21. The first page {until 3041} brings the
 * cap's 20: fewer than 21, but it got older, so it may be cut and paging
 * goes on. If the next page fails, the answer is incomplete (40 of 61
 * delivered); if the relay answers, all 61 arrive and it is complete. */
static void
deliver_range(GhRelayScope *scope, gint64 from, gint64 to)
{
  for (gint64 t = to; t >= from; t--) {    /* newest first, as relays send */
    g_autofree gchar *content = g_strdup_printf("stored %" G_GINT64_FORMAT, t);
    g_autofree gchar *json = signed_json_at(content, t);
    gh_relay_scope_event(scope, PAGED_URL, json);
  }
}

static void
run_live_before_eose(gboolean last_page_fails)
{
  Fixture fixture = { .opened = g_ptr_array_new_with_free_func(g_free),
                      .closed = g_ptr_array_new_with_free_func(g_free),
                      .scopes = g_ptr_array_new() };
  GhRelayScope *scope = paging_scope(&fixture);
  deliver_range(scope, 3041, 3060);                 /* the cap's newest 20 */
  g_autofree gchar *live = signed_json_at("live", 9000);
  gh_relay_scope_event(scope, PAGED_URL, live);     /* before EOSE: 21 */
  gh_relay_scope_eose(scope, PAGED_URL);
  drain_pending();
  g_assert_cmpuint(fixture.scopes->len, ==, 2);
  deliver_range(g_ptr_array_index(fixture.scopes, 1), 3022, 3041);   /* {until 3041}: 20 */
  gh_relay_scope_eose(g_ptr_array_index(fixture.scopes, 1), PAGED_URL);
  drain_pending();
  g_assert_cmpuint(fixture.events, ==, 40);
  g_assert_cmpuint(fixture.eose, ==, 0);            /* not "complete" at 40 of 61 */
  g_assert_cmpuint(fixture.scopes->len, ==, 3);     /* it pages on */
  GhRelayScope *page = g_ptr_array_index(fixture.scopes, 2);
  if (last_page_fails) {
    gh_relay_scope_notice(page, PAGED_URL, GH_RELAY_NOTICE_CLOSED, NULL, FALSE,
                          "error: shutting down");
    drain_pending();
    g_assert_cmpuint(fixture.eose, ==, 1);
    g_assert_true(fixture.last_incomplete);
    g_assert_cmpuint(fixture.events, ==, 40);
  } else {
    deliver_range(page, 3003, 3022);                /* {until 3022}: 20 */
    gh_relay_scope_eose(page, PAGED_URL);
    drain_pending();
    g_assert_cmpuint(fixture.scopes->len, ==, 4);
    page = g_ptr_array_index(fixture.scopes, 3);
    deliver_range(page, 3001, 3003);                /* {until 3003}: 3, short */
    gh_relay_scope_eose(page, PAGED_URL);
    drain_pending();
    g_assert_cmpuint(fixture.eose, ==, 1);
    g_assert_false(fixture.last_incomplete);
    g_assert_cmpuint(fixture.events, ==, 61);
  }
  gh_relay_scope_unref(scope);
  g_ptr_array_unref(fixture.scopes);
  fixture_clear(&fixture);
}

static void
test_paging_live_before_eose(void)
{
  run_live_before_eose(TRUE);
  run_live_before_eose(FALSE);
}

/* ---- Overflow (nostrc-5rfp) ---- */

#define OVERFLOW_DETAIL GH_RELAY_CLOSED_OVERFLOW_PREFIX " too many events waiting to be read"

/* A REQ ended by its backlog ceiling is reported as CLOSED at once (the
 * caller surfaces it; no EOSE for that REQ), then re-issued once per
 * connection from an idle. A second overflow on the same connection, a relay's
 * own CLOSED, a cancelled scope and a scope that cannot resubscribe are only
 * reported; a new connection may retry again. */
static void
test_overflow_reported_then_retried_once(void)
{
  AuthFixture fixture;
  GhRelayScope *scope = auth_scope_new(&fixture, FAKE_SIGN_OK, GH_RELAY_AUTH_NONE, TRUE);
  g_autofree gchar *json = signed_json("before the overflow");
  gh_relay_scope_event(scope, AUTH_URL, json);
  g_assert_true(gh_relay_closed_is_overflow(OVERFLOW_DETAIL));
  g_assert_false(gh_relay_closed_is_overflow("error: shutting down"));
  g_assert_false(gh_relay_closed_is_overflow(NULL));

  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_CLOSED, NULL, FALSE, OVERFLOW_DETAIL);
  g_assert_cmpuint(fixture.base.closed_notices, ==, 1);
  g_assert_cmpstr(fixture.base.last_detail, ==, OVERFLOW_DETAIL);
  g_assert_cmpuint(fixture.resubscribes, ==, 0);   /* never inside the callback */
  drain_pending();
  g_assert_cmpuint(fixture.resubscribes, ==, 1);
  gh_relay_scope_eose(scope, AUTH_URL);            /* the re-issued REQ's boundary */
  g_assert_cmpuint(fixture.base.eose, ==, 1);

  /* Again on the same connection: reported only. */
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_CLOSED, NULL, FALSE, OVERFLOW_DETAIL);
  drain_pending();
  g_assert_cmpuint(fixture.base.closed_notices, ==, 2);
  g_assert_cmpuint(fixture.resubscribes, ==, 1);
  /* A relay's CLOSED never triggers it. */
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_DISCONNECTED, NULL, FALSE, NULL);
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_CLOSED, NULL, FALSE,
                        "error: shutting down");
  drain_pending();
  g_assert_cmpuint(fixture.resubscribes, ==, 1);
  /* The next connection may retry once. */
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_CLOSED, NULL, FALSE, OVERFLOW_DETAIL);
  drain_pending();
  g_assert_cmpuint(fixture.resubscribes, ==, 2);

  /* A cancel drops a retry not yet run. */
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_DISCONNECTED, NULL, FALSE, NULL);
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_CLOSED, NULL, FALSE, OVERFLOW_DETAIL);
  gh_relay_scope_cancel(scope);
  drain_pending();
  g_assert_cmpuint(fixture.resubscribes, ==, 2);
  gh_relay_scope_unref(scope);
  auth_fixture_clear(&fixture);

  /* Without a transport that can resubscribe it is reported only. */
  scope = auth_scope_new(&fixture, FAKE_SIGN_OK, GH_RELAY_AUTH_NONE, FALSE);
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_CLOSED, NULL, FALSE, OVERFLOW_DETAIL);
  drain_pending();
  g_assert_cmpuint(fixture.base.closed_notices, ==, 1);
  g_assert_cmpuint(fixture.resubscribes, ==, 0);
  /* A pending retry is dropped when the scope goes away. */
  gh_relay_scope_unref(scope);
  auth_fixture_clear(&fixture);
  scope = auth_scope_new(&fixture, FAKE_SIGN_OK, GH_RELAY_AUTH_NONE, TRUE);
  gh_relay_scope_notice(scope, AUTH_URL, GH_RELAY_NOTICE_CLOSED, NULL, FALSE, OVERFLOW_DETAIL);
  gh_relay_scope_unref(scope);
  drain_pending();
  g_assert_cmpuint(fixture.resubscribes, ==, 0);
  auth_fixture_clear(&fixture);
}

int
main(int argc, char **argv)
{
  g_test_init(&argc, &argv, NULL);
  g_test_add_func("/groundhog/relay/destinations", test_destinations_late_add_and_generation);
  g_test_add_func("/groundhog/relay/url-bound", test_url_bound);
  g_test_add_func("/groundhog/relay/auth/retries-req-once", test_auth_retries_req_once);
  g_test_add_func("/groundhog/relay/auth/challenge-after-closed", test_auth_challenge_after_closed);
  g_test_add_func("/groundhog/relay/auth/failures-report-closed", test_auth_failures_report_closed);
  g_test_add_func("/groundhog/relay/auth/first-refusal-per-connection", test_first_auth_refusal_per_connection);
  g_test_add_func("/groundhog/relay/auth/off-is-unchanged", test_auth_off_is_unchanged);
  g_test_add_func("/groundhog/relay/auth/identity-per-url", test_auth_identity_per_url);
  g_test_add_func("/groundhog/relay/auth/ephemeral-fresh-per-connection", test_auth_ephemeral_fresh_per_connection);
  g_test_add_func("/groundhog/relay/auth/dropped-while-signing", test_auth_dropped_while_signing);
  g_test_add_func("/groundhog/relay/auth/rechallenge-while-signing",
                  test_auth_rechallenge_while_signing);
  g_test_add_func("/groundhog/relay/auth/generation-bound", test_auth_generation_bound);
  g_test_add_func("/groundhog/relay/page/on-live-connection", test_page_on_live_connection);
  g_test_add_func("/groundhog/relay/paging/failure-and-disconnect",
                  test_paging_failure_and_disconnect);
  g_test_add_func("/groundhog/relay/paging/same-second", test_paging_same_second);
  g_test_add_func("/groundhog/relay/paging/overrun-and-end", test_paging_overrun_and_end);
  g_test_add_func("/groundhog/relay/paging/live-before-eose", test_paging_live_before_eose);
  g_test_add_func("/groundhog/relay/overflow/reported-then-retried-once",
                  test_overflow_reported_then_retried_once);
  return g_test_run();
}
