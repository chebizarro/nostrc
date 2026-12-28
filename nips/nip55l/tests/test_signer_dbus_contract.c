/* test_signer_dbus_contract — real-service D-Bus contract test (nostrc-tf3b).
 *
 * Spins up a supervised private session bus with NostrcTestBus, spawns the actual
 * nostr-signer-daemon on it, and drives the full round-trip through the
 * generated org.nostr.Signer glue: GetPublicKey → SignEvent (with a
 * pre-populated ACL) → parse and cryptographically verify the returned
 * event → named NIP44EncryptB64 / NIP44DecryptB64 variants → removed
 * conversation-key methods return UnknownMethod → GetRelays → StoreKey /
 * ClearKey (best-effort; libsecret required and skipped clean if absent).
 * Phase 3 (nostrc-bml6, needs gnome-keyring-daemon; skipped clean if absent)
 * runs a real Secret Service on the private bus: legacy-schema items seeded
 * before the daemon starts must be migrated to org.gnostr.Signer/identity
 * and be usable for SignEvent, StoreKey must write the unified schema, and
 * the per-keyring marker must stop a second migration pass. The keyring
 * starts with the v1 marker already present (a bml6 pass completed) plus
 * gnostr-client org.gnostr.NostrKey items (nostrc-e5nz): the v2 pass must
 * still import them, keep a label the signer already had for the same key,
 * and leave another application's item under that schema name alone.
 * Also asserts the daemon's error path shape: malformed input →
 * Error.InvalidInput; GetRelays on a fresh install → Error.NotFound;
 * mutations without the escape hatch → Error.PermissionDenied.
 *
 * Access control (nip55l 0.4.0; nostrc-y02q/phk4/1e31/eie5/f7hk): grants are
 * keyed on the principal the daemon derives from this process's bus
 * connection (computed here with the same signer_caller helpers and
 * cross-checked against ApprovalRequested), never on app_id. The gating
 * phase proves: decrypt/pubkey calls without a grant are parked and raise
 * ApprovalRequested; a spoofed web-origin app_id from a non-bridge process
 * does not inherit that origin's grant; remember → no second prompt, for the
 * empty selector and the npub selector alike; remembered decisions are per
 * kind; queued identical calls share one prompt; an untrusted process cannot
 * answer approvals; with no approval agent on the bus a prompt fails fast.
 * The typed-errors phase (nip55l 0.5.0) runs the daemon with a 1 s approval
 * TTL and a test-build key swap on every approval: after
 * EnableTypedApprovalErrors a connection gets ApprovalTimedOut /
 * NoApprovalAgent / IdentityChanged, while denials and every non-opted-in
 * caller still get ApprovalDenied; an opt-in sent without awaiting its reply
 * already applies to the next call on that connection.
 * The bridge phase runs this process as the trusted browser bridge
 * (test-build NOSTR_SIGNER_TEST_ORIGIN_BRIDGES) so origin grants apply.
 * The NIP-5F phase (nostrc-q23h) starts the daemon's opt-in socket and
 * proves every socket method goes through the same gate: the principal is
 * this process's (kernel peer credentials; on Linux identical to its D-Bus
 * principal, so grants are shared), an ungranted call raises
 * ApprovalRequested on the bus, remember/deny/grant-file entries apply,
 * the legacy signer-acl.ini and a claimed app_id do not, and a client that
 * hangs up while waiting drops its request.
 *
 * apps/grotto/tests/test-dbus.c:55-60,117-143 was the private-bus
 * pattern reference, but that test drives a mock: the point of this one is
 * that the real daemon speaks the same contract, using the exact GLib
 * service (signer_service_g.c → signer_dbus.[ch]) an installed system
 * would boot. The daemon binary path is baked in at compile time
 * (NIP55L_DAEMON_PATH) so the test never guesses at install locations.
 *
 * The daemon reads its identity from $NOSTR_SIGNER_SECKEY_HEX when the
 * caller supplies an empty selector, and its relays from
 * $XDG_CONFIG_HOME/nostr/relays.conf — both parked in a per-run tmp dir so
 * the running user's real signer state is never touched.
 */

#include <gio/gio.h>
#include "nostrc-test-bus.h"
#include <glib.h>
#include <glib/gstdio.h>

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <secure_buf.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <nostr-event.h>
#include <nostr-keys.h>
#include <nostr-utils.h>
#include <nostr/nip19/nip19.h>
#include <nostr/nip44/nip44.h>
#include <nostr/nip55l/error.h>

#ifdef NIP55L_TEST_HAVE_LIBSECRET
#include <libsecret/secret.h>
#include <nostr/nip55l/signer_ops.h>
#include "seahorse/secret_store.h"
#endif
#ifdef __APPLE__
#include <libproc.h>
#endif

#include "signer_caller.h"
#include "signer_permissions.h"
#include <nostr-kinds.h>

#ifndef NIP55L_DAEMON_PATH
#error "NIP55L_DAEMON_PATH must be defined by the build (path to nostr-signer-daemon)"
#endif

#define BUS_NAME     "org.nostr.Signer"
#define OBJ_PATH     "/org/nostr/signer"
#define IFACE        "org.nostr.Signer"

#define ERR_INVALID  "org.nostr.Signer.Error.InvalidInput"
#define ERR_NOT_FND  "org.nostr.Signer.Error.NotFound"
#define ERR_PERM     "org.nostr.Signer.Error.PermissionDenied"
#define ERR_DENIED   "org.nostr.Signer.Error.ApprovalDenied"
#define ERR_TIMED_OUT "org.nostr.Signer.Error.ApprovalTimedOut"
#define ERR_NO_AGENT  "org.nostr.Signer.Error.NoApprovalAgent"
#define ERR_IDENTITY  "org.nostr.Signer.Error.IdentityChanged"
#define APPROVER_NAME "org.nostr.Grotto"

