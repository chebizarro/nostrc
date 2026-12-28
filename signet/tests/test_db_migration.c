/* SPDX-License-Identifier: MIT
 *
 * test_db_migration.c - Legacy plaintext SQLite -> SQLCipher migration.
 *
 * Detection tests run in any build. The end-to-end migration test runs only
 * when the linked sqlite3 is actually SQLCipher (signet_store_sqlcipher_available),
 * so it is a no-op SKIP in the default plain-sqlite build and a real migration
 * in a -Dsignet_use_sqlcipher build.
 */

#include "signet/store.h"

#include "test_check.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include <glib.h>
#include <sqlite3.h>

#define MASTER_KEY "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"

static char *make_temp_path(void) {
  char tmpl[] = "/tmp/signet-test-mig-XXXXXX.db";
  int fd = mkstemps(tmpl, 3);
  CHECK(fd >= 0);
  close(fd);
  unlink(tmpl);
  return g_strdup(tmpl);
}

static void cleanup(const char *db) {
  unlink(db);
  const char *sfx[] = { "-wal", "-shm", ".plaintext-backup", ".sqlcipher-migrating", ".sqlcipher3-backup" };
  for (size_t i = 0; i < sizeof(sfx) / sizeof(sfx[0]); i++) {
    char *p = g_strdup_printf("%s%s", db, sfx[i]);
    unlink(p);
    g_free(p);
  }
}

/* Create a PLAINTEXT SQLite database (no key) with one known row. Works even in
 * a SQLCipher build because SQLCipher only encrypts once a key is set. */
static void create_plaintext_db(const char *path, const char *k, const char *v) {
  sqlite3 *db = NULL;
  CHECK(sqlite3_open(path, &db) == SQLITE_OK);
  CHECK(sqlite3_exec(db, "CREATE TABLE legacy(k TEXT PRIMARY KEY, v TEXT);",
                      NULL, NULL, NULL) == SQLITE_OK);
  char *sql = sqlite3_mprintf("INSERT INTO legacy(k,v) VALUES (%Q,%Q);", k, v);
  CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
  sqlite3_free(sql);
  sqlite3_close(db);
}

static void test_detect_plaintext(void) {
  char *db = make_temp_path();
  create_plaintext_db(db, "x", "hello");

  CHECK(signet_store_file_is_plaintext_sqlite(db) == true);
  CHECK(signet_store_file_is_plaintext_sqlite("/nonexistent/path.db") == false);

  /* A file of random bytes is not a plaintext SQLite database. */
  char *junk = make_temp_path();
  FILE *f = fopen(junk, "wb");
  CHECK(f);
  const char noise[32] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };
  fwrite(noise, 1, sizeof(noise), f);
  fclose(f);
  CHECK(signet_store_file_is_plaintext_sqlite(junk) == false);

  cleanup(db); cleanup(junk);
  g_free(db); g_free(junk);
  printf("test_detect_plaintext: PASS\n");
}

