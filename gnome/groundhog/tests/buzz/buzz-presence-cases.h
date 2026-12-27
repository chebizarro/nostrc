/* Included by the Buzz service driver, after its fixture definitions. */
#include "gh-store-buzz.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC(NostrEvent, nostr_event_free)

static NostrEvent *
buzz_pulse(BuzzFixture *f, gint kind, const gchar *content, NostrTags *tags,
           const gchar *secret, gint age)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, kind);
  nostr_event_set_content(event, content);
  nostr_event_set_tags(event, tags);
  nostr_event_set_created_at(event, gh_clock_get_unix(f->core.clock) - age);
  g_assert_cmpint(nostr_event_sign(event, secret), ==, 0);
  return event;
}

static GhBuzzWorkspace *
buzz_presence_join(BuzzFixture *f)
{
  f->relay.buzz_member = TRUE;
  Nip29TestGroup *channel = nip29_add_group(&f->relay, BUZZ_CHAN, "Presence and typing");
  nip29_set_member(&f->relay, channel, hex_alice, NULL);
  nip29_set_member(&f->relay, channel, hex_bob, NULL);
  NostrTags *tags = nostr_tags_new(3, nostr_tag_new("-", NULL),
    nostr_tag_new("member", hex_alice, "member", NULL),
    nostr_tag_new("member", hex_bob, "member", NULL));
  nip29_store(&f->relay, nip29_relay_sign(&f->relay, GH_BUZZ_KIND_ROSTER, tags, ""));
  GhBuzzWorkspace *workspace = buzz_add(f);
  buzz_wait_state(workspace, GH_BUZZ_READY);
  BuzzCountWait roster = {gh_buzz_workspace_get_roster(workspace), 2};
  gh_test_spin_until(buzz_count_is, &roster);
  return workspace;
}

static gboolean
buzz_subscribed(BuzzFixture *f, gboolean typing_required)
{
  gboolean presence = FALSE, typing = FALSE;
  for (guint i = 0; i < f->relay.subs->len; i++) {
    Nip29Sub *sub = f->relay.subs->pdata[i];
    if (sub->filters->count != 1)
      continue;
    NostrFilter *filter = &sub->filters->filters[0];
    if (!nostr_filter_get_limit_zero(filter))
      continue;
    g_autoptr(NostrEvent) a = nostr_event_new();
    nostr_event_set_kind(a, GH_BUZZ_KIND_PRESENCE);
    presence |= nostr_filter_matches(filter, a);
    nostr_event_set_kind(a, GH_BUZZ_KIND_TYPING);
    g_assert_false(nostr_filter_matches(filter, a)); /* no channel tag */
    nostr_event_set_tags(a, nostr_tags_new(1, nostr_tag_new("h", BUZZ_CHAN, NULL)));
    typing |= nostr_filter_matches(filter, a);
  }
  return presence && (!typing_required || typing);
}

static gboolean
buzz_ephemeral_subscribed(gpointer data)
{
  return buzz_subscribed(data, TRUE);
}

static G_GNUC_UNUSED gboolean
buzz_presence_subscribed(BuzzFixture *fixture)
{
  return buzz_subscribed(fixture, FALSE);
}

typedef struct { GhBuzzWorkspace *workspace; GhBuzzMemberPresence status; guint typing; } PulseWait;
static gboolean
buzz_pulses_are(gpointer data)
{
  PulseWait *wait = data;
  return gh_buzz_workspace_member_presence(wait->workspace, hex_bob) == wait->status &&
         gh_buzz_workspace_typing_count(wait->workspace, NULL) == wait->typing;
}

static gboolean
buzz_snapshot_available(gpointer data)
{
  return gh_buzz_workspace_presence_available(data);
}

static void
buzz_presence_changed(GhBuzzWorkspace *workspace, guint *counter)
{
  (void)workspace;
  (*counter)++;
}

static void
buzz_presence_live(BuzzFixture *f, const gchar *status, gint age)
{
  g_autoptr(NostrEvent) event = buzz_pulse(f, GH_BUZZ_KIND_PRESENCE, status, NULL, gh_test_secret[KEY_BOB], age);
  nip29_broadcast(&f->relay, event);
}

