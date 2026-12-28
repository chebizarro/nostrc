/* SPDX-License-Identifier: MIT
 *
 * store.c - SQLCipher-backed persistent store for Signet.
 *
 * SQLCipher provides transparent AES-256-CBC encryption of the entire
 * database. On top of that, individual secret keys are envelope-encrypted
 * using libsodium's crypto_secretbox_easy (XSalsa20-Poly1305) with a
 * data-encryption key derived via BLAKE2b (crypto_generichash) and
 * domain separation from the master key.
 */

/*
 * Dual key-management architecture:
 *
 * 1) SQLCipher layer (PRAGMA key = master key) encrypts the full database.
 * 2) Envelope layer encrypts each agent nsec with a DEK derived from the same
 *    master key using BLAKE2b plus a fixed domain string.
 *
 * Tradeoff: both layers depend on the same master secret, so compromise of
 * SIGNET_DB_KEY compromises both. The envelope layer still adds value for
 * defense-in-depth against SQLCipher bypass or partial data exposure paths.
 */

#include "signet/store.h"
#include "signet/backend_admission.h"
#include "store_passkeys_schema.h"
#include "store_connect_private.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>   /* link()/fsync() for crash-safe migration swap */
#include <fcntl.h>    /* open() for fsync of file + parent directory */

#include <glib.h>
#include <glib/gstdio.h>  /* g_lstat for backup/restore alias guards */
#include <sqlite3.h>

/* libnostr secure memory */
#include <secure_buf.h>

/* libsodium for envelope encryption + DEK derivation */
#include <sodium.h>

#define SIGNET_NSEC_LEN          32
#define SIGNET_NONCE_LEN         crypto_secretbox_NONCEBYTES   /* 24 */
#define SIGNET_CIPHERTEXT_EXTRA  crypto_secretbox_MACBYTES     /* 16 */
#define SIGNET_DEK_LEN           crypto_secretbox_KEYBYTES     /* 32 */

/* Domain-separation string for deriving the data-encryption key. */
static const char SIGNET_DEK_DOMAIN[] = "signet-agent-nsec-v1";

struct SignetStore {
  sqlite3 *db;
  uint8_t dek[SIGNET_DEK_LEN];  /* derived data-encryption key (mlock'd) */
  bool open;
  bool encrypted;              /* true if SQLCipher is active for this db */
};

/* Detect whether SQLCipher is actually driving this connection. On plain
 * SQLite, `PRAGMA cipher_version` is an unknown pragma that yields no row; on
 * SQLCipher it returns a non-empty version string. */
static bool signet_store_detect_sqlcipher(sqlite3 *db) {
  sqlite3_stmt *st = NULL;
  bool has_cipher = false;
  if (sqlite3_prepare_v2(db, "PRAGMA cipher_version;", -1, &st, NULL) == SQLITE_OK) {
    if (sqlite3_step(st) == SQLITE_ROW) {
      const unsigned char *v = sqlite3_column_text(st, 0);
      if (v && v[0]) has_cipher = true;
    }
    sqlite3_finalize(st);
  }
  return has_cipher;
}

static bool signet_env_truthy(const char *name) {
  const char *v = getenv(name);
  return v && (strcmp(v, "1") == 0 ||
               g_ascii_strcasecmp(v, "true") == 0 ||
               g_ascii_strcasecmp(v, "yes") == 0 ||
               g_ascii_strcasecmp(v, "on") == 0);
}

static bool signet_env_falsey(const char *name) {
  const char *v = getenv(name);
  return v && (strcmp(v, "0") == 0 ||
               g_ascii_strcasecmp(v, "false") == 0 ||
               g_ascii_strcasecmp(v, "no") == 0 ||
               g_ascii_strcasecmp(v, "off") == 0);
}

/* True if the file at `path` is a LEGACY plaintext SQLite database, detected by
 * the 16-byte "SQLite format 3\0" magic header. SQLCipher databases encrypt the
 * header too, so they do not match; empty/absent files do not match either. */
static bool signet_file_is_plain_sqlite(const char *path) {
  static const char kMagic[16] = "SQLite format 3";  /* 15 chars + implicit NUL = 16 */
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  char hdr[16];
  size_t n = fread(hdr, 1, sizeof(hdr), f);
  fclose(f);
  return n == sizeof(hdr) && memcmp(hdr, kMagic, sizeof(hdr)) == 0;
}

/* True if this build's sqlite3 is actually SQLCipher (checked against a throwaway
 * in-memory database so the real file is never touched). */
static bool signet_sqlcipher_available(void) {
  sqlite3 *mem = NULL;
  if (sqlite3_open(":memory:", &mem) != SQLITE_OK) {
    if (mem) sqlite3_close(mem);
    return false;
  }
  bool ok = signet_store_detect_sqlcipher(mem);
  sqlite3_close(mem);
  return ok;
}

/* fsync a file path (best-effort durability). */
static void signet_fsync_file(const char *path) {
  int fd = open(path, O_RDONLY);
  if (fd >= 0) { (void)fsync(fd); (void)close(fd); }
}

/* fsync the directory containing `path` so a rename/create is durable. */
static void signet_fsync_parent_dir(const char *path) {
  char *dup = g_strdup(path);
  if (!dup) return;
  char *slash = strrchr(dup, '/');
  const char *dir;
  if (!slash) dir = ".";
  else if (slash == dup) dir = "/";
  else { *slash = '\0'; dir = dup; }
  int fd = open(dir, O_RDONLY);
  if (fd >= 0) { (void)fsync(fd); (void)close(fd); }
  g_free(dup);
}

/* Byte-copy src to dst (crash-safe backup fallback when hard links are
 * unavailable). Returns 0 on success, -1 on error. */
static int signet_copy_file(const char *src, const char *dst) {
  FILE *in = fopen(src, "rb");
  if (!in) return -1;
  FILE *out = fopen(dst, "wb");
  if (!out) { fclose(in); return -1; }
  char buf[65536];
  size_t n;
  int rc = 0;
  while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
    if (fwrite(buf, 1, n, out) != n) { rc = -1; break; }
  }
  if (ferror(in)) rc = -1;
  if (fflush(out) != 0) rc = -1;
  fclose(in);
  if (fclose(out) != 0) rc = -1;
  return rc;
}

/* Never hard-link plaintext custody into a potentially public backup inode. */
static int signet_copy_plaintext_backup(const char *src, const char *dst) {
  int in = open(src, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (in < 0) return -1;
  int out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (out < 0) { close(in); return -1; }
  char buf[65536];
  int rc = 0;
  for (;;) {
    ssize_t n = read(in, buf, sizeof(buf));
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) { rc = -1; break; }
    if (!n) break;
    ssize_t at = 0;
    while (at < n) {
      ssize_t wrote = write(out, buf + at, (size_t)(n - at));
      if (wrote < 0 && errno == EINTR) continue;
      if (wrote <= 0) { rc = -1; break; }
      at += wrote;
    }
    if (rc) break;
  }
  sodium_memzero(buf, sizeof(buf));
  if (fsync(out) != 0) rc = -1;
  close(in);
  if (close(out) != 0) rc = -1;
  if (rc) unlink(dst);
  return rc;
}

/* Migrate a plaintext SQLite database in place to a SQLCipher-encrypted one.
 *
 * Uses the canonical SQLCipher recipe: acquire an EXCLUSIVE lock on the
 * plaintext DB (no key), fold WAL into the main file, ATTACH a fresh keyed
 * database, sqlcipher_export() the schema+data into it, verify+fsync it, then
 * atomically swap it into place while keeping a plaintext backup. Stale plaintext
 * WAL/-shm sidecars are removed BEFORE the swap. On any failure the original
 * file is left intact and the function returns non-zero.
 *
 * NOTE: migration is expected to run offline / at daemon startup (single
 * writer). The exclusive lock aborts the migration rather than risk losing a
 * concurrent writer's data.
 *
 * Returns 0 on success, -1 on error. */
static int signet_store_do_migrate(const char *db_path, const char *master_key) {
  int result = -1;
  sqlite3 *src = NULL;
  bool attached = false;
  char *tmp_path = sqlite3_mprintf("%s.sqlcipher-migrating", db_path);
  char *bak_path = sqlite3_mprintf("%s.plaintext-backup", db_path);
  if (!tmp_path || !bak_path) goto done;

  remove(tmp_path); /* clear any leftover from a previous aborted run */

  /* Open the plaintext source with no key. */
  if (sqlite3_open(db_path, &src) != SQLITE_OK || !src) goto done;

  /* Take an EXCLUSIVE lock for the whole migration so no other process can
   * write to the legacy DB between export and swap (which would silently lose
   * those writes). Abort if the lock cannot be acquired. */
  (void)sqlite3_busy_timeout(src, 5000);
  if (sqlite3_exec(src, "PRAGMA locking_mode=EXCLUSIVE;", NULL, NULL, NULL) != SQLITE_OK)
    goto done;
  if (sqlite3_exec(src, "BEGIN IMMEDIATE; COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
    g_warning("[signet] could not acquire exclusive lock on '%s' for migration "
              "(another process using it?). Aborting.", db_path);
    goto done;
  }

  /* Fold any WAL contents into the main file so the export sees all data, and
   * drop to a rollback journal so no plaintext -wal survives. */
  if (sqlite3_exec(src, "PRAGMA wal_checkpoint(TRUNCATE);", NULL, NULL, NULL) != SQLITE_OK)
    goto done;
  (void)sqlite3_exec(src, "PRAGMA journal_mode=DELETE;", NULL, NULL, NULL);

  /* Sanity check: it must read as a plaintext SQLite database. */
  if (sqlite3_exec(src, "SELECT count(*) FROM sqlite_master;", NULL, NULL, NULL) != SQLITE_OK)
    goto done;

  /* ATTACH a new encrypted database and copy everything into it. */
  {
    char *attach = sqlite3_mprintf("ATTACH DATABASE %Q AS encrypted KEY '%q';",
                                   tmp_path, master_key);
    int arc = attach ? sqlite3_exec(src, attach, NULL, NULL, NULL) : SQLITE_ERROR;
    if (attach) { sodium_memzero(attach, strlen(attach)); sqlite3_free(attach); }
    if (arc != SQLITE_OK) goto done;
    attached = true;
  }

  if (sqlite3_exec(src, "SELECT sqlcipher_export('encrypted');", NULL, NULL, NULL) != SQLITE_OK)
    goto done;
  (void)sqlite3_exec(src, "DETACH DATABASE encrypted;", NULL, NULL, NULL);
  attached = false;
  sqlite3_close(src);
  src = NULL;

  /* Verify the new encrypted database opens with the key and is readable. */
  {
    sqlite3 *chk = NULL;
    bool okenc = false;
    if (sqlite3_open(tmp_path, &chk) == SQLITE_OK && chk) {
      char *kp = sqlite3_mprintf("PRAGMA key = '%q';", master_key);
      if (kp) {
        (void)sqlite3_exec(chk, kp, NULL, NULL, NULL);
        sodium_memzero(kp, strlen(kp));
        sqlite3_free(kp);
      }
      okenc = signet_store_detect_sqlcipher(chk) &&
              sqlite3_exec(chk, "SELECT count(*) FROM sqlite_master;", NULL, NULL, NULL) == SQLITE_OK;
    }
    if (chk) sqlite3_close(chk);
    if (!okenc) goto done;
  }

  /* Flush the encrypted database to disk before swapping. */
  signet_fsync_file(tmp_path);

  /* Keep a private, exclusively created recovery copy. Existing files (also
   * symlinks) require owner intervention, never unlink or overwrite them. */
  if (signet_copy_plaintext_backup(db_path, bak_path) != 0) goto done;
  signet_fsync_file(bak_path);

  /* Remove stale plaintext WAL/-shm sidecars BEFORE the swap so the encrypted
   * DB can never be paired with plaintext sidecars. */
  { char *w = sqlite3_mprintf("%s-wal", db_path); if (w) { remove(w); sqlite3_free(w); }
    char *s = sqlite3_mprintf("%s-shm", db_path); if (s) { remove(s); sqlite3_free(s); } }

  /* Atomically replace the plaintext DB with the encrypted one. rename() keeps
   * db_path present at all times; the backup name retains the plaintext copy. */
  if (rename(tmp_path, db_path) != 0) { remove(bak_path); goto done; }
  signet_fsync_parent_dir(db_path);

  result = 0;
done:
  if (attached && src) (void)sqlite3_exec(src, "DETACH DATABASE encrypted;", NULL, NULL, NULL);
  if (src) sqlite3_close(src);
  if (result != 0 && tmp_path) remove(tmp_path); /* never leave a partial temp */
  sqlite3_free(tmp_path);
  sqlite3_free(bak_path);
  return result;
}

/* ------------------------------ helpers ---------------------------------- */

static int signet_hex_decode(const char *hex, uint8_t *out, size_t out_len) {
  size_t hex_len = strlen(hex);
  if (hex_len != out_len * 2) return -1;
  for (size_t i = 0; i < out_len; i++) {
    unsigned int byte;
    if (sscanf(hex + i * 2, "%2x", &byte) != 1) return -1;
    out[i] = (uint8_t)byte;
  }
  return 0;
}

/* Derive the data-encryption key from master_key via BLAKE2b
 * (crypto_generichash) with domain separation.
 * master_key can be hex (64 chars) or raw bytes. */
static bool signet_derive_dek(const char *master_key, uint8_t dek[SIGNET_DEK_LEN]) {
  if (!master_key || !master_key[0]) return false;

  uint8_t ikm[64]; /* up to 64 bytes of key material */
  size_t ikm_len = 0;

  /* Try hex decode first */
  size_t mk_len = strlen(master_key);
  if (mk_len == 64 || mk_len == 128) {
    /* Could be hex for 32 or 64 bytes */
    if (signet_hex_decode(master_key, ikm, mk_len / 2) == 0) {
      ikm_len = mk_len / 2;
    }
  }

  /* Then try base64 (the documented SIGNET_DB_KEY format: a base64-encoded
   * 32-byte key). Accept a decoded length of exactly 32 or 64 bytes. */
  if (ikm_len == 0) {
    unsigned char dec[64];
    size_t dec_len = 0;
    if (sodium_base642bin(dec, sizeof(dec), master_key, mk_len,
                          NULL, &dec_len, NULL,
                          sodium_base64_VARIANT_ORIGINAL) == 0 &&
        (dec_len == 32 || dec_len == 64)) {
      memcpy(ikm, dec, dec_len);
      ikm_len = dec_len;
    }
    sodium_memzero(dec, sizeof(dec));
  }

  /* Fall back to raw bytes (treat the key as an ASCII passphrase). */
  if (ikm_len == 0) {
    ikm_len = mk_len > sizeof(ikm) ? sizeof(ikm) : mk_len;
    memcpy(ikm, master_key, ikm_len);
  }

  if (ikm_len < 32) {
    sodium_memzero(ikm, sizeof(ikm));
    return false; /* insufficient entropy */
  }

  /* BLAKE2b KDF with domain separation.
   * crypto_generichash outputs the DEK from (key=master_key,
   * input=SIGNET_DEK_DOMAIN). */
  if (crypto_generichash(dek, SIGNET_DEK_LEN,
                         (const uint8_t *)SIGNET_DEK_DOMAIN, strlen(SIGNET_DEK_DOMAIN),
                         ikm, ikm_len) != 0) {
    sodium_memzero(ikm, sizeof(ikm));
    return false;
  }

  sodium_memzero(ikm, sizeof(ikm));
  return true;
}

/* ------------------------------ schema ----------------------------------- */

static bool signet_store_has_column(sqlite3 *db,
                                    const char *table,
                                    const char *column) {
  if (!db || !table || !column) return false;
  char *sql = sqlite3_mprintf("PRAGMA table_info(%Q);", table);
  if (!sql) return false;
  sqlite3_stmt *stmt = NULL;
  bool found = false;
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
    while (sqlite3_step(stmt) == SQLITE_ROW) {
      const char *name = (const char *)sqlite3_column_text(stmt, 1);
      if (name && strcmp(name, column) == 0) {
        found = true;
        break;
      }
    }
  }
  sqlite3_finalize(stmt);
  sqlite3_free(sql);
  return found;
}

static bool signet_store_add_column(sqlite3 *db,
                                    const char *table,
                                    const char *column,
                                    const char *definition) {
  if (signet_store_has_column(db, table, column)) return true;
  char *sql = sqlite3_mprintf("ALTER TABLE %w ADD COLUMN %w %s;",
                              table, column, definition);
  if (!sql) return false;
  int rc = sqlite3_exec(db, sql, NULL, NULL, NULL);
  sqlite3_free(sql);
  return rc == SQLITE_OK;
}

/* Lifecycle metadata is security state, so unlike older best-effort additive
 * migrations this one fails the store open if any step cannot be applied. */
