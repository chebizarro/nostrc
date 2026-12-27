/* Private notifications (privacy charter §5.1, §5.2, §8.2 G16; tests NO-1…NO-8
 * of §9.2, and the NO-11 locked-store notice): GhNotifier over a real
 * conversation model, sending through GLib's GTK notification backend to the
 * fake org.gtk.Notifications server (H4) on the shared private bus
 * (tests/common/nostrc-test-bus.h), on a fake GhClock (H6). NO-7 uses a real
 * SQLCipher store for the mute. Nothing sleeps: time moves only with the fake
 * clock, and every D-Bus wait is a round trip with a failure deadline.
 *
 * --gui: the window glue (a notification opens its conversation; a stale one
 * shows the list and a toast), with no private bus; exits 77 without a
 * display. */
#include "gh-conversation-list.h"
#include "gh-conversation-private.h"
#include "gh-notifier.h"
#include "gh-store-conversations.h"
#include "fake-gtk-notifications.h"
#include "nostrc-test-bus.h"
#include "nostrc-test-gdk-frame.h"
#ifdef GH_TEST_NOTIFY_DAEMON
#include "gn-notify-owner.h"
#include "../relay/wire-relay.h"
#endif

#include "nostr-event.h"
#include "nostr-keys.h"
#include "nostr-tag.h"
#include "nostr-utils.h"
#include "nostr/nip19/nip19.h"
#include <nostr-gtk-1.0/gn-nostr-reference.h>
#include "../ui/gh-test-active.h"
#if GH_NOTIFIER_CALLS
#include "fake-call-media.h"
#include "gh-call-service.h"
#include "gh-test-signer.h"
#include <nostr-kinds.h>
#endif

#include <adwaita.h>
#include <stdlib.h>
#include <string.h>

#define T0 ((gint64)1790000000)
#define APP_SCHEMA "org.nostr.Groundhog"
#define CANARY "GROUNDHOG-CANARY-notifier"

void groundhog_register_resource(void);

static gchar *ACCOUNT_A, *ACCOUNT_B, *PEER[5];
static NostrcTestBus *bus;
static FakeGtkNotifications *fake;
static guint app_serial;
static guint wrap_serial;

static gchar *
hex_of(const gchar *seed)
{
  return g_compute_checksum_for_string(G_CHECKSUM_SHA256, seed, -1);
}

static gchar *
npub_of(const gchar *hex, gboolean short_form)
{
  guint8 bytes[32];
  char *npub = NULL;
  g_assert_true(nostr_hex2bin(bytes, hex, sizeof bytes));
  g_assert_cmpint(nostr_nip19_encode_npub(bytes, &npub), ==, 0);
  gsize length = strlen(npub);
  gchar *out = short_form ? g_strdup_printf("%.10s…%s", npub, npub + length - 4) : g_strdup(npub);
  free(npub);
  return out;
}

/* ---- rumors ------------------------------------------------------------------------- */

typedef struct {
  const gchar *author;
  const gchar *to[4];
  gint64 created_at;
  const gchar *content;
  const gchar *subject;
  gint64 expiration;
} Rumor;

static GhMessage *
message_new(const gchar *account, const Rumor *r)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, 14);
  nostr_event_set_pubkey(event, r->author);
  nostr_event_set_created_at(event, r->created_at);
  nostr_event_set_content(event, r->content ? r->content : "text");
  NostrTags *tags = nostr_tags_new(0);
  for (guint i = 0; r->to[i]; i++)
    nostr_tags_append(tags, nostr_tag_new("p", r->to[i], NULL));
  if (r->subject)
    nostr_tags_append(tags, nostr_tag_new("subject", r->subject, NULL));
  if (r->expiration) {
    g_autofree gchar *value = g_strdup_printf("%" G_GINT64_FORMAT, r->expiration);
    nostr_tags_append(tags, nostr_tag_new("expiration", value, NULL));
  }
  nostr_event_set_tags(event, tags);
  event->id = nostr_event_get_id(event);
  char *json = nostr_event_serialize_compact(event);
  nostr_event_free(event);
  g_autoptr(GError) error = NULL;
  GhMessage *message = gh_message_new_from_rumor(account, json, &error);
  free(json);
  g_assert_no_error(error);
  return message;
}

/* ---- the fixture ---------------------------------------------------------------------- */

typedef struct {
  GApplication *app;
  GSettings *settings;
  GhClock *clock;
  GhConversationStore *model;
  GhNotifier *notifier;
  GHashTable *mutes;                 /* room id -> muted_until; -1 = blocked */
  GhStoreConversations *conversations; /* NO-7: the real store's delegate */
  guint activations;
  GPtrArray *opened;                 /* GhConversation */
  GPtrArray *stale;                  /* npub, or "" when unknown */
  GArray *sounds;                    /* gint64 monotonic */
  gint64 last_seen;                  /* the last-seen marker offered (N1); 0 none */
  guint last_seen_asked;
  gboolean coordinate_delivery;
  gboolean dnd;                      /* the desktop's Do Not Disturb */
  GArray *ringer;                    /* gboolean: each "ringer" emission */
} Fixture;

static gint64
last_seen(gpointer data, const gchar *account)
{
  Fixture *f = data;
  if (g_strcmp0(account, ACCOUNT_A) != 0)
    return 0; /* another account's marker is its own */
  f->last_seen_asked++;
  return f->last_seen;
}

static gboolean
room_state(gpointer data, const gchar *room_id, GhNotifierRoomState *state)
{
  Fixture *f = data;
  if (f->conversations) {
    GhStoreNotifyState stored = { 0 };
    if (!gh_store_conversations_get_notify_state(f->conversations, room_id, &stored, NULL))
      return FALSE;
    state->muted_until = stored.muted_until;
    state->blocked = stored.blocked;
    return TRUE;
  }
  gint64 *value = g_hash_table_lookup(f->mutes, room_id);
  state->blocked = value && *value == -1;
  state->muted_until = value && *value > 0 ? *value : 0;
  return TRUE;
}

static void
set_mute(Fixture *f, const gchar *room_id, gint64 value)
{
  gint64 *copy = g_new(gint64, 1);
  *copy = value;
  g_hash_table_replace(f->mutes, g_strdup(room_id), copy);
}

static void
on_activate(GApplication *app, Fixture *f)
{
  (void)app;
  f->activations++;
}

static void
on_open(GhNotifier *notifier, GhConversation *conversation, Fixture *f)
{
  (void)notifier;
  g_ptr_array_add(f->opened, g_object_ref(conversation));
}

static void
on_stale(GhNotifier *notifier, const gchar *npub, Fixture *f)
{
  (void)notifier;
  g_ptr_array_add(f->stale, g_strdup(npub ? npub : ""));
}

static void
on_sound(GhNotifier *notifier, Fixture *f)
{
  (void)notifier;
  gint64 now = gh_clock_get_monotonic_time(f->clock);
  g_array_append_val(f->sounds, now);
}

static gboolean
do_not_disturb(gpointer data)
{
  return ((Fixture *)data)->dnd;
}

static void
on_ringer(GhNotifier *notifier, gboolean on, Fixture *f)
{
  (void)notifier;
  g_array_append_val(f->ringer, on);
}

static GhNotifier *
notifier_new(Fixture *f)
{
  GhNotifierConfig config = {
    .coordinate_delivery = f->coordinate_delivery,
    .settings = f->settings,
    .conversations = f->model,
    .clock = f->clock,
    .room_state = room_state,
    .room_state_data = f,
    .last_seen = last_seen,
    .last_seen_data = f,
    .do_not_disturb = do_not_disturb,
    .do_not_disturb_data = f,
  };
  GhNotifier *notifier = gh_notifier_new(f->app, &config);
  g_signal_connect(notifier, "ringer", G_CALLBACK(on_ringer), f);
  g_signal_connect(notifier, "open-conversation", G_CALLBACK(on_open), f);
  g_signal_connect(notifier, "stale-activation", G_CALLBACK(on_stale), f);
  g_signal_connect(notifier, "play-sound", G_CALLBACK(on_sound), f);
  return notifier;
}

static void
fixture_up(Fixture *f, const gchar *level, gboolean bind)
{
  memset(f, 0, sizeof *f);
  f->clock = gh_clock_new_fake(T0 * G_USEC_PER_SEC);
  fake_gtk_notifications_set_clock(fake, f->clock);
  fake_gtk_notifications_clear(fake);
  f->settings = g_settings_new(APP_SCHEMA);
  g_settings_set_boolean(f->settings, "notifications-enabled", TRUE);
  g_settings_set_string(f->settings, "notification-privacy", level);
  g_settings_set_boolean(f->settings, "sound-enabled", FALSE);
  g_autofree gchar *id = g_strdup_printf("org.nostr.GroundhogTest.Notifier%u", ++app_serial);
  f->app = g_application_new(id, G_APPLICATION_DEFAULT_FLAGS);
  g_signal_connect(f->app, "activate", G_CALLBACK(on_activate), f);
  g_autoptr(GError) error = NULL;
  g_assert_true(g_application_register(f->app, NULL, &error));
  g_assert_no_error(error);
  f->mutes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  f->opened = g_ptr_array_new_with_free_func(g_object_unref);
  f->stale = g_ptr_array_new_with_free_func(g_free);
  f->sounds = g_array_new(FALSE, FALSE, sizeof(gint64));
  f->ringer = g_array_new(FALSE, FALSE, sizeof(gboolean));
  f->model = gh_conversation_store_new();
  f->notifier = notifier_new(f);
  /* The session starts when the model binds the account (at T0). */
  if (bind)
    gh_conversation_store_set_account(f->model, ACCOUNT_A, NULL, NULL, NULL);
}

static GDBusConnection *
client(Fixture *f)
{
  return g_application_get_dbus_connection(f->app);
}

static void
sync_calls(Fixture *f)
{
  fake_gtk_notifications_sync(fake, client(f));
}

/* Moves the clock delta_us forward one due timeout at a time, recording
 * after each, so every call is stamped with the time it was sent. */
static void
run_for(Fixture *f, gint64 delta_us)
{
  gint64 target = gh_clock_get_monotonic_time(f->clock) + delta_us;
  gint64 due;
  while ((due = gh_clock_fake_get_next_deadline(f->clock)) >= 0 && due <= target) {
    gh_clock_fake_advance(f->clock, MAX(due - gh_clock_get_monotonic_time(f->clock), 0));
    sync_calls(f);
  }
  gh_clock_fake_advance(f->clock, target - gh_clock_get_monotonic_time(f->clock));
  sync_calls(f);
}

/* Runs what is due on the next main-loop turn (a zero-delay GhClock
 * timeout is due 1 µs later on the fake clock). */
static void
settle(Fixture *f)
{
  run_for(f, 1);
}

static void
advance_ms(Fixture *f, gint64 ms)
{
  run_for(f, ms * 1000);
}

/* N5 and the icon rule, for every notification this fixture sent. (GLib's
 * GTK backend carries no category: NO-8 checks it through the freedesktop
 * backend.) */
static void
assert_common(void)
{
  GPtrArray *calls = fake_gtk_notifications_get_calls(fake);
  for (guint i = 0; i < calls->len; i++) {
    FakeNotificationCall *call = g_ptr_array_index(calls, i);
    if (!call->added || g_str_has_prefix(call->id, GH_NOTIFIER_ID_CALL_PREFIX))
      continue; /* a ringing call: high priority with buttons (test_calls_*) */
    const gchar *priority = NULL;
    g_assert_true(g_variant_lookup(call->notification, "priority", "&s", &priority));
    g_assert_cmpstr(priority, ==, "normal");
    g_assert_false(g_variant_lookup(call->notification, "icon", "*", NULL));
    g_assert_false(g_variant_lookup(call->notification, "buttons", "*", NULL));
  }
}

