/* SPDX-License-Identifier: MIT */
#include <grotto-panels.h>
#include "ui/approval_dialog.h"
#include "relay_store.h"
#include "bunker_test_relay.h"
#include "ui/signer-window.h"
#include "session-manager.h"
#include "grotto-profile-service.h"
#include "grotto-panels-control1-service.h"
#include "accounts_store.h"
#include "settings_manager.h"
#include "tests/common/nostrc-test-bus.h"
#include "nostrc-test-gdk-frame.h"
#include <nostr/nip19/nip19.h>
#include <nostr-event.h>
#include <json.h>
#include <keys.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <libsoup/soup.h>
#include <string.h>
static NostrcTestBus *private_bus;
static GtkWidget *diagnostic_window;
static void dump_labels(GtkWidget *widget) {
  if (!gtk_widget_get_mapped(widget)) return;
  if (GTK_IS_LABEL(widget)) g_test_message("Profile UI: %s", gtk_label_get_text(GTK_LABEL(widget)));
  for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child)) dump_labels(child);
}
static gboolean timeout(gpointer data) {
  if (diagnostic_window) dump_labels(diagnostic_window);
  nostrc_test_bus_dump_log(private_bus, "profile-daemon.log");
  g_error("Profile integration barrier: %s", (char *)data); return G_SOURCE_REMOVE;
}
#define WAIT(c) do { guint timer = g_timeout_add_seconds(30, timeout, #c); while (!(c)) g_main_context_iteration(NULL, TRUE); g_source_remove(timer); } while (0)
static GtkWidget *find(GtkWidget *widget, const char *text) {
  if ((GTK_IS_BUTTON(widget) && !g_strcmp0(gtk_button_get_label(GTK_BUTTON(widget)), text)) ||
      (GTK_IS_LABEL(widget) && !g_strcmp0(gtk_label_get_text(GTK_LABEL(widget)), text)) ||
      (ADW_IS_PREFERENCES_ROW(widget) && !g_strcmp0(adw_preferences_row_get_title(ADW_PREFERENCES_ROW(widget)), text)) ||
      !g_strcmp0(gtk_widget_get_tooltip_text(widget), text)) return widget;
  for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child)) { GtkWidget *w = find(child, text); if (w) return w; }
  return NULL;
}
static gboolean presented(GtkWidget *widget, GdkFrameClock *clock, gpointer data) {
  (void)widget; (void)clock; return ++*(guint *)data < 3 ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}
static void remove_owned_tree(GFile *file) {
  if (g_file_query_file_type(file, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL) == G_FILE_TYPE_DIRECTORY) {
    g_autoptr(GFileEnumerator) children = g_file_enumerate_children(file, G_FILE_ATTRIBUTE_STANDARD_NAME, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
    GFileInfo *info;
    while (children && (info = g_file_enumerator_next_file(children, NULL, NULL))) {
      g_autoptr(GFile) child = g_file_get_child(file, g_file_info_get_name(info)); remove_owned_tree(child); g_object_unref(info);
    }
  }
  g_assert_true(g_file_delete(file, NULL, NULL));
}
static void finalised(gpointer data, GObject *object) { (void)object; *(gboolean *)data = TRUE; }
typedef struct { GDBusConnection *bus; guint reviews, decisions, completed; char *request, *reviewed; const char *relay, *discovery; GrottoApprovalController *controller; gboolean cancel_next, last_allowed, fallback; } Approval;
static void decision_done(GObject *source, GAsyncResult *result, gpointer data) {
  Approval *a = data; g_autoptr(GError) error = NULL;
  gboolean ok = grotto_approval_controller_decide_finish(GROTTO_APPROVAL_CONTROLLER(source), result, &error);
  g_assert_no_error(error); g_assert_true(ok); a->decisions++;
}
static void reusable_refused(GObject *source, GAsyncResult *result, gpointer data) {
  Approval *a = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
  g_assert_null(reply); g_assert_nonnull(error);
  g_autofree char *name = g_dbus_error_get_remote_error(error); g_assert_cmpstr(name, ==, "org.nostr.Signer.Error.InvalidInput");
  g_assert_nonnull(strstr(error->message, "Management requires one-time consent"));
  grotto_approval_controller_decide_async(a->controller, a->request, TRUE, FALSE, 0, NULL, decision_done, a);
}
static void info_done(GObject *source, GAsyncResult *result, gpointer data) {
  Approval *a = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error); g_assert_no_error(error);
  g_autoptr(GVariant) rows = g_variant_get_child_value(reply, 0);
  g_assert_cmpuint(g_variant_n_children(rows), ==, 1);
  g_autoptr(GVariant) info = g_variant_get_child_value(rows, 0);
  const char *transport = NULL, *purpose = NULL; guint32 kind = 99; gboolean remember = TRUE;
  g_assert_true(g_variant_lookup(info, "transport", "&s", &transport)); g_assert_cmpstr(transport, ==, "MANAGEMENT");
  g_assert_true(g_variant_lookup(info, "purpose", "&s", &purpose)); g_assert_cmpstr(purpose, ==, "profile-management");
  g_assert_true(g_variant_lookup(info, "event_kind", "u", &kind)); g_assert_cmpuint(kind, ==, 0);
  g_assert_true(g_variant_lookup(info, "rememberable", "b", &remember)); g_assert_false(remember);
  g_autoptr(GVariant) summary = g_variant_lookup_value(info, "event_summary", G_VARIANT_TYPE_VARDICT);
  const char *raw = NULL, *reason = NULL;
  g_assert_true(g_variant_lookup(summary, "management_event_json", "&s", &raw)); g_free(a->reviewed); a->reviewed = g_strdup(raw);
  g_assert_true(g_variant_lookup(info, "reason", "&s", &reason)); g_assert_nonnull(strstr(reason, a->relay));
  GnostrApprovalDialog *dialog = g_object_ref_sink(gnostr_approval_dialog_new());
  gnostr_approval_dialog_set_info(dialog, info, "Grotto");
  const char *label = "", *identity = "";
  g_variant_lookup(info, "identity_label", "&s", &label); g_variant_lookup(info, "identity", "&s", &identity);
  g_autofree char *headline = g_strdup_printf("Publish profile for %s", *label ? label : identity);
  GtkLabel *title = GTK_LABEL(gtk_widget_get_template_child(GTK_WIDGET(dialog), GNOSTR_TYPE_APPROVAL_DIALOG, "header_title"));
  g_assert_cmpstr(gtk_label_get_text(title), ==, headline);
  GtkLabel *preview = GTK_LABEL(gtk_widget_get_template_child(GTK_WIDGET(dialog), GNOSTR_TYPE_APPROVAL_DIALOG, "content_preview"));
  g_assert_nonnull(strstr(gtk_label_get_text(preview), "alice")); g_assert_nonnull(strstr(gtk_label_get_text(preview), "extension"));
  GtkLabel *details = GTK_LABEL(gtk_widget_get_template_child(GTK_WIDGET(dialog), GNOSTR_TYPE_APPROVAL_DIALOG, "label_details"));
  g_autoptr(JsonNode) exact = json_from_string(raw, NULL);
  g_assert_false(gtk_label_get_use_markup(preview)); g_assert_false(gtk_label_get_use_markup(details));
  g_assert_nonnull(strstr(gtk_label_get_text(details), raw)); g_assert_nonnull(strstr(gtk_label_get_text(details), "Exact profile JSON:"));
  AdwActionRow *impact = ADW_ACTION_ROW(gtk_widget_get_template_child(GTK_WIDGET(dialog), GNOSTR_TYPE_APPROVAL_DIALOG, "row_impact"));
  g_assert_nonnull(strstr(adw_action_row_get_subtitle(impact), "Grotto to publish")); g_assert_null(strstr(adw_action_row_get_subtitle(impact), "does not publish"));
  AdwActionRow *relays = ADW_ACTION_ROW(gtk_widget_get_template_child(GTK_WIDGET(dialog), GNOSTR_TYPE_APPROVAL_DIALOG, "row_relay"));
  g_assert_cmpstr(adw_action_row_get_subtitle(relays), ==, "destinations: see Details");
  g_assert_nonnull(strstr(gtk_label_get_text(details), a->relay));
  g_assert_nonnull(strstr(gtk_label_get_text(details), json_object_get_string_member(json_node_get_object(exact), "content")));
  g_assert_true(gnostr_approval_info_can_approve(info)); g_object_unref(dialog);
  grotto_approval_controller_review(a->controller, a->request);
  AdwDialog *shown = NULL;
  WAIT((shown = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(diagnostic_window))) && GNOSTR_IS_APPROVAL_DIALOG(shown));
  guint review_frames = 0; gtk_widget_add_tick_callback(GTK_WIDGET(shown), presented, &review_frames, NULL); WAIT(review_frames == 3);
  AdwActionRow *shown_relays = ADW_ACTION_ROW(gtk_widget_get_template_child(GTK_WIDGET(shown), GNOSTR_TYPE_APPROVAL_DIALOG, "row_relay"));
  GtkLabel *shown_details = GTK_LABEL(gtk_widget_get_template_child(GTK_WIDGET(shown), GNOSTR_TYPE_APPROVAL_DIALOG, "label_details"));
  if (a->fallback) {
    g_assert_cmpstr(adw_action_row_get_subtitle(shown_relays), ==, "destinations: see Details");
    g_assert_nonnull(strstr(gtk_label_get_text(shown_details), a->relay));
    GtkWidget *approve = GTK_WIDGET(gtk_widget_get_template_child(GTK_WIDGET(shown), GNOSTR_TYPE_APPROVAL_DIALOG, "btn_approve"));
    g_assert_true(gtk_widget_get_sensitive(approve));
  } else {
    WAIT(strstr(adw_action_row_get_subtitle(shown_relays), a->discovery));
    g_assert_nonnull(strstr(adw_action_row_get_subtitle(shown_relays), a->relay));
    g_assert_nonnull(strstr(adw_action_row_get_subtitle(shown_relays), "lookup only, never a publish fallback or authentication grant"));
    g_assert_nonnull(strstr(gtk_label_get_text(shown_details), a->discovery));
  }
  g_dbus_connection_call(a->bus, "org.nostr.Signer", "/org/nostr/signer/grotto", "org.nostr.Grotto.Control1", "DecideRequest", g_variant_new("(ss)", a->request, "allow-24h"), NULL, 0, 10000, NULL, reusable_refused, a);
}
static void review(GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *signal, GVariant *args, gpointer data) {
  (void)bus; (void)sender; (void)path; (void)interface; (void)signal;
  Approval *a = data; a->reviews++;
  if (a->cancel_next) {
    g_assert_cmpuint(a->reviews, ==, 2);
    AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(diagnostic_window));
    g_assert_nonnull(dialog); g_signal_emit_by_name(find(GTK_WIDGET(dialog), "Stop"), "clicked"); return;
  }
  g_assert_cmpuint(a->reviews, ==, a->fallback ? 3 : 1);
  g_autoptr(GVariant) id = g_variant_get_child_value(args, 4); g_free(a->request); a->request = g_variant_dup_string(id, NULL);
  g_dbus_connection_call(a->bus, "org.nostr.Signer", "/org/nostr/signer/grotto", "org.nostr.Grotto.Control1", "ListRequests", NULL, NULL, 0, 10000, NULL, info_done, a);
}
static void completed(GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *signal, GVariant *args, gpointer data) {
  (void)bus; (void)sender; (void)path; (void)interface; (void)signal;
  Approval *a = data; const char *id; g_variant_get(args, "(&sb)", &id, &a->last_allowed); a->completed++;
}
static void daemon_ready(GDBusConnection *bus, const char *name, const char *owner, gpointer data) { (void)bus; (void)name; (void)owner; *(gboolean *)data = TRUE; }
static void host_result(GObject *source, GAsyncResult *result, gpointer data) { (void)source; *(GAsyncResult **)data = g_object_ref(result); }
static void invalid_profile(GDBusConnection *bus, const char *npub, const char *relay, const char *raw) {
  const char *destinations[] = {relay, NULL}; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus, "org.nostr.Signer", "/org/nostr/signer/grotto", "org.nostr.Grotto.Control1", "SignProfileEvent", g_variant_new("(ss^as)", npub, raw, destinations), NULL, 0, 10000, NULL, &error);
  g_assert_null(reply); g_assert_nonnull(error); g_autofree char *name = g_dbus_error_get_remote_error(error);
  g_assert_cmpstr(name, ==, "org.nostr.Grotto.Control1.Error.InvalidInput");
}
static gboolean image_contact(GSocketService *service, GSocketConnection *connection, GObject *source, gpointer data) {
  (void)service; (void)source; (*(guint *)data)++; g_io_stream_close(G_IO_STREAM(connection), NULL, NULL); return TRUE;
}
static void seed_profiles(BunkerTestRelay *relay, const char *hex, const char *key, const char *image) {
  for (guint i = 0; i < 2; i++) {
    NostrEvent *event = nostr_event_new(); nostr_event_set_kind(event, 0); nostr_event_set_pubkey(event, hex);
    nostr_event_set_created_at(event, g_get_real_time() / G_USEC_PER_SEC - (i ? 10 : 20));
    g_autofree char *text = i ? g_strdup_printf("{\"display_name\":\"Newest\",\"extension\":{\"keep\":true},\"picture\":\"%s\"}", image) : g_strdup("{\"display_name\":\"Older\"}");
    nostr_event_set_content(event, text);
    g_assert_cmpint(nostr_event_sign(event, key), ==, 0); g_assert_cmpint(nostr_event_validate(event, NULL), ==, NOSTR_EVENT_VALIDATION_OK);
    g_autofree char *json = nostr_event_serialize_compact(event); nostr_event_free(event);
    g_autoptr(JsonParser) parser = json_parser_new(); g_assert_true(json_parser_load_from_data(parser, json, -1, NULL));
    json_array_add_element(bunker_test_relay_events(relay), json_node_copy(json_parser_get_root(parser)));
    if (i) {
      JsonNode *forged = json_from_string(json, NULL);
      json_object_set_int_member(json_node_get_object(forged), "created_at", g_get_real_time() / G_USEC_PER_SEC + 1000);
      json_array_add_element(bunker_test_relay_events(relay), forged);
    }
  }
}
/* Public, test-only self-signed loopback certificate/key. Trust is installed
 * only in this test process; production TLS validation is unchanged. */
