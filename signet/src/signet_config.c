/* SPDX-License-Identifier: MIT
 *
 * signet_config.c - Signet configuration loader.
 *
 * Load order: defaults → GKeyFile (INI/TOML-like) → env var overrides.
 * Secrets are ONLY loaded from env vars; never from config files.
 */

#include "http_listen.h"
#include "replay_cache_private.h"
#include "secret_input.h"
#include <sodium.h>
#include "signet/signet_config.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

#include <fcntl.h>
#include <unistd.h>

#include <glib.h>
#include <glib/gstdio.h>

/* libnostr: nsec decode + pubkey derivation */
#include <nostr-keys.h>
#include <nostr/nip19/nip19.h>
#include <secure_buf.h>

/* ------------------------------ helpers ---------------------------------- */

static void signet_free_strv(char **v, size_t n) {
  if (!v) return;
  for (size_t i = 0; i < n; i++) free(v[i]);
  free(v);
}

static void signet_free_intv(int *v) {
  free(v);
}

/* Parse a comma/semicolon separated string into a string array.
 * Also handles GKeyFile-style "val1;val2;val3" lists. */
static char **signet_parse_csv(const char *raw, size_t *out_count) {
  *out_count = 0;
  if (!raw || !raw[0]) return NULL;

  gchar **parts = g_strsplit_set(raw, ",;", -1);
  if (!parts) return NULL;

  /* Count non-empty parts */
  size_t count = 0;
  for (int i = 0; parts[i]; i++) {
    g_strstrip(parts[i]);
    /* Strip surrounding quotes */
    size_t len = strlen(parts[i]);
    if (len >= 2 && parts[i][0] == '"' && parts[i][len-1] == '"') {
      parts[i][len-1] = '\0';
      memmove(parts[i], parts[i]+1, len-1);
    }
    if (parts[i][0]) count++;
  }

  if (count == 0) {
    g_strfreev(parts);
    return NULL;
  }

  char **result = (char **)calloc(count, sizeof(char *));
  if (!result) {
    g_strfreev(parts);
    return NULL;
  }

  size_t j = 0;
  for (int i = 0; parts[i] && j < count; i++) {
    if (parts[i][0]) {
      result[j++] = strdup(parts[i]);
    }
  }

  g_strfreev(parts);
  *out_count = count;
  return result;
}

/* Parse a comma-separated list of integers. */
static int *signet_parse_int_csv(const char *raw, size_t *out_count) {
  *out_count = 0;
  if (!raw || !raw[0]) return NULL;

  gchar **parts = g_strsplit_set(raw, ",;", -1);
  if (!parts) return NULL;

  /* Count valid integers */
  size_t count = 0;
  for (int i = 0; parts[i]; i++) {
    g_strstrip(parts[i]);
    if (parts[i][0]) count++;
  }

  if (count == 0) {
    g_strfreev(parts);
    return NULL;
  }

  int *result = (int *)calloc(count, sizeof(int));
  if (!result) {
    g_strfreev(parts);
    return NULL;
  }

  size_t j = 0;
  for (int i = 0; parts[i] && j < count; i++) {
    g_strstrip(parts[i]);
    if (!parts[i][0]) continue;
    char *end = NULL;
    long v = strtol(parts[i], &end, 10);
    if (end && *end == '\0') {
      result[j++] = (int)v;
    }
  }

  g_strfreev(parts);
  *out_count = j;
  if (j == 0) { free(result); return NULL; }
  return result;
}

static SignetLogLevel signet_parse_log_level(const char *s) {
  if (!s) return SIGNET_LOG_INFO;
  if (g_ascii_strcasecmp(s, "debug") == 0) return SIGNET_LOG_DEBUG;
  if (g_ascii_strcasecmp(s, "warn") == 0) return SIGNET_LOG_WARN;
  if (g_ascii_strcasecmp(s, "error") == 0) return SIGNET_LOG_ERROR;
  return SIGNET_LOG_INFO;
}

static int signet_parse_port(const char *raw) {
  if (!raw || !raw[0]) return -1;
  errno = 0;
  char *end = NULL;
  long value = strtol(raw, &end, 10);
  if (errno != 0 || end == raw || *end != '\0' || value < 0 || value > 65535)
    return -1;
  return (int)value;
}

/* Safe strncpy that always NUL-terminates. */
static void signet_strlcpy(char *dst, const char *src, size_t dst_sz) {
  if (!dst || dst_sz == 0) return;
  if (!src) { dst[0] = '\0'; return; }
  size_t len = strlen(src);
  if (len >= dst_sz) len = dst_sz - 1;
  memcpy(dst, src, len);
  dst[len] = '\0';
}

/* ----------------------------- hex helpers -------------------------------- */

static void signet_bytes_to_hex(const uint8_t *in, size_t in_len, char *out, size_t out_sz) {
  static const char hex[] = "0123456789abcdef";
  if (!in || !out || out_sz < (in_len * 2 + 1)) { if (out && out_sz) out[0] = '\0'; return; }
  for (size_t i = 0; i < in_len; i++) {
    out[i*2]   = hex[(in[i] >> 4) & 0xF];
    out[i*2+1] = hex[in[i] & 0xF];
  }
  out[in_len * 2] = '\0';
}

static bool signet_is_hex(const char *s, size_t expected_len) {
  if (!s) return false;
  for (size_t i = 0; i < expected_len; i++) {
    char c = s[i];
    bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    if (!ok) return false;
  }
  return s[expected_len] == '\0';
}

static int signet_hex_nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + c - 'a';
  if (c >= 'A' && c <= 'F') return 10 + c - 'A';
  return -1;
}