static bool signet_store_migrate_secret_lifecycle(sqlite3 *db) {
  if (!db || sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK)
    return false;

  bool ok =
      signet_store_add_column(db, "secrets", "provenance",
                              "TEXT NOT NULL DEFAULT 'legacy'") &&
      signet_store_add_column(db, "secrets", "created_by", "TEXT") &&
      signet_store_add_column(db, "secrets", "revoked_at", "INTEGER") &&
      signet_store_add_column(db, "secrets", "version_created_at", "INTEGER") &&
      signet_store_add_column(db, "secrets", "service_url", "TEXT") &&
      signet_store_add_column(db, "secret_versions", "expires_at", "INTEGER") &&
      signet_store_add_column(db, "secret_versions", "provenance",
                              "TEXT NOT NULL DEFAULT 'legacy'") &&
      signet_store_add_column(db, "secret_versions", "retired_at", "INTEGER") &&
      sqlite3_exec(db, "DROP INDEX IF EXISTS idx_secrets_pubkey;",
                   NULL, NULL, NULL) == SQLITE_OK &&
      sqlite3_exec(db,
                   "CREATE INDEX IF NOT EXISTS idx_secrets_pubkey_lookup "
                   "ON secrets(agent_pubkey);",
                   NULL, NULL, NULL) == SQLITE_OK;

  if (!ok || sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
    (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    return false;
  }
  return true;
}

static const char *SIGNET_SCHEMA_SQL =
  /* v1: agent keypair storage */
  "CREATE TABLE IF NOT EXISTS agents ("
  "  agent_id TEXT PRIMARY KEY NOT NULL,"
  "  encrypted_nsec BLOB NOT NULL,"
  "  nonce BLOB NOT NULL,"
  "  algo TEXT NOT NULL DEFAULT 'xsalsa20poly1305',"
  "  connect_secret TEXT,"
  "  created_at INTEGER NOT NULL,"
  "  last_used INTEGER NOT NULL DEFAULT 0,"
  "  pubkey TEXT,"                                       /* x-only pubkey hex (adopt/collision checks) */
  "  provenance TEXT NOT NULL DEFAULT 'provisioned',"    /* provisioned | adopted | rotated */
  "  writer_fenced INTEGER NOT NULL DEFAULT 0"          /* durable marker if lease row is lost */
  ");"
  "CREATE UNIQUE INDEX IF NOT EXISTS idx_agents_connect_secret ON agents(connect_secret) WHERE connect_secret IS NOT NULL;"
  "CREATE INDEX IF NOT EXISTS idx_agents_pubkey ON agents(pubkey);"

  /* Single-writer fence: owner is the identity's sole authorized NIP-46
   * client. Rows are tombstones and must never be deleted by revoke; epoch is
   * an internal generation counter. expires_at/observed_at are unused legacy
   * columns from lease expiry, kept so older databases open unchanged. */
  "CREATE TABLE IF NOT EXISTS agent_writer_leases ("
  "  agent_id TEXT PRIMARY KEY NOT NULL,"
  "  epoch INTEGER NOT NULL CHECK(epoch > 0),"
  "  owner TEXT,"
  "  expires_at INTEGER NOT NULL,"
  "  observed_at INTEGER NOT NULL DEFAULT 0,"
  "  revoked INTEGER NOT NULL DEFAULT 0 CHECK(revoked IN (0,1))"
  ");"

  /* v2: extended secrets (multi-type credentials) */
  "CREATE TABLE IF NOT EXISTS secrets ("
  "  id TEXT PRIMARY KEY,"
  "  agent_id TEXT NOT NULL,"
  "  agent_pubkey TEXT NOT NULL,"
  "  secret_type TEXT NOT NULL,"
  "  label TEXT NOT NULL,"
  "  payload BLOB NOT NULL,"
  "  nonce BLOB NOT NULL,"
  "  policy_id TEXT,"
  "  created_at INTEGER NOT NULL,"
  "  rotated_at INTEGER,"
  "  expires_at INTEGER,"
  "  version INTEGER DEFAULT 1,"
  "  active_version INTEGER DEFAULT 1,"
  "  provenance TEXT NOT NULL DEFAULT 'legacy',"
  "  created_by TEXT,"
  "  revoked_at INTEGER,"
  "  version_created_at INTEGER,"
  "  service_url TEXT"
  ");"
  "CREATE INDEX IF NOT EXISTS idx_secrets_agent ON secrets(agent_id);"
  "CREATE INDEX IF NOT EXISTS idx_secrets_pubkey_lookup ON secrets(agent_pubkey);"

  /* v2: credential version history for rotation */
  "CREATE TABLE IF NOT EXISTS secret_versions ("
  "  id TEXT NOT NULL,"
  "  version INTEGER NOT NULL,"
  "  payload BLOB NOT NULL,"
  "  nonce BLOB NOT NULL,"
  "  created_at INTEGER NOT NULL,"
  "  revoked_at INTEGER,"
  "  expires_at INTEGER,"
  "  provenance TEXT NOT NULL DEFAULT 'legacy',"
  "  retired_at INTEGER,"
  "  PRIMARY KEY (id, version)"
  ");"

  /* v2: time-bound credential leases */
  "CREATE TABLE IF NOT EXISTS leases ("
  "  lease_id TEXT PRIMARY KEY,"
  "  secret_id TEXT NOT NULL,"
  "  agent_id TEXT NOT NULL,"
  "  issued_at INTEGER NOT NULL,"
  "  expires_at INTEGER NOT NULL,"
  "  revoked_at INTEGER,"
  "  metadata TEXT"
  ");"
  "CREATE INDEX IF NOT EXISTS idx_leases_agent ON leases(agent_id);"
  "CREATE INDEX IF NOT EXISTS idx_leases_secret ON leases(secret_id);"

  /* v2: per-credential access policy */
  "CREATE TABLE IF NOT EXISTS credential_policy ("
  "  credential_id TEXT NOT NULL,"
  "  authorized_agents TEXT NOT NULL,"
  "  session_broker INTEGER DEFAULT 0,"
  "  rate_limit TEXT,"
  "  lease_duration_s INTEGER"
  ");"
  "CREATE INDEX IF NOT EXISTS idx_credpol_cred ON credential_policy(credential_id);"

  /* v2: bootstrap tokens (single-use, attempt-limited) */
  "CREATE TABLE IF NOT EXISTS bootstrap_tokens ("
  "  token_hash TEXT PRIMARY KEY,"
  "  agent_id TEXT NOT NULL,"
  "  bootstrap_pubkey TEXT NOT NULL,"
  "  issued_at INTEGER NOT NULL,"
  "  expires_at INTEGER NOT NULL,"
  "  used_at INTEGER,"
  "  handoff_secret TEXT,"
  "  attempt_count INTEGER DEFAULT 0"
  ");"
  "CREATE INDEX IF NOT EXISTS idx_bootstrap_agent ON bootstrap_tokens(agent_id);"

  /* v3.3: persistent NIP-46 client bindings (pair once, reconnect without a
   * fresh connect_secret). A binding is created under the authority of a
   * one-time connect_secret at first connect and survives daemon/agent
   * restarts; revoked_at soft-revokes without losing audit history. */
  "CREATE TABLE IF NOT EXISTS agent_clients ("
  "  client_pubkey TEXT PRIMARY KEY NOT NULL,"
  "  agent_id TEXT NOT NULL,"
  "  agent_pubkey TEXT,"            /* identity pinned at pairing: rotate/reprovision invalidates */
  "  bound_secret_hash TEXT,"       /* sha256 of the pairing secret (stale-reconnect check) */
  "  bound_at INTEGER NOT NULL,"
  "  last_used INTEGER NOT NULL DEFAULT 0,"
  "  revoked_at INTEGER"
  ");"
  "CREATE INDEX IF NOT EXISTS idx_agent_clients_agent ON agent_clients(agent_id);"
  /* A client may later re-pair or be revoked. Keep spent hashes independently
   * so no previously issued bunker URI can ever become a fresh credential. */
  "CREATE TABLE IF NOT EXISTS spent_connect_secrets ("
  "  secret_hash TEXT PRIMARY KEY NOT NULL"
  ");"

  /* v4: persisted provisioner authorization policy. The state row
   * distinguishes an intentionally empty/revoked set from never-seeded state. */
  "CREATE TABLE IF NOT EXISTS policy_state ("
  "  name TEXT PRIMARY KEY NOT NULL,"
  "  initialized_at INTEGER NOT NULL"
  ");"
  "CREATE TABLE IF NOT EXISTS provisioners ("
  "  pubkey_hex TEXT PRIMARY KEY NOT NULL COLLATE NOCASE,"
  "  granted_at INTEGER NOT NULL,"
  "  granted_by TEXT"
  ");"
  /* A writer client must never also be a management provisioner. Keep all
   * former owners, not just the current lease owner, to prevent promotion
   * after a transfer or revoke. Both triggers run inside the caller's write
   * transaction and cover grants from management, seed, and config reload. */
  "CREATE TABLE IF NOT EXISTS writer_client_keys ("
  "  pubkey_hex TEXT PRIMARY KEY NOT NULL COLLATE NOCASE"
  ");"
  "CREATE TRIGGER IF NOT EXISTS writer_client_not_provisioner "
  "BEFORE INSERT ON writer_client_keys "
  "WHEN EXISTS(SELECT 1 FROM provisioners WHERE pubkey_hex=NEW.pubkey_hex COLLATE NOCASE) "
  "BEGIN SELECT RAISE(ABORT,'writer client is a provisioner'); END;"
  "CREATE TRIGGER IF NOT EXISTS provisioner_not_writer_client "
  "BEFORE INSERT ON provisioners "
  "WHEN EXISTS(SELECT 1 FROM writer_client_keys WHERE pubkey_hex=NEW.pubkey_hex COLLATE NOCASE) "
  "BEGIN SELECT RAISE(ABORT,'provisioner is a writer client'); END;"

  /* v4.1 (fp-56t): revocation tombstones. Under the "config is desired
   * state" decision (D2) a SIGHUP reload applies the config's provisioner
   * set authoritatively. Without a durable record of runtime revocations a
   * reload would silently RESURRECT a provisioner that was revoked at
   * runtime but is still listed in a stale config file — a security
   * regression introduced by the reload itself. Every revocation therefore
   * leaves a tombstone that reconciliation must honour. */
  "CREATE TABLE IF NOT EXISTS provisioner_revocations ("
  "  pubkey_hex TEXT PRIMARY KEY NOT NULL COLLATE NOCASE,"
  "  revoked_at INTEGER NOT NULL,"
  "  revoked_by TEXT"
  ");"

  /* v2: deny list for revocation */
  "CREATE TABLE IF NOT EXISTS deny_list ("
  "  pubkey_hex TEXT PRIMARY KEY NOT NULL,"
  "  agent_id TEXT,"
  "  reason TEXT,"
  "  denied_at INTEGER NOT NULL"
  ");"
  "CREATE INDEX IF NOT EXISTS idx_deny_agent ON deny_list(agent_id);"

  /* v2: append-only hash-chained audit log */
  "CREATE TABLE IF NOT EXISTS audit_log ("
  "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
  "  ts INTEGER NOT NULL,"
  "  agent_id TEXT NOT NULL,"
  "  operation TEXT NOT NULL,"
  "  secret_id TEXT,"
  "  transport TEXT,"
  "  detail TEXT,"
  "  prev_hash TEXT NOT NULL,"
  "  entry_hash TEXT NOT NULL"
  ");"
  "CREATE INDEX IF NOT EXISTS idx_audit_agent ON audit_log(agent_id);"
  "CREATE INDEX IF NOT EXISTS idx_audit_ts ON audit_log(ts);"
;

/* ------------------------------ public API -------------------------------- */

/* ---- SQLCipher 3 -> 4 store format ---------------------------------------
 *
 * SQLCipher 4 changed its defaults (page size, KDF iterations, HMAC and KDF
 * algorithms). A store written by a Signet linked against SQLCipher 3 (Debian
 * bookworm) therefore fails its first keyed read under SQLCipher 4 (Debian
 * trixie) with "file is not a database", exactly as a wrong key does. The two
 * are told apart by reading the file with the version-3 parameters. */

static bool signet_store_keyed_read_ok(sqlite3 *db) {
  return sqlite3_exec(db, "SELECT count(*) FROM sqlite_master;",
                      NULL, NULL, NULL) == SQLITE_OK;
}

/* Open @path and key it, optionally with SQLCipher 3 parameters. Returns NULL
 * on failure. The key never outlives the pragma string, which is wiped. */
static sqlite3 *signet_store_open_keyed(const char *path, int flags,
                                        const char *master_key, bool sqlcipher3) {
  sqlite3 *db = NULL;
  if (sqlite3_open_v2(path, &db, flags, NULL) != SQLITE_OK || !db) {
    if (db) sqlite3_close(db);
    return NULL;
  }
  sqlite3_busy_timeout(db, 5000);
  char *pragma = sqlite3_mprintf("PRAGMA key = '%q';", master_key);
  if (!pragma) {
    sqlite3_close(db);
    return NULL;
  }
  int rc = sqlite3_exec(db, pragma, NULL, NULL, NULL);
  sodium_memzero(pragma, strlen(pragma));
  sqlite3_free(pragma);
  if (rc == SQLITE_OK && sqlcipher3) {
    rc = sqlite3_exec(db, "PRAGMA cipher_compatibility = 3;", NULL, NULL, NULL);
  }
  if (rc != SQLITE_OK) {
    sqlite3_close(db);
    return NULL;
  }
  return db;
}

/* True when @path is a SQLCipher 3 format database for @master_key. */
static bool signet_store_file_is_sqlcipher3(const char *path, const char *master_key) {
  sqlite3 *db = signet_store_open_keyed(
      path, SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX, master_key, true);
  if (!db) return false;
  bool ok = signet_store_keyed_read_ok(db);
  sqlite3_close(db);
  return ok;
}

/* Byte copy of @src to a new owner-only file @dst (which must not exist),
 * flushed to disk. The copy is still encrypted with the same key. */
static int signet_store_copy_file_excl(const char *src, const char *dst) {
  int in = open(src, O_RDONLY | O_CLOEXEC);
  if (in < 0) return -1;
  int out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (out < 0) {
    close(in);
    return -1;
  }
  char buf[65536];
  int rc = 0;
  for (;;) {
    ssize_t n = read(in, buf, sizeof buf);
    if (n == 0) break;
    if (n < 0) {
      if (errno == EINTR) continue;
      rc = -1;
      break;
    }
    for (ssize_t off = 0; off < n;) {
      ssize_t w = write(out, buf + off, (size_t)(n - off));
      if (w < 0) {
        if (errno == EINTR) continue;
        rc = -1;
        break;
      }
      off += w;
    }
    if (rc != 0) break;
  }
  if (rc == 0 && fsync(out) != 0) rc = -1;
  close(in);
  if (close(out) != 0) rc = -1;
  if (rc != 0) unlink(dst);
  return rc;
}

/* Convert a SQLCipher 3 format store to the linked library's format, in place.
 *
 * The store is taken exclusively, its write-ahead log folded into the main
 * file, and that file copied to "<db>.sqlcipher3-backup" (kept if one already
 * exists from an earlier attempt). The contents are then exported into a new
 * database with the library's default parameters, verified, and renamed over
 * the original. Until that rename the original is untouched; after it the
 * backup still holds it. Returns 0 on success. */
static int signet_store_migrate_sqlcipher3(const char *db_path, const char *master_key) {
  int result = -1;
  const char *step = "open";
  g_autofree char *detail = NULL;
  bool attached = false;
  sqlite3 *src = NULL;
  g_autofree char *backup = g_strdup_printf("%s.sqlcipher3-backup", db_path);
  g_autofree char *tmp_path = g_strdup_printf("%s.sqlcipher-migrating", db_path);
  remove(tmp_path); /* leftover of an aborted run */

  /* CREATE is for the attached output file: an attached database is opened
   * with the connection's flags and could not be created without it. The
   * store itself exists (the caller has just read it). */
  src = signet_store_open_keyed(
      db_path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
      master_key, true);
  if (!src) goto done;
  /* One self-contained file, and proof no other process has the store open. */
  if (sqlite3_exec(src, "PRAGMA locking_mode=EXCLUSIVE;", NULL, NULL, NULL) != SQLITE_OK ||
      sqlite3_exec(src, "BEGIN IMMEDIATE; COMMIT;", NULL, NULL, NULL) != SQLITE_OK ||
      sqlite3_exec(src, "PRAGMA wal_checkpoint(TRUNCATE);", NULL, NULL, NULL) != SQLITE_OK) {
    g_critical("[signet] cannot take '%s' exclusively for format conversion: %s",
               db_path, sqlite3_errmsg(src));
    goto done;
  }
  (void)sqlite3_exec(src, "PRAGMA journal_mode=DELETE;", NULL, NULL, NULL);

  if (g_file_test(backup, G_FILE_TEST_EXISTS)) {
    g_message("[signet] keeping existing backup '%s'", backup);
  } else if (signet_store_copy_file_excl(db_path, backup) != 0) {
    g_critical("[signet] cannot write backup '%s': %s. Not converting.",
               backup, g_strerror(errno));
    goto done;
  }

  step = "read user_version";
  int user_version = 0;
  {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(src, "PRAGMA user_version;", -1, &st, NULL) != SQLITE_OK) goto done;
    if (sqlite3_step(st) == SQLITE_ROW) user_version = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
  }

  /* An attached database takes the library's default parameters, not the
   * version-3 ones set on this connection's main database. */
  {
    char *attach = sqlite3_mprintf("ATTACH DATABASE %Q AS converted KEY '%q';",
                                   tmp_path, master_key);
    int arc = attach ? sqlite3_exec(src, attach, NULL, NULL, NULL) : SQLITE_ERROR;
    if (attach) { sodium_memzero(attach, strlen(attach)); sqlite3_free(attach); }
    if (arc != SQLITE_OK) { step = "attach"; goto done; }
    attached = true;
  }
  step = "export";
  if (sqlite3_exec(src, "SELECT sqlcipher_export('converted');", NULL, NULL, NULL) != SQLITE_OK)
    goto done;
  step = "finish export";
  {
    char *uv = sqlite3_mprintf("PRAGMA converted.user_version = %d;", user_version);
    int urc = uv ? sqlite3_exec(src, uv, NULL, NULL, NULL) : SQLITE_ERROR;
    sqlite3_free(uv);
    if (urc != SQLITE_OK) goto done;
  }
  if (sqlite3_exec(src, "DETACH DATABASE converted;", NULL, NULL, NULL) != SQLITE_OK) goto done;
  attached = false;
  sqlite3_close(src);
  src = NULL;

  step = "verify";
  /* The new file must read with the library's defaults and pass a full
   * integrity check before it replaces anything. */
  {
    sqlite3 *chk = signet_store_open_keyed(
        tmp_path, SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX, master_key, false);
    bool ok = false;
    if (chk && signet_store_keyed_read_ok(chk)) {
      sqlite3_stmt *ic = NULL;
      if (sqlite3_prepare_v2(chk, "PRAGMA integrity_check;", -1, &ic, NULL) == SQLITE_OK) {
        if (sqlite3_step(ic) == SQLITE_ROW) {
          const unsigned char *r = sqlite3_column_text(ic, 0);
          ok = r && strcmp((const char *)r, "ok") == 0;
        }
        sqlite3_finalize(ic);
      }
    }
    if (chk) sqlite3_close(chk);
    if (!ok) {
      g_critical("[signet] converted copy of '%s' failed verification", db_path);
      goto done;
    }
  }
  signet_fsync_file(tmp_path);

  /* Version-3 sidecars must not be paired with the converted file. */
  { g_autofree char *w = g_strdup_printf("%s-wal", db_path); remove(w);
    g_autofree char *m = g_strdup_printf("%s-shm", db_path); remove(m); }
  step = "rename";
  if (rename(tmp_path, db_path) != 0) goto done;
  signet_fsync_parent_dir(db_path);
  result = 0;

done:
  if (result != 0 && src) detail = g_strdup(sqlite3_errmsg(src));
  if (attached && src) (void)sqlite3_exec(src, "DETACH DATABASE converted;", NULL, NULL, NULL);
  if (src) sqlite3_close(src);
  if (result != 0) {
    remove(tmp_path);
    g_critical("[signet] SQLCipher format conversion of '%s' failed at %s%s%s; "
               "the store is unchanged (pre-conversion copy, if written: '%s').",
               db_path, step, detail ? ": " : "", detail ? detail : "", backup);
  }
  return result;
}

