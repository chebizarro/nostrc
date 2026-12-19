/* SPDX-License-Identifier: MIT
 *
 * signet_config.h - Signet configuration model and loader.
 *
 * Load order:
 *   1. Defaults applied via signet_config_init()
 *   2. Config file loaded (GKeyFile INI/TOML-like format)
 *   3. SIGNET_-prefixed env vars override any field
 *
 * Required environment variables (Signet refuses to start without these):
 *   SIGNET_DB_KEY      - master key for SQLCipher (min 32 bytes, base64/hex)
 *   SIGNET_BUNKER_NSEC_FILE - file containing Signet's bunker identity nsec
 *
 * Optional env overrides:
 *   SIGNET_RELAYS         - comma-separated relay URLs
 *   SIGNET_LOG_LEVEL      - debug|info|warn|error
 *   SIGNET_DB_PATH        - SQLCipher database path
 *   SIGNET_HEALTH_PORT    - health endpoint port (0 to disable)
 *   SIGNET_AUDIT_PATH     - audit log path (empty = stdout)
 *   SIGNET_POLICY_PATH    - policy file path
 *   SIGNET_PROVISIONER_PUBKEYS - comma-separated hex pubkeys
 */

#ifndef SIGNET_SIGNET_CONFIG_H
#define SIGNET_SIGNET_CONFIG_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * SIGNET_MAX_STR:
 *
 * Maximum length of fixed-size configuration strings, including the trailing nul byte.
 *
 * Since: 1.0
 */
#define SIGNET_MAX_STR            256
/**
 * SIGNET_MAX_LISTEN_LEN:
 *
 * Maximum length of listen-address configuration strings.
 *
 * Since: 1.0
 */
#define SIGNET_MAX_LISTEN_LEN     128
/**
 * SIGNET_MAX_HEX_32:
 *
 * Number of hexadecimal characters in a 32-byte value.
 *
 * Since: 1.0
 */
#define SIGNET_MAX_HEX_32         64
/**
 * SIGNET_MAX_HEX_32_STRLEN:
 *
 * Buffer length for a 32-byte hex string plus trailing nul byte.
 *
 * Since: 1.0
 */
#define SIGNET_MAX_HEX_32_STRLEN  65 /* 64 hex + NUL */
/**
 * SIGNET_AAGUID_STRLEN:
 *
 * Buffer length for a UUID-formatted AAGUID plus trailing nul byte.
 *
 * Since: 1.0
 */
#define SIGNET_AAGUID_STRLEN      37 /* UUID string + NUL */

/**
 * SignetLogLevel:
 * @SIGNET_LOG_ERROR: signet log error
 * @SIGNET_LOG_WARN: signet log warn
 * @SIGNET_LOG_INFO: signet log info
 * @SIGNET_LOG_DEBUG: signet log debug
 *
 * Configured daemon log verbosity.
 *
 * Since: 1.0
 */
typedef enum {
  SIGNET_LOG_ERROR = 0,
  SIGNET_LOG_WARN  = 1,
  SIGNET_LOG_INFO  = 2,
  SIGNET_LOG_DEBUG = 3,
} SignetLogLevel;

/**
 * SignetConfig:
 * @log_level: log level value.
 * @health_port: 0 = disabled.
 * @db_path: path to the persistent database file.
 * @relays: relays value.
 * @n_relays: n relays value.
 * @remote_signer_pubkey_hex: remote signer pubkey hex value.
 * @remote_signer_secret_key_hex: remote signer secret key hex value.
 * @reconnect_interval_s: reconnect interval s value.
 * @provisioner_pubkeys: provisioner pubkeys value.
 * @n_provisioner_pubkeys: n provisioner pubkeys value.
 * @identity: identity value.
 * @policy_file_path: policy file path value.
 * @policy_default_decision: "deny" or "allow".
 * @allowed_kinds: allowed kinds value.
 * @n_allowed_kinds: n allowed kinds value.
 * @rate_limit_rpm: 0 = unlimited.
 * @replay_max_entries: replay max entries value.
 * @replay_ttl_seconds: replay ttl seconds value.
 * @replay_skew_seconds: replay skew seconds value.
 * @audit_path: audit path value.
 * @audit_stdout: audit stdout value.
 * @bootstrap_port: 0 = disabled (default).
 * @dbus_unix_enabled: system D-Bus (default false).
 * @dbus_tcp_enabled: TCP D-Bus (default false).
 * @dbus_tcp_port: default 47472.
 * @dbus_tcp_host: bind host (default 127.0.0.1).
 * @dbus_tcp_allow_credentials: permit secret-bearing Credentials replies over TCP (default false).
 * @fips_enabled: Enable the FIPS NIP-46 door (restart-only).
 * @fips_port: Mesh stream listener port (default 4846).
 * @fips_node_yaml: Absolute path to the node profile.
 * @fips_state_dir: Optional absolute path to node state.
 * @nip5l_enabled: NIP-5L socket (default false).
 * @nip5l_socket_path: nip5l socket path value.
 * @ssh_agent_enabled: SSH agent socket (default false).
 * @ssh_agent_socket_path: ssh agent socket path value.
 * @uid_map_uids: uid map uids value.
 * @uid_map_agents: uid map agents value.
 * @n_uid_map: n uid map value.
 * @passkeys_enabled: default false.
 * @passkeys_backend: passkeys backend value.
 * @passkeys_aaguid: passkeys aaguid value.
 * @passkeys_attestation: passkeys attestation value.
 * @passkeys_allow_headless_uv: passkeys allow headless uv value.
 * @passkeys_virtual_ctap: default false; Linux /dev/uhid only.
 * @passkeys_sync_key: passkeys sync key value.
 * @passkeys_sync_key_file: passkeys sync key file value.
 * @passkeys_sync_psk: passkeys sync psk value.
 * @passkeys_sync_psk_set: passkeys sync psk set value.
 *
 * Runtime configuration loaded from defaults, config file, and environment.
 *
 * Since: 1.0
 */