static void test_migrate_plaintext_to_sqlcipher(void) {
  if (!signet_store_sqlcipher_available()) {
    printf("test_migrate_plaintext_to_sqlcipher: SKIP (build not linked against SQLCipher)\n");
    return;
  }

  char *db = make_temp_path();
  create_plaintext_db(db, "answer", "42");
  CHECK(signet_store_file_is_plaintext_sqlite(db) == true);

  CHECK(chmod(db, 0644) == 0);
  char *occupied = g_strdup_printf("%s.plaintext-backup", db);
  CHECK(symlink(db, occupied) == 0);
  CHECK(signet_store_migrate_plaintext_to_sqlcipher(db, MASTER_KEY) == -1);
  CHECK(signet_store_file_is_plaintext_sqlite(db));
  CHECK(unlink(occupied) == 0); g_free(occupied);
  /* Migrate. */
  int rc = signet_store_migrate_plaintext_to_sqlcipher(db, MASTER_KEY);
  CHECK(rc == 0);

  /* The file is now encrypted (no plaintext magic). */
  CHECK(signet_store_file_is_plaintext_sqlite(db) == false);

  /* A plaintext backup of the original was kept. */
  char *bak = g_strdup_printf("%s.plaintext-backup", db);
  CHECK(g_file_test(bak, G_FILE_TEST_EXISTS));
  CHECK(signet_store_file_is_plaintext_sqlite(bak) == true);
  struct stat backup_stat;
  CHECK(stat(bak, &backup_stat) == 0 && (backup_stat.st_mode & 0777) == 0600);

  /* Migrating an already-encrypted DB is a no-op (returns 1, nothing to do). */
  CHECK(signet_store_migrate_plaintext_to_sqlcipher(db, MASTER_KEY) == 1);

  /* Data survived: open the encrypted DB with the key and read the row back. */
  sqlite3 *enc = NULL;
  CHECK(sqlite3_open(db, &enc) == SQLITE_OK);
  char *kp = sqlite3_mprintf("PRAGMA key = '%q';", MASTER_KEY);
  CHECK(sqlite3_exec(enc, kp, NULL, NULL, NULL) == SQLITE_OK);
  sqlite3_free(kp);
  sqlite3_stmt *st = NULL;
  CHECK(sqlite3_prepare_v2(enc, "SELECT v FROM legacy WHERE k='answer';", -1, &st, NULL) == SQLITE_OK);
  CHECK(sqlite3_step(st) == SQLITE_ROW);
  const unsigned char *val = sqlite3_column_text(st, 0);
  CHECK(val && strcmp((const char *)val, "42") == 0);
  sqlite3_finalize(st);
  sqlite3_close(enc);

  /* And signet_store_open opens the migrated DB as encrypted. */
  SignetStoreConfig cfg = { .db_path = db, .master_key = MASTER_KEY };
  SignetStore *store = signet_store_open(&cfg);
  CHECK(store != NULL);
  CHECK(signet_store_is_encrypted(store) == true);
  signet_store_close(store);

  cleanup(db);
  g_free(bak);
  g_free(db);
  printf("test_migrate_plaintext_to_sqlcipher: PASS\n");
}

/* signet_store_open must auto-migrate a legacy plaintext DB when SQLCipher is
 * available (the default, unless SIGNET_MIGRATE_PLAINTEXT_DB=false). */
static void test_open_auto_migrates(void) {
  if (!signet_store_sqlcipher_available()) {
    printf("test_open_auto_migrates: SKIP (build not linked against SQLCipher)\n");
    return;
  }

  char *db = make_temp_path();
  create_plaintext_db(db, "k", "v");
  CHECK(signet_store_file_is_plaintext_sqlite(db) == true);

  SignetStoreConfig cfg = { .db_path = db, .master_key = MASTER_KEY };
  g_setenv("SIGNET_REQUIRE_ENCRYPTED_DB", "true", TRUE);
  CHECK(signet_store_open(&cfg) == NULL);
  CHECK(signet_store_file_is_plaintext_sqlite(db));
  g_unsetenv("SIGNET_REQUIRE_ENCRYPTED_DB");
  SignetStore *store = signet_store_open(&cfg);
  CHECK(store != NULL);
  CHECK(signet_store_is_encrypted(store) == true);
  signet_store_close(store);

  /* File was migrated in place; a backup exists. */
  CHECK(signet_store_file_is_plaintext_sqlite(db) == false);
  char *bak = g_strdup_printf("%s.plaintext-backup", db);
  CHECK(g_file_test(bak, G_FILE_TEST_EXISTS));

  cleanup(db);
  g_free(bak);
  g_free(db);
  printf("test_open_auto_migrates: PASS\n");
}

/* Open @path with @key the way a raw SQLCipher client would, optionally with
 * version-3 parameters, and read the one legacy3 row. Returns true if it reads. */
static bool raw_reads_row(const char *path, const char *key, bool sqlcipher3) {
  sqlite3 *db = NULL;
  if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
    if (db) sqlite3_close(db);
    return false;
  }
  char *kp = sqlite3_mprintf("PRAGMA key = '%q';", key);
  (void)sqlite3_exec(db, kp, NULL, NULL, NULL);
  sqlite3_free(kp);
  if (sqlcipher3) (void)sqlite3_exec(db, "PRAGMA cipher_compatibility = 3;", NULL, NULL, NULL);
  sqlite3_stmt *st = NULL;
  bool ok = false;
  if (sqlite3_prepare_v2(db, "SELECT v FROM legacy3 WHERE k='agent';", -1, &st, NULL) == SQLITE_OK) {
    if (sqlite3_step(st) == SQLITE_ROW) {
      const unsigned char *v = sqlite3_column_text(st, 0);
      ok = v && strcmp((const char *)v, "kept") == 0;
    }
    sqlite3_finalize(st);
  }
  sqlite3_close(db);
  return ok;
}