#define CHECK(cond) do { if (!(cond)) { \
    g_printerr("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); exit(1); \
  } } while (0)

/* ---------------------------------------------------------------------------
 * Utilities
 * ------------------------------------------------------------------------- */

typedef struct { GMainLoop *loop; gboolean appeared; } WaitCtx;

static void on_appeared(GDBusConnection *c, const gchar *n, const gchar *o, gpointer ud) {
  (void)c; (void)n; (void)o;
  WaitCtx *w = ud; w->appeared = TRUE; g_main_loop_quit(w->loop);
}
static gboolean on_timeout(gpointer ud) {
  WaitCtx *w = ud; g_main_loop_quit(w->loop); return G_SOURCE_REMOVE;
}

static void wait_for_named(GDBusConnection *bus, const char *name, guint timeout_s) {
  WaitCtx w = { g_main_loop_new(NULL, FALSE), FALSE };
  guint watch = g_bus_watch_name_on_connection(bus, name,
                                               G_BUS_NAME_WATCHER_FLAGS_NONE,
                                               on_appeared, NULL, &w, NULL);
  guint to = g_timeout_add_seconds(timeout_s, on_timeout, &w);
  g_main_loop_run(w.loop);
  if (w.appeared) g_source_remove(to);
  g_bus_unwatch_name(watch);
  g_main_loop_unref(w.loop);
  CHECK(w.appeared);
}

static void wait_for_name(GDBusConnection *bus, guint timeout_s) {
  wait_for_named(bus, BUS_NAME, timeout_s);
}

static void on_vanished(GDBusConnection *c, const gchar *n, gpointer ud) {
  (void)c; (void)n;
  WaitCtx *w = ud; w->appeared = TRUE; g_main_loop_quit(w->loop);
}

/* Until the bus has dropped @name. The watcher asks GetNameOwner after its
 * NameOwnerChanged match is in place, so a name already gone is reported at
 * once and a later drop is not missed. */
static void wait_for_vanished(GDBusConnection *bus, const char *name, guint timeout_s) {
  WaitCtx w = { g_main_loop_new(NULL, FALSE), FALSE };
  guint watch = g_bus_watch_name_on_connection(bus, name,
                                               G_BUS_NAME_WATCHER_FLAGS_NONE,
                                               NULL, on_vanished, &w, NULL);
  guint to = g_timeout_add_seconds(timeout_s, on_timeout, &w);
  g_main_loop_run(w.loop);
  if (w.appeared) g_source_remove(to);
  g_bus_unwatch_name(watch);
  g_main_loop_unref(w.loop);
  CHECK(w.appeared);
}

/* Reusable-consent contract cases explicitly identify their test app. Plain
 * claimless methods on UID-only buses are covered by G15's refusal test, not
 * provisioned with the former shared claimed: authority. Invalid tuples are
 * deliberately left untouched so the wire still rejects their real signature. */
static const gchar *named_client_method(const gchar *method, GVariant **args, gchar **owned) {
  static const struct { const gchar *name, *signature; } methods[] = {
    {"GetPublicKey", NULL}, {"GetRelays", NULL},
    {"NIP04Encrypt", "(sss)"}, {"NIP04Decrypt", "(sss)"},
    {"NIP44Encrypt", "(sss)"}, {"NIP44Decrypt", "(sss)"},
    {"NIP44EncryptB64", "(sss)"}, {"NIP44DecryptB64", "(sss)"},
    {"DecryptZapEvent", "(ss)"}
  };
  for (guint i = 0; i < G_N_ELEMENTS(methods); i++) {
    if (strcmp(method, methods[i].name) ||
        (methods[i].signature ? !*args || !g_variant_is_of_type(*args, G_VARIANT_TYPE(methods[i].signature)) : *args != NULL)) continue;
    g_autoptr(GVariant) original = *args ? g_variant_ref_sink(*args) : NULL;
    GVariantBuilder tuple; g_variant_builder_init(&tuple, G_VARIANT_TYPE_TUPLE);
    for (gsize j = 0; original && j < g_variant_n_children(original); j++) {
      g_autoptr(GVariant) child = g_variant_get_child_value(original, j);
      g_variant_builder_add_value(&tuple, child);
    }
    g_variant_builder_add(&tuple, "s", "contract-test");
    *args = g_variant_builder_end(&tuple); *owned = g_strconcat(method, "ForApp", NULL); return *owned;
  }
  return method;
}
static GVariant *call(GDBusConnection *bus, const char *method, GVariant *args,
                      const char *reply_sig, GError **err) {
  g_autofree gchar *named = NULL; method = named_client_method(method, &args, &named);
  return g_dbus_connection_call_sync(bus, BUS_NAME, OBJ_PATH, IFACE, method,
                                     args, G_VARIANT_TYPE(reply_sig),
                                     G_DBUS_CALL_FLAGS_NONE, 10000, NULL, err);
}

static void write_file(const char *path, const char *body) {
  GError *err = NULL;
  CHECK(g_file_set_contents(path, body, -1, &err));
  CHECK(g_chmod(path, 0600) == 0);
}

/* Convert an npub-shaped identity to the raw 64-hex pubkey the tests need
 * to check who signed a returned event. */
static char *npub_to_hex(const char *npub) {
  uint8_t pk[32];
  CHECK(nostr_nip19_decode_npub(npub, pk) == 0);
  char *hex = g_malloc(65);
  for (int i = 0; i < 32; i++) g_snprintf(hex + 2 * i, 3, "%02x", pk[i]);
  hex[64] = '\0';
  return hex;
}

/* This process's executable as the daemon will see it (/proc/<pid>/exe or
 * proc_pidpath), and the principal the daemon derives for this connection. */
static char *self_exe(void) {
#if defined(__linux__)
  char *exe = g_file_read_link("/proc/self/exe", NULL);
  CHECK(exe != NULL);
  return exe;
#elif defined(__APPLE__)
  char buf[PROC_PIDPATHINFO_MAXSIZE];
  CHECK(proc_pidpath(getpid(), buf, sizeof buf) > 0);
  return g_strdup(buf);
#else
  CHECK(!"unsupported platform");
  return NULL;
#endif
}

static char *self_principal(void) {
  char *exe = self_exe();
  SignerCallerKind kind = SIGNER_CALLER_EXE;
  char *app = NULL;
#ifdef __linux__
  char *cg = NULL;
  if (g_file_get_contents("/proc/self/cgroup", &cg, NULL, NULL)) {
    SignerCallerKind k = SIGNER_CALLER_UNKNOWN;
    app = signer_caller_parse_cgroup(cg, &k);
    if (app) kind = k;
    g_free(cg);
  }
#endif
  char *p = signer_caller_build_principal(kind, app, exe);
  CHECK(p != NULL);
  g_free(app); g_free(exe);
  return p;
}

/* ---------------------------------------------------------------------------
 * Fixture: tmp dir tree + daemon subprocess on a supervised private bus.
 * ------------------------------------------------------------------------- */

typedef struct {
  NostrcTestBus *tbus;
  GSubprocess *keyring;  /* phase 3 only: gnome-keyring-daemon on tbus */
  GSubprocess *secrets;  /* identity phase only: this executable as a fake Secret Service */
  GSubprocess *daemon;
  GDBusConnection *bus;
  char *tmpdir;
  char *sk_hex;   /* the daemon's identity */
  char *pk_hex;   /* x-only pubkey hex */
  char *npub;     /* npub of the pk */
  char *principal; /* how the daemon identifies this process (app_id "") */
  char *grants_path;
  char *permission_fixture;
  gboolean attested; /* the bus reports our PID (Linux); FALSE on macOS */
} Ctx;
static GVariant *interactive(Ctx *ctx, const char *method, GVariant *args,
    const char *want_kind, const char *want_app_id, gboolean decision,
    gboolean remember, char **preview_out, GError **err_out);

/* ---------------------------------------------------------------------------
 * Exit cleanup (nostrc-oauv)
 * ------------------------------------------------------------------------- */

static void ctx_teardown(Ctx *ctx);

/* The fixture that is up, if any. */
static Ctx *live_ctx;

/* Removes @path and everything below it, best effort. Symlinks are removed,
 * not followed. */
static void rm_tree(const char *path) {
  GStatBuf st;
  if (g_lstat(path, &st) != 0) return;
  if (S_ISDIR(st.st_mode)) {
    GDir *d = g_dir_open(path, 0, NULL);
    const char *name;
    while (d && (name = g_dir_read_name(d))) {
      char *child = g_build_filename(path, name, NULL);
      rm_tree(child);
      g_free(child);
    }
    if (d) g_dir_close(d);
  }
  (void)g_remove(path);
}

/* Temporary directories made outside a fixture's tmpdir (the approval UI's
 * service dir, the NIP-5F socket dir). Removed with the fixture's tmpdir at
 * exit when a CHECK fails, so no run leaves anything in $TMPDIR or /tmp
 * (nostrc-1hvq8). */
static char *exit_dirs[4];

static void remove_at_exit(const char *dir) {
  for (size_t i = 0; i < G_N_ELEMENTS(exit_dirs); i++)
    if (!exit_dirs[i]) { exit_dirs[i] = g_strdup(dir); return; }
  CHECK(!"exit_dirs full");
}

/* Removes @dir now and forgets it. */
static void remove_dir_now(const char *dir) {
  for (size_t i = 0; i < G_N_ELEMENTS(exit_dirs); i++)
    if (exit_dirs[i] && strcmp(exit_dirs[i], dir) == 0) g_clear_pointer(&exit_dirs[i], g_free);
  rm_tree(dir);
}

/* CHECK failures still release fixture-owned children and connections. The
 * private bus lifeline also handles abnormal process death without a watcher. */
static void teardown_at_exit(void) {
  if (live_ctx) ctx_teardown(live_ctx);
  for (size_t i = 0; i < G_N_ELEMENTS(exit_dirs); i++)
    if (exit_dirs[i]) remove_dir_now(exit_dirs[i]);
}

/* Principal the daemon assigns to a call from this process naming @app. */
static char *pr_buf[16];
static guint pr_next;
static const char *pr(const Ctx *ctx, const char *app) {
  if (ctx->attested) return ctx->principal;
  g_free(pr_buf[pr_next]);
  pr_buf[pr_next] = g_strconcat("claimed:", app, NULL);
  const char *r = pr_buf[pr_next];
  pr_next = (pr_next + 1) % G_N_ELEMENTS(pr_buf);
  return r;
}

/* Trust knobs for one fixture (test-build daemon env overrides). */
typedef struct {
  gboolean approver;     /* this process may answer ApproveRequest */
  gboolean bridge;       /* this process may assert web origins */
  gboolean own_ui_name;  /* own org.nostr.Grotto (an approval agent is present) */
  /* Approval-UI file name next to the daemon's executable (nostrc-mevv);
   * NULL = none, SIBLING_SELF = this test binary's own name. */
  const char *sibling;
} Trust;
static const char SIBLING_SELF[] = "<self>";
static const Trust TRUST_UI = { TRUE, FALSE, TRUE, NULL };
/* No UI on the bus, but this executable is a trusted approver and (when
 * approval_ui_service_dir is set) activatable as org.nostr.Grotto. */
static const Trust TRUST_UI_ON_DEMAND = { TRUE, FALSE, FALSE, NULL };
/* An ordinary client: no trust at all. */
static const Trust TRUST_NONE = { FALSE, FALSE, FALSE, NULL };
static const char *approval_ui_service_dir;
/* nostrc-l1azx: argv prefix that starts the daemon in another PID namespace
 * than the private bus (as in a Flatpak sandbox); NULL = run it directly.
 * With a wrapper the daemon is expected to refuse, so nobody waits for it to
 * own the name and its stderr is kept for the assertion. */
static const char *const *daemon_wrapper;

/* pre_daemon runs on the private bus before the daemon is spawned (phase 3
 * starts a keyring and seeds legacy items there). extra_acl is appended to
 * the [SignEvent] section. */
typedef void (*PreDaemonFn)(Ctx *ctx, gpointer data);

/* Grants body: "@N" is replaced by the fixture identity's npub and "@P" by
 * this process's principal; without PID attestation (macOS) a line with @P
 * is emitted once per claimed app_id the phases use. */
static char *expand_line(const Ctx *ctx, const char *line, const char *principal) {
  GString *o = g_string_new(NULL);
  for (const char *p = line; *p; p++) {
    if (p[0] == '@' && p[1] == 'P') { g_string_append(o, principal); p++; }
    else if (p[0] == '@' && p[1] == 'N') { g_string_append(o, ctx->npub); p++; }
    else g_string_append_c(o, *p);
  }
  return g_string_free(o, FALSE);
}

/* Translate the old concise fixture notation into intentional exact v2
 * permissions. This is test provisioning, not migration: broad event allows
 * must never be fed to the running daemon as executable authority. */
static void seed_fixture_permissions(Ctx *ctx, const gchar *body, const gchar *npub) {
  if (!body) return;
  g_autofree gchar *dir = g_path_get_dirname(ctx->grants_path);
  g_autofree gchar *config = g_path_get_dirname(dir);
  g_autoptr(SignerPermissions) permissions = signer_permissions_new(config);
  g_autoptr(GKeyFile) kf = g_key_file_new();
  CHECK(g_key_file_load_from_data(kf, body, -1, G_KEY_FILE_NONE, NULL));
  g_auto(GStrv) ops = g_key_file_get_groups(kf, NULL);
  for (guint i = 0; ops[i]; i++) {
    g_auto(GStrv) keys = g_key_file_get_keys(kf, ops[i], NULL, NULL);
    for (guint j = 0; keys && keys[j]; j++) {
      const gchar *bar = strrchr(keys[j], '|'); CHECK(bar != NULL);
      g_autofree gchar *principal = g_strndup(keys[j], bar - keys[j]);
      g_autofree gchar *decision = g_key_file_get_string(kf, ops[i], keys[j], NULL);
      gboolean allow = !strcmp(decision, "allow"); CHECK(allow || !strcmp(decision, "deny"));
      const gchar *identity = allow && !strcmp(bar + 1, "*") && strcmp(ops[i], "get_relays") ? npub : bar + 1;
      gint kind = allow && !strcmp(ops[i], "event") ? NOSTR_KIND_TEXT_NOTE : -1;
      CHECK(signer_permissions_remember(permissions, principal, identity, ops[i], kind, allow, 0, NULL));
    }
  }
}

static char *expand_grants(const Ctx *ctx, const char *tmpl) {
  static const char *claims[] = { "claimed:contract-test" };
  GString *o = g_string_new(NULL);
  gchar **lines = g_strsplit(tmpl, "\n", -1);
  for (guint i = 0; lines[i]; i++) {
    if (!*lines[i]) continue;
    guint n = (strstr(lines[i], "@P") && !ctx->attested) ? G_N_ELEMENTS(claims) : 1;
    for (guint j = 0; j < n; j++) {
      char *l = expand_line(ctx, lines[i], ctx->attested ? ctx->principal : claims[j]);
      g_string_append_printf(o, "%s\n", l);
      g_free(l);
    }
  }
  g_strfreev(lines);
  return g_string_free(o, FALSE);
}

static void ctx_setup_full(Ctx *ctx, gboolean allow_mutations, gboolean write_relays,
                           const char *grants, const Trust *trust,
                           PreDaemonFn pre_daemon, gpointer data) {
  memset(ctx, 0, sizeof *ctx);

  /* Isolated $XDG_CONFIG_HOME / $HOME so the real user's configs are safe. */
  const char *tmp_base = g_get_tmp_dir();
  ctx->tmpdir = g_build_filename(tmp_base, "nip55l_dbus_contractXXXXXX", NULL);
  CHECK(mkdtemp(ctx->tmpdir) != NULL);
  /* From here a failed CHECK tears down what is up and removes tmpdir. */
  static gboolean at_exit_registered;
  if (!at_exit_registered) {
    CHECK(atexit(teardown_at_exit) == 0);
    at_exit_registered = TRUE;
  }
  live_ctx = ctx;

  char *xdg_cfg = g_build_filename(ctx->tmpdir, "config", NULL);
  char *xdg_data = g_build_filename(ctx->tmpdir, "data", NULL);
  char *xdg_runtime = g_build_filename(ctx->tmpdir, "runtime", NULL);
  g_mkdir_with_parents(xdg_cfg, 0700);
  g_mkdir_with_parents(xdg_data, 0700);
  g_mkdir_with_parents(xdg_runtime, 0700);
  g_setenv("XDG_CONFIG_HOME", xdg_cfg, TRUE);
  g_setenv("XDG_DATA_HOME", xdg_data, TRUE);
  g_setenv("XDG_RUNTIME_DIR", xdg_runtime, TRUE);
  g_setenv("HOME", ctx->tmpdir, TRUE);
  /* Ensure the daemon never blocks on the unrelated user bus. */
  g_unsetenv("DBUS_SESSION_BUS_ADDRESS");

  /* Test identity: a fresh Schnorr key, exposed to the daemon via the env
   * lane so no libsecret / Keychain is involved and the run is hermetic. */
  ctx->sk_hex = nostr_key_generate_private();
  CHECK(ctx->sk_hex != NULL);
  ctx->pk_hex = nostr_key_get_public(ctx->sk_hex);
  CHECK(ctx->pk_hex != NULL);
  uint8_t pk[32];
  CHECK(nostr_hex2bin(pk, ctx->pk_hex, 32));
  CHECK(nostr_nip19_encode_npub(pk, &ctx->npub) == 0 && ctx->npub);
  g_setenv("NOSTR_SIGNER_SECKEY_HEX", ctx->sk_hex, TRUE);
  if (allow_mutations)
    g_setenv("NOSTR_SIGNER_ALLOW_KEY_MUTATIONS", "1", TRUE);
  else
    g_unsetenv("NOSTR_SIGNER_ALLOW_KEY_MUTATIONS");

  char *gnostr_dir = g_build_filename(xdg_cfg, "gnostr", NULL);
  g_mkdir_with_parents(gnostr_dir, 0700);

  /* Relays: leave the file absent for the first GetRelays call (NotFound
   * expected), then write it later when the test wants the happy path. */
  if (write_relays) {
    char *nostr_dir = g_build_filename(xdg_cfg, "nostr", NULL);
    g_mkdir_with_parents(nostr_dir, 0700);
    char *relays = g_build_filename(nostr_dir, "relays.conf", NULL);
    write_file(relays,
               "[\"wss://relay.example\", \"wss://nos.lol\"]\n");
    g_free(relays);
    g_free(nostr_dir);
  }

  /* The lifeline owns the bus even when an assertion aborts this process. */
  ctx->tbus = nostrc_test_bus_new(NOSTRC_TEST_BUS_FLAGS_NONE);
  if (approval_ui_service_dir) nostrc_test_bus_add_service_dir(ctx->tbus, approval_ui_service_dir);
  nostrc_test_bus_up(ctx->tbus);
  /* nostrc-wqn0u: declare the bus private, so the daemon (which inherits
   * this) may use a Secret Service on it under NOSTRC_TEST_ISOLATION. */
  g_setenv("NOSTRC_TEST_BUS_ADDRESS", nostrc_test_bus_get_address(ctx->tbus), TRUE);

  /* Does the bus attest our PID? (Linux dbus-daemon: yes; macOS: no.) */
  ctx->bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
  CHECK(ctx->bus != NULL);
  {
    GVariant *r = g_dbus_connection_call_sync(ctx->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "GetConnectionUnixProcessID",
        g_variant_new("(s)", g_dbus_connection_get_unique_name(ctx->bus)),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
    ctx->attested = r != NULL;
    if (r) g_variant_unref(r);
  }
#ifdef __linux__
  CHECK(ctx->attested);
#endif
  ctx->principal = ctx->attested ? self_principal() : g_strdup("claimed:contract-test");

  /* Grants ($XDG_CONFIG_HOME/gnostr/signer-grants.ini): section = request
   * kind, key "<principal>|<npub or *>". */
  {
    ctx->grants_path = g_build_filename(gnostr_dir, "signer-grants.ini", NULL);
    if (grants) {
      ctx->permission_fixture = expand_grants(ctx, grants);
      seed_fixture_permissions(ctx, ctx->permission_fixture, ctx->npub);
    }
    /* The pre-0.4.0 ACL, keyed on claimed app_ids: must be ignored. */
    char *legacy = g_build_filename(gnostr_dir, "signer-acl.ini", NULL);
    write_file(legacy, "[SignEvent]\ncontract-legacy:=allow\n"
                       "[NIP04Decrypt]\ncontract-legacy:=allow\n");
    g_free(legacy);
    g_free(gnostr_dir);
  }

#ifdef __APPLE__
  /* The daemon's startup key migration would search (and could write) the
   * user's login keychain; keep it off in tests (test-build switch). */
  g_setenv("NOSTR_SIGNER_TEST_NO_MIGRATION", "1", TRUE);
#endif
  /* Test-build trust overrides read by the daemon at call time. */
  char *exe = self_exe();
  g_setenv("NOSTR_SIGNER_TEST_APPROVERS", trust && trust->approver ? exe : "/nonexistent", TRUE);
  g_setenv("NOSTR_SIGNER_TEST_ORIGIN_BRIDGES", trust && trust->bridge ? exe : "/nonexistent", TRUE);
  /* No approval UI next to the daemon unless the fixture names one. */
  if (trust && trust->sibling == SIBLING_SELF) {
    /* This binary and the daemon share the build directory. */
    g_autofree gchar *daemon_real = g_canonicalize_filename(NIP55L_DAEMON_PATH, NULL);
    g_autofree gchar *daemon_dir = g_path_get_dirname(daemon_real), *exe_dir = g_path_get_dirname(exe);
    CHECK(g_strcmp0(daemon_dir, exe_dir) == 0);
    g_autofree gchar *base = g_path_get_basename(exe);
    g_setenv("NOSTR_SIGNER_TEST_APPROVER_SIBLING", base, TRUE);
  } else {
    g_setenv("NOSTR_SIGNER_TEST_APPROVER_SIBLING", trust && trust->sibling ? trust->sibling : "", TRUE);
  }
  g_free(exe);

  if (pre_daemon) pre_daemon(ctx, data);

  GError *err = NULL;
  /* NIP55L_TEST_DAEMON_LOG=1 keeps the daemon's stderr (debugging). */
  if (daemon_wrapper) {
    g_autoptr(GPtrArray) argv = g_ptr_array_new();
    for (const char *const *w = daemon_wrapper; *w; w++) g_ptr_array_add(argv, (gpointer)*w);
    g_ptr_array_add(argv, (gpointer)NIP55L_DAEMON_PATH);
    g_ptr_array_add(argv, NULL);
    ctx->daemon = g_subprocess_newv((const gchar *const *)argv->pdata,
                                    G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &err);
  } else {
    ctx->daemon = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                   (g_getenv("NIP55L_TEST_DAEMON_LOG") ? 0 : G_SUBPROCESS_FLAGS_STDERR_SILENCE),
                                   &err, NIP55L_DAEMON_PATH, NULL);
  }
  if (!ctx->daemon) {
    g_printerr("spawn daemon (%s): %s\n", NIP55L_DAEMON_PATH,
               err ? err->message : "?");
    exit(1);
  }
  g_clear_error(&err);

  if (!daemon_wrapper) wait_for_name(ctx->bus, 20);
  if (trust && trust->own_ui_name) {
    GVariant *r = g_dbus_connection_call_sync(ctx->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", APPROVER_NAME, 4u),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
    CHECK(r != NULL);
    g_variant_unref(r);
  }

  g_free(xdg_cfg); g_free(xdg_data); g_free(xdg_runtime);
}

/* Phases 1-2 run with full grants for this process: the lanes themselves
 * are under test there, the gate is exercised in the gating phase. */
#define ALL_KINDS_GRANT \
  "[event]\n@P|*=allow\n" \
  "[get_public_key]\n@P|*=allow\n[get_relays]\n@P|*=allow\n" \
  "[nip44_encrypt]\n@P|@N=allow\n[nip44_decrypt]\n@P|@N=allow\n"

static void ctx_setup(Ctx *ctx, gboolean allow_mutations, gboolean write_relays) {
  ctx_setup_full(ctx, allow_mutations, write_relays, ALL_KINDS_GRANT, &TRUST_UI, NULL, NULL);
}

static void ctx_teardown(Ctx *ctx) {
  if (live_ctx == ctx) live_ctx = NULL;
  if (ctx->daemon) {
    g_subprocess_force_exit(ctx->daemon);
    (void)g_subprocess_wait(ctx->daemon, NULL, NULL);
    g_object_unref(ctx->daemon);
  }
  if (ctx->keyring) {
    g_subprocess_force_exit(ctx->keyring);
    (void)g_subprocess_wait(ctx->keyring, NULL, NULL);
  }
  if (ctx->secrets) {
    g_subprocess_force_exit(ctx->secrets);
    (void)g_subprocess_wait(ctx->secrets, NULL, NULL);
    g_clear_object(&ctx->secrets);
  }
#ifdef NIP55L_TEST_HAVE_LIBSECRET
  secret_service_disconnect();
#endif
  g_clear_object(&ctx->bus);
  if (ctx->tbus) {
    nostrc_test_bus_down(ctx->tbus);
    ctx->tbus = NULL;
  }
  g_clear_object(&ctx->keyring);
  if (ctx->tmpdir) {
    rm_tree(ctx->tmpdir);
    g_free(ctx->tmpdir);
  }
  free(ctx->sk_hex);
  free(ctx->pk_hex);
  free(ctx->npub);
  g_free(ctx->principal);
  g_free(ctx->grants_path);
  g_free(ctx->permission_fixture);
}

/* ---------------------------------------------------------------------------
 * Contract assertions
 * ------------------------------------------------------------------------- */

static void assert_signed_event(const char *reply_json, const char *want_pk_hex,
                                int want_kind, int64_t not_before) {
  CHECK(reply_json && reply_json[0] == '{');
  NostrEvent *ev = nostr_event_new();
  CHECK(ev != NULL);
  CHECK(nostr_event_deserialize_signed(ev, reply_json, NULL)
        == NOSTR_EVENT_VALIDATION_OK);
  CHECK(nostr_event_validate(ev, NULL) == NOSTR_EVENT_VALIDATION_OK);
  CHECK(g_strcmp0(nostr_event_get_pubkey(ev), want_pk_hex) == 0);
  CHECK(nostr_event_get_kind(ev) == want_kind);
  CHECK(nostr_event_get_created_at(ev) >= not_before);
  nostr_event_free(ev);
}

static void test_get_public_key(Ctx *ctx) {
  GError *err = NULL;
  GVariant *ret = call(ctx->bus, "GetPublicKey", NULL, "(s)", &err);
  if (!ret) { g_printerr("GetPublicKey (principal %s): %s\n", ctx->principal, err ? err->message : "?"); exit(1); }
  const char *npub = NULL;
  g_variant_get(ret, "(&s)", &npub);
  CHECK(g_strcmp0(npub, ctx->npub) == 0);
  /* Sanity: decoding it back produces the pubkey the env var derived from. */
  char *hex = npub_to_hex(npub);
  CHECK(g_strcmp0(hex, ctx->pk_hex) == 0);
  g_free(hex);
  g_variant_unref(ret);
}

static void test_sign_event_ok(Ctx *ctx) {
  /* Auto-approve branch: identity="" matches the pre-populated ACL entry.
   * Template with a real timestamp; the signer must return the full signed
   * event JSON, its own pubkey embedded, verified by libnostr. */
  int64_t now = (int64_t)time(NULL);
  gchar *tmpl = g_strdup_printf(
      "{\"kind\":1,\"created_at\":%lld,\"tags\":[[\"e\",\"aa\"]],"
      "\"content\":\"hi there\"}",
      (long long)now);
  GError *err = NULL;
  GVariant *ret = call(ctx->bus, "SignEvent",
                       g_variant_new("(sss)", tmpl, "", "contract-test"),
                       "(s)", &err);
  if (!ret) { g_printerr("SignEvent: %s\n", err ? err->message : "?"); exit(1); }
  const char *signed_json = NULL;
  g_variant_get(ret, "(&s)", &signed_json);
  assert_signed_event(signed_json, ctx->pk_hex, 1, now);
  g_variant_unref(ret);
  g_free(tmpl);

  /* Zero created_at is filled with the current time. */
  int64_t before = (int64_t)time(NULL);
  g_autofree gchar *auth = g_strdup_printf("{\"kind\":%d,\"created_at\":0,"
      "\"tags\":[],\"content\":\"\"}", NOSTR_KIND_ARTICLE);
  /* An ungranted article prompts. AUTH instead requires a caller-supplied fresh timestamp. */
  ret = interactive(ctx, "SignEvent", g_variant_new("(sss)", auth, "", "contract-test"),
      "event", pr(ctx, "contract-test"), TRUE, FALSE, NULL, &err);
  CHECK(ret != NULL);
  g_variant_get(ret, "(&s)", &signed_json);
  assert_signed_event(signed_json, ctx->pk_hex, NOSTR_KIND_ARTICLE, before);
  g_variant_unref(ret);
}

static void test_sign_event_bad_json(Ctx *ctx) {
  /* Malformed input is refused with the typed error name every consumer
   * checks; not a "signature", not a truncated reply. */
  GError *err = NULL;
  GVariant *ret = call(ctx->bus, "SignEvent",
                       g_variant_new("(sss)", "{not json", "", "contract-test"),
                       "(s)", &err);
  CHECK(ret == NULL && err != NULL);
  gchar *remote = g_dbus_error_get_remote_error(err);
  CHECK(g_strcmp0(remote, ERR_INVALID) == 0);
  g_free(remote);
  g_clear_error(&err);
}

static void test_nip44_b64_roundtrip(Ctx *ctx) {
  /* A recipient of the ciphertext: another random Schnorr key. The signer
   * encrypts under (my_sk, peer_pk); the test decrypts back on the same
   * signer identity, feeding the peer's pub as the identity's own peer. */
  char *peer_sk = nostr_key_generate_private();
  char *peer_pk = nostr_key_get_public(peer_sk);
  CHECK(peer_sk && peer_pk);

  /* A 136-byte "rekey blob" width: raw bytes, non-UTF-8, with a NUL. The
   * whole point of the b64 lane is that this survives the D-Bus string
   * transport untouched. */
  uint8_t blob[136];
  for (size_t i = 0; i < sizeof blob; i++) blob[i] = (uint8_t)((i * 7u + 0x80u) & 0xffu);
  blob[0] = 0x00;
  blob[1] = 0xff;
  blob[sizeof blob - 1] = 0xc0;

  gchar *b64_in = g_base64_encode(blob, sizeof blob);

  GError *err = NULL;
  GVariant *ret = call(ctx->bus, "NIP44EncryptB64",
                       g_variant_new("(sss)", b64_in, peer_pk, ""),
                       "(s)", &err);
  CHECK(ret != NULL);
  const char *payload = NULL;
  g_variant_get(ret, "(&s)", &payload);
  gchar *payload_dup = g_strdup(payload);
  g_variant_unref(ret);

  /* Because both peers are the same identity in the daemon (the daemon
   * only has one key), we exercise DecryptB64 with (payload, peer_pk_as_id,
   * my_pk_as_peer)? Actually the daemon's key is fixed to the env var, so
   * "identity" is ignored (empty selector → env). We need decrypt to be
   * done against the same shared secret, i.e. by asking the daemon to
   * decrypt with peer_pk as the peer. That is exactly what the encrypt call
   * used, so the daemon (as recipient of its own payload) cannot open it;
   * ECDH is symmetric between (sk_A, pk_B) and (sk_B, pk_A). What we can
   * check byte-for-byte on the wire: the ciphertext decrypts back through
   * the reverse call — the daemon speaking as A, we speaking as B — but
   * that needs the daemon to hold B's key. It doesn't, so we perform the
   * B-side decrypt in-process against the returned ciphertext with libnostr.
   */
  {
    uint8_t peer_sk_bin[32], my_pk_bin[32];
    CHECK(nostr_hex2bin(peer_sk_bin, peer_sk, sizeof peer_sk_bin));
    CHECK(nostr_hex2bin(my_pk_bin, ctx->pk_hex, sizeof my_pk_bin));
    uint8_t *plain = NULL; size_t plain_len = 0;
    CHECK(nostr_nip44_decrypt_v2(peer_sk_bin, my_pk_bin, payload_dup,
                                 &plain, &plain_len) == 0);
    CHECK(plain_len == sizeof blob);
    CHECK(memcmp(plain, blob, sizeof blob) == 0);
    free(plain);
  }

  /* Now the reverse direction over D-Bus: ask the daemon to open a payload
   * addressed *to* it. Encrypt in-process as the peer, then hand the
   * ciphertext to NIP44DecryptB64 with the peer's pubkey as the sender. */
  {
    uint8_t peer_sk_bin[32], my_pk_bin[32];
    CHECK(nostr_hex2bin(peer_sk_bin, peer_sk, sizeof peer_sk_bin));
    CHECK(nostr_hex2bin(my_pk_bin, ctx->pk_hex, sizeof my_pk_bin));
    char *incoming = NULL;
    CHECK(nostr_nip44_encrypt_v2(peer_sk_bin, my_pk_bin, blob, sizeof blob,
                                 &incoming) == 0 && incoming);
    ret = call(ctx->bus, "NIP44DecryptB64",
               g_variant_new("(sss)", incoming, peer_pk, ""),
               "(s)", &err);
    free(incoming);
    if (!ret) { g_printerr("NIP44DecryptB64: %s\n", err ? err->message : "?"); exit(1); }
    const char *plain_b64 = NULL;
    g_variant_get(ret, "(&s)", &plain_b64);
    gsize back_len = 0;
    guchar *back = g_base64_decode(plain_b64, &back_len);
    CHECK(back_len == sizeof blob);
    CHECK(memcmp(back, blob, sizeof blob) == 0);
    g_free(back);
    g_variant_unref(ret);
  }

  g_free(payload_dup);
  g_free(b64_in);
  free(peer_sk);
  free(peer_pk);
}

static void expect_remote_error(GError *err, const char *name) {
  CHECK(err != NULL);
  gchar *remote = g_dbus_error_get_remote_error(err);
  if (g_strcmp0(remote, name) != 0)
    g_printerr("expected %s, got %s (%s)\n", name, remote ? remote : "(none)", err->message);
  CHECK(g_strcmp0(remote, name) == 0);
  g_free(remote);
}

#if !defined(__APPLE__) || defined(NIP55L_TEST_HAVE_LIBSECRET)
/* Every caller is compiled out on a Keychain build (-Wunused-function). */
/* ListIdentities: the npubs, or NULL with *err set. */
static gchar **list_identities(Ctx *ctx, GError **err) {
  GVariant *r = call(ctx->bus, "ListIdentities", NULL, "(as)", err);
  if (!r) return NULL;
  gchar **ids = NULL;
  g_variant_get(r, "(^as)", &ids);
  g_variant_unref(r);
  return ids;
}
#endif

/* ---- approval round-trips ------------------------------------------------ */

typedef struct {
  GMainLoop *loop;
  guint n_requests;            /* ApprovalRequested seen */
  gboolean completed;          /* matching ApprovalCompleted seen */
  char *req_id, *kind, *preview, *app_id, *identity;
  guint pending_replies;       /* async calls not yet answered */
  GPtrArray *replies;          /* GVariant* or NULL, in completion order */
  GPtrArray *errors;           /* GError* or NULL */
} ApprCtx;

static void on_approval_requested(GDBusConnection *c, const gchar *snd, const gchar *path,
                                  const gchar *iface, const gchar *sig, GVariant *params,
                                  gpointer ud) {
  (void)c; (void)snd; (void)path; (void)iface; (void)sig;
  ApprCtx *a = ud;
  const char *app = NULL, *id = NULL, *kind = NULL, *prev = NULL, *rid = NULL;
  g_variant_get(params, "(&s&s&s&s&s)", &app, &id, &kind, &prev, &rid);
  a->n_requests++;
  g_free(a->req_id); a->req_id = g_strdup(rid);
  g_free(a->kind); a->kind = g_strdup(kind);
  g_free(a->preview); a->preview = g_strdup(prev);
  g_free(a->app_id); a->app_id = g_strdup(app);
  g_free(a->identity); a->identity = g_strdup(id);
  g_main_loop_quit(a->loop);
}

static void on_approval_completed(GDBusConnection *c, const gchar *snd, const gchar *path,
                                  const gchar *iface, const gchar *sig, GVariant *params,
                                  gpointer ud) {
  (void)c; (void)snd; (void)path; (void)iface; (void)sig;
  ApprCtx *a = ud;
  const char *id = NULL;
  gboolean approved = FALSE;
  g_variant_get(params, "(&sb)", &id, &approved);
  if (g_strcmp0(id, a->req_id) == 0) {
    CHECK(!approved);
    a->completed = TRUE;
    g_main_loop_quit(a->loop);
  }
}

static void on_async_reply(GObject *src, GAsyncResult *res, gpointer ud) {
  ApprCtx *a = ud;
  GError *err = NULL;
  GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
  g_ptr_array_add(a->replies, r);
  g_ptr_array_add(a->errors, err);
  a->pending_replies--;
  g_main_loop_quit(a->loop);
}

static gboolean appr_timeout(gpointer ud) {
  (void)ud;
  g_printerr("FAIL: approval round-trip timed out\n");
  exit(1);
  return G_SOURCE_REMOVE;
}

typedef struct { ApprCtx a; guint sub; guint to; GDBusConnection *observer; } Watch;

static void watch_start(Ctx *ctx, Watch *w) {
  (void)ctx;
  memset(w, 0, sizeof *w);
  w->a.loop = g_main_loop_new(NULL, FALSE);
  w->a.replies = g_ptr_array_new();
  w->a.errors = g_ptr_array_new();
  /* Requests may originate on another connection; private approval signals go
   * only to this fixture's authenticated approval-UI owner connection. */
  w->observer = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL); CHECK(w->observer != NULL);
  w->sub = g_dbus_connection_signal_subscribe(w->observer, BUS_NAME, IFACE, "ApprovalRequested",
                                              OBJ_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                              on_approval_requested, &w->a, NULL);
  w->to = g_timeout_add_seconds(20, appr_timeout, &w->a);
}

static void watch_drain(void) {
  /* Deliver signals already received (they precede any reply on the wire). */
  while (g_main_context_iteration(NULL, FALSE)) {}
}

static void watch_stop(Ctx *ctx, Watch *w) {
  CHECK(w->a.pending_replies == 0);
  watch_drain();
  g_source_remove(w->to);
  (void)ctx;
  g_dbus_connection_signal_unsubscribe(w->observer, w->sub);
  g_clear_object(&w->observer);
  for (guint i = 0; i < w->a.replies->len; i++)
    if (w->a.replies->pdata[i]) g_variant_unref(w->a.replies->pdata[i]);
  for (guint i = 0; i < w->a.errors->len; i++)
    if (w->a.errors->pdata[i]) g_error_free(w->a.errors->pdata[i]);
  g_ptr_array_unref(w->a.replies);
  g_ptr_array_unref(w->a.errors);
  g_free(w->a.req_id); g_free(w->a.kind); g_free(w->a.preview);
  g_free(w->a.app_id); g_free(w->a.identity);
  g_main_loop_unref(w->a.loop);
}

static void watch_call(Ctx *ctx, Watch *w, const char *method, GVariant *args) {
  g_autofree gchar *named = NULL; method = named_client_method(method, &args, &named);
  w->a.pending_replies++;
  g_dbus_connection_call(ctx->bus, BUS_NAME, OBJ_PATH, IFACE, method, args,
                         G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, 30000, NULL,
                         on_async_reply, &w->a);
}

/* Wait until the n-th ApprovalRequested (or an unexpected reply). */
static void watch_wait_request(Watch *w, guint n) {
  guint replies = w->a.replies->len;
  while (w->a.n_requests < n && w->a.replies->len == replies) g_main_loop_run(w->a.loop);
  if (w->a.n_requests < n) {
    GError *e = w->a.errors->pdata[w->a.errors->len - 1];
    g_printerr("FAIL: call answered without a prompt (%s)\n", e ? e->message : "success");
    exit(1);
  }
}

static void watch_wait_replies(Watch *w) {
  while (w->a.pending_replies > 0) g_main_loop_run(w->a.loop);
}

static GVariant *approve_call(Ctx *ctx, const char *req_id, gboolean decision, gboolean remember,
                              GError **err) {
  return call(ctx->bus, "ApproveRequest",
              g_variant_new("(sbbt)", req_id, decision, remember, (guint64)0), "(b)", err);
}

static void approve(Ctx *ctx, const char *req_id, gboolean decision, gboolean remember) {
  GError *err = NULL;
  GVariant *ok = approve_call(ctx, req_id, decision, remember, &err);
  if (!ok) { g_printerr("ApproveRequest: %s\n", err ? err->message : "?"); exit(1); }
  g_variant_unref(ok);
}

/* One gated call that must be parked: checks the ApprovalRequested shape,
 * answers it, and returns the reply (caller unrefs) or sets *err_out. */
static GVariant *interactive(Ctx *ctx, const char *method, GVariant *args, const char *want_kind,
                             const char *want_app_id, gboolean decision, gboolean remember,
                             char **preview_out, GError **err_out) {
  g_usleep(120 * 1000); /* the daemon allows one new prompt per 100 ms per sender */
  Watch w;
  watch_start(ctx, &w);
  watch_call(ctx, &w, method, args);
  watch_wait_request(&w, 1);
  if (g_strcmp0(w.a.kind, want_kind) != 0)
    g_printerr("kind: want %s got %s\n", want_kind, w.a.kind);
  CHECK(g_strcmp0(w.a.kind, want_kind) == 0);
  if (g_strcmp0(w.a.app_id, want_app_id) != 0)
    g_printerr("app_id: want %s got %s\n", want_app_id, w.a.app_id);
  CHECK(g_strcmp0(w.a.app_id, want_app_id) == 0);
  if (g_strcmp0(want_kind, "get_relays") != 0) CHECK(g_strcmp0(w.a.identity, ctx->npub) == 0);
  if (preview_out) *preview_out = g_strdup(w.a.preview);
  approve(ctx, w.a.req_id, decision, remember);
  watch_wait_replies(&w);
  GVariant *r = w.a.replies->pdata[0];
  if (r) g_variant_ref(r);
  if (err_out && w.a.errors->pdata[0]) *err_out = g_error_copy(w.a.errors->pdata[0]);
  watch_stop(ctx, &w);
  return r;
}

/* A gated call that must be answered from the grants alone. */
static GVariant *no_prompt(Ctx *ctx, const char *method, GVariant *args, GError **err) {
  Watch w;
  watch_start(ctx, &w);
  GVariant *r = call(ctx->bus, method, args, "(s)", err);
  watch_drain();
  if (w.a.n_requests) g_printerr("unexpected ApprovalRequested (%s) for %s\n", w.a.kind, method);
  CHECK(w.a.n_requests == 0);
  watch_stop(ctx, &w);
  return r;
}

static void test_nip44_derive_conversation_key(Ctx *ctx) {
  const gchar *removed[] = {"NIP44DeriveConversationKey", "NIP44DeriveConversationKeyForApp"};
  for (guint i = 0; i < G_N_ELEMENTS(removed); i++) {
    GError *err = NULL;
    GVariant *ret = call(ctx->bus, removed[i], g_variant_new("(sss)", "", "", ""), "(s)", &err);
    CHECK(ret == NULL);
    expect_remote_error(err, "org.freedesktop.DBus.Error.UnknownMethod");
    g_clear_error(&err);
  }
}

/* Incoming NIP-44 / NIP-04 payloads addressed to the daemon's identity. */
static char *incoming_nip44(Ctx *ctx, const char *peer_sk, const char *msg) {
  uint8_t sk[32], pk[32];
  CHECK(nostr_hex2bin(sk, peer_sk, 32));
  CHECK(nostr_hex2bin(pk, ctx->pk_hex, 32));
  char *out = NULL;
  CHECK(nostr_nip44_encrypt_v2(sk, pk, (const uint8_t *)msg, strlen(msg), &out) == 0 && out);
  return out;
}

static int grants_has(Ctx *ctx, const char *section, const char *key, const char *want_value) {
  const gchar *bar = strrchr(key, '|'); CHECK(bar != NULL);
  g_autofree gchar *principal = g_strndup(key, bar - key);
  g_autofree gchar *dir = g_path_get_dirname(ctx->grants_path);
  g_autofree gchar *config = g_path_get_dirname(dir);
  g_autoptr(SignerPermissions) permissions = signer_permissions_new(config);
  g_autoptr(GVariant) rows = signer_permissions_list(permissions, principal, NULL);
  CHECK(rows != NULL);
  for (gsize i = 0; i < g_variant_n_children(rows); i++) {
    g_autoptr(GVariant) row = g_variant_get_child_value(rows, i);
    const gchar *op, *identity, *decision; gint kind;
    CHECK(g_variant_lookup(row, "operation", "&s", &op));
    CHECK(g_variant_lookup(row, "identity", "&s", &identity));
    CHECK(g_variant_lookup(row, "decision", "&s", &decision));
    CHECK(g_variant_lookup(row, "event-kind", "i", &kind));
    if (!strcmp(op, section) && !strcmp(identity, bar + 1) &&
        (strcmp(section, "event") || kind == NOSTR_KIND_TEXT_NOTE) &&
        (!want_value || !strcmp(decision, want_value))) return TRUE;
  }
  return FALSE;
}

static GDBusConnection *open_conn(void);
static void close_conn(GDBusConnection *c);
static void expect_approval_error(GError *err, const char *name, const char *msg);

/* A cancelled Groundhog-style private bus sender must be revoked by the
 * actual daemon, not just lose the local D-Bus reply. */
static void test_cancelled_private_sender(Ctx *ctx) {
  Watch w;
  watch_start(ctx, &w);
  guint completed_sub = g_dbus_connection_signal_subscribe(ctx->bus, BUS_NAME, IFACE,
      "ApprovalCompleted", OBJ_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
      on_approval_completed, &w.a, NULL);
  GDBusConnection *private = open_conn();
  w.a.pending_replies++;
  g_dbus_connection_call(private, BUS_NAME, OBJ_PATH, IFACE, "SignEvent",
      g_variant_new("(sss)", "{\"kind\":1,\"created_at\":0,\"tags\":[],\"content\":\"abandoned\"}",
                    ctx->npub, "cancel-test"), G_VARIANT_TYPE("(s)"),
      G_DBUS_CALL_FLAGS_NONE, 30000, NULL, on_async_reply, &w.a);
  watch_wait_request(&w, 1);
  CHECK(g_strcmp0(w.a.kind, "event") == 0);
  CHECK(g_strcmp0(w.a.identity, ctx->npub) == 0);
  close_conn(private);
  /* Race the approval against NameOwnerChanged delivery: the service must
   * also check the caller's live bus name before performing or remembering.
   * Two valid outcomes: (a) NameOwnerChanged hasn't arrived yet → the
   * pending entry is still present, approve returns (false); (b) on fast
   * buses (macOS) NameOwnerChanged already cleaned up → approve returns
   * ERR_NOT_FOUND because the entry was removed.  Both are correct. */
  GError *err = NULL;
  GVariant *approved = approve_call(ctx, w.a.req_id, TRUE, TRUE, &err);
  while (!w.a.completed) g_main_loop_run(w.a.loop);
  watch_wait_replies(&w);
  CHECK(w.a.replies->len == 1 && w.a.replies->pdata[0] == NULL);
  if (approved) {
    /* Outcome (a): pending entry still present. */
    gboolean ok = TRUE;
    g_variant_get(approved, "(b)", &ok);
    CHECK(!ok);
    g_variant_unref(approved);
    CHECK(err == NULL);
  } else {
    /* Outcome (b): NameOwnerChanged already cleaned up. */
    expect_remote_error(err, ERR_NOT_FND);
    g_clear_error(&err);
  }
  char *key = g_strdup_printf("%s|%s", pr(ctx, "cancel-test"), ctx->npub);
  CHECK(!grants_has(ctx, "event", key, "allow"));
  g_free(key);
  g_dbus_connection_signal_unsubscribe(ctx->bus, completed_sub);
  watch_stop(ctx, &w);

  /* A second call by the same principal and identity must still prompt. */
  watch_start(ctx, &w);
  watch_call(ctx, &w, "SignEvent",
      g_variant_new("(sss)", "{\"kind\":1,\"created_at\":0,\"tags\":[],\"content\":\"probe\"}",
                    ctx->npub, "cancel-test"));
  watch_wait_request(&w, 1);
  approve(ctx, w.a.req_id, FALSE, FALSE);
  watch_wait_replies(&w);
  CHECK(w.a.replies->len == 1 && w.a.replies->pdata[0] == NULL);
  watch_stop(ctx, &w);
}

/* The test-build fixture defers NameOwnerChanged cleanup so only the
 * approval-time NameHasOwner check can reject this disconnected caller. */
static void test_disconnected_sender_before_cleanup(Ctx *ctx) {
  Watch w;
  watch_start(ctx, &w);
  guint completed_sub = g_dbus_connection_signal_subscribe(ctx->bus, BUS_NAME, IFACE,
      "ApprovalCompleted", OBJ_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
      on_approval_completed, &w.a, NULL);
  GDBusConnection *private = open_conn();
  char *sender = g_strdup(g_dbus_connection_get_unique_name(private));
  CHECK(sender != NULL);
  w.a.pending_replies++;
  g_dbus_connection_call(private, BUS_NAME, OBJ_PATH, IFACE, "SignEvent",
      g_variant_new("(sss)", "{\"kind\":1,\"created_at\":0,\"tags\":[],\"content\":\"liveness\"}",
                    ctx->npub, "liveness-test"), G_VARIANT_TYPE("(s)"),
      G_DBUS_CALL_FLAGS_NONE, 30000, NULL, on_async_reply, &w.a);
  watch_wait_request(&w, 1);
  CHECK(g_strcmp0(w.a.kind, "event") == 0);
  close_conn(private);
  /* nostrc-glzv: the bus drops the name when it has processed the
   * disconnect, which under load can be after close_sync returns. */
  wait_for_vanished(ctx->bus, sender, 20);

  GError *err = NULL;
  GVariant *owner = g_dbus_connection_call_sync(ctx->bus, "org.freedesktop.DBus",
      "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
      g_variant_new("(s)", sender), G_VARIANT_TYPE("(b)"),
      G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
  CHECK(owner != NULL && err == NULL);
  gboolean alive = TRUE;
  g_variant_get(owner, "(b)", &alive);
  CHECK(!alive);
  g_variant_unref(owner);
  g_free(sender);

  GVariant *info = call(ctx->bus, "GetApprovalInfo", g_variant_new("(s)", w.a.req_id),
                        "(a{sv})", &err);
  CHECK(info != NULL && err == NULL); /* pending cleanup has not run */
  g_variant_unref(info);

  GVariant *approved = approve_call(ctx, w.a.req_id, TRUE, TRUE, &err);
  CHECK(approved != NULL && err == NULL);
  gboolean ok = TRUE;
  g_variant_get(approved, "(b)", &ok);
  CHECK(!ok);
  g_variant_unref(approved);
  while (!w.a.completed) g_main_loop_run(w.a.loop);
  watch_wait_replies(&w);
  CHECK(w.a.replies->len == 1 && w.a.replies->pdata[0] == NULL);
  CHECK(w.a.errors->pdata[0] != NULL); /* no signed event was returned */
  char *key = g_strdup_printf("%s|%s", pr(ctx, "liveness-test"), ctx->npub);
  CHECK(!grants_has(ctx, "event", key, "allow"));
  g_free(key);
  g_dbus_connection_signal_unsubscribe(ctx->bus, completed_sub);
  watch_stop(ctx, &w);
}

/* nostrc-y02q / phk4 / 1e31 / eie5 / f7hk. Fixture: no grants except a
 * web-origin one this process must NOT inherit, approvals answered here. */
static GVariant *context_one(const gchar *key, GVariant *value) {
  GVariantBuilder b; g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
  if (key) g_variant_builder_add(&b, "{sv}", key, value);
  return g_variant_builder_end(&b);
}
static void context_reject(Ctx *ctx, const gchar *method, GVariant *arguments, GVariant *context) {
  GError *error = NULL;
  GVariant *result = call(ctx->bus, "CallWithContext", g_variant_new("(sv@a{sv})", method, arguments, context), "(v)", &error);
  CHECK(result == NULL); expect_remote_error(error, ERR_INVALID); g_clear_error(&error);
}
static GVariant *context_arguments(void) {
  return g_variant_new("(sss)", "{\"kind\":1,\"tags\":[],\"content\":\"test\"}", "", "");
}
static void test_readable_summary_contract(Ctx *ctx) {
  const gchar *id = "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798";
  g_autofree gchar *targets = g_strdup_printf("[[\"e\",\"%s\"],[\"k\",\"%u\"]]", id, NOSTR_KIND_TEXT_NOTE);
  g_autofree gchar *recipient = g_strdup_printf("[[\"p\",\"%s\"]]", id);
  struct { guint32 kind; const gchar *tags, *content, *key, *expected; } cases[] = {
    {NOSTR_KIND_CLIENT_AUTHENTICATION, "[[\"relay\",\"wss://nos.lol\"],[\"challenge\",\"PAIRING-TOKEN\"]]", "", "auth_relay", "wss://nos.lol/"},
    {NOSTR_KIND_DELETION, targets, "", NULL, NULL},
    {NOSTR_KIND_REPOST, targets, "EMBEDDED-PRIVATE-JSON", "target_event_id", id},
    {NOSTR_KIND_GENERIC_REPOST, targets, "", "target_event_id", id},
    {NOSTR_KIND_REACTION, targets, "♥", "reaction_value", "♥"},
    {NOSTR_KIND_ENCRYPTED_DIRECT_MESSAGE, recipient, "PRIVATE-CIPHERTEXT", "recipient_peer", id},
    {65535, "[[\"x\",\"PRIVATE-TAG\"],[\"x\",\"PRIVATE-TAG\"]]", "PRIVATE-PAYLOAD", NULL, NULL}
  };
  for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
    Watch w; watch_start(ctx, &w);
    GDBusConnection *consumer = open_conn(); /* fresh sender; no prompt-limit sleep */
    g_autofree gchar *json = g_strdup_printf("{\"kind\":%u,\"created_at\":%" G_GINT64_FORMAT ",\"tags\":%s,\"content\":\"%s\"}",
                                            cases[i].kind, g_get_real_time() / G_USEC_PER_SEC, cases[i].tags, cases[i].content);
    w.a.pending_replies++;
    g_dbus_connection_call(consumer, BUS_NAME, OBJ_PATH, IFACE, "SignEvent",
        g_variant_new("(sss)", json, ctx->npub, "summary-contract"), G_VARIANT_TYPE("(s)"),
        G_DBUS_CALL_FLAGS_NONE, 30000, NULL, on_async_reply, &w.a);
    watch_wait_request(&w, 1);
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) info = call(ctx->bus, "GetApprovalInfo", g_variant_new("(s)", w.a.req_id), "(a{sv})", &error);
    CHECK(info != NULL && error == NULL);
    g_autoptr(GVariant) row = g_variant_get_child_value(info, 0);
    g_autoptr(GVariant) summary = g_variant_lookup_value(row, "event_summary", G_VARIANT_TYPE_VARDICT);
    CHECK(summary != NULL);
    if (cases[i].key) {
      const gchar *value = NULL;
      CHECK(g_variant_lookup(summary, cases[i].key, "&s", &value));
      CHECK(g_strcmp0(value, cases[i].expected) == 0);
    } else if (cases[i].kind == NOSTR_KIND_DELETION) {
      guint count = 0; CHECK(g_variant_lookup(summary, "delete_target_count", "u", &count)); CHECK(count == 1);
    } else {
      g_autoptr(GVariant) names = g_variant_lookup_value(summary, "tag_counts", G_VARIANT_TYPE("a{su}"));
      guint count = 0; CHECK(names && g_variant_lookup(names, "x", "u", &count)); CHECK(count == 2);
    }
    g_autofree gchar *dump = g_variant_print(summary, FALSE);
    CHECK(strstr(dump, "PRIVATE-") == NULL && strstr(dump, "PAIRING-TOKEN") == NULL);
    approve(ctx, w.a.req_id, FALSE, FALSE);
    watch_wait_replies(&w);
    CHECK(w.a.replies->len == 1 && w.a.replies->pdata[0] == NULL);
    close_conn(consumer);
    watch_stop(ctx, &w);
  }
}
/* G18 (nostrc-u6v55.29): a Groundhog-shaped client declares its whole
 * operation set once over D-Bus. The real daemon raises exactly ONE review
 * for join/message/DM/AUTH/lists; covered calls that arrive during the
 * review wait for it; an undeclared kind raises one extension review. */