typedef struct { const char *location; GBytes *png; guint contacts; gboolean encoded, fail; } ImageEndpoint;
static void image_response(SoupServer *server, SoupServerMessage *message, const char *path, GHashTable *query, gpointer data) {
  (void)server; (void)query; ImageEndpoint *endpoint = data; endpoint->contacts++;
  if (endpoint->fail) { soup_server_message_set_status(message, SOUP_STATUS_SERVICE_UNAVAILABLE, NULL); return; }
  if (g_str_has_prefix(path, "/hop/") && atoi(path + 5) > 0) {
    g_autofree char *next = g_strdup_printf("/hop/%d", atoi(path + 5) - 1);
    soup_server_message_set_redirect(message, SOUP_STATUS_FOUND, next);
  } else if (!strcmp(path, "/via")) {
    soup_server_message_set_redirect(message, SOUP_STATUS_TEMPORARY_REDIRECT, "/encoded%2Fimage.png?token=a%26b");
  } else if (endpoint->location && !strcmp(path, "/start")) {
    soup_server_message_set_redirect(message, SOUP_STATUS_FOUND, endpoint->location);
  } else {
    if (endpoint->encoded) {
      g_autofree char *uri = g_uri_to_string(soup_server_message_get_uri(message));
      g_assert_true(g_str_has_suffix(uri, "/encoded%2Fimage.png?token=a%26b"));
    }
    gsize size; const char *bytes = g_bytes_get_data(endpoint->png, &size);
    soup_server_message_set_status(message, SOUP_STATUS_OK, NULL);
    soup_server_message_set_response(message, "image/png", SOUP_MEMORY_COPY, bytes, size);
  }
}
static char *image_listen(SoupServer *server, ImageEndpoint *endpoint) {
  soup_server_add_handler(server, NULL, image_response, endpoint, NULL);
  g_assert_true(soup_server_listen_local(server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY | SOUP_SERVER_LISTEN_HTTPS, NULL));
  GSList *uris = soup_server_get_uris(server);
  char *url = g_uri_to_string(uris->data); g_slist_free_full(uris, (GDestroyNotify)g_uri_unref); return url;
}
static void image_fetch_redirects(void) {
  g_autoptr(GError) error = NULL;
  g_autoptr(GTlsCertificate) certificate = g_tls_certificate_new_from_file(PROFILE_TEST_TLS_PEM, &error); g_assert_no_error(error);
  g_autoptr(GTlsDatabase) original = g_object_ref(g_tls_backend_get_default_database(g_tls_backend_get_default()));
  g_autoptr(GTlsDatabase) trust = g_tls_file_database_new(PROFILE_TEST_TLS_PEM, &error); g_assert_no_error(error);
  g_tls_backend_set_default_database(g_tls_backend_get_default(), trust);
  g_autoptr(GdkPixbuf) pixels = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, 2, 1); gdk_pixbuf_fill(pixels, 0x224488ff);
  char *png; gsize size; g_assert_true(gdk_pixbuf_save_to_buffer(pixels, &png, &size, "png", &error, NULL)); g_assert_no_error(error);
  g_autoptr(GBytes) bytes = g_bytes_new_take(png, size);
  ImageEndpoint source = {.png = bytes}, target = {.png = bytes, .encoded = TRUE};
  g_autoptr(SoupServer) first = soup_server_new("tls-certificate", certificate, NULL);
  g_autoptr(SoupServer) second = soup_server_new("tls-certificate", certificate, "raw-paths", TRUE, NULL);
  g_autofree char *first_url = image_listen(first, &source), *second_url = image_listen(second, &target);
  guint downgraded_contacts = 0;
  g_autoptr(GSocketService) downgrade = g_socket_service_new();
  g_autoptr(GSocketAddress) loopback = g_inet_socket_address_new_from_string("127.0.0.1", 0);
  g_autoptr(GSocketAddress) effective = NULL;
  g_assert_true(g_socket_listener_add_address(G_SOCKET_LISTENER(downgrade), loopback, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL, &effective, &error));
  g_assert_no_error(error);
  guint port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(effective));
  g_signal_connect(downgrade, "incoming", G_CALLBACK(image_contact), &downgraded_contacts);
  g_autofree char *https = g_strconcat(second_url, "via", NULL);
  g_autofree char *http = g_strdup_printf("http://127.0.0.1:%u/image.png", port);
  GSettings *preferences = settings_manager_get_gsettings(settings_manager_get_default());
  g_assert_true(g_settings_get_boolean(preferences, "load-profile-images"));
  for (guint test = 0; test < 6; test++) {
    /* Off, cross-origin HTTPS + relative hop, downgrade, five hops, six hops,
     * direct 200. These identities are not enrolled: watch-only fetches. */
    source.contacts = target.contacts = 0; source.location = test == 2 ? http : https;
    g_autofree char *url = g_strconcat(first_url, test == 3 ? "hop/5" : test == 4 ? "hop/6" : test == 5 ? "image.png" : "start", NULL);
    g_autofree char *sk = g_strdup_printf("%064x", 100 + test), *hex = nostr_key_get_public(sk);
    guint8 pk[32]; for (guint i = 0; i < 32; i++) { char pair[] = {hex[i*2], hex[i*2+1], 0}; pk[i] = g_ascii_strtoull(pair, NULL, 16); }
    char *npub = NULL; g_assert_cmpint(nostr_nip19_encode_npub(pk, &npub), ==, 0);
    BunkerTestRelay *relay = bunker_test_relay_new();
    /* Seed picture and banner, not only one image slot. */
    g_autofree char *content = g_strdup_printf("{\"picture\":\"%s\",\"banner\":\"%s\"}", url, url);
    NostrEvent *event = nostr_event_new(); nostr_event_set_kind(event, 0); nostr_event_set_pubkey(event, hex);
    nostr_event_set_created_at(event, g_get_real_time() / G_USEC_PER_SEC); nostr_event_set_content(event, content);
    g_assert_cmpint(nostr_event_sign(event, sk), ==, 0);
    g_autofree char *json = nostr_event_serialize_compact(event); nostr_event_free(event);
    json_array_add_element(bunker_test_relay_events(relay), json_from_string(json, NULL));
    const char *relays[] = {bunker_test_relay_url(relay), NULL};
    g_settings_set_strv(preferences, "profile-bootstrap-relays", relays);
    g_settings_set_boolean(preferences, "load-profile-images", test != 0);
    GAsyncResult *result = NULL;
    grotto_profile_service_async(NULL, NULL, GROTTO_PROFILE_FETCH, npub, NULL, NULL, host_result, &result); WAIT(result);
    g_autoptr(GrottoProfileInfo) info = g_task_propagate_pointer(G_TASK(result), &error); g_object_unref(result);
    g_assert_no_error(error); g_assert_nonnull(info);
    gboolean loaded = test == 1 || test == 3 || test == 5;
    for (guint i = 0; i < 2; i++) {
      if (loaded) { g_assert_nonnull(info->images[i]); g_assert_cmpint(gdk_texture_get_width(info->images[i]), ==, 2); }
      else g_assert_null(info->images[i]);
    }
    g_assert_cmpuint(source.contacts, ==, test == 0 ? 0 : test == 3 ? 6 : test == 4 ? 12 : test == 5 ? 1 : test == 1 ? 1 : 2);
    g_assert_cmpuint(target.contacts, ==, test == 1 ? 2 : 0);
    g_assert_cmpuint(downgraded_contacts, ==, 0);
    guint contacts = source.contacts;
    /* Setting off still reuses bytes under the original URL, including after
     * redirects. Tor retains the metadata cache and makes no image request. */
    for (guint tor = 0; tor < 2; tor++) {
      g_settings_set_boolean(preferences, "load-profile-images", tor != 0);
      g_settings_set_boolean(preferences, "use-tor-for-relays", tor != 0);
      result = NULL; grotto_profile_service_async(NULL, NULL, GROTTO_PROFILE_FETCH, npub, NULL, NULL, host_result, &result); WAIT(result);
      g_autoptr(GrottoProfileInfo) cached = g_task_propagate_pointer(G_TASK(result), &error); g_object_unref(result);
      g_assert_no_error(error); g_assert_nonnull(cached); g_assert_cmpint(cached->tor_blocked, ==, tor != 0);
      for (guint i = 0; i < 2; i++) g_assert_cmpint(cached->images[i] != NULL, ==, loaded);
      g_assert_cmpuint(source.contacts, ==, contacts);
      g_assert_cmpuint(target.contacts, ==, test == 1 ? 2 : 0);
      g_assert_cmpuint(downgraded_contacts, ==, 0);
    }
    g_settings_set_boolean(preferences, "use-tor-for-relays", FALSE);
    g_free(npub); bunker_test_relay_free(relay);
  }
  g_settings_reset(preferences, "profile-bootstrap-relays"); g_settings_reset(preferences, "load-profile-images");
  soup_server_disconnect(first); soup_server_disconnect(second);
  g_tls_backend_set_default_database(g_tls_backend_get_default(), original);
}
static char *cache_test_event(const char *sk, const char *hex, guint64 created_at, const char *content) {
  NostrEvent *event = nostr_event_new(); nostr_event_set_pubkey(event, hex); nostr_event_set_kind(event, 0);
  nostr_event_set_created_at(event, created_at); nostr_event_set_content(event, content);
  g_assert_cmpint(nostr_event_sign(event, sk), ==, 0);
  char *json = nostr_event_serialize_compact(event); nostr_event_free(event); return json;
}
static void cache_test_stamp(const char *path, gint64 time) {
  g_autoptr(GKeyFile) stamp = g_key_file_new(); g_key_file_set_int64(stamp, "fetch", "time", time);
  g_assert_true(g_key_file_save_to_file(stamp, path, NULL));
}
static gboolean cache_test_fresh(const char *path) {
  g_autoptr(GKeyFile) stamp = g_key_file_new();
  return g_key_file_load_from_file(stamp, path, G_KEY_FILE_NONE, NULL) &&
    g_key_file_get_int64(stamp, "fetch", "time", NULL) > g_get_real_time() / G_USEC_PER_SEC - 60;
}
static gboolean cached_named(GrottoPanelsService *service, const char *npub, const char *name) {
  g_autoptr(GrottoProfileInfo) info = grotto_panels_service_dup_profile(service, npub);
  return info && !g_strcmp0(info->fields[GROTTO_PROFILE_NAME], name);
}
static gboolean cached_offline(GrottoPanelsService *service, const char *npub) {
  g_autoptr(GrottoProfileInfo) info = grotto_panels_service_dup_profile(service, npub);
  return info && info->cached;
}
static void cached_before_refresh(JsonArray *request, gpointer data) { (void)request; g_assert_true(*(gboolean *)data); }
static void cached_profile_host(gpointer data, GrottoProfileAction action, const char *key, const GrottoProfileInfo *info,
  GCancellable *cancel, GAsyncReadyCallback callback, gpointer user) {
  grotto_profile_service_async(GTK_WINDOW(data), NULL, action, key, info, cancel, callback, user);
}
typedef struct { GtkWidget *panel; guint frames; } CacheFrames;
static void assert_no_profile_loading(GtkWidget *widget) {
  if (GTK_IS_LABEL(widget)) g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(widget)), !=, "Loading profile…");
  if (GTK_IS_SPINNER(widget)) g_assert_false(gtk_spinner_get_spinning(GTK_SPINNER(widget)));
  for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child)) assert_no_profile_loading(child);
}
static gboolean cache_frame(GtkWidget *widget, GdkFrameClock *clock, gpointer data) {
  (void)widget; (void)clock; CacheFrames *frames = data;
  assert_no_profile_loading(frames->panel); frames->frames++; return G_SOURCE_CONTINUE;
}
static guint displayed_textures(GtkWidget *widget, GdkTexture *texture) {
  guint count = (ADW_IS_AVATAR(widget) && adw_avatar_get_custom_image(ADW_AVATAR(widget)) == GDK_PAINTABLE(texture)) ||
    (GTK_IS_PICTURE(widget) && gtk_picture_get_paintable(GTK_PICTURE(widget)) == GDK_PAINTABLE(texture));
  for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child)) count += displayed_textures(child, texture);
  return count;
}
static void cache_first_profile(void) {
  GSettings *preferences = settings_manager_get_gsettings(settings_manager_get_default());
  g_settings_set_boolean(preferences, "use-tor-for-relays", FALSE);
  g_autoptr(GtkWindow) window = g_object_ref_sink(GTK_WINDOW(gtk_window_new()));
  g_autoptr(GrottoPanelsService) service = g_object_new(GROTTO_TYPE_PANELS_CONTROL1_SERVICE, NULL);
  grotto_profile_service_bind(window, service);
  g_autofree char *sk = g_strdup_printf("%064x", 501), *hex = nostr_key_get_public(sk);
  guint8 pk[32]; for (guint i = 0; i < 32; i++) { char pair[] = {hex[i*2], hex[i*2+1], 0}; pk[i] = g_ascii_strtoull(pair, NULL, 16); }
  char *encoded = NULL; g_assert_cmpint(nostr_nip19_encode_npub(pk, &encoded), ==, 0); g_autofree char *npub = encoded;
  g_autofree char *dir = g_build_filename(g_get_user_cache_dir(), "grotto", "profiles", NULL);
  g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
  g_autofree char *path = g_strdup_printf("%s/%s-0.json", dir, hex), *stamp = g_strdup_printf("%s/%s-fetch.ini", dir, hex);
  guint image_contacts = 0;
  g_autoptr(GSocketService) image_server = g_socket_service_new();
  g_autoptr(GSocketAddress) address = g_inet_socket_address_new_from_string("127.0.0.1", 0), effective = NULL;
  g_assert_true(g_socket_listener_add_address(G_SOCKET_LISTENER(image_server), address, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL, &effective, NULL));
  g_signal_connect(image_server, "incoming", G_CALLBACK(image_contact), &image_contacts);
  g_autofree char *image_url = g_strdup_printf("https://127.0.0.1:%u/cache-only.png", g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(effective)));
  g_autofree char *content = g_strdup_printf("{\"name\":\"cached\",\"picture\":\"%s\",\"banner\":\"%s\"}", image_url, image_url);
  gint64 now = g_get_real_time() / G_USEC_PER_SEC;
  g_autofree char *event = cache_test_event(sk, hex, now - 90 * 86400, content);
  g_assert_true(g_file_set_contents(path, event, -1, NULL)); cache_test_stamp(stamp, now);
  g_autoptr(GdkPixbuf) pixels = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, 2, 2); gdk_pixbuf_fill(pixels, 0x224488ff);
  g_autofree char *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, image_url, -1);
  g_autofree char *image_path = g_strdup_printf("%s/%s-image-%s", dir, hex, hash);
  g_assert_true(gdk_pixbuf_save(pixels, image_path, "png", NULL, NULL));
  BunkerTestRelay *relay = bunker_test_relay_new(); const char *relays[] = {bunker_test_relay_url(relay), NULL};
  g_settings_set_strv(preferences, "profile-bootstrap-relays", relays);
  /* Cold process display: the real view must probe the persistent cache before
   * any loading frame, then let FETCH apply the host's freshness policy. */
  GrottoPanelsMetadata identity = {.id = "cached", .public_key = npub, .label = "Local", .is_default = TRUE, .watch_only = TRUE};
  g_autoptr(GrottoPanelsItem) item = grotto_panels_item_new(&identity, NULL);
  g_list_store_append(G_LIST_STORE(grotto_panels_service_get_model(service, GROTTO_PANELS_IDENTITIES)), item);
  GtkWidget *panel = grotto_identity_panel_new(service, npub);
  const GrottoPanelsHost callbacks = {.profile_async = cached_profile_host};
  grotto_panel_set_host(GROTTO_PANEL(panel), &callbacks, window, NULL);
  gtk_window_set_child(window, panel); CacheFrames frames = {.panel = panel};
  gtk_widget_add_tick_callback(panel, cache_frame, &frames, NULL); gtk_window_present(window);
  GAsyncResult *result = NULL; g_autoptr(GError) error = NULL;
  grotto_profile_service_async(window, NULL, GROTTO_PROFILE_FETCH, npub, NULL, NULL, host_result, &result); WAIT(result);
  g_autoptr(GrottoProfileInfo) first = g_task_propagate_pointer(G_TASK(result), &error); g_object_unref(result);
  g_assert_no_error(error); g_assert_nonnull(first); g_assert_cmpstr(first->fields[GROTTO_PROFILE_NAME], ==, "cached");
  g_assert_nonnull(first->images[0]); g_assert_true(first->images[0] == first->images[1]);
  WAIT(find(panel, "cached") && gtk_widget_get_sensitive(find(panel, "Refresh Profile")) && frames.frames >= 3);
  g_assert_cmpuint(displayed_textures(panel, first->images[0]), >=, 2); assert_no_profile_loading(panel);
  guint connections = 0, requests = 0, published = 0;
  bunker_test_relay_stats(relay, &connections, &requests, &published); g_assert_cmpuint(connections, ==, 0); g_assert_cmpuint(requests, ==, 0);
  g_autofree char *second_sk = g_strdup_printf("%064x", 502), *second_hex = nostr_key_get_public(second_sk);
  for (guint i = 0; i < 32; i++) { char pair[] = {second_hex[i*2], second_hex[i*2+1], 0}; pk[i] = g_ascii_strtoull(pair, NULL, 16); }
  encoded = NULL; g_assert_cmpint(nostr_nip19_encode_npub(pk, &encoded), ==, 0); g_autofree char *second_npub = encoded;
  /* Cache misses must remain misses, not invented unpublished profiles. */
  result = NULL; grotto_profile_service_async(window, NULL, GROTTO_PROFILE_FETCH_CACHED, second_npub, NULL, NULL, host_result, &result); WAIT(result);
  g_autoptr(GrottoProfileInfo) missing = g_task_propagate_pointer(G_TASK(result), &error); g_object_unref(result);
  g_assert_null(missing); g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND); g_clear_error(&error);
  result = NULL; grotto_profile_service_async(window, NULL, GROTTO_PROFILE_FETCH, second_npub, NULL, NULL, host_result, &result); WAIT(result);
  g_autoptr(GrottoProfileInfo) empty = g_task_propagate_pointer(G_TASK(result), &error); g_object_unref(result);
  g_assert_no_error(error); g_assert_nonnull(empty); g_assert_false(empty->published);
  bunker_test_relay_stats(relay, &connections, &requests, &published); guint empty_requests = requests;
  result = NULL; grotto_profile_service_async(window, NULL, GROTTO_PROFILE_FETCH, second_npub, NULL, NULL, host_result, &result); WAIT(result);
  g_autoptr(GrottoProfileInfo) empty_cached = g_task_propagate_pointer(G_TASK(result), &error); g_object_unref(result);
  g_assert_no_error(error); g_assert_nonnull(empty_cached); g_assert_false(empty_cached->published);
  bunker_test_relay_stats(relay, &connections, &requests, &published); g_assert_cmpuint(requests, ==, empty_requests);
  /* Switching back must retain decoded textures even after cached bytes
   * disappear. The list/cache-only path must never connect to image hosts. */
  g_assert_cmpint(g_remove(image_path), ==, 0);
  result = NULL; grotto_profile_service_async(window, NULL, GROTTO_PROFILE_FETCH_CACHED, npub, NULL, NULL, host_result, &result); WAIT(result);
  g_autoptr(GrottoProfileInfo) again = g_task_propagate_pointer(G_TASK(result), &error); g_object_unref(result); g_assert_no_error(error);
  g_assert_true(again->images[0] == first->images[0]);
  gboolean returned = FALSE; bunker_test_relay_set_request_callback(relay, cached_before_refresh, &returned);
  g_autofree char *newer = cache_test_event(sk, hex, now - 1, "{\"name\":\"newer\"}");
  json_array_add_element(bunker_test_relay_events(relay), json_from_string(newer, NULL));
  json_array_add_element(bunker_test_relay_events(relay), json_from_string(event, NULL));
  cache_test_stamp(stamp, now - 901);
  result = NULL; grotto_profile_service_async(window, NULL, GROTTO_PROFILE_FETCH, npub, NULL, NULL, host_result, &result); WAIT(result);
  g_autoptr(GrottoProfileInfo) stale = g_task_propagate_pointer(G_TASK(result), &error); g_object_unref(result); g_assert_no_error(error);
  g_assert_cmpstr(stale->fields[GROTTO_PROFILE_NAME], ==, "cached"); returned = TRUE;
  WAIT(cached_named(service, npub, "newer"));
  g_assert_nonnull(find(panel, "newer")); g_assert_null(find(panel, "cached")); assert_no_profile_loading(panel);
  g_assert_true(cache_test_fresh(stamp));
  bunker_test_relay_stats(relay, &connections, &requests, &published); g_assert_cmpuint(requests, >, 0); g_assert_cmpuint(published, ==, 2); /* Only the two seeded events. */
  g_assert_cmpuint(bunker_test_relay_auth_count(relay), ==, 0);
  g_autofree char *winner = NULL; g_assert_true(g_file_get_contents(path, &winner, NULL, NULL)); g_assert_cmpstr(winner, ==, newer);
  /* A stale refresh from an old relay must not regress the display or disk. */
  json_array_remove_element(bunker_test_relay_events(relay), 0); cache_test_stamp(stamp, now - 901);
  result = NULL; grotto_profile_service_async(window, NULL, GROTTO_PROFILE_FETCH, npub, NULL, NULL, host_result, &result); WAIT(result);
  g_autoptr(GrottoProfileInfo) latest = g_task_propagate_pointer(G_TASK(result), &error); g_object_unref(result); g_assert_no_error(error);
  g_assert_cmpstr(latest->fields[GROTTO_PROFILE_NAME], ==, "newer"); WAIT(cache_test_fresh(stamp));
  g_clear_pointer(&winner, g_free); g_assert_true(g_file_get_contents(path, &winner, NULL, NULL)); g_assert_cmpstr(winner, ==, newer);
  g_assert_true(cached_named(service, npub, "newer"));
  g_assert_nonnull(find(panel, "newer")); g_assert_null(find(panel, "cached")); assert_no_profile_loading(panel);
  g_assert_cmpuint(image_contacts, ==, 0);
  g_settings_reset(preferences, "profile-bootstrap-relays"); bunker_test_relay_free(relay);
  gboolean gone = FALSE; g_object_weak_ref(G_OBJECT(window), finalised, &gone); gtk_window_destroy(window); g_clear_object(&window); WAIT(gone);
}
static gboolean cached_images_loaded(GrottoPanelsService *service, const char *key) {
  g_autoptr(GrottoProfileInfo) info = grotto_panels_service_dup_profile(service, key);
  return info && info->images[0] && info->images[1];
}
static void images_reenable_and_retry(void) {
  g_autoptr(GError) error = NULL;
  g_autoptr(GTlsCertificate) certificate = g_tls_certificate_new_from_file(PROFILE_TEST_TLS_PEM, &error); g_assert_no_error(error);
  g_autoptr(GTlsDatabase) original = g_object_ref(g_tls_backend_get_default_database(g_tls_backend_get_default()));
  g_autoptr(GTlsDatabase) trust = g_tls_file_database_new(PROFILE_TEST_TLS_PEM, &error); g_assert_no_error(error);
  g_tls_backend_set_default_database(g_tls_backend_get_default(), trust);
  g_autoptr(GdkPixbuf) pixels = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, 2, 1); gdk_pixbuf_fill(pixels, 0x224488ff);
  char *png = NULL; gsize size;
  g_assert_true(gdk_pixbuf_save_to_buffer(pixels, &png, &size, "png", &error, NULL)); g_assert_no_error(error);
  g_autoptr(GBytes) bytes = g_bytes_new_take(png, size);
  ImageEndpoint endpoint = {.png = bytes};
  g_autoptr(SoupServer) server = soup_server_new("tls-certificate", certificate, NULL);
  g_autofree char *base = image_listen(server, &endpoint);
  GSettings *settings = settings_manager_get_gsettings(settings_manager_get_default());
  g_settings_set_boolean(settings, "use-tor-for-relays", FALSE);
  for (guint retry = 0; retry < 2; retry++) {
    endpoint.contacts = 0; endpoint.fail = retry != 0;
    g_settings_set_boolean(settings, "load-profile-images", retry != 0);
    g_autoptr(GtkWindow) window = g_object_ref_sink(GTK_WINDOW(gtk_window_new()));
    g_autoptr(GrottoPanelsService) service = g_object_new(GROTTO_TYPE_PANELS_CONTROL1_SERVICE, NULL);
    grotto_profile_service_bind(window, service);
    g_autofree char *sk = g_strdup_printf("%064x", 701 + retry), *hex = nostr_key_get_public(sk);
    guint8 pk[32]; for (guint i = 0; i < 32; i++) { char pair[] = {hex[i*2], hex[i*2+1], 0}; pk[i] = g_ascii_strtoull(pair, NULL, 16); }
    char *encoded = NULL; g_assert_cmpint(nostr_nip19_encode_npub(pk, &encoded), ==, 0); g_autofree char *npub = encoded;
    g_autofree char *content = g_strdup_printf("{\"name\":\"images\",\"picture\":\"%savatar-%u.png\",\"banner\":\"%sbanner-%u.png\"}", base, retry, base, retry);
    g_autofree char *event = cache_test_event(sk, hex, g_get_real_time() / G_USEC_PER_SEC - 86400, content);
    BunkerTestRelay *relay = bunker_test_relay_new();
    json_array_add_element(bunker_test_relay_events(relay), json_from_string(event, NULL));
    const char *relays[] = {bunker_test_relay_url(relay), NULL}; g_settings_set_strv(settings, "profile-bootstrap-relays", relays);
    GAsyncResult *result = NULL;
    grotto_profile_service_async(window, NULL, GROTTO_PROFILE_FETCH, npub, NULL, NULL, host_result, &result); WAIT(result);
    g_autoptr(GrottoProfileInfo) first = g_task_propagate_pointer(G_TASK(result), &error); g_object_unref(result);
    g_assert_no_error(error); g_assert_nonnull(first); g_assert_true(first->published);
    g_assert_null(first->images[0]); g_assert_null(first->images[1]);
    g_assert_cmpuint(endpoint.contacts, ==, retry ? 2 : 0);
    guint connections, requests, events; bunker_test_relay_stats(relay, &connections, &requests, &events); guint initial_requests = requests;
    g_assert_cmpuint(initial_requests, >, 0);
    g_autofree char *stamp = g_strdup_printf("%s/grotto/profiles/%s-fetch.ini", g_get_user_cache_dir(), hex);
    /* Fresh but not from this second: image hydration must not renew the TTL. */
    cache_test_stamp(stamp, g_get_real_time() / G_USEC_PER_SEC - 100);
    g_autofree char *before = NULL; g_assert_true(g_file_get_contents(stamp, &before, NULL, NULL));
    GtkWidget *panel = NULL; CacheFrames frames = {0};
    if (!retry) {
      GrottoPanelsMetadata identity = {.id = "images", .public_key = npub, .label = "Local", .is_default = TRUE, .watch_only = TRUE};
      g_autoptr(GrottoPanelsItem) item = grotto_panels_item_new(&identity, NULL);
      g_list_store_append(G_LIST_STORE(grotto_panels_service_get_model(service, GROTTO_PANELS_IDENTITIES)), item);
      panel = grotto_identity_panel_new(service, npub);
      const GrottoPanelsHost callbacks = {.profile_async = cached_profile_host};
      grotto_panel_set_host(GROTTO_PANEL(panel), &callbacks, window, NULL);
      gtk_window_set_child(window, panel); frames.panel = panel;
      gtk_widget_add_tick_callback(panel, cache_frame, &frames, NULL); gtk_window_present(window);
      WAIT(gtk_widget_get_sensitive(find(panel, "Refresh Profile")) && frames.frames >= 3);
      /* Even with missing images, both privacy cutoffs forbid hydration. */
      g_settings_set_boolean(settings, "load-profile-images", TRUE); g_settings_set_boolean(settings, "use-tor-for-relays", TRUE);
      g_signal_emit_by_name(find(panel, "Refresh Profile"), "clicked"); WAIT(gtk_widget_get_sensitive(find(panel, "Refresh Profile")));
      g_assert_cmpuint(endpoint.contacts, ==, 0);
      g_settings_set_boolean(settings, "use-tor-for-relays", FALSE); g_settings_set_boolean(settings, "load-profile-images", FALSE);
      g_signal_emit_by_name(find(panel, "Refresh Profile"), "clicked"); WAIT(gtk_widget_get_sensitive(find(panel, "Refresh Profile")));
      g_assert_cmpuint(endpoint.contacts, ==, 0);
    }
    endpoint.fail = FALSE; g_settings_set_boolean(settings, "load-profile-images", TRUE);
    /* The list/cache-only action must still never hydrate missing images. */
    result = NULL; grotto_profile_service_async(window, NULL, GROTTO_PROFILE_FETCH_CACHED, npub, NULL, NULL, host_result, &result); WAIT(result);
    g_autoptr(GrottoProfileInfo) cache_only = g_task_propagate_pointer(G_TASK(result), &error); g_object_unref(result);
    g_assert_no_error(error); g_assert_nonnull(cache_only); g_assert_null(cache_only->images[0]); g_assert_null(cache_only->images[1]);
    g_assert_cmpuint(endpoint.contacts, ==, retry ? 2 : 0);
    if (panel) g_signal_emit_by_name(find(panel, "Refresh Profile"), "clicked");
    else {
      result = NULL; grotto_profile_service_async(window, NULL, GROTTO_PROFILE_FETCH, npub, NULL, NULL, host_result, &result); WAIT(result);
      g_autoptr(GrottoProfileInfo) cached = g_task_propagate_pointer(G_TASK(result), &error); g_object_unref(result); g_assert_no_error(error); g_assert_nonnull(cached);
    }
    WAIT(cached_images_loaded(service, npub));
    g_autoptr(GrottoProfileInfo) loaded = grotto_panels_service_dup_profile(service, npub);
    if (panel) {
      g_assert_cmpuint(displayed_textures(panel, loaded->images[0]), >=, 1);
      g_assert_cmpuint(displayed_textures(panel, loaded->images[1]), >=, 1); assert_no_profile_loading(panel);
    }
    g_assert_cmpuint(endpoint.contacts, ==, retry ? 4 : 2);
    bunker_test_relay_stats(relay, &connections, &requests, &events); g_assert_cmpuint(requests, ==, initial_requests);
    g_autofree char *after = NULL; g_assert_true(g_file_get_contents(stamp, &after, NULL, NULL)); g_assert_cmpstr(after, ==, before);
    result = NULL; grotto_profile_service_async(window, NULL, GROTTO_PROFILE_FETCH, npub, NULL, NULL, host_result, &result); WAIT(result);
    g_autoptr(GrottoProfileInfo) again = g_task_propagate_pointer(G_TASK(result), &error); g_object_unref(result); g_assert_no_error(error);
    g_assert_true(again->images[0] == loaded->images[0]); g_assert_true(again->images[1] == loaded->images[1]);
    gboolean gone = FALSE; g_object_weak_ref(G_OBJECT(window), finalised, &gone); gtk_window_destroy(window); g_clear_object(&window); WAIT(gone);
    g_assert_cmpuint(endpoint.contacts, ==, retry ? 4 : 2); bunker_test_relay_free(relay);
  }
  g_settings_reset(settings, "load-profile-images"); g_settings_reset(settings, "profile-bootstrap-relays");
  soup_server_disconnect(server); g_tls_backend_set_default_database(g_tls_backend_get_default(), original);
}
typedef struct { const char *hex; guint requests; gboolean challenge, own_outbox; BunkerTestRelay *relay; } BootstrapProbe;
static void forbidden_bootstrap_publish(const char *event, gpointer data) { (void)event; (void)data; g_error("Publication must never use bootstrap fallback"); }
static void bootstrap_request(JsonArray *request, gpointer data) {
  BootstrapProbe *p = data; p->requests++;
  gboolean outbox = p->own_outbox && p->requests == 2;
  g_assert_cmpuint(json_array_get_length(request), ==, outbox ? 6 : 5);
  const guint bootstrap_kinds[] = {0, 10002, 10050}, outbox_kinds[] = {0, 10002, 10063, 10050};
  const guint *kinds = outbox ? outbox_kinds : bootstrap_kinds;
  for (guint i = 0; i < (outbox ? 4 : 3); i++) {
    JsonObject *filter = json_array_get_object_element(request, i + 2);
    g_assert_cmpint(json_array_get_int_element(json_object_get_array_member(filter, "kinds"), 0), ==, kinds[i]);
    g_assert_cmpstr(json_array_get_string_element(json_object_get_array_member(filter, "authors"), 0), ==, p->hex);
    g_assert_cmpint(json_object_get_int_member(filter, "limit"), ==, 1);
  }
  if (p->challenge) bunker_test_relay_challenge(p->relay);
}
static void bounded_empty_discovery(void) {
  GSettings *settings = settings_manager_get_gsettings(settings_manager_get_default());
  g_autofree char *hex = nostr_key_get_public("0000000000000000000000000000000000000000000000000000000000000099");
  guint8 pk[32]; for (guint i = 0; i < 32; i++) { char pair[] = {hex[2*i], hex[2*i+1], 0}; pk[i] = g_ascii_strtoull(pair, NULL, 16); }
  char *npub = NULL; g_assert_cmpint(nostr_nip19_encode_npub(pk, &npub), ==, 0);
  BunkerTestRelay *relay = bunker_test_relay_new();
  const char *urls[] = {bunker_test_relay_url(relay), NULL};
  g_settings_set_boolean(settings, "profile-bootstrap-enabled", TRUE);
  g_settings_set_strv(settings, "profile-bootstrap-relays", urls);
  g_autofree char *stamp = g_strdup_printf("%s/grotto/profiles/%s-fetch.ini", g_get_user_cache_dir(), hex);
  for (guint mode = 0; mode < 3; mode++) {
    /* Each mode exercises cold discovery, not the previous mode's valid
     * EOSE-confirmed negative cache (covered by cache_first_profile). */
    if (g_file_test(stamp, G_FILE_TEST_EXISTS)) g_assert_cmpint(g_remove(stamp), ==, 0);
    gboolean silent = mode == 1;
    g_settings_set_boolean(settings, "profile-bootstrap-enabled", mode != 2);
    bunker_test_relay_hold_eose(relay, silent);
    GAsyncResult *result = NULL; gint64 start = g_get_monotonic_time();
    grotto_profile_service_async(NULL, NULL, GROTTO_PROFILE_FETCH, npub, NULL, NULL, host_result, &result); WAIT(result);
    gint64 elapsed = g_get_monotonic_time() - start;
    g_autoptr(GError) error = NULL;
    g_autoptr(GrottoProfileInfo) info = g_task_propagate_pointer(G_TASK(result), &error); g_object_unref(result);
    if (silent) { g_assert_null(info); g_assert_error(error, G_IO_ERROR, G_IO_ERROR_HOST_UNREACHABLE); g_assert_cmpint(elapsed, >=, 9 * G_TIME_SPAN_SECOND); }
    else { g_assert_no_error(error); g_assert_nonnull(info); g_assert_false(info->published); g_assert_cmpint(info->no_relays, ==, mode == 2); }
    g_assert_cmpint(elapsed, <, 12 * G_TIME_SPAN_SECOND);
    g_test_message("%s discovery: %.3f seconds", silent ? "Silent" : mode == 2 ? "No relays" : "Empty EOSE", elapsed / 1000000.0);
  }
  g_settings_reset(settings, "profile-bootstrap-relays"); g_settings_reset(settings, "profile-bootstrap-enabled");
  bunker_test_relay_free(relay); g_free(npub);
}
static void unexpected_signing(GDBusConnection *bus, const char *sender, const char *path, const char *iface, const char *method, GVariant *args, GDBusMethodInvocation *inv, gpointer data) {
  (void)bus; (void)sender; (void)path; (void)iface; (void)method; (void)args; (*(guint *)data)++;
  g_dbus_method_invocation_return_dbus_error(inv, "org.nostr.Signer.Error.Denied", "bootstrap must never ask for a signature");
}
static void bootstrap_auth_refused(GDBusConnection *bus, const char *npub, BunkerTestRelay *relay, BootstrapProbe *probe) {
  /* This checks cold AUTH/CLOSED admission, not a fresh cached absence. */
  g_autofree char *stamp = g_strdup_printf("%s/grotto/profiles/%s-fetch.ini", g_get_user_cache_dir(), probe->hex);
  if (g_file_test(stamp, G_FILE_TEST_EXISTS)) g_assert_cmpint(g_remove(stamp), ==, 0);
  guint sign_requests = 0;
  const char *xml = "<node><interface name='org.nostr.Grotto.Control1'>"
    "<method name='SignProfileEvent'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='as' direction='in'/><arg type='s' direction='out'/></method>"
    "</interface></node>";
  g_autoptr(GDBusNodeInfo) node = g_dbus_node_info_new_for_xml(xml, NULL);
  const GDBusInterfaceVTable methods = {.method_call = unexpected_signing};
  guint object = g_dbus_connection_register_object(bus, "/org/nostr/signer/grotto", node->interfaces[0], &methods, &sign_requests, NULL, NULL); g_assert_cmpuint(object, >, 0);
  g_autoptr(GVariant) owned = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", "org.nostr.Signer", 4u), G_VARIANT_TYPE("(u)"), 0, 10000, NULL, NULL);
  g_assert_nonnull(owned); guint owner; g_variant_get(owned, "(u)", &owner); g_assert_cmpuint(owner, ==, 1);
  g_autoptr(GrottoProfileInfo) draft = grotto_profile_info_copy(NULL);
  for (guint closed = 0; closed < 2; closed++) {
    probe->challenge = !closed; bunker_test_relay_reject_subscriptions(relay, closed);
    for (guint save = 0; save < 2; save++) {
      GAsyncResult *result = NULL; g_autoptr(GError) error = NULL;
      grotto_profile_service_async(NULL, NULL, save ? GROTTO_PROFILE_SAVE : GROTTO_PROFILE_FETCH, npub, save ? draft : NULL, NULL, host_result, &result); WAIT(result);
      g_assert_null(g_task_propagate_pointer(G_TASK(result), &error)); g_object_unref(result);
      g_assert_error(error, G_IO_ERROR, G_IO_ERROR_HOST_UNREACHABLE);
      g_assert_nonnull(strstr(error->message, "relay requires authentication"));
      g_assert_cmpuint(sign_requests, ==, 0); g_assert_cmpuint(bunker_test_relay_auth_count(relay), ==, 0);
    }
  }
  probe->challenge = FALSE; bunker_test_relay_reject_subscriptions(relay, FALSE);
  g_autoptr(GVariant) released = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "ReleaseName", g_variant_new("(s)", "org.nostr.Signer"), G_VARIANT_TYPE("(u)"), 0, 10000, NULL, NULL);
  g_assert_nonnull(released); g_dbus_connection_unregister_object(bus, object);
}
static void seed_metadata(BunkerTestRelay *relay, const char *hex, const char *key, guint kind, const char *tags) {
  g_autofree char *raw = g_strdup_printf("{\"pubkey\":\"%s\",\"kind\":%u,\"created_at\":1,\"content\":\"\",\"tags\":%s}", hex, kind, tags);
  NostrEvent *event = nostr_event_new(); g_assert_cmpint(nostr_event_deserialize(event, raw), ==, 0);
  g_assert_cmpint(nostr_event_sign(event, key), ==, 0);
  g_autofree char *signed_json = nostr_event_serialize_compact(event); nostr_event_free(event);
  json_array_add_element(bunker_test_relay_events(relay), json_from_string(signed_json, NULL));
}
static void bootstrap_is_own_outbox(GSettings *preferences) {
  const char *key = "0000000000000000000000000000000000000000000000000000000000000002";
  g_autofree char *hex = nostr_key_get_public(key); guint8 pk[32];
  for (guint i = 0; i < 32; i++) { char byte[3] = {hex[i*2], hex[i*2+1], 0}; pk[i] = g_ascii_strtoull(byte, NULL, 16); }
  char *npub = NULL; g_assert_cmpint(nostr_nip19_encode_npub(pk, &npub), ==, 0);
  BunkerTestRelay *relay = bunker_test_relay_new(); BootstrapProbe probe = {.hex = hex, .own_outbox = TRUE};
  bunker_test_relay_set_request_callback(relay, bootstrap_request, &probe);
  g_autofree char *tags = g_strdup_printf("[[\"r\",\"%s\",\"write\"]]", bunker_test_relay_url(relay));
  seed_metadata(relay, hex, key, 10002, tags);
  seed_metadata(relay, hex, key, 10063, "[[\"server\",\"https://images.example/\"]]");
  const char *urls[] = {bunker_test_relay_url(relay), NULL};
  g_settings_set_strv(preferences, "profile-bootstrap-relays", urls);
  GAsyncResult *result = NULL;
  grotto_profile_service_async(NULL, NULL, GROTTO_PROFILE_FETCH, npub, NULL, NULL, host_result, &result); WAIT(result);
  g_autoptr(GError) error = NULL; g_autoptr(GrottoProfileInfo) info = g_task_propagate_pointer(G_TASK(result), &error); g_object_unref(result);
  g_assert_no_error(error); g_assert_nonnull(info); g_assert_cmpuint(probe.requests, ==, 2);
  g_assert_cmpstr(info->bootstrap_relays[0], ==, urls[0]); g_assert_cmpstr(info->publish_relays[0], ==, urls[0]);
  g_autofree char *cache = g_strdup_printf("%s/grotto/profiles/%s-10063.json", g_get_user_cache_dir(), hex);
  g_assert_true(g_file_test(cache, G_FILE_TEST_IS_REGULAR));
  g_assert_cmpuint(bunker_test_relay_auth_count(relay), ==, 0);
  bunker_test_relay_free(relay); g_free(npub);
}
#ifdef __linux__
static void crop_picker_cancel(SignerWindow *window, AdwDialog *editor) {
  g_autoptr(GdkPixbuf) pixels = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 64, 32); gdk_pixbuf_fill(pixels, 0x7faaffff);
  g_autofree char *path = g_build_filename(g_get_user_cache_dir(), "crop-fixture.png", NULL);
  g_assert_true(gdk_pixbuf_save(pixels, path, "png", NULL, "tEXt::Comment", "private metadata fixture", NULL));
  g_signal_emit_by_name(find(GTK_WIDGET(editor), "Choose Avatar…"), "clicked");
  GtkFileChooser *chooser = NULL; GListModel *windows = gtk_window_get_toplevels();
  guint timer = g_timeout_add_seconds(30, timeout, "real crop file chooser");
  while (!chooser) {
    for (guint i = 0; i < g_list_model_get_n_items(windows); i++) {
      GtkWidget *candidate = g_list_model_get_item(windows, i);
      if (GTK_IS_FILE_CHOOSER(candidate) && gtk_widget_get_mapped(candidate) && gtk_window_get_transient_for(GTK_WINDOW(candidate)) == GTK_WINDOW(window)) chooser = GTK_FILE_CHOOSER(candidate);
      else g_object_unref(candidate);
      if (chooser) break;
    }
    if (!chooser) g_main_context_iteration(NULL, TRUE);
  }
  g_source_remove(timer);
  g_autoptr(GFile) file = g_file_new_for_path(path); g_assert_true(gtk_file_chooser_set_file(chooser, file, NULL));
  guint frames = 0; gtk_widget_add_tick_callback(GTK_WIDGET(chooser), presented, &frames, NULL); WAIT(frames == 3);
  GtkWidget *accept = gtk_dialog_get_widget_for_response(GTK_DIALOG(chooser), GTK_RESPONSE_ACCEPT); WAIT(gtk_widget_is_sensitive(accept));
  g_signal_emit_by_name(accept, "clicked"); g_object_unref(chooser);
  AdwDialog *visible = NULL;
  WAIT((visible = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window))) && ADW_IS_ALERT_DIALOG(visible));
  g_assert_cmpstr(adw_alert_dialog_get_heading(ADW_ALERT_DIALOG(visible)), ==, "Crop and Upload Profile Image?");
  GtkWidget *box = adw_alert_dialog_get_extra_child(ADW_ALERT_DIALOG(visible));
  guint ranges = 0;
  for (GtkWidget *child = gtk_widget_get_first_child(box); child; child = gtk_widget_get_next_sibling(child))
    if (GTK_IS_RANGE(child)) { gtk_range_set_value(GTK_RANGE(child), ranges++ ? 1 : 2); }
  g_assert_cmpuint(ranges, ==, 3);
  GtkWidget *picture = gtk_widget_get_first_child(box); g_assert_true(GTK_IS_PICTURE(picture));
  GdkPaintable *crop = gtk_picture_get_paintable(GTK_PICTURE(picture)); g_assert_true(GDK_IS_TEXTURE(crop));
  g_assert_cmpint(gdk_texture_get_width(GDK_TEXTURE(crop)), ==, 16); g_assert_cmpint(gdk_texture_get_height(GDK_TEXTURE(crop)), ==, 16);
  frames = 0; gtk_widget_add_tick_callback(GTK_WIDGET(visible), presented, &frames, NULL); WAIT(frames == 3);
  g_signal_emit_by_name(find(GTK_WIDGET(visible), "Cancel"), "clicked");
  WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == editor && gtk_widget_is_sensitive(find(GTK_WIDGET(editor), "Save")));
  g_assert_cmpint(g_remove(path), ==, 0);
}
#endif
static void profile_activate(GApplication *application, gpointer data) {
  (void)data; AdwApplication *app = ADW_APPLICATION(application);
  NostrcTestBus *bus = private_bus;
  GDBusConnection *connection = nostrc_test_bus_connect(bus);
  const char *sk = "0000000000000000000000000000000000000000000000000000000000000001";
  g_autofree char *hex = nostr_key_get_public(sk); guint8 pk[32];
  for (guint i = 0; i < 32; i++) { char byte[3] = {hex[2*i], hex[2*i+1], 0}; pk[i] = g_ascii_strtoull(byte, NULL, 16); }
  char *npub = NULL; g_assert_cmpint(nostr_nip19_encode_npub(pk, &npub), ==, 0);
  GSettings *preferences = settings_manager_get_gsettings(settings_manager_get_default());
  g_settings_set_boolean(preferences, "profile-bootstrap-enabled", FALSE);
  /* Opt-out: empty configuration makes no network connection and remains editable. */
  GAsyncResult *empty = NULL;
  grotto_profile_service_async(NULL, NULL, GROTTO_PROFILE_FETCH, npub, NULL, NULL, host_result, &empty); WAIT(empty);
  g_autoptr(GError) empty_error = NULL;
  GrottoProfileInfo *missing = g_task_propagate_pointer(G_TASK(empty), &empty_error); g_object_unref(empty);
  g_assert_no_error(empty_error); g_assert_nonnull(missing); g_assert_true(missing->no_relays); g_assert_false(missing->published); grotto_profile_info_free(missing);
  g_autoptr(GrottoProfileInfo) invalid_address = grotto_profile_info_copy(NULL);
  g_free(invalid_address->fields[GROTTO_PROFILE_NIP05]); invalid_address->fields[GROTTO_PROFILE_NIP05] = g_strdup("Invalid@example.com");
  empty = NULL; grotto_profile_service_async(NULL, NULL, GROTTO_PROFILE_VERIFY_NIP05, npub, invalid_address, NULL, host_result, &empty); WAIT(empty);
  GrottoProfileInfo *checked = g_task_propagate_pointer(G_TASK(empty), &empty_error); g_object_unref(empty);
  g_assert_no_error(empty_error); g_assert_cmpint(checked->nip05_status, ==, GROTTO_NIP05_INVALID); grotto_profile_info_free(checked);
  g_settings_set_boolean(preferences, "use-tor-for-relays", TRUE);
  empty = NULL; grotto_profile_service_async(NULL, NULL, GROTTO_PROFILE_VERIFY_NIP05, npub, invalid_address, NULL, host_result, &empty); WAIT(empty);
  checked = g_task_propagate_pointer(G_TASK(empty), &empty_error); g_object_unref(empty);
  g_assert_no_error(empty_error); g_assert_cmpint(checked->nip05_status, ==, GROTTO_NIP05_UNAVAILABLE); grotto_profile_info_free(checked);
  g_settings_set_boolean(preferences, "use-tor-for-relays", FALSE);
  BunkerTestRelay *bootstrap = bunker_test_relay_new(), *read_only = bunker_test_relay_new();
  BootstrapProbe probe = {.hex = hex, .relay = bootstrap}; bunker_test_relay_set_request_callback(bootstrap, bootstrap_request, &probe);
  bunker_test_relay_set_event_callback(bootstrap, forbidden_bootstrap_publish, NULL);
  const char *bootstrap_urls[] = {bunker_test_relay_url(bootstrap), NULL};
  g_settings_set_strv(preferences, "profile-bootstrap-relays", bootstrap_urls); g_settings_set_boolean(preferences, "profile-bootstrap-enabled", TRUE);
  empty = NULL; grotto_profile_service_async(NULL, NULL, GROTTO_PROFILE_FETCH, npub, NULL, NULL, host_result, &empty); WAIT(empty);
  missing = g_task_propagate_pointer(G_TASK(empty), &empty_error); g_object_unref(empty);
  g_assert_no_error(empty_error); g_assert_nonnull(missing); g_assert_true(missing->bootstrap_used); g_assert_false(missing->published);
  g_assert_null(missing->publish_relays[0]);
  empty = NULL; grotto_profile_service_async(NULL, NULL, GROTTO_PROFILE_SAVE, npub, missing, NULL, host_result, &empty); WAIT(empty);
  g_assert_null(g_task_propagate_pointer(G_TASK(empty), &empty_error)); g_object_unref(empty);
  g_assert_error(empty_error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND); g_clear_error(&empty_error); grotto_profile_info_free(missing);
  guint bc, br, bp; bunker_test_relay_stats(bootstrap, &bc, &br, &bp); g_assert_cmpuint(bp, ==, 0);
  bootstrap_auth_refused(connection, npub, bootstrap, &probe);
  bootstrap_is_own_outbox(preferences);
  g_settings_set_strv(preferences, "profile-bootstrap-relays", bootstrap_urls);
  guint image_contacts = 0;
  g_autoptr(GSocketService) image_server = g_socket_service_new();
  g_autoptr(GSocketAddress) address = g_inet_socket_address_new_from_string("127.0.0.1", 0); GSocketAddress *effective = NULL;
  g_assert_true(g_socket_listener_add_address(G_SOCKET_LISTENER(image_server), address, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL, &effective, NULL));
  g_autofree char *image = g_strdup_printf("https://127.0.0.1:%u/tracker.png", g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(effective))); g_object_unref(effective);
  g_signal_connect(image_server, "incoming", G_CALLBACK(image_contact), &image_contacts); g_socket_service_start(image_server);
  BunkerTestRelay *relay = bunker_test_relay_new(); seed_profiles(relay, hex, sk, image);
