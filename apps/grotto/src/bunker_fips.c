#include "bunker_fips.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <keys.h>
#include <nostr-utils.h>
#include <nostrc-profile-guard.h>
#include <secure_buf.h>
#include <nostr/nip19/nip19.h>
#include <nostr/nip46/nip46_bunker.h>

#define YAML_LIMIT (256 * 1024)
#define KEY_LIMIT 4096

struct GrottoBunkerFips {
  GMainContext *context;
  gchar *yaml_path, *key_path, *state_dir;
  guint16 port;
  GThread *worker;
  GMutex mutex;
  GCond shutdown;
  gboolean exiting;
  GSource *ready;
  fips_node *node;
  gchar npub[FIPS_NPUB_MAX];
  gint diagnostics_logged;
  /* Owner-only; live listener borrows the current wrapper's session. */
  NostrNip46Session *session;
  NostrNip46FipsListener *listener;
  gboolean failed;
};

/* Read at most limit + 1 bytes from the validated fd, not the pathname.
 * O_NONBLOCK keeps a special file from stalling open before fstat rejects it. */
static gboolean read_profile(const gchar *path, gboolean key_file, char *buf, gsize limit, gsize *len) {
  if (nostrc_profile_guard_refuses_path(path)) return FALSE;
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | (key_file ? O_NOFOLLOW : 0));
  if (fd < 0) return FALSE;
  struct stat st;
  gboolean ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
      st.st_size > 0 && (guint64)st.st_size <= limit &&
      (!key_file || (st.st_uid == geteuid() && !(st.st_mode & 077)));
  *len = 0;
  while (ok) {
    ssize_t n = read(fd, buf + *len, limit + 1 - *len);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) { ok = n == 0; break; }
    *len += n;
    if (*len > limit) ok = FALSE;
  }
  close(fd);
  if (!ok || !*len || memchr(buf, 0, *len)) return FALSE;
  buf[*len] = 0;
  return TRUE;
}

static gboolean load_key(const gchar *path, guint8 key[32]) {
  char buf[KEY_LIMIT + 1];
  gsize len;
  gboolean ok = read_profile(path, TRUE, buf, KEY_LIMIT, &len);
  if (ok) {
    if (buf[len - 1] == '\n') {
      len--;
      if (len && buf[len - 1] == '\r') len--;
    }
    buf[len] = 0;
    ok = !memchr(buf, '\n', len) && !memchr(buf, '\r', len) &&
        (len == 64 ? nostr_hex2bin(key, buf, 32) :
         len == 63 && nostr_nip19_decode_nsec(buf, key) == 0);
  }
  secure_wipe(buf, sizeof buf);
  if (!ok) return FALSE;
  char *hex = nostr_bin2hex(key, 32);
  if (!hex) return FALSE;
  char *pubkey = nostr_key_get_public(hex);
  secure_wipe(hex, 64);
  free(hex);
  ok = pubkey != NULL;
  free(pubkey);
  return ok;
}

static void node_log(void *data, fips_log_level level, const char *module, const char *message) {
  GrottoBunkerFips *fips = data;
  (void)module; (void)message;
  /* Library diagnostic text may contain YAML, paths or full identities. */
  if (level <= FIPS_LOG_WARN && g_atomic_int_compare_and_exchange(&fips->diagnostics_logged, 0, 1))
    g_warning("Grotto FIPS node reported a warning or error (details withheld)");
}

static int start_node(GrottoBunkerFips *fips, fips_node **node) {
  if (fips_node_abi_version() < 6) return ENOTSUP;
  if (fips->state_dir && nostrc_profile_guard_refuses_path(fips->state_dir)) return EACCES;
  g_autofree char *yaml = g_malloc(YAML_LIMIT + 1);
  gsize len;
  guint8 key[32] = {0};
  fips_node_config *config = NULL;
  int rc = EINVAL;
  if (read_profile(fips->yaml_path, FALSE, yaml, YAML_LIMIT, &len) && load_key(fips->key_path, key)) {
    rc = fips_node_config_new(&config);
    if (!rc) rc = fips_node_config_set_yaml(config, yaml, len);
    if (!rc) rc = fips_node_config_set_secret_key(config, key);
    if (!rc && fips->state_dir) rc = fips_node_config_set_state_dir(config, fips->state_dir);
    if (!rc) rc = fips_node_config_set_log(config, node_log, fips, FIPS_LOG_WARN);
  }
  secure_wipe(yaml, YAML_LIMIT + 1);
  secure_wipe(key, sizeof key);
  if (!rc) rc = fips_node_create(config, node, NULL, 0);
  fips_node_config_free(config);
  if (!rc) rc = fips_node_start(*node);
  return rc;
}

static NostrNip46FipsAdmission ingress(const char *event, size_t len, const char *peer,
                                       NostrNip46ReplySink *sink, void *session) {
  (void)peer;
  return nostr_nip46_bunker_ingest_event(session, event, len, sink) == NOSTR_NIP46_INGRESS_ADMITTED
      ? NOSTR_NIP46_FIPS_ADMITTED_DEFERRED : NOSTR_NIP46_FIPS_NOT_FOR_US;
}

