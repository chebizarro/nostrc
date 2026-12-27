#include "gh-public-note-post.h"
#include "gh-emoji.h"
#include "gh-relay-publish.h"
#include <nostr-event.h>
#include <nostr-gobject-1.0/nostr_relay.h>
#include <nostr-keys.h>
#include <nostr-tag.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef GH_HAVE_PUBLIC_POST_DIALOG_TESTS
#include "gh-public-post-dialog.h"
#include "gh-test-dialog.h"
#include "gh-test-signer.h"
#include "wire-relay.h"
#include "nostrc-test-gdk-frame.h"
#include <nostr-kinds.h>
#include <nostr/nip19/nip19.h>
#endif

static const gchar author_secret[] =
  "0000000000000000000000000000000000000000000000000000000000000001";
static const gchar account_secret[] =
  "0000000000000000000000000000000000000000000000000000000000000002";

typedef struct { gchar *url; gchar *event_json; } RecordingPublish;

static gpointer
record_open(GhRelayPublish *publish, const gchar *url, const gchar *event_json,
            gpointer data, GError **error)
{
  (void)publish;
  (void)error;
  RecordingPublish *record = data;
  record->url = g_strdup(url);
  record->event_json = g_strdup(event_json);
  return record;
}

static void
record_close(gpointer handle, gpointer data)
{
  g_assert_true(handle == data);
}

static const GhRelayPublishTransport recording_transport = { record_open, record_close };

static gchar *
original_json(gint kind)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, kind);
  nostr_event_set_created_at(event, 1700000000);
  nostr_event_set_content(event, "A verified public note");
  NostrTags *tags = nostr_tags_new(0);
  if (kind == 30000) nostr_tags_append(tags, nostr_tag_new("d", "demo", NULL));
  nostr_event_set_tags(event, tags);
  g_assert_cmpint(nostr_event_sign(event, author_secret), ==, 0);
  char *raw = nostr_event_serialize_compact(event);
  gchar *json = g_strdup(raw);
  free(raw);
  nostr_event_free(event);
  return json;
}

