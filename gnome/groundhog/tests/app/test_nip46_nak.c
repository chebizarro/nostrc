/* GhNip46Session pairing against a real third-party signer: nak bunker
 * on a local relay (and on a second one for nostrconnect), through the
 * network-mode dispatcher as in the app: bunker:// and nostrconnect://
 * pairing, then get_public_key, sign_event and NIP-44 through the paired
 * session. Exits 77 (skipped)
 * when nak is not on PATH. (nostrc-p15n5.3) */
#include "gh-nip46-session.h"
#include "gh-nip46-session-private.h"
#include "wire-relay.h"
#include <nostr-event.h>
#include <nostr-keys.h>
#include <glib/gstdio.h>
#ifdef GROUNDHOG_NIP46_NET_TEST
#include "gh-net-session.h"
#include "gh-relay-net.h"
#endif

#define SIGNER_SECRET "7f4c11a9742721d66e40e321ca50b682c27f7422190c14a187525e69e604836a"

typedef struct { gboolean done; gchar *text; GError *error; } Result;

static void
pair_done(GObject *source, GAsyncResult *result, gpointer data)
{
  Result *out = data;
  out->text = gh_nip46_session_pair_finish(GH_NIP46_SESSION(source), result, &out->error);
  out->done = TRUE;
}

static void
call_done(GObject *source, GAsyncResult *result, gpointer data)
{
  Result *out = data;
  out->text = gh_nip46_session_call_finish(GH_NIP46_SESSION(source), result, &out->error);
  out->done = TRUE;
}

/* The timer only bounds failures. The main context wakes for relay, file
 * monitor and async-result events rather than spinning while idle. */
static gboolean
mark_done(gpointer data)
{
  *(gboolean *)data = TRUE;
  return G_SOURCE_REMOVE;
}

static void
await_flag(const gboolean *flag, guint seconds, const gchar *description)
{
  gboolean expired = FALSE;
  guint timer = g_timeout_add(seconds * 1000, mark_done, &expired);
  while (!*flag && !expired)
    g_main_context_iteration(NULL, TRUE);
  if (!expired)
    g_source_remove(timer);
  if (!*flag)
    g_error("Timed out waiting for %s", description);
}

static void
wait_result(Result *result)
{
  await_flag(&result->done, 20, "NIP-46 result");
}

static gchar *
rpc(GhNip46Session *session, const gchar *method, const gchar *const *params, gsize n)
{
  Result result = { 0 };
  gh_nip46_session_call_async(session, method, params, n, NULL, call_done, &result);
  wait_result(&result);
  g_assert_no_error(result.error);
  g_assert_nonnull(result.text);
  return result.text;
}

/* nak keeps its bunker state, and the control socket that nak bunker
 * connect talks to, under the home config dir: one home per run. */
static GSubprocess *
launch_signer(const gchar *home, const gchar *const *args, gboolean quiet)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
    G_SUBPROCESS_FLAGS_STDOUT_SILENCE | (quiet ? G_SUBPROCESS_FLAGS_STDERR_SILENCE : 0));
  /* nak uses the relative --config-path below for both ends of its Unix
   * control socket. An absolute HOME under macOS TMPDIR can exceed sun_path. */
  g_subprocess_launcher_set_cwd(launcher, home);
  g_subprocess_launcher_setenv(launcher, "HO" "ME", home, TRUE);
  g_subprocess_launcher_unsetenv(launcher, "XDG_CONFIG_" "HO" "ME");
  GSubprocess *signer = g_subprocess_launcher_spawnv(launcher, args, &error);
  g_assert_no_error(error);
  return signer;
}

static void
stop_signer(GSubprocess *signer)
{
  g_subprocess_force_exit(signer);
  g_subprocess_wait(signer, NULL, NULL);
  g_object_unref(signer);
}

static void
await_reqs(WireRelay *relay, guint count)
{
  gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
  while (relay->reqs < count && g_get_monotonic_time() < deadline)
    g_main_context_iteration(NULL, FALSE);
  g_assert_cmpuint(relay->reqs, >=, count);
}