static GVariant *declared_entry(const gchar *type, gint kind) {
  GVariantBuilder b; g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&b, "{sv}", "type", g_variant_new_string(type));
  if (kind >= 0) g_variant_builder_add(&b, "{sv}", "kind", g_variant_new_uint32((guint32)kind));
  return g_variant_builder_end(&b);
}
#define GROUNDHOG_DECLARED 27
static GVariant *groundhog_permissions(void) {
  /* Derived from gnome/groundhog sources: every kind the account key signs. */
  static const gint kinds[] = {1, 5, 6, 7, 9, 13, 16, 450, 1621, 9000, 9001, 9002, 9005, 9007, 9009,
                               9021, 9022, 10002, 10009, 10050, 22242, 24242, 27001, 30443};
  GVariantBuilder b; g_variant_builder_init(&b, G_VARIANT_TYPE("aa{sv}"));
  for (guint i = 0; i < G_N_ELEMENTS(kinds); i++) g_variant_builder_add_value(&b, declared_entry("sign_event", kinds[i]));
  g_variant_builder_add_value(&b, declared_entry("nip04_decrypt", -1));
  g_variant_builder_add_value(&b, declared_entry("nip44_encrypt", -1));
  g_variant_builder_add_value(&b, declared_entry("nip44_decrypt", -1));
  return g_variant_builder_end(&b);
}
static GVariant *declared_context(Ctx *ctx) {
  GVariantBuilder b; g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&b, "{sv}", "identity", g_variant_new_string(ctx->npub));
  g_variant_builder_add(&b, "{sv}", "app_id", g_variant_new_string("contract-test"));
  g_variant_builder_add(&b, "{sv}", "reason", g_variant_new_string("Groundhog first contact"));
  return g_variant_builder_end(&b);
}
static guint declared_count(GVariant *reply, const gchar *key) {
  g_autoptr(GVariant) dict = g_variant_get_child_value(reply, 0);
  g_autoptr(GVariant) list = g_variant_lookup_value(dict, key, G_VARIANT_TYPE("aa{sv}"));
  CHECK(list != NULL);
  return (guint)g_variant_n_children(list);
}
static gchar *groundhog_event(gint kind, const gchar *relay) {
  if (kind == NOSTR_KIND_CLIENT_AUTHENTICATION)
    return g_strdup_printf("{\"kind\":22242,\"created_at\":%" G_GINT64_FORMAT ",\"tags\":[[\"relay\",\"%s\"],[\"challenge\",\"c%u\"]],\"content\":\"\"}",
        g_get_real_time() / G_USEC_PER_SEC, relay, g_random_int());
  return g_strdup_printf("{\"kind\":%d,\"created_at\":0,\"tags\":[[\"h\",\"group\"]],\"content\":\"%u\"}", kind, g_random_int());
}
static void test_declared_set_contract(Ctx *ctx) {
  GError *err = NULL;
  const gchar *principal = pr(ctx, "contract-test");
  char *peer_sk = nostr_key_generate_private();
  char *peer_pk = nostr_key_get_public(peer_sk);
  CHECK(peer_sk && peer_pk);
  g_usleep(120 * 1000);
  Watch w; watch_start(ctx, &w);
  w.a.pending_replies++;
  g_dbus_connection_call(ctx->bus, BUS_NAME, OBJ_PATH, IFACE, "RequestPermissions",
      g_variant_new("(@aa{sv}@a{sv})", groundhog_permissions(), declared_context(ctx)),
      G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 30000, NULL, on_async_reply, &w.a);
  watch_wait_request(&w, 1);
  CHECK(g_strcmp0(w.a.kind, "permissions") == 0);
  CHECK(g_strcmp0(w.a.identity, ctx->npub) == 0);
  CHECK(g_strcmp0(w.a.app_id, principal) == 0);
  {
    g_autoptr(GVariant) info = call(ctx->bus, "GetApprovalInfo", g_variant_new("(s)", w.a.req_id), "(a{sv})", &err);
    if (!info) { g_printerr("GetApprovalInfo: %s\n", err ? err->message : "?"); exit(1); }
    g_autoptr(GVariant) row = g_variant_get_child_value(info, 0);
    gboolean rememberable = FALSE, routine = FALSE, extends = TRUE; const gchar *v = NULL;
    CHECK(g_variant_lookup(row, "rememberable", "b", &rememberable) && rememberable);
    CHECK(g_variant_lookup(row, "routine_trust_available", "b", &routine) && routine);
    CHECK(g_variant_lookup(row, "declared_set", "b", &extends) && !extends);
    CHECK(g_variant_lookup(row, "reason", "&s", &v) && g_strcmp0(v, "Groundhog first contact") == 0);
    g_autoptr(GVariant) summary = g_variant_lookup_value(row, "event_summary", G_VARIANT_TYPE_VARDICT);
    g_autoptr(GVariant) declared = summary ? g_variant_lookup_value(summary, "declared_permissions", G_VARIANT_TYPE("aa{sv}")) : NULL;
    CHECK(declared && g_variant_n_children(declared) == GROUNDHOG_DECLARED);
    for (gsize i = 0; i < g_variant_n_children(declared); i++) {
      g_autoptr(GVariant) entry = g_variant_get_child_value(declared, i);
      CHECK(g_variant_lookup(entry, "state", "&s", &v) && g_strcmp0(v, "requested") == 0);
    }
  }
  /* Groundhog keeps working while the review is open: a NIP-29 join and a
   * NIP-44 encryption arrive now and must not raise their own prompts. */
  g_autofree gchar *join = groundhog_event(NOSTR_KIND_SIMPLE_GROUP_JOIN_REQUEST, NULL);
  watch_call(ctx, &w, "SignEvent", g_variant_new("(sss)", join, ctx->npub, "contract-test"));
  watch_call(ctx, &w, "NIP44Encrypt", g_variant_new("(sss)", "hello group", peer_pk, ctx->npub));
  for (int i = 0; i < 40; i++) { watch_drain(); g_usleep(10 * 1000); }
  CHECK(w.a.n_requests == 1);
  CHECK(w.a.replies->len == 0);
  approve(ctx, w.a.req_id, TRUE, FALSE);
  watch_wait_replies(&w);
  CHECK(w.a.replies->len == 3);
  gchar *ciphertext = NULL; guint dicts = 0, strings = 0;
  for (guint i = 0; i < w.a.replies->len; i++) {
    GVariant *reply = w.a.replies->pdata[i]; GError *e = w.a.errors->pdata[i];
    if (!reply) { g_printerr("declared-set reply %u: %s\n", i, e ? e->message : "?"); exit(1); }
    if (g_variant_is_of_type(reply, G_VARIANT_TYPE("(a{sv})"))) {
      dicts++;
      g_autoptr(GVariant) dict = g_variant_get_child_value(reply, 0); const gchar *identity = NULL;
      CHECK(g_variant_lookup(dict, "identity", "&s", &identity) && g_strcmp0(identity, ctx->npub) == 0);
      CHECK(declared_count(reply, "granted") == GROUNDHOG_DECLARED && declared_count(reply, "denied") == 0);
    } else {
      strings++;
      const gchar *text = NULL; g_variant_get(reply, "(&s)", &text);
      if (text[0] == '{') assert_signed_event(text, ctx->pk_hex, NOSTR_KIND_SIMPLE_GROUP_JOIN_REQUEST, 0);
      else ciphertext = g_strdup(text);
    }
  }
  CHECK(dicts == 1 && strings == 2 && ciphertext != NULL);
  CHECK(w.a.n_requests == 1);
  watch_stop(ctx, &w);
  /* The rest of the lifecycle: group message, seal, AUTH at two relays, relay
   * and inbox lists, deletion, key package, custom kinds, decryption. */
  const gint kinds[] = {NOSTR_KIND_SIMPLE_GROUP_CHAT_MESSAGE, NOSTR_KIND_SEAL, NOSTR_KIND_CLIENT_AUTHENTICATION,
      NOSTR_KIND_RELAY_LIST_METADATA, NOSTR_KIND_DM_RELAY_LIST, NOSTR_KIND_DELETION, NOSTR_KIND_SIMPLE_GROUP_LIST, 30443, 27001};
  for (guint i = 0; i < G_N_ELEMENTS(kinds); i++) {
    g_autofree gchar *json = groundhog_event(kinds[i], "wss://nos.lol");
    GVariant *r = no_prompt(ctx, "SignEvent", g_variant_new("(sss)", json, ctx->npub, "contract-test"), &err);
    if (!r) { g_printerr("declared kind %d prompted or failed: %s\n", kinds[i], err ? err->message : "?"); exit(1); }
    const gchar *signed_json = NULL; g_variant_get(r, "(&s)", &signed_json);
    assert_signed_event(signed_json, ctx->pk_hex, kinds[i], 0);
    g_variant_unref(r);
  }
  {
    g_autofree gchar *auth = groundhog_event(NOSTR_KIND_CLIENT_AUTHENTICATION, "wss://relay.nostr.band");
    GVariant *r = no_prompt(ctx, "SignEvent", g_variant_new("(sss)", auth, ctx->npub, "contract-test"), &err);
    CHECK(r != NULL); g_variant_unref(r);
    r = no_prompt(ctx, "NIP44Decrypt", g_variant_new("(sss)", ciphertext, peer_pk, ctx->npub), &err);
    CHECK(r != NULL);
    const gchar *plain = NULL; g_variant_get(r, "(&s)", &plain);
    CHECK(g_strcmp0(plain, "hello group") == 0);
    g_variant_unref(r);
  }
  /* One undeclared kind: exactly one more review, flagged as an extension. */
  g_usleep(120 * 1000);
  watch_start(ctx, &w);
  g_autofree gchar *comment = groundhog_event(NOSTR_KIND_COMMENT, NULL);
  watch_call(ctx, &w, "SignEvent", g_variant_new("(sss)", comment, ctx->npub, "contract-test"));
  watch_wait_request(&w, 1);
  CHECK(g_strcmp0(w.a.kind, "event") == 0);
  {
    g_autoptr(GVariant) info = call(ctx->bus, "GetApprovalInfo", g_variant_new("(s)", w.a.req_id), "(a{sv})", &err);
    CHECK(info != NULL);
    g_autoptr(GVariant) row = g_variant_get_child_value(info, 0); gboolean extends = FALSE;
    CHECK(g_variant_lookup(row, "declared_set", "b", &extends) && extends);
  }
  approve(ctx, w.a.req_id, TRUE, FALSE);
  watch_wait_replies(&w);
  CHECK(w.a.replies->pdata[0] != NULL && w.a.n_requests == 1);
  watch_stop(ctx, &w);
  /* Re-declaring a covered set answers without a prompt. */
  {
    watch_start(ctx, &w);
    GVariant *r = call(ctx->bus, "RequestPermissions", g_variant_new("(@aa{sv}@a{sv})", groundhog_permissions(), declared_context(ctx)), "(a{sv})", &err);
    if (!r) { g_printerr("RequestPermissions (covered): %s\n", err ? err->message : "?"); exit(1); }
    watch_drain();
    CHECK(w.a.n_requests == 0);
    CHECK(declared_count(r, "granted") == GROUNDHOG_DECLARED);
    g_variant_unref(r);
    watch_stop(ctx, &w);
  }
  /* F6: two different events of one undeclared kind share one review; a
   * lasting answer covers both without a second prompt. */
  {
    g_usleep(120 * 1000);
    watch_start(ctx, &w);
    GDBusConnection *second = open_conn();
    g_autofree gchar *article = groundhog_event(NOSTR_KIND_ARTICLE, NULL);
    g_autofree gchar *article_too = groundhog_event(NOSTR_KIND_ARTICLE, NULL);
    watch_call(ctx, &w, "SignEvent", g_variant_new("(sss)", article, ctx->npub, "contract-test"));
    watch_wait_request(&w, 1);
    w.a.pending_replies++;
    g_dbus_connection_call(second, BUS_NAME, OBJ_PATH, IFACE, "SignEvent",
        g_variant_new("(sss)", article_too, ctx->npub, "contract-test"), G_VARIANT_TYPE("(s)"),
        G_DBUS_CALL_FLAGS_NONE, 30000, NULL, on_async_reply, &w.a);
    for (int i = 0; i < 40; i++) { watch_drain(); g_usleep(10 * 1000); }
    CHECK(w.a.n_requests == 1 && w.a.replies->len == 0);
    approve(ctx, w.a.req_id, TRUE, TRUE);
    watch_wait_replies(&w);
    CHECK(w.a.replies->len == 2 && w.a.n_requests == 1);
    for (guint i = 0; i < 2; i++) {
      GVariant *reply = w.a.replies->pdata[i]; GError *e = w.a.errors->pdata[i];
      if (!reply) { g_printerr("same-scope reply %u: %s\n", i, e ? e->message : "?"); exit(1); }
      const gchar *text = NULL; g_variant_get(reply, "(&s)", &text);
      assert_signed_event(text, ctx->pk_hex, NOSTR_KIND_ARTICLE, 0);
    }
    close_conn(second);
    watch_stop(ctx, &w);
  }
  /* F1 (deny precedence over a later declaration): block one kind through
   * the ordinary review, then declare a set that includes it. The set is
   * reported with that entry denied, writes no allow for it, and the kind
   * stays blocked without a prompt. */
  {
    g_usleep(120 * 1000);
    watch_start(ctx, &w);
    g_autofree gchar *zap = groundhog_event(NOSTR_KIND_ZAP_REQUEST, NULL);
    watch_call(ctx, &w, "SignEvent", g_variant_new("(sss)", zap, ctx->npub, "contract-test"));
    watch_wait_request(&w, 1);
    approve(ctx, w.a.req_id, FALSE, TRUE); /* block this operation for this app */
    watch_wait_replies(&w);
    expect_remote_error(w.a.errors->pdata[0], ERR_DENIED);
    watch_stop(ctx, &w);
    GVariantBuilder with_zap; g_variant_builder_init(&with_zap, G_VARIANT_TYPE("aa{sv}"));
    g_variant_builder_add_value(&with_zap, declared_entry("sign_event", NOSTR_KIND_ZAP_REQUEST));
    g_variant_builder_add_value(&with_zap, declared_entry("sign_event", NOSTR_KIND_SIMPLE_GROUP_JOIN_REQUEST));
    g_variant_builder_add_value(&with_zap, declared_entry("get_relays", -1));
    g_usleep(120 * 1000); /* the daemon allows one new prompt per 100 ms per sender */
    watch_start(ctx, &w);
    w.a.pending_replies++;
    g_dbus_connection_call(ctx->bus, BUS_NAME, OBJ_PATH, IFACE, "RequestPermissions",
        g_variant_new("(@aa{sv}@a{sv})", g_variant_builder_end(&with_zap), declared_context(ctx)),
        G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 30000, NULL, on_async_reply, &w.a);
    watch_wait_request(&w, 1); /* get_relays is new: one review, zap shown denied */
    {
      g_autoptr(GVariant) info = call(ctx->bus, "GetApprovalInfo", g_variant_new("(s)", w.a.req_id), "(a{sv})", &err);
      CHECK(info != NULL);
      g_autoptr(GVariant) row = g_variant_get_child_value(info, 0);
      g_autoptr(GVariant) summary = g_variant_lookup_value(row, "event_summary", G_VARIANT_TYPE_VARDICT);
      g_autoptr(GVariant) declared = g_variant_lookup_value(summary, "declared_permissions", G_VARIANT_TYPE("aa{sv}"));
      CHECK(declared && g_variant_n_children(declared) == 3);
      guint denied_shown = 0;
      for (gsize i = 0; i < 3; i++) {
        g_autoptr(GVariant) entry = g_variant_get_child_value(declared, i); const gchar *state = NULL; guint32 kind = 0;
        CHECK(g_variant_lookup(entry, "state", "&s", &state)); g_variant_lookup(entry, "kind", "u", &kind);
        if (kind == NOSTR_KIND_ZAP_REQUEST) { CHECK(g_strcmp0(state, "denied") == 0); denied_shown++; }
        else if (kind == NOSTR_KIND_SIMPLE_GROUP_JOIN_REQUEST) CHECK(g_strcmp0(state, "granted") == 0);
        else CHECK(g_strcmp0(state, "requested") == 0);
      }
      CHECK(denied_shown == 1);
    }
    approve(ctx, w.a.req_id, TRUE, FALSE);
    watch_wait_replies(&w);
    GVariant *reply = w.a.replies->pdata[0];
    if (!reply) { g_printerr("RequestPermissions (with block): %s\n", ((GError *)w.a.errors->pdata[0])->message); exit(1); }
    CHECK(declared_count(reply, "granted") == 2 && declared_count(reply, "denied") == 1);
    watch_stop(ctx, &w);
    GVariant *r = no_prompt(ctx, "SignEvent", g_variant_new("(sss)", zap, ctx->npub, "contract-test"), &err);
    CHECK(r == NULL); expect_remote_error(err, ERR_DENIED); g_clear_error(&err);
    /* F5: the identity-less GetRelays entrypoint is covered by the declared
     * get_relays: no prompt (this fixture has no relay configuration). */
    r = no_prompt(ctx, "GetRelays", NULL, &err);
    CHECK(r == NULL); expect_remote_error(err, ERR_NOT_FND); g_clear_error(&err);
  }
  /* Malformed declarations fail before any prompt. */
  {
    GVariantBuilder bad; GVariant *r;
    g_variant_builder_init(&bad, G_VARIANT_TYPE("aa{sv}"));
    g_variant_builder_add_value(&bad, declared_entry("switch_relays", -1));
    r = call(ctx->bus, "RequestPermissions", g_variant_new("(@aa{sv}@a{sv})", g_variant_builder_end(&bad), declared_context(ctx)), "(a{sv})", &err);
    CHECK(r == NULL); expect_remote_error(err, ERR_INVALID); g_clear_error(&err);
    g_variant_builder_init(&bad, G_VARIANT_TYPE("aa{sv}"));
    g_variant_builder_add_value(&bad, declared_entry("sign_event", -1));
    r = call(ctx->bus, "RequestPermissions", g_variant_new("(@aa{sv}@a{sv})", g_variant_builder_end(&bad), declared_context(ctx)), "(a{sv})", &err);
    CHECK(r == NULL); expect_remote_error(err, ERR_INVALID); g_clear_error(&err);
    g_variant_builder_init(&bad, G_VARIANT_TYPE("aa{sv}"));
    r = call(ctx->bus, "RequestPermissions", g_variant_new("(@aa{sv}@a{sv})", g_variant_builder_end(&bad), declared_context(ctx)), "(a{sv})", &err);
    CHECK(r == NULL); expect_remote_error(err, ERR_INVALID); g_clear_error(&err);
    r = call(ctx->bus, "RequestPermissions", g_variant_new("(@aa{sv}@a{sv})", groundhog_permissions(), context_one("secret", g_variant_new_string("x"))), "(a{sv})", &err);
    CHECK(r == NULL); expect_remote_error(err, ERR_INVALID); g_clear_error(&err);
  }
  g_free(ciphertext); free(peer_sk); free(peer_pk);
}
static void test_call_with_context(Ctx *ctx) {
  const gchar *reject[] = {"StoreKey", "ApproveRequest", "ApproveFlowRequest", "ListIdentities", "ListGrants", "CallWithContext", "Unknown",
    "GetPublicKey", "GetRelays", "GetPublicKeyForApp", "NIP44EncryptB64", "DecryptZapEvent", "EnableTypedApprovalErrors"};
  for (guint i = 0; i < G_N_ELEMENTS(reject); i++)
    context_reject(ctx, reject[i], g_variant_new("(s)", "not allowed"), context_one(NULL, NULL));
  context_reject(ctx, "SignEvent", g_variant_new("(s)", "wrong tuple"), context_one(NULL, NULL));
  context_reject(ctx, "SignEvent", context_arguments(), context_one("unknown", g_variant_new_string("x")));
  context_reject(ctx, "SignEvent", context_arguments(), context_one("reason", g_variant_new_uint32(1)));
  gchar *long_text = g_strnfill(161, 'x');
  context_reject(ctx, "SignEvent", context_arguments(), context_one("reason", g_variant_new_string(long_text)));
  g_free(long_text);
  GString *unicode = g_string_new(NULL);
  for (guint i = 0; i < 129; i++) g_string_append(unicode, "\U0001f600");
  context_reject(ctx, "SignEvent", context_arguments(), context_one("reason", g_variant_new_string(unicode->str)));
  g_string_free(unicode, TRUE);
  long_text = g_strnfill(65, 'x');
  context_reject(ctx, "SignEvent", context_arguments(), context_one("purpose", g_variant_new_string(long_text)));
  context_reject(ctx, "SignEvent", context_arguments(), context_one("flow_id", g_variant_new_string(long_text)));
  g_free(long_text);
  context_reject(ctx, "SignEvent", context_arguments(), context_one("flow_size", g_variant_new_string("2")));
  context_reject(ctx, "SignEvent", context_arguments(), context_one("flow_size", g_variant_new_uint32(2))); /* missing flow_id */
  context_reject(ctx, "SignEvent", context_arguments(), context_one("flow_size", g_variant_new_uint32(0)));
  context_reject(ctx, "SignEvent", context_arguments(), context_one("flow_size", g_variant_new_uint32(1025)));
  GVariantBuilder context;
  g_variant_builder_init(&context, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&context, "{sv}", "reason", g_variant_new_string("one"));
  g_variant_builder_add(&context, "{sv}", "reason", g_variant_new_string("two"));
  context_reject(ctx, "SignEvent", context_arguments(), g_variant_builder_end(&context));

  Watch w; watch_start(ctx, &w);
  g_variant_builder_init(&context, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&context, "{sv}", "reason", g_variant_new_string("Publish this note"));
  g_variant_builder_add(&context, "{sv}", "purpose", g_variant_new_string("posting"));
  g_variant_builder_add(&context, "{sv}", "flow_id", g_variant_new_string("test-flow"));
  g_variant_builder_add(&context, "{sv}", "flow_size", g_variant_new_uint32(2));
  w.a.pending_replies++;
  g_dbus_connection_call(ctx->bus, BUS_NAME, OBJ_PATH, IFACE, "CallWithContext",
    g_variant_new("(sv@a{sv})", "SignEvent", g_variant_new("(sss)",
      "{\"kind\":1,\"tags\":[[\"t\",\"test\"]],\"content\":\"context\"}", ctx->npub, "context-client"),
      g_variant_builder_end(&context)), G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 30000, NULL, on_async_reply, &w.a);
  watch_wait_request(&w, 1);
  GError *error = NULL;
  GVariant *result = call(ctx->bus, "GetApprovalInfo", g_variant_new("(s)", w.a.req_id), "(a{sv})", &error);
  CHECK(result != NULL && error == NULL);
  GVariant *info = g_variant_get_child_value(result, 0);
  const gchar *text = NULL; guint32 kind = 0, remaining = 0; guint64 expires = 0;
  CHECK(g_variant_lookup(info, "transport", "&s", &text) && !strcmp(text, "DBUS"));
  CHECK(g_variant_lookup(info, "operation", "&s", &text) && !strcmp(text, "sign_event"));
  CHECK(g_variant_lookup(info, "event_kind", "u", &kind) && kind == 1);
  CHECK(g_variant_lookup(info, "reason", "&s", &text) && !strcmp(text, "Publish this note"));
  CHECK(g_variant_lookup(info, "reason_source", "&s", &text) && !strcmp(text, "caller"));
  CHECK(g_variant_lookup(info, "flow_id", "&s", &text) && !strcmp(text, "test-flow"));
  guint32 flow_size = 0;
  CHECK(g_variant_lookup(info, "flow_size", "u", &flow_size) && flow_size == 2);
  CHECK(g_variant_lookup(info, "state", "&s", &text) && !strcmp(text, "PENDING"));
  CHECK(g_variant_lookup(info, "expires_at", "t", &expires) && expires > (guint64)time(NULL));
  CHECK(g_variant_lookup(info, "remaining_seconds", "u", &remaining) && remaining > 0 && remaining <= 300);
  GVariant *summary = g_variant_lookup_value(info, "event_summary", G_VARIANT_TYPE_VARDICT);
  CHECK(summary != NULL);
  CHECK(g_variant_lookup(summary, "tag_count", "u", &kind) && kind == 1);
  g_variant_unref(summary); g_variant_unref(info); g_variant_unref(result);
  approve(ctx, w.a.req_id, TRUE, FALSE); watch_wait_replies(&w);
  CHECK(w.a.replies->pdata[0] != NULL && w.a.errors->pdata[0] == NULL);
  GVariant *wrapped = g_variant_get_child_value(w.a.replies->pdata[0], 0);
  GVariant *tuple = g_variant_get_variant(wrapped);
  CHECK(g_variant_is_of_type(tuple, G_VARIANT_TYPE("(s)")));
  g_variant_get(tuple, "(&s)", &text);
  assert_signed_event(text, ctx->pk_hex, 1, (int64_t)time(NULL));
  g_variant_unref(tuple); g_variant_unref(wrapped); watch_stop(ctx, &w);

  /* Named crypto context must reach the same gate with its claim intact,
   * never silently submit as the empty compatibility principal. */
  const gchar *named[] = {"NIP04EncryptForApp", "NIP04DecryptForApp",
      "NIP44EncryptForApp", "NIP44DecryptForApp"};
  for (guint i = 0; i < G_N_ELEMENTS(named); i++) {
    context_reject(ctx, named[i], context_arguments(), context_one(NULL, NULL));
    Watch crypto; watch_start(ctx, &crypto);
    GDBusConnection *consumer = open_conn();
    crypto.a.pending_replies++;
    g_dbus_connection_call(consumer, BUS_NAME, OBJ_PATH, IFACE, "CallWithContext",
        g_variant_new("(sv@a{sv})", named[i],
          g_variant_new("(ssss)", "ciphertext-or-plaintext", ctx->pk_hex, ctx->npub, "named-context"),
          context_one("reason", g_variant_new_string("Review named crypto"))),
        G_VARIANT_TYPE("(v)"), 0, 30000, NULL, on_async_reply, &crypto.a);
    watch_wait_request(&crypto, 1);
    g_autoptr(GError) named_error = NULL;
    g_autoptr(GVariant) named_result = call(ctx->bus, "GetApprovalInfo",
        g_variant_new("(s)", crypto.a.req_id), "(a{sv})", &named_error);
    CHECK(named_result && !named_error);
    g_autoptr(GVariant) row = g_variant_get_child_value(named_result, 0);
    const gchar *claim = NULL, *principal = NULL;
    CHECK(g_variant_lookup(row, "claimed_app_id", "&s", &claim) && !strcmp(claim, "named-context"));
    CHECK(g_variant_lookup(row, "principal", "&s", &principal) && !strcmp(principal, pr(ctx, "named-context")));
    approve(ctx, crypto.a.req_id, FALSE, FALSE); watch_wait_replies(&crypto);
    CHECK(crypto.a.replies->len == 1 && crypto.a.replies->pdata[0] == NULL);
    close_conn(consumer); watch_stop(ctx, &crypto);
  }
}