#ifdef __linux__
  seed_metadata(relay, hex, sk, 10063, "[[\"server\",\"https://images.example/\"]]");
#endif
  guint initial_events = json_array_get_length(bunker_test_relay_events(relay));
  g_autofree char *outbox_tags = g_strdup_printf("[[\"r\",\"%s\",\"write\"],[\"r\",\"%s\",\"read\"]]", bunker_test_relay_url(relay), bunker_test_relay_url(read_only));
  seed_metadata(bootstrap, hex, sk, 10002, outbox_tags);
  g_autofree char *dm_tags = g_strdup_printf("[[\"relay\",\"%s\"]]", bunker_test_relay_url(read_only));
  seed_metadata(bootstrap, hex, sk, 10050, dm_tags);
  g_setenv("NOSTR_SIGNER_SECKEY_HEX", sk, TRUE);
  AccountsStore *accounts = accounts_store_get_default(); g_assert_true(accounts_store_add(accounts, npub, "Everyday", NULL));
  g_settings_set_string(settings_manager_get_gsettings(settings_manager_get_default()), "default-identity", npub);
  gboolean ready = FALSE; guint watch = g_bus_watch_name_on_connection(connection, "org.nostr.Signer", 0, daemon_ready, NULL, &ready, NULL);
  guint gui_name = g_bus_own_name_on_connection(connection, "org.nostr.Grotto", 0, NULL, NULL, NULL, NULL);
  Approval approval = {.bus = connection, .relay = bunker_test_relay_url(relay)};
  guint completions = g_dbus_connection_signal_subscribe(connection, "org.nostr.Signer", "org.nostr.Signer", "ApprovalCompleted", "/org/nostr/signer", NULL, 0, completed, &approval, NULL);
  guint subscription = g_dbus_connection_signal_subscribe(connection, "org.nostr.Signer", "org.nostr.Signer", "ApprovalRequested", "/org/nostr/signer", NULL, 0, review, &approval, NULL);
  const char *command[] = {PROFILE_DAEMON_BIN, NULL};
  GSubprocess *daemon = nostrc_test_bus_spawn_supervised(bus, "profile-daemon.log", NULL, command); g_assert_nonnull(daemon); WAIT(ready); g_bus_unwatch_name(watch);
  g_autofree char *mismatch = g_strdup_printf("{\"kind\":0,\"pubkey\":\"%064d\",\"created_at\":1,\"tags\":[],\"content\":\"{}\"}", 0);
  invalid_profile(connection, npub, bunker_test_relay_url(relay), mismatch);
  g_autofree char *tagged = g_strdup_printf("{\"kind\":0,\"pubkey\":\"%s\",\"created_at\":1,\"tags\":[[\"t\",\"smuggled\"]],\"content\":\"{}\"}", hex);
  invalid_profile(connection, npub, bunker_test_relay_url(relay), tagged);
  g_settings_set_string(preferences, "default-identity", "");
  gboolean window_gone = FALSE;
  SignerWindow *window = signer_window_new(app); g_object_ref_sink(window);
  g_autoptr(GrottoApprovalController) controller = grotto_approval_controller_new(G_APPLICATION(app), connection);
  approval.controller = controller;
  signer_window_set_pending_group(window, grotto_approval_pending_group_new(controller));
  g_object_weak_ref(G_OBJECT(window), finalised, &window_gone);
  diagnostic_window = GTK_WIDGET(window);
  gtk_window_set_default_size(GTK_WINDOW(window), 420, 720); gtk_window_present(GTK_WINDOW(window));
  signer_window_show_page(window, "identity");
  GtkStack *stack = GTK_STACK(gtk_widget_get_template_child(GTK_WIDGET(window), TYPE_SIGNER_WINDOW, "panel_stack"));
  GtkWidget *panel = gtk_stack_get_child_by_name(stack, "identity"); g_assert_true(GROTTO_IS_IDENTITY_PANEL(panel));
  g_assert_true(grotto_panel_has_profile_host(GROTTO_PANEL(panel)));
  WAIT(find(panel, "Edit Profile…") && gtk_widget_get_visible(find(panel, "Edit Profile…")) && gtk_widget_get_sensitive(find(panel, "Edit Profile…")));
  g_assert_nonnull(find(panel, "Newest")); g_assert_null(find(panel, "Older"));
  /* Real panel -> identity service -> daemon -> shared persistent settings. */
  GtkWidget *use_default = GTK_WIDGET(gtk_widget_get_template_child(panel, GROTTO_TYPE_IDENTITY_PANEL, "set_default"));
  GtkWidget *default_badge = GTK_WIDGET(gtk_widget_get_template_child(panel, GROTTO_TYPE_IDENTITY_PANEL, "default_check"));
  g_assert_true(gtk_widget_get_visible(use_default));
  WAIT(gtk_widget_is_sensitive(use_default));
  g_signal_emit_by_name(use_default, "clicked");
  WAIT(gtk_widget_get_visible(default_badge));
  g_autofree char *active = g_settings_get_string(preferences, "default-identity"); g_assert_cmpstr(active, ==, npub);
  AdwBanner *reminder = ADW_BANNER(gtk_widget_get_template_child(panel, GROTTO_TYPE_IDENTITY_PANEL, "banner"));
  AdwActionRow *backup = ADW_ACTION_ROW(gtk_widget_get_template_child(panel, GROTTO_TYPE_IDENTITY_PANEL, "backup_row"));
  g_assert_true(adw_banner_get_revealed(reminder));
  GtkWidget *dismiss = GTK_WIDGET(gtk_widget_get_template_child(panel, GROTTO_TYPE_IDENTITY_PANEL, "dismiss_backup"));
  WAIT(gtk_widget_is_sensitive(dismiss));
  g_signal_emit_by_name(dismiss, "clicked"); WAIT(!adw_banner_get_revealed(reminder));
  g_assert_cmpstr(adw_action_row_get_subtitle(backup), ==, "Not backed up");
  g_assert_true(grotto_panels_backup_banner_dismissed(npub));
  g_assert_false(grotto_panels_backup_banner_dismissed("different-public-identity"));
  g_autoptr(GrottoPanel) remount = g_object_ref_sink(GROTTO_PANEL(grotto_identity_panel_new(grotto_panel_get_service(GROTTO_PANEL(panel)), npub)));
  g_assert_false(adw_banner_get_revealed(ADW_BANNER(gtk_widget_get_template_child(GTK_WIDGET(remount), GROTTO_TYPE_IDENTITY_PANEL, "banner"))));
  g_clear_object(&remount);
  guint bootstrap_requests = probe.requests;
  g_assert_cmpuint(bootstrap_requests, >=, 3);
  g_autofree char *dm_cache = g_strdup_printf("%s/grotto/profiles/%s-10050.json", g_get_user_cache_dir(), hex);
  g_assert_true(g_file_test(dm_cache, G_FILE_TEST_IS_REGULAR));
  guint before_retry = image_contacts;
  g_signal_emit_by_name(find(panel, "Refresh Profile"), "clicked");
  WAIT(gtk_widget_is_sensitive(find(panel, "Edit Profile…")));
  /* Fresh metadata still retries the failed picture. Observe that request
   * before measuring the subsequent images-off and Save/review boundaries. */
  WAIT(image_contacts > before_retry);
  g_assert_cmpuint(probe.requests, ==, bootstrap_requests);
  guint rc, rr, rp; bunker_test_relay_stats(read_only, &rc, &rr, &rp); g_assert_cmpuint(rc, ==, 0);
  g_assert_cmpuint(image_contacts, >, 0);
  guint automatic_contacts = image_contacts;
  g_settings_set_boolean(preferences, "load-profile-images", FALSE);
  g_signal_emit_by_name(find(panel, "Refresh Profile"), "clicked");
  WAIT(gtk_widget_is_sensitive(find(panel, "Edit Profile…")));
  g_assert_cmpuint(image_contacts, ==, automatic_contacts);
  g_assert_null(find(panel, "Load Profile Images…"));
  g_assert_null(find(panel, "Some profile images could not be loaded. Check the URLs or try again"));
  g_assert_null(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)));
  g_settings_set_boolean(preferences, "load-profile-images", TRUE);
  g_signal_emit_by_name(find(panel, "Edit Profile…"), "clicked");
  AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)); g_assert_nonnull(dialog);
  guint frames = 0; gtk_widget_add_tick_callback(GTK_WIDGET(dialog), presented, &frames, NULL); WAIT(frames == 3);