SignetStore *signet_store_open(const SignetStoreConfig *cfg) {
  if (!cfg || !cfg->db_path || !cfg->master_key) return NULL;

  /* Initialize libsodium (idempotent). */
  if (sodium_init() < 0) return NULL;

  SignetStore *store = (SignetStore *)calloc(1, sizeof(*store));
  if (!store) return NULL;

  /* Lock the DEK in memory. */
  sodium_mlock(store->dek, SIGNET_DEK_LEN);

  /* Derive data-encryption key from master key. */
  if (!signet_derive_dek(cfg->master_key, store->dek)) {
    sodium_munlock(store->dek, SIGNET_DEK_LEN);
    free(store);
    return NULL;
  }

  /* Backwards compatibility: if db_path is a LEGACY plaintext SQLite database
   * and this build uses SQLCipher, refuse to open it as plaintext and migrate
   * it to an encrypted database first (keeping a plaintext backup). Without
   * this, a SQLCipher build would treat the plaintext file as a wrong-key
   * encrypted DB and refuse. Gated on runtime SQLCipher availability, so plain
   * builds keep their prior behavior. */
  if (!cfg->read_only && signet_file_is_plain_sqlite(cfg->db_path) && signet_sqlcipher_available()) {
    if (signet_env_truthy("SIGNET_REQUIRE_ENCRYPTED_DB")) {
      g_critical("[signet] required encryption refuses automatic plaintext migration; "
                 "run signetctl migrate-db offline and securely remove its plaintext backup first");
      sodium_memzero(store->dek, SIGNET_DEK_LEN);
      sodium_munlock(store->dek, SIGNET_DEK_LEN);
      free(store);
      return NULL;
    }
    if (signet_env_falsey("SIGNET_MIGRATE_PLAINTEXT_DB")) {
      g_critical("[signet] '%s' is a legacy plaintext SQLite database but this "
                 "build uses SQLCipher and SIGNET_MIGRATE_PLAINTEXT_DB=false. "
                 "Refusing to open. Unset the flag (or run 'signetctl migrate-db') "
                 "to migrate it to an encrypted database.", cfg->db_path);
      sodium_memzero(store->dek, SIGNET_DEK_LEN);
      sodium_munlock(store->dek, SIGNET_DEK_LEN);
      free(store);
      return NULL;
    }
    g_message("[signet] migrating legacy plaintext database '%s' to SQLCipher...",
              cfg->db_path);
    if (signet_store_do_migrate(cfg->db_path, cfg->master_key) != 0) {
      g_critical("[signet] migration of '%s' to SQLCipher FAILED. The original "
                 "plaintext database is left untouched. Refusing to open.",
                 cfg->db_path);
      sodium_memzero(store->dek, SIGNET_DEK_LEN);
      sodium_munlock(store->dek, SIGNET_DEK_LEN);
      free(store);
      return NULL;
    }
    g_message("[signet] migration complete; the database is now SQLCipher-encrypted.");
    g_warning("[signet] a plaintext backup of the old database remains at "
              "'%s.plaintext-backup' and still contains cleartext secrets/metadata. "
              "Securely delete it once you have verified the migration.", cfg->db_path);
  }

  /* Open the database. Read-only mode (local introspection) opens READONLY so
   * it never takes write locks or runs schema migration against a live,
   * daemon-owned DB. */
  /* The daemon shares one SQLCipher connection across signing, session,
   * credential, lease, and audit paths. Force serialized connection mode even
   * when the linked SQLite/SQLCipher library defaults to multi-thread mode.
   * This makes every sqlite3 call on this handle participate in the same
   * recursive connection mutex. */
  int open_flags = cfg->read_only
      ? (SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX)
      : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX);
  int rc = sqlite3_open_v2(cfg->db_path, &store->db, open_flags, NULL);
  if (rc != SQLITE_OK || !store->db) {
    g_warning("[signet] failed to open database '%s': %s", cfg->db_path,
              store->db ? sqlite3_errmsg(store->db) : sqlite3_errstr(rc));
    sodium_memzero(store->dek, SIGNET_DEK_LEN);
    sodium_munlock(store->dek, SIGNET_DEK_LEN);
    if (store->db) sqlite3_close(store->db);
    free(store);
    return NULL;
  }

  /* Retry transient locks (e.g. a concurrent writer) instead of failing at once. */
  sqlite3_busy_timeout(store->db, 5000);

  /* Set SQLCipher encryption key.
   * SQLCipher uses PRAGMA key to set the database encryption key.
   * We pass the master key directly (SQLCipher handles its own KDF internally). */
  char *pragma = sqlite3_mprintf("PRAGMA key = '%q';", cfg->master_key);
  if (pragma) {
    rc = sqlite3_exec(store->db, pragma, NULL, NULL, NULL);
    /* The pragma string embeds the master key — wipe before releasing. */
    sodium_memzero(pragma, strlen(pragma));
    sqlite3_free(pragma);
    (void)rc; /* PRAGMA key is a no-op on plain SQLite; verified below. */
  }

  /* Verify at-rest encryption. Previously a failed/ignored PRAGMA key silently
   * left the database as plaintext SQLite while still reporting success. Now we
   * detect SQLCipher explicitly and either enforce or loudly warn. */
  store->encrypted = signet_store_detect_sqlcipher(store->db);
  if (store->encrypted) {
    /* Validate the key with a keyed read: a wrong SIGNET_DB_KEY makes the very
     * first read fail with "file is not a database". Refuse rather than create
     * a second, divergent database. */
    if (!signet_store_keyed_read_ok(store->db)) {
      g_autofree char *read_error = g_strdup(sqlite3_errmsg(store->db));
      if (!signet_store_file_is_sqlcipher3(cfg->db_path, cfg->master_key)) {
        g_critical("[signet] keyed read failed for '%s': %s "
                   "(wrong SIGNET_DB_KEY or database locked?). Refusing to open.",
                   cfg->db_path, read_error);
        signet_store_close(store);
        return NULL;
      }
      /* Right key, SQLCipher 3 format. */
      sqlite3_close(store->db);
      store->db = NULL;
      if (cfg->read_only) {
        /* Introspection never rewrites the store: read it as version 3. */
        store->db = signet_store_open_keyed(cfg->db_path, open_flags,
                                            cfg->master_key, true);
      } else if (signet_env_falsey("SIGNET_MIGRATE_SQLCIPHER3_DB")) {
        g_critical("[signet] '%s' is in SQLCipher 3 format, this build links a "
                   "newer SQLCipher, and SIGNET_MIGRATE_SQLCIPHER3_DB=false. "
                   "Refusing to open. Unset the flag to convert it in place.",
                   cfg->db_path);
      } else {
        g_message("[signet] converting '%s' from SQLCipher 3 format...", cfg->db_path);
        if (signet_store_migrate_sqlcipher3(cfg->db_path, cfg->master_key) == 0) {
          store->db = signet_store_open_keyed(cfg->db_path, open_flags,
                                              cfg->master_key, false);
          if (store->db) {
            g_message("[signet] conversion complete. The pre-conversion store "
                      "(encrypted with the same key) is kept at "
                      "'%s.sqlcipher3-backup'; remove it once the upgrade is "
                      "verified.", cfg->db_path);
          }
        }
      }
      if (!store->db || !signet_store_keyed_read_ok(store->db)) {
        g_critical("[signet] cannot open SQLCipher 3 format store '%s'. "
                   "Refusing to open.", cfg->db_path);
        signet_store_close(store);
        return NULL;
      }
    }
  } else {
    /* Not SQLCipher: the database is plaintext at rest. Only per-record
     * envelope encryption protects secret keys; connect secrets and metadata
     * are cleartext. Refuse when the operator demanded encryption. */
    if (signet_env_truthy("SIGNET_REQUIRE_ENCRYPTED_DB")) {
      g_critical("[signet] SIGNET_REQUIRE_ENCRYPTED_DB is set but the database "
                 "at '%s' is NOT SQLCipher-encrypted (plain SQLite). Refusing "
                 "to open. Build against SQLCipher (meson -Dsignet_use_sqlcipher=true).",
                 cfg->db_path);
      signet_store_close(store);
      return NULL;
    }
    g_warning("[signet] database at '%s' is NOT SQLCipher-encrypted at rest "
              "(plain SQLite). Secret keys remain envelope-encrypted, but "
              "connect secrets and metadata are stored in cleartext. Build "
              "against SQLCipher or set SIGNET_REQUIRE_ENCRYPTED_DB=true to enforce.",
              cfg->db_path);
  }

  /* Read-only introspection: never create/migrate schema (that needs write locks
   * and can fail against a live daemon-owned DB). Enforce query-only and return
   * the opened, keyed, read-only handle. */
  if (cfg->read_only) {
    (void)sqlite3_exec(store->db, "PRAGMA query_only=ON;", NULL, NULL, NULL);
    store->open = true;
    return store;
  }

  /* Inspect history and apply base schema in one write transaction. The
   * pre-history check must happen BEFORE schema creation: otherwise a failed
   * first start could leave an empty history table and pass on the second. */
  if (sqlite3_exec(store->db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) {
    signet_store_close(store);
    return NULL;
  }
  bool had_writer_key_history = false;
  bool had_writer_lease_table = false;
  {
    sqlite3_stmt *tables = NULL;
    if (sqlite3_prepare_v2(store->db,
        "SELECT name FROM sqlite_master WHERE type='table' "
        "AND name IN ('writer_client_keys','agent_writer_leases');",
        -1, &tables, NULL) != SQLITE_OK) goto writer_schema_fail;
    int step;
    while ((step = sqlite3_step(tables)) == SQLITE_ROW) {
      const char *name = (const char *)sqlite3_column_text(tables, 0);
      if (name && strcmp(name, "writer_client_keys") == 0)
        had_writer_key_history = true;
      else if (name && strcmp(name, "agent_writer_leases") == 0)
        had_writer_lease_table = true;
    }
    sqlite3_finalize(tables);
    if (step != SQLITE_DONE) goto writer_schema_fail;
  }
  if (!had_writer_key_history && had_writer_lease_table) {
    sqlite3_stmt *old_lease = NULL;
    if (sqlite3_prepare_v2(store->db,
        "SELECT 1 FROM agent_writer_leases LIMIT 1;",
        -1, &old_lease, NULL) != SQLITE_OK) goto writer_schema_fail;
    int step = sqlite3_step(old_lease);
    sqlite3_finalize(old_lease);
    if (step != SQLITE_DONE) {
      g_critical("[signet] pre-history writer lease database cannot be upgraded safely; refusing open");
      goto writer_schema_fail;
    }
  }

  char *errmsg = NULL;
  rc = sqlite3_exec(store->db, SIGNET_SCHEMA_SQL, NULL, NULL, &errmsg);
  if (rc != SQLITE_OK) {
    g_critical("[signet] failed to apply base schema for '%s': %s",
               cfg->db_path, errmsg ? errmsg : sqlite3_errmsg(store->db));
    if (errmsg) sqlite3_free(errmsg);
    goto writer_schema_fail;
  }
  /* Additive replay schema for both new and existing writable stores. A
   * failure is fatal: never open a persistent store without replay state. */
  if (sqlite3_exec(store->db,
      "CREATE TABLE IF NOT EXISTS replay_markers ("
      " family INTEGER NOT NULL, event_id TEXT NOT NULL, lane INTEGER NOT NULL,"
      " sender TEXT NOT NULL, created_at INTEGER NOT NULL, expires_at INTEGER NOT NULL,"
      " PRIMARY KEY(family,event_id)) WITHOUT ROWID;"
      "CREATE INDEX IF NOT EXISTS replay_expiry ON replay_markers(family,expires_at,created_at);"
      "CREATE INDEX IF NOT EXISTS replay_quota ON replay_markers(lane,sender);"
      "CREATE TABLE IF NOT EXISTS replay_retirement ("
      " family INTEGER PRIMARY KEY, retired_through INTEGER NOT NULL);",
      NULL, NULL, NULL) != SQLITE_OK) {
    g_critical("[signet] failed to apply replay marker schema: %s", sqlite3_errmsg(store->db));
    goto writer_schema_fail;
  }
  if (sqlite3_exec(store->db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK)
    goto writer_schema_fail;
  goto writer_schema_done;

writer_schema_fail:
  (void)sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
  signet_store_close(store);
  return NULL;
writer_schema_done:

  if (!signet_store_migrate_secret_lifecycle(store->db)) {
    g_critical("[signet] failed to apply credential lifecycle schema migration "
               "for '%s': %s", cfg->db_path, sqlite3_errmsg(store->db));
    signet_store_close(store);
    return NULL;
  }

  /* Additive migrations for older v2 databases. Safe to ignore if already applied. */
  (void)sqlite3_exec(store->db,
                     "ALTER TABLE bootstrap_tokens ADD COLUMN handoff_secret TEXT;",
                     NULL, NULL, NULL);
  (void)sqlite3_exec(store->db,
                     "CREATE INDEX IF NOT EXISTS idx_bootstrap_handoff ON bootstrap_tokens(handoff_secret);",
                     NULL, NULL, NULL);
  /* v3.1: agent pubkey (for adopt collision checks) + provenance. */
  (void)sqlite3_exec(store->db,
                     "ALTER TABLE agents ADD COLUMN pubkey TEXT;",
                     NULL, NULL, NULL);
  (void)sqlite3_exec(store->db,
                     "ALTER TABLE agents ADD COLUMN provenance TEXT NOT NULL DEFAULT 'provisioned';",
                     NULL, NULL, NULL);
  (void)sqlite3_exec(store->db,
                     "ALTER TABLE agents ADD COLUMN writer_fenced INTEGER NOT NULL DEFAULT 0;",
                     NULL, NULL, NULL);
  (void)sqlite3_exec(store->db,
                     "ALTER TABLE agent_writer_leases ADD COLUMN observed_at INTEGER NOT NULL DEFAULT 0;",
                     NULL, NULL, NULL);
  /* Verify/backfill current owners. A pre-history DB with any lease was
   * refused above; this catches corrupt history on an otherwise modern DB. */
  if (sqlite3_exec(store->db,
      "INSERT OR IGNORE INTO writer_client_keys(pubkey_hex) "
      "SELECT owner FROM agent_writer_leases WHERE owner IS NOT NULL;",
      NULL, NULL, NULL) != SQLITE_OK) {
    g_critical("[signet] writer-client/provisioner role conflict; refusing database open");
    signet_store_close(store);
    return NULL;
  }
  (void)sqlite3_exec(store->db,
                     "CREATE INDEX IF NOT EXISTS idx_agents_pubkey ON agents(pubkey);",
                     NULL, NULL, NULL);
  /* v3.3: persistent NIP-46 client bindings (additive for older DBs). */
  (void)sqlite3_exec(store->db,
                     "CREATE TABLE IF NOT EXISTS agent_clients ("
                     "  client_pubkey TEXT PRIMARY KEY NOT NULL,"
                     "  agent_id TEXT NOT NULL,"
                     "  agent_pubkey TEXT,"
                     "  bound_secret_hash TEXT,"
                     "  bound_at INTEGER NOT NULL,"
                     "  last_used INTEGER NOT NULL DEFAULT 0,"
                     "  revoked_at INTEGER);",
                     NULL, NULL, NULL);
  (void)sqlite3_exec(store->db,
                     "ALTER TABLE agent_clients ADD COLUMN agent_pubkey TEXT;",
                     NULL, NULL, NULL);
  (void)sqlite3_exec(store->db,
                     "ALTER TABLE agent_clients ADD COLUMN bound_secret_hash TEXT;",
                     NULL, NULL, NULL);
  (void)sqlite3_exec(store->db,
                     "CREATE INDEX IF NOT EXISTS idx_agent_clients_agent ON agent_clients(agent_id);",
                     NULL, NULL, NULL);
  /* Older agent_clients tables gain bound_secret_hash above; create its index
   * only after that migration, not in SIGNET_SCHEMA_SQL. */
  if (sqlite3_exec(store->db,
      "CREATE INDEX IF NOT EXISTS idx_agent_clients_bound_secret_hash "
      "ON agent_clients(bound_secret_hash) WHERE bound_secret_hash IS NOT NULL;",
      NULL, NULL, NULL) != SQLITE_OK) {
    signet_store_close(store);
    return NULL;
  }
  if (sqlite3_exec(store->db,
      "INSERT OR IGNORE INTO spent_connect_secrets(secret_hash) "
      "SELECT bound_secret_hash FROM agent_clients WHERE bound_secret_hash IS NOT NULL;",
      NULL, NULL, NULL) != SQLITE_OK) {
    signet_store_close(store);
    return NULL;
  }

  /* v3.2: DB-level pubkey uniqueness (one agent per custody key). Safe now
   * that put_agent_ex upserts with ON CONFLICT(agent_id) instead of OR
   * REPLACE. Creation fails on legacy DBs that already contain duplicate
   * pubkeys — warn (uniqueness stays application-enforced) and retry at the
   * next open once the duplicates are repaired. */
  {
    char *uniq_err = NULL;
    if (sqlite3_exec(store->db,
                     "CREATE UNIQUE INDEX IF NOT EXISTS idx_agents_pubkey_unique "
                     "ON agents(pubkey) WHERE pubkey IS NOT NULL AND pubkey != '';",
                     NULL, NULL, &uniq_err) != SQLITE_OK) {
      g_warning("[signet] could not create unique pubkey index (duplicate "
                "pubkeys in agents table?): %s — DB-level uniqueness is NOT "
                "enforced until the duplicates are repaired",
                uniq_err ? uniq_err : "unknown error");
      sqlite3_free(uniq_err);
    }
  }

  /* v3: dedicated passkey credential vault (N credentials per agent). */
  errmsg = NULL;
  rc = sqlite3_exec(store->db,
                    SIGNET_PASSKEY_CREDENTIALS_SCHEMA_SQL,
                    NULL, NULL, &errmsg);
  if (rc != SQLITE_OK) {
    g_critical("[signet] failed to apply passkey schema for '%s': %s",
               cfg->db_path, errmsg ? errmsg : sqlite3_errmsg(store->db));
    if (errmsg) sqlite3_free(errmsg);
    signet_store_close(store);
    return NULL;
  }

  /* Enable WAL mode for better concurrent read performance. */
  errmsg = NULL;
  rc = sqlite3_exec(store->db, "PRAGMA journal_mode=WAL;", NULL, NULL, &errmsg);
  if (rc != SQLITE_OK) {
    g_critical("[signet] failed to enable WAL for '%s': %s",
               cfg->db_path, errmsg ? errmsg : sqlite3_errmsg(store->db));
    if (errmsg) sqlite3_free(errmsg);
    signet_store_close(store);
    return NULL;
  }

  /* Writer assignments and replay markers must survive a crash after commit. */
  if (sqlite3_exec(store->db, "PRAGMA synchronous=FULL;", NULL, NULL, NULL) != SQLITE_OK) {
    g_critical("[signet] failed to require durable store commits");
    signet_store_close(store);
    return NULL;
  }

  store->open = true;
  if (signet_backend_admission_validate_store(store) != 0) {
    g_critical("[signet] inconsistent backend admission history; refusing store open");
    signet_store_close(store);
    return NULL;
  }
  return store;
}

bool signet_store_file_is_plaintext_sqlite(const char *db_path) {
  return db_path && signet_file_is_plain_sqlite(db_path);
}

bool signet_store_sqlcipher_available(void) {
  return signet_sqlcipher_available();
}

int signet_store_migrate_plaintext_to_sqlcipher(const char *db_path,
                                                const char *master_key) {
  if (!db_path || !master_key) return -1;
  if (sodium_init() < 0) return -1;
  if (!signet_file_is_plain_sqlite(db_path)) return 1; /* not a plaintext DB */
  if (!signet_sqlcipher_available()) return -1;        /* cannot encrypt */
  return signet_store_do_migrate(db_path, master_key);
}

/* ---------------------------- backup / restore ---------------------------- */

/* Enforce the same >=32-bytes-of-key-material rule as the master key by
 * running the key through the DEK derivation into a throwaway output. */
static bool signet_key_has_min_entropy(const char *key) {
  uint8_t probe[SIGNET_DEK_LEN];
  bool ok = signet_derive_dek(key, probe);
  sodium_memzero(probe, sizeof(probe));
  return ok;
}

/* Verify that the database at `path` opens with `key`, is SQLCipher-encrypted,
 * that the core store tables are readable with that key, and that a full
 * `PRAGMA integrity_check` walks every page (indices, freelist) and reports
 * "ok" — on SQLCipher a failed page HMAC surfaces here. Used to prove a
 * backup (or restored database) is usable BEFORE reporting success. */
static bool signet_verify_encrypted_db(const char *path, const char *key) {
  sqlite3 *chk = NULL;
  bool ok = false;
  if (sqlite3_open_v2(path, &chk, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK && chk) {
    char *kp = sqlite3_mprintf("PRAGMA key = '%q';", key);
    if (kp) {
      (void)sqlite3_exec(chk, kp, NULL, NULL, NULL);
      sodium_memzero(kp, strlen(kp));
      sqlite3_free(kp);
    }
    ok = signet_store_detect_sqlcipher(chk) &&
         sqlite3_exec(chk,
                      "SELECT (SELECT count(*) FROM agents),"
                      " (SELECT count(*) FROM secrets),"
                      " (SELECT count(*) FROM secret_versions),"
                      " (SELECT count(*) FROM audit_log);",
                      NULL, NULL, NULL) == SQLITE_OK;
    if (ok) {
      sqlite3_stmt *ic = NULL;
      ok = false;
      if (sqlite3_prepare_v2(chk, "PRAGMA integrity_check;", -1, &ic, NULL) ==
          SQLITE_OK) {
        if (sqlite3_step(ic) == SQLITE_ROW) {
          const unsigned char *row = sqlite3_column_text(ic, 0);
          ok = row && strcmp((const char *)row, "ok") == 0;
        }
        sqlite3_finalize(ic);
      }
    }
  }
  if (chk) sqlite3_close(chk);
  return ok;
}

/* True when both paths exist and name the same underlying file (dev+inode). */
static bool signet_same_file(const char *a, const char *b) {
  GStatBuf sa, sb;
  if (!a || !b) return false;
  if (g_lstat(a, &sa) != 0 || g_lstat(b, &sb) != 0) return false;
  return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

/* Atomically create `path` as a fresh empty regular file with mode 0600.
 * Fails if the path already exists or is a symlink (O_EXCL|O_NOFOLLOW), which
 * makes the no-overwrite guarantee race-free and pins restrictive perms on the
 * file SQLite will subsequently write into. Returns 0 on success. */
static int signet_create_exclusive_0600(const char *path) {
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
  if (fd < 0) return -1;
  (void)close(fd);
  return 0;
}

/* fsync a file and report failure (the void helpers above are best-effort). */
static int signet_fsync_file_rc(const char *path) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  int rc = fsync(fd);
  (void)close(fd);
  return rc == 0 ? 0 : -1;
}

/* Prove that `master_key` is the envelope master of the (already keyed) source
 * connection by authenticating one envelope blob with the DEK it derives:
 * agent custody blobs are secretbox'd directly under the DEK, credential
 * payloads under BLAKE2b(agent_pubkey) keyed by the DEK. Poly1305 makes this
 * an authenticated check — a wrong master key cannot pass. Returns 0 when the
 * key matches or the database contains no envelope blobs to check, -1 on
 * mismatch/error. */
static int signet_check_envelope_master(sqlite3 *db, const char *master_key) {
  uint8_t dek[SIGNET_DEK_LEN];
  if (!signet_derive_dek(master_key, dek)) return -1;

  int verdict = 0;      /* nothing to check yet */
  bool saw_blob = false;
  bool authenticated = false;
  sqlite3_stmt *st = NULL;

  if (sqlite3_prepare_v2(db,
        "SELECT encrypted_nsec, nonce FROM agents;",
        -1, &st, NULL) == SQLITE_OK) {
    while (!authenticated && sqlite3_step(st) == SQLITE_ROW) {
      saw_blob = true;
      const uint8_t *ct = sqlite3_column_blob(st, 0);
      int ct_len = sqlite3_column_bytes(st, 0);
      const uint8_t *nonce = sqlite3_column_blob(st, 1);
      int nonce_len = sqlite3_column_bytes(st, 1);
      if (ct && nonce && nonce_len == (int)SIGNET_NONCE_LEN &&
          ct_len == (int)(SIGNET_NSEC_LEN + SIGNET_CIPHERTEXT_EXTRA)) {
        uint8_t pt[SIGNET_NSEC_LEN];
        authenticated = crypto_secretbox_open_easy(
                            pt, ct, (size_t)ct_len, nonce, dek) == 0;
        sodium_memzero(pt, sizeof(pt));
      }
    }
    sqlite3_finalize(st);
    st = NULL;
  }

  if (!authenticated) {
    /* Fall through to credential blobs (per-agent keys derived from the DEK).
     * Legacy/corrupt rows must not make a valid backup unrestorable when a
     * later envelope can authenticate the supplied master key. */
    if (sqlite3_prepare_v2(db,
          "SELECT payload, nonce, agent_pubkey FROM secrets;",
          -1, &st, NULL) == SQLITE_OK) {
      while (!authenticated && sqlite3_step(st) == SQLITE_ROW) {
        saw_blob = true;
        const uint8_t *ct = sqlite3_column_blob(st, 0);
        int ct_len = sqlite3_column_bytes(st, 0);
        const uint8_t *nonce = sqlite3_column_blob(st, 1);
        int nonce_len = sqlite3_column_bytes(st, 1);
        const char *pubkey = (const char *)sqlite3_column_text(st, 2);
        if (ct && nonce && pubkey && nonce_len == (int)SIGNET_NONCE_LEN &&
            ct_len > (int)SIGNET_CIPHERTEXT_EXTRA) {
          uint8_t akey[SIGNET_DEK_LEN];
          crypto_generichash(akey, sizeof(akey),
                             (const uint8_t *)pubkey, strlen(pubkey),
                             dek, sizeof(dek));
          size_t pt_len = (size_t)ct_len - SIGNET_CIPHERTEXT_EXTRA;
          uint8_t *pt = malloc(pt_len);
          if (pt) {
            authenticated = crypto_secretbox_open_easy(
                                pt, ct, (size_t)ct_len, nonce, akey) == 0;
            sodium_memzero(pt, pt_len);
            free(pt);
          }
          sodium_memzero(akey, sizeof(akey));
        }
      }
      sqlite3_finalize(st);
    }
  }

  verdict = (!saw_blob || authenticated) ? 0 : -1;
  sodium_memzero(dek, sizeof(dek));
  return verdict;
}

int signet_store_backup(SignetStore *store,
                        const char *backup_path,
                        const char *backup_key) {
  if (!store || !store->open || !store->db || !backup_path || !backup_path[0] ||
      !backup_key)
    return -1;

  /* An encrypted backup needs the SQLCipher layer on the source connection:
   * sqlcipher_export() on plain SQLite would write a PLAINTEXT copy. Fail
   * closed rather than silently produce an unencrypted backup. */
  if (!store->encrypted) {
    g_critical("[signet] backup refused: store at hand is not "
               "SQLCipher-encrypted, an encrypted backup cannot be produced. "
               "Build with -Dsignet_use_sqlcipher=true.");
    return -1;
  }

  /* ATTACH inherits the main connection's open flags; a read-only handle
   * cannot create the backup database. */
  if (sqlite3_db_readonly(store->db, "main") == 1) {
    g_critical("[signet] backup refused: store handle is read-only.");
    return -1;
  }

  if (!signet_key_has_min_entropy(backup_key)) {
    g_critical("[signet] backup refused: backup key must carry at least 32 "
               "bytes of key material (hex, base64, or raw).");
    return -1;
  }

  /* Race-free no-overwrite + restrictive perms: atomically create the target
   * as a fresh empty 0600 regular file (fails on existing files and symlinks).
   * SQLite treats the empty file as a fresh database on ATTACH. Because the
   * target provably did not exist before this call, it can never alias the
   * live database or its sidecars. From here on WE own the file and must
   * remove it on every failure path. */
  if (signet_create_exclusive_0600(backup_path) != 0) {
    g_critical("[signet] backup refused: cannot create '%s' exclusively "
               "(already exists, is a symlink, or directory not writable).",
               backup_path);
    return -1;
  }

  int result = -1;
  bool attached = false;
  sqlite3_mutex *db_mutex = sqlite3_db_mutex(store->db);
  sqlite3_mutex_enter(db_mutex);

  /* Fold any WAL into the main file so the export sees every committed row. */
  (void)sqlite3_exec(store->db, "PRAGMA wal_checkpoint(TRUNCATE);",
                     NULL, NULL, NULL);

  {
    char *attach = sqlite3_mprintf("ATTACH DATABASE %Q AS backup KEY '%q';",
                                   backup_path, backup_key);
    int arc = attach ? sqlite3_exec(store->db, attach, NULL, NULL, NULL)
                     : SQLITE_ERROR;
    if (attach) { sodium_memzero(attach, strlen(attach)); sqlite3_free(attach); }
    if (arc != SQLITE_OK) goto done;
    attached = true;
  }

  if (sqlite3_exec(store->db, "SELECT sqlcipher_export('backup');",
                   NULL, NULL, NULL) != SQLITE_OK)
    goto done;

  result = 0;
done:
  if (attached) {
    /* A failed DETACH would leave the backup attachment (and its key) live on
     * the shared daemon connection — treat it as a hard failure. */
    if (sqlite3_exec(store->db, "DETACH DATABASE backup;",
                     NULL, NULL, NULL) != SQLITE_OK) {
      g_critical("[signet] backup: DETACH failed: %s",
                 sqlite3_errmsg(store->db));
      result = -1;
    }
  }
  sqlite3_mutex_leave(db_mutex);

  if (result != 0) {
    remove(backup_path); /* never leave a partial backup behind */
    return -1;
  }

  /* Verify on an independent connection before reporting success: encrypted
   * on disk (no plaintext header), readable with the backup key, and a full
   * integrity_check passes. Then make it durable — a backup whose durability
   * is unknown is not a backup, so fsync failures are failures. */
  if (signet_file_is_plain_sqlite(backup_path) ||
      !signet_verify_encrypted_db(backup_path, backup_key)) {
    g_critical("[signet] backup verification FAILED for '%s'; deleting it.",
               backup_path);
    remove(backup_path);
    return -1;
  }

  if (signet_fsync_file_rc(backup_path) != 0) {
    g_critical("[signet] backup: fsync of '%s' failed; deleting it.",
               backup_path);
    remove(backup_path);
    return -1;
  }
  signet_fsync_parent_dir(backup_path);
  return 0;
}

int signet_store_restore_backup(const char *backup_path,
                                const char *backup_key,
                                const char *db_path,
                                const char *master_key) {
  if (!backup_path || !backup_key || !db_path || !db_path[0] || !master_key)
    return -1;
  if (sodium_init() < 0) return -1;

  int result = -1;
  sqlite3 *src = NULL;
  bool attached = false;
  char *tmp_path = sqlite3_mprintf("%s.restoring", db_path);
  char *pre_path = sqlite3_mprintf("%s.pre-restore", db_path);
  if (!tmp_path || !pre_path) goto done;

  /* The restored DB is keyed by master_key; enforce the same entropy rule the
   * store applies at open time so restore cannot downgrade key strength. */
  if (!signet_key_has_min_entropy(master_key)) {
    g_critical("[signet] restore refused: master key must carry at least 32 "
               "bytes of key material.");
    goto done;
  }

  /* Alias guard: the backup must not BE the live database, the working file,
   * or the pre-restore slot — lexically or by inode — otherwise the cleanup
   * steps below would destroy the very file being restored. */
  if (strcmp(backup_path, db_path) == 0 ||
      strcmp(backup_path, tmp_path) == 0 ||
      strcmp(backup_path, pre_path) == 0 ||
      signet_same_file(backup_path, db_path) ||
      signet_same_file(backup_path, tmp_path) ||
      signet_same_file(backup_path, pre_path)) {
    g_critical("[signet] restore refused: backup path '%s' aliases the target "
               "database or its working files.", backup_path);
    goto done;
  }

  /* The backup must be an encrypted database that opens with backup_key. */
  if (signet_file_is_plain_sqlite(backup_path)) {
    g_critical("[signet] restore refused: '%s' is a PLAINTEXT SQLite file, "
               "not an encrypted backup.", backup_path);
    goto done;
  }
  if (!signet_verify_encrypted_db(backup_path, backup_key)) {
    g_critical("[signet] restore refused: '%s' does not open with the given "
               "backup key (wrong key, corrupt, or not a Signet backup).",
               backup_path);
    goto done;
  }

  remove(tmp_path); /* clear any leftover from a previous aborted run */

  /* Create the working file exclusively with 0600 perms; SQLite treats the
   * fresh empty file as a new database on ATTACH, so no SQLITE_OPEN_CREATE is
   * needed on the source connection (which also guarantees a vanished/replaced
   * backup path cannot be silently recreated as an empty database). */
  if (signet_create_exclusive_0600(tmp_path) != 0) {
    g_critical("[signet] restore: cannot create working file '%s'.", tmp_path);
    goto done;
  }

  if (sqlite3_open_v2(backup_path, &src,
                      SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK || !src)
    goto done;
  {
    char *kp = sqlite3_mprintf("PRAGMA key = '%q';", backup_key);
    if (!kp) goto done;
    (void)sqlite3_exec(src, kp, NULL, NULL, NULL);
    sodium_memzero(kp, strlen(kp));
    sqlite3_free(kp);
  }
  if (sqlite3_exec(src, "SELECT count(*) FROM sqlite_master;",
                   NULL, NULL, NULL) != SQLITE_OK)
    goto done;

  /* The envelope blobs inside the backup are bound to the DEK of the master
   * key that was active when it was taken. Authenticate one of them against
   * the SUPPLIED master key now — otherwise a wrong (but strong) master key
   * would re-key the SQLCipher layer successfully and produce a "restored"
   * store whose payloads can never be decrypted. */
  if (signet_check_envelope_master(src, master_key) != 0) {
    g_critical("[signet] restore refused: the supplied master key does not "
               "match the envelope key material inside '%s' (backups must be "
               "restored with the master key that was active when they were "
               "taken).", backup_path);
    goto done;
  }
  {
    char *attach = sqlite3_mprintf("ATTACH DATABASE %Q AS restored KEY '%q';",
                                   tmp_path, master_key);
    int arc = attach ? sqlite3_exec(src, attach, NULL, NULL, NULL)
                     : SQLITE_ERROR;
    if (attach) { sodium_memzero(attach, strlen(attach)); sqlite3_free(attach); }
    if (arc != SQLITE_OK) goto done;
    attached = true;
  }
  if (sqlite3_exec(src, "SELECT sqlcipher_export('restored');",
                   NULL, NULL, NULL) != SQLITE_OK)
    goto done;
  (void)sqlite3_exec(src, "DETACH DATABASE restored;", NULL, NULL, NULL);
  attached = false;
  sqlite3_close(src);
  src = NULL;

  /* Verify the restored database opens with the master key, then flush it. */
  if (!signet_verify_encrypted_db(tmp_path, master_key)) {
    g_critical("[signet] restore verification FAILED for '%s'.", tmp_path);
    goto done;
  }
  if (signet_fsync_file_rc(tmp_path) != 0) {
    g_critical("[signet] restore: fsync of '%s' failed.", tmp_path);
    goto done;
  }

  /* Handle an existing database at db_path before the swap:
   * 1) If it opens with master_key, take an exclusive lock (refusing while a
   *    running daemon holds the store) and fold its WAL into the main file so
   *    the .pre-restore copy is complete and stale sidecars become empty.
   * 2) If it does NOT open with master_key (lost/rotated key — the very
   *    scenario restore exists for), preserve any -wal sidecar verbatim next
   *    to the .pre-restore copy instead. */
  if (g_file_test(db_path, G_FILE_TEST_EXISTS)) {
    bool folded = false;
    sqlite3 *old = NULL;
    if (sqlite3_open_v2(db_path, &old, SQLITE_OPEN_READWRITE, NULL) ==
            SQLITE_OK && old) {
      char *kp = sqlite3_mprintf("PRAGMA key = '%q';", master_key);
      if (kp) {
        (void)sqlite3_exec(old, kp, NULL, NULL, NULL);
        sodium_memzero(kp, strlen(kp));
        sqlite3_free(kp);
        if (sqlite3_exec(old, "SELECT count(*) FROM sqlite_master;",
                         NULL, NULL, NULL) == SQLITE_OK) {
          /* Keyed read works: insist on exclusivity — a live daemon must
           * block the restore rather than race it. */
          (void)sqlite3_busy_timeout(old, 2000);
          if (sqlite3_exec(old, "PRAGMA locking_mode=EXCLUSIVE;",
                           NULL, NULL, NULL) != SQLITE_OK ||
              sqlite3_exec(old, "BEGIN IMMEDIATE; COMMIT;",
                           NULL, NULL, NULL) != SQLITE_OK) {
            g_critical("[signet] restore refused: could not get an exclusive "
                       "lock on '%s' (is signetd still running?).", db_path);
            sqlite3_close(old);
            goto done;
          }
          (void)sqlite3_exec(old, "PRAGMA wal_checkpoint(TRUNCATE);",
                             NULL, NULL, NULL);
          (void)sqlite3_exec(old, "PRAGMA journal_mode=DELETE;",
                             NULL, NULL, NULL);
          folded = true;
        }
      }
      sqlite3_close(old);
    }

    remove(pre_path);
    if (link(db_path, pre_path) != 0 &&
        signet_copy_file(db_path, pre_path) != 0)
      goto done;
    signet_fsync_file(pre_path);

    if (!folded) {
      /* Could not fold the WAL (foreign key): preserve it alongside the
       * pre-restore copy so no committed state is discarded. */
      char *w = sqlite3_mprintf("%s-wal", db_path);
      char *pw = sqlite3_mprintf("%s-wal", pre_path);
      if (w && pw && g_file_test(w, G_FILE_TEST_EXISTS)) {
        if (signet_copy_file(w, pw) != 0) {
          sqlite3_free(w); sqlite3_free(pw);
          goto done;
        }
        signet_fsync_file(pw);
      }
      sqlite3_free(w);
      sqlite3_free(pw);
    }
  }

  /* Remove stale sidecars so the restored DB is never paired with a previous
   * database's WAL/-shm (already folded or preserved above). */
  { char *w = sqlite3_mprintf("%s-wal", db_path); if (w) { remove(w); sqlite3_free(w); }
    char *s = sqlite3_mprintf("%s-shm", db_path); if (s) { remove(s); sqlite3_free(s); } }

  if (rename(tmp_path, db_path) != 0) goto done;
  signet_fsync_parent_dir(db_path);

  result = 0;
done:
  if (attached && src)
    (void)sqlite3_exec(src, "DETACH DATABASE restored;", NULL, NULL, NULL);
  if (src) sqlite3_close(src);
  if (result != 0 && tmp_path) remove(tmp_path); /* never leave a partial temp */
  sqlite3_free(tmp_path);
  sqlite3_free(pre_path);
  return result;
}

void signet_store_close(SignetStore *store) {
  if (!store) return;

  if (store->db) {
    sqlite3_close(store->db);
    store->db = NULL;
  }

  sodium_memzero(store->dek, SIGNET_DEK_LEN);
  sodium_munlock(store->dek, SIGNET_DEK_LEN);

  store->open = false;
  free(store);
}

bool signet_store_is_encrypted(const SignetStore *store) {
  return store && store->encrypted;
}

bool signet_store_is_open(const SignetStore *store) {
  return store && store->open && store->db;
}

static int signet_store_put_agent_ex_unchecked(SignetStore *store,
                              const char *agent_id,
                              const uint8_t *secret_key,
                              size_t secret_key_len,
                              const char *connect_secret,
                              const char *pubkey_hex,
                              const char *provenance,
                              int64_t now) {
  if (!store || !store->open || !agent_id || !secret_key) return -1;
  if (secret_key_len != SIGNET_NSEC_LEN) return -1;

  /* Validate/canonicalize the pubkey: the unique index and
   * signet_store_pubkey_in_use() compare bytewise, so a mixed-case value
   * would bypass both. Non-empty pubkeys must be exactly 64 hex chars and
   * are stored lowercase. */
  char canonical_pubkey[65] = {0};
  bool have_pubkey = (pubkey_hex && pubkey_hex[0]);
  if (have_pubkey) {
    if (strlen(pubkey_hex) != 64) return -1;
    for (int i = 0; i < 64; i++) {
      char c = pubkey_hex[i];
      if (!g_ascii_isxdigit(c)) return -1;
      canonical_pubkey[i] = (char)g_ascii_tolower(c);
    }
    canonical_pubkey[64] = '\0';
  }

  /* Generate random nonce. */
  uint8_t nonce[SIGNET_NONCE_LEN];
  randombytes_buf(nonce, sizeof(nonce));

  /* Encrypt the secret key with the DEK. */
  size_t ct_len = SIGNET_NSEC_LEN + SIGNET_CIPHERTEXT_EXTRA;
  uint8_t *ciphertext = (uint8_t *)malloc(ct_len);
  if (!ciphertext) return -1;

  if (crypto_secretbox_easy(ciphertext, secret_key, SIGNET_NSEC_LEN,
                            nonce, store->dek) != 0) {
    free(ciphertext);
    return -1;
  }

  /* Upsert keyed on agent_id. Deliberately NOT "INSERT OR REPLACE": OR
   * REPLACE resolves a violation of ANY unique constraint by DELETING the
   * conflicting row, so with the unique pubkey/connect_secret indexes a
   * same-pubkey (or same-secret) insert would silently destroy the OTHER
   * agent's row.
   *
   * Avoid modern "ON CONFLICT ... DO UPDATE" syntax here too: deployed
   * SQLCipher builds may expose an older SQLite parser even when plain
   * libsqlite3 on the host accepts it. A two-step UPDATE then INSERT keeps
   * same-agent replacement working while preserving unique-constraint
   * failures for pubkey/connect_secret collisions with other agents. */
  const char *update_sql =
    "UPDATE agents SET "
    "  encrypted_nsec = ?, "
    "  nonce = ?, "
    "  algo = 'xsalsa20poly1305', "
    "  connect_secret = ?, "
    "  created_at = ?, "
    "  last_used = 0, "
    "  pubkey = ?, "
    "  provenance = ? "
    "WHERE agent_id = ?;";

  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(store->db, update_sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    sodium_memzero(ciphertext, ct_len);
    free(ciphertext);
    return -1;
  }

  sqlite3_bind_blob(stmt, 1, ciphertext, (int)ct_len, SQLITE_TRANSIENT);
  sqlite3_bind_blob(stmt, 2, nonce, SIGNET_NONCE_LEN, SQLITE_TRANSIENT);
  if (connect_secret && connect_secret[0]) {
    sqlite3_bind_text(stmt, 3, connect_secret, -1, SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_null(stmt, 3);
  }
  sqlite3_bind_int64(stmt, 4, now);
  if (have_pubkey) {
    sqlite3_bind_text(stmt, 5, canonical_pubkey, -1, SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_null(stmt, 5);
  }
  sqlite3_bind_text(stmt, 6, (provenance && provenance[0]) ? provenance : "provisioned",
                    -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 7, agent_id, -1, SQLITE_TRANSIENT);

  rc = sqlite3_step(stmt);
  int updated = sqlite3_changes(store->db);
  sqlite3_finalize(stmt);

  if (rc == SQLITE_DONE && updated == 0) {
    const char *insert_sql =
      "INSERT INTO agents "
      "(agent_id, encrypted_nsec, nonce, algo, connect_secret, created_at, last_used, pubkey, provenance) "
      "VALUES (?, ?, ?, 'xsalsa20poly1305', ?, ?, 0, ?, ?);";
    rc = sqlite3_prepare_v2(store->db, insert_sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
      sodium_memzero(ciphertext, ct_len);
      free(ciphertext);
      return -1;
    }

    sqlite3_bind_text(stmt, 1, agent_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_blob(stmt, 2, ciphertext, (int)ct_len, SQLITE_TRANSIENT);
    sqlite3_bind_blob(stmt, 3, nonce, SIGNET_NONCE_LEN, SQLITE_TRANSIENT);
    if (connect_secret && connect_secret[0]) {
      sqlite3_bind_text(stmt, 4, connect_secret, -1, SQLITE_TRANSIENT);
    } else {
      sqlite3_bind_null(stmt, 4);
    }
    sqlite3_bind_int64(stmt, 5, now);
    if (have_pubkey) {
      sqlite3_bind_text(stmt, 6, canonical_pubkey, -1, SQLITE_TRANSIENT);
    } else {
      sqlite3_bind_null(stmt, 6);
    }
    sqlite3_bind_text(stmt, 7, (provenance && provenance[0]) ? provenance : "provisioned",
                      -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }

  sodium_memzero(ciphertext, ct_len);
  free(ciphertext);

  if (rc == SQLITE_DONE) return 0;
  /* Unique-constraint violation: the pubkey or connect_secret is already
   * bound to a DIFFERENT agent (same-agent replacements are handled by the
   * UPDATE path above and never reach the INSERT). Use the extended errcode so
   * future non-uniqueness constraints are not misreported as conflicts. */
  int xerr = sqlite3_extended_errcode(store->db);
  if (xerr == SQLITE_CONSTRAINT_UNIQUE || xerr == SQLITE_CONSTRAINT_PRIMARYKEY)
    return 1;
  return -1;
}

/* A spent pairing secret is still a credential for its bound client. Check
 * indexed pending plaintext, bound hashes, and spent hashes inside the writer
 * transaction; no concurrent pairing can slip between this check and write.
 * The connection mutex is held by the caller. */
static int signet_store_secret_in_use(SignetStore *store, const char *secret) {
  if (!secret || !secret[0]) return 0;
  char *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, secret, -1);
  if (!hash) return -1;
  const char *queries[] = {
      "SELECT 1 FROM agents WHERE connect_secret = ? LIMIT 1;",
      "SELECT 1 FROM agent_clients WHERE bound_secret_hash = ? LIMIT 1;",
      "SELECT 1 FROM spent_connect_secrets WHERE secret_hash = ? LIMIT 1;"};
  int result = 0;
  for (size_t i = 0; i < G_N_ELEMENTS(queries) && result == 0; i++) {
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(store->db, queries[i], -1, &stmt, NULL) != SQLITE_OK) {
      result = -1;
      break;
    }
    if (sqlite3_bind_text(stmt, 1, i == 0 ? secret : hash, -1,
                          SQLITE_TRANSIENT) != SQLITE_OK) {
      sqlite3_finalize(stmt);
      result = -1;
      break;
    }
    int step = sqlite3_step(stmt);
    if (step == SQLITE_ROW) result = 1;
    else if (step != SQLITE_DONE) result = -1;
    sqlite3_finalize(stmt);
  }
  sodium_memzero(hash, strlen(hash));
  g_free(hash);
  return result;
}

int signet_store_put_agent_ex(SignetStore *store, const char *agent_id,
                              const uint8_t *secret_key, size_t secret_key_len,
                              const char *connect_secret, const char *pubkey_hex,
                              const char *provenance, int64_t now) {
  if (!store || !store->open || !store->db) return -1;
  sqlite3_mutex_enter(sqlite3_db_mutex(store->db));
  int rc = -1;
  if (sqlite3_exec(store->db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) == SQLITE_OK) {
    int used = signet_store_secret_in_use(store, connect_secret);
    if (used == 0)
      rc = signet_store_put_agent_ex_unchecked(store, agent_id, secret_key,
                                                secret_key_len, connect_secret,
                                                pubkey_hex, provenance, now);
    else rc = used;
    if (sqlite3_exec(store->db, rc == 0 ? "COMMIT;" : "ROLLBACK;",
                     NULL, NULL, NULL) != SQLITE_OK) {
      (void)sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
      rc = -1;
    }
  }
  sqlite3_mutex_leave(sqlite3_db_mutex(store->db));
  return rc;
}

int signet_store_put_agent(SignetStore *store,
                           const char *agent_id,
                           const uint8_t *secret_key,
                           size_t secret_key_len,
                           const char *connect_secret,
                           int64_t now) {
  return signet_store_put_agent_ex(store, agent_id, secret_key, secret_key_len,
                                   connect_secret, NULL, "provisioned", now);
}

int signet_store_restore_agent_key(SignetStore *store,
                                   const char *agent_id,
                                   const uint8_t secret_key[32],
                                   const char *pubkey_hex,
                                   const char *provenance) {
  if (!store || !store->open || !agent_id || !secret_key || !pubkey_hex ||
      strlen(pubkey_hex) != 64) return -1;

  char canonical_pubkey[65];
  for (int i = 0; i < 64; i++) {
    if (!g_ascii_isxdigit(pubkey_hex[i])) return -1;
    canonical_pubkey[i] = (char)g_ascii_tolower(pubkey_hex[i]);
  }
  canonical_pubkey[64] = '\0';

  bool in_use = false;
  if (signet_store_pubkey_in_use(store, canonical_pubkey, agent_id, &in_use) != 0)
    return -1;
  if (in_use) return 1;

  uint8_t nonce[SIGNET_NONCE_LEN];
  randombytes_buf(nonce, sizeof(nonce));
  const size_t ct_len = SIGNET_NSEC_LEN + SIGNET_CIPHERTEXT_EXTRA;
  uint8_t ciphertext[SIGNET_NSEC_LEN + SIGNET_CIPHERTEXT_EXTRA];
  if (crypto_secretbox_easy(ciphertext, secret_key, SIGNET_NSEC_LEN,
                            nonce, store->dek) != 0) return -1;

  const char *sql =
      "UPDATE agents SET encrypted_nsec=?, nonce=?, algo='xsalsa20poly1305', "
      "pubkey=?, provenance=? WHERE agent_id=?;";
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL);
  if (rc == SQLITE_OK) {
    sqlite3_bind_blob(stmt, 1, ciphertext, (int)ct_len, SQLITE_TRANSIENT);
    sqlite3_bind_blob(stmt, 2, nonce, SIGNET_NONCE_LEN, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, canonical_pubkey, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4,
                      (provenance && provenance[0]) ? provenance : "restored",
                      -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, agent_id, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
  }
  int changed = sqlite3_changes(store->db);
  if (stmt) sqlite3_finalize(stmt);
  sodium_memzero(ciphertext, sizeof(ciphertext));
  sodium_memzero(nonce, sizeof(nonce));
  if (rc != SQLITE_DONE) {
    int xerr = sqlite3_extended_errcode(store->db);
    return (xerr == SQLITE_CONSTRAINT_UNIQUE ||
            xerr == SQLITE_CONSTRAINT_PRIMARYKEY) ? 1 : -1;
  }
  return changed == 1 ? 0 : 1;
}

int signet_store_pubkey_in_use(SignetStore *store,
                               const char *pubkey_hex,
                               const char *exclude_agent_id,
                               bool *out_in_use) {
  if (out_in_use) *out_in_use = false;
  if (!store || !store->open || !pubkey_hex || !pubkey_hex[0] || !out_in_use) return -1;

  const char *sql = exclude_agent_id
      ? "SELECT 1 FROM agents WHERE pubkey = ? AND agent_id != ? LIMIT 1;"
      : "SELECT 1 FROM agents WHERE pubkey = ? LIMIT 1;";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
  sqlite3_bind_text(stmt, 1, pubkey_hex, -1, SQLITE_TRANSIENT);
  if (exclude_agent_id) sqlite3_bind_text(stmt, 2, exclude_agent_id, -1, SQLITE_TRANSIENT);
  int rc = sqlite3_step(stmt);
  if (rc == SQLITE_ROW) *out_in_use = true;
  sqlite3_finalize(stmt);
  return (rc == SQLITE_ROW || rc == SQLITE_DONE) ? 0 : -1;
}

int signet_store_get_agent(SignetStore *store,
                           const char *agent_id,
                           SignetAgentRecord *out_record) {
  if (!store || !store->open || !agent_id || !out_record) return -1;
  memset(out_record, 0, sizeof(*out_record));

  const char *sql =
    "SELECT encrypted_nsec, nonce, created_at, last_used, connect_secret FROM agents WHERE agent_id = ?;";

  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) return -1;

  sqlite3_bind_text(stmt, 1, agent_id, -1, SQLITE_TRANSIENT);

  rc = sqlite3_step(stmt);
  if (rc != SQLITE_ROW) {
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE) ? 1 : -1; /* 1 = not found */
  }

  /* Extract encrypted blob and nonce. */
  const uint8_t *ct = (const uint8_t *)sqlite3_column_blob(stmt, 0);
  int ct_len = sqlite3_column_bytes(stmt, 0);
  const uint8_t *nonce = (const uint8_t *)sqlite3_column_blob(stmt, 1);
  int nonce_len = sqlite3_column_bytes(stmt, 1);
  int64_t created_at = sqlite3_column_int64(stmt, 2);
  int64_t last_used = sqlite3_column_int64(stmt, 3);

  if (!ct || ct_len != (int)(SIGNET_NSEC_LEN + SIGNET_CIPHERTEXT_EXTRA) ||
      !nonce || nonce_len != SIGNET_NONCE_LEN) {
    sqlite3_finalize(stmt);
    return -1;
  }

  /* Decrypt the secret key. Allocate in locked memory. */
  uint8_t *plaintext = (uint8_t *)sodium_malloc(SIGNET_NSEC_LEN);
  if (!plaintext) {
    sqlite3_finalize(stmt);
    return -1;
  }

  if (crypto_secretbox_open_easy(plaintext, ct, (size_t)ct_len,
                                  nonce, store->dek) != 0) {
    sodium_free(plaintext);
    sqlite3_finalize(stmt);
    return -1; /* decryption failed (tampered or wrong key) */
  }

  /* Read connect_secret (column 4, may be NULL). */
  const char *cs = (const char *)sqlite3_column_text(stmt, 4);

  out_record->agent_id = g_strdup(agent_id);
  out_record->secret_key = plaintext;
  out_record->secret_key_len = SIGNET_NSEC_LEN;
  out_record->connect_secret = cs ? g_strdup(cs) : NULL;
  out_record->created_at = created_at;
  out_record->last_used = last_used;

  sqlite3_finalize(stmt);
  return 0;
}

int signet_store_delete_agent(SignetStore *store, const char *agent_id) {
  if (!store || !store->open || !agent_id) return -1;

  const char *sql = "DELETE FROM agents WHERE agent_id = ?;";
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) return -1;

  sqlite3_bind_text(stmt, 1, agent_id, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(stmt);
  int changes = sqlite3_changes(store->db);
  sqlite3_finalize(stmt);

  if (rc != SQLITE_DONE) return -1;
  return (changes > 0) ? 0 : 1; /* 1 = not found */
}

int signet_store_list_agents(SignetStore *store, char ***out_ids, size_t *out_count) {
  if (!store || !store->open || !out_ids || !out_count) return -1;

  *out_ids = NULL;
  *out_count = 0;

  const char *sql = "SELECT agent_id FROM agents ORDER BY created_at;";
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) return -1;

  GPtrArray *arr = g_ptr_array_new_with_free_func(NULL); /* elements freed manually */

  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    const char *id = (const char *)sqlite3_column_text(stmt, 0);
    if (id) g_ptr_array_add(arr, g_strdup(id));
  }

  sqlite3_finalize(stmt);

  if (rc != SQLITE_DONE) {
    for (guint i = 0; i < arr->len; i++) g_free(g_ptr_array_index(arr, i));
    g_ptr_array_free(arr, TRUE);
    return -1;
  }

  size_t count = arr->len;
  char **ids = (char **)calloc(count + 1, sizeof(char *));
  if (!ids && count > 0) {
    for (guint i = 0; i < arr->len; i++) g_free(g_ptr_array_index(arr, i));
    g_ptr_array_free(arr, TRUE);
    return -1;
  }

  for (size_t i = 0; i < count; i++) {
    ids[i] = (char *)g_ptr_array_index(arr, (guint)i);
  }

  g_ptr_array_free(arr, TRUE); /* elements transferred to ids */

  *out_ids = ids;
  *out_count = count;
  return 0;
}

int signet_store_list_agents_missing_pubkey(SignetStore *store,
                                            char ***out_ids,
                                            size_t *out_count) {
  if (!store || !store->open || !out_ids || !out_count) return -1;

  *out_ids = NULL;
  *out_count = 0;

  /* Legacy rows created before the v3.1 pubkey column have pubkey NULL (or
   * empty). These are invisible to signet_store_pubkey_in_use collision
   * checks until backfilled. */
  const char *sql =
      "SELECT agent_id FROM agents WHERE pubkey IS NULL OR pubkey = '' "
      "ORDER BY created_at;";
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) return -1;

  GPtrArray *arr = g_ptr_array_new_with_free_func(NULL); /* elements freed manually */

  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    const char *id = (const char *)sqlite3_column_text(stmt, 0);
    if (id) g_ptr_array_add(arr, g_strdup(id));
  }

  sqlite3_finalize(stmt);

  if (rc != SQLITE_DONE) {
    for (guint i = 0; i < arr->len; i++) g_free(g_ptr_array_index(arr, i));
    g_ptr_array_free(arr, TRUE);
    return -1;
  }

  size_t count = arr->len;
  char **ids = (char **)calloc(count + 1, sizeof(char *));
  if (!ids && count > 0) {
    for (guint i = 0; i < arr->len; i++) g_free(g_ptr_array_index(arr, i));
    g_ptr_array_free(arr, TRUE);
    return -1;
  }

  for (size_t i = 0; i < count; i++) {
    ids[i] = (char *)g_ptr_array_index(arr, (guint)i);
  }

  g_ptr_array_free(arr, TRUE); /* elements transferred to ids */

  *out_ids = ids;
  *out_count = count;
  return 0;
}