static void test_gating(Ctx *ctx) {
  char *peer_sk = nostr_key_generate_private();
  char *peer_pk = nostr_key_get_public(peer_sk);
  CHECK(peer_sk && peer_pk);
  GError *err = NULL;
  char *preview = NULL;

  /* y02q: decrypt is parked until approved; the prompt names the verified
   * principal (not the claimed app_id) and the resolved npub. */
  char *ct = incoming_nip44(ctx, peer_sk, "dm one");
  GVariant *r = interactive(ctx, "NIP44Decrypt", g_variant_new("(sss)", ct, peer_pk, ""),
                            "nip44_decrypt", ctx->principal, TRUE, FALSE, &preview, &err);
  if (!r) { g_printerr("NIP44Decrypt after approve: %s\n", err ? err->message : "?"); exit(1); }
  const char *pt = NULL;
  g_variant_get(r, "(&s)", &pt);
  CHECK(g_strcmp0(pt, "dm one") == 0);
  CHECK(preview && strstr(preview, peer_pk) != NULL);
  g_variant_unref(r); g_free(preview); preview = NULL;
  g_free(ct);
  g_usleep(150 * 1000);

  /* Allow-once is not remembered: the next decrypt prompts again; deny. */
  ct = incoming_nip44(ctx, peer_sk, "dm two");
  r = interactive(ctx, "NIP44Decrypt", g_variant_new("(sss)", ct, peer_pk, ""),
                  "nip44_decrypt", ctx->principal, FALSE, FALSE, NULL, &err);
  CHECK(r == NULL);
  expect_remote_error(err, ERR_DENIED);
  g_clear_error(&err);
  g_usleep(150 * 1000);

  /* NIP04Decrypt, NIP44DecryptB64, GetPublicKey and GetRelays are gated too. */
  r = interactive(ctx, "NIP04Decrypt", g_variant_new("(sss)", "bm90LWEtcmVhbC1jaXBoZXI=?iv=AAAAAAAAAAAAAAAAAAAAAA==", peer_pk, ""),
                  "nip04_decrypt", ctx->principal, FALSE, FALSE, NULL, &err);
  CHECK(r == NULL); expect_remote_error(err, ERR_DENIED); g_clear_error(&err);
  g_usleep(150 * 1000);
  r = interactive(ctx, "NIP44DecryptB64", g_variant_new("(sss)", ct, peer_pk, ""),
                  "nip44_decrypt", ctx->principal, FALSE, FALSE, NULL, &err);
  CHECK(r == NULL); expect_remote_error(err, ERR_DENIED); g_clear_error(&err);
  g_usleep(150 * 1000);
  r = interactive(ctx, "GetPublicKey", NULL, "get_public_key", ctx->principal, TRUE, FALSE, NULL, &err);
  CHECK(r != NULL);
  const char *np = NULL; g_variant_get(r, "(&s)", &np);
  CHECK(g_strcmp0(np, ctx->npub) == 0);
  g_variant_unref(r);
  g_usleep(150 * 1000);
  r = interactive(ctx, "GetRelays", NULL, "get_relays", ctx->principal, FALSE, FALSE, NULL, &err);
  CHECK(r == NULL); expect_remote_error(err, ERR_DENIED); g_clear_error(&err);
  g_usleep(150 * 1000);
  g_free(ct);

  /* The pre-0.4.0 ACL entries ("contract-legacy:") are not honoured. */
  r = interactive(ctx, "SignEvent",
                  g_variant_new("(sss)", "{\"kind\":1,\"created_at\":0,\"tags\":[],\"content\":\"legacy\"}",
                                "", "contract-legacy"),
                  "event", pr(ctx, "contract-legacy"), FALSE, FALSE, NULL, &err);
  CHECK(r == NULL); expect_remote_error(err, ERR_DENIED); g_clear_error(&err);
  g_usleep(150 * 1000);

  /* phk4: claiming a web origin does not inherit its grant, and the
   * approver sees both the verified principal and the claimed id. Needs a
   * bus that attests PIDs. */
  if (!ctx->attested) {
    g_print("SKIP spoofed-app_id check: the bus does not attest caller PIDs here\n");
  } else {
    g_usleep(120 * 1000);
    Watch w;
    watch_start(ctx, &w);
    watch_call(ctx, &w, "SignEvent",
               g_variant_new("(sss)", "{\"kind\":1,\"created_at\":0,\"tags\":[],\"content\":\"spoof\"}",
                             "", "https://allowed.example"));
    watch_wait_request(&w, 1);
    CHECK(g_strcmp0(w.a.app_id, ctx->principal) == 0);
    GVariant *info = call(ctx->bus, "GetApprovalInfo", g_variant_new("(s)", w.a.req_id), "(a{sv})", &err);
    if (!info) { g_printerr("GetApprovalInfo: %s\n", err ? err->message : "?"); exit(1); }
    GVariant *d = g_variant_get_child_value(info, 0);
    const char *v = NULL;
    CHECK(g_variant_lookup(d, "claimed_app_id", "&s", &v) && g_strcmp0(v, "https://allowed.example") == 0);
    CHECK(g_variant_lookup(d, "principal", "&s", &v) && g_strcmp0(v, ctx->principal) == 0);
    CHECK(g_variant_lookup(d, "principal_kind", "&s", &v) &&
          (g_strcmp0(v, "executable") == 0 || g_strcmp0(v, "systemd-scope") == 0));
    CHECK(g_variant_lookup(d, "kind", "&s", &v) && g_strcmp0(v, "event") == 0);
    gboolean rememberable = FALSE;
    CHECK(g_variant_lookup(d, "rememberable", "b", &rememberable) && rememberable);
    g_variant_unref(d); g_variant_unref(info);
    approve(ctx, w.a.req_id, FALSE, FALSE);
    watch_wait_replies(&w);
    CHECK(w.a.replies->pdata[0] == NULL);
    expect_remote_error(w.a.errors->pdata[0], ERR_DENIED);
    watch_stop(ctx, &w);
  }
  g_usleep(150 * 1000);

  /* eie5: remember with the empty selector (what gnostr and the browser
   * bridge send) → the grant is stored under the resolved npub → the next
   * SignEvent, with "" or with the npub as selector, is not prompted. */
  int64_t now = (int64_t)time(NULL);
  r = interactive(ctx, "SignEvent",
                  g_variant_new("(sss)", "{\"kind\":1,\"created_at\":0,\"tags\":[],\"content\":\"remember me\"}",
                                "", "contract-test"),
                  "event", pr(ctx, "contract-test"), TRUE, TRUE, NULL, &err);
  CHECK(r != NULL);
  const char *signed_json = NULL;
  g_variant_get(r, "(&s)", &signed_json);
  assert_signed_event(signed_json, ctx->pk_hex, 1, now);
  g_variant_unref(r);
  {
    char *key = g_strdup_printf("%s|%s", pr(ctx, "contract-test"), ctx->npub);
    CHECK(grants_has(ctx, "event", key, "allow"));
    g_free(key);
  }
  /* Three selector shapes for one key: empty (active), its npub and its
   * hex public key (nostrc-a4w5 maps both onto the active identity). */
  const char *selectors[] = { "", ctx->npub, ctx->pk_hex };
  for (size_t i = 0; i < G_N_ELEMENTS(selectors); i++) {
    r = no_prompt(ctx, "SignEvent",
                  g_variant_new("(sss)", "{\"kind\":1,\"created_at\":0,\"tags\":[],\"content\":\"again\"}",
                                selectors[i], ctx->attested ? "whatever-app" : "contract-test"), &err);
    if (!r) { g_printerr("remembered SignEvent (selector #%zu): %s\n", i, err ? err->message : "?"); exit(1); }
    g_variant_get(r, "(&s)", &signed_json);
    assert_signed_event(signed_json, ctx->pk_hex, 1, now);
    g_variant_unref(r);
  }

  /* f7hk: the remembered "event" allow does not cover decryption; a
   * remembered deny for nip44_decrypt then refuses without prompting while
   * SignEvent stays allowed. */
  ct = incoming_nip44(ctx, peer_sk, "dm three");
  r = interactive(ctx, "NIP44Decrypt", g_variant_new("(sss)", ct, peer_pk, ""),
                  "nip44_decrypt", ctx->principal, FALSE, TRUE, NULL, &err);
  CHECK(r == NULL); expect_remote_error(err, ERR_DENIED); g_clear_error(&err);
  r = no_prompt(ctx, "NIP44Decrypt", g_variant_new("(sss)", ct, peer_pk, ""), &err);
  CHECK(r == NULL); expect_remote_error(err, ERR_DENIED); g_clear_error(&err);
  r = no_prompt(ctx, "SignEvent",
                g_variant_new("(sss)", "{\"kind\":1,\"created_at\":0,\"tags\":[],\"content\":\"still ok\"}", "",
                              "contract-test"),
                &err);
  CHECK(r != NULL); g_variant_unref(r);
  g_free(ct);
  g_usleep(150 * 1000);

  /* G03: another event kind never inherits the note grant. A fresh bus
   * connection avoids the per-sender prompt cooldown, not permission checks. */
  {
    Ctx other_connection = *ctx; other_connection.bus = open_conn();
    g_autofree gchar *reaction = g_strdup_printf("{\"kind\":%d,\"created_at\":0,\"tags\":[],\"content\":\"+\"}", NOSTR_KIND_REACTION);
    r = interactive(&other_connection, "SignEvent", g_variant_new("(sss)", reaction, "", "contract-test"),
        "event", pr(ctx, "contract-test"), FALSE, TRUE, NULL, &err);
    CHECK(r == NULL); expect_remote_error(err, ERR_DENIED); g_clear_error(&err);
    close_conn(other_connection.bus);
    r = call(ctx->bus, "ListGrants", NULL, "(a(sssbt))", &err); CHECK(r != NULL);
    g_autoptr(GVariant) legacy_rows = g_variant_get_child_value(r, 0);
    for (gsize i = 0; i < g_variant_n_children(legacy_rows); i++) {
      g_autoptr(GVariant) row = g_variant_get_child_value(legacy_rows, i); const gchar *op = NULL;
      g_variant_get_child(row, 0, "&s", &op); CHECK(strcmp(op, "event") != 0);
    }
    g_variant_unref(r);
    r = call(ctx->bus, "RevokeGrant", g_variant_new("(sss)", "event", pr(ctx, "contract-test"), ctx->npub), "(b)", &err);
    CHECK(r != NULL); gboolean removed = FALSE; g_variant_get(r, "(b)", &removed); CHECK(removed); g_variant_unref(r);
    g_autofree gchar *key = g_strdup_printf("%s|%s", pr(ctx, "contract-test"), ctx->npub);
    CHECK(!grants_has(ctx, "event", key, "allow"));
    r = call(ctx->bus, "RevokeGrant", g_variant_new("(sss)", "event", pr(ctx, "contract-test"), ctx->npub), "(b)", &err);
    CHECK(r != NULL); g_variant_get(r, "(b)", &removed); CHECK(!removed); g_variant_unref(r);
  }

  /* Queued identical calls share one prompt; one approval answers all. */
  {
    g_usleep(120 * 1000);
    Watch w;
    watch_start(ctx, &w);
    char *cts[3];
    for (int i = 0; i < 3; i++) {
      cts[i] = g_strdup("identical plaintext");
    }
    /* A fresh kind (encrypt) so the remembered decrypt deny does not apply. */
    for (int i = 0; i < 3; i++)
      watch_call(ctx, &w, "NIP44Encrypt", g_variant_new("(sss)", cts[i], peer_pk, ""));
    watch_wait_request(&w, 1);
    CHECK(g_strcmp0(w.a.kind, "nip44_encrypt") == 0);
    /* Let the other two reach the daemon, then answer once. */
    for (int i = 0; i < 20; i++) { watch_drain(); g_usleep(10 * 1000); }
    GVariant *info = call(ctx->bus, "GetApprovalInfo", g_variant_new("(s)", w.a.req_id), "(a{sv})", &err);
    CHECK(info != NULL);
    GVariant *d = g_variant_get_child_value(info, 0);
    guint32 ncalls = 0;
    CHECK(g_variant_lookup(d, "calls", "u", &ncalls) && ncalls == 3);
    g_variant_unref(d); g_variant_unref(info);
    approve(ctx, w.a.req_id, TRUE, FALSE);
    watch_wait_replies(&w);
    CHECK(w.a.n_requests == 1);
    CHECK(w.a.replies->len == 3);
    for (guint i = 0; i < 3; i++) CHECK(w.a.replies->pdata[i] != NULL);
    watch_stop(ctx, &w);
    for (int i = 0; i < 3; i++) free(cts[i]);
  }
  g_usleep(150 * 1000);

  /* One application cannot park more than 8 requests (the table is shared
   * with every other app); the 9th is refused, the 8 still answerable.
   * Forget the grants remembered above first (the daemon reloads the file
   * when it changes).
   * The daemon also allows one new prompt per 100 ms per sender. Each call
   * goes out 120 ms after the previous prompt was seen, which is after the
   * daemon took its time: paced by the test's clock alone, a daemon that fell
   * behind handled two calls back to back and refused the second as rate
   * limited instead (nostrc-oauv). */
  {
    write_file(ctx->grants_path, "");
    g_autofree gchar *dir = g_path_get_dirname(ctx->grants_path);
    g_autofree gchar *v2 = g_build_filename(dir, "signer-permissions-v2.ini", NULL);
    CHECK(g_unlink(v2) == 0);
    Watch w;
    watch_start(ctx, &w);
    for (guint i = 0; i < 9; i++) {
      g_usleep(120 * 1000);
      gchar *ev = g_strdup_printf("{\"kind\":1,\"created_at\":0,\"tags\":[],\"content\":\"cap %u\"}", i);
      watch_call(ctx, &w, "SignEvent", g_variant_new("(sss)", ev, "", "contract-cap"));
      g_free(ev);
      if (i < 8) watch_wait_request(&w, i + 1);
    }
    while (w.a.replies->len < 1) g_main_loop_run(w.a.loop);
    CHECK(w.a.n_requests == 8);
    CHECK(w.a.replies->len == 1 && w.a.replies->pdata[0] == NULL);
    expect_approval_error(w.a.errors->pdata[0], "org.nostr.Signer.Error.RateLimited",
                          "too many of this application's requests are awaiting approval");
    g_free(w.a.req_id); w.a.req_id = NULL;
    /* IDs are opaque: enumerate the preserved pending snapshot instead. */
    GVariant *info = call(ctx->bus, "ListPendingRequests", NULL, "(a(sssss))", NULL);
    CHECK(info != NULL);
    GVariant *rows = g_variant_get_child_value(info, 0);
    guint denied = 0;
    for (gsize n = 0; n < g_variant_n_children(rows); n++) {
      GVariant *row = g_variant_get_child_value(rows, n);
      const gchar *id = NULL;
      g_variant_get_child(row, 4, "&s", &id);
      CHECK(strlen(id) == 64);
      approve(ctx, id, FALSE, FALSE);
      denied++;
      g_variant_unref(row);
    }
    g_variant_unref(rows); g_variant_unref(info);
    CHECK(denied == 8);
    watch_wait_replies(&w);
    watch_stop(ctx, &w);
  }

  /* Unknown request ids return ERR_NOT_FOUND (nip55l 0.6.0). */
  {
    GVariant *ok = approve_call(ctx, "req-does-not-exist", TRUE, FALSE, &err);
    CHECK(ok == NULL);
    expect_remote_error(err, ERR_NOT_FND);
    g_clear_error(&err);
  }

  /* No approval agent on the bus and none the bus can start (no service
   * file here): the request is queued privately, the daemon's attempt
   * to start the UI fails, and the call is rejected (nostrc-sh5h). The
   * daemon checks its prompt rate limit before the agent, so this call too
   * must come 100 ms after the last prompt (nostrc-oauv). */
  {
    g_usleep(120 * 1000);
    GVariant *rel = g_dbus_connection_call_sync(ctx->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "ReleaseName", g_variant_new("(s)", APPROVER_NAME),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
    CHECK(rel != NULL); g_variant_unref(rel);
    Watch w;
    watch_start(ctx, &w);
    r = call(ctx->bus, "NIP04Encrypt", g_variant_new("(sss)", "hi", peer_pk, ""), "(s)", &err);
    CHECK(r == NULL); expect_remote_error(err, ERR_DENIED); g_clear_error(&err);
    watch_drain();
    CHECK(w.a.n_requests == 0); /* No authenticated UI owner: no private content signal. */
    watch_stop(ctx, &w);
  }

  free(peer_sk);
  free(peer_pk);
}

/* Typed approval errors (nip55l 0.5.0, nostrc-qp24.16). The daemon runs
 * with a 1 s approval TTL, no grants, and swaps its active key with
 * @swap_sk on every approval. ctx->bus stays a pre-0.5.0 client; other
 * connections of this process opt in. */
static void expect_approval_error(GError *err, const char *name, const char *msg) {
  expect_remote_error(err, name);
  GError *copy = g_error_copy(err);
  g_dbus_error_strip_remote_error(copy);
  if (g_strcmp0(copy->message, msg) != 0) g_printerr("message: want %s got %s\n", msg, copy->message);
  CHECK(g_strcmp0(copy->message, msg) == 0);
  g_error_free(copy);
}

static GDBusConnection *open_conn(void) {
  GError *err = NULL;
  gchar *addr = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, NULL, &err);
  CHECK(addr != NULL);
  GDBusConnection *c = g_dbus_connection_new_for_address_sync(addr,
      G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
      NULL, NULL, &err);
  CHECK(c != NULL);
  g_free(addr);
  return c;
}

static void close_conn(GDBusConnection *c) {
  CHECK(g_dbus_connection_close_sync(c, NULL, NULL));
  g_object_unref(c);
}

/* NIP44Encrypt on @c for @selector, parked, then answered with @decision.
 * The prompt must name @want_identity. Returns the call's error. */
static GError *answer_parked(Ctx *ctx, GDBusConnection *c, const char *peer_pk,
                             const char *selector, const char *want_identity,
                             gboolean decision, gboolean remember, gboolean want_approve_ok) {
  g_usleep(120 * 1000); /* one new prompt per 100 ms per sender */
  Watch w;
  watch_start(ctx, &w);
  w.a.pending_replies++;
  g_dbus_connection_call(c, BUS_NAME, OBJ_PATH, IFACE, "NIP44EncryptForApp",
                         g_variant_new("(ssss)", "hi", peer_pk, selector, "contract-test"), G_VARIANT_TYPE("(s)"),
                         G_DBUS_CALL_FLAGS_NONE, 15000, NULL, on_async_reply, &w.a);
  watch_wait_request(&w, 1);
  CHECK(g_strcmp0(w.a.identity, want_identity) == 0);
  GError *approve_err = NULL;
  GVariant *approved = approve_call(ctx, w.a.req_id, decision, remember, &approve_err);
  CHECK(approved != NULL && approve_err == NULL);
  gboolean approve_ok = FALSE;
  g_variant_get(approved, "(b)", &approve_ok);
  CHECK(approve_ok == want_approve_ok);
  g_variant_unref(approved);
  watch_wait_replies(&w);
  CHECK(w.a.replies->pdata[0] == NULL);
  GError *err = g_error_copy(w.a.errors->pdata[0]);
  watch_stop(ctx, &w);
  return err;
}