static void
test_repost_quote_snapshot(void)
{
  /* Groundhog and the portable template parser must use one GNostrRelay GType. */
  GType relay_type = gnostr_relay_get_type();
  g_assert_cmpuint(g_type_from_name("GNostrRelay"), ==, relay_type);
  g_autofree gchar *json = original_json(1);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhPublicNote) note = gh_public_note_from_signed_json(json, &error);
  g_assert_no_error(error);
  g_assert_nonnull(note);
  GnNostrReference ref = { .type = GN_NOSTR_REFERENCE_EVENT,
    .id = note->id, .author = note->pubkey, .kind = 1 };
  g_autofree gchar *account = nostr_key_get_public(account_secret);
  const gchar *write[] = { "wss://nos.lol", "wss://relay.nostr.band", NULL };
  g_autoptr(GhPublicPostSnapshot) repost = gh_public_post_snapshot_new(
    note, &ref, FALSE, NULL, account, 1700000001, write, &error);
  g_assert_no_error(error);
  g_assert_nonnull(repost);
  g_assert_cmpuint(g_strv_length(repost->write_relays), ==, 2);
  NostrEvent *event = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_unsigned(event, repost->unsigned_json, NULL),
                  ==, NOSTR_EVENT_VALIDATION_OK);
  g_assert_cmpint(nostr_event_get_kind(event), ==, 6);
  g_assert_cmpstr(nostr_event_get_content(event), ==, json);
  g_assert_cmpstr(nostr_event_get_pubkey(event), ==, account);
  g_assert_cmpint(nostr_event_get_created_at(event), ==, 1700000001);
  const NostrTags *tags = nostr_event_get_tags(event);
  g_assert_cmpstr(nostr_tag_get(nostr_tags_get(tags, 0), 0), ==, "e");
  g_assert_cmpstr(nostr_tag_get(nostr_tags_get(tags, 0), 1), ==, note->id);
  g_assert_cmpstr(nostr_tag_get(nostr_tags_get(tags, 1), 0), ==, "p");
  g_assert_cmpint(nostr_event_sign(event, account_secret), ==, 0);
  g_assert_cmpint(nostr_event_validate(event, NULL), ==, NOSTR_EVENT_VALIDATION_OK);
  char *signed_raw = nostr_event_serialize_compact(event);
  g_assert_true(gh_public_post_snapshot_matches_signed(repost, signed_raw, &error));
  g_assert_no_error(error);
  RecordingPublish record = {0};
  GhRelayPublish *publish = gh_relay_publish_new_with_transport(7, signed_raw,
    &recording_transport, &record, NULL, NULL, NULL, &error);
  g_assert_no_error(error);
  g_assert_nonnull(publish);
  g_assert_true(gh_relay_publish_add_url(publish, repost->write_relays[0], &error));
  g_assert_no_error(error);
  g_assert_true(gh_relay_publish_start(publish, &error));
  g_assert_no_error(error);
  g_assert_cmpstr(record.url, ==, repost->write_relays[0]);
  g_assert_cmpstr(record.event_json, ==, signed_raw);
  g_assert_true(gh_public_post_snapshot_matches_signed(repost, record.event_json, &error));
  g_assert_no_error(error);
  gh_relay_publish_cancel(publish);
  gh_relay_publish_unref(publish);
  g_free(record.url);
  g_free(record.event_json);
  free(signed_raw);
  nostr_event_free(event);

  g_autoptr(GhPublicPostSnapshot) quote = gh_public_post_snapshot_new(
    note, &ref, TRUE, "Worth reading", account, 1700000002, write, &error);
  g_assert_no_error(error);
  g_assert_nonnull(quote);
  event = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_unsigned(event, quote->unsigned_json, NULL),
                  ==, NOSTR_EVENT_VALIDATION_OK);
  g_assert_cmpint(nostr_event_get_kind(event), ==, 1);
  g_assert_true(g_str_has_prefix(nostr_event_get_content(event), "Worth reading\n\nnostr:nevent1"));
  tags = nostr_event_get_tags(event);
  g_assert_cmpstr(nostr_tag_get(nostr_tags_get(tags, 0), 0), ==, "q");
  g_assert_cmpstr(nostr_tag_get(nostr_tags_get(tags, 0), 1), ==, note->id);
  nostr_event_free(event);
  g_autoptr(GPtrArray) emoji_tags = gh_emoji_tags_new();
  const gchar *emoji_tag[] = { "emoji", "test-face", "https://example.com/face.png", NULL };
  g_ptr_array_add(emoji_tags, g_strdupv((gchar **)emoji_tag));
  g_autoptr(GhPublicPostSnapshot) custom = gh_public_post_snapshot_new_with_tags(
    note, &ref, TRUE, "Worth reading :test-face:", account, 1700000003, write, emoji_tags, &error);
  g_assert_no_error(error); g_assert_nonnull(custom);
  g_autoptr(GPtrArray) actual = gh_emoji_parse(custom->unsigned_json);
  g_assert_cmpuint(actual->len, ==, 1);
  g_assert_cmpstr(((gchar **)g_ptr_array_index(actual, 0))[2], ==, emoji_tag[2]);
  g_assert_cmpuint(gnostr_relay_get_type(), ==, relay_type);
  g_assert_cmpuint(g_type_from_name("GNostrRelay"), ==, relay_type);
}