int signet_store_set_agent_pubkey(SignetStore *store,
                                  const char *agent_id,
                                  const char *pubkey_hex) {
  if (!store || !store->open || !agent_id || !agent_id[0] ||
      !pubkey_hex || strlen(pubkey_hex) != 64) {
    return -1;
  }

  /* Validate and canonicalize: all 64 chars must be hex, stored lowercase.
   * signet_store_pubkey_in_use() compares with plain SQL equality, so a
   * mixed-case or non-hex value would silently miss collisions. */
  char canonical[65];
  for (int i = 0; i < 64; i++) {
    char c = pubkey_hex[i];
    if (!g_ascii_isxdigit(c)) return -1;
    canonical[i] = (char)g_ascii_tolower(c);
  }
  canonical[64] = '\0';

  /* Backfill-only: never overwrite an already-populated pubkey. Provision,
   * adopt, and rotate all record the pubkey at write time; this exists solely
   * to repair legacy rows. */
  const char *sql =
      "UPDATE agents SET pubkey = ? "
      "WHERE agent_id = ? AND (pubkey IS NULL OR pubkey = '');";
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) return -1;

  sqlite3_bind_text(stmt, 1, canonical, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(stmt);
  int changes = sqlite3_changes(store->db);
  sqlite3_finalize(stmt);

  if (rc != SQLITE_DONE) {
    /* Unique-index violation: this pubkey is already bound to ANOTHER agent
     * (duplicate legacy custody keys). Distinct from a generic store error so
     * the backfill pass can count it per-row instead of aborting. */
    int xerr = sqlite3_extended_errcode(store->db);
    if (xerr == SQLITE_CONSTRAINT_UNIQUE) return 2;
    return -1;
  }
  return (changes > 0) ? 0 : 1; /* 1 = not found or pubkey already set */
}