typedef struct {
  /* --- [backend_admission] --- Public immutable independent-authority pins.
   * Empty disables admission. Both are required when either is supplied. */
  char backend_authority_id[SIGNET_MAX_STR];
  char backend_operator_pubkey[SIGNET_MAX_STR];

  /* --- [server] --- */
  SignetLogLevel log_level;
  int health_port;                /* 0 = disabled */

  /* --- [store] --- */
  char db_path[SIGNET_MAX_STR];
  /* Master key injected via env: SIGNET_DB_KEY (required, no default) */

  /* --- [nostr] --- */
  char **relays;
  size_t n_relays;

  /* Bunker identity (derived from SIGNET_BUNKER_NSEC_FILE at startup). */
  char remote_signer_pubkey_hex[SIGNET_MAX_HEX_32_STRLEN];
  char remote_signer_secret_key_hex[SIGNET_MAX_HEX_32_STRLEN];

  uint32_t reconnect_interval_s;

  /* Pubkeys authorized to send management events (hex). */
  char **provisioner_pubkeys;
  size_t n_provisioner_pubkeys;

  /* Logical identity name (used to scope policy paths). */
  char identity[SIGNET_MAX_STR];

  /* --- [policy_defaults] --- */
  char policy_file_path[SIGNET_MAX_STR];
  char policy_default_decision[SIGNET_MAX_STR]; /* "deny" or "allow" */
  int *allowed_kinds;
  size_t n_allowed_kinds;
  uint32_t rate_limit_rpm;   /* 0 = unlimited */

  /* --- [replay] --- */
  size_t replay_max_entries;
  uint32_t replay_ttl_seconds;
  uint32_t replay_skew_seconds;

  /* --- [audit] --- */
  char audit_path[SIGNET_MAX_STR];
  bool audit_stdout;

  /* --- [bootstrap] --- */
  int bootstrap_port;
  bool bootstrap_require_tls;
  char **bootstrap_trusted_proxy_cidrs;
  size_t n_bootstrap_trusted_proxy_cidrs;              /* 0 = disabled (default) */

  /* --- [dbus] --- */
  bool dbus_unix_enabled;          /* system D-Bus (default false) */
  bool dbus_tcp_enabled;           /* TCP D-Bus (default false) */
  int  dbus_tcp_port;              /* default 47472 */
  char dbus_tcp_host[256];         /* default 127.0.0.1 */
  bool dbus_tcp_allow_credentials; /* default false */

  /* --- [fips] --- */
  bool fips_enabled;
  int fips_port;
  char fips_node_yaml[SIGNET_MAX_STR];
  char fips_state_dir[SIGNET_MAX_STR];

  /* --- [nip5l] --- */
  bool nip5l_enabled;              /* NIP-5L socket (default false) */
  char nip5l_socket_path[SIGNET_MAX_STR];

  /* --- [ssh_agent] --- */
  bool ssh_agent_enabled;          /* SSH agent socket (default false) */
  char ssh_agent_socket_path[SIGNET_MAX_STR];

  /* --- [uid_map] --- : SO_PEERCRED peer UID -> agent_id for local transports
   * (D-Bus Unix, SSH agent). Each [uid_map] entry is "<uid> = <agent_id>". */
  uint32_t *uid_map_uids;
  char **uid_map_agents;
  size_t n_uid_map;

  /* --- [passkeys] --- */
  bool passkeys_enabled;           /* default false */
  char passkeys_backend[SIGNET_MAX_STR];
  char passkeys_aaguid[SIGNET_AAGUID_STRLEN];
  char passkeys_attestation[SIGNET_MAX_STR];
  bool passkeys_allow_headless_uv;
  bool passkeys_virtual_ctap;      /* default false; Linux /dev/uhid only */
  char passkeys_sync_key[SIGNET_MAX_HEX_32_STRLEN];
  char passkeys_sync_key_file[SIGNET_MAX_STR];
  uint8_t passkeys_sync_psk[32];
  bool passkeys_sync_psk_set;
} SignetConfig;