static bool signet_hex_to_bytes32(const char *hex, uint8_t out[32]) {
  if (!signet_is_hex(hex, 64) || !out) return false;
  for (size_t i = 0; i < 32; i++) {
    int hi = signet_hex_nibble(hex[i * 2]);
    int lo = signet_hex_nibble(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = (uint8_t)((hi << 4) | lo);
  }
  return true;
}

static bool signet_config_encrypted_required(void) {
  const char *v = g_getenv("SIGNET_REQUIRE_ENCRYPTED_DB");
  return v && (!g_ascii_strcasecmp(v, "true") || !strcmp(v, "1") ||
               !g_ascii_strcasecmp(v, "yes") || !g_ascii_strcasecmp(v, "on"));
}

static int signet_config_resolve_passkey_psk(SignetConfig *cfg) {
  if (!cfg) return -1;
  cfg->passkeys_sync_psk_set = false;
  secure_wipe(cfg->passkeys_sync_psk, sizeof(cfg->passkeys_sync_psk));
  if (cfg->passkeys_sync_key[0] &&
      (signet_config_encrypted_required() || cfg->passkeys_sync_key_file[0])) return -1;

  char *contents = NULL;
  const char *candidate = cfg->passkeys_sync_key;
  if (cfg->passkeys_sync_key_file[0]) {
    if (signet_secret_input_file(cfg->passkeys_sync_key_file, &contents) != 0) return -1;
    candidate = contents;
  }
  int rc = 0;
  if (candidate[0]) {
    if (strlen(candidate) != 64 || !signet_hex_to_bytes32(candidate, cfg->passkeys_sync_psk)) rc = -1;
    else cfg->passkeys_sync_psk_set = true;
  }
  sodium_free(contents);
  return rc;
}

/* ------------------------------ init/clear -------------------------------- */

void signet_config_init(SignetConfig *cfg) {
  if (!cfg) return;

  memset(cfg, 0, sizeof(*cfg));

  cfg->log_level = SIGNET_LOG_INFO;
  cfg->health_port = 8080;
  g_strlcpy(cfg->dbus_tcp_host, "127.0.0.1", sizeof(cfg->dbus_tcp_host));
  cfg->bootstrap_require_tls = true;
  cfg->bootstrap_trusted_proxy_cidrs = signet_parse_csv("127.0.0.0/8,::1/128", &cfg->n_bootstrap_trusted_proxy_cidrs);

  signet_strlcpy(cfg->db_path, "/data/signet.db", sizeof(cfg->db_path));

  cfg->reconnect_interval_s = 30;

  signet_strlcpy(cfg->identity, "default", sizeof(cfg->identity));

  signet_strlcpy(cfg->policy_file_path, "", sizeof(cfg->policy_file_path));
  signet_strlcpy(cfg->policy_default_decision, "deny", sizeof(cfg->policy_default_decision));
  cfg->rate_limit_rpm = 0;

  cfg->replay_max_entries = 50000;
  cfg->replay_ttl_seconds = 600;
  cfg->replay_skew_seconds = 120;
  cfg->fips_port = 4846;

  signet_strlcpy(cfg->audit_path, "", sizeof(cfg->audit_path));
  cfg->audit_stdout = true;

  cfg->passkeys_enabled = false;
  signet_strlcpy(cfg->passkeys_backend, "software-openssl", sizeof(cfg->passkeys_backend));
  signet_strlcpy(cfg->passkeys_aaguid, "80c64041-9927-4901-957f-e0032db96bee", sizeof(cfg->passkeys_aaguid));
  signet_strlcpy(cfg->passkeys_attestation, "none", sizeof(cfg->passkeys_attestation));
  cfg->passkeys_allow_headless_uv = false;
  cfg->passkeys_virtual_ctap = false;
}

void signet_config_clear(SignetConfig *cfg) {
  if (!cfg) return;

  signet_free_strv(cfg->relays, cfg->n_relays);
  cfg->relays = NULL;
  cfg->n_relays = 0;

  signet_free_strv(cfg->provisioner_pubkeys, cfg->n_provisioner_pubkeys);
  cfg->provisioner_pubkeys = NULL;
  cfg->n_provisioner_pubkeys = 0;

  signet_free_intv(cfg->allowed_kinds);
  cfg->allowed_kinds = NULL;
  cfg->n_allowed_kinds = 0;

  signet_free_strv(cfg->uid_map_agents, cfg->n_uid_map);
  cfg->uid_map_agents = NULL;
  g_free(cfg->uid_map_uids);
  cfg->uid_map_uids = NULL;
  cfg->n_uid_map = 0;

  signet_free_strv(cfg->bootstrap_trusted_proxy_cidrs, cfg->n_bootstrap_trusted_proxy_cidrs);

  /* Wipe sensitive fields. */
  secure_wipe(cfg->remote_signer_secret_key_hex, sizeof(cfg->remote_signer_secret_key_hex));
  secure_wipe(cfg->passkeys_sync_key, sizeof(cfg->passkeys_sync_key));
  secure_wipe(cfg->passkeys_sync_psk, sizeof(cfg->passkeys_sync_psk));

  memset(cfg, 0, sizeof(*cfg));
}

/* ----------------------------- file loader -------------------------------- */

/* SG-06 (security review 2026-11-29): operational bounds for replay settings;
 * negative INI integers previously wrapped into huge unsigned limits. */
#define SIGNET_REPLAY_MAX_ENTRIES_LIMIT (4 * 1024 * 1024)
#define SIGNET_REPLAY_MAX_TTL_SECONDS   (31 * 24 * 60 * 60)

static int signet_config_get_bounded_int(GKeyFile *kf, const char *group,
                                         const char *key, int min, int max,
                                         int *out) {
  GError *err = NULL;
  gint n = g_key_file_get_integer(kf, group, key, &err);
  if (err || n < min || n > max) {
    g_clear_error(&err);
    return -1;
  }
  *out = n;
  return 0;
}

static bool signet_config_fips_path(GKeyFile *kf, const char *key,
                                    bool required, char *out, size_t size) {
  if (!g_key_file_has_key(kf, "fips", key, NULL)) return !required;
  g_autofree char *path = g_key_file_get_string(kf, "fips", key, NULL);
  return path && ((!required && !*path) || g_path_is_absolute(path)) &&
         g_strlcpy(out, path, size) < size;
}

static int signet_config_load_fips(GKeyFile *kf, SignetConfig *cfg) {
  if (g_key_file_has_key(kf, "fips", "enabled", NULL)) {
    g_autofree char *value = g_key_file_get_string(kf, "fips", "enabled", NULL);
    if (g_strcmp0(value, "true") == 0) cfg->fips_enabled = true;
    else if (g_strcmp0(value, "false") != 0) return -1;
  }
  if (g_key_file_has_key(kf, "fips", "port", NULL) &&
      signet_config_get_bounded_int(kf, "fips", "port", 1, 65535,
                                    &cfg->fips_port) != 0) return -1;
  return signet_config_fips_path(kf, "node_yaml", cfg->fips_enabled,
                                cfg->fips_node_yaml, sizeof(cfg->fips_node_yaml)) &&
         signet_config_fips_path(kf, "state_dir", false,
                                cfg->fips_state_dir, sizeof(cfg->fips_state_dir))
      ? 0 : -1;
}

static int signet_config_load_keyfile(GKeyFile *kf, SignetConfig *cfg) {
  gchar *val = NULL;

  val = g_key_file_get_string(kf, "backend_admission", "authority_id", NULL);
  if (val) { signet_strlcpy(cfg->backend_authority_id, val, sizeof(cfg->backend_authority_id)); g_free(val); }
  val = g_key_file_get_string(kf, "backend_admission", "operator_pubkey", NULL);
  if (val) { signet_strlcpy(cfg->backend_operator_pubkey, val, sizeof(cfg->backend_operator_pubkey)); g_free(val); }

  /* [server] */
  val = g_key_file_get_string(kf, "server", "log_level", NULL);
  if (val) { cfg->log_level = signet_parse_log_level(val); g_free(val); }

  if (g_key_file_has_key(kf, "server", "health_port", NULL)) {
    cfg->health_port = g_key_file_get_integer(kf, "server", "health_port", NULL);
  }

  /* [store] */
  val = g_key_file_get_string(kf, "store", "db_path", NULL);
  if (val) { signet_strlcpy(cfg->db_path, val, sizeof(cfg->db_path)); g_free(val); }

  /* [nostr] */
  val = g_key_file_get_string(kf, "nostr", "relays", NULL);
  if (val) {
    signet_free_strv(cfg->relays, cfg->n_relays);
    cfg->relays = signet_parse_csv(val, &cfg->n_relays);
    g_free(val);
  }

  if (g_key_file_has_key(kf, "nostr", "reconnect_interval_s", NULL)) {
    static gsize warned = 0;
    if (g_once_init_enter(&warned)) {
      g_once_init_leave(&warned, 1);
      g_warning("[nostr] reconnect_interval_s is deprecated and ignored; reconnect uses libnostr backoff");
    }
  }

  val = g_key_file_get_string(kf, "nostr", "provisioner_pubkeys", NULL);
  if (val) {
    signet_free_strv(cfg->provisioner_pubkeys, cfg->n_provisioner_pubkeys);
    cfg->provisioner_pubkeys = signet_parse_csv(val, &cfg->n_provisioner_pubkeys);
    g_free(val);
  }

  val = g_key_file_get_string(kf, "nostr", "identity", NULL);
  if (val) { signet_strlcpy(cfg->identity, val, sizeof(cfg->identity)); g_free(val); }

  /* Bunker pubkey (npub or 64-hex): lets clients such as signetctl address the
   * bunker without its private key. When SIGNET_BUNKER_NSEC_FILE is set for
   * the daemon, the derived pubkey below overrides this. */
  val = g_key_file_get_string(kf, "nostr", "bunker_pubkey", NULL);
  if (val) {
    if (g_ascii_strncasecmp(val, "npub1", 5) == 0) {
      uint8_t pk[32];
      if (nostr_nip19_decode_npub(val, pk) == 0)
        signet_bytes_to_hex(pk, 32, cfg->remote_signer_pubkey_hex,
                            sizeof(cfg->remote_signer_pubkey_hex));
    } else if (signet_is_hex(val, 64)) {
      signet_strlcpy(cfg->remote_signer_pubkey_hex, val,
                      sizeof(cfg->remote_signer_pubkey_hex));
    }
    g_free(val);
  }

  /* [policy_defaults] */
  val = g_key_file_get_string(kf, "policy_defaults", "default_decision", NULL);
  if (val) { signet_strlcpy(cfg->policy_default_decision, val, sizeof(cfg->policy_default_decision)); g_free(val); }

  val = g_key_file_get_string(kf, "policy_defaults", "policy_file", NULL);
  if (val) { signet_strlcpy(cfg->policy_file_path, val, sizeof(cfg->policy_file_path)); g_free(val); }

  val = g_key_file_get_string(kf, "policy_defaults", "allowed_kinds", NULL);
  if (val) {
    signet_free_intv(cfg->allowed_kinds);
    cfg->allowed_kinds = signet_parse_int_csv(val, &cfg->n_allowed_kinds);
    g_free(val);
  }

  if (g_key_file_has_key(kf, "policy_defaults", "rate_limit_rpm", NULL)) {
    cfg->rate_limit_rpm = (uint32_t)g_key_file_get_integer(kf, "policy_defaults", "rate_limit_rpm", NULL);
  }

  /* [replay] — validated: negative values must not wrap into huge unsigned
   * limits, and absurd values are rejected (SG-06). */
  int rv;
  if (g_key_file_has_key(kf, "replay", "max_entries", NULL)) {
    if (signet_config_get_bounded_int(kf, "replay", "max_entries",
                                      1, SIGNET_REPLAY_MAX_ENTRIES_LIMIT, &rv) != 0)
      return -1;
    cfg->replay_max_entries = (size_t)rv;
  }
  if (g_key_file_has_key(kf, "replay", "ttl_seconds", NULL)) {
    if (signet_config_get_bounded_int(kf, "replay", "ttl_seconds",
                                      1, SIGNET_REPLAY_MAX_TTL_SECONDS, &rv) != 0)
      return -1;
    cfg->replay_ttl_seconds = (uint32_t)rv;
  }
  if (g_key_file_has_key(kf, "replay", "skew_seconds", NULL)) {
    if (signet_config_get_bounded_int(kf, "replay", "skew_seconds",
                                      0, SIGNET_REPLAY_MAX_SKEW_SECONDS, &rv) != 0)
      return -1;
    cfg->replay_skew_seconds = (uint32_t)rv;
  }

  /* [audit] */
  val = g_key_file_get_string(kf, "audit", "path", NULL);
  if (val) { signet_strlcpy(cfg->audit_path, val, sizeof(cfg->audit_path)); g_free(val); }

  if (g_key_file_has_key(kf, "audit", "stdout", NULL))
    cfg->audit_stdout = g_key_file_get_boolean(kf, "audit", "stdout", NULL);

  /* [bootstrap] */
  if (g_key_file_has_key(kf, "bootstrap", "port", NULL))
    cfg->bootstrap_port = g_key_file_get_integer(kf, "bootstrap", "port", NULL);

  if (g_key_file_has_key(kf, "bootstrap", "require_tls", NULL))
    cfg->bootstrap_require_tls = g_key_file_get_boolean(kf, "bootstrap", "require_tls", NULL);
  val = g_key_file_get_string(kf, "bootstrap", "trusted_proxy_cidrs", NULL);
  if (val) {
    signet_free_strv(cfg->bootstrap_trusted_proxy_cidrs, cfg->n_bootstrap_trusted_proxy_cidrs);
    cfg->bootstrap_trusted_proxy_cidrs = signet_parse_csv(val, &cfg->n_bootstrap_trusted_proxy_cidrs);
    g_free(val);
  }

  /* [dbus] */
  if (g_key_file_has_key(kf, "dbus", "unix_enabled", NULL))
    cfg->dbus_unix_enabled = g_key_file_get_boolean(kf, "dbus", "unix_enabled", NULL);
  if (g_key_file_has_key(kf, "dbus", "tcp_enabled", NULL))
    cfg->dbus_tcp_enabled = g_key_file_get_boolean(kf, "dbus", "tcp_enabled", NULL);
  if (g_key_file_has_key(kf, "dbus", "tcp_port", NULL))
    cfg->dbus_tcp_port = g_key_file_get_integer(kf, "dbus", "tcp_port", NULL);
  else
    cfg->dbus_tcp_port = 47472;
  val = g_key_file_get_string(kf, "dbus", "tcp_host", NULL);
  if (val) {
    if (g_strlcpy(cfg->dbus_tcp_host, val, sizeof(cfg->dbus_tcp_host)) >= sizeof(cfg->dbus_tcp_host))
      cfg->dbus_tcp_host[0] = '\0'; /* Reject rather than bind a truncated host. */
    g_free(val);
  }
  if (g_key_file_has_key(kf, "dbus", "tcp_allow_credentials", NULL))
    cfg->dbus_tcp_allow_credentials = g_key_file_get_boolean(kf, "dbus", "tcp_allow_credentials", NULL);

  /* [nip5l] */
  if (g_key_file_has_key(kf, "nip5l", "enabled", NULL))
    cfg->nip5l_enabled = g_key_file_get_boolean(kf, "nip5l", "enabled", NULL);
  val = g_key_file_get_string(kf, "nip5l", "socket_path", NULL);
  if (val) { signet_strlcpy(cfg->nip5l_socket_path, val, sizeof(cfg->nip5l_socket_path)); g_free(val); }

  /* [ssh_agent] */
  if (g_key_file_has_key(kf, "ssh_agent", "enabled", NULL))
    cfg->ssh_agent_enabled = g_key_file_get_boolean(kf, "ssh_agent", "enabled", NULL);
  val = g_key_file_get_string(kf, "ssh_agent", "socket_path", NULL);
  if (val) { signet_strlcpy(cfg->ssh_agent_socket_path, val, sizeof(cfg->ssh_agent_socket_path)); g_free(val); }

  /* [uid_map] : "<uid> = <agent_id>" entries mapping SO_PEERCRED peer UIDs to
   * agent identities for the local D-Bus Unix and SSH agent transports. */
  if (g_key_file_has_group(kf, "uid_map")) {
    gsize nkeys = 0;
    gchar **keys = g_key_file_get_keys(kf, "uid_map", &nkeys, NULL);
    if (keys && nkeys > 0) {
      cfg->uid_map_uids = (uint32_t *)g_malloc0(sizeof(uint32_t) * nkeys);
      cfg->uid_map_agents = (char **)g_malloc0(sizeof(char *) * (nkeys + 1));
      size_t count = 0;
      for (gsize i = 0; i < nkeys; i++) {
        gchar *agent = g_key_file_get_string(kf, "uid_map", keys[i], NULL);
        if (!agent || !agent[0]) { g_free(agent); continue; }
        char *endp = NULL;
        unsigned long uid = strtoul(keys[i], &endp, 10);
        if (endp && *endp == '\0') {
          cfg->uid_map_uids[count] = (uint32_t)uid;
          cfg->uid_map_agents[count] = g_strstrip(agent); /* ownership moves */
          count++;
        } else {
          g_free(agent);
        }
      }
      cfg->n_uid_map = count;
    }
    if (keys) g_strfreev(keys);
  }

  /* [passkeys] */
  if (g_key_file_has_key(kf, "passkeys", "enabled", NULL))
    cfg->passkeys_enabled = g_key_file_get_boolean(kf, "passkeys", "enabled", NULL);
  val = g_key_file_get_string(kf, "passkeys", "backend", NULL);
  if (val) { signet_strlcpy(cfg->passkeys_backend, val, sizeof(cfg->passkeys_backend)); g_free(val); }
  val = g_key_file_get_string(kf, "passkeys", "aaguid", NULL);
  if (val) { signet_strlcpy(cfg->passkeys_aaguid, val, sizeof(cfg->passkeys_aaguid)); g_free(val); }
  val = g_key_file_get_string(kf, "passkeys", "attestation", NULL);
  if (val) { signet_strlcpy(cfg->passkeys_attestation, val, sizeof(cfg->passkeys_attestation)); g_free(val); }
  if (g_key_file_has_key(kf, "passkeys", "allow_headless_uv", NULL))
    cfg->passkeys_allow_headless_uv = g_key_file_get_boolean(kf, "passkeys", "allow_headless_uv", NULL);
  if (g_key_file_has_key(kf, "passkeys", "virtual_ctap", NULL))
    cfg->passkeys_virtual_ctap = g_key_file_get_boolean(kf, "passkeys", "virtual_ctap", NULL);
  val = g_key_file_get_string(kf, "passkeys", "sync_key", NULL);
  if (val) { signet_strlcpy(cfg->passkeys_sync_key, val, sizeof(cfg->passkeys_sync_key)); g_free(val); }
  val = g_key_file_get_string(kf, "passkeys", "sync_key_file", NULL);
  if (val) { signet_strlcpy(cfg->passkeys_sync_key_file, val, sizeof(cfg->passkeys_sync_key_file)); g_free(val); }
  return 0;
}

/* -------------------------- env var overrides ----------------------------- */

static int signet_config_apply_env(SignetConfig *cfg) {
  const char *val = NULL;

  val = g_getenv("SIGNET_BOOTSTRAP_REQUIRE_TLS");
  if (val) {
    if (g_ascii_strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 ||
        g_ascii_strcasecmp(val, "yes") == 0 || g_ascii_strcasecmp(val, "on") == 0)
      cfg->bootstrap_require_tls = true;
    else if (g_ascii_strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 ||
             g_ascii_strcasecmp(val, "no") == 0 || g_ascii_strcasecmp(val, "off") == 0)
      cfg->bootstrap_require_tls = false;
    else return -1;
  }
  val = g_getenv("SIGNET_BOOTSTRAP_TRUSTED_PROXY_CIDRS");
  if (val) {
    signet_free_strv(cfg->bootstrap_trusted_proxy_cidrs, cfg->n_bootstrap_trusted_proxy_cidrs);
    cfg->bootstrap_trusted_proxy_cidrs = signet_parse_csv(val, &cfg->n_bootstrap_trusted_proxy_cidrs);
  }

  val = g_getenv("SIGNET_BACKEND_AUTHORITY_ID");
  if (val) signet_strlcpy(cfg->backend_authority_id, val, sizeof(cfg->backend_authority_id));
  val = g_getenv("SIGNET_BACKEND_OPERATOR_PUBKEY");
  if (val) signet_strlcpy(cfg->backend_operator_pubkey, val, sizeof(cfg->backend_operator_pubkey));

  /* Non-secret overrides */
  val = g_getenv("SIGNET_LOG_LEVEL");
  if (val) cfg->log_level = signet_parse_log_level(val);

  val = g_getenv("SIGNET_HEALTH_PORT");
  if (val) cfg->health_port = signet_parse_port(val);

  val = g_getenv("SIGNET_DB_PATH");
  if (val) signet_strlcpy(cfg->db_path, val, sizeof(cfg->db_path));

  val = g_getenv("SIGNET_RELAYS");
  if (val) {
    signet_free_strv(cfg->relays, cfg->n_relays);
    cfg->relays = signet_parse_csv(val, &cfg->n_relays);
  }

  val = g_getenv("SIGNET_POLICY_PATH");
  if (val) signet_strlcpy(cfg->policy_file_path, val, sizeof(cfg->policy_file_path));

  val = g_getenv("SIGNET_AUDIT_PATH");
  if (val) signet_strlcpy(cfg->audit_path, val, sizeof(cfg->audit_path));

  val = g_getenv("SIGNET_PROVISIONER_PUBKEYS");
  if (val) {
    signet_free_strv(cfg->provisioner_pubkeys, cfg->n_provisioner_pubkeys);
    cfg->provisioner_pubkeys = signet_parse_csv(val, &cfg->n_provisioner_pubkeys);
  }

  /* Private keys are file-backed only. Refuse the legacy value-bearing
   * environment variable without ever parsing or logging its contents. */
  val = g_getenv("SIGNET_BUNKER_NSEC");
  if (val && val[0]) {
    g_critical("[signet] SIGNET_BUNKER_NSEC is no longer accepted; mount the "
               "secret and set SIGNET_BUNKER_NSEC_FILE instead");
    signet_config_clear(cfg);
    return -1;
  }

  const char *bunker_nsec_file = g_getenv("SIGNET_BUNKER_NSEC_FILE");
  gchar *bunker_nsec = NULL;
  if (bunker_nsec_file && bunker_nsec_file[0]) {
    if (signet_secret_input_file(bunker_nsec_file, &bunker_nsec) != 0) {
      g_critical("[signet] cannot read protected SIGNET_BUNKER_NSEC_FILE");
      return -1;
    }
    val = bunker_nsec;
    if (g_ascii_strncasecmp(val, "nsec1", 5) == 0) {
      uint8_t sk[32] = {0};
      if (nostr_nip19_decode_nsec(val, sk) == 0) {
        signet_bytes_to_hex(sk, 32, cfg->remote_signer_secret_key_hex,
                            sizeof(cfg->remote_signer_secret_key_hex));
      }
      secure_wipe(sk, sizeof(sk));
    } else if (signet_is_hex(val, 64)) {
      signet_strlcpy(cfg->remote_signer_secret_key_hex, val,
                     sizeof(cfg->remote_signer_secret_key_hex));
    }

    if (cfg->remote_signer_secret_key_hex[0]) {
      char *pub = nostr_key_get_public(cfg->remote_signer_secret_key_hex);
      if (pub) {
        signet_strlcpy(cfg->remote_signer_pubkey_hex, pub,
                       sizeof(cfg->remote_signer_pubkey_hex));
        free(pub);
      }
    }
    sodium_free(bunker_nsec);
  }

  /* SIGNET_BUNKER_PUBKEY (npub or 64-hex): address the bunker without its nsec.
   * Only fills when no pubkey was derived from SIGNET_BUNKER_NSEC_FILE. */
  val = g_getenv("SIGNET_BUNKER_PUBKEY");
  if (val && val[0] && !cfg->remote_signer_pubkey_hex[0]) {
    if (g_ascii_strncasecmp(val, "npub1", 5) == 0) {
      uint8_t pk[32];
      if (nostr_nip19_decode_npub(val, pk) == 0)
        signet_bytes_to_hex(pk, 32, cfg->remote_signer_pubkey_hex,
                            sizeof(cfg->remote_signer_pubkey_hex));
    } else if (signet_is_hex(val, 64)) {
      signet_strlcpy(cfg->remote_signer_pubkey_hex, val,
                      sizeof(cfg->remote_signer_pubkey_hex));
    }
  }

  /* SIGNET_DB_KEY is read at SQLCipher open time, not stored in config struct. */

  /* v2 transport overrides */
  val = g_getenv("SIGNET_BOOTSTRAP_PORT");
  if (val) cfg->bootstrap_port = signet_parse_port(val);

  val = g_getenv("SIGNET_DBUS_UNIX");
  if (val) cfg->dbus_unix_enabled = (atoi(val) != 0 || g_ascii_strcasecmp(val, "true") == 0);

  val = g_getenv("SIGNET_DBUS_TCP");
  if (val) cfg->dbus_tcp_enabled = (atoi(val) != 0 || g_ascii_strcasecmp(val, "true") == 0);

  val = g_getenv("SIGNET_DBUS_TCP_PORT");
  if (val) cfg->dbus_tcp_port = signet_parse_port(val);

  val = g_getenv("SIGNET_DBUS_TCP_HOST");
  if (val && g_strlcpy(cfg->dbus_tcp_host, val, sizeof(cfg->dbus_tcp_host)) >= sizeof(cfg->dbus_tcp_host))
    cfg->dbus_tcp_host[0] = '\0';

  val = g_getenv("SIGNET_NIP5L");
  if (val) cfg->nip5l_enabled = (atoi(val) != 0 || g_ascii_strcasecmp(val, "true") == 0);

  val = g_getenv("SIGNET_NIP5L_SOCKET");
  if (val) signet_strlcpy(cfg->nip5l_socket_path, val, sizeof(cfg->nip5l_socket_path));

  val = g_getenv("SIGNET_SSH_AGENT");
  if (val) cfg->ssh_agent_enabled = (atoi(val) != 0 || g_ascii_strcasecmp(val, "true") == 0);

  val = g_getenv("SIGNET_SSH_AGENT_SOCKET");
  if (val) signet_strlcpy(cfg->ssh_agent_socket_path, val, sizeof(cfg->ssh_agent_socket_path));

  val = g_getenv("SIGNET_PASSKEYS_ENABLED");
  if (val) cfg->passkeys_enabled = (atoi(val) != 0 || g_ascii_strcasecmp(val, "true") == 0);
  val = g_getenv("SIGNET_PASSKEYS_BACKEND");
  if (val) signet_strlcpy(cfg->passkeys_backend, val, sizeof(cfg->passkeys_backend));
  val = g_getenv("SIGNET_PASSKEYS_AAGUID");
  if (val) signet_strlcpy(cfg->passkeys_aaguid, val, sizeof(cfg->passkeys_aaguid));
  val = g_getenv("SIGNET_PASSKEYS_ATTESTATION");
  if (val) signet_strlcpy(cfg->passkeys_attestation, val, sizeof(cfg->passkeys_attestation));
  val = g_getenv("SIGNET_PASSKEYS_ALLOW_HEADLESS_UV");
  if (val) cfg->passkeys_allow_headless_uv = (atoi(val) != 0 || g_ascii_strcasecmp(val, "true") == 0);
  val = g_getenv("SIGNET_PASSKEYS_VIRTUAL_CTAP");
  if (val) cfg->passkeys_virtual_ctap = (atoi(val) != 0 || g_ascii_strcasecmp(val, "true") == 0);
  val = g_getenv("SIGNET_PASSKEYS_SYNC_KEY");
  if (val) signet_strlcpy(cfg->passkeys_sync_key, val, sizeof(cfg->passkeys_sync_key));
  val = g_getenv("SIGNET_PASSKEYS_SYNC_KEY_FILE");
  if (val) signet_strlcpy(cfg->passkeys_sync_key_file, val, sizeof(cfg->passkeys_sync_key_file));
  return 0;
}

/* ------------------------------ public API -------------------------------- */

int signet_config_load(const char *path, SignetConfig *out_cfg) {
  if (!out_cfg) return -1;

  signet_config_init(out_cfg);

  /* Load config file if specified and exists. */
  if (path && path[0]) {
    GKeyFile *kf = g_key_file_new();
    GError *err = NULL;

    if (g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, &err)) {
      if (g_key_file_has_key(kf, "bootstrap", "require_tls", NULL)) {
        (void)g_key_file_get_boolean(kf, "bootstrap", "require_tls", &err);
        if (err) {
          g_printerr("signet: cannot load config '%s' (invalid bootstrap TLS boolean)\n", path);
          g_clear_error(&err);
          g_key_file_free(kf);
          signet_config_clear(out_cfg);
          return -1;
        }
      }
      if (signet_config_load_fips(kf, out_cfg) != 0) {
        g_printerr("signet: invalid [fips] settings\n");
        g_key_file_free(kf);
        signet_config_clear(out_cfg);
        return -1;
      }
      if (signet_config_load_keyfile(kf, out_cfg) != 0) {
        g_printerr("signet: cannot load config '%s' (out-of-range replay setting)\n", path);
        g_key_file_free(kf);
        signet_config_clear(out_cfg);
        return -1;
      }
    } else {
      /* Never print GKeyFile's parse error: it can contain secret values. */
      g_printerr("signet: cannot load config '%s' (%s)\n", path,
                 err && err->domain == G_KEY_FILE_ERROR ? "invalid INI" : "unreadable file");
      g_clear_error(&err);
      g_key_file_free(kf);
      signet_config_clear(out_cfg);
      return -1;
    }

    g_key_file_free(kf);
  }

  /* Environment variables always override. */
  if (signet_config_apply_env(out_cfg) != 0) {
    signet_config_clear(out_cfg);
    return -1;
  }
  if (path && path[0] && signet_config_provisioners_from_env()) {
    const char *required = g_getenv("SIGNET_REQUIRE_ENCRYPTED_DB");
    if (required && (g_ascii_strcasecmp(required, "true") == 0 || strcmp(required, "1") == 0 ||
                     g_ascii_strcasecmp(required, "yes") == 0 || g_ascii_strcasecmp(required, "on") == 0))
      g_warning("SIGNET_PROVISIONER_PUBKEYS overrides the config file and prevents D2 write-back convergence");
  }
  for (size_t i = 0; i < out_cfg->n_bootstrap_trusted_proxy_cidrs; i++) {
    SignetHttpCidr mask;
    if (signet_http_cidr_parse(out_cfg->bootstrap_trusted_proxy_cidrs[i], &mask)) {
      g_printerr("signet: invalid bootstrap trusted proxy CIDR\n");
      signet_config_clear(out_cfg);
      return -1;
    }
  }
  if ((out_cfg->backend_authority_id[0] || out_cfg->backend_operator_pubkey[0]) &&
      (!g_regex_match_simple("^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$", out_cfg->backend_authority_id, 0, 0) ||
       !g_regex_match_simple("^[0-9a-f]{64}$", out_cfg->backend_operator_pubkey, 0, 0))) {
    g_printerr("signet: backend admission requires canonical authority_id and operator_pubkey pins\n");
    signet_config_clear(out_cfg);
    return -1;
  }
  if (signet_config_resolve_passkey_psk(out_cfg) != 0) {
    g_printerr("signet: invalid or unprotected passkey sync key input\n");
    signet_config_clear(out_cfg);
    return -1;
  }

  return 0;
}