static GSubprocess *
start_bunker(const gchar *nak, const gchar *home, WireRelay *relay)
{
  const gchar *args[] = { nak, "--config-path", ".", "bunker", "--sec", SIGNER_SECRET,
                         "--authorized-secrets", "groundhogpairing", relay->url, NULL };
  guint before = relay->reqs;
  GSubprocess *signer = launch_signer(home, args, TRUE);
  await_reqs(relay, before + 1);
  return signer;
}

static void
remove_tree(const gchar *path)
{
  GDir *dir = g_dir_open(path, 0, NULL);
  if (dir) {
    const gchar *name;
    while ((name = g_dir_read_name(dir))) {
      g_autofree gchar *child = g_build_filename(path, name, NULL);
      remove_tree(child);
    }
    g_dir_close(dir);
  }
  g_remove(path);
}

static void
exercise(GhNip46Session *session, const gchar *signer_pubkey)
{
  g_autofree gchar *pubkey = rpc(session, "get_public_key", NULL, 0);
  g_assert_cmpstr(pubkey, ==, signer_pubkey);
  gchar *unsigned_event = g_strdup_printf(
    "{'kind':1,'content':'hello from groundhog','tags':[],'created_at':%" G_GINT64_FORMAT "}",
    g_get_real_time() / G_USEC_PER_SEC);
  g_strdelimit(unsigned_event, "'", 34);
  const gchar *sign_params[] = { unsigned_event };
  g_autofree gchar *signed_json = rpc(session, "sign_event", sign_params, 1);
  g_free(unsigned_event);
  NostrEvent *event = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_signed(event, signed_json, NULL), ==,
                  NOSTR_EVENT_VALIDATION_OK);
  g_assert_cmpstr(nostr_event_get_pubkey(event), ==, signer_pubkey);
  g_assert_cmpstr(nostr_event_get_content(event), ==, "hello from groundhog");
  nostr_event_free(event);
  char *peer_secret = nostr_key_generate_private();
  char *peer = nostr_key_get_public(peer_secret);
  const gchar *enc_params[2];
  enc_params[0] = peer;
  enc_params[1] = "secret note";
  g_autofree gchar *ciphertext = rpc(session, "nip44_encrypt", enc_params, 2);
  const gchar *dec_params[2];
  dec_params[0] = peer;
  dec_params[1] = ciphertext;
  g_autofree gchar *plaintext = rpc(session, "nip44_decrypt", dec_params, 2);
  g_assert_cmpstr(plaintext, ==, "secret note");
  free(peer);
  free(peer_secret);
}

static void
test_bunker_uri(gconstpointer nak)
{
  WireRelay relay = { .serve = TRUE };
  relay_init(&relay);
  gchar *home = g_dir_make_tmp("groundhog-nak-XXXXXX", NULL);
  g_assert_nonnull(home);
  char *signer_pubkey = nostr_key_get_public(SIGNER_SECRET);
  GSubprocess *signer = start_bunker(nak, home, &relay);
  g_autofree gchar *escaped = g_uri_escape_string(relay.url, NULL, FALSE);
  g_autofree gchar *uri = g_strdup_printf("bunker://%s?relay=%s&secret=groundhogpairing",
                                          signer_pubkey, escaped);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNip46Session) session = gh_nip46_session_new_bunker(uri, NULL, NULL,
    NULL, NULL, NULL, &error);
  g_assert_no_error(error);
  Result paired = { 0 };
  gh_nip46_session_pair_async(session, NULL, pair_done, &paired);
  wait_result(&paired);
  g_assert_no_error(paired.error);
  g_assert_cmpstr(paired.text, ==, signer_pubkey);
  exercise(session, signer_pubkey);
  gh_nip46_session_cancel(session);
  g_free(paired.text);
  stop_signer(signer);
  free(signer_pubkey);
  remove_tree(home);
  g_free(home);
  relay_clear(&relay);
}

static void
socket_changed(GFileMonitor *monitor, GFile *file, GFile *other_file,
               GFileMonitorEvent event, gpointer data)
{
  (void)monitor;
  (void)other_file;
  if (event != G_FILE_MONITOR_EVENT_CREATED)
    return;
  g_autofree gchar *name = g_file_get_basename(file);
  if (g_strcmp0(name, "default") == 0)
    *(gboolean *)data = TRUE;
}