#ifdef __linux__
  crop_picker_cancel(window, dialog); /* Real chooser -> crop controls -> Cancel; no upload authorization. */
#endif
  gtk_editable_set_text(GTK_EDITABLE(find(GTK_WIDGET(dialog), "Name")), "alice");
  gtk_editable_set_text(GTK_EDITABLE(find(GTK_WIDGET(dialog), "Display Name")), "Alice");
  adw_switch_row_set_active(ADW_SWITCH_ROW(find(GTK_WIDGET(dialog), "Automated Account (Bot)")), TRUE);
  /* Save learns a relay list from a new bootstrap contact, not merely the
   * context previously rendered in the editor. The real review must show it. */
  BunkerTestRelay *save_bootstrap = bunker_test_relay_new();
  seed_metadata(save_bootstrap, hex, sk, 10002, outbox_tags);
  g_autofree char *relay_cache = g_strdup_printf("%s/grotto/profiles/%s-10002.json", g_get_user_cache_dir(), hex);
  g_assert_cmpint(g_remove(relay_cache), ==, 0);
  const char *save_lookup[] = {bunker_test_relay_url(save_bootstrap), NULL};
  g_settings_set_strv(preferences, "profile-bootstrap-relays", save_lookup); approval.discovery = save_lookup[0];
  GtkWidget *save = find(GTK_WIDGET(dialog), "Save"); g_assert_true(gtk_widget_is_sensitive(save));
  GrottoPanelsService *service = grotto_panel_get_service(GROTTO_PANEL(panel));
  /* Opening the real form can overlap a daemon snapshot refresh. Wait for
   * current authority, not only the last rendered button sensitivity. */
  WAIT(grotto_panels_service_can(service, GROTTO_PANEL_SET_IDENTITY_LABEL));
  g_assert_false(gn_session_manager_is_locked(gn_session_manager_get_default()));
  g_signal_emit_by_name(save, "clicked");
  WAIT(approval.decisions == 1 && !adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)));
  g_assert_cmpuint(approval.reviews, ==, 1);
  JsonArray *events = bunker_test_relay_events(relay); g_assert_cmpuint(json_array_get_length(events), ==, initial_events + 1);
  g_autofree char *json = json_to_string(json_array_get_element(events, initial_events), FALSE);
  NostrEvent *event = nostr_event_new(); g_assert_cmpint(nostr_event_deserialize_signed(event, json, NULL), ==, NOSTR_EVENT_VALIDATION_OK);
  g_assert_cmpint(nostr_event_validate(event, NULL), ==, NOSTR_EVENT_VALIDATION_OK); g_assert_cmpint(nostr_event_get_kind(event), ==, 0); g_assert_cmpstr(nostr_event_get_pubkey(event), ==, hex);
  g_assert_nonnull(strstr(nostr_event_get_content(event), "alice"));
  NostrEvent *reviewed = nostr_event_new(); char reviewed_id[65]; g_assert_cmpint(nostr_event_deserialize(reviewed, approval.reviewed), ==, 0);
  g_assert_cmpstr(nostr_event_get_content(event), ==, nostr_event_get_content(reviewed));
  g_assert_cmpint(nostr_event_compute_id(reviewed, reviewed_id), ==, NOSTR_EVENT_VALIDATION_OK);
  { g_autofree char *event_id = nostr_event_get_id(event); g_assert_cmpstr(event_id, ==, reviewed_id); } g_assert_cmpuint(nostr_tags_size(nostr_event_get_tags(event)), ==, 0); nostr_event_free(reviewed);
  g_autoptr(JsonParser) content = json_parser_new(); g_assert_true(json_parser_load_from_data(content, nostr_event_get_content(event), -1, NULL));
  g_assert_true(json_object_get_boolean_member(json_object_get_object_member(json_node_get_object(json_parser_get_root(content)), "extension"), "keep"));
  g_assert_true(json_object_get_boolean_member(json_node_get_object(json_parser_get_root(content)), "bot"));
  g_assert_cmpuint(probe.requests, ==, bootstrap_requests);
  bunker_test_relay_stats(bootstrap, &bc, &br, &bp); g_assert_cmpuint(bp, ==, 2);
  { g_autofree char *event_id = nostr_event_get_id(event); g_test_message("Published kind-0 event %s after exactly one review", event_id); } nostr_event_free(event);
  g_autofree char *cache = g_strdup_printf("%s/grotto/profiles/%s-0.json", g_get_user_cache_dir(), hex);
  g_assert_true(g_file_test(cache, G_FILE_TEST_IS_REGULAR));
  g_assert_nonnull(find(panel, "Alice"));
  g_assert_cmpuint(image_contacts, ==, automatic_contacts); /* Save/review do not resolve URLs. */
  guint connections, requests, published; bunker_test_relay_stats(relay, &connections, &requests, &published);
  g_assert_cmpuint(requests, >=, 3); /* initial fetch, Save discovery and post-publish EOSE re-fetch */
  /* Stop a second Save at the real daemon review, without signing/publishing. */
  WAIT(approval.completed == 1); approval.cancel_next = TRUE;
  g_signal_emit_by_name(find(panel, "Edit Profile…"), "clicked");
  dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window));
  frames = 0; gtk_widget_add_tick_callback(GTK_WIDGET(dialog), presented, &frames, NULL); WAIT(frames == 3);
  WAIT(grotto_panels_service_can(service, GROTTO_PANEL_SET_IDENTITY_LABEL));
  g_signal_emit_by_name(find(GTK_WIDGET(dialog), "Save"), "clicked");
  WAIT(approval.completed == 2 && find(GTK_WIDGET(dialog), "Stopped. Data may already have reached a server or relay. Refresh before saving again"));
  g_assert_false(approval.last_allowed); g_assert_cmpuint(json_array_get_length(events), ==, initial_events + 1);
  g_signal_emit_by_name(find(GTK_WIDGET(dialog), "Cancel"), "clicked");
  WAIT(!adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)));
  /* Missing host correlation is display-only: an ordinary Save still gets
   * exactly one review and completes through the unchanged real signer gate. */
  approval.cancel_next = FALSE; approval.fallback = TRUE;
  g_autoptr(GrottoProfileInfo) fallback_draft = grotto_profile_info_copy(NULL);
  g_free(fallback_draft->fields[GROTTO_PROFILE_NAME]); fallback_draft->fields[GROTTO_PROFILE_NAME] = g_strdup("alice");
  g_free(fallback_draft->fields[GROTTO_PROFILE_DISPLAY_NAME]); fallback_draft->fields[GROTTO_PROFILE_DISPLAY_NAME] = g_strdup("Alice");
  NostrEvent *baseline = nostr_event_new(); nostr_event_deserialize(baseline, json);
  fallback_draft->created_at = nostr_event_get_created_at(baseline); nostr_event_free(baseline);
  GAsyncResult *fallback_saved = NULL;
  grotto_profile_service_async(GTK_WINDOW(window), NULL, GROTTO_PROFILE_SAVE, npub, fallback_draft, NULL, host_result, &fallback_saved); WAIT(fallback_saved);
  g_autoptr(GError) fallback_error = NULL;
  g_autoptr(GrottoProfileInfo) fallback_profile = g_task_propagate_pointer(G_TASK(fallback_saved), &fallback_error); g_object_unref(fallback_saved);
  g_assert_no_error(fallback_error); g_assert_nonnull(fallback_profile); g_assert_true(fallback_profile->published);
  g_assert_cmpuint(approval.reviews, ==, 3); g_assert_cmpuint(approval.decisions, ==, 2);
  WAIT(approval.completed == 3 && !adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)));
  /* A fresh cache does not contact a disconnected relay or falsely declare
   * offline. The stale background failure retains the same signed profile. */
  bunker_test_relay_free(relay); relay = NULL;
  g_signal_emit_by_name(find(panel, "Refresh Profile"), "clicked");
  WAIT(gtk_widget_get_sensitive(find(panel, "Edit Profile…")));
  g_assert_nonnull(find(panel, "Alice")); g_assert_null(find(panel, "Offline — showing the saved profile"));
  g_autofree char *stamp = g_strdup_printf("%s/grotto/profiles/%s-fetch.ini", g_get_user_cache_dir(), hex);
  cache_test_stamp(stamp, g_get_real_time() / G_USEC_PER_SEC - 901);
  GAsyncResult *offline_read = NULL;
  grotto_profile_service_async(GTK_WINDOW(window), NULL, GROTTO_PROFILE_FETCH, npub, NULL, NULL, host_result, &offline_read); WAIT(offline_read);
  g_autoptr(GrottoProfileInfo) offline_profile = g_task_propagate_pointer(G_TASK(offline_read), &fallback_error); g_object_unref(offline_read);
  g_assert_no_error(fallback_error); g_assert_nonnull(offline_profile);
  g_assert_cmpstr(offline_profile->fields[GROTTO_PROFILE_DISPLAY_NAME], ==, "Alice");
  WAIT(cached_offline(service, npub));
  WAIT(find(panel, "Offline — showing the saved profile"));
  g_assert_nonnull(find(panel, "Alice")); g_assert_cmpuint(approval.reviews, ==, 3);
  bunker_test_relay_free(save_bootstrap); bunker_test_relay_free(bootstrap); bunker_test_relay_free(read_only);
  g_socket_service_stop(image_server);
  diagnostic_window = NULL;
  grotto_approval_controller_stop(controller);
  gtk_window_destroy(GTK_WINDOW(window)); g_object_unref(window); WAIT(window_gone);
  g_dbus_connection_signal_unsubscribe(connection, subscription); g_dbus_connection_signal_unsubscribe(connection, completions); g_bus_unown_name(gui_name);
  g_subprocess_send_signal(daemon, SIGTERM); g_assert_true(g_subprocess_wait_check(daemon, NULL, NULL));
  accounts_store_free(accounts_store_get_default()); settings_manager_free(settings_manager_get_default());
  g_free(approval.reviewed); g_free(approval.request); g_free(npub); g_application_quit(application);
}
static void authorization_preview(void) {
  const char *hex = "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798";
  guint8 pk[32]; for (guint i = 0; i < 32; i++) { char byte[3] = {hex[i*2], hex[i*2+1], 0}; pk[i] = g_ascii_strtoull(byte, NULL, 16); }
  char *npub = NULL; g_assert_cmpint(nostr_nip19_encode_npub(pk, &npub), ==, 0);
  for (guint i = 0; i < 2; i++) {
    guint kind = i ? 22242 : 24242;
    g_autofree char *tags = i ? g_strdup("[[\"relay\",\"wss://private.example/\"],[\"challenge\",\"challenge-fixture\"]]") :
      g_strdup_printf("[[\"t\",\"upload\"],[\"x\",\"%064d\"],[\"expiration\",\"%" G_GINT64_FORMAT "\"]]", 1, g_get_real_time()/G_USEC_PER_SEC+300);
    g_autofree char *raw = g_strdup_printf("{\"kind\":%u,\"pubkey\":\"%s\",\"created_at\":1,\"content\":\"\",\"tags\":%s}", kind, hex, tags);
    GVariantBuilder summary, info; g_variant_builder_init(&summary, G_VARIANT_TYPE_VARDICT); g_variant_builder_init(&info, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&summary, "{sv}", "management_event_json", g_variant_new_string(raw));
    if (i) g_variant_builder_add(&summary, "{sv}", "auth_relay", g_variant_new_string("wss://private.example/"));
    const char *keys[] = {"operation", "transport", "purpose", "identity", "reason", "request_id"};
    const char *values[] = {"sign_event", "MANAGEMENT", "profile-management", npub, i ? "wss://private.example/" : "https://images.example/\nhttps://fallback.example/", "authorization-request"};
    for (guint k = 0; k < G_N_ELEMENTS(keys); k++) g_variant_builder_add(&info, "{sv}", keys[k], g_variant_new_string(values[k]));
    g_variant_builder_add(&info, "{sv}", "event_kind", g_variant_new_uint32(kind)); g_variant_builder_add(&info, "{sv}", "event_summary", g_variant_builder_end(&summary));
    g_autoptr(GVariant) snapshot = g_variant_ref_sink(g_variant_builder_end(&info)); g_assert_true(gnostr_approval_info_can_approve(snapshot));
    GnostrApprovalDialog *dialog = g_object_ref_sink(gnostr_approval_dialog_new()); gnostr_approval_dialog_set_info(dialog, snapshot, "Grotto");
    GtkLabel *preview = GTK_LABEL(gtk_widget_get_template_child(GTK_WIDGET(dialog), GNOSTR_TYPE_APPROVAL_DIALOG, "content_preview"));
    const char *text = gtk_label_get_text(preview);
    if (i) { g_assert_nonnull(strstr(text, "challenge-fixture")); g_assert_nonnull(strstr(text, "wss://private.example/")); }
    else { g_assert_nonnull(strstr(text, "Action: upload")); g_assert_nonnull(strstr(text, "Blob SHA-256: ")); g_assert_nonnull(strstr(text, "Expires (UTC)")); g_assert_nonnull(strstr(text, "No server restriction")); }
    AdwActionRow *impact = ADW_ACTION_ROW(gtk_widget_get_template_child(GTK_WIDGET(dialog), GNOSTR_TYPE_APPROVAL_DIALOG, "row_impact"));
    g_assert_null(strstr(adw_action_row_get_subtitle(impact), "does not publish anything"));
    AdwActionRow *relay_row = ADW_ACTION_ROW(gtk_widget_get_template_child(GTK_WIDGET(dialog), GNOSTR_TYPE_APPROVAL_DIALOG, "row_relay"));
    GtkLabel *detail_row = GTK_LABEL(gtk_widget_get_template_child(GTK_WIDGET(dialog), GNOSTR_TYPE_APPROVAL_DIALOG, "label_details"));
    g_assert_cmpstr(adw_action_row_get_subtitle(relay_row), ==, "destinations: see Details");
    g_assert_true(gnostr_approval_info_can_approve(snapshot));
    const char *destinations[] = {i ? "wss://private.example/" : "https://images.example/", NULL};
    const char *bootstrap[] = {"wss://bootstrap.example/", NULL};
    gnostr_approval_dialog_set_profile_provenance(dialog, "another-request", destinations, bootstrap);
    g_assert_cmpstr(adw_action_row_get_subtitle(relay_row), ==, "destinations: see Details");
    gnostr_approval_dialog_set_profile_provenance(dialog, "authorization-request", destinations, bootstrap);
    g_assert_nonnull(strstr(adw_action_row_get_subtitle(relay_row), bootstrap[0]));
    g_assert_nonnull(strstr(gtk_label_get_text(detail_row), destinations[0]));
    g_assert_nonnull(strstr(gtk_label_get_text(detail_row), raw));
    g_assert_true(gnostr_approval_info_can_approve(snapshot));
    gnostr_approval_dialog_set_info(dialog, snapshot, "Grotto");
    g_assert_cmpstr(adw_action_row_get_subtitle(relay_row), ==, "destinations: see Details");
    if (!i) {
      const char *effect = adw_action_row_get_subtitle(impact);
      g_assert_nonnull(strstr(effect, "reviewed, cropped and re-encoded PNG"));
      g_assert_nonnull(strstr(effect, "without the original file's embedded metadata"));
      g_assert_nonnull(strstr(effect, "public immediately, independently of profile Save"));
      g_assert_nonnull(strstr(effect, "Stopping does not delete"));
      g_assert_null(strstr(effect, "uploads the original image"));
    }
    g_object_unref(dialog);
    GVariantDict invalid; g_variant_dict_init(&invalid, snapshot); g_variant_dict_insert(&invalid, "event_kind", "u", 1u);
    g_autoptr(GVariant) wrong = g_variant_ref_sink(g_variant_dict_end(&invalid)); g_assert_false(gnostr_approval_info_can_approve(wrong));
  }
  g_free(npub);
}
static void privacy_helpers(void) {
  g_autoptr(GdkPixbuf) source = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 2, 2); gdk_pixbuf_fill(source, 0x7faaffff);
  char *data = NULL; gsize length = 0;
  g_assert_true(gdk_pixbuf_save_to_buffer(source, &data, &length, "png", NULL, "tEXt::Comment", "GPS location metadata fixture", NULL));
  g_autoptr(GBytes) bytes = g_bytes_new_take(data, length);
  g_autoptr(GInputStream) stream = g_memory_input_stream_new_from_bytes(bytes);
  g_autoptr(GdkPixbuf) metadata = gdk_pixbuf_new_from_stream(stream, NULL, NULL);
  g_assert_cmpstr(gdk_pixbuf_get_option(metadata, "tEXt::Comment"), ==, "GPS location metadata fixture");
  g_autoptr(GdkTexture) preview = grotto_profile_decode_image(bytes, NULL, NULL); g_assert_nonnull(preview);
  const char *servers[] = {"https://images.example/", "https://fallback.example/", NULL};
  AdwAlertDialog *upload = g_object_ref_sink(grotto_profile_upload_confirmation(preview, FALSE, servers));
  const char *body = adw_alert_dialog_get_body(upload);
  g_assert_nonnull(strstr(body, "EXIF")); g_assert_nonnull(strstr(body, "re-encoded as PNG")); g_assert_nonnull(strstr(body, "public immediately"));
  g_assert_nonnull(strstr(body, "will not delete")); g_assert_nonnull(strstr(body, servers[0])); g_assert_nonnull(strstr(body, servers[1]));
  g_assert_cmpstr(adw_alert_dialog_get_default_response(upload), ==, "cancel"); g_object_unref(upload);
  g_autoptr(GBytes) clean = grotto_profile_crop_image(preview, FALSE, 1, .5, .5);
  g_autoptr(GInputStream) clean_stream = g_memory_input_stream_new_from_bytes(clean);
  g_autoptr(GdkPixbuf) clean_pixels = gdk_pixbuf_new_from_stream(clean_stream, NULL, NULL);
  g_assert_null(gdk_pixbuf_get_option(clean_pixels, "tEXt::Comment"));
  g_autoptr(GBytes) svg = g_bytes_new_static("<svg/>", 6); g_autoptr(GError) error = NULL;
  g_assert_null(grotto_profile_decode_image(svg, NULL, &error)); g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA); g_clear_error(&error);
  g_autoptr(GBytes) huge = g_bytes_new_take(g_malloc0(5*1024*1024+1), 5*1024*1024+1);
  g_assert_null(grotto_profile_decode_image(huge, NULL, &error)); g_assert_nonnull(error); g_clear_error(&error);
  g_autoptr(GdkPixbuf) wide = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 8193, 1); gdk_pixbuf_fill(wide, 0);
  data = NULL; g_assert_true(gdk_pixbuf_save_to_buffer(wide, &data, &length, "png", NULL, NULL));
  g_autoptr(GBytes) wide_bytes = g_bytes_new_take(data, length);
  g_assert_null(grotto_profile_decode_image(wide_bytes, NULL, &error)); g_assert_nonnull(error);
}
static void crop_and_nip05(void) {
  g_autoptr(GdkPixbuf) pixels = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 1200, 600);
  gdk_pixbuf_fill(pixels, 0xff0000ff);
  g_autoptr(GdkPixbuf) right = gdk_pixbuf_new_subpixbuf(pixels, 600, 0, 600, 600); gdk_pixbuf_fill(right, 0x0000ffff);
  g_autoptr(GdkTexture) texture = gdk_texture_new_for_pixbuf(pixels);
  g_autoptr(GBytes) left_bytes = grotto_profile_crop_image(texture, FALSE, 1, 0, .5);
  g_autoptr(GBytes) right_bytes = grotto_profile_crop_image(texture, FALSE, 1, 1, .5);
  g_autoptr(GdkTexture) left_image = gdk_texture_new_from_bytes(left_bytes, NULL);
  g_autoptr(GdkTexture) right_image = gdk_texture_new_from_bytes(right_bytes, NULL);
  g_assert_cmpint(gdk_texture_get_width(left_image), ==, 512); g_assert_cmpint(gdk_texture_get_height(left_image), ==, 512);
  g_autoptr(GdkPixbuf) left_pixels = gdk_pixbuf_get_from_texture(left_image);
  g_autoptr(GdkPixbuf) right_pixels = gdk_pixbuf_get_from_texture(right_image);
  g_assert_cmpuint(gdk_pixbuf_get_pixels(left_pixels)[0], ==, 255); g_assert_cmpuint(gdk_pixbuf_get_pixels(right_pixels)[2], ==, 255);
  g_autoptr(GBytes) banner = grotto_profile_crop_image(texture, TRUE, 1, .5, 0);
  g_autoptr(GdkTexture) banner_image = gdk_texture_new_from_bytes(banner, NULL);
  g_assert_cmpint(gdk_texture_get_width(banner_image), ==, 3 * gdk_texture_get_height(banner_image));
  g_autoptr(GBytes) zoomed = grotto_profile_crop_image(texture, FALSE, 2, .5, 1);
  g_autoptr(GdkTexture) zoomed_image = gdk_texture_new_from_bytes(zoomed, NULL);
  g_assert_cmpint(gdk_texture_get_width(zoomed_image), ==, 300); g_assert_cmpint(gdk_texture_get_height(zoomed_image), ==, 300);
  const char *hex = "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798";
  g_autofree char *valid = g_strdup_printf("{\"names\":{\"alice\":\"%s\",\"_\":\"%s\"}}", hex, hex);
  g_assert_cmpint(grotto_profile_nip05_response(valid, strlen(valid), "alice", hex), ==, GROTTO_NIP05_VERIFIED);
  g_assert_cmpint(grotto_profile_nip05_response(valid, strlen(valid), "_", hex), ==, GROTTO_NIP05_VERIFIED);
  g_assert_cmpint(grotto_profile_nip05_response(valid, strlen(valid), "other", hex), ==, GROTTO_NIP05_MISMATCH);
  g_assert_cmpint(grotto_profile_nip05_response("{}", 2, "alice", hex), ==, GROTTO_NIP05_UNAVAILABLE);
  g_assert_cmpint(grotto_profile_nip05_response("[", 1, "alice", hex), ==, GROTTO_NIP05_UNAVAILABLE);
  g_autofree char *upper = g_ascii_strup(valid, -1);
  g_assert_cmpint(grotto_profile_nip05_response(upper, strlen(upper), "alice", hex), !=, GROTTO_NIP05_VERIFIED);
}
static void profile_integration(void) {
  gboolean app_gone = FALSE;
  g_autoptr(AdwApplication) app = adw_application_new("org.nostr.Grotto.ProfileTest", G_APPLICATION_NON_UNIQUE);
  g_object_weak_ref(G_OBJECT(app), finalised, &app_gone);
  g_signal_connect(app, "activate", G_CALLBACK(profile_activate), NULL);
  g_assert_cmpint(g_application_run(G_APPLICATION(app), 0, NULL), ==, 0);
  g_clear_object(&app); WAIT(app_gone);
}
int main(int argc, char **argv) {
  if (g_getenv("GNOSTR_SKIP_UI_TESTS")) return 77;
  g_test_init(&argc, &argv, NULL); nostrc_test_tolerate_gdk_frame_warning();
  g_autofree char *binary = g_canonicalize_filename(argv[0], NULL); g_setenv("NOSTR_SIGNER_TEST_APPROVERS", binary, TRUE);
  g_autofree char *defaults = g_strconcat("event@", binary, NULL); g_setenv("NOSTR_SIGNER_TEST_DEFAULT_GRANTS", defaults, TRUE);
  g_autofree char *home = g_dir_make_tmp("grotto-profile-integration-XXXXXX", NULL); g_assert_nonnull(home);
  g_autofree char *config = g_build_filename(home, "config", NULL), *cache = g_build_filename(home, "cache", NULL);
  g_setenv("XDG_CONFIG_HOME", config, TRUE); g_setenv("XDG_CACHE_HOME", cache, TRUE);
  /* Both GUI and daemon use this test-owned XDG_CONFIG_HOME. Real keyfile
   * persistence exercises cross-process default changes without dconf state. */
  g_setenv("GSETTINGS_BACKEND", "keyfile", TRUE);
  private_bus = nostrc_test_bus_new(NOSTRC_TEST_BUS_FLAGS_NONE); nostrc_test_bus_up(private_bus);
  adw_init(); g_object_set(gtk_settings_get_default(), "gtk-enable-animations", FALSE, NULL);
  g_test_add_func("/signer/profile/bounded-empty-discovery", bounded_empty_discovery);
  g_test_add_func("/signer/profile/crop-and-nip05", crop_and_nip05);
  g_test_add_func("/signer/profile/authorization-preview", authorization_preview);
  g_test_add_func("/signer/profile/image-privacy-and-limits", privacy_helpers);
  g_test_add_func("/signer/profile/images-autoload-https-redirects", image_fetch_redirects);
  g_test_add_func("/signer/profile/cache-first", cache_first_profile);
  g_test_add_func("/signer/profile/images-reenable-and-retry", images_reenable_and_retry);
  g_test_add_func("/signer/profile/save-one-review-real-daemon", profile_integration);
  int result = g_test_run(); nostrc_test_bus_down(private_bus);
  g_autoptr(GFile) owned = g_file_new_for_path(home); remove_owned_tree(owned); return result;
}