static void
fixture_down(Fixture *f)
{
  assert_common();
  /* Dispose withdraws what it shows. */
  g_object_run_dispose(G_OBJECT(f->notifier));
  sync_calls(f);
  GPtrArray *calls = fake_gtk_notifications_get_calls(fake);
  for (guint i = 0; i < calls->len; i++) {
    FakeNotificationCall *call = g_ptr_array_index(calls, i);
    g_assert_null(fake_gtk_notifications_lookup(fake, call->id));
  }
  g_assert_null(g_action_map_lookup_action(G_ACTION_MAP(f->app), GH_NOTIFIER_ACTION));
  g_clear_object(&f->notifier);
  if (f->conversations)
    gh_store_conversations_close(f->conversations);
  g_clear_object(&f->model);
  g_clear_object(&f->conversations);
  g_clear_object(&f->app);
  g_settings_reset(f->settings, "notifications-enabled");
  g_settings_reset(f->settings, "notification-privacy");
  g_settings_reset(f->settings, "sound-enabled");
  g_clear_object(&f->settings);
  g_hash_table_unref(f->mutes);
  g_ptr_array_unref(f->opened);
  g_ptr_array_unref(f->stale);
  g_array_unref(f->sounds);
  g_array_unref(f->ringer);
  fake_gtk_notifications_set_clock(fake, NULL);
  fake_gtk_notifications_clear(fake);
  g_clear_pointer(&f->clock, gh_clock_unref);
}

static GhConversation *
deliver_as(Fixture *f, const gchar *account, const Rumor *r)
{
  g_autoptr(GhMessage) message = message_new(account, r);
  g_autofree gchar *seed = g_strdup_printf("wrap/%u", ++wrap_serial);
  g_autofree gchar *wrap = hex_of(seed);
  g_autoptr(GError) error = NULL;
  g_assert_cmpint(gh_conversation_store_admit(f->model, message, wrap, &error), ==,
                  GH_CONVERSATION_ADD_NEW);
  g_assert_no_error(error);
  return gh_conversation_store_lookup(f->model, gh_message_get_room_id(message));
}

static GhConversation *
deliver(Fixture *f, const Rumor *r)
{
  return deliver_as(f, gh_conversation_store_get_account(f->model), r);
}

/* A message from peer (to the account and others), now. */
static GhConversation *
receive(Fixture *f, const gchar *peer, const gchar *other, const gchar *content)
{
  const gchar *account = gh_conversation_store_get_account(f->model);
  Rumor r = { .author = peer, .to = { account, other }, .content = content,
              .created_at = gh_clock_get_unix(f->clock) };
  return deliver(f, &r);
}

/* An accepted conversation: the account wrote in it before this session. */
static GhConversation *
open_room(Fixture *f, const gchar *peer, const gchar *other)
{
  const gchar *account = gh_conversation_store_get_account(f->model);
  Rumor r = { .author = account, .to = { peer, other }, .content = "earlier",
              .created_at = T0 - 1000 };
  GhConversation *conversation = deliver(f, &r);
  g_assert_false(gh_conversation_get_is_request(conversation));
  return conversation;
}

static const gchar *
field(GVariant *notification, const gchar *key)
{
  const gchar *value = NULL;
  g_assert_nonnull(notification);
  if (!g_variant_lookup(notification, key, "&s", &value))
    return NULL;
  return value;
}

static GVariant *
shown(const gchar *id)
{
  return fake_gtk_notifications_lookup(fake, id);
}

static GVariant *
target_of(const gchar *id)
{
  GVariant *notification = shown(id);
  g_assert_nonnull(notification);
  g_assert_cmpstr(field(notification, "default-action"), ==, "app." GH_NOTIFIER_ACTION);
  GVariant *target = g_variant_lookup_value(notification, "default-action-target",
                                            G_VARIANT_TYPE("(tx)"));
  g_assert_nonnull(target);
  return target;
}

static void
assert_absent(const gchar *haystack, const gchar *needle)
{
  if (strstr(haystack, needle))
    g_error("notification payloads contain \"%s\":\n%s", needle, haystack);
}

/* No name, npub, key, subject or text of these in any payload. */
static void
assert_payloads_hide(const gchar *const *secrets)
{
  g_autofree gchar *dump = fake_gtk_notifications_dump(fake);
  for (guint i = 0; secrets[i]; i++)
    assert_absent(dump, secrets[i]);
}

static void
assert_identity_hidden(const gchar *peer)
{
  g_autofree gchar *full = npub_of(peer, FALSE);
  g_autofree gchar *head = g_strndup(full, 15);
  g_autofree gchar *account_npub = npub_of(ACCOUNT_A, FALSE);
  g_autofree gchar *account_head = g_strndup(account_npub, 15);
  const gchar *const secrets[] = { peer, head, ACCOUNT_A, account_head, CANARY, NULL };
  assert_payloads_hide(secrets);
}

static void
deliver_workflow_output(Fixture *f, const gchar *signing_key, const gchar *pin,
                        const gchar *text, gboolean attributed)
{
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("h", "workflow-test", NULL));
  nostr_tags_append(tags, nostr_tag_new("p", ACCOUNT_A, "", "owner", NULL));
  nostr_tags_append(tags, nostr_tag_new("buzz:workflow", "true", NULL));
  nostr_tags_append(tags, nostr_tag_new("buzz:workflow-owner", ACCOUNT_A, NULL));
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, 9);
  nostr_event_set_tags(event, tags);
  nostr_event_set_created_at(event, gh_clock_get_unix(f->clock));
  nostr_event_set_content(event, text);
  g_assert_cmpint(nostr_event_sign(event, signing_key), ==, 0);
  g_autofree gchar *event_id = g_strdup(event->id);
  g_autofree gchar *wire = nostr_event_serialize_compact(event);
  nostr_event_free(event);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhMessage) message = gh_message_new_from_managed_buzz_event(ACCOUNT_A,
    "wss://nos.lol", wire, pin, &error);
  g_assert_no_error(error);
  g_assert_cmpstr(gh_message_get_buzz_workflow_owner(message), ==, attributed ? ACCOUNT_A : NULL);
  g_assert_cmpint(gh_conversation_store_admit(f->model, message, event_id, &error), ==,
                  GH_CONVERSATION_ADD_NEW);
  g_assert_no_error(error);
}

static void
test_buzz_workflow_notifications(void)
{
  Fixture f;
  fixture_up(&f, "hidden", TRUE);
  g_autofree gchar *relay_key = hex_of("workflow relay fixture");
  g_autofree gchar *member_key = hex_of("workflow member fixture");
  g_autofree gchar *pin = nostr_key_get_public(relay_key);
  g_assert_nonnull(pin);
  deliver_workflow_output(&f, relay_key, pin, "workflow output", TRUE);
  settle(&f);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 0);
  deliver_workflow_output(&f, member_key, pin, "ordinary message", FALSE);
  settle(&f);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 1);
  fixture_down(&f);
}

/* ---- NO-1 levels ------------------------------------------------------------------------ */

static void
test_no1_hidden(void)
{
  Fixture f;
  fixture_up(&f, "hidden", TRUE);
  open_room(&f, PEER[0], NULL);
  for (guint i = 0; i < 3; i++) {
    Rumor r = { .author = PEER[0], .to = { ACCOUNT_A }, .created_at = T0 + i,
                .content = CANARY " text", .subject = CANARY " subject" };
    deliver(&f, &r);
  }
  settle(&f);
  /* One app-wide id, sent once for the three. */
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 1);
  GVariant *n = shown(GH_NOTIFIER_ID_MESSAGES);
  g_assert_cmpstr(field(n, "title"), ==, "New message");
  g_assert_cmpstr(field(n, "body"), ==, "3 new messages");
  g_autoptr(GVariant) target = target_of(GH_NOTIFIER_ID_MESSAGES);
  assert_identity_hidden(PEER[0]);

  /* A second conversation: the count grows, and the target goes (it would
   * open only one of them). */
  open_room(&f, PEER[1], NULL);
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  receive(&f, PEER[1], NULL, CANARY " more");
  settle(&f);
  n = shown(GH_NOTIFIER_ID_MESSAGES);
  g_assert_cmpstr(field(n, "body"), ==, "4 new messages");
  g_assert_null(field(n, "default-action"));
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 2);
  assert_identity_hidden(PEER[1]);
  fixture_down(&f);
}

static void
test_no1_sender(void)
{
  Fixture f;
  fixture_up(&f, "sender", TRUE);
  GhConversation *p = open_room(&f, PEER[0], NULL);
  GhConversation *q = open_room(&f, PEER[1], NULL);
  receive(&f, PEER[0], NULL, CANARY " one");
  receive(&f, PEER[1], NULL, CANARY " two");
  settle(&f);
  GVariant *n = shown(GH_NOTIFIER_ID_CONVERSATION_PREFIX "1");
  g_assert_cmpstr(field(n, "title"), ==, gh_conversation_get_title(p));
  g_assert_cmpstr(field(n, "body"), ==, "New message");
  n = shown(GH_NOTIFIER_ID_CONVERSATION_PREFIX "2");
  g_assert_cmpstr(field(n, "title"), ==, gh_conversation_get_title(q));
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  receive(&f, PEER[0], NULL, CANARY " three");
  settle(&f);
  /* The same id, updated. */
  n = shown(GH_NOTIFIER_ID_CONVERSATION_PREFIX "1");
  g_assert_cmpstr(field(n, "body"), ==, "2 new messages");
  g_assert_null(shown(GH_NOTIFIER_ID_MESSAGES));
  const gchar *const secrets[] = { CANARY, PEER[0], PEER[1], ACCOUNT_A, NULL };
  assert_payloads_hide(secrets);
  fixture_down(&f);
}

static void
test_no1_preview(void)
{
  Fixture f;
  fixture_up(&f, "preview", TRUE);
  GhConversation *p = open_room(&f, PEER[0], NULL);
  receive(&f, PEER[0], NULL, "line one\n\n   line two\r\nthree\t4");
  settle(&f);
  GVariant *n = shown(GH_NOTIFIER_ID_CONVERSATION_PREFIX "1");
  g_assert_cmpstr(field(n, "title"), ==, gh_conversation_get_title(p));
  g_assert_cmpstr(field(n, "body"), ==, "line one line two three 4");

  /* At most 120 graphemes: 200 family emoji (5 code points each) keep 119
   * and an ellipsis. */
  g_autoptr(GString) family = g_string_new(NULL);
  g_autoptr(GString) expected = g_string_new(NULL);
  for (guint i = 0; i < 200; i++) {
    g_string_append(family, "👩‍👩‍👧");
    if (i < GH_NOTIFIER_PREVIEW_MAX - 1)
      g_string_append(expected, "👩‍👩‍👧");
  }
  g_string_append(expected, "…");
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  receive(&f, PEER[0], NULL, family->str);
  settle(&f);
  g_assert_cmpstr(field(shown(GH_NOTIFIER_ID_CONVERSATION_PREFIX "1"), "body"), ==,
                  expected->str);
  /* 120 plain characters stay whole. */
  g_autofree gchar *exact = g_strnfill(GH_NOTIFIER_PREVIEW_MAX, 'x');
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  receive(&f, PEER[0], NULL, exact);
  settle(&f);
  g_assert_cmpstr(field(shown(GH_NOTIFIER_ID_CONVERSATION_PREFIX "1"), "body"), ==, exact);

  /* A group names its author. */
  open_room(&f, PEER[1], PEER[2]);
  receive(&f, PEER[1], PEER[2], "hello group");
  settle(&f);
  g_autofree gchar *author = npub_of(PEER[1], TRUE);
  g_autofree gchar *body = g_strdup_printf("%s: hello group", author);
  g_assert_cmpstr(field(shown(GH_NOTIFIER_ID_CONVERSATION_PREFIX "2"), "body"), ==, body);
  fixture_down(&f);
}

/* nostrc-yarxx: a shared NIP-18 note notifies as the conversation shows it
 * (its quote's text, or "Reposted Nostr note"), never its JSON; below the
 * preview level, as any message, nothing of it. */
static gchar *
shared_note(gboolean quote)
{
  g_autofree gchar *uri = gn_nostr_reference_build_event(
    "7d865e959b2466918c9863afca942d0fb89d7c9ac0c99bafc3749504ded97730", NULL, 1, NULL);
  g_autoptr(GnNostrReference) reference = gn_nostr_reference_parse(uri);
  g_assert_nonnull(reference);
  return quote ? gn_nostr_build_quote_template(reference, CANARY " quoted")
               : gn_nostr_build_repost_template(reference, NULL);
}