static void
buzz_typing_live(BuzzFixture *f, const gchar *channel, gint age)
{
  g_autoptr(NostrEvent) event = buzz_pulse(f, GH_BUZZ_KIND_TYPING, "",
    nostr_tags_new(1, nostr_tag_new("h", channel, NULL)), gh_test_secret[KEY_BOB], age);
  nip29_broadcast(&f->relay, event);
}

static void
buzz_test_ephemeral_sharing(void)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  g_autoptr(GhBuzzWorkspace) workspace = buzz_presence_join(&f);
  gh_buzz_workspace_select_ephemeral(workspace, TRUE, TRUE, BUZZ_CHAN, TRUE);
  gh_test_spin_until(buzz_ephemeral_subscribed, &f);
  buzz_presence_live(&f, "online", 0);
  buzz_typing_live(&f, BUZZ_CHAN, 0);
  PulseWait ready = {workspace, GH_BUZZ_MEMBER_ACTIVE, 1};
  gh_test_spin_until(buzz_pulses_are, &ready); /* both authenticated EOSEs processed */
  gh_test_spin_until(buzz_snapshot_available, workspace);
  gh_buzz_workspace_user_activity(workspace);
  gh_clock_fake_advance(f.core.clock, 180 * G_USEC_PER_SEC);
  gh_buzz_workspace_user_activity(workspace);
  drain();
  g_assert_cmpuint(f.relay.buzz_presence_writes, ==, 0);
  g_assert_cmpuint(f.relay.buzz_typing_writes, ==, 0);
  g_assert_cmpuint(f.relay.buzz_presence_queries, ==, 1);

  /* The exact same real send paths reach the relay with explicit opt-in. */
  g_assert_true(gh_buzz_workspace_set_sharing(workspace, TRUE, TRUE, NULL));
  wait_count(&f.relay.buzz_presence_writes, 1);
  gh_buzz_workspace_user_activity(workspace);
  wait_count(&f.relay.buzz_typing_writes, 1);
  g_autoptr(NostrEvent) typing = nip29_last_received(&f.relay, GH_BUZZ_KIND_TYPING);
  g_assert_nonnull(typing);
  g_assert_cmpstr(nip29_tag_value(typing, "h"), ==, BUZZ_CHAN);
  g_assert_cmpstr(nostr_event_get_content(typing), ==, "");
  gh_buzz_workspace_user_activity(workspace);
  gh_clock_fake_advance(f.core.clock, 3 * G_USEC_PER_SEC);
  f.relay.buzz_refuse_typing = TRUE;
  const gchar *thread_root = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
  const gchar *thread_parent = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
  gh_buzz_workspace_thread_activity(workspace, BUZZ_DM, thread_root, thread_parent, NULL);
  gh_buzz_workspace_thread_activity(workspace, BUZZ_CHAN, thread_root, thread_parent, NULL);
  wait_count(&f.relay.buzz_typing_writes, 2);
  g_autoptr(NostrEvent) thread_typing = nip29_last_received(&f.relay, GH_BUZZ_KIND_TYPING);
  g_assert_cmpstr(nip29_tag_value(thread_typing, "h"), ==, BUZZ_CHAN);
  g_assert_cmpstr(nip29_tag_value(thread_typing, "e"), ==, thread_root);
  NostrTags *thread_tags = nostr_event_get_tags(thread_typing);
  g_assert_cmpuint(nostr_tags_size(thread_tags), ==, 3);
  NostrTag *parent = nostr_tags_get(thread_tags, 2);
  g_assert_cmpstr(nostr_tag_get(parent, 1), ==, thread_parent);
  g_assert_cmpstr(nostr_tag_get(parent, 3), ==, "reply");
  gh_clock_fake_advance(f.core.clock, 87 * G_USEC_PER_SEC);
  wait_count(&f.relay.buzz_presence_writes, 2);
  g_assert_cmpuint(f.relay.buzz_typing_writes, ==, 2);

  f.core.mock.hold = TRUE;
  g_autoptr(GCancellable) thread_scope = g_cancellable_new();
  gh_buzz_workspace_thread_activity(workspace, BUZZ_CHAN, thread_root, thread_parent, thread_scope);
  HeldWait held = {&f.core.mock, 1};
  gh_test_spin_until(signer_held, &held);
  g_cancellable_cancel(thread_scope);
  gh_test_signer_release_all(&f.core.mock);
  drain();
  g_assert_cmpuint(f.relay.buzz_typing_writes, ==, 2);

  gh_clock_fake_advance(f.core.clock, 3 * G_USEC_PER_SEC);
  gh_buzz_workspace_user_activity(workspace);
  gh_test_spin_until(signer_held, &held);
  g_assert_true(gh_buzz_workspace_set_sharing(workspace, FALSE, FALSE, NULL));
  f.core.mock.hold = FALSE;
  gh_test_signer_release_all(&f.core.mock);
  gh_buzz_workspace_user_activity(workspace);
  gh_clock_fake_advance(f.core.clock, 180 * G_USEC_PER_SEC);
  drain();
  g_assert_cmpuint(f.relay.buzz_presence_writes, ==, 2);
  g_assert_cmpuint(f.relay.buzz_typing_writes, ==, 2);
  g_assert_cmpuint(f.relay.buzz_presence_queries, ==, 1);

  g_assert_true(gh_buzz_workspace_set_sharing(workspace, TRUE, FALSE, NULL));
  wait_count(&f.relay.buzz_presence_writes, 3);
  gh_buzz_workspace_select_ephemeral(workspace, FALSE, FALSE, NULL, FALSE);
  wait_count(&f.relay.buzz_presence_writes, 4);
  g_autoptr(NostrEvent) offline = nip29_last_received(&f.relay, GH_BUZZ_KIND_PRESENCE);
  g_assert_cmpstr(nostr_event_get_content(offline), ==, "offline");
  buzz_down(&f);
}