static void test_typed_approval_errors(Ctx *ctx, const char *swap_sk) {
  static const char no_agent[] = "approval required but no approval agent is running (start Grotto)";
  static const char changed[] = "the identity changed while awaiting approval";
  GError *err = NULL;
  char *peer_sk = nostr_key_generate_private();
  char *peer_pk = nostr_key_get_public(peer_sk);
  char *swap_pk = nostr_key_get_public(swap_sk);
  CHECK(peer_sk && peer_pk && swap_pk);
  uint8_t b[32];
  char *swap_npub = NULL;
  CHECK(nostr_hex2bin(b, swap_pk, 32) && nostr_nip19_encode_npub(b, &swap_npub) == 0);
  GDBusConnection *typed = open_conn();
  GVariant *r = g_dbus_connection_call_sync(typed, BUS_NAME, OBJ_PATH, IFACE, "EnableTypedApprovalErrors",
      NULL, G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
  CHECK(r != NULL); g_variant_unref(r);

  /* Unanswered until the TTL: ApprovalDenied for the old client,
   * ApprovalTimedOut for the one that opted in. Same message for both. */
  r = call(ctx->bus, "NIP44Encrypt", g_variant_new("(sss)", "hi", peer_pk, ""), "(s)", &err);
  CHECK(r == NULL); expect_approval_error(err, ERR_DENIED, "approval timed out"); g_clear_error(&err);
  r = call(typed, "NIP44Encrypt", g_variant_new("(sss)", "hi", peer_pk, ""), "(s)", &err);
  CHECK(r == NULL); expect_approval_error(err, ERR_TIMED_OUT, "approval timed out"); g_clear_error(&err);

  /* A denial stays ApprovalDenied after the opt-in (and swaps no key). */
  err = answer_parked(ctx, typed, peer_pk, ctx->npub, ctx->npub, FALSE, FALSE, TRUE);
  expect_approval_error(err, ERR_DENIED, "user denied"); g_clear_error(&err);

  /* Approved, but the active account switched during the prompt. With the
   * active npub as explicit selector (as Groundhog sends it) the request is
   * bound to that npub and fails rather than using the new key:
   * IdentityChanged after the opt-in, ApprovalDenied for the old client. */
  err = answer_parked(ctx, typed, peer_pk, ctx->npub, ctx->npub, TRUE, TRUE, FALSE); /* active -> swap key; never remember */
  expect_approval_error(err, ERR_IDENTITY, changed); g_clear_error(&err);
  err = answer_parked(ctx, ctx->bus, peer_pk, swap_npub, swap_npub, TRUE, FALSE, FALSE); /* swap key -> original */
  expect_approval_error(err, ERR_DENIED, changed); g_clear_error(&err);

  /* No approval agent on the bus: NoApprovalAgent only after the opt-in. */
  GVariant *rel = g_dbus_connection_call_sync(ctx->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "ReleaseName", g_variant_new("(s)", APPROVER_NAME),
      G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
  CHECK(rel != NULL); g_variant_unref(rel);
  g_usleep(120 * 1000); /* one new prompt per 100 ms per sender */
  r = call(typed, "NIP44Encrypt", g_variant_new("(sss)", "hi", peer_pk, ""), "(s)", &err);
  CHECK(r == NULL); expect_approval_error(err, ERR_NO_AGENT, no_agent); g_clear_error(&err);
  r = call(ctx->bus, "NIP44Encrypt", g_variant_new("(sss)", "hi", peer_pk, ""), "(s)", &err);
  CHECK(r == NULL); expect_approval_error(err, ERR_DENIED, no_agent); g_clear_error(&err);
  /* The rejected remembered approval must not have left an allow grant for
   * the original identity after the test key swaps back. Use a fresh bus
   * connection so the per-sender prompt limiter cannot mask this check. */
  GDBusConnection *probe = open_conn();
  r = g_dbus_connection_call_sync(probe, BUS_NAME, OBJ_PATH, IFACE, "EnableTypedApprovalErrors",
      NULL, G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
  CHECK(r != NULL); g_variant_unref(r);
  r = call(probe, "NIP44Encrypt", g_variant_new("(sss)", "hi", peer_pk, ctx->npub), "(s)", &err);
  CHECK(r == NULL); expect_approval_error(err, ERR_NO_AGENT, no_agent); g_clear_error(&err);
  close_conn(probe);

  /* An opt-in sent without a reply callback (NO_REPLY_EXPECTED, as the
   * Groundhog adapter sends it) applies to the very next call on the same
   * connection: one connection's calls are handled in order. */
  GDBusConnection *unawaited = open_conn();
  g_dbus_connection_call(unawaited, BUS_NAME, OBJ_PATH, IFACE, "EnableTypedApprovalErrors",
                         NULL, NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
  r = call(unawaited, "NIP44Encrypt", g_variant_new("(sss)", "hi", peer_pk, ""), "(s)", &err);
  CHECK(r == NULL); expect_approval_error(err, ERR_NO_AGENT, no_agent); g_clear_error(&err);

  close_conn(unawaited);
  close_conn(typed);
  free(swap_npub);
  free(swap_pk);
  free(peer_sk);
  free(peer_pk);
}

/* Expired approval: ApproveRequest for a request that timed out returns
 * Error.NotFound, not ok=FALSE (nostrc-dsoz). */
static void test_expired_approve_request(Ctx *ctx) {
  char *peer_sk = nostr_key_generate_private();
  char *peer_pk = nostr_key_get_public(peer_sk);
  CHECK(peer_sk && peer_pk);
  GError *err = NULL;

  /* Trigger a gated call so the daemon parks a request. */
  g_usleep(120 * 1000);
  Watch w;
  watch_start(ctx, &w);
  w.a.pending_replies++;
  g_dbus_connection_call(ctx->bus, BUS_NAME, OBJ_PATH, IFACE, "NIP04Encrypt",
      g_variant_new("(sss)", "hi", peer_pk, ""), G_VARIANT_TYPE("(s)"),
      G_DBUS_CALL_FLAGS_NONE, 30000, NULL, on_async_reply, &w.a);
  watch_wait_request(&w, 1);
  char *req_id = g_strdup(w.a.req_id);
  CHECK(req_id && *req_id);

  /* Let the request expire (TTL=1s + margin). */
  g_usleep(2 * G_USEC_PER_SEC);

  /* Now try to approve the expired request: must get Error.NotFound. */
  GVariant *ok = approve_call(ctx, req_id, TRUE, FALSE, &err);
  CHECK(ok == NULL);
  expect_remote_error(err, ERR_NOT_FND);
  g_clear_error(&err);

  /* The original caller should have received the timeout error. */
  watch_wait_replies(&w);
  CHECK(w.a.errors->len >= 1);

  watch_stop(ctx, &w);
  g_free(req_id);
  free(peer_sk);
  free(peer_pk);
}

/* An untrusted process cannot answer (or inspect) approval requests. */
static void test_untrusted_approver(Ctx *ctx) {
  if (!ctx->attested) {
    g_print("SKIP untrusted-approver check: the bus does not attest caller PIDs here\n");
    return;
  }
  char *peer_sk = nostr_key_generate_private();
  char *peer_pk = nostr_key_get_public(peer_sk);
  Watch w;
  watch_start(ctx, &w);
  GCancellable *cancel = g_cancellable_new();
  w.a.pending_replies++;
  g_dbus_connection_call(ctx->bus, BUS_NAME, OBJ_PATH, IFACE, "NIP04Encrypt",
      g_variant_new("(sss)", "hi", peer_pk, ""), G_VARIANT_TYPE("(s)"),
      G_DBUS_CALL_FLAGS_NONE, 30000, cancel, on_async_reply, &w.a);
  /* An untrusted name owner no longer receives private request IDs/previews.
   * An arbitrary ID must still be rejected before lookup, without approving
   * or exposing the parked call. The real manager-host test also checks a live
   * request ID obtained separately by its authenticated approver fixture. */
  GError *err = NULL;
  const char *opaque_id = "untrusted-cannot-enumerate-pending";
  GVariant *ok = approve_call(ctx, opaque_id, TRUE, TRUE, &err);
  CHECK(ok == NULL); expect_remote_error(err, ERR_PERM); g_clear_error(&err);
  ok = call(ctx->bus, "ApproveFlowRequest", g_variant_new("(sbbt)", opaque_id, TRUE, TRUE, (guint64)600), "(b)", &err);
  CHECK(ok == NULL); expect_remote_error(err, ERR_PERM); g_clear_error(&err);
  GVariant *info = call(ctx->bus, "GetApprovalInfo", g_variant_new("(s)", opaque_id), "(a{sv})", &err);
  CHECK(info == NULL); expect_remote_error(err, ERR_PERM); g_clear_error(&err);
  /* Nor list or revoke grants (nostrc-yjky). */
  info = call(ctx->bus, "ListGrants", NULL, "(a(sssbt))", &err);
  CHECK(info == NULL); expect_remote_error(err, ERR_PERM); g_clear_error(&err);
  info = call(ctx->bus, "RevokeGrant", g_variant_new("(sss)", "event", ctx->principal, "*"), "(b)", &err);
  CHECK(info == NULL); expect_remote_error(err, ERR_PERM); g_clear_error(&err);
  CHECK(w.a.pending_replies == 1); /* still parked, not approved */
  CHECK(!g_file_test(ctx->grants_path, G_FILE_TEST_EXISTS));
  g_cancellable_cancel(cancel);
  watch_wait_replies(&w);
  CHECK(w.a.replies->len == 1 && w.a.replies->pdata[0] == NULL);
  CHECK(g_error_matches(w.a.errors->pdata[0], G_IO_ERROR, G_IO_ERROR_CANCELLED));
  watch_drain(); CHECK(w.a.n_requests == 0);
  g_object_unref(cancel);
  watch_stop(ctx, &w);
  free(peer_sk); free(peer_pk);
}

/* nostrc-mevv: approval-UI trust as the sibling of the daemon's executable,
 * with the installed-path list pointing elsewhere. */
static void test_sibling_approver(Ctx *ctx, gboolean expect_trusted) {
  if (!ctx->attested) {
    g_print("SKIP sibling-approver check: the bus does not attest caller PIDs here\n");
    return;
  }
  GError *err = NULL;
  GVariant *r = call(ctx->bus, "GetApprovalInfo", g_variant_new("(s)", "sibling-no-such-request"), "(a{sv})", &err);
  CHECK(r == NULL); expect_remote_error(err, expect_trusted ? ERR_NOT_FND : ERR_PERM); g_clear_error(&err);
  r = call(ctx->bus, "ListPendingRequests", NULL, "(a(sssss))", &err);
  if (expect_trusted) { CHECK(r != NULL); g_variant_unref(r); }
  else { CHECK(r == NULL); expect_remote_error(err, ERR_PERM); }
  g_clear_error(&err);
}

/* This process as the trusted browser bridge: the app_id is the principal
 * when it is a web origin, so origin grants apply; anything else is not. */
static void test_bridge_origins(Ctx *ctx) {
  if (!ctx->attested) {
    g_print("SKIP bridge check: the bus does not attest caller PIDs here\n");
    return;
  }
  const char *tmpl = "{\"kind\":1,\"created_at\":0,\"tags\":[],\"content\":\"from a site\"}";
  GError *err = NULL;
  GVariant *r = no_prompt(ctx, "SignEvent", g_variant_new("(sss)", tmpl, "", "https://allowed.example"), &err);
  if (!r) { g_printerr("bridge allowed origin: %s\n", err ? err->message : "?"); exit(1); }
  g_variant_unref(r);
  r = no_prompt(ctx, "SignEvent", g_variant_new("(sss)", tmpl, "", "https://denied.example"), &err);
  CHECK(r == NULL); expect_remote_error(err, ERR_DENIED); g_clear_error(&err);
  r = no_prompt(ctx, "GetPublicKeyForApp", g_variant_new("(s)", "https://allowed.example"), &err);
  CHECK(r != NULL);
  const char *np = NULL; g_variant_get(r, "(&s)", &np);
  CHECK(g_strcmp0(np, ctx->npub) == 0);
  g_variant_unref(r);

  /* An origin without a grant prompts as itself; the bridge is "via". */
  {
    g_usleep(120 * 1000);
    Watch w;
    watch_start(ctx, &w);
    watch_call(ctx, &w, "SignEvent", g_variant_new("(sss)", tmpl, "", "https://prompt.example"));
    watch_wait_request(&w, 1);
    CHECK(g_strcmp0(w.a.app_id, "https://prompt.example") == 0);
    GVariant *info = call(ctx->bus, "GetApprovalInfo", g_variant_new("(s)", w.a.req_id), "(a{sv})", &err);
    CHECK(info != NULL);
    GVariant *d = g_variant_get_child_value(info, 0);
    const char *v = NULL;
    CHECK(g_variant_lookup(d, "principal_kind", "&s", &v) && g_strcmp0(v, "website") == 0);
    CHECK(g_variant_lookup(d, "via", "&s", &v) && g_strcmp0(v, ctx->principal) == 0);
    g_variant_unref(d); g_variant_unref(info);
    approve(ctx, w.a.req_id, TRUE, TRUE);
    watch_wait_replies(&w);
    CHECK(w.a.replies->pdata[0] != NULL);
    watch_stop(ctx, &w);
  }
  char *key = g_strdup_printf("https://prompt.example|%s", ctx->npub);
  CHECK(grants_has(ctx, "event", key, "allow"));
  g_free(key);
  r = no_prompt(ctx, "SignEvent", g_variant_new("(sss)", tmpl, "", "https://prompt.example"), &err);
  CHECK(r != NULL); g_variant_unref(r);
  g_usleep(150 * 1000);

  /* Not an origin (or not normalized): the bridge's own principal. */
  const char *not_origins[] = { "contract-test", "https://Allowed.example", "https://allowed.example/path",
                                "http://allowed.example" };
  for (size_t i = 0; i < G_N_ELEMENTS(not_origins); i++) {
    r = interactive(ctx, "SignEvent", g_variant_new("(sss)", tmpl, "", not_origins[i]),
                    "event", ctx->principal, FALSE, FALSE, NULL, &err);
    CHECK(r == NULL); expect_remote_error(err, ERR_DENIED); g_clear_error(&err);
    g_usleep(150 * 1000);
  }
}

/* nostrc-a4w5: a caller's identity selector is never key material. A bare
 * 64-hex is a public key - it must name a known identity - and an nsec is
 * refused; before, any 64-hex was used as the private key, so a pubkey
 * passed by mistake signed with a key derived from the pubkey bytes. */
/* ---------------------------------------------------------------------------
 * NIP-5F socket (nostrc-q23h): same gate as D-Bus
 * ------------------------------------------------------------------------- */

typedef struct { char *dir; char *path; } Nip5fSock;

/* nostrc-l1azx: an argv prefix that runs a process in a new PID namespace
 * (with /proc remounted to match), or NULL if none works here. */
static const char *const *pid_namespace_wrapper(void) {
#ifdef __linux__
  static const char *const variants[][8] = {
    { "unshare", "--pid", "--fork", "--mount-proc", NULL },
    { "unshare", "--user", "--map-current-user", "--pid", "--fork", "--mount-proc", NULL },
    { "unshare", "--user", "--map-root-user", "--pid", "--fork", "--mount-proc", NULL },
  };
  for (gsize i = 0; i < G_N_ELEMENTS(variants); i++) {
    const gchar *argv[9] = { NULL };
    gsize n = 0;
    while (variants[i][n]) { argv[n] = variants[i][n]; n++; }
    argv[n] = "true";
    gint status = 0;
    if (g_spawn_sync(NULL, (gchar **)argv, NULL,
                     G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                     NULL, NULL, NULL, NULL, &status, NULL) &&
        g_spawn_check_wait_status(status, NULL))
      return variants[i];
  }
#endif
  return NULL;
}

typedef struct { gboolean done; gchar *err; } Reaped;
static void on_daemon_reaped(GObject *src, GAsyncResult *res, gpointer data) {
  Reaped *r = data;
  (void)g_subprocess_communicate_utf8_finish(G_SUBPROCESS(src), res, NULL, &r->err, NULL);
  r->done = TRUE;
}
static gboolean on_reap_timeout(gpointer data) { *(gboolean *)data = TRUE; return G_SOURCE_REMOVE; }

/* The bus is in the parent PID namespace, so the PIDs it reports are not
 * this daemon's: it must not serve (and so never owns org.nostr.Signer). */
static void test_foreign_pid_namespace_refused(Ctx *ctx) {
  Reaped r = { FALSE, NULL };
  gboolean timed_out = FALSE;
  g_subprocess_communicate_utf8_async(ctx->daemon, NULL, NULL, on_daemon_reaped, &r);
  guint t = g_timeout_add_seconds(30, on_reap_timeout, &timed_out);
  while (!r.done && !timed_out) g_main_context_iteration(NULL, TRUE);
  if (!timed_out) g_source_remove(t);
  if (!r.done) g_printerr("daemon in another PID namespace is still running after 30 s\n");
  CHECK(r.done);
  CHECK(g_subprocess_get_if_exited(ctx->daemon) && g_subprocess_get_exit_status(ctx->daemon) != 0);
  if (!r.err || !strstr(r.err, "refusing to serve") || !strstr(r.err, "another PID namespace"))
    g_printerr("unexpected daemon stderr:\n%s\n", r.err ? r.err : "(none)");
  CHECK(r.err && strstr(r.err, "refusing to serve") && strstr(r.err, "another PID namespace"));
  g_free(r.err);
  GVariant *owned = g_dbus_connection_call_sync(ctx->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", BUS_NAME),
      G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
  CHECK(owned != NULL);
  gboolean has = TRUE;
  g_variant_get(owned, "(b)", &has);
  g_variant_unref(owned);
  CHECK(!has);
}

static void nip5f_pre_daemon(Ctx *ctx, gpointer data) {
  (void)ctx;
  Nip5fSock *s = data;
  /* Short path: sun_path is 104 bytes on macOS, and $TMPDIR is long there. */
  s->dir = g_strdup("/tmp/n5fXXXXXX");
  CHECK(mkdtemp(s->dir) != NULL);
  remove_at_exit(s->dir);
  s->path = g_build_filename(s->dir, "s.sock", NULL);
  char *ep = g_strconcat("unix:", s->path, NULL);
  g_setenv("NOSTR_SIGNER_ENDPOINT", ep, TRUE);
  g_free(ep);
}

static int n5f_write(int fd, const char *json) {
  guint32 n = (guint32)strlen(json);
  unsigned char hdr[4] = { (unsigned char)(n >> 24), (unsigned char)(n >> 16),
                           (unsigned char)(n >> 8), (unsigned char)n };
  if (send(fd, hdr, 4, 0) != 4) return -1;
  return send(fd, json, n, 0) == (ssize_t)n ? 0 : -1;
}

static int read_all(int fd, void *buf, size_t n) {
  size_t got = 0;
  while (got < n) {
    ssize_t r = recv(fd, (char *)buf + got, n - got, 0);
    if (r <= 0) return -1;
    got += (size_t)r;
  }
  return 0;
}

static char *n5f_read(int fd) {
  unsigned char hdr[4];
  if (read_all(fd, hdr, 4) != 0) return NULL;
  guint32 n = ((guint32)hdr[0] << 24) | ((guint32)hdr[1] << 16) | ((guint32)hdr[2] << 8) | hdr[3];
  CHECK(n > 0 && n < (1u << 20));
  char *buf = g_malloc0(n + 1);
  if (read_all(fd, buf, n) != 0) { g_free(buf); return NULL; }
  return buf;
}

static int n5f_connect(const Nip5fSock *s) {
  int fd = -1;
  for (int i = 0; i < 100 && fd < 0; i++) { /* the daemon listens once exported */
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    g_strlcpy(a.sun_path, s->path, sizeof a.sun_path);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
      close(fd); fd = -1;
      g_usleep(50 * 1000);
    }
  }
  CHECK(fd >= 0);
  char *banner = n5f_read(fd);
  CHECK(banner && strstr(banner, "nostr-signer"));
  g_free(banner);
  CHECK(n5f_write(fd, "{\"client\":\"contract-test\"}") == 0);
  return fd;
}

/* One request on a worker thread (it may wait for the user). */
typedef struct { int fd; char *req; char *resp; } N5fCall;

static gpointer n5f_call_thread(gpointer data) {
  N5fCall *c = data;
  if (n5f_write(c->fd, c->req) == 0) c->resp = n5f_read(c->fd);
  return NULL;
}

static GThread *n5f_call_start(N5fCall *c, int fd, const char *req) {
  c->fd = fd; c->req = g_strdup(req); c->resp = NULL;
  return g_thread_new("n5f-call", n5f_call_thread, c);
}

static char *n5f_call_finish(N5fCall *c, GThread *t) {
  g_thread_join(t);
  g_free(c->req);
  CHECK(c->resp != NULL);
  return c->resp;
}

/* A socket request that must raise ApprovalRequested for @principal; answered
 * with @decision/@remember. Returns the response frame. */
static char *n5f_interactive(Ctx *ctx, int fd, const char *req, const char *want_kind,
                             const char *principal, gboolean decision, gboolean remember) {
  g_usleep(120 * 1000); /* one new prompt per 100 ms per connection */
  Watch w;
  watch_start(ctx, &w);
  N5fCall c;
  GThread *t = n5f_call_start(&c, fd, req);
  watch_wait_request(&w, 1);
  if (g_strcmp0(w.a.kind, want_kind) != 0) g_printerr("kind: want %s got %s\n", want_kind, w.a.kind);
  CHECK(g_strcmp0(w.a.kind, want_kind) == 0);
  if (g_strcmp0(w.a.app_id, principal) != 0) g_printerr("principal: want %s got %s\n", principal, w.a.app_id);
  CHECK(g_strcmp0(w.a.app_id, principal) == 0);
  CHECK(g_strcmp0(w.a.identity, ctx->npub) == 0);
  approve(ctx, w.a.req_id, decision, remember);
  char *resp = n5f_call_finish(&c, t);
  watch_stop(ctx, &w);
  return resp;
}

/* A socket request that must be answered without a prompt. */
static char *n5f_no_prompt(Ctx *ctx, int fd, const char *req) {
  Watch w;
  watch_start(ctx, &w);
  N5fCall c;
  GThread *t = n5f_call_start(&c, fd, req);
  char *resp = n5f_call_finish(&c, t);
  watch_drain();
  if (w.a.n_requests) g_printerr("unexpected ApprovalRequested (%s) for %s\n", w.a.kind, req);
  CHECK(w.a.n_requests == 0);
  watch_stop(ctx, &w);
  return resp;
}

/* The result string of a success frame (hex, base64 or plain words: no
 * escapes expected). */
static char *n5f_result_string(const char *resp) {
  if (!strstr(resp, "\"error\":null")) g_printerr("unexpected error frame: %s\n", resp);
  CHECK(strstr(resp, "\"error\":null") != NULL);
  const char *p = strstr(resp, "\"result\":\"");
  CHECK(p != NULL);
  p += strlen("\"result\":\"");
  const char *e = strchr(p, '"');
  CHECK(e != NULL);
  char *r = g_strndup(p, (gsize)(e - p));
  CHECK(strchr(r, '\\') == NULL);
  return r;
}

static void n5f_expect_code(const char *resp, int code) {
  char want[32];
  g_snprintf(want, sizeof want, "\"code\":%d", code);
  if (!strstr(resp, want)) g_printerr("want error %d, got %s\n", code, resp);
  CHECK(strstr(resp, want) != NULL);
}

/* ListGrants / RevokeGrant (nostrc-yjky): the approval UI sees the grant
 * the socket call just remembered, and revoking it brings the prompt back. */
static void test_list_and_revoke_grant(Ctx *ctx, int fd, const char *principal) {
  GError *err = NULL;
  GVariant *r = call(ctx->bus, "ListGrants", NULL, "(a(sssbt))", &err);
  if (!r) g_printerr("ListGrants: %s\n", err ? err->message : "?");
  CHECK(r != NULL);
  GVariantIter *it = NULL;
  g_variant_get(r, "(a(sssbt))", &it);
  const char *k, *p, *id;
  gboolean allow;
  guint64 until;
  gboolean found = FALSE;
  while (g_variant_iter_next(it, "(&s&s&sbt)", &k, &p, &id, &allow, &until))
    if (g_strcmp0(k, "get_public_key") == 0 && g_strcmp0(p, principal) == 0 &&
        g_strcmp0(id, ctx->npub) == 0 && allow && until == 0)
      found = TRUE;
  g_variant_iter_free(it);
  g_variant_unref(r);
  CHECK(found);

  r = call(ctx->bus, "RevokeGrant", g_variant_new("(sss)", "get_public_key", principal, ctx->npub), "(b)", &err);
  CHECK(r != NULL);
  gboolean removed = FALSE;
  g_variant_get(r, "(b)", &removed);
  g_variant_unref(r);
  CHECK(removed);
  char *key = g_strdup_printf("%s|%s", principal, ctx->npub);
  CHECK(!grants_has(ctx, "get_public_key", key, NULL));
  g_free(key);
  r = call(ctx->bus, "RevokeGrant", g_variant_new("(sss)", "get_public_key", principal, ctx->npub), "(b)", &err);
  CHECK(r != NULL);
  g_variant_get(r, "(b)", &removed);
  g_variant_unref(r);
  CHECK(!removed);
  r = call(ctx->bus, "RevokeGrant", g_variant_new("(sss)", "get_public_key", "", ctx->npub), "(b)", &err);
  CHECK(r == NULL); expect_remote_error(err, ERR_INVALID); g_clear_error(&err);

  /* Revoked: the next call prompts again (remember it for the checks after). */
  char *resp = n5f_interactive(ctx, fd, "{\"id\":\"1r\",\"method\":\"get_public_key\",\"params\":null}",
                               "get_public_key", principal, TRUE, TRUE);
  char *pk = n5f_result_string(resp);
  CHECK(g_strcmp0(pk, ctx->pk_hex) == 0);
  g_free(pk); g_free(resp);
}

static void test_nip5f_gating(Ctx *ctx, const Nip5fSock *sock) {
  /* The socket principal: always this process's executable/scope (the
   * kernel reports the peer PID on Linux and macOS alike). */
  char *principal = self_principal();
  if (ctx->attested) CHECK(g_strcmp0(principal, ctx->principal) == 0);
  char *peer_sk = nostr_key_generate_private();
  char *peer_pk = nostr_key_get_public(peer_sk);
  CHECK(peer_sk && peer_pk);
  int fd = n5f_connect(sock);

  /* get_public_key: prompt; remembered; then answered from the grant. */
  char *resp = n5f_interactive(ctx, fd, "{\"id\":\"1\",\"method\":\"get_public_key\",\"params\":null}",
                               "get_public_key", principal, TRUE, TRUE);
  char *pk = n5f_result_string(resp);
  CHECK(g_strcmp0(pk, ctx->pk_hex) == 0);
  g_free(pk); g_free(resp);
  {
    char *key = g_strdup_printf("%s|%s", principal, ctx->npub);
    CHECK(grants_has(ctx, "get_public_key", key, "allow"));
    g_free(key);
  }
  resp = n5f_no_prompt(ctx, fd, "{\"id\":\"2\",\"method\":\"list_public_keys\",\"params\":null}");
  CHECK(strstr(resp, ctx->pk_hex) != NULL);
  g_free(resp);
  test_list_and_revoke_grant(ctx, fd, principal);
  if (ctx->attested) {
    /* Same principal on the bus: the socket's grant answers D-Bus too. */
    GError *err = NULL;
    GVariant *r = no_prompt(ctx, "GetPublicKey", NULL, &err);
    CHECK(r != NULL);
    const char *npub = NULL;
    g_variant_get(r, "(&s)", &npub);
    CHECK(g_strcmp0(npub, ctx->npub) == 0);
    g_variant_unref(r);
  }

  /* nip44_decrypt: prompt; denied (not remembered) -> code 5, no grant. */
  {
    char *ct = incoming_nip44(ctx, peer_sk, "socket secret");
    char *req = g_strdup_printf("{\"id\":\"3\",\"method\":\"nip44_decrypt\",\"params\":"
                                "{\"peer_pub\":\"%s\",\"cipher_b64\":\"%s\"}}", peer_pk, ct);
    resp = n5f_interactive(ctx, fd, req, "nip44_decrypt", principal, FALSE, FALSE);
    n5f_expect_code(resp, 5);
    g_free(resp);
    char *key = g_strdup_printf("%s|%s", principal, ctx->npub);
    CHECK(!grants_has(ctx, "nip44_decrypt", key, NULL));
    g_free(key);
    /* ... and approved once: the plaintext comes back. */
    resp = n5f_interactive(ctx, fd, req, "nip44_decrypt", principal, TRUE, FALSE);
    char *pt = n5f_result_string(resp);
    CHECK(g_strcmp0(pt, "socket secret") == 0);
    g_free(pt); g_free(resp); g_free(req); g_free(ct);
  }

  /* Only v2 can change authority after migration. Keep the remembered
   * public-key grant while adding an encryption allow and event deny. */
  {
    g_autofree gchar *dir = g_path_get_dirname(ctx->grants_path);
    g_autofree gchar *config = g_path_get_dirname(dir);
    g_autoptr(SignerPermissions) permissions = signer_permissions_new(config);
    CHECK(signer_permissions_remember(permissions, principal, ctx->npub,
                                     "nip44_encrypt", -1, TRUE, 0, NULL));
    CHECK(signer_permissions_remember(permissions, principal, "*",
                                     "event", -1, FALSE, 0, NULL));
    char *req = g_strdup_printf("{\"id\":\"4\",\"method\":\"nip44_encrypt\",\"params\":"
                                "{\"peer_pub\":\"%s\",\"plaintext\":\"a \\\"quoted\\\" line\\n\"}}", peer_pk);
    resp = n5f_no_prompt(ctx, fd, req);
    char *payload = n5f_result_string(resp);
    uint8_t psk[32], mpk[32];
    CHECK(nostr_hex2bin(psk, peer_sk, 32));
    CHECK(nostr_hex2bin(mpk, ctx->pk_hex, 32));
    uint8_t *pt = NULL;
    size_t ptlen = 0;
    CHECK(nostr_nip44_decrypt_v2(psk, mpk, payload, &pt, &ptlen) == 0 && pt);
    CHECK(ptlen == strlen("a \"quoted\" line\n") && memcmp(pt, "a \"quoted\" line\n", ptlen) == 0);
    free(pt); g_free(payload); g_free(resp); g_free(req);

    /* sign_event: denied by the grants file, even though the request claims
     * an app_id the legacy signer-acl.ini allows. */
    resp = n5f_no_prompt(ctx, fd, "{\"id\":\"5\",\"method\":\"sign_event\",\"params\":{\"app_id\":"
                                  "\"contract-legacy\",\"event\":{\"kind\":1,\"content\":\"x\","
                                  "\"tags\":[],\"created_at\":0}}}");
    n5f_expect_code(resp, 5);
    g_free(resp);
  }
  close(fd);

  /* A client that hangs up while its request waits: the request is dropped. */
  {
    fd = n5f_connect(sock);
    g_usleep(120 * 1000);
    Watch w;
    watch_start(ctx, &w);
    CHECK(n5f_write(fd, "{\"id\":\"6\",\"method\":\"nip44_decrypt\",\"params\":{\"peer_pub\":"
                        "\"0000000000000000000000000000000000000000000000000000000000000001\","
                        "\"cipher_b64\":\"AA==\"}}") == 0);
    watch_wait_request(&w, 1);
    char *rid = g_strdup(w.a.req_id);
    close(fd);
    gboolean gone = FALSE;
    for (int i = 0; i < 40 && !gone; i++) {
      g_usleep(100 * 1000);
      GError *err = NULL;
      GVariant *info = call(ctx->bus, "GetApprovalInfo", g_variant_new("(s)", rid), "(a{sv})", &err);
      if (info) g_variant_unref(info);
      else { expect_remote_error(err, ERR_NOT_FND); gone = TRUE; }
      g_clear_error(&err);
    }
    CHECK(gone);
    g_free(rid);
    watch_stop(ctx, &w);
  }

  free(peer_sk); free(peer_pk);
  g_free(principal);
}

static void test_selector_not_key_material(Ctx *ctx) {
  const char *tmpl = "{\"kind\":1,\"created_at\":0,\"tags\":[],\"content\":\"selector\"}";
  GError *err = NULL;
  /* The daemon key's hex pubkey and npub select the daemon key. */
  const char *mine[] = { ctx->pk_hex, ctx->npub };
  for (size_t i = 0; i < G_N_ELEMENTS(mine); i++) {
    GVariant *r = call(ctx->bus, "SignEvent", g_variant_new("(sss)", tmpl, mine[i], "contract-test"), "(s)", &err);
    if (!r) { g_printerr("SignEvent(own pubkey selector #%zu): %s\n", i, err ? err->message : "?"); exit(1); }
    const char *js = NULL;
    g_variant_get(r, "(&s)", &js);
    assert_signed_event(js, ctx->pk_hex, 1, 0);
    g_variant_unref(r);
  }
  /* Another key's pubkey, another key's secret, and even the daemon's own
   * secret as hex: none names a known identity, none is used as a key. */
  char *osk = nostr_key_generate_private();
  char *opk = nostr_key_get_public(osk);
  CHECK(osk && opk);
  const char *not_known[] = { opk, osk, ctx->sk_hex };
  for (size_t i = 0; i < G_N_ELEMENTS(not_known); i++) {
    GVariant *r = call(ctx->bus, "SignEvent", g_variant_new("(sss)", tmpl, not_known[i], "contract-test"), "(s)", &err);
    if (r) {
      const char *js = NULL; g_variant_get(r, "(&s)", &js);
      g_printerr("SignEvent with unknown hex selector #%zu signed: %s\n", i, js);
      exit(1);
    }
    expect_remote_error(err, "org.nostr.Signer.Error.NoKeyConfigured");
    g_clear_error(&err);
  }
  /* An unknown npub: not found (the lookup's fallbacks must not sign with
   * some other key). An nsec: refused as input. */
  uint8_t b[32];
  char *onpub = NULL, *onsec = NULL;
  CHECK(nostr_hex2bin(b, opk, 32) && nostr_nip19_encode_npub(b, &onpub) == 0);
  CHECK(nostr_hex2bin(b, osk, 32) && nostr_nip19_encode_nsec(b, &onsec) == 0);
  GVariant *r = call(ctx->bus, "SignEvent", g_variant_new("(sss)", tmpl, onpub, "contract-test"), "(s)", &err);
  CHECK(r == NULL); expect_remote_error(err, "org.nostr.Signer.Error.NoKeyConfigured"); g_clear_error(&err);
  r = call(ctx->bus, "SignEvent", g_variant_new("(sss)", tmpl, onsec, "contract-test"), "(s)", &err);
  CHECK(r == NULL); expect_remote_error(err, ERR_INVALID); g_clear_error(&err);
  /* Same rule for the other identity-taking methods. */
  r = call(ctx->bus, "NIP44Encrypt", g_variant_new("(sss)", "hi", opk, ctx->pk_hex), "(s)", &err);
  if (!r) { g_printerr("NIP44Encrypt(own hex pubkey selector): %s\n", err ? err->message : "?"); exit(1); }
  g_variant_unref(r);
  /* NIP-44 replies carry no pubkey, so the caller relies on this binding:
   * an unknown npub is refused, never served by the active key. */
  r = call(ctx->bus, "NIP44Encrypt", g_variant_new("(sss)", "hi", opk, onpub), "(s)", &err);
  CHECK(r == NULL); expect_remote_error(err, "org.nostr.Signer.Error.NoKeyConfigured"); g_clear_error(&err);
  r = call(ctx->bus, "NIP44Decrypt", g_variant_new("(sss)", "AgAA", opk, onpub), "(s)", &err);
  CHECK(r == NULL); expect_remote_error(err, "org.nostr.Signer.Error.NoKeyConfigured"); g_clear_error(&err);
  r = call(ctx->bus, "NIP44Decrypt", g_variant_new("(sss)", "AgAA", opk, ctx->pk_hex), "(s)", &err);
  CHECK(r == NULL); expect_remote_error(err, "org.nostr.Signer.Error.DecryptFailed"); g_clear_error(&err);
  r = call(ctx->bus, "NIP44DecryptB64", g_variant_new("(sss)", "AgAA", opk, ctx->pk_hex), "(s)", &err);
  CHECK(r == NULL); expect_remote_error(err, "org.nostr.Signer.Error.DecryptFailed"); g_clear_error(&err);
  free(onpub); free(onsec); free(osk); free(opk);
}

/* The environment key is an identity the signer holds (nostrc-sic82): its
 * hex and npub select it (test_selector_not_key_material), so ListIdentities
 * lists it, here with no key store on the bus. Skipped on a Keychain build,
 * whose store is the developer's login keychain. */
static void test_list_identities_env_key(Ctx *ctx) {
#if defined(__APPLE__) && !defined(NIP55L_TEST_HAVE_LIBSECRET)
  (void)ctx;
  g_printerr("SKIP: ListIdentities with an environment key: the Keychain is the login keychain\n");
#else
  GError *err = NULL;
  gchar **ids = list_identities(ctx, &err);
  if (!ids) { g_printerr("ListIdentities (environment key): %s\n", err ? err->message : "?"); exit(1); }
  CHECK(g_strv_length(ids) == 1);
  CHECK(g_strcmp0(ids[0], ctx->npub) == 0);
  g_strfreev(ids);
#endif
}

static void test_get_relays_paths(Ctx *ctx, gboolean expect_ok) {
  GError *err = NULL;
  GVariant *ret = call(ctx->bus, "GetRelays", NULL, "(s)", &err);
  if (expect_ok) {
    CHECK(ret != NULL);
    const char *json = NULL;
    g_variant_get(ret, "(&s)", &json);
    /* Order-preserving read of the file we wrote. */
    CHECK(g_strcmp0(json, "[\"wss://relay.example\",\"wss://nos.lol\"]") == 0);
    g_variant_unref(ret);
  } else {
    CHECK(ret == NULL && err != NULL);
    gchar *remote = g_dbus_error_get_remote_error(err);
    CHECK(g_strcmp0(remote, ERR_NOT_FND) == 0);
    g_free(remote);
    g_clear_error(&err);
  }
}

static void test_store_key_denied_without_flag(Ctx *ctx) {
  /* This runs on a fixture built without allow_mutations and without this
   * process as the approval UI: the daemon must refuse StoreKey with
   * PermissionDenied, regardless of the key material shape. */
  GError *err = NULL;
  GVariant *ret = call(ctx->bus, "StoreKey",
                       g_variant_new("(ss)", ctx->sk_hex, ""),
                       "(bs)", &err);
  CHECK(ret == NULL && err != NULL);
  gchar *remote = g_dbus_error_get_remote_error(err);
  CHECK(g_strcmp0(remote, ERR_PERM) == 0);
  g_free(remote);
  g_clear_error(&err);
}

/* CreateProfile must be denied to a caller that is not the approval UI. */
static void test_create_profile_denied_without_flag(Ctx *ctx) {
  GError *err = NULL;
  GVariant *ret = call(ctx->bus, "CreateProfile",
                       g_variant_new("(ssssb)", "test", "", "", "", FALSE),
                       "(bs)", &err);
  CHECK(ret == NULL && err != NULL);
  expect_remote_error(err, ERR_PERM);
  g_clear_error(&err);
}

/* Retired generation path is refused even with mutation authority and
 * reserved arguments supplied. This never touches a developer keychain. */
static gboolean try_create_profile_and_list(Ctx *ctx) {
  GError *err = NULL;
  GVariant *ret = call(ctx->bus, "CreateProfile",
      g_variant_new("(ssssb)", "test-profile", "ignored-password", "hint", "label", TRUE), "(bs)", &err);
  CHECK(ret == NULL && err != NULL);
  expect_remote_error(err, "org.nostr.Signer.Error.NotSupported"); g_clear_error(&err);
  return TRUE;
}

/* StoreKey → GetPublicKey → ClearKey when libsecret is functional. Returns
 * TRUE if the whole chain ran; FALSE if libsecret was unavailable so the
 * outer test could log-and-skip rather than fail. */
static gboolean try_store_and_clear_key(Ctx *ctx) {
#ifdef __APPLE__
  /* The Keychain backend writes the user's real login keychain; a test
   * must never do that. */
  (void)ctx;
  g_printerr("SKIP: StoreKey/ClearKey round-trip: the macOS Keychain is the login keychain\n");
  return FALSE;
#endif
  /* A separate key so we can tell whether the round-trip changed the
   * daemon's derived npub. */
  char *fresh_sk = nostr_key_generate_private();
  CHECK(fresh_sk != NULL);
  char *fresh_pk = nostr_key_get_public(fresh_sk);
  CHECK(fresh_pk != NULL);
  uint8_t pk[32]; CHECK(nostr_hex2bin(pk, fresh_pk, 32));
  char *fresh_npub = NULL;
  CHECK(nostr_nip19_encode_npub(pk, &fresh_npub) == 0 && fresh_npub);
  /* Remembered permissions are exact per identity (G03): provision the
   * fixture's "*" grants for this runtime identity as for every seeded one.
   * The daemon re-reads permissions per evaluation; no restart is needed. */
  seed_fixture_permissions(ctx, ctx->permission_fixture, fresh_npub);

  GError *err = NULL;
  GVariant *ret = call(ctx->bus, "StoreKey",
                       g_variant_new("(ss)", fresh_sk, ""),
                       "(bs)", &err);
  if (!ret) {
    /* SecretServiceUnavailable / any BACKEND flavour = libsecret missing
     * on this host. Not a test failure: we exercised the permission
     * boundary in test_store_key_denied_without_flag already. */
    gchar *remote = err ? g_dbus_error_get_remote_error(err) : NULL;
    g_printerr("SKIP: StoreKey backend unavailable: %s\n",
               remote ? remote : (err ? err->message : "?"));
    g_free(remote); g_clear_error(&err);
    free(fresh_sk); free(fresh_pk); free(fresh_npub);
    return FALSE;
  }
  gboolean ok = FALSE; const char *out_npub = NULL;
  g_variant_get(ret, "(b&s)", &ok, &out_npub);
  CHECK(ok);
  /* The daemon derives npub from the stored key, not from the env-var key. */
  CHECK(g_strcmp0(out_npub, fresh_npub) == 0);
  g_variant_unref(ret);

  /* nostrc-7g9d regression: GetPublicKey immediately after StoreKey must
   * return the just-stored key's npub, not fall back to the env-var
   * identity or fail with NoKeyConfigured. Papa's smoke against the lab
   * caught the pre-fix bug where a libsecret search race returned
   * NOT_FOUND for a key libsecret had already accepted. The in-process
   * cache added in nostr_nip55l_store_key() closes that race. */
  {
    GVariant *gpk_ret = call(ctx->bus, "GetPublicKey", NULL, "(s)", &err);
    if (!gpk_ret) {
      g_printerr("GetPublicKey after StoreKey: %s\n", err ? err->message : "?");
      exit(1);
    }
    const char *live_npub = NULL;
    g_variant_get(gpk_ret, "(&s)", &live_npub);
    CHECK(g_strcmp0(live_npub, fresh_npub) == 0);
    g_variant_unref(gpk_ret);
  }

  g_usleep(600 * 1000);
  ret = call(ctx->bus, "ClearKey", g_variant_new("(s)", fresh_npub), "(b)", &err);
  CHECK(ret == NULL && err != NULL);
  expect_remote_error(err, "org.nostr.Signer.Error.ConfirmationRequired"); g_clear_error(&err);
#ifdef NIP55L_TEST_HAVE_LIBSECRET
  /* Test-only cleanup addresses the disposable Secret Service directly;
   * production deletion is covered through authenticated Control1. */
  SecretService *service = secret_service_get_sync(SECRET_SERVICE_NONE, NULL, &err);
  CHECK(service != NULL && err == NULL);
  GHashTable *attrs = g_hash_table_new(g_str_hash, g_str_equal); g_hash_table_insert(attrs, "npub", fresh_npub);
  secret_service_clear_sync(service, &gnostr_secret_schema, attrs, NULL, &err);
  CHECK(err == NULL); g_hash_table_unref(attrs); g_object_unref(service);
#endif
  secure_wipe(fresh_sk, strlen(fresh_sk)); free(fresh_sk); free(fresh_pk); free(fresh_npub);
  return TRUE;
}

/* ---------------------------------------------------------------------------
 * Phase 3: real Secret Service (nostrc-bml6)
 * ------------------------------------------------------------------------- */

#ifdef NIP55L_TEST_HAVE_LIBSECRET

typedef struct { char *sk_hex, *pk_hex, *npub, *nsec; } TestKey;

static void test_key_new(TestKey *k) {
  k->sk_hex = nostr_key_generate_private();
  CHECK(k->sk_hex != NULL);
  k->pk_hex = nostr_key_get_public(k->sk_hex);
  CHECK(k->pk_hex != NULL);
  uint8_t b[32];
  CHECK(nostr_hex2bin(b, k->pk_hex, 32));
  CHECK(nostr_nip19_encode_npub(b, &k->npub) == 0 && k->npub);
  CHECK(nostr_hex2bin(b, k->sk_hex, 32));
  CHECK(nostr_nip19_encode_nsec(b, &k->nsec) == 0 && k->nsec);
}

static void test_key_free(TestKey *k) {
  free(k->sk_hex); free(k->pk_hex); free(k->npub); free(k->nsec);
}

typedef struct {
  TestKey legacy_signer;   /* org.gnostr.Signer/key, hex secret */
  TestKey legacy_helper;   /* org.gnostr.Key, nsec secret */
  TestKey legacy_hardware; /* org.gnostr.Key origin=hardware: must stay */
  TestKey pre_bml6;        /* old daemon attribute set under the same schema */
  TestKey client;          /* org.gnostr.NostrKey (gnostr client), nsec secret */
  TestKey client_dup;      /* org.gnostr.NostrKey whose key the signer already holds */
  TestKey client_foreign;  /* org.gnostr.NostrKey written by another application */
  TestKey client_hw;       /* org.gnostr.NostrKey whose npub has a hardware enrollment */
} Phase3;

/* Items of schema, optionally filtered by one attribute, secrets loaded. */
static GList *search_items(const SecretSchema *schema, const char *attr, const char *value) {
  GError *err = NULL;
  SecretService *svc = secret_service_get_sync(SECRET_SERVICE_NONE, NULL, &err);
  if (!svc) { g_printerr("secret service: %s\n", err ? err->message : "?"); exit(1); }
  GHashTable *a = g_hash_table_new(g_str_hash, g_str_equal);
  if (attr) g_hash_table_insert(a, (gpointer)attr, (gpointer)value);
  GList *items = secret_service_search_sync(svc, schema, a,
      SECRET_SEARCH_ALL | SECRET_SEARCH_UNLOCK | SECRET_SEARCH_LOAD_SECRETS, NULL, &err);
  g_hash_table_unref(a);
  if (err) { g_printerr("search: %s\n", err->message); exit(1); }
  g_object_unref(svc);
  return items;
}

static guint count_items(const SecretSchema *schema, const char *attr, const char *value) {
  GList *items = search_items(schema, attr, value);
  guint n = g_list_length(items);
  g_list_free_full(items, g_object_unref);
  return n;
}

static void seed(const SecretSchema *schema, const char *label, const char *secret, ...) {
  va_list ap;
  va_start(ap, secret);
  GHashTable *attrs = g_hash_table_new(g_str_hash, g_str_equal);
  const char *k;
  while ((k = va_arg(ap, const char *)) != NULL)
    g_hash_table_insert(attrs, (gpointer)k, (gpointer)va_arg(ap, const char *));
  va_end(ap);
  GError *err = NULL;
  SecretService *service = secret_service_get_sync(SECRET_SERVICE_NONE, NULL, &err);
  SecretValue *value = secret_value_new(secret, -1, "text/plain");
  gboolean stored = service && secret_service_store_sync(service, schema, attrs,
      SECRET_COLLECTION_DEFAULT, label, value, NULL, &err);
  secret_value_unref(value);
  if (service) g_object_unref(service);
  g_hash_table_unref(attrs);
  if (!stored) {
    g_printerr("seed %s: %s\n", schema->name, err ? err->message : "?");
    exit(1);
  }
}

/* Start gnome-keyring-daemon on the private bus (login keyring unlocked
 * from stdin, so no prompter is ever needed) and seed legacy items. */
static void phase3_pre_daemon(Ctx *ctx, gpointer data) {
  Phase3 *p = data;
  const gchar *identities[] = {p->legacy_signer.npub, p->legacy_helper.npub,
    p->pre_bml6.npub, p->client.npub, p->client_dup.npub, p->client_foreign.npub, p->client_hw.npub};
  for (guint i = 0; i < G_N_ELEMENTS(identities); i++)
    seed_fixture_permissions(ctx, ctx->permission_fixture, identities[i]);
  gchar *gk = g_find_program_in_path("gnome-keyring-daemon");
  CHECK(gk != NULL);
  GError *err = NULL;
  ctx->keyring = g_subprocess_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
                                  G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                  G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                                  &err, gk, "--foreground", "--unlock",
                                  "--components=secrets", NULL);
  g_free(gk);
  if (!ctx->keyring) { g_printerr("spawn keyring: %s\n", err ? err->message : "?"); exit(1); }
  GOutputStream *in = g_subprocess_get_stdin_pipe(ctx->keyring);
  CHECK(g_output_stream_write_all(in, "contract-test", 13, NULL, NULL, &err));
  CHECK(g_output_stream_close(in, NULL, &err));
  GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
  CHECK(bus != NULL);
  wait_for_named(bus, "org.freedesktop.secrets", 20);
  g_object_unref(bus);

  seed(&gnostr_secret_legacy_signer_key_schema, "Nostr Key: Legacy Main",
       p->legacy_signer.sk_hex,
       "application", "grotto", "label", "Legacy Main",
       "npub", p->legacy_signer.npub, "key_type", "nostr",
       "created_at", "2025-01-01T00:00:00Z", NULL);
  seed(&gnostr_secret_legacy_helper_schema, "Nostr key", p->legacy_helper.nsec,
       "type", "nostr-key", "npub", p->legacy_helper.npub, "uid", "bob",
       "curve", "secp256k1", "origin", "software", NULL);
  seed(&gnostr_secret_legacy_helper_schema, "Nostr key", "pkcs11:token=yubikey;id=9c",
       "type", "nostr-key", "npub", p->legacy_hardware.npub, "uid", "token",
       "curve", "secp256k1", "origin", "hardware", "hardware_slot", "9c", NULL);
  /* What StoreKey wrote before the schema gained curve/origin. */
  gchar uid_buf[32];
  g_snprintf(uid_buf, sizeof uid_buf, "%u", (unsigned)getuid());
  seed(&gnostr_secret_schema, "Gnostr Identity Key", p->pre_bml6.sk_hex,
       "key_id", p->pre_bml6.npub, "npub", p->pre_bml6.npub,
       "owner_uid", uid_buf, "hardware", "false", NULL);

  /* A keyring whose bml6 (v1) pass already completed. */
  seed(&gnostr_secret_migration_schema, "Nostr signer migration marker (not a key)",
       "legacy-keys-v1", "name", "legacy-keys-v1", NULL);
  /* What apps/gnostr/src/util/keystore_libsecret.c wrote before e5nz. */
  gchar *client_label = g_strdup_printf("GNostr: %s", p->client.npub);
  seed(&gnostr_secret_legacy_client_schema, client_label, p->client.nsec,
       "npub", p->client.npub, "application", "org.gnostr.Client", NULL);
  g_free(client_label);
  seed(&gnostr_secret_legacy_client_schema, "GNostr: dup", p->client_dup.nsec,
       "npub", p->client_dup.npub, "application", "org.gnostr.Client", NULL);
  seed(&gnostr_secret_legacy_client_schema, "Other: foreign", p->client_foreign.nsec,
       "npub", p->client_foreign.npub, "application", "org.example.Other", NULL);
  /* The same key as client_dup, already in the signer under the user's own
   * label with key_id = npub (the {key_id, npub} a naive re-store would
   * collide with and replace). */
  const GnostrSecretIdentity dup = {
    .npub = p->client_dup.npub, .label = "Alice", .owner_uid = uid_buf,
  };
  GError *err2 = NULL;
  if (!gnostr_secret_store_save(&dup, p->client_dup.sk_hex, &err2)) {
    g_printerr("seed dup: %s\n", err2 ? err2->message : "?");
    exit(1);
  }
  /* A hardware enrollment of client_hw's key (key_id = npub, a token
   * reference as secret) plus the client's software copy: importing the
   * software copy must not prune the hardware item. */
  const GnostrSecretIdentity hw = {
    .npub = p->client_hw.npub, .label = "token", .origin = "hardware",
    .hardware_slot = "9c", .owner_uid = uid_buf,
  };
  if (!gnostr_secret_store_save(&hw, "pkcs11:token=yubikey;id=9c", &err2)) {
    g_printerr("seed hw: %s\n", err2 ? err2->message : "?");
    exit(1);
  }
  seed(&gnostr_secret_legacy_client_schema, "GNostr: hw", p->client_hw.nsec,
       "npub", p->client_hw.npub, "application", "org.gnostr.Client", NULL);
}

static const char *attr(GHashTable *a, const char *k) {
  const char *v = g_hash_table_lookup(a, k);
  return v ? v : "";
}

/* The single unified item for npub, checked against the expectations. */
static void check_unified(const TestKey *k, const char *want_label_attr,
                          const char *want_key_id) {
  GList *items = search_items(&gnostr_secret_schema, "npub", k->npub);
  CHECK(g_list_length(items) == 1);
  SecretItem *it = items->data;
  GHashTable *a = secret_item_get_attributes(it);
  gchar uid_buf[32];
  g_snprintf(uid_buf, sizeof uid_buf, "%u", (unsigned)getuid());
  CHECK(g_strcmp0(attr(a, "key_id"), want_key_id) == 0);
  CHECK(g_strcmp0(attr(a, "curve"), "secp256k1") == 0);
  CHECK(g_strcmp0(attr(a, "origin"), "software") == 0);
  CHECK(g_strcmp0(attr(a, "hardware"), "false") == 0);
  CHECK(g_strcmp0(attr(a, "owner_uid"), uid_buf) == 0);
  CHECK(g_strcmp0(attr(a, "label"), want_label_attr) == 0);
  g_hash_table_unref(a);
  gchar *label = secret_item_get_label(it);
  gchar *want = gnostr_secret_store_build_label(want_label_attr, k->npub);
  CHECK(g_strcmp0(label, want) == 0);
  g_free(label); g_free(want);
  SecretValue *sv = secret_item_get_secret(it);
  CHECK(sv != NULL && g_strcmp0(secret_value_get_text(sv), k->sk_hex) == 0);
  secret_value_unref(sv);
  g_list_free_full(items, g_object_unref);
}

static void run_phase3(void) {
  gchar *gk = g_find_program_in_path("gnome-keyring-daemon");
  if (!gk) {
    g_print("SKIP phase 3: gnome-keyring-daemon not installed\n");
    return;
  }
  g_free(gk);

  Phase3 p;
  test_key_new(&p.legacy_signer);
  test_key_new(&p.legacy_helper);
  test_key_new(&p.legacy_hardware);
  test_key_new(&p.pre_bml6);
  test_key_new(&p.client);
  test_key_new(&p.client_dup);
  test_key_new(&p.client_foreign);
  test_key_new(&p.client_hw);
  /* Selectors resolve to different keys here, so grant any identity. */
  Ctx ctx;
  ctx_setup_full(&ctx, /*allow_mutations=*/TRUE, /*write_relays=*/FALSE,
                 "[event]\n@P|*=allow\n[get_public_key]\n@P|*=allow\n", &TRUST_UI,
                 phase3_pre_daemon, &p);

  /* The daemon migrates off the main loop; the marker is its last write.
   * The pre-seeded v1 marker must not have short-circuited this pass. */
  gboolean done = FALSE;
  for (int i = 0; i < 150 && !done; i++) {
    done = count_items(&gnostr_secret_migration_schema, "name",
                       GNOSTR_SECRET_MIGRATION_MARKER) == 1;
    if (!done) g_usleep(100 * 1000);
  }
  CHECK(done);

  /* Legacy software keys: moved, originals gone. */
  CHECK(count_items(&gnostr_secret_legacy_signer_key_schema, NULL, NULL) == 0);
  CHECK(count_items(&gnostr_secret_legacy_helper_schema, "npub", p.legacy_helper.npub) == 0);
  check_unified(&p.legacy_signer, "Legacy Main", "Legacy Main");
  check_unified(&p.legacy_helper, "bob", "bob");   /* nsec normalized to hex */
  /* Hardware reference: left in place, not copied. */
  CHECK(count_items(&gnostr_secret_legacy_helper_schema, "npub", p.legacy_hardware.npub) == 1);
  CHECK(count_items(&gnostr_secret_schema, "npub", p.legacy_hardware.npub) == 0);

  /* gnostr client keystore (nostrc-e5nz): imported under the fixed label
   * with key_id = npub, nsec normalized to hex, client copy deleted. */
  CHECK(count_items(&gnostr_secret_legacy_client_schema, "npub", p.client.npub) == 0);
  check_unified(&p.client, "gnostr import", p.client.npub);
  /* Already in the signer: client copy deleted, the signer's item (and the
   * user's label) untouched rather than replaced by the import label. */
  CHECK(count_items(&gnostr_secret_legacy_client_schema, "npub", p.client_dup.npub) == 0);
  check_unified(&p.client_dup, "Alice", p.client_dup.npub);
  /* Another application's item under the schema name: not ours, left. */
  CHECK(count_items(&gnostr_secret_legacy_client_schema, "npub", p.client_foreign.npub) == 1);
  CHECK(count_items(&gnostr_secret_schema, "npub", p.client_foreign.npub) == 0);
  /* Hardware enrollment present: the software copy is imported next to
   * it and the hardware item survives the save's duplicate pruning. */
  CHECK(count_items(&gnostr_secret_legacy_client_schema, "npub", p.client_hw.npub) == 0);
  CHECK(count_items(&gnostr_secret_schema, "npub", p.client_hw.npub) == 2);
  {
    GList *items = search_items(&gnostr_secret_schema, "npub", p.client_hw.npub);
    gboolean saw_hw = FALSE, saw_sw = FALSE;
    for (GList *l = items; l; l = l->next) {
      GHashTable *a = secret_item_get_attributes(l->data);
      SecretValue *sv = secret_item_get_secret(l->data);
      if (g_strcmp0(attr(a, "origin"), "hardware") == 0)
        saw_hw = g_strcmp0(secret_value_get_text(sv), "pkcs11:token=yubikey;id=9c") == 0;
      else
        saw_sw = g_strcmp0(attr(a, "label"), "gnostr import") == 0 &&
                 g_strcmp0(secret_value_get_text(sv), p.client_hw.sk_hex) == 0;
      secret_value_unref(sv);
      g_hash_table_unref(a);
    }
    g_list_free_full(items, g_object_unref);
    CHECK(saw_hw && saw_sw);
  }

  /* The daemon signs with a migrated key selected by npub (key_id is the
   * legacy label, so this exercises the npub fallback lookup), by the
   * legacy label as selector, and with the imported client key by npub. */
  for (int sel = 0; sel < 3; sel++) {
    const char *selector = sel == 0 ? p.legacy_signer.npub
                         : sel == 1 ? "Legacy Main" : p.client.npub;
    const char *want_pk = sel == 2 ? p.client.pk_hex : p.legacy_signer.pk_hex;
    int64_t now = (int64_t)time(NULL);
    gchar *tmpl = g_strdup_printf(
        "{\"kind\":1,\"created_at\":%lld,\"tags\":[],\"content\":\"migrated\"}",
        (long long)now);
    GError *err = NULL;
    GVariant *ret = call(ctx.bus, "SignEvent",
                         g_variant_new("(sss)", tmpl, selector, "contract-test"),
                         "(s)", &err);
    if (!ret) { g_printerr("SignEvent(migrated): %s\n", err ? err->message : "?"); exit(1); }
    const char *signed_json = NULL;
    g_variant_get(ret, "(&s)", &signed_json);
    assert_signed_event(signed_json, want_pk, 1, now);
    g_variant_unref(ret);
    g_free(tmpl);
  }

  /* StoreKey writes the unified attribute set and replaces the pre-bml6
   * item for the same identity instead of duplicating it. */
  {
    GError *err = NULL;
    GVariant *ret = call(ctx.bus, "StoreKey",
                         g_variant_new("(ss)", p.pre_bml6.sk_hex, ""), "(bs)", &err);
    if (!ret) { g_printerr("StoreKey(pre-bml6): %s\n", err ? err->message : "?"); exit(1); }
    g_variant_unref(ret);
    check_unified(&p.pre_bml6, "", p.pre_bml6.npub);
  }

  /* StoreKey → GetPublicKey → ClearKey against the real keyring. Key
   * mutations are rate-limited to one per 500 ms per sender. */
  g_usleep(600 * 1000);
  CHECK(try_store_and_clear_key(&ctx));

  /* A restarted daemon finds the stored key in the keyring (nostrc-wic1):
   * without the environment key and without the in-memory copy StoreKey
   * keeps, the active identity is read from the keyring. Its searches did
   * not load secrets, so this answered NoKeyConfigured after every
   * restart (logout, upgrade). */
  {
    g_usleep(600 * 1000);
    TestKey kept;
    test_key_new(&kept);
    seed_fixture_permissions(&ctx, ctx.permission_fixture, kept.npub);
    GError *err = NULL;
    GVariant *ret = call(ctx.bus, "StoreKey", g_variant_new("(ss)", kept.sk_hex, ""), "(bs)", &err);
    if (!ret) { g_printerr("StoreKey(kept): %s\n", err ? err->message : "?"); exit(1); }
    g_variant_unref(ret);
    g_subprocess_force_exit(ctx.daemon);
    (void)g_subprocess_wait(ctx.daemon, NULL, NULL);
    g_clear_object(&ctx.daemon);
    g_autofree gchar *env_key = g_strdup(g_getenv("NOSTR_SIGNER_SECKEY_HEX"));
    g_unsetenv("NOSTR_SIGNER_SECKEY_HEX");
    ctx.daemon = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                  (g_getenv("NIP55L_TEST_DAEMON_LOG") ? 0 : G_SUBPROCESS_FLAGS_STDERR_SILENCE),
                                  &err, NIP55L_DAEMON_PATH, NULL);
    if (env_key) g_setenv("NOSTR_SIGNER_SECKEY_HEX", env_key, TRUE);
    CHECK(ctx.daemon != NULL);
    wait_for_name(ctx.bus, 20);
    GVariant *pk = call(ctx.bus, "GetPublicKey", NULL, "(s)", &err);
    if (!pk) g_printerr("GetPublicKey after restart: %s\n", err ? err->message : "?");
    CHECK(pk != NULL);
    const char *npub = NULL;
    g_variant_get(pk, "(&s)", &npub);
    CHECK(g_str_has_prefix(npub, "npub1"));
    g_variant_unref(pk);
    test_key_free(&kept);
  }

  /* Marker: a later pass is a no-op, even with a new legacy item present. */
  {
    TestKey late;
    test_key_new(&late);
    seed(&gnostr_secret_legacy_signer_key_schema, "Nostr Key: Late", late.sk_hex,
         "application", "grotto", "label", "Late", "npub", late.npub,
         "key_type", "nostr", NULL);
    nostr_nip55l_keyring_migration r;
    CHECK(nostr_nip55l_migrate_legacy_keys(&r) == 0);
    CHECK(r.already_done == 1 && r.found == 0 && r.migrated == 0);
    CHECK(count_items(&gnostr_secret_legacy_signer_key_schema, "npub", late.npub) == 1);
    test_key_free(&late);
  }

  ctx_teardown(&ctx);
  test_key_free(&p.legacy_signer);
  test_key_free(&p.legacy_helper);
  test_key_free(&p.legacy_hardware);
  test_key_free(&p.pre_bml6);
  test_key_free(&p.client);
  test_key_free(&p.client_dup);
  test_key_free(&p.client_foreign);
  test_key_free(&p.client_hw);
  g_print("PASS phase 3 (real keyring: legacy migration incl. gnostr client keystore "
          "past a v1 marker, unified StoreKey, marker)\n");
}

/* ---------------------------------------------------------------------------
 * Identity store phase: ListIdentities and selectors against the key store
 * (nostrc-sic82, nostrc-sjyl3, nostrc-poc10)
 *
 * `--fake-secret-service MODE SK_HEX...` runs this executable as a minimal
 * org.freedesktop.secrets on the test bus, holding each key as an
 * org.gnostr.Signer/identity item of this user, as StoreKey writes it. It
 * implements only what the daemon calls. MODE "plain" refuses the
 * dh-ietf1024-sha256-aes128-cbc-pkcs7 session algorithm with NotSupported
 * and accepts "plain" (a plain-only provider, which crashed libsecret
 * 0.21.8 inside the daemon); MODE "none" refuses every session but can be
 * searched; MODE "fail" answers every Service method with an error (a store
 * that is up but cannot be read).
 * ------------------------------------------------------------------------- */

#define FSS_NAME       "org.freedesktop.secrets"
#define FSS_PATH       "/org/freedesktop/secrets"
#define FSS_COLLECTION FSS_PATH "/collection/fake"
#define ERR_INTERNAL   "org.nostr.Signer.Error.Internal"
#define ERR_NO_KEY     "org.nostr.Signer.Error.NoKeyConfigured"

static const char fss_xml[] =
  "<node>"
  " <interface name='org.freedesktop.Secret.Service'>"
  "  <method name='TestSetFailure'><arg type='b' direction='in'/></method>"
  "  <method name='TestWasFlipped'><arg type='b' direction='out'/></method>"
  "  <method name='OpenSession'><arg type='s' direction='in'/><arg type='v' direction='in'/>"
  "   <arg type='v' direction='out'/><arg type='o' direction='out'/></method>"
  "  <method name='SearchItems'><arg type='a{ss}' direction='in'/>"
  "   <arg type='ao' direction='out'/><arg type='ao' direction='out'/></method>"
  "  <method name='Unlock'><arg type='ao' direction='in'/>"
  "   <arg type='ao' direction='out'/><arg type='o' direction='out'/></method>"
  "  <method name='GetSecrets'><arg type='ao' direction='in'/><arg type='o' direction='in'/>"
  "   <arg type='a{o(oayays)}' direction='out'/></method>"
  "  <property name='Collections' type='ao' access='read'/>"
  " </interface>"
  " <interface name='org.freedesktop.Secret.Item'>"
  "  <method name='GetSecret'><arg type='o' direction='in'/><arg type='(oayays)' direction='out'/></method>"
  "  <property name='Locked' type='b' access='read'/>"
  "  <property name='Attributes' type='a{ss}' access='read'/>"
  "  <property name='Label' type='s' access='read'/>"
  "  <property name='Created' type='t' access='read'/>"
  "  <property name='Modified' type='t' access='read'/>"
  " </interface>"
  " <interface name='org.freedesktop.Secret.Session'><method name='Close'/></interface>"
  "</node>";

typedef struct Fss Fss;
typedef struct { Fss *fss; char *path; GHashTable *attrs; char *secret; } FssItem;
struct Fss {
  gboolean plain_ok;
  gboolean fail_all;
  gboolean duplicate_label;
  gboolean flip_label;
  gboolean mismatched_npub;
  gboolean mismatched_key_id;
  gboolean mismatched_uppercase_key_id;
  gboolean flipped;
  GPtrArray *items;      /* FssItem* */
  GHashTable *sessions;  /* open session paths */
  guint next_session;
  GDBusNodeInfo *node;
  GDBusConnection *bus;
};

static GVariant *fss_secret(const FssItem *it, const char *session) {
  return g_variant_new("(o@ay@ays)", session,
                       g_variant_new_array(G_VARIANT_TYPE_BYTE, NULL, 0),
                       g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, it->secret, strlen(it->secret), 1),
                       "text/plain");
}

static FssItem *fss_find(Fss *f, const char *path) {
  for (guint i = 0; i < f->items->len; i++) {
    FssItem *it = g_ptr_array_index(f->items, i);
    if (strcmp(it->path, path) == 0) return it;
  }
  return NULL;
}

static void fss_flip_label_after_secret(Fss *f) {
  if (!f->flip_label || f->flipped) return;
  FssItem *first = g_ptr_array_index(f->items, 0);
  FssItem *second = g_ptr_array_index(f->items, 1);
  g_hash_table_replace(first->attrs, (gpointer)"label", g_strdup(""));
  g_hash_table_replace(second->attrs, (gpointer)"label", g_strdup("Stored Label"));
  f->flipped = TRUE;
}

static void fss_session_call(GDBusConnection *c, const gchar *sender, const gchar *path,
                             const gchar *iface, const gchar *method, GVariant *params,
                             GDBusMethodInvocation *inv, gpointer ud) {
  (void)c; (void)sender; (void)iface; (void)method; (void)params;
  g_hash_table_remove(((Fss *)ud)->sessions, path);
  g_dbus_method_invocation_return_value(inv, NULL);
}

static void fss_service_call(GDBusConnection *c, const gchar *sender, const gchar *path,
                             const gchar *iface, const gchar *method, GVariant *params,
                             GDBusMethodInvocation *inv, gpointer ud) {
  (void)sender; (void)path; (void)iface;
  Fss *f = ud;
  if (g_strcmp0(method, "TestSetFailure") == 0) {
    g_variant_get(params, "(b)", &f->fail_all);
    g_dbus_method_invocation_return_value(inv, NULL);
    return;
  }
  if (g_strcmp0(method, "TestWasFlipped") == 0) {
    g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", f->flipped));
    return;
  }
  if (f->fail_all) {
    g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.Failed",
                                               "key store unavailable");
    return;
  }
  if (g_strcmp0(method, "OpenSession") == 0) {
    const char *alg = NULL;
    g_variant_get(params, "(&sv)", &alg, NULL);
    if (!f->plain_ok || g_strcmp0(alg, "plain") != 0) {
      g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.NotSupported",
                                                 "session algorithm not supported");
      return;
    }
    char *sp = g_strdup_printf(FSS_PATH "/session/s%u", ++f->next_session);
    static const GDBusInterfaceVTable vt = { fss_session_call, NULL, NULL, { 0 } };
    g_dbus_connection_register_object(c, sp,
        g_dbus_node_info_lookup_interface(f->node, "org.freedesktop.Secret.Session"),
        &vt, f, NULL, NULL);
    g_hash_table_add(f->sessions, g_strdup(sp));
    g_dbus_method_invocation_return_value(inv,
        g_variant_new("(@vo)", g_variant_new_variant(g_variant_new_string("")), sp));
    g_free(sp);
  } else if (g_strcmp0(method, "SearchItems") == 0) {
    GVariant *want = g_variant_get_child_value(params, 0);
    GVariantBuilder found, locked;
    g_variant_builder_init(&found, G_VARIANT_TYPE("ao"));
    g_variant_builder_init(&locked, G_VARIANT_TYPE("ao"));
    for (guint i = 0; i < f->items->len; i++) {
      FssItem *it = g_ptr_array_index(f->items, i);
      gboolean match = TRUE;
      GVariantIter iter;
      const char *k, *v;
      g_variant_iter_init(&iter, want);
      while (match && g_variant_iter_next(&iter, "{&s&s}", &k, &v))
        match = g_strcmp0(g_hash_table_lookup(it->attrs, k), v) == 0;
      if (match) g_variant_builder_add(&found, "o", it->path);
    }
    g_variant_unref(want);
    g_dbus_method_invocation_return_value(inv, g_variant_new("(aoao)", &found, &locked));
  } else if (g_strcmp0(method, "Unlock") == 0) {
    GVariant *objs = g_variant_get_child_value(params, 0);
    g_dbus_method_invocation_return_value(inv, g_variant_new("(@aoo)", objs, "/"));
  } else if (g_strcmp0(method, "GetSecrets") == 0) {
    GVariantIter *paths = NULL;
    const char *session = NULL, *p = NULL;
    g_variant_get(params, "(ao&o)", &paths, &session);
    if (!g_hash_table_contains(f->sessions, session)) {
      g_variant_iter_free(paths);
      g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.Secret.Error.NoSession",
                                                 "no such session");
      return;
    }
    GVariantBuilder out;
    g_variant_builder_init(&out, G_VARIANT_TYPE("a{o(oayays)}"));
    while (g_variant_iter_next(paths, "&o", &p)) {
      FssItem *it = fss_find(f, p);
      if (it) g_variant_builder_add(&out, "{o@(oayays)}", it->path, fss_secret(it, session));
    }
    g_variant_iter_free(paths);
    fss_flip_label_after_secret(f);
    g_dbus_method_invocation_return_value(inv, g_variant_new("(a{o(oayays)})", &out));
  } else {
    g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", method);
  }
}