static void
test_no1_shared_note(void)
{
  g_autofree gchar *quote = shared_note(TRUE);
  g_autofree gchar *repost = shared_note(FALSE);
  const gchar *const json[] = { "\"kind\"", "\"tags\"", "7d865e959b24", NULL };
  for (guint level = 0; level < 2; level++) {
    Fixture f;
    fixture_up(&f, level ? "preview" : "sender", TRUE);
    open_room(&f, PEER[0], NULL);
    receive(&f, PEER[0], NULL, quote);
    settle(&f);
    GVariant *n = shown(GH_NOTIFIER_ID_CONVERSATION_PREFIX "1");
    g_assert_cmpstr(field(n, "body"), ==, level ? CANARY " quoted" : "New message");
    advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
    receive(&f, PEER[0], NULL, repost);
    settle(&f);
    n = shown(GH_NOTIFIER_ID_CONVERSATION_PREFIX "1");
    /* The newest message's text (a count only below the preview level). */
    g_assert_cmpstr(field(n, "body"), ==, level ? "Reposted Nostr note" : "2 new messages");
    assert_payloads_hide(json);
    if (!level) {
      const gchar *const secrets[] = { CANARY, PEER[0], ACCOUNT_A, NULL };
      assert_payloads_hide(secrets);
    }
    fixture_down(&f);
  }
}

/* ---- NO-2 forced hidden ------------------------------------------------------------------- */

static void
test_no2_forced_hidden(void)
{
  Fixture f;
  fixture_up(&f, "preview", TRUE);
  /* A request (nobody here wrote in it) is hidden even at preview. */
  GhConversation *request = receive(&f, PEER[3], NULL, CANARY " request");
  g_assert_true(gh_conversation_get_is_request(request));
  settle(&f);
  GVariant *n = shown(GH_NOTIFIER_ID_MESSAGES);
  g_assert_cmpstr(field(n, "title"), ==, "New message");
  g_assert_cmpstr(field(n, "body"), ==, "1 new message");
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 1);
  assert_identity_hidden(PEER[3]);
  const gchar *const subject[] = { gh_conversation_get_title(request), NULL };
  assert_payloads_hide(subject);

  /* Blocked: nothing at all. */
  fake_gtk_notifications_clear(fake);
  GhConversation *blocked = open_room(&f, PEER[0], NULL);
  set_mute(&f, gh_conversation_get_room_id(blocked), -1);
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  receive(&f, PEER[0], NULL, CANARY " blocked");
  settle(&f);
  advance_ms(&f, 3 * GH_NOTIFIER_UPDATE_INTERVAL_MS);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 0);

  /* A wrap that failed to decrypt is recorded as rejected and never reaches
   * the model: nothing. */
  g_autofree gchar *rejected = hex_of("no2/rejected");
  g_assert_true(gh_conversation_store_record_rejected(f.model, rejected, NULL));
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 0);
  fixture_down(&f);
}

/* ---- NO-3 suppression ------------------------------------------------------------------------ */

static void
assert_nothing_sent(Fixture *f)
{
  advance_ms(f, 3 * GH_NOTIFIER_UPDATE_INTERVAL_MS);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 0);
}

static void
test_no3_suppression(void)
{
  Fixture f;
  fixture_up(&f, "preview", TRUE);
  GhConversation *p = open_room(&f, PEER[0], NULL);
  const gchar *room = gh_conversation_get_room_id(p);

  /* Visible in the active window. */
  gh_notifier_set_visible_conversation(f.notifier, p);
  receive(&f, PEER[0], NULL, "while visible");
  assert_nothing_sent(&f);
  gh_notifier_set_visible_conversation(f.notifier, NULL);

  /* Muted, until the mute ends. */
  gint64 until = gh_clock_get_unix(f.clock) + 60;
  set_mute(&f, room, until);
  receive(&f, PEER[0], NULL, "while muted");
  assert_nothing_sent(&f);
  set_mute(&f, room, GH_STORE_CONVERSATIONS_MUTED_ALWAYS);
  receive(&f, PEER[0], NULL, "muted always");
  assert_nothing_sent(&f);
  set_mute(&f, room, until);
  advance_ms(&f, 60 * 1000);
  gh_conversation_mark_read(p);

  /* A self-copy, and an own message sent elsewhere. */
  Rumor own = { .author = ACCOUNT_A, .to = { PEER[0] }, .content = "mine",
                .created_at = gh_clock_get_unix(f.clock) };
  deliver(&f, &own);
  assert_nothing_sent(&f);

  /* Backfill from before the session. */
  Rumor old = { .author = PEER[0], .to = { ACCOUNT_A }, .content = "old", .created_at = T0 - 1 };
  deliver(&f, &old);
  assert_nothing_sent(&f);

  /* Expired. */
  gint64 now = gh_clock_get_unix(f.clock);
  Rumor gone = { .author = PEER[0], .to = { ACCOUNT_A }, .content = "gone",
                 .created_at = now, .expiration = now };
  deliver(&f, &gone);
  assert_nothing_sent(&f);
  gh_conversation_mark_read(p);

  /* Read before it would go out (the window marks it read in the same
   * turn). */
  receive(&f, PEER[0], NULL, "read at once");
  gh_conversation_mark_read(p);
  assert_nothing_sent(&f);

  /* Notifications off. */
  g_settings_set_boolean(f.settings, "notifications-enabled", FALSE);
  receive(&f, PEER[0], NULL, "while off");
  assert_nothing_sent(&f);
  g_settings_set_boolean(f.settings, "notifications-enabled", TRUE);
  gh_conversation_mark_read(p);

  /* And the control: the same conversation, nothing in the way. */
  receive(&f, PEER[0], NULL, "notified");
  settle(&f);
  g_assert_cmpstr(field(shown(GH_NOTIFIER_ID_CONVERSATION_PREFIX "1"), "body"), ==, "notified");
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 1);
  fixture_down(&f);
}

/* ---- nostrc-qp24.75: read by arrival ------------------------------------------------------ */

/* A message from peer at created_at whose rumor id sorts before
 * reference_id (a burst within one second). */
static GhMessage *
same_second_before(const gchar *peer, gint64 created_at, const gchar *reference_id)
{
  for (guint i = 0; i < 1000; i++) {
    g_autofree gchar *content = g_strdup_printf("burst %u", i);
    Rumor r = { .author = peer, .to = { ACCOUNT_A }, .content = content,
                .created_at = created_at };
    GhMessage *message = message_new(ACCOUNT_A, &r);
    if (strcmp(gh_message_get_rumor_id(message), reference_id) < 0)
      return message;
    g_object_unref(message);
  }
  g_assert_not_reached();
}

/* The G24 NO-1 case: two messages within one second, the first read at
 * once. The second has a lower rumor id, so it sorts before the read one;
 * it arrived after the read, so it is unread and notified (it used to count
 * as read and be dropped). */
static void
test_read_by_arrival(void)
{
  Fixture f;
  fixture_up(&f, "hidden", TRUE);
  GhConversation *p = open_room(&f, PEER[0], NULL);
  receive(&f, PEER[0], NULL, "first");
  gh_conversation_mark_read(p);
  assert_nothing_sent(&f);
  guint n = g_list_model_get_n_items(G_LIST_MODEL(p));
  g_autoptr(GhMessage) read = g_list_model_get_item(G_LIST_MODEL(p), n - 1);
  g_autoptr(GhMessage) burst = same_second_before(PEER[0], gh_message_get_created_at(read),
                                                  gh_message_get_rumor_id(read));
  g_autofree gchar *wrap = hex_of("arrival/burst");
  g_assert_cmpint(gh_conversation_store_admit(f.model, burst, wrap, NULL), ==,
                  GH_CONVERSATION_ADD_NEW);
  g_assert_cmpuint(gh_conversation_get_unread_count(p), ==, 1);
  settle(&f);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 1);
  g_assert_cmpstr(field(shown(GH_NOTIFIER_ID_MESSAGES), "body"), ==, "1 new message");
  /* Read now: withdrawn. */
  gh_conversation_mark_read(p);
  settle(&f);
  g_assert_null(shown(GH_NOTIFIER_ID_MESSAGES));
  fixture_down(&f);
}

/* ---- nostrc-qp24.84: what came while not receiving ------------------------------------------ */

/* Charter §5.2 N1 (amended): with autostart at login, what arrived overnight
 * is notified when it was written after the account's last-seen marker (the
 * inbox checkpoint, less GH_NOTIFIER_LAST_SEEN_GRACE), coalesced like any
 * burst (one hidden "N new messages"), requests hidden too; what was written
 * before it is old history and never notified; without a marker (a first
 * session) only what is written after binding is. */
static void
test_backfill(void)
{
  Fixture f;
  fixture_up(&f, "sender", FALSE);
  const gint64 night = T0 - 8 * 3600; /* Groundhog stopped receiving here */
  f.last_seen = night;
  gh_conversation_store_set_account(f.model, ACCOUNT_A, NULL, NULL, NULL);
  g_assert_cmpuint(f.last_seen_asked, >=, 1);
  /* Accepted conversations: the account wrote in them before the night (an
   * own message from another device reads whatever sorts before it). */
  Rumor mine_p = { .author = ACCOUNT_A, .to = { PEER[0] }, .content = "earlier",
                   .created_at = night - 3 * GH_NOTIFIER_LAST_SEEN_GRACE };
  Rumor mine_q = { .author = ACCOUNT_A, .to = { PEER[1] }, .content = "earlier",
                   .created_at = night - 3 * GH_NOTIFIER_LAST_SEEN_GRACE };
  GhConversation *p = deliver(&f, &mine_p);
  GhConversation *q = deliver(&f, &mine_q);

  /* Old history (before the marker less the grace): nothing. */
  Rumor old = { .author = PEER[0], .to = { ACCOUNT_A }, .content = "old",
                .created_at = night - GH_NOTIFIER_LAST_SEEN_GRACE - 1 };
  deliver(&f, &old);
  assert_nothing_sent(&f);
  gh_conversation_mark_read(p);

  /* Overnight (after the marker, and within the grace before it), in two
   * conversations and a request: one notification per id, each once. */
  const gint64 times[] = { night - GH_NOTIFIER_LAST_SEEN_GRACE + 60, night + 3600, T0 - 60 };
  for (guint i = 0; i < G_N_ELEMENTS(times); i++) {
    Rumor r = { .author = PEER[0], .to = { ACCOUNT_A }, .content = CANARY " overnight",
                .created_at = times[i] };
    deliver(&f, &r);
  }
  Rumor to_q = { .author = PEER[1], .to = { ACCOUNT_A }, .content = CANARY " q",
                 .created_at = night + 60 };
  deliver(&f, &to_q);
  Rumor stranger = { .author = PEER[3], .to = { ACCOUNT_A }, .content = CANARY " request",
                     .created_at = night + 120 };
  GhConversation *request = deliver(&f, &stranger);
  g_assert_true(gh_conversation_get_is_request(request));
  settle(&f);
  g_assert_cmpstr(field(shown(GH_NOTIFIER_ID_CONVERSATION_PREFIX "1"), "title"), ==,
                  gh_conversation_get_title(p));
  g_assert_cmpstr(field(shown(GH_NOTIFIER_ID_CONVERSATION_PREFIX "1"), "body"), ==,
                  "3 new messages");
  g_assert_cmpstr(field(shown(GH_NOTIFIER_ID_CONVERSATION_PREFIX "2"), "title"), ==,
                  gh_conversation_get_title(q));
  /* The request stays in the hidden, count-only notification. */
  g_assert_cmpstr(field(shown(GH_NOTIFIER_ID_MESSAGES), "title"), ==, "New message");
  g_assert_cmpstr(field(shown(GH_NOTIFIER_ID_MESSAGES), "body"), ==, "1 new message");
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 3);
  assert_identity_hidden(PEER[3]);
  const gchar *const secrets[] = { CANARY, NULL };
  assert_payloads_hide(secrets);
  fixture_down(&f);

  /* No marker (the store's first session): what was written before binding
   * is never notified, so a first backfill is not replayed. */
  fixture_up(&f, "hidden", FALSE);
  f.last_seen = 0;
  gh_conversation_store_set_account(f.model, ACCOUNT_A, NULL, NULL, NULL);
  open_room(&f, PEER[0], NULL);
  Rumor before = { .author = PEER[0], .to = { ACCOUNT_A }, .content = "history",
                   .created_at = T0 - 1 };
  deliver(&f, &before);
  assert_nothing_sent(&f);
  receive(&f, PEER[0], NULL, "new");
  settle(&f);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 1);
  fixture_down(&f);
}