/* A store written by a Signet linked against SQLCipher 3 (the production case
 * when moving from a bookworm image to a trixie one) must open: converted in
 * place on a writable open, read as-is on a read-only one, with the original
 * kept beside it. A wrong key must still be refused and change nothing. */
static void test_open_migrates_sqlcipher3(void) {
  if (!signet_store_sqlcipher_available()) {
    printf("test_open_migrates_sqlcipher3: SKIP (build not linked against SQLCipher)\n");
    return;
  }
  char *db = make_temp_path();
  char *bak = g_strdup_printf("%s.sqlcipher3-backup", db);

  sqlite3 *raw = NULL;
  CHECK(sqlite3_open(db, &raw) == SQLITE_OK);
  char *kp = sqlite3_mprintf("PRAGMA key = '%q';", MASTER_KEY);
  CHECK(sqlite3_exec(raw, kp, NULL, NULL, NULL) == SQLITE_OK);
  sqlite3_free(kp);
  CHECK(sqlite3_exec(raw, "PRAGMA cipher_compatibility = 3;", NULL, NULL, NULL) == SQLITE_OK);
  CHECK(sqlite3_exec(raw, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL) == SQLITE_OK);
  CHECK(sqlite3_exec(raw, "CREATE TABLE legacy3(k TEXT PRIMARY KEY, v TEXT);"
                          "INSERT INTO legacy3(k,v) VALUES ('agent','kept');",
                     NULL, NULL, NULL) == SQLITE_OK);
  sqlite3_close(raw);

  /* Premise: this file is version-3 format, unreadable with today's defaults. */
  CHECK(raw_reads_row(db, MASTER_KEY, true));
  CHECK(!raw_reads_row(db, MASTER_KEY, false));

  /* Wrong key: refused, nothing written. */
  SignetStoreConfig wrong = { .db_path = db,
    .master_key = "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff" };
  CHECK(signet_store_open(&wrong) == NULL);
  CHECK(!g_file_test(bak, G_FILE_TEST_EXISTS));
  CHECK(raw_reads_row(db, MASTER_KEY, true));

  /* Read-only: opens, converts nothing. */
  SignetStoreConfig ro = { .db_path = db, .master_key = MASTER_KEY, .read_only = true };
  SignetStore *store = signet_store_open(&ro);
  CHECK(store != NULL);
  signet_store_close(store);
  CHECK(!g_file_test(bak, G_FILE_TEST_EXISTS));
  CHECK(!raw_reads_row(db, MASTER_KEY, false));

  /* Operator opt-out: refused, nothing written. */
  SignetStoreConfig cfg = { .db_path = db, .master_key = MASTER_KEY };
  g_setenv("SIGNET_MIGRATE_SQLCIPHER3_DB", "false", TRUE);
  CHECK(signet_store_open(&cfg) == NULL);
  g_unsetenv("SIGNET_MIGRATE_SQLCIPHER3_DB");
  CHECK(!g_file_test(bak, G_FILE_TEST_EXISTS));
  CHECK(raw_reads_row(db, MASTER_KEY, true));

  /* Writable: converted in place, data intact, original kept. */
  store = signet_store_open(&cfg);
  CHECK(store != NULL);
  CHECK(signet_store_is_encrypted(store) == true);
  signet_store_close(store);
  CHECK(raw_reads_row(db, MASTER_KEY, false));
  CHECK(g_file_test(bak, G_FILE_TEST_EXISTS));
  CHECK(raw_reads_row(bak, MASTER_KEY, true));
  struct stat sb;
  CHECK(stat(bak, &sb) == 0 && (sb.st_mode & 077) == 0);

  /* And it opens again without converting. */
  store = signet_store_open(&cfg);
  CHECK(store != NULL);
  signet_store_close(store);
  CHECK(raw_reads_row(db, MASTER_KEY, false));

  cleanup(db);
  g_free(bak);
  g_free(db);
  printf("test_open_migrates_sqlcipher3: PASS\n");
}

int main(void) {
  test_detect_plaintext();
  test_migrate_plaintext_to_sqlcipher();
  test_open_auto_migrates();
  test_open_migrates_sqlcipher3();
  printf("All db migration tests passed!\n");
  return 0;
}