/* Initialize cfg with safe defaults. */
/**
 * signet_config_init:
 * @cfg: (not nullable): configuration to use
 *
 * Initialize cfg with safe defaults.
 *
 * Since: 1.0
 */
void signet_config_init(SignetConfig *cfg);

/* Free heap allocations inside cfg and zero sensitive fields. Safe to call multiple times. */
/**
 * signet_config_clear:
 * @cfg: (nullable): configuration to use
 *
 * Free heap allocations inside cfg and zero sensitive fields. Safe to call multiple times.
 *
 * Since: 1.0
 */
void signet_config_clear(SignetConfig *cfg);

/* NULL/empty path selects defaults + env. Explicit unreadable/malformed files
 * fail; environment overrides are applied only after a valid file.
 * Returns 0 on success, -1 on failure. */
/**
 * signet_config_load:
 * @path: (nullable): filesystem path
 * @out_cfg: (out) (not nullable): return location for cfg
 *
 * NULL/empty path selects defaults + env. Explicit unreadable/malformed files
 * fail. Environment overrides are applied last. Returns 0 on success, -1 on failure.
 *
 * Returns: operation-specific status or value as documented by the function
 *
 * Since: 1.0
 */
int signet_config_load(const char *path, SignetConfig *out_cfg);

/* Validate that required fields are present. Returns 0 if valid, -1 if not.
 * On failure, writes a human-readable message to err_buf (if non-NULL). */
/**
 * signet_config_validate:
 * @cfg: (not nullable): configuration to use
 * @err_buf: (not nullable): err buf
 * @err_buf_len: length of @err_buf in bytes
 *
 * Validate that required fields are present. Returns 0 if valid, -1 if not. On failure, writes a human-readable message to err_buf (if non-NULL).
 *
 * Returns: operation-specific status or value as documented by the function
 *
 * Since: 1.0
 */
int signet_config_validate(const SignetConfig *cfg, char *err_buf, size_t err_buf_len);

/**
 * signet_config_write_provisioners:
 * @path: (not nullable): config file to rewrite
 * @pubkeys: (nullable) (array length=n_pubkeys): authorized provisioner pubkeys
 * @n_pubkeys: number of entries (0 writes an explicit empty list)
 * @err_buf: (nullable): human-readable failure message
 * @err_buf_len: length of @err_buf in bytes
 *
 * Write @pubkeys back into `[nostr] provisioner_pubkeys` of the config file at
 * @path, preserving every other key. Under decision D2 the config is the
 * desired state, so a runtime grant or revocation MUST be reflected here;
 * otherwise the next SIGHUP would read a stale list and resurrect authority
 * that was revoked at runtime. The replacement is atomic (temp file + fsync +
 * rename) so a crash can never leave a truncated authorization list on disk.
 *
 * Returns: 0 on success, -1 on failure
 *
 * Since: 1.2
 */
int signet_config_write_provisioners(const char *path,
                                     const char *const *pubkeys,
                                     size_t n_pubkeys,
                                     char *err_buf, size_t err_buf_len);

/**
 * signet_config_provisioners_from_env:
 *
 * Whether SIGNET_PROVISIONER_PUBKEYS is set. An env-sourced provisioner list
 * shadows the config file, so write-back cannot correct it and reconciliation
 * must treat it as older than any runtime revocation.
 *
 * Returns: %true when the environment override is present
 *
 * Since: 1.2
 */
bool signet_config_provisioners_from_env(void);

/**
 * signet_config_source_mtime:
 * @path: (nullable): filesystem path
 *
 * Modification time of the config file, or 0 when it is absent/unreadable.
 *
 * Returns: unix seconds, or 0
 *
 * Since: 1.2
 */
int64_t signet_config_source_mtime(const char *path);

#ifdef __cplusplus
}
#endif

#endif /* SIGNET_SIGNET_CONFIG_H */