static GVariant *fss_service_prop(GDBusConnection *c, const gchar *sender, const gchar *path,
                                  const gchar *iface, const gchar *prop, GError **error, gpointer ud) {
  (void)c; (void)sender; (void)path; (void)iface; (void)error; (void)ud;
  if (g_strcmp0(prop, "Collections") == 0) {
    const gchar *cols[] = { FSS_COLLECTION, NULL };
    return g_variant_new_objv(cols, -1);
  }
  return NULL;
}

static void fss_item_call(GDBusConnection *c, const gchar *sender, const gchar *path,
                          const gchar *iface, const gchar *method, GVariant *params,
                          GDBusMethodInvocation *inv, gpointer ud) {
  (void)c; (void)sender; (void)path; (void)iface;
  FssItem *it = ud;
  const char *session = NULL;
  if (g_strcmp0(method, "GetSecret") != 0) {
    g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", method);
    return;
  }
  g_variant_get(params, "(&o)", &session);
  if (!g_hash_table_contains(it->fss->sessions, session)) {
    g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.Secret.Error.NoSession",
                                               "no such session");
    return;
  }
  GVariant *secret = g_variant_new("(@(oayays))", fss_secret(it, session));
  fss_flip_label_after_secret(it->fss);
  g_dbus_method_invocation_return_value(inv, secret);
}