bool signet_config_provisioners_from_env(void) {
  const char *val = g_getenv("SIGNET_PROVISIONER_PUBKEYS");
  return val != NULL;
}

int64_t signet_config_source_mtime(const char *path) {
  if (!path || !path[0]) return 0;
  GStatBuf st;
  if (g_stat(path, &st) != 0) return 0;
  return (int64_t)st.st_mtime;
}

int signet_config_write_provisioners(const char *path,
                                     const char *const *pubkeys,
                                     size_t n_pubkeys,
                                     char *err_buf, size_t err_buf_len) {
  if (err_buf && err_buf_len) err_buf[0] = '\0';
  if (!path || !path[0]) {
    if (err_buf && err_buf_len)
      snprintf(err_buf, err_buf_len, "no config file path configured");
    return -1;
  }

  GKeyFile *kf = g_key_file_new();
  if (!kf) {
    if (err_buf && err_buf_len) snprintf(err_buf, err_buf_len, "out of memory");
    return -1;
  }

  /* Load the existing file so unrelated keys and sections survive the
   * rewrite. A missing file is fine — we author a minimal one. */
  GError *err = NULL;
  if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_KEEP_COMMENTS |
                                          G_KEY_FILE_KEEP_TRANSLATIONS,
                                 &err)) {
    if (err && !g_error_matches(err, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
      if (err_buf && err_buf_len)
        snprintf(err_buf, err_buf_len, "cannot parse %s: %s", path, err->message);
      g_error_free(err);
      g_key_file_free(kf);
      return -1;
    }
    g_clear_error(&err);
  }

  if (n_pubkeys == 0) {
    /* An empty authorized set must be represented explicitly, otherwise the
     * key's absence would be read as "no config opinion" on the next load. */
    g_key_file_set_string(kf, "nostr", "provisioner_pubkeys", "");
  } else {
    GString *joined = g_string_new(NULL);
    for (size_t i = 0; i < n_pubkeys; i++) {
      if (!pubkeys[i] || !pubkeys[i][0]) continue;
      if (joined->len > 0) g_string_append_c(joined, ',');
      g_string_append(joined, pubkeys[i]);
    }
    g_key_file_set_string(kf, "nostr", "provisioner_pubkeys", joined->str);
    g_string_free(joined, TRUE);
  }

  gsize len = 0;
  gchar *data = g_key_file_to_data(kf, &len, &err);
  g_key_file_free(kf);
  if (!data) {
    if (err_buf && err_buf_len)
      snprintf(err_buf, err_buf_len, "serialize failed: %s",
               err ? err->message : "unknown");
    if (err) g_error_free(err);
    return -1;
  }

  /* Preserve the operator's file mode; only fall back to 0600 for a file we
   * are creating. Silently tightening permissions on an existing config could
   * break a deployment where another account reads it. */
  mode_t mode = 0600;
  {
    GStatBuf st;
    if (g_stat(path, &st) == 0) mode = (mode_t)(st.st_mode & 0777);
  }

  /* Atomic replace: write a sibling temp file, fsync, rename. A crash mid
   * write must never leave a truncated authorization list on disk. */
  gchar *tmp_path = g_strdup_printf("%s.signet-tmp", path);
  int rc = -1;
  int fd = g_open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (fd < 0) {
    if (err_buf && err_buf_len)
      snprintf(err_buf, err_buf_len, "cannot create %s: %s", tmp_path,
               g_strerror(errno));
    goto done;
  }

  {
    const char *p = data;
    gsize remaining = len;
    bool write_ok = true;
    while (remaining > 0) {
      ssize_t w = write(fd, p, remaining);
      if (w < 0) {
        if (errno == EINTR) continue;
        write_ok = false;
        break;
      }
      p += w;
      remaining -= (gsize)w;
    }
    if (!write_ok || fsync(fd) != 0) {
      if (err_buf && err_buf_len)
        snprintf(err_buf, err_buf_len, "write failed: %s", g_strerror(errno));
      close(fd);
      g_unlink(tmp_path);
      goto done;
    }
    close(fd);
  }

  /* g_open honours umask, so set the intended mode explicitly. */
  (void)g_chmod(tmp_path, mode);

  if (g_rename(tmp_path, path) != 0) {
    if (err_buf && err_buf_len)
      snprintf(err_buf, err_buf_len, "rename onto %s failed: %s", path,
               g_strerror(errno));
    g_unlink(tmp_path);
    goto done;
  }
  rc = 0;

done:
  g_free(tmp_path);
  g_free(data);
  return rc;
}