static void
test_address_repost_and_signer_mismatch(void)
{
  g_autofree gchar *json = original_json(30000);
  g_autoptr(GhPublicNote) note = gh_public_note_from_signed_json(json, NULL);
  g_assert_cmpstr(note->dtag, ==, "demo");
  GnNostrReference ref = { .type = GN_NOSTR_REFERENCE_ADDRESS,
    .id = "demo", .author = note->pubkey, .kind = 30000 };
  g_autofree gchar *account = nostr_key_get_public(account_secret);
  const gchar *write[] = { "wss://nos.lol", NULL };
  g_autoptr(GError) error = NULL;
  g_autoptr(GhPublicPostSnapshot) repost = gh_public_post_snapshot_new(
    note, &ref, FALSE, NULL, account, 1700000001, write, &error);
  g_assert_no_error(error);
  g_assert_nonnull(repost);
  NostrEvent *event = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_unsigned(event, repost->unsigned_json, NULL),
                  ==, NOSTR_EVENT_VALIDATION_OK);
  g_assert_cmpint(nostr_event_get_kind(event), ==, 16);
  const NostrTags *tags = nostr_event_get_tags(event);
  g_assert_cmpstr(nostr_tag_get(nostr_tags_get(tags, 0), 0), ==, "a");
  g_assert_cmpstr(nostr_tag_get(nostr_tags_get(tags, 0), 1), ==,
    "30000:79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798:demo");
  g_autoptr(GhPublicPostSnapshot) quote = gh_public_post_snapshot_new(
    note, &ref, TRUE, "Addressable event", account, 1700000002, write, &error);
  g_assert_no_error(error);
  NostrEvent *quoted = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_unsigned(quoted, quote->unsigned_json, NULL),
                  ==, NOSTR_EVENT_VALIDATION_OK);
  g_assert_cmpstr(nostr_tag_get(nostr_tags_get(nostr_event_get_tags(quoted), 0), 0), ==, "q");
  g_assert_cmpstr(nostr_tag_get(nostr_tags_get(nostr_event_get_tags(quoted), 0), 1), ==, note->id);
  g_assert_nonnull(strstr(nostr_event_get_content(quoted), "nostr:nevent1"));
  nostr_event_free(quoted);
  nostr_event_set_content(event, "Signer changed the reviewed content");
  g_assert_cmpint(nostr_event_sign(event, account_secret), ==, 0);
  char *wrong = nostr_event_serialize_compact(event);
  g_assert_false(gh_public_post_snapshot_matches_signed(repost, wrong, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
  g_clear_error(&error);
  free(wrong);
  nostr_event_free(event);
  ref.id = "other";
  g_assert_null(gh_public_post_snapshot_new(note, &ref, FALSE, NULL, account,
                                             1700000001, write, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
}

static void
test_private_seal_rejected(void)
{
  g_autofree gchar *json = original_json(13);
  g_autoptr(GError) error = NULL;
  g_assert_null(gh_public_note_from_signed_json(json, &error));
  g_assert_error(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID);
}

static void
test_local_store_resolution(void)
{
  g_autofree gchar *account = nostr_key_get_public(account_secret);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *dir = g_dir_make_tmp("groundhog-public-note-XXXXXX", &error);
  g_assert_no_error(error);
  guint8 raw_key[GH_STORE_KEY_SIZE] = { 0x42 };
  g_autoptr(GBytes) key = g_bytes_new(raw_key, sizeof(raw_key));
  g_autofree gchar *store_id = g_uuid_string_random();
  GhStoreConfig config = { .data_dir = dir, .account_pubkey = account };
  GhStore *store = gh_store_open_with_key(&config, key, store_id,
                                          GH_STORE_OPEN_CREATE, &error);
  g_assert_no_error(error);
  g_assert_nonnull(store);
  g_autofree gchar *json = original_json(1);
  g_autoptr(GhPublicNote) note = gh_public_note_from_signed_json(json, &error);
  g_assert_no_error(error);
  g_assert_true(gh_store_public_note_put(store, note, &error));
  g_assert_no_error(error);
  g_autoptr(GPtrArray) loaded = gh_store_public_notes_load(store, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(loaded->len, ==, 1);
  GhPublicNote *restored = g_ptr_array_index(loaded, 0);
  g_assert_cmpstr(restored->id, ==, note->id);
  g_assert_cmpstr(restored->event_json, ==, json);
  gh_store_close(store);
  store = gh_store_open_with_key(&config, key, store_id, GH_STORE_OPEN_NONE, &error);
  g_assert_no_error(error);
  g_assert_nonnull(store);
  g_autoptr(GPtrArray) restored_after_reopen = gh_store_public_notes_load(store, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(restored_after_reopen->len, ==, 1);
  restored = g_ptr_array_index(restored_after_reopen, 0);
  g_assert_cmpstr(restored->id, ==, note->id);
  g_assert_true(gh_store_forget(store, NULL, &error));
  g_assert_no_error(error);
  g_autofree gchar *accounts_dir = g_build_filename(dir, "groundhog", "accounts", NULL);
  g_autofree gchar *groundhog_dir = g_build_filename(dir, "groundhog", NULL);
  g_assert_cmpint(g_rmdir(accounts_dir), ==, 0);
  g_assert_cmpint(g_rmdir(groundhog_dir), ==, 0);
  g_assert_cmpint(g_rmdir(dir), ==, 0);
}

static void
test_no_write_relays(void)
{
  g_autofree gchar *json = original_json(1);
  g_autoptr(GhPublicNote) note = gh_public_note_from_signed_json(json, NULL);
  GnNostrReference ref = { .type = GN_NOSTR_REFERENCE_EVENT, .id = note->id };
  g_autofree gchar *account = nostr_key_get_public(account_secret);
  g_autoptr(GError) error = NULL;
  g_assert_null(gh_public_post_snapshot_new(note, &ref, FALSE, NULL, account,
                                             1700000001, NULL, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED);
}

#ifdef GH_HAVE_PUBLIC_POST_DIALOG_TESTS
typedef enum { CANCEL, SWITCH, DENY, ACCEPT, MIXED } PostOutcome;
static GhTestBus post_bus;

static GPtrArray *
post_identities(gpointer data, GError **error)
{
  GhTestSigner *signer = data;
  (void)error;
  GPtrArray *result = g_ptr_array_new_with_free_func((GDestroyNotify)gh_identity_info_free);
  for (guint i = 1; i <= 2; i++) {
    GhIdentityInfo *id = g_new0(GhIdentityInfo, 1);
    id->npub = g_strdup(signer->npubs[i]);
    g_ptr_array_add(result, id);
  }
  return result;
}

static gboolean
post_account_active(gpointer accounts)
{
  return gh_account_controller_get_state(accounts) == GH_ACCOUNT_STATE_ACTIVE;
}

static gboolean
post_relays_ready(gpointer relays)
{
  return gh_account_relays_get_state(relays) == GH_ACCOUNT_RELAYS_COMPLETE;
}

static gboolean
post_signer_held(gpointer data)
{
  return ((GhTestSigner *)data)->held->len == 1;
}

typedef struct { GtkLabel *label; const gchar *prefix; } PostStatus;

static gboolean
post_status_is(gpointer data)
{
  PostStatus *status = data;
  return g_str_has_prefix(gtk_label_get_text(status->label), status->prefix);
}

static GtkWidget *
find_post_button(GtkWidget *widget, const gchar *label)
{
  if (GTK_IS_BUTTON(widget) && g_strcmp0(gtk_button_get_label(GTK_BUTTON(widget)), label) == 0)
    return widget;
  for (GtkWidget *child = gtk_widget_get_first_child(widget); child;
       child = gtk_widget_get_next_sibling(child)) {
    GtkWidget *found = find_post_button(child, label);
    if (found)
      return found;
  }
  return NULL;
}

static void
test_public_post_dialog(gconstpointer data)
{
  PostOutcome outcome = GPOINTER_TO_INT(data);
  WireRelay discovery = { .serve = TRUE };
  WireRelay first = { .serve = TRUE };
  WireRelay second = { .serve = TRUE, .refuse_events = outcome == MIXED };
  relay_init(&discovery);
  relay_init(&first);
  relay_init(&second);

  GhTestSigner signer = { 0 };
  gh_test_signer_up(&post_bus, &signer);
  g_autoptr(GSettings) settings = g_settings_new("org.nostr.Groundhog");
  g_settings_set_string(settings, "signer-method", "auto");
  g_settings_set_string(settings, "current-npub", signer.npubs[1]);
  const gchar *discovery_urls[] = { discovery.url, NULL };
  g_settings_set_strv(settings, "discovery-relays", discovery_urls);

  NostrEvent *list = nostr_event_new();
  nostr_event_set_kind(list, NOSTR_KIND_RELAY_LIST_METADATA);
  nostr_event_set_created_at(list, g_get_real_time() / G_USEC_PER_SEC - 1);
  nostr_event_set_content(list, "");
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("r", first.url, "write", NULL));
  nostr_tags_append(tags, nostr_tag_new("r", second.url, "write", NULL));
  nostr_event_set_tags(list, tags);
  g_assert_cmpint(nostr_event_sign(list, gh_test_secret[1]), ==, 0);
  char *list_json = nostr_event_serialize_compact(list);
  wire_relay_inject(&discovery, list_json);
  free(list_json);
  nostr_event_free(list);

  GhAccountController *accounts =
    gh_account_controller_new_full(settings, post_bus.client, post_identities, &signer);
  gh_test_spin_until(post_account_active, accounts);
  GhAccountRelays *relays = gh_account_relays_new(accounts, settings, NULL, NULL);
  gh_test_spin_until(post_relays_ready, relays);
  const gchar *const *writes = gh_account_relays_get_write_relays(relays);
  g_assert_nonnull(writes);
  g_assert_cmpuint(g_strv_length((gchar **)writes), ==, 2);

  g_autofree gchar *json = original_json(1);
  g_autoptr(GhPublicNote) original = gh_public_note_from_signed_json(json, NULL);
  g_assert_nonnull(original);
  uint8_t id[32];
  g_assert_true(nostr_hex2bin(id, original->id, sizeof id));
  char *note = NULL;
  g_assert_cmpint(nostr_nip19_encode_note(id, &note), ==, 0);
  g_assert_nonnull(note);
  g_autofree gchar *uri = g_strconcat("nostr:", note, NULL);
  free(note);

  GtkWindow *window = GTK_WINDOW(adw_window_new());
  gtk_window_set_default_size(window, 800, 650);
  gtk_window_present(window);
  gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
  AdwDialog *dialog = gh_public_post_dialog_new(accounts, relays, original, uri, FALSE);
  g_assert_nonnull(dialog);
  gpointer weak_dialog = dialog;
  g_object_add_weak_pointer(G_OBJECT(dialog), &weak_dialog);
  adw_dialog_present(dialog, GTK_WIDGET(window));
  gh_test_spin_until(gh_test_dialog_shown, dialog);
  GtkWidget *box = adw_toolbar_view_get_content(ADW_TOOLBAR_VIEW(adw_dialog_get_child(dialog)));
  GtkWidget *status = gtk_widget_get_last_child(box);
  GtkWidget *review_button = gtk_widget_get_prev_sibling(status);
  g_assert_true(GTK_IS_LABEL(status));
  g_assert_true(GTK_IS_BUTTON(review_button));
  g_assert_true(gtk_widget_is_sensitive(review_button));
  g_signal_emit_by_name(review_button, "clicked");
  AdwDialog *review = adw_window_get_visible_dialog(ADW_WINDOW(window));
  g_assert_true(ADW_IS_ALERT_DIALOG(review));
  gh_test_spin_until(gh_test_dialog_shown, review);
  signer.hold = TRUE;
  GtkWidget *publish_button = find_post_button(GTK_WIDGET(review), "Publish Publicly");
  g_assert_nonnull(publish_button);
  g_assert_true(gtk_widget_get_mapped(publish_button));
  g_signal_emit_by_name(publish_button, "clicked");
  gh_test_spin_until(post_signer_held, &signer);
  GDBusMethodInvocation *pending = g_ptr_array_index(signer.held, 0);
  g_assert_cmpstr(g_dbus_method_invocation_get_method_name(pending), ==, "SignEvent");
  g_assert_cmpuint(first.events + second.events, ==, 0);

  if (outcome == CANCEL) {
    g_assert_true(adw_dialog_close(dialog));
  } else if (outcome == SWITCH) {
    g_autoptr(GError) error = NULL;
    g_assert_true(gh_account_controller_select(accounts, signer.npubs[2], &error));
    g_assert_no_error(error);
    g_assert_cmpstr(gh_account_controller_get_active_npub(accounts), ==, signer.npubs[2]);
    g_assert_true(g_str_has_prefix(gtk_label_get_text(GTK_LABEL(status)), "The account changed."));
  } else if (outcome == DENY) {
    signer.deny = TRUE;
  }
  signer.hold = FALSE;
  gh_test_signer_release_one(&signer);

  if (outcome >= DENY) {
    const gchar *expected = outcome == DENY ? "Signer approval denied"
      : outcome == ACCEPT ? "Public post accepted by 2 of 2 selected relays."
      : "Public post accepted by 1 of 2 selected relays; 1 rejected it and 0 did not confirm.";
    PostStatus wait = { GTK_LABEL(status), expected };
    gh_test_spin_until(post_status_is, &wait);
    g_assert_true(adw_dialog_close(dialog));
  } else if (outcome == SWITCH) {
    GhTestSenders switched = { &post_bus, &signer };
    gh_test_spin_until(gh_test_signer_senders_closed, &switched);
    g_assert_true(g_str_has_prefix(gtk_label_get_text(GTK_LABEL(status)), "The account changed."));
    g_assert_true(adw_dialog_close(dialog));
  }
  /* The dialog's asynchronous signing callback owns a reference. Wait for
   * that callback and the host to release it before inspecting the fixture. */
  gh_test_spin_until(gh_test_is_null, &weak_dialog);
  g_assert_cmpuint(first.events, ==, outcome >= ACCEPT ? 1 : 0);
  g_assert_cmpuint(second.events, ==, outcome == ACCEPT ? 1 : 0);
  g_assert_cmpuint(second.refused_events, ==, outcome == MIXED ? 1 : 0);
  if (outcome < ACCEPT) {
    g_assert_cmpuint(first.connections->len + second.connections->len +
                     first.closed_sockets + second.closed_sockets, ==, 0);
  }
  gtk_window_destroy(window);
  gh_test_release(relays);
  gh_test_release(accounts);
  GhTestSenders senders = { &post_bus, &signer };
  gh_test_spin_until(gh_test_signer_senders_closed, &senders);
  gh_test_signer_down(&post_bus, &signer);
  relay_clear(&second);
  relay_clear(&first);
  relay_clear(&discovery);
}

static int
run_dialog_tests(int argc, char **argv)
{
  g_setenv("GTK_A11Y", "none", TRUE);
  if (!gtk_init_check() || !nostrc_test_bus_available()) {
    g_printerr("Public-post dialog tests require a graphical display and dbus-daemon\n");
    return 77;
  }
  adw_init();
  g_object_set(gtk_settings_get_default(), "gtk-enable-animations", FALSE, NULL);
  g_test_init(&argc, &argv, NULL);
  nostrc_test_tolerate_gdk_frame_warning();
  gh_test_bus_up_beside_gtk(&post_bus);
  g_test_add_data_func("/groundhog/public-post-dialog/cancel", GINT_TO_POINTER(CANCEL), test_public_post_dialog);
  g_test_add_data_func("/groundhog/public-post-dialog/account-switch", GINT_TO_POINTER(SWITCH), test_public_post_dialog);
  g_test_add_data_func("/groundhog/public-post-dialog/signer-denied", GINT_TO_POINTER(DENY), test_public_post_dialog);
  g_test_add_data_func("/groundhog/public-post-dialog/all-accepted", GINT_TO_POINTER(ACCEPT), test_public_post_dialog);
  g_test_add_data_func("/groundhog/public-post-dialog/mixed-ok", GINT_TO_POINTER(MIXED), test_public_post_dialog);
  int result = g_test_run();
  gh_test_bus_down(&post_bus);
  return result;
}
#endif

int
main(int argc, char **argv)
{
#ifdef GH_HAVE_PUBLIC_POST_DIALOG_TESTS
  if (argc > 1 && g_str_equal(argv[1], "--gui")) {
    argv[1] = argv[0];
    return run_dialog_tests(argc - 1, argv + 1);
  }
#endif
  g_test_init(&argc, &argv, NULL);
  g_test_add_func("/groundhog/public-post/repost-quote-snapshot", test_repost_quote_snapshot);
  g_test_add_func("/groundhog/public-post/no-write-relays", test_no_write_relays);
  g_test_add_func("/groundhog/public-post/address-repost-signer", test_address_repost_and_signer_mismatch);
  g_test_add_func("/groundhog/public-post/local-store", test_local_store_resolution);
  g_test_add_func("/groundhog/public-post/private-seal-rejected", test_private_seal_rejected);
  return g_test_run();
}
