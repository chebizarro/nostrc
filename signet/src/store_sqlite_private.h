/* SPDX-License-Identifier: MIT */
#ifndef SIGNET_STORE_SQLITE_PRIVATE_H
#define SIGNET_STORE_SQLITE_PRIVATE_H

#include <stdbool.h>
#include <sqlite3.h>

/* FULLMUTEX makes individual SQLite calls participate in this same recursive
 * mutex, but does not reserve the connection across a sequence of calls.
 * Reserve it for a complete transaction. Do not acquire application locks
 * or perform network/approval work while holding the connection mutex. */
static inline int signet_sqlite_write_begin(sqlite3 *db) {
  sqlite3_mutex *mutex = sqlite3_db_mutex(db);
  sqlite3_mutex_enter(mutex);
  if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) {
    sqlite3_mutex_leave(mutex);
    return -1;
  }
  return 0;
}

/* Call only after a successful begin, on the same thread. */
static inline int signet_sqlite_write_end(sqlite3 *db, bool commit) {
  int rc = sqlite3_exec(db, commit ? "COMMIT;" : "ROLLBACK;", NULL, NULL, NULL);
  if (rc != SQLITE_OK && commit)
    (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
  sqlite3_mutex_leave(sqlite3_db_mutex(db));
  return rc == SQLITE_OK ? 0 : -1;
}

/* sqlite3_changes is connection-wide, not statement-local. */
static inline int signet_sqlite_step_changes(sqlite3_stmt *stmt, int *changes) {
  sqlite3 *db = sqlite3_db_handle(stmt);
  sqlite3_mutex *mutex = sqlite3_db_mutex(db);
  sqlite3_mutex_enter(mutex);
  int rc = sqlite3_step(stmt);
  *changes = rc == SQLITE_DONE ? sqlite3_changes(db) : 0;
  sqlite3_mutex_leave(mutex);
  return rc;
}

#endif