static void
buzz_test_ephemeral_receive(void)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  g_autoptr(GhBuzzWorkspace) workspace = buzz_presence_join(&f);
  g_autoptr(NostrEvent) snapshot = buzz_pulse(&f, GH_BUZZ_KIND_PRESENCE, "away",
    nostr_tags_new(1, nostr_tag_new("p", hex_bob, NULL)), f.relay.sk, 0);
  g_autofree gchar *wire = nip29_event_json(snapshot);
  g_autofree gchar *response = g_strdup_printf("[%s]", wire);
  f.relay.buzz_presence_json = response;
  gh_buzz_workspace_select_ephemeral(workspace, TRUE, FALSE, BUZZ_CHAN, TRUE);
  gh_test_spin_until(buzz_snapshot_available, workspace);
  g_assert_cmpint(gh_buzz_workspace_member_presence(workspace, hex_bob), ==, GH_BUZZ_MEMBER_AWAY);
  gh_buzz_workspace_select_ephemeral(workspace, FALSE, FALSE, NULL, FALSE);

  f.relay.buzz_hold_presence = TRUE;
  gh_buzz_workspace_select_ephemeral(workspace, TRUE, FALSE, BUZZ_CHAN, TRUE);
  wait_count(&f.relay.buzz_presence_queries, 2);
  gh_test_spin_until(buzz_ephemeral_subscribed, &f);
  /* Older channel/typing events do not extend the indicator. The output
   * changes at event time + 6 seconds, driven by the store's fake clock. */
  buzz_typing_live(&f, BUZZ_DM, 0);
  buzz_typing_live(&f, BUZZ_CHAN, 6);
  buzz_typing_live(&f, BUZZ_CHAN, 4);
  buzz_presence_live(&f, "<b>working</b>", 0);
  PulseWait active = {workspace, GH_BUZZ_MEMBER_ACTIVE, 1};
  gh_test_spin_until(buzz_pulses_are, &active);
  soup_server_message_unpause(f.relay.buzz_pending_presence);
  g_clear_object(&f.relay.buzz_pending_presence);
  f.relay.buzz_hold_presence = FALSE;
  gh_test_spin_until(buzz_snapshot_available, workspace);
  g_assert_true(buzz_pulses_are(&active));
  gh_clock_fake_advance(f.core.clock, G_USEC_PER_SEC);
  g_assert_cmpuint(gh_buzz_workspace_typing_count(workspace, NULL), ==, 1);
  gh_clock_fake_advance(f.core.clock, G_USEC_PER_SEC);
  g_assert_cmpuint(gh_buzz_workspace_typing_count(workspace, NULL), ==, 0);
  buzz_presence_live(&f, "{\"status\":\"offline\"}", 0);
  PulseWait offline = {workspace, GH_BUZZ_MEMBER_OFFLINE, 0};
  gh_test_spin_until(buzz_pulses_are, &offline);
  gh_clock_fake_advance(f.core.clock, 180 * G_USEC_PER_SEC);
  g_assert_cmpint(gh_buzz_workspace_member_presence(workspace, hex_bob), ==, GH_BUZZ_MEMBER_UNKNOWN);

  gh_buzz_workspace_select_ephemeral(workspace, FALSE, FALSE, NULL, FALSE);
  f.relay.buzz_presence_status = 503;
  f.relay.buzz_hold_presence = TRUE;
  gh_buzz_workspace_select_ephemeral(workspace, TRUE, FALSE, BUZZ_CHAN, TRUE);
  wait_count(&f.relay.buzz_presence_queries, 3);
  gh_test_spin_until(buzz_ephemeral_subscribed, &f);
  guint completed = 0;
  gulong handler = g_signal_connect(workspace, "ephemeral-changed", G_CALLBACK(buzz_presence_changed), &completed);
  soup_server_message_unpause(f.relay.buzz_pending_presence);
  g_clear_object(&f.relay.buzz_pending_presence);
  wait_count(&completed, 1);
  g_signal_handler_disconnect(workspace, handler);
  g_assert_false(gh_buzz_workspace_presence_available(workspace));
  g_assert_cmpint(gh_buzz_workspace_member_presence(workspace, hex_bob), ==, GH_BUZZ_MEMBER_UNKNOWN);
  gh_buzz_workspace_select_ephemeral(workspace, FALSE, FALSE, NULL, FALSE);
  f.relay.buzz_presence_status = 200;
  f.relay.buzz_hold_presence = TRUE;
  gh_buzz_workspace_select_ephemeral(workspace, TRUE, FALSE, BUZZ_CHAN, TRUE);
  wait_count(&f.relay.buzz_presence_queries, 4);
  g_assert_nonnull(f.relay.buzz_pending_presence);
  g_assert_true(gh_account_controller_select(f.core.accounts, npub_bob, NULL));
  buzz_wait_state(workspace, GH_BUZZ_OFFLINE);
  soup_server_message_unpause(f.relay.buzz_pending_presence);
  g_clear_object(&f.relay.buzz_pending_presence);
  drain();
  g_assert_false(gh_buzz_workspace_presence_available(workspace));
  g_assert_cmpint(gh_buzz_workspace_member_presence(workspace, hex_bob), ==, GH_BUZZ_MEMBER_UNKNOWN);
  buzz_down(&f);
}