/* ---- NO-4 coalescing ------------------------------------------------------------------------- */

static void
assert_spaced(GArray *times, gint64 interval_us)
{
  for (guint i = 1; i < times->len; i++)
    g_assert_cmpint(g_array_index(times, gint64, i) - g_array_index(times, gint64, i - 1), >=,
                    interval_us);
}

static void
test_no4_burst(void)
{
  Fixture f;
  fixture_up(&f, "sender", TRUE);
  g_settings_set_boolean(f.settings, "sound-enabled", TRUE);
  GhConversation *rooms[5];
  for (guint i = 0; i < 5; i++)
    rooms[i] = open_room(&f, PEER[i], NULL);
  /* 100 messages across 5 conversations in 10 s. */
  for (guint i = 0; i < 100; i++) {
    g_autofree gchar *text = g_strdup_printf("burst %u", i);
    receive(&f, PEER[i % 5], NULL, text);
    settle(&f);
    advance_ms(&f, 100);
  }
  advance_ms(&f, 2 * GH_NOTIFIER_UPDATE_INTERVAL_MS);
  GPtrArray *calls = fake_gtk_notifications_get_calls(fake);
  for (guint r = 0; r < 5; r++) {
    g_autofree gchar *id = g_strdup_printf(GH_NOTIFIER_ID_CONVERSATION_PREFIX "%u", r + 1);
    g_autoptr(GArray) times = g_array_new(FALSE, FALSE, sizeof(gint64));
    for (guint i = 0; i < calls->len; i++) {
      FakeNotificationCall *call = g_ptr_array_index(calls, i);
      if (call->added && g_str_equal(call->id, id))
        g_array_append_val(times, call->at);
    }
    /* At most one update per 2 s per id: 10 s of traffic, 5 or 6 sends. */
    g_assert_cmpuint(times->len, >=, 2);
    g_assert_cmpuint(times->len, <=, 7);
    assert_spaced(times, GH_NOTIFIER_UPDATE_INTERVAL_MS * 1000);
    /* The last update counts all twenty. */
    g_assert_cmpstr(field(shown(id), "title"), ==, gh_conversation_get_title(rooms[r]));
    g_assert_cmpstr(field(shown(id), "body"), ==, "20 new messages");
  }
  /* Sound at most once per 10 s. */
  g_assert_cmpuint(f.sounds->len, >=, 1);
  g_assert_cmpuint(f.sounds->len, <=, 2);
  assert_spaced(f.sounds, GH_NOTIFIER_SOUND_INTERVAL_MS * 1000);
  fixture_down(&f);
}

/* A backlog admitted in one turn (100 messages) is one notification. */
static void
test_no4_one_turn(void)
{
  Fixture f;
  fixture_up(&f, "sender", TRUE);
  g_settings_set_boolean(f.settings, "sound-enabled", TRUE);
  open_room(&f, PEER[0], NULL);
  for (guint i = 0; i < 100; i++) {
    Rumor r = { .author = PEER[0], .to = { ACCOUNT_A }, .created_at = T0 + i, .content = "x" };
    deliver(&f, &r);
  }
  settle(&f);
  advance_ms(&f, 3 * GH_NOTIFIER_UPDATE_INTERVAL_MS);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 1);
  g_assert_cmpstr(field(shown(GH_NOTIFIER_ID_CONVERSATION_PREFIX "1"), "body"), ==,
                  "100 new messages");
  g_assert_cmpuint(f.sounds->len, ==, 1);
  /* Sound stays off unless chosen. */
  g_settings_set_boolean(f.settings, "sound-enabled", FALSE);
  advance_ms(&f, GH_NOTIFIER_SOUND_INTERVAL_MS);
  receive(&f, PEER[0], NULL, "quiet");
  settle(&f);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 2);
  g_assert_cmpuint(f.sounds->len, ==, 1);
  fixture_down(&f);
}

#ifdef GH_TEST_NOTIFY_DAEMON
static void
notify_signer(GDBusConnection *connection, const gchar *sender, const gchar *path,
              const gchar *iface, const gchar *method, GVariant *parameters,
              GDBusMethodInvocation *invocation, gpointer data)
{
  (void)connection; (void)sender; (void)path; (void)iface; (void)parameters;
  WireRelay *relay = data;
  if (g_str_equal(method, "GetPublicKey")) {
    g_autofree gchar *npub = npub_of(ACCOUNT_A, FALSE);
    g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", npub));
  } else {
    GVariantBuilder relays;
    g_variant_builder_init(&relays, G_VARIANT_TYPE("a{sa{sb}}"));
    g_variant_builder_add(&relays, "{s@a{sb}}", relay->url,
                          g_variant_new_array(G_VARIANT_TYPE("{sb}"), NULL, 0));
    g_dbus_method_invocation_return_value(invocation, g_variant_new("(a{sa{sb}})", &relays));
  }
}

static gchar *
notify_event(WireRelay *relay, gint64 created, guint serial)
{
  g_autofree gchar *key = hex_of("notify fixture author");
  g_autofree gchar *body = g_strdup_printf(CANARY " %u", serial);
  NostrEvent *event = nostr_event_new();
  nostr_event_set_created_at(event, created);
  nostr_event_set_kind(event, 9);
  nostr_event_set_tags(event, nostr_tags_new(1, nostr_tag_new("h", "private-title-canary", NULL)));
  nostr_event_set_content(event, body);
  g_assert_cmpint(nostr_event_sign(event, key), ==, 0);
  char *raw = nostr_event_serialize_compact(event);
  nostr_event_free(event);
  wire_relay_inject(relay, raw);
  gchar *json = g_strdup(raw);
  free(raw);
  return json;
}

static void
notify_admit(Fixture *f, WireRelay *relay, const gchar *json)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GhMessage) message = gh_message_new_from_nip29_event(ACCOUNT_A, relay->url, json, &error);
  g_assert_no_error(error);
  g_assert_nonnull(message);
  g_assert_cmpint(gh_conversation_store_add_message(f->model, message, &error), ==, GH_CONVERSATION_ADD_NEW);
  g_assert_no_error(error);
  settle(f);
}

static void
wait_notification(gboolean added, const gchar *id, guint count)
{
  WaitState wait = {0};
  guint source = g_timeout_add_seconds(8, expire, &wait);
  while (fake_gtk_notifications_count(fake, added, id) < count && !wait.timed_out)
    g_main_context_iteration(NULL, TRUE);
  if (!wait.timed_out)
    g_source_remove(source);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, added, id), ==, count);
}

static void
notify_dispatcher(GDBusConnection *connection, const gchar *sender, const gchar *path,
                  const gchar *iface, const gchar *method, GVariant *parameters,
                  GDBusMethodInvocation *invocation, gpointer data)
{
  (void)connection; (void)sender; (void)path; (void)iface; (void)method;
  const gchar *uri;
  g_variant_get_child(parameters, 0, "&s", &uri);
  gchar **opened = data;
  g_assert_null(*opened);
  *opened = g_strdup(uri);
  g_dbus_method_invocation_return_value(invocation, NULL);
}

static void
cold_daemon_action(Fixture *f, GDBusConnection *service, GVariant *target)
{
  g_autoptr(GError) error = NULL;
  g_assert_cmpint(gn_notify_request(service, "org.nostr.Dispatcher1", FALSE), ==,
                  GN_NOTIFY_PRIMARY_OWNER);
  g_autoptr(GDBusNodeInfo) node = g_dbus_node_info_new_for_xml(
    "<node><interface name='org.nostr.Dispatcher1'><method name='Open'>"
    "<arg type='s' direction='in'/><arg type='a{sv}' direction='in'/>"
    "</method></interface></node>", &error);
  g_assert_no_error(error);
  g_autofree gchar *opened = NULL;
  const GDBusInterfaceVTable vtable = { notify_dispatcher, NULL, NULL, { 0 } };
  guint registration = g_dbus_connection_register_object(service, "/org/nostr/Dispatcher1",
    node->interfaces[0], &vtable, &opened, NULL, &error);
  g_assert_no_error(error);

  const gchar *isolated = nostrc_test_bus_get_dir(bus);
  GVariantBuilder env;
  g_variant_builder_init(&env, G_VARIANT_TYPE("a{ss}"));
  const gchar *vars[] = { "HOME", "XDG_CONFIG_HOME", "XDG_CONFIG_DIRS", "XDG_DATA_HOME",
                          "XDG_DATA_DIRS", "XDG_STATE_HOME", "XDG_CACHE_HOME" };
  for (guint i = 0; i < G_N_ELEMENTS(vars); i++)
    g_variant_builder_add(&env, "{ss}", vars[i], isolated);
  g_autoptr(GVariant) updated = g_dbus_connection_call_sync(client(f), GN_NOTIFY_DBUS,
    GN_NOTIFY_DBUS_PATH, GN_NOTIFY_DBUS, "UpdateActivationEnvironment",
    g_variant_new("(a{ss})", &env), NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &error);
  g_assert_no_error(error);

  /* Unlike calling the callback directly, this has to start a new service
   * process and activate the action through GApplication's D-Bus export. */
  GVariantBuilder args;
  g_variant_builder_init(&args, G_VARIANT_TYPE("av"));
  g_variant_builder_add(&args, "v", target);
  g_dbus_connection_call(client(f), "org.nostr.NotifyDaemon", "/org/nostr/NotifyDaemon",
    "org.gtk.Actions", "Activate", g_variant_new("(sava{sv})", "open-message", &args, NULL),
    NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL, NULL);
  WaitState wait = {0};
  guint timeout = g_timeout_add_seconds(8, expire, &wait);
  while (!opened && !wait.timed_out)
    g_main_context_iteration(NULL, TRUE);
  if (!wait.timed_out)
    g_source_remove(timeout);
  const gchar *uri;
  g_variant_get_child(target, 0, "&s", &uri);
  g_assert_cmpstr(opened, ==, uri);

  /* The activated GApplication's session connection exits with this
   * private bus. macOS dbus-daemon does not expose UNIX PIDs for its peers. */
  g_dbus_connection_unregister_object(service, registration);
  gn_notify_release(service, "org.nostr.Dispatcher1");
}

static void
notify_lease_acquired(GDBusConnection *connection, const gchar *sender, const gchar *path,
                      const gchar *iface, const gchar *signal, GVariant *parameters,
                      gpointer data)
{
  (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)parameters;
  guint *count = data;
  (*count)++;
}