static void open_listener(GrottoBunkerFips *fips, fips_node *node) {
  if (!fips->session || !node || fips->listener || fips->failed) return;
  int rc = nostr_nip46_fips_listener_start(node, fips->port, ingress, fips->session, &fips->listener);
  if (rc) {
    fips->failed = TRUE;
    g_warning("Grotto FIPS listener failed (%d); relay bunker unchanged", rc);
  } else {
    g_message("Grotto FIPS listener started (%.8s port %u; reachability not verified)",
              fips->npub, fips->port);
  }
}

static gboolean node_ready(gpointer data) {
  GrottoBunkerFips *fips = data;
  g_mutex_lock(&fips->mutex);
  fips_node *node = fips->node;
  g_clear_pointer(&fips->ready, g_source_unref);
  g_mutex_unlock(&fips->mutex);
  open_listener(fips, node);
  return G_SOURCE_REMOVE;
}

static gpointer node_worker(gpointer data) {
  GrottoBunkerFips *fips = data;
  fips_node *node = NULL;
  int rc = start_node(fips, &node);
  fips_node_status status;
  if (!rc) rc = fips_node_status_get(node, &status);
  if (!rc && !status.npub[0]) rc = EINVAL;
  if (rc) {
    g_warning("Grotto FIPS profile or node startup failed (%d); relay bunker unchanged", rc);
  } else {
    g_mutex_lock(&fips->mutex);
    if (!fips->exiting) {
      fips->node = node;
      g_strlcpy(fips->npub, status.npub, sizeof fips->npub);
      fips->ready = g_idle_source_new();
      g_source_set_callback(fips->ready, node_ready, fips, NULL);
      g_source_attach(fips->ready, fips->context);
      while (!fips->exiting) g_cond_wait(&fips->shutdown, &fips->mutex);
    }
    g_mutex_unlock(&fips->mutex);
  }
  if (node) fips_node_stop(node, FIPS_NODE_STOP_IMMEDIATE);
  fips_node_destroy(node);
  return NULL;
}

GrottoBunkerFips *grotto_bunker_fips_new(GMainContext *context) {
  const gchar *enabled = g_getenv("GROTTO_FIPS_ENABLED");
  if (!enabled || !strcmp(enabled, "0")) return NULL;
  const gchar *port_text = g_getenv("GROTTO_FIPS_PORT");
  guint64 port = 4846;
  const gchar *yaml = g_getenv("GROTTO_FIPS_NODE_YAML");
  const gchar *key = g_getenv("GROTTO_FIPS_NSEC_FILE");
  const gchar *state = g_getenv("GROTTO_FIPS_STATE_DIR");
  if (strcmp(enabled, "1") ||
      (port_text && (strspn(port_text, "0123456789") != strlen(port_text) ||
                     !g_ascii_string_to_unsigned(port_text, 10, 1, 65535, &port, NULL))) ||
      !yaml || !g_path_is_absolute(yaml) || !key || !g_path_is_absolute(key) ||
      (state && !g_path_is_absolute(state))) {
    g_warning("Grotto FIPS environment invalid; relay bunker unchanged");
    return NULL;
  }
  GrottoBunkerFips *fips = g_new0(GrottoBunkerFips, 1);
  fips->context = g_main_context_ref(context);
  fips->port = port;
  fips->yaml_path = g_strdup(yaml);
  fips->key_path = g_strdup(key);
  fips->state_dir = g_strdup(state);
  g_mutex_init(&fips->mutex);
  g_cond_init(&fips->shutdown);
  return fips;
}

void grotto_bunker_fips_start(GrottoBunkerFips *fips, NostrNip46Session *session) {
  if (!fips || fips->failed) return;
  fips->session = session;
  if (!fips->worker) {
    fips->worker = g_thread_try_new("grotto-fips", node_worker, fips, NULL);
    if (!fips->worker) {
      fips->failed = TRUE;
      g_warning("Grotto FIPS worker unavailable; relay bunker unchanged");
    }
    return;
  }
  g_mutex_lock(&fips->mutex);
  fips_node *node = fips->node;
  g_mutex_unlock(&fips->mutex);
  open_listener(fips, node);
}

void grotto_bunker_fips_stop(GrottoBunkerFips *fips) {
  if (!fips) return;
  g_clear_pointer(&fips->listener, nostr_nip46_fips_listener_free);
  fips->session = NULL;
}

void grotto_bunker_fips_free(GrottoBunkerFips *fips) {
  if (!fips) return;
  grotto_bunker_fips_stop(fips);
  g_mutex_lock(&fips->mutex);
  fips->exiting = TRUE;
  g_cond_signal(&fips->shutdown);
  g_mutex_unlock(&fips->mutex);
  if (fips->worker) g_thread_join(fips->worker);
  if (fips->ready) { g_source_destroy(fips->ready); g_source_unref(fips->ready); }
  g_cond_clear(&fips->shutdown);
  g_mutex_clear(&fips->mutex);
  g_main_context_unref(fips->context);
  g_free(fips->yaml_path);
  g_free(fips->key_path);
  g_free(fips->state_dir);
  g_free(fips);
}

gboolean grotto_bunker_fips_endpoint(GrottoBunkerFips *fips, NostrNip46FipsEndpoint *endpoint) {
  if (!fips || !fips->listener) return FALSE;
  g_strlcpy(endpoint->node_npub, fips->npub, sizeof endpoint->node_npub);
  endpoint->port = fips->port;
  return TRUE;
}