/* Canonicalize a 64-hex pubkey to lowercase. Returns false if malformed. */
static bool signet_store_canonical_pubkey(const char *pubkey_hex, char out[65]) {
  if (!pubkey_hex || strlen(pubkey_hex) != 64) return false;
  for (int i = 0; i < 64; i++) {
    char c = pubkey_hex[i];
    if (!g_ascii_isxdigit(c)) return false;
    out[i] = (char)g_ascii_tolower(c);
  }
  out[64] = '\0';
  return true;
}

/* sha256 hex of a pairing secret (or NULL). Caller g_free. */
static char *signet_store_secret_hash(const char *secret) {
  if (!secret || !secret[0]) return NULL;
  return g_compute_checksum_for_string(G_CHECKSUM_SHA256, secret, -1);
}

/* Internal bind (no argument re-validation), used inside the consume
 * transaction and by the public wrapper. agent_pubkey/pairing secret hash
 * may be NULL. */
static int signet_store_bind_client_stmt(SignetStore *store,
                                         const char *agent_id,
                                         const char *agent_pubkey,
                                         const char *client_pubkey_canonical,
                                         const char *secret_hash,
                                         int64_t now) {
  /* Upsert without SQLite 3.24+ ON CONFLICT ... DO UPDATE syntax: SQLCipher
   * deployments can link older SQLite parsers. Re-pairing (authorized by a
   * fresh one-time secret) rebinds the client key and clears prior revocation
   * -- a new secret IS the recovery path from a revoked binding. */
  const char *update_sql =
      "UPDATE agent_clients SET "
      "  agent_id = ?, "
      "  agent_pubkey = ?, "
      "  bound_secret_hash = ?, "
      "  bound_at = ?, "
      "  last_used = ?, "
      "  revoked_at = NULL "
      "WHERE client_pubkey = ?;";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(store->db, update_sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
  sqlite3_bind_text(stmt, 1, agent_id, -1, SQLITE_TRANSIENT);
  if (agent_pubkey && agent_pubkey[0]) {
    sqlite3_bind_text(stmt, 2, agent_pubkey, -1, SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_null(stmt, 2);
  }
  if (secret_hash && secret_hash[0]) {
    sqlite3_bind_text(stmt, 3, secret_hash, -1, SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_null(stmt, 3);
  }
  sqlite3_bind_int64(stmt, 4, now);
  sqlite3_bind_int64(stmt, 5, now);
  sqlite3_bind_text(stmt, 6, client_pubkey_canonical, -1, SQLITE_TRANSIENT);
  int rc = sqlite3_step(stmt);
  int changes = sqlite3_changes(store->db);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) return -1;
  if (changes > 0) return 0;

  const char *insert_sql =
      "INSERT INTO agent_clients "
      "(client_pubkey, agent_id, agent_pubkey, bound_secret_hash, bound_at, last_used, revoked_at) "
      "VALUES (?, ?, ?, ?, ?, ?, NULL);";
  stmt = NULL;
  if (sqlite3_prepare_v2(store->db, insert_sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
  sqlite3_bind_text(stmt, 1, client_pubkey_canonical, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
  if (agent_pubkey && agent_pubkey[0]) {
    sqlite3_bind_text(stmt, 3, agent_pubkey, -1, SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_null(stmt, 3);
  }
  if (secret_hash && secret_hash[0]) {
    sqlite3_bind_text(stmt, 4, secret_hash, -1, SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_null(stmt, 4);
  }
  sqlite3_bind_int64(stmt, 5, now);
  sqlite3_bind_int64(stmt, 6, now);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return (rc == SQLITE_DONE) ? 0 : -1;
}

int signet_store_lookup_client_binding(SignetStore *store,
                                       const char *client_pubkey,
                                       int64_t now,
                                       char **out_agent_id,
                                       char **out_bound_secret_hash) {
  if (out_agent_id) *out_agent_id = NULL;
  if (out_bound_secret_hash) *out_bound_secret_hash = NULL;
  if (!store || !store->open || !out_agent_id) return -1;
  char canonical[65];
  if (!signet_store_canonical_pubkey(client_pubkey, canonical)) return 1;

  /* The binding is pinned to the identity pubkey recorded at pairing time:
   * if the agent was rotated, revoked+reprovisioned, or re-adopted under a
   * different key, the pin no longer matches and the old binding conveys
   * NOTHING toward the new identity. */
  const char *sql =
      "SELECT c.agent_id, c.last_used, c.bound_secret_hash "
      "FROM agent_clients c JOIN agents a ON a.agent_id = c.agent_id "
      "WHERE c.client_pubkey = ? AND c.revoked_at IS NULL "
      "  AND c.agent_pubkey IS NOT NULL AND a.pubkey IS NOT NULL "
      "  AND a.pubkey = c.agent_pubkey "
      "LIMIT 1;";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
  sqlite3_bind_text(stmt, 1, canonical, -1, SQLITE_TRANSIENT);
  int rc = sqlite3_step(stmt);
  if (rc == SQLITE_DONE) {
    sqlite3_finalize(stmt);
    return 1; /* not bound, revoked, or identity changed */
  }
  if (rc != SQLITE_ROW) {
    sqlite3_finalize(stmt);
    return -1;
  }
  const char *aid = (const char *)sqlite3_column_text(stmt, 0);
  int64_t last_used = sqlite3_column_int64(stmt, 1);
  const char *bsh = (const char *)sqlite3_column_text(stmt, 2);
  char *copy = aid ? g_strdup(aid) : NULL;
  char *hash_copy = (out_bound_secret_hash && bsh) ? g_strdup(bsh) : NULL;
  sqlite3_finalize(stmt);
  if (!copy) {
    if (hash_copy) sodium_memzero(hash_copy, strlen(hash_copy));
    g_free(hash_copy);
    return -1;
  }

  /* Coalesced last_used touch: the signing hot path must not become a
   * per-request writer (WAL growth/contention), so persist at most once per
   * minute per client. */
  if (now - last_used >= 60) {
    const char *touch_sql =
        "UPDATE agent_clients SET last_used = ? WHERE client_pubkey = ?;";
    sqlite3_stmt *touch = NULL;
    if (sqlite3_prepare_v2(store->db, touch_sql, -1, &touch, NULL) == SQLITE_OK) {
      sqlite3_bind_int64(touch, 1, now);
      sqlite3_bind_text(touch, 2, canonical, -1, SQLITE_TRANSIENT);
      (void)sqlite3_step(touch);
      sqlite3_finalize(touch);
    }
  }

  *out_agent_id = copy;
  if (out_bound_secret_hash) *out_bound_secret_hash = hash_copy;
  else { if (hash_copy) sodium_memzero(hash_copy, strlen(hash_copy)); g_free(hash_copy); }
  return 0;
}

int signet_store_revoke_client(SignetStore *store,
                               const char *client_pubkey,
                               int64_t now) {
  if (!store || !store->open) return -1;
  char canonical[65];
  if (!signet_store_canonical_pubkey(client_pubkey, canonical)) return -1;

  const char *sql =
      "UPDATE agent_clients SET revoked_at = ? "
      "WHERE client_pubkey = ? AND revoked_at IS NULL;";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
  sqlite3_bind_int64(stmt, 1, now);
  sqlite3_bind_text(stmt, 2, canonical, -1, SQLITE_TRANSIENT);
  int rc = sqlite3_step(stmt);
  int changes = sqlite3_changes(store->db);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) return -1;
  return (changes > 0) ? 0 : 1; /* 1 = not found or already revoked */
}

int signet_store_revoke_agent_clients(SignetStore *store,
                                      const char *agent_id,
                                      int64_t now) {
  if (!store || !store->open || !agent_id || !agent_id[0]) return -1;

  const char *sql =
      "UPDATE agent_clients SET revoked_at = ? "
      "WHERE agent_id = ? AND revoked_at IS NULL;";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
  sqlite3_bind_int64(stmt, 1, now);
  sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
  int rc = sqlite3_step(stmt);
  int changes = sqlite3_changes(store->db);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) return -1;
  return changes; /* number of bindings revoked (>= 0) */
}

int signet_store_list_clients(SignetStore *store,
                              const char *agent_id,
                              SignetClientBinding **out_list,
                              size_t *out_count) {
  if (out_list) *out_list = NULL;
  if (out_count) *out_count = 0;
  if (!store || !store->open || !agent_id || !agent_id[0] ||
      !out_list || !out_count) {
    return -1;
  }

  const char *sql =
      "SELECT client_pubkey, bound_at, last_used, revoked_at "
      "FROM agent_clients WHERE agent_id = ? ORDER BY bound_at;";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
  sqlite3_bind_text(stmt, 1, agent_id, -1, SQLITE_TRANSIENT);

  GArray *arr = g_array_new(FALSE, TRUE, sizeof(SignetClientBinding));
  int rc;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    SignetClientBinding b;
    memset(&b, 0, sizeof(b));
    const char *pk = (const char *)sqlite3_column_text(stmt, 0);
    b.client_pubkey = pk ? g_strdup(pk) : NULL;
    b.bound_at = sqlite3_column_int64(stmt, 1);
    b.last_used = sqlite3_column_int64(stmt, 2);
    b.revoked_at = (sqlite3_column_type(stmt, 3) == SQLITE_NULL)
                       ? 0 : sqlite3_column_int64(stmt, 3);
    g_array_append_val(arr, b);
  }
  sqlite3_finalize(stmt);

  if (rc != SQLITE_DONE) {
    for (guint i = 0; i < arr->len; i++)
      g_free(g_array_index(arr, SignetClientBinding, i).client_pubkey);
    g_array_free(arr, TRUE);
    return -1;
  }

  *out_count = arr->len;
  *out_list = (SignetClientBinding *)g_array_free(arr, FALSE);
  if (*out_count == 0 && *out_list) { g_free(*out_list); *out_list = NULL; }
  return 0;
}

void signet_client_binding_list_free(SignetClientBinding *list, size_t count) {
  if (!list) return;
  for (size_t i = 0; i < count; i++) g_free(list[i].client_pubkey);
  g_free(list);
}

int signet_store_touch_agent(SignetStore *store, const char *agent_id, int64_t now) {
  if (!store || !store->open || !agent_id) return -1;

  const char *sql = "UPDATE agents SET last_used = ? WHERE agent_id = ?;";
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) return -1;

  sqlite3_bind_int64(stmt, 1, now);
  sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  return (rc == SQLITE_DONE) ? 0 : -1;
}


static bool signet_store_valid_pubkey_hex(const char *pubkey_hex) {
  if (!pubkey_hex || strlen(pubkey_hex) != 64) return false;
  for (size_t i = 0; i < 64; i++)
    if (!g_ascii_isxdigit(pubkey_hex[i])) return false;
  return true;
}

int signet_store_seed_provisioners(SignetStore *store,
                                   const char *const *pubkeys,
                                   size_t count,
                                   int64_t now) {
  if (!store || !store->open || !store->db || !pubkeys || count == 0)
    return -1;
  if (sqlite3_exec(store->db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK)
    return -1;

  sqlite3_stmt *check = NULL;
  int rc = sqlite3_prepare_v2(
      store->db, "SELECT 1 FROM policy_state WHERE name='provisioners';",
      -1, &check, NULL);
  bool initialized = rc == SQLITE_OK && sqlite3_step(check) == SQLITE_ROW;
  sqlite3_finalize(check);
  if (rc != SQLITE_OK) goto fail;
  if (initialized) {
    if (sqlite3_exec(store->db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK)
      goto fail_no_tx;
    return 1;
  }

  sqlite3_stmt *insert = NULL;
  rc = sqlite3_prepare_v2(
      store->db,
      "INSERT OR IGNORE INTO provisioners(pubkey_hex,granted_at,granted_by) "
      "VALUES(?1,?2,'env-seed');",
      -1, &insert, NULL);
  if (rc != SQLITE_OK) goto fail;
  for (size_t i = 0; i < count; i++) {
    if (!signet_store_valid_pubkey_hex(pubkeys[i])) {
      sqlite3_finalize(insert);
      goto fail;
    }
    sqlite3_bind_text(insert, 1, pubkeys[i], -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(insert, 2, now);
    rc = sqlite3_step(insert);
    sqlite3_reset(insert);
    sqlite3_clear_bindings(insert);
    if (rc != SQLITE_DONE) {
      sqlite3_finalize(insert);
      goto fail;
    }
  }
  sqlite3_finalize(insert);

  sqlite3_stmt *mark = NULL;
  rc = sqlite3_prepare_v2(
      store->db,
      "INSERT INTO policy_state(name,initialized_at) VALUES('provisioners',?1);",
      -1, &mark, NULL);
  if (rc != SQLITE_OK) goto fail;
  sqlite3_bind_int64(mark, 1, now);
  rc = sqlite3_step(mark);
  sqlite3_finalize(mark);
  if (rc != SQLITE_DONE) goto fail;
  if (sqlite3_exec(store->db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK)
    goto fail_no_tx;
  return 0;

fail:
  (void)sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
fail_no_tx:
  return -1;
}

bool signet_store_is_provisioner(SignetStore *store, const char *pubkey_hex) {
  if (!store || !store->open || !store->db ||
      !signet_store_valid_pubkey_hex(pubkey_hex))
    return false;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(
          store->db,
          "SELECT 1 FROM provisioners WHERE pubkey_hex=?1 COLLATE NOCASE;",
          -1, &stmt, NULL) != SQLITE_OK)
    return false;
  sqlite3_bind_text(stmt, 1, pubkey_hex, -1, SQLITE_TRANSIENT);
  bool found = sqlite3_step(stmt) == SQLITE_ROW;
  sqlite3_finalize(stmt);
  return found;
}

/* Grant without transaction management — caller owns any surrounding tx.
 * An explicit grant clears any revocation tombstone: re-granting a
 * previously revoked provisioner is a deliberate authorization decision. */
static int signet_store_grant_provisioner_locked(SignetStore *store,
                                                 const char *pubkey_hex,
                                                 const char *actor_pubkey_hex,
                                                 int64_t now) {
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(
          store->db,
          "INSERT OR IGNORE INTO provisioners(pubkey_hex,granted_at,granted_by) "
          "VALUES(?1,?2,?3);",
          -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(stmt, 1, pubkey_hex, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 2, now);
  if (actor_pubkey_hex)
    sqlite3_bind_text(stmt, 3, actor_pubkey_hex, -1, SQLITE_TRANSIENT);
  else
    sqlite3_bind_null(stmt, 3);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) return -1;

  sqlite3_stmt *clear = NULL;
  if (sqlite3_prepare_v2(
          store->db,
          "DELETE FROM provisioner_revocations WHERE pubkey_hex=?1 COLLATE NOCASE;",
          -1, &clear, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(clear, 1, pubkey_hex, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(clear);
  sqlite3_finalize(clear);
  return rc == SQLITE_DONE ? 0 : -1;
}

/* Revoke without transaction management — caller owns any surrounding tx.
 * Always writes a tombstone so a later config reload cannot resurrect the
 * revoked authority (fp-56t / decision D2). */
static int signet_store_revoke_provisioner_locked(SignetStore *store,
                                                  const char *pubkey_hex,
                                                  const char *actor_pubkey_hex,
                                                  int64_t now) {
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(
          store->db,
          "DELETE FROM provisioners WHERE pubkey_hex=?1 COLLATE NOCASE;",
          -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(stmt, 1, pubkey_hex, -1, SQLITE_TRANSIENT);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) return -1;

  sqlite3_stmt *tomb = NULL;
  if (sqlite3_prepare_v2(
          store->db,
          /* Debian's deployed SQLCipher 3.4 embeds SQLite older than 3.24,
           * so use the portable replacement form rather than UPSERT syntax. */
          "INSERT OR REPLACE INTO provisioner_revocations"
          "(pubkey_hex,revoked_at,revoked_by) VALUES(?1,?2,?3);",
          -1, &tomb, NULL) != SQLITE_OK)
    return -1;
  sqlite3_bind_text(tomb, 1, pubkey_hex, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(tomb, 2, now);
  if (actor_pubkey_hex)
    sqlite3_bind_text(tomb, 3, actor_pubkey_hex, -1, SQLITE_TRANSIENT);
  else
    sqlite3_bind_null(tomb, 3);
  rc = sqlite3_step(tomb);
  sqlite3_finalize(tomb);
  return rc == SQLITE_DONE ? 0 : -1;
}

int signet_store_grant_provisioner(SignetStore *store,
                                   const char *pubkey_hex,
                                   const char *actor_pubkey_hex,
                                   int64_t now) {
  if (!store || !store->open || !store->db ||
      !signet_store_valid_pubkey_hex(pubkey_hex))
    return -1;
  if (sqlite3_exec(store->db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK)
    return -1;
  if (signet_store_grant_provisioner_locked(store, pubkey_hex,
                                            actor_pubkey_hex, now) != 0) {
    (void)sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }
  return sqlite3_exec(store->db, "COMMIT;", NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

int signet_store_revoke_provisioner_ex(SignetStore *store,
                                       const char *pubkey_hex,
                                       const char *actor_pubkey_hex,
                                       int64_t now) {
  if (!store || !store->open || !store->db ||
      !signet_store_valid_pubkey_hex(pubkey_hex))
    return -1;
  if (sqlite3_exec(store->db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK)
    return -1;
  if (signet_store_revoke_provisioner_locked(store, pubkey_hex,
                                             actor_pubkey_hex, now) != 0) {
    (void)sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }
  return sqlite3_exec(store->db, "COMMIT;", NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

int signet_store_revoke_provisioner(SignetStore *store,
                                    const char *pubkey_hex) {
  return signet_store_revoke_provisioner_ex(store, pubkey_hex, NULL,
                                            (int64_t)time(NULL));
}

int signet_store_policy_state_is_marked(SignetStore *store, const char *name) {
  if (!store || !store->open || !store->db || !name || !name[0]) return -1;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(store->db, "SELECT 1 FROM policy_state WHERE name=?1;",
                         -1, &stmt, NULL) != SQLITE_OK) return -1;
  sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return rc == SQLITE_ROW ? 1 : rc == SQLITE_DONE ? 0 : -1;
}

int signet_store_policy_state_mark_once(SignetStore *store, const char *name,
                                        int64_t now) {
  if (!store || !store->open || !store->db || !name || !name[0]) return -1;
  if (sqlite3_exec(store->db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK)
    return -1;

  sqlite3_stmt *check = NULL;
  if (sqlite3_prepare_v2(store->db,
                         "SELECT 1 FROM policy_state WHERE name=?1;",
                         -1, &check, NULL) != SQLITE_OK) {
    (void)sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }
  sqlite3_bind_text(check, 1, name, -1, SQLITE_TRANSIENT);
  bool present = sqlite3_step(check) == SQLITE_ROW;
  sqlite3_finalize(check);

  if (present) {
    return sqlite3_exec(store->db, "COMMIT;", NULL, NULL, NULL) == SQLITE_OK ? 1 : -1;
  }

  sqlite3_stmt *mark = NULL;
  if (sqlite3_prepare_v2(
          store->db,
          "INSERT INTO policy_state(name,initialized_at) VALUES(?1,?2);",
          -1, &mark, NULL) != SQLITE_OK) {
    (void)sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }
  sqlite3_bind_text(mark, 1, name, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(mark, 2, now);
  int rc = sqlite3_step(mark);
  sqlite3_finalize(mark);
  if (rc != SQLITE_DONE) {
    (void)sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }
  return sqlite3_exec(store->db, "COMMIT;", NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

int64_t signet_store_provisioner_revoked_at(SignetStore *store,
                                            const char *pubkey_hex) {
  if (!store || !store->open || !store->db ||
      !signet_store_valid_pubkey_hex(pubkey_hex))
    return 0;
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(
          store->db,
          "SELECT revoked_at FROM provisioner_revocations "
          "WHERE pubkey_hex=?1 COLLATE NOCASE;",
          -1, &stmt, NULL) != SQLITE_OK)
    return 0;
  sqlite3_bind_text(stmt, 1, pubkey_hex, -1, SQLITE_TRANSIENT);
  int64_t at = 0;
  if (sqlite3_step(stmt) == SQLITE_ROW)
    at = (int64_t)sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return at;
}

int signet_store_list_provisioners(SignetStore *store,
                                   char ***out_pubkeys,
                                   size_t *out_count) {
  if (!out_pubkeys || !out_count) return -1;
  *out_pubkeys = NULL;
  *out_count = 0;
  if (!store || !store->open || !store->db) return -1;

  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(
          store->db,
          "SELECT pubkey_hex FROM provisioners ORDER BY pubkey_hex;",
          -1, &stmt, NULL) != SQLITE_OK)
    return -1;

  GPtrArray *arr = g_ptr_array_new();
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    const unsigned char *pk = sqlite3_column_text(stmt, 0);
    if (pk) g_ptr_array_add(arr, g_strdup((const char *)pk));
  }
  sqlite3_finalize(stmt);

  *out_count = arr->len;
  *out_pubkeys = (char **)g_ptr_array_free(arr, FALSE);
  return 0;
}

void signet_store_free_provisioner_list(char **pubkeys, size_t count) {
  if (!pubkeys) return;
  for (size_t i = 0; i < count; i++) g_free(pubkeys[i]);
  g_free(pubkeys);
}

int signet_store_reconcile_provisioners(SignetStore *store,
                                        const char *const *desired,
                                        size_t n_desired,
                                        int64_t desired_source_mtime,
                                        int64_t now,
                                        SignetProvisionerReconcile *out) {
  SignetProvisionerReconcile stats;
  memset(&stats, 0, sizeof(stats));
  if (out) memset(out, 0, sizeof(*out));
  if (!store || !store->open || !store->db) return -1;

  /* Reject the whole candidate set if any entry is malformed: a typo in the
   * config must not silently drop authority for the rest of the fleet. */
  for (size_t i = 0; i < n_desired; i++) {
    if (!signet_store_valid_pubkey_hex(desired[i])) return -1;
  }

  if (sqlite3_exec(store->db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK)
    return -1;

  /* Snapshot the currently-authorized set so we can compute removals. */
  GHashTable *current = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  {
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(store->db,
                           "SELECT pubkey_hex FROM provisioners;",
                           -1, &stmt, NULL) != SQLITE_OK)
      goto fail;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
      const unsigned char *pk = sqlite3_column_text(stmt, 0);
      if (pk) g_hash_table_add(current, g_ascii_strdown((const char *)pk, -1));
    }
    sqlite3_finalize(stmt);
  }

  GHashTable *keep = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

  for (size_t i = 0; i < n_desired; i++) {
    gchar *canon = g_ascii_strdown(desired[i], -1);
    bool already = g_hash_table_contains(current, canon);

    /* Tombstone check: a runtime revocation outranks a config entry that
     * predates it. Only a config source written AFTER the revocation counts
     * as a deliberate operator re-grant. desired_source_mtime <= 0 means the
     * set came from an unstampable source (environment), which cannot have
     * been written after the process started, so it never wins. */
    int64_t revoked_at = 0;
    {
      sqlite3_stmt *stmt = NULL;
      if (sqlite3_prepare_v2(
              store->db,
              "SELECT revoked_at FROM provisioner_revocations "
              "WHERE pubkey_hex=?1 COLLATE NOCASE;",
              -1, &stmt, NULL) != SQLITE_OK) {
        g_free(canon);
        g_hash_table_destroy(keep);
        goto fail;
      }
      sqlite3_bind_text(stmt, 1, canon, -1, SQLITE_TRANSIENT);
      if (sqlite3_step(stmt) == SQLITE_ROW)
        revoked_at = (int64_t)sqlite3_column_int64(stmt, 0);
      sqlite3_finalize(stmt);
    }

    if (revoked_at > 0 && desired_source_mtime <= revoked_at) {
      /* Refuse to resurrect. The entry is deliberately NOT added to `keep`,
       * so if it is somehow still authorized it gets revoked below. */
      stats.refused_resurrect++;
      g_free(canon);
      continue;
    }

    g_hash_table_add(keep, g_strdup(canon));

    if (already) {
      stats.unchanged++;
    } else {
      if (signet_store_grant_provisioner_locked(store, canon, "config-reload",
                                                now) != 0) {
        g_free(canon);
        g_hash_table_destroy(keep);
        goto fail;
      }
      stats.granted++;
    }
    g_free(canon);
  }

  /* Config is desired state: anything authorized but no longer desired is
   * revoked (and tombstoned, so it cannot come back by accident either). */
  {
    GHashTableIter it;
    gpointer k = NULL;
    g_hash_table_iter_init(&it, current);
    GPtrArray *to_revoke = g_ptr_array_new_with_free_func(g_free);
    while (g_hash_table_iter_next(&it, &k, NULL)) {
      if (!g_hash_table_contains(keep, (const char *)k))
        g_ptr_array_add(to_revoke, g_strdup((const char *)k));
    }
    for (guint i = 0; i < to_revoke->len; i++) {
      const char *pk = (const char *)g_ptr_array_index(to_revoke, i);
      if (signet_store_revoke_provisioner_locked(store, pk, "config-reload",
                                                 now) != 0) {
        g_ptr_array_free(to_revoke, TRUE);
        g_hash_table_destroy(keep);
        goto fail;
      }
      stats.revoked++;
    }
    g_ptr_array_free(to_revoke, TRUE);
  }

  g_hash_table_destroy(keep);
  g_hash_table_destroy(current);

  if (sqlite3_exec(store->db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK)
    return -1;

  if (out) *out = stats;
  return 0;

fail:
  if (current) g_hash_table_destroy(current);
  (void)sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
  return -1;
}

void signet_agent_record_clear(SignetAgentRecord *rec) {
  if (!rec) return;
  g_free(rec->agent_id);
  rec->agent_id = NULL;
  if (rec->secret_key) {
    sodium_free(rec->secret_key); /* also wipes */
    rec->secret_key = NULL;
  }
  rec->secret_key_len = 0;
  if (rec->connect_secret) {
    /* sodium_memzero is not elided by the optimizer, unlike plain memset. */
    sodium_memzero(rec->connect_secret, strlen(rec->connect_secret));
    g_free(rec->connect_secret);
    rec->connect_secret = NULL;
  }
  rec->created_at = 0;
  rec->last_used = 0;
}

int signet_store_get_agent_meta(SignetStore *store,
                                const char *agent_id,
                                SignetAgentMeta *out_meta) {
  if (!store || !store->open || !agent_id || !out_meta) return -1;
  memset(out_meta, 0, sizeof(*out_meta));

  /* Non-secret metadata only — never decrypts the custody key, so a row with an
   * undecryptable secret still renders. */
  const char *sql =
    "SELECT created_at, last_used, pubkey, provenance FROM agents WHERE agent_id = ?;";

  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
  sqlite3_bind_text(stmt, 1, agent_id, -1, SQLITE_TRANSIENT);

  int rc = sqlite3_step(stmt);
  if (rc != SQLITE_ROW) {
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE) ? 1 : -1; /* 1 = not found */
  }

  int64_t created_at = sqlite3_column_int64(stmt, 0);
  int64_t last_used = sqlite3_column_int64(stmt, 1);
  const char *pubkey = (const char *)sqlite3_column_text(stmt, 2);
  const char *provenance = (const char *)sqlite3_column_text(stmt, 3);

  out_meta->agent_id = g_strdup(agent_id);
  out_meta->pubkey = (pubkey && pubkey[0]) ? g_strdup(pubkey) : NULL;
  out_meta->provenance = (provenance && provenance[0]) ? g_strdup(provenance) : NULL;
  out_meta->created_at = created_at;
  out_meta->last_used = last_used;

  sqlite3_finalize(stmt);
  return 0;
}

void signet_agent_meta_clear(SignetAgentMeta *meta) {
  if (!meta) return;
  g_free(meta->agent_id);
  g_free(meta->pubkey);
  g_free(meta->provenance);
  memset(meta, 0, sizeof(*meta));
}

int signet_store_consume_connect_secret(SignetStore *store,
                                        const char *agent_id) {
  if (!store || !store->open || !agent_id) return -1;

  const char *sql = "UPDATE agents SET connect_secret = NULL WHERE agent_id = ? AND connect_secret IS NOT NULL;";
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) return -1;

  sqlite3_bind_text(stmt, 1, agent_id, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(stmt);
  int changes = sqlite3_changes(store->db);
  sqlite3_finalize(stmt);

  if (rc != SQLITE_DONE) return -1;
  return (changes > 0) ? 0 : 1; /* 1 = not found or already consumed */
}

static int signet_store_reissue_connect_secret_unchecked(SignetStore *store,
                                        const char *agent_id,
                                        const char *connect_secret,
                                        int64_t now) {
  if (!store || !store->open || !agent_id || !agent_id[0] ||
      !connect_secret || !connect_secret[0]) {
    return -1;
  }

  const char *sql =
      "UPDATE agents SET connect_secret = ?, last_used = ? WHERE agent_id = ?;";
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) return -1;

  sqlite3_bind_text(stmt, 1, connect_secret, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 2, now);
  sqlite3_bind_text(stmt, 3, agent_id, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(stmt);
  int changes = sqlite3_changes(store->db);
  sqlite3_finalize(stmt);

  if (rc != SQLITE_DONE) return -1;
  return (changes > 0) ? 0 : 1; /* 1 = agent not found */
}

int signet_store_reissue_connect_secret(SignetStore *store, const char *agent_id,
                                        const char *connect_secret, int64_t now) {
  if (!store || !store->open || !store->db) return -1;
  sqlite3_mutex_enter(sqlite3_db_mutex(store->db));
  int rc = -1;
  if (sqlite3_exec(store->db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) == SQLITE_OK) {
    int used = signet_store_secret_in_use(store, connect_secret);
    if (used == 0)
      rc = signet_store_reissue_connect_secret_unchecked(store, agent_id,
                                                          connect_secret, now);
    else rc = used == 1 ? -1 : used;
    if (sqlite3_exec(store->db, rc == 0 ? "COMMIT;" : "ROLLBACK;",
                     NULL, NULL, NULL) != SQLITE_OK) {
      (void)sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
      rc = -1;
    }
  }
  sqlite3_mutex_leave(sqlite3_db_mutex(store->db));
  return rc;
}

/* Shared transactional body for consume-by-value. When bind_client_pubkey is
 * non-NULL the persistent client binding is created INSIDE the same
 * transaction as the secret consumption: either both commit or neither does,
 * so a crash / binding failure can never burn the one-time credential
 * without establishing the durable pairing (and vice versa). */
static int signet_store_consume_connect_secret_value_unlocked(
    SignetStore *store,
    const char *connect_secret,
    int64_t now,
    const char *bind_client_pubkey,
    SignetConnectAdmissionFn admit, void *admit_data,
    char **out_agent_id) {
  if (out_agent_id) *out_agent_id = NULL;
  if (!store || !store->open || !connect_secret || !connect_secret[0] || !out_agent_id) {
    return -1;
  }

  /* Validate the client pubkey BEFORE opening the transaction. */
  char client_canonical[65];
  if (bind_client_pubkey) {
    if (!signet_store_canonical_pubkey(bind_client_pubkey, client_canonical))
      return -1;
  }

  int rc = sqlite3_exec(store->db, "BEGIN IMMEDIATE TRANSACTION;", NULL, NULL, NULL);
  if (rc != SQLITE_OK) return -1;

  const char *select_sql =
      "SELECT agent_id, pubkey FROM agents WHERE connect_secret = ? LIMIT 1;";
  sqlite3_stmt *select_stmt = NULL;
  rc = sqlite3_prepare_v2(store->db, select_sql, -1, &select_stmt, NULL);
  if (rc != SQLITE_OK) {
    sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }

  sqlite3_bind_text(select_stmt, 1, connect_secret, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(select_stmt);
  if (rc == SQLITE_DONE) {
    sqlite3_finalize(select_stmt);
    sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
    return 1;
  }
  if (rc != SQLITE_ROW) {
    sqlite3_finalize(select_stmt);
    sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }

  const char *agent_id = (const char *)sqlite3_column_text(select_stmt, 0);
  const char *agent_pk = (const char *)sqlite3_column_text(select_stmt, 1);
  char *agent_copy = agent_id ? g_strdup(agent_id) : NULL;
  char *agent_pk_copy = agent_pk ? g_strdup(agent_pk) : NULL;
  sqlite3_finalize(select_stmt);
  if (!agent_copy) {
    g_free(agent_pk_copy);
    sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }

  /* Resolve without consuming. The same transaction pins this exact agent
   * through admission, token consumption and binding creation. */
  if (admit && !admit(agent_copy, agent_pk_copy, admit_data)) {
    g_free(agent_copy);
    g_free(agent_pk_copy);
    sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
    return 2;
  }

  const char *token_sql =
      "SELECT token_hash FROM bootstrap_tokens "
      "WHERE handoff_secret = ? AND agent_id = ? AND used_at IS NULL AND expires_at >= ? "
      "ORDER BY issued_at DESC LIMIT 1;";
  sqlite3_stmt *token_stmt = NULL;
  rc = sqlite3_prepare_v2(store->db, token_sql, -1, &token_stmt, NULL);
  if (rc != SQLITE_OK) {
    g_free(agent_copy);
    g_free(agent_pk_copy);
    sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }
  sqlite3_bind_text(token_stmt, 1, connect_secret, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(token_stmt, 2, agent_copy, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(token_stmt, 3, now);

  rc = sqlite3_step(token_stmt);
  char *token_hash = NULL;
  if (rc == SQLITE_ROW) {
    const char *tok = (const char *)sqlite3_column_text(token_stmt, 0);
    token_hash = tok ? g_strdup(tok) : NULL;
  } else if (rc != SQLITE_DONE) {
    sqlite3_finalize(token_stmt);
    g_free(agent_copy);
    g_free(agent_pk_copy);
    sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }
  sqlite3_finalize(token_stmt);

  if (token_hash) {
    const char *consume_token_sql =
        "UPDATE bootstrap_tokens SET used_at = ? WHERE token_hash = ? AND used_at IS NULL;";
    sqlite3_stmt *consume_token_stmt = NULL;
    rc = sqlite3_prepare_v2(store->db, consume_token_sql, -1, &consume_token_stmt, NULL);
    if (rc != SQLITE_OK) {
      g_free(token_hash);
      g_free(agent_copy);
      g_free(agent_pk_copy);
      sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
      return -1;
    }
    sqlite3_bind_int64(consume_token_stmt, 1, now);
    sqlite3_bind_text(consume_token_stmt, 2, token_hash, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(consume_token_stmt);
    int token_changes = sqlite3_changes(store->db);
    sqlite3_finalize(consume_token_stmt);
    g_free(token_hash);
    if (rc != SQLITE_DONE || token_changes <= 0) {
      g_free(agent_copy);
      g_free(agent_pk_copy);
      sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
      return 1;
    }
  }

  const char *update_sql =
      "UPDATE agents SET connect_secret = NULL WHERE agent_id = ? AND connect_secret = ?;";
  sqlite3_stmt *update_stmt = NULL;
  rc = sqlite3_prepare_v2(store->db, update_sql, -1, &update_stmt, NULL);
  if (rc != SQLITE_OK) {
    g_free(agent_copy);
    g_free(agent_pk_copy);
    sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }
  sqlite3_bind_text(update_stmt, 1, agent_copy, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(update_stmt, 2, connect_secret, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(update_stmt);
  int changes = sqlite3_changes(store->db);
  sqlite3_finalize(update_stmt);

  if (rc != SQLITE_DONE || changes <= 0) {
    g_free(agent_copy);
    g_free(agent_pk_copy);
    sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
    return (rc == SQLITE_DONE) ? 1 : -1;
  }

  /* Persistent pairing, same transaction as the consumption. */
  if (bind_client_pubkey) {
    char *hash = signet_store_secret_hash(connect_secret);
    int brc = signet_store_bind_client_stmt(store, agent_copy,
                                            (agent_pk_copy && agent_pk_copy[0]) ? agent_pk_copy : NULL,
                                            client_canonical, hash, now);
    if (brc == 0 && hash) {
      sqlite3_stmt *spent = NULL;
      if (sqlite3_prepare_v2(store->db,
          "INSERT OR IGNORE INTO spent_connect_secrets(secret_hash) VALUES(?);",
          -1, &spent, NULL) != SQLITE_OK) {
        brc = -1;
      } else {
        sqlite3_bind_text(spent, 1, hash, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(spent) != SQLITE_DONE) brc = -1;
        sqlite3_finalize(spent);
      }
    }
    if (hash) sodium_memzero(hash, strlen(hash));
    g_free(hash);
    if (brc != 0) {
      g_free(agent_copy);
      g_free(agent_pk_copy);
      sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
      return -1;
    }
  }

  rc = sqlite3_exec(store->db, "COMMIT;", NULL, NULL, NULL);
  if (rc != SQLITE_OK) {
    g_free(agent_copy);
    g_free(agent_pk_copy);
    sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
    return -1;
  }

  g_free(agent_pk_copy);
  *out_agent_id = agent_copy;
  return 0;
}

/* FULLMUTEX serializes statements, not a transaction's entire lifetime. */
static int signet_store_consume_connect_secret_value_internal(
    SignetStore *store, const char *secret, int64_t now, const char *client,
    SignetConnectAdmissionFn admit, void *data, char **out_agent_id) {
  if (out_agent_id) *out_agent_id = NULL;
  if (!store || !store->open) return -1;
  sqlite3_mutex *mutex = sqlite3_db_mutex(store->db);
  sqlite3_mutex_enter(mutex);
  int rc = signet_store_consume_connect_secret_value_unlocked(
      store, secret, now, client, admit, data, out_agent_id);
  sqlite3_mutex_leave(mutex);
  return rc;
}

int signet_store_admit_connect_client(SignetStore *store, const char *secret,
                                      const char *client, int64_t now,
                                      SignetConnectAdmissionFn admit, void *data,
                                      char **out_agent_id) {
  if (out_agent_id) *out_agent_id = NULL;
  if (!client || !client[0] || !admit) return -1;
  return signet_store_consume_connect_secret_value_internal(
      store, secret, now, client, admit, data, out_agent_id);
}

int signet_store_consume_connect_secret_value(SignetStore *store,
                                              const char *connect_secret,
                                              int64_t now,
                                              char **out_agent_id) {
  return signet_store_consume_connect_secret_value_internal(
      store, connect_secret, now, NULL, NULL, NULL, out_agent_id);
}

int signet_store_consume_connect_secret_and_bind(SignetStore *store,
                                                 const char *connect_secret,
                                                 const char *client_pubkey,
                                                 int64_t now,
                                                 char **out_agent_id) {
  if (!client_pubkey || !client_pubkey[0]) return -1;
  return signet_store_consume_connect_secret_value_internal(
      store, connect_secret, now, client_pubkey, NULL, NULL, out_agent_id);
}

sqlite3 *signet_store_get_db(SignetStore *store) {
  if (!store || !store->open) return NULL;
  return store->db;
}

const uint8_t *signet_store_get_dek(const SignetStore *store) {
  if (!store || !store->open) return NULL;
  return store->dek;
}

void signet_store_free_agent_ids(char **ids, size_t count) {
  if (!ids) return;
  for (size_t i = 0; i < count; i++) g_free(ids[i]);
  free(ids);
}

/* The writer fence is meaningful only for a single live database. Keep the
 * connection mutex over the entire transaction (not merely each sqlite3
 * call), because unrelated store users share this connection. SQLite's
 * BEGIN IMMEDIATE also serializes other connections to this same database. */
static bool writer_owner_valid(const char *owner) {
  if (!owner || strlen(owner) != 64) return false;
  for (size_t i = 0; i < 64; i++)
    if (!g_ascii_isxdigit(owner[i])) return false;
  return true;
}

static int writer_begin(SignetStore *store) {
  if (!store || !store->open || !store->db) return -1;
  sqlite3_mutex_enter(sqlite3_db_mutex(store->db));
  if (sqlite3_exec(store->db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) {
    sqlite3_mutex_leave(sqlite3_db_mutex(store->db));
    return -1;
  }
  return 0;
}

static int writer_end(SignetStore *store, bool commit) {
  int rc = sqlite3_exec(store->db, commit ? "COMMIT;" : "ROLLBACK;",
                        NULL, NULL, NULL);
  if (rc != SQLITE_OK && commit)
    (void)sqlite3_exec(store->db, "ROLLBACK;", NULL, NULL, NULL);
  sqlite3_mutex_leave(sqlite3_db_mutex(store->db));
  return rc == SQLITE_OK ? 0 : -1;
}

/* 0 = row, 1 = no row, -1 = DB failure. Call with connection mutex held.
 * expires_at/observed_at are legacy columns from lease expiry; they are
 * neither read nor trusted. */
static int writer_read(SignetStore *store, const char *agent_id,
                       int64_t *epoch, char owner[65], int *revoked) {
  sqlite3_stmt *st = NULL;
  if (sqlite3_prepare_v2(store->db,
      "SELECT epoch,owner,revoked FROM agent_writer_leases WHERE agent_id=?;",
      -1, &st, NULL) != SQLITE_OK) return -1;
  sqlite3_bind_text(st, 1, agent_id, -1, SQLITE_TRANSIENT);
  int rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) {
    const unsigned char *text = sqlite3_column_text(st, 1);
    *epoch = sqlite3_column_int64(st, 0);
    *revoked = sqlite3_column_int(st, 2);
    if (text && strlen((const char *)text) == 64)
      memcpy(owner, text, 65);
    else owner[0] = '\0';
  }
  sqlite3_finalize(st);
  return rc == SQLITE_ROW ? 0 : (rc == SQLITE_DONE ? 1 : -1);
}

/* 0 = legacy, 1 = fenced, -1 = missing agent or DB failure. */
static int writer_agent_marker(SignetStore *store, const char *agent_id) {
  sqlite3_stmt *st = NULL;
  if (sqlite3_prepare_v2(store->db,
      "SELECT writer_fenced FROM agents WHERE agent_id=?;",
      -1, &st, NULL) != SQLITE_OK) return -1;
  sqlite3_bind_text(st, 1, agent_id, -1, SQLITE_TRANSIENT);
  int rc = sqlite3_step(st);
  int marker = rc == SQLITE_ROW ? sqlite3_column_int(st, 0) : -1;
  sqlite3_finalize(st);
  return marker == 0 || marker == 1 ? marker : -1;
}

int signet_store_writer_is_fenced(SignetStore *store, const char *agent_id) {
  if (!store || !store->open || !agent_id) return -1;
  sqlite3_mutex_enter(sqlite3_db_mutex(store->db));
  int64_t epoch = 0;
  int revoked = 0;
  char owner[65];
  int rc = writer_read(store, agent_id, &epoch, owner, &revoked);
  int marker = writer_agent_marker(store, agent_id);
  sqlite3_mutex_leave(sqlite3_db_mutex(store->db));
  return rc < 0 || marker < 0 ? -1 : (rc == 0 || marker == 1 ? 1 : 0);
}

int signet_store_writer_acquire(SignetStore *store, const char *agent_id,
                                const char *owner, int64_t *out_epoch) {
  if (!agent_id || !writer_owner_valid(owner) || !out_epoch ||
      writer_begin(store)) return -1;
  int result = -1;
  int64_t epoch = 0;
  int revoked = 0;
  char old_owner[65];
  int rr = writer_read(store, agent_id, &epoch, old_owner, &revoked);
  if (rr < 0 || epoch == INT64_MAX) goto done;
  int marker = writer_agent_marker(store, agent_id);
  /* A recreated agent row may have marker=0 while its old lease tombstone
   * still exists. Only a provisioner acquire may repair that state, and it
   * must advance the persisted generation rather than start again at one. */
  if (marker < 0 || (rr == 1 && marker == 1)) goto done;
  SignetAgentRecord agent = {0};
  if (signet_store_get_agent(store, agent_id, &agent) != 0) goto done;
  signet_agent_record_clear(&agent);
  /* Writer client keys are single-use: this plain INSERT fails on the
   * (NOCASE) primary key if the pubkey was ever a writer for any agent,
   * including after revoke, so no former owner can be reinstated and a
   * delayed request from it can never pass the owner check. The schema
   * trigger also rejects a provisioner key. BEGIN IMMEDIATE serializes this
   * with all provisioner grants. */
  sqlite3_stmt *st = NULL;
  if (sqlite3_prepare_v2(store->db,
      "INSERT INTO writer_client_keys(pubkey_hex) VALUES(?);",
      -1, &st, NULL) != SQLITE_OK) goto done;
  sqlite3_bind_text(st, 1, owner, -1, SQLITE_TRANSIENT);
  int step = sqlite3_step(st);
  sqlite3_finalize(st);
  if (step != SQLITE_DONE) goto done;
  epoch++;
  st = NULL;
  const char *sql = rr == 0
      ? "UPDATE agent_writer_leases SET epoch=?,owner=?,revoked=0 WHERE agent_id=?;"
      : "INSERT INTO agent_writer_leases(epoch,owner,agent_id,expires_at,revoked) VALUES(?,?,?,0,0);";
  if (sqlite3_prepare_v2(store->db, sql, -1, &st, NULL) != SQLITE_OK) goto done;
  sqlite3_bind_int64(st, 1, epoch);
  sqlite3_bind_text(st, 2, owner, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 3, agent_id, -1, SQLITE_TRANSIENT);
  step = sqlite3_step(st);
  sqlite3_finalize(st);
  if (step != SQLITE_DONE) goto done;
  if (sqlite3_prepare_v2(store->db,
      "UPDATE agents SET writer_fenced=1 WHERE agent_id=?;",
      -1, &st, NULL) != SQLITE_OK) goto done;
  sqlite3_bind_text(st, 1, agent_id, -1, SQLITE_TRANSIENT);
  step = sqlite3_step(st);
  sqlite3_finalize(st);
  if (step != SQLITE_DONE || sqlite3_changes(store->db) != 1) goto done;
  result = 0;
  *out_epoch = epoch;
done:
  if (writer_end(store, result == 0) != 0) result = -1;
  if (result != 0) *out_epoch = 0;
  return result;
}

int signet_store_writer_revoke(SignetStore *store, const char *agent_id,
                               int64_t *out_epoch) {
  if (!agent_id || !out_epoch || writer_begin(store)) return -1;
  int result = -1;
  int64_t epoch = 0;
  int revoked = 0;
  char owner[65];
  if (writer_read(store, agent_id, &epoch, owner, &revoked) != 0 ||
      writer_agent_marker(store, agent_id) != 1 ||
      epoch == INT64_MAX) goto done;
  sqlite3_stmt *st = NULL;
  if (sqlite3_prepare_v2(store->db,
      "UPDATE agent_writer_leases SET epoch=?,owner=NULL,revoked=1 WHERE agent_id=?;",
      -1, &st, NULL) != SQLITE_OK) goto done;
  sqlite3_bind_int64(st, 1, epoch + 1);
  sqlite3_bind_text(st, 2, agent_id, -1, SQLITE_TRANSIENT);
  int step = sqlite3_step(st);
  sqlite3_finalize(st);
  if (step != SQLITE_DONE) goto done;
  *out_epoch = epoch + 1;
  result = 0;
done:
  if (writer_end(store, result == 0) != 0) result = -1;
  if (result != 0) *out_epoch = 0;
  return result;
}

int signet_store_writer_sign(SignetStore *store, const char *agent_id,
                             const char *client,
                             SignetStoreSignFn sign_fn, void *user_data) {
  if (!agent_id || !sign_fn || writer_begin(store)) return -1;
  int result = -1;
  int64_t epoch = 0;
  int revoked = 0;
  char owner[65];
  int rr = writer_read(store, agent_id, &epoch, owner, &revoked);
  if (rr < 0) goto done;
  int marker = writer_agent_marker(store, agent_id);
  if (marker < 0 || (marker == 1 && rr != 0) ||
      (rr == 0 && marker != 1)) goto done;
  /* A fenced identity has exactly one authorized client: the current owner.
   * Never-fenced identities keep their legacy behavior for any caller. */
  if (rr == 0 &&
      (revoked || !owner[0] || !writer_owner_valid(client) ||
       g_ascii_strcasecmp(client, owner) != 0)) goto done;
  SignetAgentRecord agent = {0};
  if (signet_store_get_agent(store, agent_id, &agent) != 0) goto done;
  result = sign_fn(agent.secret_key, user_data);
  signet_agent_record_clear(&agent);
done:
  if (writer_end(store, result == 0) != 0) result = -1;
  return result;
}