static void
test_daemon_handoff(void)
{
  Fixture f;
  fixture_up(&f, "hidden", FALSE);
  g_clear_object(&f.notifier);
  f.coordinate_delivery = TRUE;
  f.notifier = notifier_new(&f);
  WireRelay relay = { .serve = TRUE };
  relay_init(&relay);

  GDBusConnection *signer = nostrc_test_bus_connect(bus);
  g_assert_cmpint(gn_notify_request(signer, "org.nostr.Signer", FALSE), ==, GN_NOTIFY_PRIMARY_OWNER);
  g_autoptr(GError) error = NULL;
  g_autoptr(GDBusNodeInfo) node = g_dbus_node_info_new_for_xml(
    "<node><interface name='org.nostr.Signer'>"
    "<method name='GetPublicKey'><arg type='s' direction='out'/></method>"
    "<method name='GetRelays'><arg type='a{sa{sb}}' direction='out'/></method>"
    "</interface></node>", &error);
  g_assert_no_error(error);
  const GDBusInterfaceVTable signer_vtable = { notify_signer, NULL, NULL, { 0 } };
  guint registration = g_dbus_connection_register_object(signer, "/org/nostr/signer",
    node->interfaces[0], &signer_vtable, &relay, NULL, &error);
  g_assert_no_error(error);
  const gchar *dir = nostrc_test_bus_get_dir(bus);
  g_autofree gchar *home = g_strdup_printf("HOME=%s", dir);
  g_autofree gchar *config = g_strdup_printf("XDG_CONFIG_HOME=%s", dir);
  const gchar *argv[] = { "/usr/bin/env", home, config, "GNOTIFICATION_BACKEND=gtk",
                          GH_TEST_NOTIFY_DAEMON, NULL };

  /* A different account in Groundhog does not suppress the daemon. */
  gh_conversation_store_set_account(f.model, ACCOUNT_B, NULL, NULL, NULL);
  GSubprocess *child = nostrc_test_bus_spawn_supervised(bus, "notify-daemon.log", NULL, argv);
  wait_for_reqs(&relay, 2);
  g_autofree gchar *first = notify_event(&relay, T0, 0);
  wait_notification(TRUE, NULL, 1);
  FakeNotificationCall *initial = g_ptr_array_index(fake_gtk_notifications_get_calls(fake), 0);
  g_assert_cmpstr(initial->app_id, ==, "org.nostr.NotifyDaemon");
  g_assert_cmpstr(field(initial->notification, "title"), ==, "New Group Message");
  g_autofree gchar *serialized = g_variant_print(initial->notification, TRUE);
  g_assert_null(strstr(serialized, CANARY));
  g_assert_null(strstr(serialized, "private-title-canary"));
  g_assert_null(strstr(initial->id, "private-title-canary"));

  /* Taking the same account closes the old REQs and withdraws the alert.
   * The very same event is admitted in Groundhog but not alerted again. */
  g_autofree gchar *delivery = gn_notify_name(GN_NOTIFY_DELIVERY, ACCOUNT_A);
  guint acquired = 0;
  guint acquire_sub = g_dbus_connection_signal_subscribe(client(&f), GN_NOTIFY_DBUS,
    GN_NOTIFY_DBUS, "NameAcquired", GN_NOTIFY_DBUS_PATH, delivery,
    G_DBUS_SIGNAL_FLAGS_NONE, notify_lease_acquired, &acquired, NULL);
  gh_conversation_store_set_account(f.model, ACCOUNT_A, NULL, NULL, NULL);
  wait_for_close(&relay, 1);
  wait_for_count(&acquired, 1);
  g_dbus_connection_signal_unsubscribe(client(&f), acquire_sub);
  wait_notification(FALSE, initial->id, 1);
  sync_calls(&f);
  notify_admit(&f, &relay, first);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 1);

  g_autofree gchar *fresh = notify_event(&relay, T0 + 1, 1);
  notify_admit(&f, &relay, fresh);
  wait_notification(TRUE, NULL, 2);
  g_assert_cmpuint(relay.reqs, ==, 2);
  g_assert_nonnull(shown(GH_NOTIFIER_ID_MESSAGES));

  /* When Groundhog switches away, the daemon resumes live-only. Neither
   * the old fallback alert nor the event Groundhog just showed is replayed. */
  gh_conversation_store_set_account(f.model, ACCOUNT_B, NULL, NULL, NULL);
  wait_for_reqs(&relay, 4);
  for (guint i = 0; i < 100; i++)
    g_free(notify_event(&relay, T0 + 2, i + 2));
  wait_notification(TRUE, NULL, 3);
  FakeNotificationCall *last = NULL;
  GPtrArray *calls = fake_gtk_notifications_get_calls(fake);
  for (guint i = 0; i < calls->len; i++) {
    FakeNotificationCall *call = calls->pdata[i];
    if (call->added)
      last = call;
  }
  g_assert_nonnull(last);
  g_assert_cmpstr(last->app_id, ==, "org.nostr.NotifyDaemon");
  g_assert_cmpstr(field(last->notification, "body"), ==, "100 new messages");

  g_subprocess_send_signal(child, SIGTERM);
  wait_for_close(&relay, 2);
  wait_notification(FALSE, initial->id, 2);
  /* The supervisor returns only after the daemon's graceful shutdown. */
  g_assert_true(g_subprocess_wait(child, NULL, &error));
  g_assert_no_error(error);
  sync_calls(&f);
  g_autoptr(GVariant) target = g_variant_lookup_value(initial->notification, "default-action-target",
                                                     G_VARIANT_TYPE("(ss)"));
  g_assert_nonnull(target);
  gh_conversation_store_set_account(f.model, ACCOUNT_A, NULL, NULL, NULL);
  cold_daemon_action(&f, signer, target);
  g_assert_cmpuint(relay.reqs, ==, 4);
  g_dbus_connection_unregister_object(signer, registration);
  gn_notify_release(signer, "org.nostr.Signer");
  relay_clear(&relay);
  fixture_down(&f);
}
#endif

/* ---- NO-5 withdrawal ------------------------------------------------------------------------- */

static void
assert_withdrawn(const gchar *id)
{
  g_assert_null(shown(id));
  g_assert_cmpuint(fake_gtk_notifications_count(fake, FALSE, id), >=, 1);
}

static void
test_no5_withdrawal(void)
{
  Fixture f;
  fixture_up(&f, "sender", TRUE);
  const gchar *conv1 = GH_NOTIFIER_ID_CONVERSATION_PREFIX "1";
  const gchar *conv2 = GH_NOTIFIER_ID_CONVERSATION_PREFIX "2";
  GhConversation *p = open_room(&f, PEER[0], NULL);
  GhConversation *q = open_room(&f, PEER[1], NULL);

  /* Opened in the active window. */
  receive(&f, PEER[0], NULL, "a");
  settle(&f);
  g_assert_nonnull(shown(conv1));
  gh_notifier_set_visible_conversation(f.notifier, p);
  sync_calls(&f);
  assert_withdrawn(conv1);
  gh_notifier_set_visible_conversation(f.notifier, NULL);

  /* Read (marked read anywhere). */
  receive(&f, PEER[1], NULL, "b");
  settle(&f);
  g_assert_nonnull(shown(conv2));
  gh_conversation_mark_read(q);
  sync_calls(&f);
  assert_withdrawn(conv2);

  /* Purge: a message it counts disappears (NIP-40) at its expiry. */
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  gint64 now = gh_clock_get_unix(f.clock);
  Rumor fleeting = { .author = PEER[0], .to = { ACCOUNT_A }, .content = "fleeting",
                     .created_at = now, .expiration = now + 60 };
  deliver(&f, &fleeting);
  settle(&f);
  g_assert_nonnull(shown(conv1));
  fake_gtk_notifications_clear(fake);
  advance_ms(&f, 59 * 1000);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, FALSE, conv1), ==, 0);
  advance_ms(&f, 1000);
  assert_withdrawn(conv1);
  gh_conversation_mark_read(p);

  /* Muted or blocked while shown (the caller's hook). */
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  receive(&f, PEER[0], NULL, "c");
  settle(&f);
  g_assert_nonnull(shown(conv1));
  gh_notifier_withdraw_conversation(f.notifier, gh_conversation_get_room_id(p));
  sync_calls(&f);
  assert_withdrawn(conv1);
  gh_conversation_mark_read(p);

  /* The content level changes, or notifications are turned off. */
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  receive(&f, PEER[0], NULL, "d");
  settle(&f);
  g_assert_nonnull(shown(conv1));
  g_settings_set_string(f.settings, "notification-privacy", "hidden");
  sync_calls(&f);
  assert_withdrawn(conv1);
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  receive(&f, PEER[0], NULL, "e");
  settle(&f);
  g_assert_nonnull(shown(GH_NOTIFIER_ID_MESSAGES));
  g_settings_set_boolean(f.settings, "notifications-enabled", FALSE);
  sync_calls(&f);
  assert_withdrawn(GH_NOTIFIER_ID_MESSAGES);
  g_settings_set_boolean(f.settings, "notifications-enabled", TRUE);
  g_settings_set_string(f.settings, "notification-privacy", "sender");
  gh_conversation_mark_read(p);

  /* Forget: the conversation is unlisted. */
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  receive(&f, PEER[0], NULL, "f");
  settle(&f);
  g_assert_nonnull(shown(conv1));
  g_assert_true(gh_conversation_store_remove(f.model, gh_conversation_get_room_id(p)));
  sync_calls(&f);
  assert_withdrawn(conv1);

  /* Account switch: every id. */
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  receive(&f, PEER[1], NULL, "g");
  receive(&f, PEER[3], NULL, "request");
  settle(&f);
  g_assert_nonnull(shown(conv2));
  g_assert_nonnull(shown(GH_NOTIFIER_ID_MESSAGES));
  gh_conversation_store_set_account(f.model, ACCOUNT_B, NULL, NULL, NULL);
  sync_calls(&f);
  assert_withdrawn(conv2);
  assert_withdrawn(GH_NOTIFIER_ID_MESSAGES);
  fixture_down(&f);
}

/* ---- NO-6 stale activation ------------------------------------------------------------------- */

static void
activate(Fixture *f, GVariant *target)
{
  g_action_group_activate_action(G_ACTION_GROUP(f->app), GH_NOTIFIER_ACTION, target);
}

static void
test_no6_stale(void)
{
  Fixture f;
  fixture_up(&f, "sender", TRUE);
  GhConversation *a_room = open_room(&f, PEER[0], NULL);
  receive(&f, PEER[0], NULL, "for a");
  settle(&f);
  g_autoptr(GVariant) target_a = target_of(GH_NOTIFIER_ID_CONVERSATION_PREFIX "1");

  /* Current: the application comes up and shows the conversation. */
  activate(&f, target_a);
  g_assert_cmpuint(f.activations, ==, 1);
  g_assert_cmpuint(f.opened->len, ==, 1);
  g_assert_true(g_ptr_array_index(f.opened, 0) == a_room);
  g_assert_cmpuint(f.stale->len, ==, 0);

  /* Account B, with its own conversation 1. */
  gh_conversation_store_set_account(f.model, ACCOUNT_B, NULL, NULL, NULL);
  GhConversation *b_room = open_room(&f, PEER[0], NULL);
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  receive(&f, PEER[0], NULL, "for b");
  settle(&f);
  g_autoptr(GVariant) target_b = target_of(GH_NOTIFIER_ID_CONVERSATION_PREFIX "1");
  guint64 generation_a = 0, generation_b = 0;
  gint64 number_a = 0, number_b = 0;
  g_variant_get(target_a, "(tx)", &generation_a, &number_a);
  g_variant_get(target_b, "(tx)", &generation_b, &number_b);
  g_assert_cmpint(number_a, ==, number_b);
  g_assert_cmpuint(generation_a, !=, generation_b);

  /* A's notification never opens B's (or A's) thread. */
  activate(&f, target_a);
  g_assert_cmpuint(f.activations, ==, 2);
  g_assert_cmpuint(f.opened->len, ==, 1);
  g_assert_cmpuint(f.stale->len, ==, 1);
  g_autofree gchar *npub_a = npub_of(ACCOUNT_A, FALSE);
  g_assert_cmpstr(g_ptr_array_index(f.stale, 0), ==, npub_a);
  activate(&f, target_b);
  g_assert_cmpuint(f.opened->len, ==, 2);
  g_assert_true(g_ptr_array_index(f.opened, 1) == b_room);

  /* A conversation number this generation never gave out opens nothing. */
  activate(&f, g_variant_new("(tx)", generation_b, (gint64)99));
  g_assert_cmpuint(f.opened->len, ==, 2);
  g_assert_cmpuint(f.stale->len, ==, 1);

  /* A new process: every earlier target is stale, its account unknown. */
  g_object_run_dispose(G_OBJECT(f.notifier));
  g_object_unref(f.notifier);
  f.notifier = notifier_new(&f);
  activate(&f, target_b);
  g_assert_cmpuint(f.opened->len, ==, 2);
  g_assert_cmpuint(f.stale->len, ==, 2);
  g_assert_cmpstr(g_ptr_array_index(f.stale, 1), ==, "");
  fixture_down(&f);
}

/* ---- NO-7 mute storage ------------------------------------------------------------------------ */