static void
buzz_test_ephemeral_defaults(void)
{
  BuzzFixture f = {0};
  buzz_up(&f);
  gboolean presence, typing;
  g_assert_false(g_settings_get_boolean(f.core.settings, "buzz-share-presence-default"));
  g_assert_false(g_settings_get_boolean(f.core.settings, "buzz-share-typing-default"));
  g_settings_set_boolean(f.core.settings, "buzz-share-presence-default", TRUE);
  g_settings_set_boolean(f.core.settings, "buzz-share-typing-default", TRUE);
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  gh_buzz_workspace_get_sharing(workspace, &presence, &typing);
  g_assert_true(presence);
  g_assert_true(typing);
  g_settings_reset(f.core.settings, "buzz-share-presence-default");
  g_settings_reset(f.core.settings, "buzz-share-typing-default");
  g_autoptr(GhBuzzWorkspace) existing = buzz_add(&f);
  g_assert_true(existing == workspace);
  gh_buzz_workspace_get_sharing(existing, &presence, &typing);
  g_assert_true(presence);
  g_assert_true(typing);
  g_assert_true(gh_buzz_workspace_set_sharing(workspace, FALSE, TRUE, NULL));
  g_autoptr(GPtrArray) rows = gh_store_buzz_list_workspaces(f.core.store, NULL);
  g_assert_cmpuint(rows->len, ==, 1);
  GhStoreBuzzWorkspace *row = rows->pdata[0];
  g_assert_false(row->share_presence);
  g_assert_true(row->share_typing);
  Nip29Relay second = {0};
  buzz_relay_init(&second);
  g_autoptr(GhBuzzWorkspace) newer = gh_buzz_service_add_workspace(f.service, second.url, NULL);
  g_assert_nonnull(newer);
  gh_buzz_workspace_get_sharing(newer, &presence, &typing);
  g_assert_false(presence);
  g_assert_false(typing);
  buzz_down(&f);
  nip29_relay_clear(&second);
}
