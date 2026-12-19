/* SPDX-License-Identifier: MIT */
#include "../src/replay_cache_private.h"
#include "test_check.h"

#include <glib.h>
#include <sqlite3.h>

/* Observe the real SQLite mutex, and stop reconciliation if it exposes an
 * open transaction. Only this test binary installs these mutex hooks. */
static sqlite3_mutex_methods original;
static GPrivate reload_thread = G_PRIVATE_INIT(NULL);

typedef struct {
  sqlite3 *db;
  sqlite3_mutex *db_mutex;
  unsigned depth;
  GMutex gate;
  GCond changed;
  bool run_replay;
  bool replay_done;
  SignetReplayCache *cache;
  SignetReplayResult result;
} Race;

static void mutex_enter(sqlite3_mutex *mutex) {
  original.xMutexEnter(mutex);
  Race *race = g_private_get(&reload_thread);
  if (race && mutex == race->db_mutex) race->depth++;
}

static int mutex_try(sqlite3_mutex *mutex) {
  int rc = original.xMutexTry(mutex);
  Race *race = g_private_get(&reload_thread);
  if (rc == SQLITE_OK && race && mutex == race->db_mutex) race->depth++;
  return rc;
}

static void mutex_leave(sqlite3_mutex *mutex) {
  Race *race = g_private_get(&reload_thread);
  bool gap = false;
  if (race && mutex == race->db_mutex) {
    CHECK(race->depth > 0);
    gap = --race->depth == 0 && !sqlite3_get_autocommit(race->db);
  }
  original.xMutexLeave(mutex);
  if (!gap) return;

  g_mutex_lock(&race->gate);
  race->run_replay = true;
  g_cond_broadcast(&race->changed);
  while (!race->replay_done) g_cond_wait(&race->changed, &race->gate);
  g_mutex_unlock(&race->gate);
}

static const int64_t now = 2000000000;

static gpointer replay_request(gpointer data) {
  Race *race = data;
  g_mutex_lock(&race->gate);
  while (!race->run_replay) g_cond_wait(&race->changed, &race->gate);
  g_mutex_unlock(&race->gate);

  race->result = signet_replay_check_and_mark(race->cache, "request", now, now);

  g_mutex_lock(&race->gate);
  race->replay_done = true;
  g_cond_broadcast(&race->changed);
  g_mutex_unlock(&race->gate);
  return NULL;
}

int main(void) {
  CHECK(sqlite3_initialize() == SQLITE_OK);
  CHECK(sqlite3_shutdown() == SQLITE_OK);
  CHECK(sqlite3_config(SQLITE_CONFIG_GETMUTEX, &original) == SQLITE_OK);
  CHECK(original.xMutexEnter && original.xMutexTry && original.xMutexLeave);
  sqlite3_mutex_methods observed = original;
  observed.xMutexEnter = mutex_enter;
  observed.xMutexTry = mutex_try;
  observed.xMutexLeave = mutex_leave;
  CHECK(sqlite3_config(SQLITE_CONFIG_MUTEX, &observed) == SQLITE_OK);

  SignetStoreConfig store_cfg = {
    .db_path = ":memory:",
    .master_key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
  };
  SignetStore *store = signet_store_open(&store_cfg);
  CHECK(store != NULL);
  SignetReplayCacheConfig cfg = {
    .max_entries = 10, .ttl_seconds = 60, .skew_seconds = 10,
  };
  Race race = {.db = signet_store_get_db(store), .cache = signet_replay_cache_new(&cfg)};
  CHECK(race.cache != NULL);
  race.db_mutex = sqlite3_db_mutex(race.db);
  CHECK(race.db_mutex != NULL);
  g_mutex_init(&race.gate);
  g_cond_init(&race.changed);
  signet_replay_cache_attach(race.cache, store, SIGNET_REPLAY_NIP46_BOUND);
  GThread *request = g_thread_new("durable-replay", replay_request, &race);

  /* Same store entry point as SIGHUP, including with no provisioner changes.
   * If BEGIN leaks the mutex, run replay before reconciliation resumes;
   * otherwise run replay after reconciliation has committed. */
  g_private_set(&reload_thread, &race);
  int rc = signet_store_reconcile_provisioners(store, NULL, 0, 0, now, NULL);
  g_private_set(&reload_thread, NULL);
  g_mutex_lock(&race.gate);
  race.run_replay = true;
  g_cond_broadcast(&race.changed);
  g_mutex_unlock(&race.gate);
  g_thread_join(request);

  CHECK(rc == 0);
  CHECK(race.result == SIGNET_REPLAY_OK);
  CHECK(signet_replay_check_and_mark(race.cache, "request", now, now) ==
        SIGNET_REPLAY_DUPLICATE);
  signet_replay_cache_free(race.cache);
  signet_store_close(store);
  g_cond_clear(&race.changed);
  g_mutex_clear(&race.gate);
  CHECK(sqlite3_shutdown() == SQLITE_OK);
  return 0;
}