static void
test_no7_mute_storage(void)
{
  Fixture f;
  fixture_up(&f, "preview", FALSE);
  g_autoptr(GError) error = NULL;
  guint8 raw[GH_STORE_KEY_SIZE];
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = g_random_int_range(0, 256);
  g_autoptr(GBytes) key = g_bytes_new(raw, sizeof raw);
  g_autofree gchar *store_id = g_uuid_string_random();
  GhStoreConfig config = { .account_pubkey = ACCOUNT_A, .clock = f.clock };
  GhStore *store = gh_store_open_with_key(&config, key, store_id, GH_STORE_OPEN_CREATE, &error);
  g_assert_no_error(error);
  f.conversations = gh_store_conversations_new(store);
  g_assert_true(gh_store_conversations_attach(f.conversations, f.model, 0, &error));
  g_assert_no_error(error);

  GhConversation *p = open_room(&f, PEER[0], NULL);
  const gchar *room = gh_conversation_get_room_id(p);
  g_assert_true(gh_store_conversations_set_muted_until(f.conversations, room,
                                                       GH_STORE_CONVERSATIONS_MUTED_ALWAYS,
                                                       &error));
  g_assert_no_error(error);
  receive(&f, PEER[0], NULL, "muted");
  assert_nothing_sent(&f);

  /* The mute is in the database; GSettings holds nothing of the
   * conversation. */
  GhStoreNotifyState state = { 0 };
  g_assert_true(gh_store_conversations_get_notify_state(f.conversations, room, &state, &error));
  g_assert_cmpint(state.muted_until, ==, GH_STORE_CONVERSATIONS_MUTED_ALWAYS);
  g_autoptr(GSettingsSchema) schema = NULL;
  g_object_get(f.settings, "settings-schema", &schema, NULL);
  g_auto(GStrv) keys = g_settings_schema_list_keys(schema);
  g_autoptr(GString) dump = g_string_new(NULL);
  for (guint i = 0; keys[i]; i++) {
    g_autoptr(GVariant) value = g_settings_get_value(f.settings, keys[i]);
    g_autofree gchar *printed = g_variant_print(value, FALSE);
    g_string_append_printf(dump, "%s=%s\n", keys[i], printed);
  }
  g_autofree gchar *peer_npub = npub_of(PEER[0], FALSE);
  g_autofree gchar *peer_head = g_strndup(peer_npub, 15);
  assert_absent(dump->str, room);
  assert_absent(dump->str, PEER[0]);
  assert_absent(dump->str, peer_head);
  g_assert_null(strstr(dump->str, "mute"));

  /* Unmuted in the store: notified again. */
  g_assert_true(gh_store_conversations_set_muted_until(f.conversations, room, 0, &error));
  gh_conversation_mark_read(p);
  receive(&f, PEER[0], NULL, "unmuted");
  settle(&f);
  g_assert_cmpstr(field(shown(GH_NOTIFIER_ID_CONVERSATION_PREFIX "1"), "body"), ==, "unmuted");

  /* Muted while shown: the next update reads the store and withdraws it. */
  g_assert_true(gh_store_conversations_set_muted_until(f.conversations, room,
    gh_clock_get_unix(f.clock) + 3600, &error));
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  receive(&f, PEER[0], NULL, "while muted");
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  assert_withdrawn(GH_NOTIFIER_ID_CONVERSATION_PREFIX "1");

  gh_store_conversations_close(f.conversations);
  gh_conversation_store_set_account(f.model, NULL, NULL, NULL, NULL);
  fixture_down(&f);
  gh_store_close(store);
}

static void
test_mixed_message_withdrawal(void)
{
  Fixture f;
  fixture_up(&f, "preview", FALSE);
  GError *error = NULL;
  GhStore *store = gh_store_open_ephemeral(ACCOUNT_A, f.clock, &error);
  g_assert_no_error(error);
  f.conversations = gh_store_conversations_new(store);
  g_assert_true(gh_store_conversations_attach(f.conversations, f.model, 0, &error));
  open_room(&f, PEER[0], PEER[1]);
  GhConversation *room = receive(&f, PEER[0], PEER[1], "remove this pending message");
  g_autoptr(GhMessage) remove = g_list_model_get_item(G_LIST_MODEL(room), 1);
  receive(&f, PEER[1], PEER[0], "keep this pending message");
  gh_notifier_withdraw_message(f.notifier, gh_message_get_rumor_id(remove));
  settle(&f);
  const gchar *id = GH_NOTIFIER_ID_CONVERSATION_PREFIX "1";
  g_assert_nonnull(strstr(field(shown(id), "body"), "keep this pending message"));
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 1);

  /* A new message becomes hidden between creation and the scheduled send.
   * Removing it must not re-alert the older retained member of the burst. */
  receive(&f, PEER[0], PEER[1], "secret pending message");
  g_assert_true(gh_store_exec(store,
    "INSERT INTO social_mutes(entry_key,tag_name,value,position,is_private) VALUES('word','word','secret',0,1)", &error));
  GhMessagePolicy *policy = gh_conversation_store_get_policy(f.model);
  g_assert_true(gh_message_policy_refresh(policy, &error));
  while (gh_message_policy_is_updating(policy)) {
    g_assert_null(gh_message_policy_get_error(policy));
    g_main_context_iteration(NULL, TRUE);
  }
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 1);
  g_assert_true(gh_store_exec(store, "DELETE FROM social_mutes", &error));
  g_assert_true(gh_message_policy_refresh(policy, &error));
  while (gh_message_policy_is_updating(policy)) g_main_context_iteration(NULL, TRUE);
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 1);
  receive(&f, PEER[1], PEER[0], "new visible message");
  settle(&f);
  g_assert_nonnull(strstr(field(shown(id), "body"), "new visible message"));
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 2);
  g_assert_true(gh_store_exec(store,
    "INSERT INTO social_mutes(entry_key,tag_name,value,position,is_private) VALUES('word','word','skip',0,1)", &error));
  g_assert_true(gh_message_policy_refresh(policy, &error));
  g_assert_true(gh_message_policy_is_updating(policy));
  gh_clock_fake_advance(f.clock, G_USEC_PER_SEC);
  receive(&f, PEER[1], PEER[0], "fresh during projection");
  while (gh_message_policy_is_updating(policy)) g_main_context_iteration(NULL, TRUE);
  advance_ms(&f, GH_NOTIFIER_UPDATE_INTERVAL_MS);
  g_assert_nonnull(strstr(field(shown(id), "body"), "fresh during projection"));
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 3);
  g_assert_no_error(error);
  gh_store_conversations_close(f.conversations);
  gh_conversation_store_set_account(f.model, NULL, NULL, NULL, NULL);
  fixture_down(&f);
  gh_store_close(store);
}

/* ---- NO-8 category and priority ------------------------------------------------------------- */

/* The category, as GLib's freedesktop backend hands it to a notification
 * server: category im.received, urgency normal (1), never critical. GLib
 * picks the backend once per process, so this runs in a child with its own
 * bus and fake. */
static void
no8_freedesktop(void)
{
  Fixture f;
  fixture_up(&f, "preview", TRUE);
  open_room(&f, PEER[0], NULL);
  receive(&f, PEER[0], NULL, "fdo");
  receive(&f, PEER[3], NULL, "fdo request");
  settle(&f);
  GPtrArray *notifies = fake_gtk_notifications_get_fdo_notifies(fake);
  g_assert_cmpuint(notifies->len, ==, 2);
  for (guint i = 0; i < notifies->len; i++) {
    g_autoptr(GVariant) hints = g_variant_get_child_value(g_ptr_array_index(notifies, i), 6);
    const gchar *category = NULL;
    guchar urgency = 0xff;
    g_assert_true(g_variant_lookup(hints, "category", "&s", &category));
    g_assert_cmpstr(category, ==, GH_NOTIFIER_CATEGORY);
    g_assert_true(g_variant_lookup(hints, "urgency", "y", &urgency));
    g_assert_cmpuint(urgency, ==, 1);
  }
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 0);
  fixture_down(&f);
}

static void
test_no8_category_priority(void)
{
  if (g_test_subprocess()) {
    no8_freedesktop();
    return;
  }
  static const gchar *const levels[] = { "hidden", "sender", "preview", "unknown-level" };
  for (guint l = 0; l < G_N_ELEMENTS(levels); l++) {
    Fixture f;
    fixture_up(&f, levels[l], TRUE);
    open_room(&f, PEER[0], NULL);
    receive(&f, PEER[0], NULL, CANARY);
    receive(&f, PEER[3], NULL, CANARY " request");
    settle(&f);
    g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), >=, 1);
    /* An unknown level counts as hidden. */
    if (l == 3 || l == 0) {
      g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 1);
      assert_identity_hidden(PEER[0]);
    }
    g_autofree gchar *dump = fake_gtk_notifications_dump(fake);
    assert_absent(dump, "urgent");
    assert_absent(dump, "'high'");
    fixture_down(&f); /* every payload: priority normal, no icon or buttons */
  }
  g_auto(GStrv) envp = g_environ_setenv(g_get_environ(), "GNOTIFICATION_BACKEND",
                                        "freedesktop", TRUE);
  g_test_trap_subprocess_with_envp(NULL, (const gchar *const *)envp, 0,
                                   G_TEST_SUBPROCESS_INHERIT_STDERR);
  g_test_trap_assert_passed();
}

/* ---- NO-11 the locked-store notice --------------------------------------------------------- */

static void
test_no11_locked_notice(void)
{
  Fixture f;
  fixture_up(&f, "preview", TRUE);
  gh_notifier_set_store_locked(f.notifier, TRUE);
  gh_notifier_set_store_locked(f.notifier, TRUE);
  sync_calls(&f);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 1);
  GVariant *n = shown(GH_NOTIFIER_ID_STORE_LOCKED);
  g_assert_cmpstr(field(n, "title"), ==, "Unlock to receive messages");
  /* Activating it only opens the application, whose window offers Unlock. */
  g_assert_null(field(n, "default-action"));
  assert_identity_hidden(PEER[0]);
  g_settings_set_boolean(f.settings, "notifications-enabled", FALSE);
  sync_calls(&f);
  assert_withdrawn(GH_NOTIFIER_ID_STORE_LOCKED);
  g_settings_set_boolean(f.settings, "notifications-enabled", TRUE);
  sync_calls(&f);
  g_assert_nonnull(shown(GH_NOTIFIER_ID_STORE_LOCKED));
  gh_notifier_set_store_locked(f.notifier, FALSE);
  sync_calls(&f);
  assert_withdrawn(GH_NOTIFIER_ID_STORE_LOCKED);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 2);
  fixture_down(&f);
}

/* NO-11 with the default settings (W14 review non-blocking #1): the notice
 * names nothing, so it shows while notifications-enabled is merely at its
 * default (off until onboarding asks, PD-9); message notifications stay
 * off. Only the user's own "off" keeps the notice back (charter §5.3 B4). */
static void
test_no11_default_settings(void)
{
  Fixture f;
  fixture_up(&f, "hidden", TRUE);
  g_settings_reset(f.settings, "notifications-enabled");
  g_autoptr(GVariant) user = g_settings_get_user_value(f.settings, "notifications-enabled");
  g_assert_null(user);
  g_assert_false(g_settings_get_boolean(f.settings, "notifications-enabled"));
  sync_calls(&f);
  guint before = fake_gtk_notifications_count(fake, TRUE, NULL);

  gh_notifier_set_store_locked(f.notifier, TRUE);
  sync_calls(&f);
  GVariant *n = shown(GH_NOTIFIER_ID_STORE_LOCKED);
  g_assert_nonnull(n);
  g_assert_cmpstr(field(n, "title"), ==, "Unlock to receive messages");
  g_assert_null(field(n, "default-action"));
  assert_identity_hidden(PEER[0]);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, before + 1);

  /* The user turns notifications off: withdrawn, and none while it stays off. */
  g_settings_set_boolean(f.settings, "notifications-enabled", FALSE);
  sync_calls(&f);
  assert_withdrawn(GH_NOTIFIER_ID_STORE_LOCKED);
  gh_notifier_set_store_locked(f.notifier, FALSE);
  gh_notifier_set_store_locked(f.notifier, TRUE);
  sync_calls(&f);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, before + 1);

  /* Back to the default: shown again. */
  g_settings_reset(f.settings, "notifications-enabled");
  sync_calls(&f);
  g_assert_nonnull(shown(GH_NOTIFIER_ID_STORE_LOCKED));
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, before + 2);
  gh_notifier_set_store_locked(f.notifier, FALSE);
  sync_calls(&f);
  assert_withdrawn(GH_NOTIFIER_ID_STORE_LOCKED);
  fixture_down(&f);
}

/* ---- --gui: the window glue ------------------------------------------------------------------ */