static void
session_ready(GhNip46Session *session, gpointer data)
{
  (void)session;
  *(gboolean *)data = TRUE;
}

static void
nostrconnect(const gchar *nak, gboolean other_relay)
{
  WireRelay relay = { .serve = TRUE };
  relay_init(&relay);
  WireRelay pairing = { .serve = TRUE };
  if (other_relay) relay_init(&pairing);
  gchar *home = g_dir_make_tmp("groundhog-nak-XXXXXX", NULL);
  g_assert_nonnull(home);
  char *signer_pubkey = nostr_key_get_public(SIGNER_SECRET);
  /* Monitor before starting the signer: its REQ and listening on the
   * independent control socket are separate readiness events. */
  g_autofree gchar *socket_dir = g_build_filename(home, "bunkerconn", NULL);
  g_assert_cmpint(g_mkdir(socket_dir, 0700), ==, 0);
  g_autoptr(GFile) directory = g_file_new_for_path(socket_dir);
  g_autoptr(GError) error = NULL;
  g_autoptr(GFileMonitor) monitor = g_file_monitor_directory(directory, 0, NULL, &error);
  g_assert_no_error(error);
  gboolean socket_ready = FALSE;
  g_signal_connect(monitor, "changed", G_CALLBACK(socket_changed), &socket_ready);
  GSubprocess *signer = start_bunker(nak, home, &relay);
  await_flag(&socket_ready, 10, "nak control socket");
  g_file_monitor_cancel(monitor);

  const gchar *relays[] = { other_relay ? pairing.url : relay.url, NULL };
  g_autofree gchar *uri = NULL;
  g_autoptr(GhNip46Session) session = gh_nip46_session_new_qr(relays, NULL, NULL,
    NULL, NULL, NULL, &uri, &error);
  g_assert_no_error(error);
  Result paired = { 0 };
  gboolean ready = gh_nip46_session_is_ready(session);
  gulong ready_id = g_signal_connect(session, "ready", G_CALLBACK(session_ready), &ready);
  gh_nip46_session_pair_async(session, NULL, pair_done, &paired);
  await_flag(&ready, 5, "NIP-46 response subscription");
  g_signal_handler_disconnect(session, ready_id);

  const gchar *args[] = { nak, "--config-path", ".", "bunker", "connect", uri, NULL };
  g_autoptr(GSubprocess) connect = launch_signer(home, args, FALSE);
  /* The command only writes the URI to the already-listening Unix socket.
   * The signer publishes its reply independently via the relay. */
  if (!g_subprocess_wait_check(connect, NULL, &error)) {
    stop_signer(signer);
    g_assert_no_error(error);
  }
  wait_result(&paired);
  g_assert_no_error(paired.error);
  g_assert_cmpstr(paired.text, ==, signer_pubkey);
  exercise(session, signer_pubkey);
  gh_nip46_session_cancel(session);
  g_free(paired.text);
  stop_signer(signer);
  free(signer_pubkey);
  remove_tree(home);
  g_free(home);
  relay_clear(&relay);
  if (other_relay) relay_clear(&pairing);
}

static void
test_nostrconnect(gconstpointer nak)
{
  nostrconnect(nak, FALSE);
}

static void
test_nostrconnect_other_relay(gconstpointer nak)
{
  nostrconnect(nak, TRUE);
}

int main(int argc, char **argv)
{
  g_test_init(&argc, &argv, NULL);
  gchar *nak = g_find_program_in_path("nak");
  if (nak == NULL)
    return 77; /* skipped: nak is not installed */
#ifdef GROUNDHOG_NIP46_NET_TEST
  GhNetSession *network = gh_net_session_new(NULL); /* SYSTEM mode, as the app */
  gh_relay_net_install(network);
#endif
  g_test_add_data_func("/groundhog/nip46/nak/bunker-uri", nak, test_bunker_uri);
  g_test_add_data_func("/groundhog/nip46/nak/nostrconnect", nak, test_nostrconnect);
  g_test_add_data_func("/groundhog/nip46/nak/nostrconnect-other-relay", nak,
                       test_nostrconnect_other_relay);
  return g_test_run();
}