static GVariant *fss_item_prop(GDBusConnection *c, const gchar *sender, const gchar *path,
                               const gchar *iface, const gchar *prop, GError **error, gpointer ud) {
  (void)c; (void)sender; (void)path; (void)iface; (void)error;
  FssItem *it = ud;
  if (g_strcmp0(prop, "Locked") == 0) return g_variant_new_boolean(FALSE);
  if (g_strcmp0(prop, "Label") == 0) return g_variant_new_string("Gnostr Identity Key");
  if (g_strcmp0(prop, "Created") == 0 || g_strcmp0(prop, "Modified") == 0)
    return g_variant_new_uint64(1700000000);
  if (g_strcmp0(prop, "Attributes") == 0) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{ss}"));
    GHashTableIter iter;
    gpointer k, v;
    g_hash_table_iter_init(&iter, it->attrs);
    while (g_hash_table_iter_next(&iter, &k, &v)) g_variant_builder_add(&b, "{ss}", k, v);
    return g_variant_builder_end(&b);
  }
  return NULL;
}

static void fss_on_closed(GDBusConnection *c, gboolean vanished, GError *e, gpointer loop) {
  (void)c; (void)vanished; (void)e;
  g_main_loop_quit(loop);
}

static int fake_secret_service(int argc, char **argv) {
  GError *err = NULL;
  const char *addr = g_getenv("DBUS_SESSION_BUS_ADDRESS");
  if (argc < 2 || !addr) { g_printerr("fake-secret-service: usage/bus\n"); return 1; }
  Fss f = { 0 };
  f.plain_ok = g_strcmp0(argv[1], "plain") == 0 ||
               g_strcmp0(argv[1], "duplicate-label") == 0 ||
               g_strcmp0(argv[1], "flip-label") == 0 ||
               g_strcmp0(argv[1], "mismatched-npub") == 0 ||
               g_strcmp0(argv[1], "mismatched-key-id") == 0 ||
               g_strcmp0(argv[1], "mismatched-uppercase-key-id") == 0;
  f.fail_all = g_strcmp0(argv[1], "fail") == 0;
  f.duplicate_label = g_strcmp0(argv[1], "duplicate-label") == 0;
  f.flip_label = g_strcmp0(argv[1], "flip-label") == 0;
  f.mismatched_npub = g_strcmp0(argv[1], "mismatched-npub") == 0;
  f.mismatched_key_id = g_strcmp0(argv[1], "mismatched-key-id") == 0;
  f.mismatched_uppercase_key_id = g_strcmp0(argv[1], "mismatched-uppercase-key-id") == 0;
  f.items = g_ptr_array_new();
  f.sessions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  f.node = g_dbus_node_info_new_for_xml(fss_xml, &err);
  if (!f.node) { g_printerr("fake-secret-service: xml: %s\n", err->message); return 1; }
  f.bus = g_dbus_connection_new_for_address_sync(addr,
      G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
      NULL, NULL, &err);
  if (!f.bus) { g_printerr("fake-secret-service: connect: %s\n", err->message); return 1; }

  static const GDBusInterfaceVTable service_vt = { fss_service_call, fss_service_prop, NULL, { 0 } };
  static const GDBusInterfaceVTable item_vt = { fss_item_call, fss_item_prop, NULL, { 0 } };
  if (!g_dbus_connection_register_object(f.bus, FSS_PATH,
          g_dbus_node_info_lookup_interface(f.node, "org.freedesktop.Secret.Service"),
          &service_vt, &f, NULL, &err)) {
    g_printerr("fake-secret-service: register: %s\n", err->message);
    return 1;
  }
  gchar uid_buf[32];
  g_snprintf(uid_buf, sizeof uid_buf, "%u", (unsigned)getuid());
  char *forged_npub = NULL;
  if (f.mismatched_npub || f.mismatched_key_id || f.mismatched_uppercase_key_id) {
    /* argv[3] identifies an unstored key: only argv[2] becomes an item. */
    CHECK(argc >= 4);
    char *forged_pk = nostr_key_get_public(argv[3]);
    uint8_t forged_pk_bytes[32];
    CHECK(forged_pk && nostr_hex2bin(forged_pk_bytes, forged_pk, 32));
    CHECK(nostr_nip19_encode_npub(forged_pk_bytes, &forged_npub) == 0 && forged_npub);
    free(forged_pk);
  }
  char *forged_upper = forged_npub ? g_ascii_strup(forged_npub, -1) : NULL;
  for (int i = 2; i < ((f.mismatched_npub || f.mismatched_key_id ||
                        f.mismatched_uppercase_key_id) ? 3 : argc); i++) {
    char *pk_hex = nostr_key_get_public(argv[i]);
    uint8_t pk[32];
    char *npub = NULL;
    if (!pk_hex || !nostr_hex2bin(pk, pk_hex, 32) || nostr_nip19_encode_npub(pk, &npub) != 0) {
      g_printerr("fake-secret-service: bad key #%d\n", i);
      return 1;
    }
    FssItem *it = g_new0(FssItem, 1);
    it->fss = &f;
    it->path = g_strdup_printf(FSS_COLLECTION "/i%d", i - 1);
    it->secret = g_strdup(argv[i]);
    it->attrs = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, g_free);
    g_hash_table_insert(it->attrs, (gpointer)"xdg:schema", g_strdup(GNOSTR_SECRET_SCHEMA_NAME));
    g_hash_table_insert(it->attrs, (gpointer)"key_id",
                        g_strdup(f.mismatched_uppercase_key_id ? forged_upper :
                                 f.mismatched_key_id ? forged_npub :
                                 f.duplicate_label && i < 4 ? "shared-id" : npub));
    g_hash_table_insert(it->attrs, (gpointer)"npub",
                        g_strdup(f.mismatched_npub ? forged_npub : npub));
    g_hash_table_insert(it->attrs, (gpointer)"owner_uid", g_strdup(uid_buf));
    g_hash_table_insert(it->attrs, (gpointer)"hardware", g_strdup("false"));
    g_hash_table_insert(it->attrs, (gpointer)"curve", g_strdup("secp256k1"));
    g_hash_table_insert(it->attrs, (gpointer)"origin", g_strdup("software"));
    g_hash_table_insert(it->attrs, (gpointer)"label",
                        g_strdup(f.duplicate_label && i < 4 ? "Work" :
                                 i == 2 ? "Stored Label" : ""));
    g_ptr_array_add(f.items, it);
    if (!g_dbus_connection_register_object(f.bus, it->path,
            g_dbus_node_info_lookup_interface(f.node, "org.freedesktop.Secret.Item"),
            &item_vt, it, NULL, &err)) {
      g_printerr("fake-secret-service: register item: %s\n", err->message);
      return 1;
    }
    free(pk_hex);
    free(npub);
  }
  free(forged_npub);
  g_free(forged_upper);
  /* Objects first, then the name: a client that sees the name finds them. */
  GVariant *r = g_dbus_connection_call_sync(f.bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", FSS_NAME, 4u),
      G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
  if (!r) { g_printerr("fake-secret-service: RequestName: %s\n", err->message); return 1; }
  g_variant_unref(r);
  GMainLoop *loop = g_main_loop_new(NULL, FALSE);
  g_signal_connect(f.bus, "closed", G_CALLBACK(fss_on_closed), loop);
  g_main_loop_run(loop);
  return 0;
}

typedef struct { const char *mode; const char *stored_sk; const char *other_sk; } FakeSecrets;

/* Pre-daemon hook: the fake Secret Service holding a stored key (twice, as
 * a key with two items) and a copy of the fixture's environment key. */
static void fake_secrets_pre_daemon(Ctx *ctx, gpointer data) {
  const FakeSecrets *fs = data;
  const gchar *keys[] = {fs->stored_sk, fs->other_sk};
  for (guint i = 0; i < G_N_ELEMENTS(keys); i++) {
    if (!keys[i]) continue;
    g_autofree gchar *hex = nostr_key_get_public(keys[i]); guint8 pk[32]; gchar *npub = NULL;
    CHECK(hex && nostr_hex2bin(pk, hex, sizeof pk));
    CHECK(nostr_nip19_encode_npub(pk, &npub) == 0);
    seed_fixture_permissions(ctx, ctx->permission_fixture, npub); free(npub);
  }
  GError *err = NULL;
  char *exe = self_exe();
  if (fs->stored_sk && fs->other_sk)
    ctx->secrets = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE, &err, exe,
                                    "--fake-secret-service", fs->mode, fs->stored_sk,
                                    fs->other_sk, ctx->sk_hex, NULL);
  else if (fs->stored_sk)
    ctx->secrets = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE, &err, exe,
                                    "--fake-secret-service", fs->mode, fs->stored_sk,
                                    fs->stored_sk, ctx->sk_hex, NULL);
  else
    ctx->secrets = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE, &err, exe,
                                    "--fake-secret-service", fs->mode, NULL);
  g_free(exe);
  if (!ctx->secrets) { g_printerr("spawn fake secret service: %s\n", err ? err->message : "?"); exit(1); }
  wait_for_named(ctx->bus, FSS_NAME, 20);
}

/* Restart the daemon, with or without the fixture's environment key. */
static void respawn_daemon(Ctx *ctx, gboolean env_key) {
  GError *err = NULL;
  g_subprocess_force_exit(ctx->daemon);
  (void)g_subprocess_wait(ctx->daemon, NULL, NULL);
  g_clear_object(&ctx->daemon);
  wait_for_vanished(ctx->bus, BUS_NAME, 20);
  if (!env_key) g_unsetenv("NOSTR_SIGNER_SECKEY_HEX");
  ctx->daemon = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                 (g_getenv("NIP55L_TEST_DAEMON_LOG") ? 0 : G_SUBPROCESS_FLAGS_STDERR_SILENCE),
                                 &err, NIP55L_DAEMON_PATH, NULL);
  g_setenv("NOSTR_SIGNER_SECKEY_HEX", ctx->sk_hex, TRUE);
  if (!ctx->daemon) { g_printerr("respawn daemon: %s\n", err ? err->message : "?"); exit(1); }
  wait_for_name(ctx->bus, 20);
}

/* SignEvent(kind 1) with @selector: the signed event's pubkey, or NULL with
 * *err set. */
static char *sign_with(Ctx *ctx, const char *selector, GError **err) {
  GVariant *r = call(ctx->bus, "SignEvent",
                     g_variant_new("(sss)", "{\"kind\":1,\"created_at\":0,\"tags\":[],\"content\":\"id\"}",
                                   selector, "contract-test"), "(s)", err);
  if (!r) return NULL;
  const char *js = NULL;
  g_variant_get(r, "(&s)", &js);
  NostrEvent *ev = nostr_event_new();
  CHECK(nostr_event_deserialize_signed(ev, js, NULL) == NOSTR_EVENT_VALIDATION_OK);
  CHECK(nostr_event_validate(ev, NULL) == NOSTR_EVENT_VALIDATION_OK);
  char *pk = g_strdup(nostr_event_get_pubkey(ev));
  nostr_event_free(ev);
  g_variant_unref(r);
  return pk;
}

/* Grants for every identity-taking kind the store checks use: a selector
 * that resolves is served at once, never parked for approval. */
#define IDENTITY_GRANTS \
  "[event]\n@P|*=allow\n[nip44_encrypt]\n@P|*=allow\n" \
  "[get_public_key]\n@P|*=allow\n"

/* SignEvent with @selector signs as @want_pk_hex. */
static void expect_signs_as(Ctx *ctx, const char *selector, const char *want_pk_hex) {
  GError *err = NULL;
  char *pk = sign_with(ctx, selector, &err);
  if (!pk) g_printerr("SignEvent(\"%s\"): %s\n", selector, err ? err->message : "?");
  CHECK(pk && g_strcmp0(pk, want_pk_hex) == 0);
  g_free(pk);
}

/* SignEvent and NIP44Encrypt with @selector both
 * fail with @want (nostrc-f6l29: NoKeyConfigured only when the signer holds
 * no such identity, Internal when its key store cannot be read). */
static void expect_identity_error(Ctx *ctx, const char *selector, const char *want) {
  GError *err = NULL;
  char *pk = sign_with(ctx, selector, &err);
  if (pk) g_printerr("SignEvent(\"%s\") signed as %s, expected %s\n", selector, pk, want);
  CHECK(pk == NULL);
  expect_remote_error(err, want);
  g_clear_error(&err);
  GVariant *r = call(ctx->bus, "NIP44Encrypt", g_variant_new("(sss)", "hi", ctx->pk_hex, selector), "(s)", &err);
  CHECK(r == NULL);
  expect_remote_error(err, want);
  g_clear_error(&err);
}

/* GetPublicKey (the active identity) fails with @want. */
static void expect_get_public_key_error(Ctx *ctx, const char *want) {
  GError *err = NULL;
  GVariant *r = call(ctx->bus, "GetPublicKey", NULL, "(s)", &err);
  if (r) g_printerr("GetPublicKey answered, expected %s\n", want);
  CHECK(r == NULL);
  expect_remote_error(err, want);
  g_clear_error(&err);
}