static gboolean
has_toast(GtkWidget *widget, const gchar *title, const gchar *button)
{
  gboolean title_seen = FALSE, button_seen = button == NULL;
  g_autoptr(GPtrArray) stack = g_ptr_array_new();
  g_ptr_array_add(stack, widget);
  while (stack->len) {
    GtkWidget *w = g_ptr_array_steal_index(stack, stack->len - 1);
    if (GTK_IS_LABEL(w) && g_strcmp0(gtk_label_get_label(GTK_LABEL(w)), title) == 0)
      title_seen = TRUE;
    if (button && GTK_IS_BUTTON(w) &&
        g_strcmp0(gtk_button_get_label(GTK_BUTTON(w)), button) == 0)
      button_seen = TRUE;
    for (GtkWidget *c = gtk_widget_get_first_child(w); c; c = gtk_widget_get_next_sibling(c))
      g_ptr_array_add(stack, c);
  }
  return title_seen && button_seen;
}

static void
spin(void)
{
  while (g_main_context_iteration(NULL, FALSE))
    ;
}

static void
test_gui_open_and_stale(void)
{
  Fixture f = { 0 };
  f.clock = gh_clock_new_fake(T0 * G_USEC_PER_SEC);
  f.settings = g_settings_new(APP_SCHEMA);
  f.app = g_application_new("org.nostr.GroundhogTest.NotifierGui", G_APPLICATION_DEFAULT_FLAGS);
  f.mutes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  f.opened = g_ptr_array_new_with_free_func(g_object_unref);
  f.stale = g_ptr_array_new_with_free_func(g_free);
  f.sounds = g_array_new(FALSE, FALSE, sizeof(gint64));
  f.model = gh_conversation_store_new();
  /* Notifications stay off (the default): nothing is sent from here. */
  f.notifier = notifier_new(&f);
  gh_conversation_store_set_account(f.model, ACCOUNT_A, NULL, NULL, NULL);
  GhConversation *accepted = open_room(&f, PEER[0], NULL);
  GhConversation *request = receive(&f, PEER[3], NULL, "request");
  GhWindow *window = gh_window_new(NULL);
  gh_conversation_list_attach(window, f.model, NULL);
  gh_notifier_attach_window(f.notifier, window);
  gtk_window_present(GTK_WINDOW(window));
  spin();
  GhSidebarPage *sidebar = gh_window_get_sidebar(window);

  /* Open: the conversation is selected and shown, from whichever list. */
  GhTestActiveSpan span;
  gh_test_active_span_begin(&span, GTK_WINDOW(window));
  g_signal_emit_by_name(f.notifier, "open-conversation", request);
  g_assert_true(gh_sidebar_page_get_selected(sidebar) == request);
  g_assert_true(gh_sidebar_page_get_show_requests(sidebar));
  g_assert_true(gh_window_get_content_visible(window));
  g_signal_emit_by_name(f.notifier, "open-conversation", accepted);
  g_assert_true(gh_sidebar_page_get_selected(sidebar) == accepted);
  g_assert_false(gh_sidebar_page_get_show_requests(sidebar));
  /* The notifier follows the shown conversation only while the window is
   * active (a display without a window manager may never activate it). */
  spin();
  gboolean active = FALSE;
  GhConversation *visible = gh_notifier_get_visible_conversation(f.notifier);
  if (gh_test_active_span_end(&span, &active))
    g_assert_true(visible == (active ? accepted : NULL));
  else /* activation changed meanwhile (nostrc-9g6e) */
    g_assert_true(visible == accepted || visible == NULL);

  /* Stale: the list, no thread, and the toast with Switch for a known
   * account. */
  g_autofree gchar *npub_b = npub_of(ACCOUNT_B, FALSE);
  g_signal_emit_by_name(f.notifier, "stale-activation", npub_b);
  spin();
  g_assert_null(gh_sidebar_page_get_selected(sidebar));
  g_assert_false(gh_sidebar_page_get_show_requests(sidebar));
  g_assert_null(gh_notifier_get_visible_conversation(f.notifier));
  g_assert_true(has_toast(GTK_WIDGET(gh_window_get_toasts(window)),
                          "That notification was for another account", "Switch"));

  /* The window gone, nothing is visible and the glue lets go. */
  gtk_window_destroy(GTK_WINDOW(window));
  spin();
  g_assert_null(gh_notifier_get_visible_conversation(f.notifier));
  g_signal_emit_by_name(f.notifier, "stale-activation", NULL);

  g_object_run_dispose(G_OBJECT(f.notifier));
  g_clear_object(&f.notifier);
  g_clear_object(&f.model);
  g_clear_object(&f.app);
  g_clear_object(&f.settings);
  g_hash_table_unref(f.mutes);
  g_ptr_array_unref(f.opened);
  g_ptr_array_unref(f.stale);
  g_array_unref(f.sounds);
  g_clear_pointer(&f.clock, gh_clock_unref);
}

/* Two runs (two CTest entries), as in test_background.c: the default on the
 * shared private bus without GTK, and --gui with a display and no private
 * bus. */
/* ---- calls (nostrc-mqrgk.7) ----------------------------------------------------- */

#if GH_NOTIFIER_CALLS
typedef struct {
  Fixture f;
  gchar *me, *peer, *stranger;
  GhNetSession *network;
  GhCallService *service;
  GhFakeCallMedia *media;
  GhConversation *room;
} CallFixture;

static void
calls_up(CallFixture *c, const gchar *level)
{
  memset(c, 0, sizeof *c);
  fixture_up(&c->f, level, FALSE);
  c->me = gh_test_pub(2);
  c->peer = gh_test_pub(1);
  c->stranger = gh_test_pub(3);
  gh_conversation_store_set_account(c->f.model, c->me, NULL, NULL, NULL);
  const gchar *peers[] = { c->peer, NULL };
  c->room = gh_conversation_store_open_room(c->f.model, peers, NULL);
  g_assert_false(gh_conversation_get_is_request(c->room));
  c->network = gh_net_session_new(NULL);
  c->service = gh_call_service_new(NULL, c->f.model, c->f.settings, c->network);
  gh_call_service_bind(c->service, c->me);
  gh_call_service_set_media_factory(c->service, gh_fake_call_media_factory, &c->media, NULL);
  gh_notifier_set_call_service(c->f.notifier, G_OBJECT(c->service));
  for (guint i = 0; i < 3; i++)
    g_assert_nonnull(g_action_map_lookup_action(G_ACTION_MAP(c->f.app),
      (const gchar *[]){ "call-answer", "call-answer-video", "call-decline" }[i]));
}

static void
calls_down(CallFixture *c)
{
  gh_call_service_stop(c->service);
  sync_calls(&c->f);
  /* Detaching removes the call actions and withdraws a ringing call. */
  gh_notifier_set_call_service(c->f.notifier, NULL);
  g_assert_null(g_action_map_lookup_action(G_ACTION_MAP(c->f.app), "call-answer"));
  g_assert_false(gh_notifier_get_ringing(c->f.notifier));
  fixture_down(&c->f);
  g_clear_object(&c->service);
  g_clear_object(&c->media);
  g_clear_object(&c->network);
  g_free(c->me); g_free(c->peer); g_free(c->stranger);
}

static const gchar *
offer(CallFixture *c, guint key, GhCallType type)
{
  static guint serial;
  static gchar id[40];
  g_snprintf(id, sizeof id, "423e4567-e89b-12d3-a456-42661%07u", ++serial);
  gint64 now = g_get_real_time() / G_USEC_PER_SEC;
  g_autofree gchar *author = gh_test_pub(key);
  NostrEvent *e = gh_call_event_new(author, c->me, id, NOSTR_KIND_CALL_OFFER, type,
                                    "v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\n", now);
  g_assert_cmpint(nostr_event_sign(e, gh_test_secret[key]), ==, 0);
  g_autofree gchar *json = nostr_event_serialize_compact(e);
  nostr_event_free(e);
  gh_call_service_receive(c->service, json, now);
  sync_calls(&c->f);
  return id;
}

static void
signal_call(CallFixture *c, guint key, const gchar *to, const gchar *id, int kind)
{
  gint64 now = g_get_real_time() / G_USEC_PER_SEC;
  g_autofree gchar *author = gh_test_pub(key);
  NostrEvent *e = gh_call_event_new(author, to, id, kind, GH_CALL_VOICE,
                                    "v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\n", now);
  g_assert_cmpint(nostr_event_sign(e, gh_test_secret[key]), ==, 0);
  g_autofree gchar *json = nostr_event_serialize_compact(e);
  nostr_event_free(e);
  gh_call_service_receive(c->service, json, now);
  sync_calls(&c->f);
}

static gchar *
call_id_of(const gchar *call_id)
{
  return g_strconcat(GH_NOTIFIER_ID_CALL_PREFIX, call_id, NULL);
}

/* The labels and actions of a notification's buttons. */
static gchar *
buttons_of(GVariant *notification)
{
  g_autoptr(GVariant) buttons = g_variant_lookup_value(notification, "buttons", G_VARIANT_TYPE("aa{sv}"));
  g_autoptr(GString) out = g_string_new(NULL);
  for (gsize i = 0; buttons && i < g_variant_n_children(buttons); i++) {
    g_autoptr(GVariant) b = g_variant_get_child_value(buttons, i);
    const gchar *label = NULL, *action = NULL;
    g_variant_lookup(b, "label", "&s", &label);
    g_variant_lookup(b, "action", "&s", &action);
    g_string_append_printf(out, "%s%s=%s", i ? "," : "", label, action);
  }
  return g_string_free(g_steal_pointer(&out), FALSE);
}

static gboolean
ringing(CallFixture *c)
{
  return gh_notifier_get_ringing(c->f.notifier);
}

static void
activate_call_action(CallFixture *c, const gchar *action, const gchar *call_id)
{
  g_action_group_activate_action(G_ACTION_GROUP(c->f.app), action, g_variant_new_string(call_id));
  sync_calls(&c->f);
}

/* One notification per offer, Answer/Decline that work with no window, and
 * hidden content names nobody. */
static void
test_calls_offer_hidden(void)
{
  CallFixture c;
  calls_up(&c, "hidden");
  const gchar *id = offer(&c, 1, GH_CALL_VOICE);
  g_autofree gchar *nid = call_id_of(id);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, 1);
  GVariant *n = shown(nid);
  g_assert_cmpstr(field(n, "title"), ==, "Incoming Call");
  g_assert_null(field(n, "body"));
  g_assert_cmpstr(field(n, "priority"), ==, "high");
  g_autofree gchar *buttons = buttons_of(n);
  g_assert_cmpstr(buttons, ==, "Decline=app.call-decline,Answer=app.call-answer");
  g_assert_true(ringing(&c));
  g_autofree gchar *npub = npub_of(c.peer, FALSE);
  g_autofree gchar *head = g_strndup(npub, 15);
  const gchar *const secrets[] = { c.peer, head, gh_conversation_get_title(c.room), NULL };
  assert_payloads_hide(secrets);

  /* Decline, with no window: the call ends, the notification and ringer go. */
  activate_call_action(&c, "call-decline", id);
  GhCall *call = gh_call_service_get_current(c.service);
  g_assert_cmpint(gh_call_get_end_reason(call), ==, GH_CALL_END_DECLINED);
  g_assert_null(shown(nid));
  g_assert_false(ringing(&c));
  g_assert_cmpuint(c.f.activations, ==, 0);

  /* Answer, with no window (background delivery): the application is
   * activated first, and the unhandled answer is the notifier's own. */
  id = offer(&c, 1, GH_CALL_VOICE);
  g_free(nid);
  nid = call_id_of(id);
  g_assert_nonnull(shown(nid));
  activate_call_action(&c, "call-answer", id);
  call = gh_call_service_get_current(c.service);
  g_assert_cmpuint(c.f.activations, ==, 1);
  g_assert_cmpint(gh_call_get_state(call), ==, GH_CALL_CONNECTING);
  g_assert_cmpuint(c.media->answers, ==, 1);
  g_assert_null(shown(nid));
  g_assert_false(ringing(&c));
  /* A stale button does nothing but withdraw. */
  activate_call_action(&c, "call-decline", id);
  g_assert_cmpint(gh_call_get_state(call), ==, GH_CALL_CONNECTING);
  calls_down(&c);
}