int signet_config_validate(const SignetConfig *cfg, char *err_buf, size_t err_buf_len) {
  if (!cfg) {
    if (err_buf && err_buf_len > 0)
      snprintf(err_buf, err_buf_len, "config is NULL");
    return -1;
  }

  if (cfg->health_port < 0 || cfg->health_port > 65535) {
    if (err_buf && err_buf_len > 0)
      snprintf(err_buf, err_buf_len, "health_port must be in range 0..65535");
    return -1;
  }
  if (cfg->bootstrap_port < 0 || cfg->bootstrap_port > 65535) {
    if (err_buf && err_buf_len > 0)
      snprintf(err_buf, err_buf_len, "bootstrap port must be in range 0..65535");
    return -1;
  }
  if (cfg->dbus_tcp_port < 0 || cfg->dbus_tcp_port > 65535) {
    if (err_buf && err_buf_len > 0)
      snprintf(err_buf, err_buf_len, "D-Bus TCP port must be in range 0..65535");
    return -1;
  }

  if (cfg->dbus_tcp_enabled && !cfg->dbus_tcp_host[0]) {
    if (err_buf && err_buf_len > 0)
      snprintf(err_buf, err_buf_len, "D-Bus TCP host must be nonempty and at most 255 bytes");
    return -1;
  }

  /* A valid bunker key file must have been provided. */
  if (!cfg->remote_signer_secret_key_hex[0]) {
    if (err_buf && err_buf_len > 0)
      snprintf(err_buf, err_buf_len, "SIGNET_BUNKER_NSEC_FILE not set or invalid");
    return -1;
  }

  /* At least one relay required. */
  if (cfg->n_relays == 0) {
    if (err_buf && err_buf_len > 0)
      snprintf(err_buf, err_buf_len, "no relays configured (set [nostr] relays or SIGNET_RELAYS)");
    return -1;
  }

  if (signet_config_encrypted_required()) {
    for (size_t i = 0; i < cfg->n_relays; ++i) {
      if (!cfg->relays[i] || !g_str_has_prefix(cfg->relays[i], "wss://") || !cfg->relays[i][6]) {
        if (err_buf && err_buf_len > 0)
          snprintf(err_buf, err_buf_len, "encrypted production mode requires wss:// relays");
        return -1;
      }
    }
  }

  /* DB path must be non-empty. */
  if (!cfg->db_path[0]) {
    if (err_buf && err_buf_len > 0)
      snprintf(err_buf, err_buf_len, "db_path is empty");
    return -1;
  }

  if (cfg->passkeys_virtual_ctap && !cfg->passkeys_enabled) {
    if (err_buf && err_buf_len > 0)
      snprintf(err_buf, err_buf_len, "passkeys virtual_ctap requires passkeys enabled");
    return -1;
  }

  if (cfg->passkeys_enabled) {
    if (strcmp(cfg->passkeys_backend, "software-openssl") != 0) {
      if (err_buf && err_buf_len > 0)
        snprintf(err_buf, err_buf_len, "unsupported passkeys backend: %s", cfg->passkeys_backend);
      return -1;
    }
    if (strcmp(cfg->passkeys_attestation, "none") != 0) {
      if (err_buf && err_buf_len > 0)
        snprintf(err_buf, err_buf_len, "unsupported passkeys attestation: %s", cfg->passkeys_attestation);
      return -1;
    }
    if (!cfg->passkeys_sync_psk_set) {
      if (err_buf && err_buf_len > 0)
        snprintf(err_buf, err_buf_len, "passkeys enabled but sync_key/sync_key_file is missing or not 64 hex chars");
      return -1;
    }
  }

  return 0;
}