static void run_identity_store_phase(void) {
  GError *err = NULL;
  TestKey stored, other;
  test_key_new(&stored);
  test_key_new(&other);

  /* A plain-only Secret Service (nostrc-poc10). The stored key (two items)
   * and a copy of the environment key are listed once each; an unknown selector is
   * refused (it crashed the daemon in libsecret's session fallback); the
   * stored key signs by selector over the plain session. */
  {
    FakeSecrets fs = { .mode = "plain", .stored_sk = stored.sk_hex };
    Ctx ctx;
    ctx_setup_full(&ctx, FALSE, FALSE, IDENTITY_GRANTS, &TRUST_UI,
                   fake_secrets_pre_daemon, &fs);
    gchar **ids = list_identities(&ctx, &err);
    if (!ids) { g_printerr("ListIdentities (plain store): %s\n", err ? err->message : "?"); exit(1); }
    CHECK(g_strv_length(ids) == 2);
    CHECK(g_strv_contains((const gchar *const *)ids, ctx.npub));
    CHECK(g_strv_contains((const gchar *const *)ids, stored.npub));
    g_strfreev(ids);

    char *pk = sign_with(&ctx, other.pk_hex, &err);
    CHECK(pk == NULL);
    expect_remote_error(err, ERR_NO_KEY);
    g_clear_error(&err);
    pk = sign_with(&ctx, stored.pk_hex, &err);
    if (!pk) { g_printerr("SignEvent(stored, plain session): %s\n", err ? err->message : "?"); exit(1); }
    CHECK(g_strcmp0(pk, stored.pk_hex) == 0);
    g_free(pk);
    pk = sign_with(&ctx, stored.npub, &err);
    CHECK(pk && g_strcmp0(pk, stored.pk_hex) == 0);
    g_free(pk);
    expect_identity_error(&ctx, "unknown label", ERR_NO_KEY);
    expect_signs_as(&ctx, "Stored Label", stored.pk_hex);
    expect_signs_as(&ctx, "", ctx.pk_hex);
    respawn_daemon(&ctx, FALSE);
    expect_identity_error(&ctx, "unknown label", ERR_NO_KEY);
    expect_signs_as(&ctx, "Stored Label", stored.pk_hex);
    expect_signs_as(&ctx, "", stored.pk_hex);
    ctx_teardown(&ctx);
  }

  /* An npub or hex pubkey must not accept a stored secret under a forged
   * npub attribute, nor under the key_id fallback. These calls bypass the
   * D-Bus normalizer and exercise the public in-process resolver directly. */
  for (int mismatch = 0; mismatch < 3; mismatch++) {
    FakeSecrets fs = { .mode = mismatch == 0 ? "mismatched-npub" :
                                mismatch == 1 ? "mismatched-key-id" :
                                                "mismatched-uppercase-key-id",
                       .stored_sk = stored.sk_hex, .other_sk = other.sk_hex };
    Ctx ctx;
    ctx_setup_full(&ctx, FALSE, FALSE, IDENTITY_GRANTS, &TRUST_UI,
                   fake_secrets_pre_daemon, &fs);
    char *resolved = NULL;
    CHECK(nostr_nip55l_resolve_npub(other.npub, &resolved) == NOSTR_SIGNER_ERROR_NOT_FOUND);
    CHECK(resolved == NULL);
    CHECK(nostr_nip55l_resolve_npub(other.pk_hex, &resolved) == NOSTR_SIGNER_ERROR_NOT_FOUND);
    CHECK(resolved == NULL);
    char *upper_npub = g_ascii_strup(other.npub, -1);
    CHECK(nostr_nip55l_resolve_npub(upper_npub, &resolved) == NOSTR_SIGNER_ERROR_INVALID_ARG);
    CHECK(resolved == NULL);
    char *signed_json = NULL;
    CHECK(nostr_nip55l_sign_event_json(
        "{\"kind\":1,\"created_at\":0,\"tags\":[],\"content\":\"forged\"}",
        mismatch == 2 ? upper_npub : other.npub,
        "contract-test", &signed_json) ==
        (mismatch == 2 ? NOSTR_SIGNER_ERROR_INVALID_ARG : NOSTR_SIGNER_ERROR_NOT_FOUND));
    CHECK(signed_json == NULL);
    g_free(upper_npub);
    ctx_teardown(&ctx);
  }

  /* An ambiguous label or key id must not select whichever item arrives first. */
  {
    FakeSecrets fs = { .mode = "duplicate-label", .stored_sk = stored.sk_hex,
                       .other_sk = other.sk_hex };
    Ctx ctx;
    ctx_setup_full(&ctx, FALSE, FALSE, IDENTITY_GRANTS, &TRUST_UI,
                   fake_secrets_pre_daemon, &fs);
    expect_identity_error(&ctx, "Work", ERR_NO_KEY);
    expect_identity_error(&ctx, "shared-id", ERR_NO_KEY);
    expect_signs_as(&ctx, stored.npub, stored.pk_hex);
    expect_signs_as(&ctx, other.npub, other.pk_hex);
    ctx_teardown(&ctx);
  }

  /* The label moves from one item to another after the first secret read.
   * An auto-grant must sign with the identity checked by the grant, not the
   * new owner of the label. */
  {
    FakeSecrets fs = { .mode = "flip-label", .stored_sk = stored.sk_hex,
                       .other_sk = other.sk_hex };
    Ctx ctx;
    ctx_setup_full(&ctx, FALSE, FALSE, IDENTITY_GRANTS, &TRUST_UI,
                   fake_secrets_pre_daemon, &fs);
    expect_signs_as(&ctx, "Stored Label", stored.pk_hex);
    GVariant *r = g_dbus_connection_call_sync(ctx.bus, FSS_NAME, FSS_PATH,
        "org.freedesktop.Secret.Service", "TestWasFlipped", NULL,
        G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
    CHECK(r != NULL);
    gboolean flipped = FALSE;
    g_variant_get(r, "(b)", &flipped);
    CHECK(flipped);
    g_variant_unref(r);
    ctx_teardown(&ctx);
  }

  /* An unknown label must not pick the environment key even if the store is
   * empty. Empty selector still means the active identity. */
  {
    FakeSecrets fs = { .mode = "plain" };
    Ctx ctx;
    ctx_setup_full(&ctx, FALSE, FALSE, IDENTITY_GRANTS, &TRUST_UI,
                   fake_secrets_pre_daemon, &fs);
    expect_identity_error(&ctx, "unknown label", ERR_NO_KEY);
    expect_signs_as(&ctx, "", ctx.pk_hex);
    respawn_daemon(&ctx, FALSE);
    expect_identity_error(&ctx, "unknown label", ERR_NO_KEY);
    expect_identity_error(&ctx, "", ERR_NO_KEY);
    ctx_teardown(&ctx);
  }

  /* Fail the readable store after ApprovalRequested but before approval.
   * This is a backend outage, not an identity change or approval denial. */
  {
    FakeSecrets fs = { .mode = "plain", .stored_sk = stored.sk_hex };
    Ctx ctx;
    ctx_setup_full(&ctx, FALSE, FALSE, NULL, &TRUST_UI,
                   fake_secrets_pre_daemon, &fs);
    Watch w;
    watch_start(&ctx, &w);
    watch_call(&ctx, &w, "SignEvent",
               g_variant_new("(sss)", "{\"kind\":1,\"created_at\":0,\"tags\":[],\"content\":\"id\"}",
                             stored.npub, "contract-test"));
    watch_wait_request(&w, 1);
    CHECK(g_strcmp0(w.a.identity, stored.npub) == 0);
    GVariant *r = g_dbus_connection_call_sync(ctx.bus, FSS_NAME, FSS_PATH,
        "org.freedesktop.Secret.Service", "TestSetFailure", g_variant_new("(b)", TRUE),
        G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
    CHECK(r != NULL); g_variant_unref(r);
    r = approve_call(&ctx, w.a.req_id, TRUE, FALSE, &err);
    CHECK(r != NULL);
    gboolean approved = TRUE;
    g_variant_get(r, "(b)", &approved);
    CHECK(!approved);
    g_variant_unref(r);
    watch_wait_replies(&w);
    CHECK(w.a.replies->pdata[0] == NULL);
    expect_remote_error(w.a.errors->pdata[0], ERR_INTERNAL);
    watch_stop(&ctx, &w);
    ctx_teardown(&ctx);
  }

  /* A Secret Service that refuses every session: it can be searched (and
   * listed) but no secret can be read. A key it does not hold is
   * NoKeyConfigured, as ListIdentities shows; a key it holds cannot be read,
   * which is Internal, not NoKeyConfigured (nostrc-f6l29). The environment
   * key still signs. */
  {
    FakeSecrets fs = { .mode = "none", .stored_sk = stored.sk_hex };
    Ctx ctx;
    /* Any libsecret CRITICAL in the daemon now aborts this contract run.
     * In particular, refusing OpenSession must not enter libsecret 0.21.8's
     * broken synchronous failure cleanup (nostrc-vcie8). The dedicated
     * libsecret 0.21.8 CI lane (nostrc-xy204) runs this fake service; Noble's
     * 0.21.4 cannot exercise the broken sync implementation. */
    char *old_debug = g_strdup(g_getenv("G_DEBUG"));
    g_setenv("G_DEBUG", "fatal-criticals", TRUE);
    ctx_setup_full(&ctx, FALSE, FALSE, IDENTITY_GRANTS, &TRUST_UI,
                   fake_secrets_pre_daemon, &fs);
    expect_identity_error(&ctx, other.pk_hex, ERR_NO_KEY);
    expect_identity_error(&ctx, other.npub, ERR_NO_KEY);
    expect_identity_error(&ctx, stored.pk_hex, ERR_INTERNAL);
    expect_identity_error(&ctx, stored.npub, ERR_INTERNAL);
    expect_signs_as(&ctx, "", ctx.pk_hex);
    expect_signs_as(&ctx, ctx.npub, ctx.pk_hex);
    expect_signs_as(&ctx, ctx.pk_hex, ctx.pk_hex);
    gchar **ids = list_identities(&ctx, &err);
    CHECK(ids && g_strv_length(ids) == 2);
    g_strfreev(ids);
    /* No environment key: the active identity is a stored one, unreadable. */
    respawn_daemon(&ctx, FALSE);
    expect_identity_error(&ctx, "", ERR_INTERNAL);
    expect_get_public_key_error(&ctx, ERR_INTERNAL);
    expect_identity_error(&ctx, stored.npub, ERR_INTERNAL);
    expect_identity_error(&ctx, other.pk_hex, ERR_NO_KEY);
    ctx_teardown(&ctx);
    if (old_debug) g_setenv("G_DEBUG", old_debug, TRUE);
    else g_unsetenv("G_DEBUG");
    g_free(old_debug);
  }

  /* A Secret Service that fails every call: the signer cannot tell which
   * identities it holds. ListIdentities fails, and so does every selector
   * other than the environment key's, with Internal (nostrc-f6l29). */
  {
    FakeSecrets fs = { .mode = "fail", .stored_sk = stored.sk_hex };
    Ctx ctx;
    ctx_setup_full(&ctx, FALSE, FALSE, IDENTITY_GRANTS, &TRUST_UI,
                   fake_secrets_pre_daemon, &fs);
    gchar **ids = list_identities(&ctx, &err);
    CHECK(ids == NULL);
    expect_remote_error(err, ERR_INTERNAL);
    g_clear_error(&err);
    expect_identity_error(&ctx, stored.pk_hex, ERR_INTERNAL);
    expect_identity_error(&ctx, stored.npub, ERR_INTERNAL);
    expect_identity_error(&ctx, other.pk_hex, ERR_INTERNAL);
    expect_signs_as(&ctx, "", ctx.pk_hex);
    expect_signs_as(&ctx, ctx.npub, ctx.pk_hex);
    expect_signs_as(&ctx, ctx.pk_hex, ctx.pk_hex);
    respawn_daemon(&ctx, FALSE);
    expect_identity_error(&ctx, "", ERR_INTERNAL);
    expect_get_public_key_error(&ctx, ERR_INTERNAL);
    expect_identity_error(&ctx, stored.npub, ERR_INTERNAL);
    ctx_teardown(&ctx);
  }

  /* No Secret Service on the bus (headless env-key deployments): the
   * environment key is the signer's identity and any other key is
   * NoKeyConfigured. With no environment key either, the signer holds no key:
   * selectors and GetPublicKey answer NoKeyConfigured, while ListIdentities
   * fails (nostrc-sjyl3: it cannot tell an empty store from no store). */
  {
    Ctx ctx;
    ctx_setup_full(&ctx, FALSE, FALSE, IDENTITY_GRANTS, &TRUST_UI, NULL, NULL);
    expect_signs_as(&ctx, "", ctx.pk_hex);
    expect_signs_as(&ctx, ctx.npub, ctx.pk_hex);
    expect_signs_as(&ctx, ctx.pk_hex, ctx.pk_hex);
    expect_identity_error(&ctx, other.pk_hex, ERR_NO_KEY);
    expect_identity_error(&ctx, other.npub, ERR_NO_KEY);
    respawn_daemon(&ctx, FALSE);
    gchar **ids = list_identities(&ctx, &err);
    if (ids) g_printerr("ListIdentities with no key store answered %u identities\n", g_strv_length(ids));
    CHECK(ids == NULL);
    expect_remote_error(err, ERR_INTERNAL);
    g_clear_error(&err);
    expect_identity_error(&ctx, "", ERR_NO_KEY);
    expect_get_public_key_error(&ctx, ERR_NO_KEY);
    expect_identity_error(&ctx, other.pk_hex, ERR_NO_KEY);
    ctx_teardown(&ctx);
  }

  test_key_free(&stored);
  test_key_free(&other);
  g_print("PASS identity store (plain-only, session-refusing and failing Secret Service, "
          "no Secret Service; environment key listed once; unreadable store is Internal, "
          "unheld key NoKeyConfigured)\n");
}
#endif /* NIP55L_TEST_HAVE_LIBSECRET */

/* ---------------------------------------------------------------------------
 * Approval UI started on demand (nip55l 0.7.0, nostrc-sh5h)
 * ------------------------------------------------------------------------- */

/* This executable, run by the bus as org.nostr.Grotto: owns the name, lists
 * what is pending and approves it, as the Grotto app does when it starts. */
static int approval_ui_helper(void) {
  GError *err = NULL;
  const char *addr = g_getenv("DBUS_STARTER_ADDRESS");
  if (!addr) addr = g_getenv("DBUS_SESSION_BUS_ADDRESS");
  if (!addr) { g_printerr("approval-ui: no bus address\n"); return 1; }
  GDBusConnection *bus = g_dbus_connection_new_for_address_sync(addr,
      G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
      NULL, NULL, &err);
  if (!bus) { g_printerr("approval-ui: connect: %s\n", err->message); return 1; }
  GVariant *r = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", APPROVER_NAME, 4u),
      G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
  if (!r) { g_printerr("approval-ui: RequestName: %s\n", err->message); return 1; }
  g_variant_unref(r);
  r = call(bus, "ListPendingRequests", NULL, "(a(sssss))", &err);
  if (!r) { g_printerr("approval-ui: ListPendingRequests: %s\n", err->message); return 1; }
  GVariantIter *it = NULL;
  const char *app_id, *identity, *kind, *preview, *id;
  g_variant_get(r, "(a(sssss))", &it);
  int n = 0;
  while (g_variant_iter_loop(it, "(&s&s&s&s&s)", &app_id, &identity, &kind, &preview, &id)) {
    GVariant *ok = call(bus, "ApproveRequest", g_variant_new("(sbbt)", id, TRUE, FALSE, (guint64)0), "(b)", &err);
    if (!ok) { g_printerr("approval-ui: ApproveRequest %s: %s\n", id, err->message); return 1; }
    g_variant_unref(ok);
    n++;
  }
  g_variant_iter_free(it);
  g_variant_unref(r);
  g_dbus_connection_flush_sync(bus, NULL, NULL);
  g_object_unref(bus);
  return n == 1 ? 0 : 2;
}

/* Writes the service file that makes this executable activatable as the
 * approval UI; returns the <servicedir>. */
static char *write_approval_ui_service(void) {
  GError *err = NULL;
  char *dir = g_dir_make_tmp("nip55l_approval_ui_XXXXXX", &err);
  CHECK(dir != NULL);
  remove_at_exit(dir);
  char *exe = self_exe();
  char *body = g_strdup_printf("[D-BUS Service]\nName=%s\nExec=%s --approval-ui\n", APPROVER_NAME, exe);
  char *path = g_build_filename(dir, APPROVER_NAME ".service", NULL);
  write_file(path, body);
  g_free(path); g_free(body); g_free(exe);
  return dir;
}

/* No approval UI on the bus when the call arrives: the daemon starts the UI,
 * which answers from ListPendingRequests. Other connections get no preview. */
static void test_summon_approval_ui(Ctx *ctx) {
  GError *err = NULL;
  char *peer_sk = nostr_key_generate_private();
  char *peer_pk = nostr_key_get_public(peer_sk);
  CHECK(peer_sk && peer_pk);
  Watch w;
  watch_start(ctx, &w);
  GVariant *r = call(ctx->bus, "NIP44Encrypt", g_variant_new("(sss)", "hi", peer_pk, ""), "(s)", &err);
  if (!r) g_printerr("summoned approval: %s\n", err ? err->message : "?");
  CHECK(r != NULL && err == NULL);
  g_variant_unref(r);
  watch_drain();
  CHECK(w.a.n_requests == 0);
  watch_stop(ctx, &w);
  free(peer_sk);
  free(peer_pk);
}

/* ---------------------------------------------------------------------------
 * Main
 * ------------------------------------------------------------------------- */

int main(int argc, char **argv) {
  if (argc > 1 && g_strcmp0(argv[1], "--approval-ui") == 0) return approval_ui_helper();
#ifdef NIP55L_TEST_HAVE_LIBSECRET
  if (argc > 1 && g_strcmp0(argv[1], "--fake-secret-service") == 0)
    return fake_secret_service(argc - 1, argv + 1);
  /* CI's versioned-libsecret lane exercises only the private fake services,
   * including the OpenSession-refusing fixture with fatal criticals. */
  if (argc > 1 && g_strcmp0(argv[1], "--fake-secret-service-contract") == 0) {
    run_identity_store_phase();
    return 0;
  }
#endif
  /* First fixture: mutations disabled, relays absent. Exercises the read
   * lanes plus GetRelays=NotFound plus StoreKey=PermissionDenied. */
  {
    Ctx ctx;
    ctx_setup(&ctx, /*allow_mutations=*/FALSE, /*write_relays=*/FALSE);
    /* nip55l_dbus_contract_fail_teardown (nostrc-oauv): a failure with the
     * daemon and private bus up must end the test at once, leaving nothing
     * running and no crashed GTestDBus watcher. */
    if (g_getenv("NIP55L_TEST_FAIL_WITH_FIXTURE_UP"))
      CHECK(!"injected failure with the fixture up");
    test_get_public_key(&ctx);
    test_sign_event_ok(&ctx);
    test_sign_event_bad_json(&ctx);
    test_nip44_b64_roundtrip(&ctx);
    test_nip44_derive_conversation_key(&ctx);
    test_selector_not_key_material(&ctx);
    test_list_identities_env_key(&ctx);
    test_get_relays_paths(&ctx, /*expect_ok=*/FALSE);
    ctx_teardown(&ctx);
    g_print("PASS phase 1 (no mutations, no relays.conf)\n");
  }

  /* Key mutations from an ordinary client (not the approval UI, no escape
   * hatch): refused. */
  {
    Ctx ctx;
    ctx_setup_full(&ctx, /*allow_mutations=*/FALSE, /*write_relays=*/FALSE, NULL, &TRUST_NONE, NULL, NULL);
    test_store_key_denied_without_flag(&ctx);
    test_create_profile_denied_without_flag(&ctx);
    ctx_teardown(&ctx);
    g_print("PASS key mutations refused to an ordinary client\n");
  }

  /* Gating (nip55l 0.4.0): no grants for this process except a web-origin
   * one it must not inherit; this process answers approvals. */
  {
    Ctx ctx;
    ctx_setup_full(&ctx, FALSE, TRUE, "[event]\nhttps://allowed.example|*=allow\n",
                   &TRUST_UI, NULL, NULL);
    test_cancelled_private_sender(&ctx);
    test_gating(&ctx);
    gboolean attested = ctx.attested;
    ctx_teardown(&ctx);
    g_print("PASS gating (decrypt/pubkey/relays gated,%s remember round-trip, kind-keyed "
            "remember, coalescing, no-agent rejected)\n",
            attested ? " spoofed app_id denied," : " [unattested bus: claimed-app_id principals],");
  }

  /* G02 additive context and metadata contract, without remembered grants. */
  {
    Ctx ctx;
    ctx_setup_full(&ctx, FALSE, FALSE, NULL, &TRUST_UI, NULL, NULL);
    test_readable_summary_contract(&ctx);
    test_call_with_context(&ctx);
    ctx_teardown(&ctx);
    g_print("PASS CallWithContext whitelist, signatures, bounded metadata and output tuple\n");
  }

  /* G18 declared permission sets (nip55l 0.8.0): one review per app. */
  {
    Ctx ctx;
    ctx_setup_full(&ctx, FALSE, FALSE, NULL, &TRUST_UI, NULL, NULL);
    test_declared_set_contract(&ctx);
    ctx_teardown(&ctx);
    g_print("PASS RequestPermissions: one review for %u declared operations, covered calls wait for it, "
            "join/message/DM/AUTH/lists never prompt again, one extension review for an undeclared kind\n",
            (guint)GROUNDHOG_DECLARED);
  }

  /* The approval UI is started by the bus for a request (nostrc-sh5h). */
  {
    Ctx ctx;
    char *dir = write_approval_ui_service();
    approval_ui_service_dir = dir;
    ctx_setup_full(&ctx, FALSE, FALSE, NULL, &TRUST_UI_ON_DEMAND, NULL, NULL);
    approval_ui_service_dir = NULL;
    test_summon_approval_ui(&ctx);
    ctx_teardown(&ctx);
    remove_dir_now(dir);
    g_free(dir);
    g_print("PASS approval UI started on demand and answered from ListPendingRequests\n");
  }

  /* Leave the disconnected sender's request pending to exercise the
   * approval-time liveness guard independently of NameOwnerChanged. */
  {
    Ctx ctx;
    g_setenv("NOSTR_SIGNER_TEST_DEFER_OWNER_CLEANUP", "1", TRUE);
    ctx_setup_full(&ctx, FALSE, FALSE, NULL, &TRUST_UI, NULL, NULL);
    g_unsetenv("NOSTR_SIGNER_TEST_DEFER_OWNER_CLEANUP");
    test_disconnected_sender_before_cleanup(&ctx);
    ctx_teardown(&ctx);
    g_print("PASS disconnected sender before pending cleanup\n");
  }

  /* Typed approval errors (nip55l 0.5.0): 1 s approval TTL, no grants,
   * active key swapped on every approval (test-build hooks). */
  {
    Ctx ctx;
    char *swap_sk = nostr_key_generate_private();
    CHECK(swap_sk != NULL);
    g_setenv("NOSTR_SIGNER_TEST_PENDING_TTL_S", "1", TRUE);
    g_setenv("NOSTR_SIGNER_TEST_SWAP_KEY_ON_APPROVE", swap_sk, TRUE);
    ctx_setup_full(&ctx, FALSE, FALSE, NULL, &TRUST_UI, NULL, NULL);
    g_unsetenv("NOSTR_SIGNER_TEST_PENDING_TTL_S");
    g_unsetenv("NOSTR_SIGNER_TEST_SWAP_KEY_ON_APPROVE");
    test_typed_approval_errors(&ctx, swap_sk);
    ctx_teardown(&ctx);
    free(swap_sk);
    g_print("PASS typed approval errors (timeout/no-agent/identity-changed typed after opt-in, "
            "unawaited opt-in ordered, ApprovalDenied for denial and for legacy callers)\n");
  }

  /* Expired approval: ApproveRequest after TTL returns Error.NotFound (nostrc-dsoz). */
  {
    Ctx ctx;
    g_setenv("NOSTR_SIGNER_TEST_PENDING_TTL_S", "1", TRUE);
    ctx_setup_full(&ctx, FALSE, FALSE, NULL, &TRUST_UI, NULL, NULL);
    g_unsetenv("NOSTR_SIGNER_TEST_PENDING_TTL_S");
    test_expired_approve_request(&ctx);
    ctx_teardown(&ctx);
    g_print("PASS expired ApproveRequest returns Error.NotFound (nostrc-dsoz)\n");
  }

  /* An approval agent is present but this process is not a trusted one. */
  {
    Ctx ctx;
    const Trust untrusted = { FALSE, FALSE, TRUE, NULL };
    ctx_setup_full(&ctx, FALSE, FALSE, NULL, &untrusted, NULL, NULL);
    test_untrusted_approver(&ctx);
    gboolean ran = ctx.attested;
    ctx_teardown(&ctx);
    if (ran) g_print("PASS untrusted approver refused\n");
  }

  /* nostrc-mevv: trusted as the approval UI next to the daemon (relocatable
   * bundles), not by installed path; another name next to it is not. */
  {
    Ctx ctx;
    const Trust sibling = { FALSE, FALSE, TRUE, SIBLING_SELF };
    ctx_setup_full(&ctx, FALSE, FALSE, NULL, &sibling, NULL, NULL);
    test_sibling_approver(&ctx, TRUE);
    gboolean ran = ctx.attested;
    ctx_teardown(&ctx);
    const Trust other = { FALSE, FALSE, TRUE, "nostr-signer-cli" };
    ctx_setup_full(&ctx, FALSE, FALSE, NULL, &other, NULL, NULL);
    test_sibling_approver(&ctx, FALSE);
    ctx_teardown(&ctx);
    if (ran) g_print("PASS approval UI trusted as the daemon's sibling, other sibling refused\n");
  }

  /* nostrc-l1azx: a daemon that cannot resolve the bus's PIDs (Flatpak
   * sandbox, another PID namespace) refuses to serve instead of resolving
   * callers against unrelated local processes. */
  {
    const char *const *wrapper = pid_namespace_wrapper();
    if (!wrapper) {
      g_print("SKIP foreign-PID-namespace check: cannot start a process in a new PID namespace here\n");
    } else {
      Ctx ctx;
      daemon_wrapper = wrapper;
      ctx_setup_full(&ctx, FALSE, FALSE, NULL, &TRUST_NONE, NULL, NULL);
      test_foreign_pid_namespace_refused(&ctx);
      ctx_teardown(&ctx);
      daemon_wrapper = NULL;
      g_print("PASS daemon in another PID namespace refuses to serve (%s)\n", wrapper[1]);
    }
  }

  /* NIP-5F socket (nostrc-q23h): gated exactly like D-Bus. */
  {
    Ctx ctx;
    Nip5fSock sock = { NULL, NULL };
    ctx_setup_full(&ctx, FALSE, FALSE, NULL, &TRUST_UI, nip5f_pre_daemon, &sock);
    test_nip5f_gating(&ctx, &sock);
    gboolean attested = ctx.attested;
    ctx_teardown(&ctx);
    g_unsetenv("NOSTR_SIGNER_ENDPOINT");
    remove_dir_now(sock.dir);
    g_free(sock.path); g_free(sock.dir);
    g_print("PASS nip5f gating (peer-credential principal%s, prompt + remember, ListGrants/"
            "RevokeGrant, deny, grants "
            "file, legacy ACL/app_id ignored, hang-up drops request)\n",
            attested ? " = D-Bus principal, shared grant" : "");
  }

  /* This process as the trusted browser bridge. */
  {
    Ctx ctx;
    const Trust bridge = { TRUE, TRUE, TRUE, NULL };
    ctx_setup_full(&ctx, FALSE, FALSE,
                   "[event]\nhttps://allowed.example|*=allow\nhttps://denied.example|*=deny\n"
                   "[get_public_key]\nhttps://allowed.example|*=allow\n",
                   &bridge, NULL, NULL);
    test_bridge_origins(&ctx);
    gboolean ran = ctx.attested;
    ctx_teardown(&ctx);
    if (ran) g_print("PASS bridge (origin grants, origin prompt + remember, non-origin app_id)\n");
  }

  /* Mutations by the approval UI (this process, attested on Linux: no
   * escape hatch needed; macOS cannot attest, so the hatch stays), relays
   * written. Exercises GetRelays and (best-effort) StoreKey/ClearKey. */
  {
    Ctx ctx;
#ifdef __APPLE__
    ctx_setup(&ctx, /*allow_mutations=*/TRUE, /*write_relays=*/TRUE);
#else
    ctx_setup(&ctx, /*allow_mutations=*/FALSE, /*write_relays=*/TRUE);
#endif
    test_get_relays_paths(&ctx, /*expect_ok=*/TRUE);
    g_usleep(600 * 1000); /* phase 1's StoreKey probe used this sender's mutation slot */
    gboolean created = try_create_profile_and_list(&ctx);
    if (created)
      g_print("PASS retired CreateProfile typed refusal (G09 F7)\n");
    g_usleep(600 * 1000); /* wait for rate limiter after CreateProfile */
    gboolean stored = try_store_and_clear_key(&ctx);
    if (!stored) {
      g_print("PARTIAL phase 2: libsecret unavailable, "
              "StoreKey/ClearKey round-trip skipped\n");
    }
    ctx_teardown(&ctx);
    g_print("PASS phase 2 (mutations, relays.conf%s)\n",
            stored ? ", StoreKey/ClearKey verified" : "");
  }

#ifdef NIP55L_TEST_HAVE_LIBSECRET
  run_identity_store_phase();
  run_phase3();
#else
  g_print("SKIP identity store phase and phase 3: built without libsecret\n");
#endif

  g_print("test_nip55l_dbus_contract: PASS\n");
  return 0;
}