/* Sender level names an accepted caller; a video offer adds its button. */
static void
test_calls_sender_video(void)
{
  CallFixture c;
  calls_up(&c, "sender");
  const gchar *id = offer(&c, 1, GH_CALL_VIDEO);
  g_autofree gchar *nid = call_id_of(id);
  GVariant *n = shown(nid);
  g_assert_cmpstr(field(n, "title"), ==, "Incoming Video Call");
  g_autofree gchar *body = g_strdup_printf("%s is calling with video", gh_conversation_get_title(c.room));
  g_assert_cmpstr(field(n, "body"), ==, body);
  g_autofree gchar *buttons = buttons_of(n);
  g_assert_cmpstr(buttons, ==, "Decline=app.call-decline,Answer=app.call-answer,"
                               "Answer With Video=app.call-answer-video");
  /* A voice answer to a video offer needs a window's camera choice: an
   * unhandled one does not answer. */
  activate_call_action(&c, "call-answer", id);
  GhCall *call = gh_call_service_get_current(c.service);
  g_assert_cmpint(gh_call_get_state(call), ==, GH_CALL_RINGING);
  g_assert_nonnull(shown(nid));
  activate_call_action(&c, "call-answer-video", id);
  g_assert_cmpint(gh_call_get_state(call), ==, GH_CALL_CONNECTING);
  g_assert_null(shown(nid));
  calls_down(&c);
}

/* Hang-up, timeout and answered elsewhere all withdraw it and stop the
 * ringer; the first two leave a missed call. */
static void
test_calls_withdrawal(void)
{
  CallFixture c;
  calls_up(&c, "sender");
  /* The caller hangs up. */
  const gchar *id = offer(&c, 1, GH_CALL_VOICE);
  g_autofree gchar *nid = call_id_of(id);
  g_assert_true(ringing(&c));
  signal_call(&c, 1, c.me, id, NOSTR_KIND_CALL_HANGUP);
  g_assert_null(shown(nid));
  g_assert_false(ringing(&c));
  g_autofree gchar *missed = g_strconcat(GH_NOTIFIER_ID_MISSED_PREFIX, id, NULL);
  GVariant *m = shown(missed);
  g_assert_cmpstr(field(m, "title"), ==, "Missed Call");
  g_autofree gchar *from = g_strdup_printf("From %s", gh_conversation_get_title(c.room));
  g_assert_cmpstr(field(m, "body"), ==, from);
  g_variant_unref(target_of(missed)); /* opens the conversation */

  /* No answer within the ring timeout. */
  id = offer(&c, 1, GH_CALL_VOICE);
  g_free(nid);
  nid = call_id_of(id);
  gh_call_service_expire(c.service, g_get_real_time() / G_USEC_PER_SEC + 61);
  sync_calls(&c.f);
  g_assert_null(shown(nid));
  g_assert_false(ringing(&c));
  g_free(missed);
  missed = g_strconcat(GH_NOTIFIER_ID_MISSED_PREFIX, id, NULL);
  g_assert_nonnull(shown(missed));

  /* Answered on another device of this account (its self-addressed answer). */
  id = offer(&c, 1, GH_CALL_VOICE);
  g_free(nid);
  nid = call_id_of(id);
  signal_call(&c, 2, c.peer, id, NOSTR_KIND_CALL_ANSWER);
  g_assert_cmpint(gh_call_get_end_reason(gh_call_service_get_current(c.service)), ==,
                  GH_CALL_END_ELSEWHERE);
  g_assert_null(shown(nid));
  g_assert_false(ringing(&c));
  g_free(missed);
  missed = g_strconcat(GH_NOTIFIER_ID_MISSED_PREFIX, id, NULL);
  g_assert_null(shown(missed)); /* handled, not missed */

  /* Busy: a second offer while one rings is rejected and never shown
   * (from someone allowed to ring; a request would be a missed request). */
  g_settings_set_boolean(c.f.settings, "allow-calls-from-unaccepted", TRUE);
  id = offer(&c, 1, GH_CALL_VOICE);
  guint before = fake_gtk_notifications_count(fake, TRUE, NULL);
  offer(&c, 3, GH_CALL_VOICE);
  g_assert_cmpuint(fake_gtk_notifications_count(fake, TRUE, NULL), ==, before);
  g_settings_reset(c.f.settings, "allow-calls-from-unaccepted");
  calls_down(&c);
}

/* The ringer: at most GH_NOTIFIER_RING_SECONDS, never in Do Not Disturb. */
static void
test_calls_ringer(void)
{
  CallFixture c;
  calls_up(&c, "hidden");
  const gchar *id = offer(&c, 1, GH_CALL_VOICE);
  g_autofree gchar *nid = call_id_of(id);
  g_assert_true(ringing(&c));
  advance_ms(&c.f, (GH_NOTIFIER_RING_SECONDS - 1) * 1000);
  g_assert_true(ringing(&c));
  advance_ms(&c.f, 2000);
  g_assert_false(ringing(&c));
  g_assert_nonnull(shown(nid)); /* still ringing on screen until the call ends */
  g_assert_cmpuint(c.f.ringer->len, ==, 2);
  gh_call_service_decline(c.service);
  sync_calls(&c.f);

  c.f.dnd = TRUE;
  id = offer(&c, 1, GH_CALL_VOICE);
  g_free(nid);
  nid = call_id_of(id);
  g_assert_nonnull(shown(nid));
  g_assert_false(ringing(&c));
  g_assert_cmpuint(c.f.ringer->len, ==, 2);
  calls_down(&c);
}

/* A message request does not ring: one missed call that names nobody. */
static void
test_calls_request(void)
{
  CallFixture c;
  calls_up(&c, "sender");
  const gchar *id = offer(&c, 3, GH_CALL_VOICE);
  g_autofree gchar *nid = call_id_of(id);
  g_autofree gchar *missed = g_strconcat(GH_NOTIFIER_ID_MISSED_PREFIX, id, NULL);
  g_assert_null(shown(nid));
  g_assert_false(ringing(&c));
  GVariant *m = shown(missed);
  g_assert_cmpstr(field(m, "title"), ==, "Missed Call");
  g_assert_cmpstr(field(m, "body"), ==, "From a message request");
  g_assert_null(field(m, "default-action"));
  g_autofree gchar *npub = npub_of(c.stranger, FALSE);
  g_autofree gchar *head = g_strndup(npub, 15);
  const gchar *const secrets[] = { c.stranger, head, NULL };
  assert_payloads_hide(secrets);
  /* The account switch withdraws missed calls with the rest. */
  gh_conversation_store_set_account(c.f.model, NULL, NULL, NULL, NULL);
  sync_calls(&c.f);
  g_assert_null(shown(missed));
  calls_down(&c);
}
#endif

int
main(int argc, char **argv)
{
  gboolean gui_mode = argc > 1 && g_str_equal(argv[1], "--gui");
  if (gui_mode) {
    argv[1] = argv[0];
    argv++;
    argc--;
  }
  g_setenv("GTK_A11Y", "none", TRUE);
  /* GLib's GTK backend: what a GNOME desktop receives. */
  g_setenv("GNOTIFICATION_BACKEND", "gtk", FALSE); /* NO-8's child chooses its own */
  gboolean gui_available = FALSE;
  if (gui_mode) {
#ifdef __APPLE__
    /* CLI test runners may not own a macOS WindowServer session. */
    gboolean display = g_strcmp0(g_getenv("GROUNDHOG_RUN_GUI_SMOKE"), "1") == 0;
#else
    gboolean display = (g_getenv("DISPLAY") && *g_getenv("DISPLAY")) ||
                       (g_getenv("WAYLAND_DISPLAY") && *g_getenv("WAYLAND_DISPLAY"));
#endif
    /* Before g_test_init(), as the other GUI tests: a host theme's parser
     * warnings are not this test's. */
    gui_available = display && gtk_init_check();
    if (gui_available) {
      adw_init();
      groundhog_register_resource();
      g_object_set(gtk_settings_get_default(), "gtk-enable-animations", FALSE, NULL);
    }
  }
  /* The store (NO-7) writes under private XDG directories. The GUI run
   * writes nothing and keeps the system's: isolated XDG_DATA_DIRS would hide
   * the MIME database that icon loading needs. */
  if (gui_mode)
    g_test_init(&argc, &argv, NULL);
  else
    g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);
  nostrc_test_tolerate_gdk_frame_warning();
  ACCOUNT_A = hex_of("account-a");
  ACCOUNT_B = hex_of("account-b");
  for (guint i = 0; i < G_N_ELEMENTS(PEER); i++) {
    g_autofree gchar *seed = g_strdup_printf("peer-%u", i);
    PEER[i] = hex_of(seed);
  }
  int status;
  if (gui_mode) {
    if (!gui_available) {
      g_printerr("Groundhog notifier GUI tests skipped: no graphical display\n");
      status = 77;
      goto out;
    }
    g_test_add_func("/groundhog/notifier-gui/open-and-stale", test_gui_open_and_stale);
    status = g_test_run();
    goto out;
  }
  if (!nostrc_test_bus_available()) {
    g_printerr("Groundhog notifier tests skipped: no dbus-daemon\n");
    status = 77;
    goto out;
  }
  bus = nostrc_test_bus_new(NOSTRC_TEST_BUS_FLAGS_NONE);
#ifdef GH_TEST_NOTIFY_DAEMON
  nostrc_test_bus_add_service_dir(bus, GH_TEST_NOTIFY_SERVICES);
#endif
  nostrc_test_bus_up(bus);
  fake = fake_gtk_notifications_new(nostrc_test_bus_connect(bus));
  nostrc_test_bus_add_func("/groundhog/notifier/no1-hidden", test_no1_hidden);
  nostrc_test_bus_add_func("/groundhog/notifier/buzz-workflow", test_buzz_workflow_notifications);
  nostrc_test_bus_add_func("/groundhog/notifier/no1-sender", test_no1_sender);
  nostrc_test_bus_add_func("/groundhog/notifier/no1-preview", test_no1_preview);
  nostrc_test_bus_add_func("/groundhog/notifier/no1-shared-note", test_no1_shared_note);
  nostrc_test_bus_add_func("/groundhog/notifier/no2-forced-hidden", test_no2_forced_hidden);
  nostrc_test_bus_add_func("/groundhog/notifier/no3-suppression", test_no3_suppression);
  nostrc_test_bus_add_func("/groundhog/notifier/no4-burst", test_no4_burst);
  nostrc_test_bus_add_func("/groundhog/notifier/no4-one-turn", test_no4_one_turn);
#ifdef GH_TEST_NOTIFY_DAEMON
  nostrc_test_bus_add_func("/groundhog/notifier/daemon-handoff", test_daemon_handoff);
#endif
  nostrc_test_bus_add_func("/groundhog/notifier/no5-withdrawal", test_no5_withdrawal);
  nostrc_test_bus_add_func("/groundhog/notifier/no6-stale", test_no6_stale);
  nostrc_test_bus_add_func("/groundhog/notifier/no7-mute-storage", test_no7_mute_storage);
  nostrc_test_bus_add_func("/groundhog/notifier/mixed-message-withdrawal-no-replay", test_mixed_message_withdrawal);
  nostrc_test_bus_add_func("/groundhog/notifier/no8-category-priority",
                           test_no8_category_priority);
  nostrc_test_bus_add_func("/groundhog/notifier/no11-locked-notice", test_no11_locked_notice);
  nostrc_test_bus_add_func("/groundhog/notifier/no11-default-settings",
                           test_no11_default_settings);
  nostrc_test_bus_add_func("/groundhog/notifier/read-by-arrival", test_read_by_arrival);
  nostrc_test_bus_add_func("/groundhog/notifier/backfill", test_backfill);
#if GH_NOTIFIER_CALLS
  nostrc_test_bus_add_func("/groundhog/notifier/calls-offer-hidden", test_calls_offer_hidden);
  nostrc_test_bus_add_func("/groundhog/notifier/calls-sender-video", test_calls_sender_video);
  nostrc_test_bus_add_func("/groundhog/notifier/calls-withdrawal", test_calls_withdrawal);
  nostrc_test_bus_add_func("/groundhog/notifier/calls-ringer", test_calls_ringer);
  nostrc_test_bus_add_func("/groundhog/notifier/calls-request", test_calls_request);
#endif
  status = g_test_run();
  fake_gtk_notifications_free(fake);
  nostrc_test_bus_down(bus);
out:
  g_free(ACCOUNT_A);
  g_free(ACCOUNT_B);
  for (guint i = 0; i < G_N_ELEMENTS(PEER); i++)
    g_free(PEER[i]);
  return status;
}
