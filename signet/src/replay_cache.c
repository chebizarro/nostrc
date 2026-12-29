/* SPDX-License-Identifier: MIT
 *
 * replay_cache.c - Replay protection with optional durable store markers.
 */

#include "replay_cache_private.h"
#include <sqlite3.h>

#include <glib.h>
#include <stdbool.h>
#include <string.h>

typedef struct {
  char *id;          /* owned */
  char *scope;       /* owned; NULL when unscoped */
  int64_t seen_at;   /* unix seconds */
  GList *link;       /* link in insertion-order queue (oldest->newest) */
} SignetReplayEntry;

struct SignetReplayCache {
  size_t max_entries;
  uint32_t ttl_seconds;
  uint32_t skew_seconds;
  size_t max_entries_per_scope;
  bool refuse_when_full;
  SignetStore *store;
  SignetReplayLane lane;

  /* scope -> number of cached ids charged to it (GUINT_TO_POINTER) */
  GHashTable *scope_counts;

  /* key: entry->id (do not free key separately; freed in value destroy) */
  GHashTable *by_id; /* char* -> SignetReplayEntry* */

  /* insertion-order queue for TTL pruning and bounded eviction */
  GQueue *order;     /* SignetReplayEntry* */

  GMutex mu;
};

static void signet_replay_entry_free(SignetReplayEntry *e) {
  if (!e) return;
  g_free(e->id);
  e->id = NULL;
  g_free(e->scope);
  e->scope = NULL;
  e->seen_at = 0;
  e->link = NULL;
  g_free(e);
}

static void signet_replay_evict_entry_locked(SignetReplayCache *c, SignetReplayEntry *e) {
  if (!c || !e) return;

  if (e->scope) {
    guint n = GPOINTER_TO_UINT(g_hash_table_lookup(c->scope_counts, e->scope));
    if (n <= 1) (void)g_hash_table_remove(c->scope_counts, e->scope);
    else g_hash_table_insert(c->scope_counts, g_strdup(e->scope),
                             GUINT_TO_POINTER(n - 1));
  }

  /* Remove from queue first while e is still valid. */
  if (e->link) {
    g_queue_delete_link(c->order, e->link);
    e->link = NULL;
  } else {
    (void)g_queue_remove(c->order, e);
  }

  /* Removing from the hash table frees the entry via value destroy. */
  (void)g_hash_table_remove(c->by_id, e->id);
}

static void signet_replay_prune_expired_locked(SignetReplayCache *c, int64_t now) {
  if (!c) return;
  if (c->ttl_seconds == 0) return;

  while (!g_queue_is_empty(c->order)) {
    SignetReplayEntry *e = (SignetReplayEntry *)g_queue_peek_head(c->order);
    if (!e) {
      (void)g_queue_pop_head(c->order);
      continue;
    }

    int64_t age = now - e->seen_at;
    if (age <= (int64_t)c->ttl_seconds) break;

    signet_replay_evict_entry_locked(c, e);
  }
}

SignetReplayCache *signet_replay_cache_new(const SignetReplayCacheConfig *cfg) {
  if (!cfg) return NULL;
  if (cfg->max_entries == 0) return NULL;
  /* SG-06 (security review 2026-11-29): the 2u * skew_seconds TTL floor below
   * must not wrap; validate independently of any config loader. */
  if (cfg->skew_seconds > UINT32_MAX / 2u) return NULL;

  SignetReplayCache *c = g_new0(SignetReplayCache, 1);
  if (!c) return NULL;

  c->max_entries = cfg->max_entries;
  c->ttl_seconds = cfg->ttl_seconds;
  c->skew_seconds = cfg->skew_seconds;
  /* An id must outlive the window in which its created_at passes the skew
   * check ([seen - skew, seen + skew] as seen at mark time). */
  if (c->skew_seconds > 0 && c->ttl_seconds < 2u * c->skew_seconds)
    c->ttl_seconds = 2u * c->skew_seconds;
  c->max_entries_per_scope = cfg->max_entries_per_scope;
  c->refuse_when_full = cfg->refuse_when_full;
  c->scope_counts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

  g_mutex_init(&c->mu);

  c->order = g_queue_new();
  if (!c->order) {
    g_mutex_clear(&c->mu);
    g_free(c);
    return NULL;
  }

  c->by_id = g_hash_table_new_full(g_str_hash,
                                  g_str_equal,
                                  NULL, /* key freed by value destroy */
                                  (GDestroyNotify)signet_replay_entry_free);
  if (!c->by_id) {
    g_queue_free(c->order);
    g_mutex_clear(&c->mu);
    g_free(c);
    return NULL;
  }

  return c;
}

void signet_replay_cache_free(SignetReplayCache *c) {
  if (!c) return;

  g_mutex_lock(&c->mu);

  /* Destroying the hash table frees all entries. The queue then only holds
   * stale pointers in its nodes; g_queue_free() does not dereference them. */
  g_clear_pointer(&c->by_id, g_hash_table_destroy);
  g_clear_pointer(&c->order, g_queue_free);
  g_clear_pointer(&c->scope_counts, g_hash_table_destroy);

  g_mutex_unlock(&c->mu);

  g_mutex_clear(&c->mu);
  g_free(c);
}

static bool signet_replay_skew_check(const SignetReplayCache *c,
                                     int64_t event_created_at,
                                     int64_t now,
                                     SignetReplayResult *out) {
  if (!c || !out) return false;

  if (c->skew_seconds == 0) {
    *out = SIGNET_REPLAY_OK;
    return true;
  }

  /* A missing/invalid timestamp on an event we are asked to skew-check is
   * malformed; fail closed rather than silently skipping validation. */
  if (event_created_at <= 0) {
    *out = SIGNET_REPLAY_INVALID;
    return true;
  }

  int64_t min_ok = now - (int64_t)c->skew_seconds;
  int64_t max_ok = now + (int64_t)c->skew_seconds;

  if (event_created_at < min_ok) {
    *out = SIGNET_REPLAY_TOO_OLD;
    return true;
  }
  if (event_created_at > max_ok) {
    *out = SIGNET_REPLAY_TOO_FAR_IN_FUTURE;
    return true;
  }

  *out = SIGNET_REPLAY_OK;
  return true;
}

void signet_replay_cache_attach(SignetReplayCache *c, SignetStore *store,
                                SignetReplayLane lane) {
  c->store = store;
  c->lane = lane;
}

bool signet_replay_is_durable(const SignetReplayCache *c) {
  return c && c->store;
}

static int replay_family(const SignetReplayCache *c) {
  return c->lane <= SIGNET_REPLAY_NIP46_UNPAIRED ? 1 : 2;
}

static SignetReplayResult replay_store_error(sqlite3 *db) {
  if (db) g_warning("[signet] durable replay operation failed: %s", sqlite3_errmsg(db));
  return SIGNET_REPLAY_INVALID;
}

static SignetReplayResult replay_check_db(SignetReplayCache *c, sqlite3 *db,
    const char *id, int64_t created_at, int64_t now) {
  sqlite3_stmt *st = NULL;
  int rc = sqlite3_prepare_v2(db,
      "SELECT 1 FROM replay_markers WHERE family=?1 AND event_id=?2 "
      "UNION ALL SELECT 2 FROM replay_retirement WHERE family=?1 AND retired_through>=?3 "
      "LIMIT 1;", -1, &st, NULL);
  if (rc == SQLITE_OK) rc = sqlite3_bind_int(st, 1, replay_family(c));
  if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, 2, id, -1, SQLITE_STATIC);
  if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, 3, created_at);
  if (rc == SQLITE_OK) rc = sqlite3_step(st);
  SignetReplayResult result = SIGNET_REPLAY_INVALID;
  if (rc == SQLITE_ROW) {
    result = sqlite3_column_int(st, 0) == 1 ? SIGNET_REPLAY_DUPLICATE : SIGNET_REPLAY_TOO_OLD;
  } else if (rc == SQLITE_DONE) {
    signet_replay_skew_check(c, created_at, now, &result);
  } else {
    result = replay_store_error(db);
  }
  sqlite3_finalize(st);
  return result;
}

SignetReplayResult signet_replay_check(SignetReplayCache *c, const char *id,
                                       int64_t created_at, int64_t now) {
  if (!signet_replay_is_durable(c) || !c->skew_seconds || !id || !*id || strlen(id) > 256 ||
      now <= 0 || now > INT64_MAX - c->ttl_seconds)
    return SIGNET_REPLAY_INVALID;
  sqlite3 *db = signet_store_get_db(c->store);
  return db ? replay_check_db(c, db, id, created_at, now) : SIGNET_REPLAY_INVALID;
}

/* Retirement and deletion are atomic. Even if the operator widens the
 * skew window or the clock moves backwards, a retired event stays too old.
 * A previously recorded expiry is never shortened by a config change. */
static bool replay_prune_db(SignetReplayCache *c, sqlite3 *db, int64_t now) {
  const char *sql[] = {
    "INSERT INTO replay_retirement(family,retired_through) "
    "SELECT ?1, MAX(created_at) FROM replay_markers "
    "WHERE family=?1 AND expires_at<?2 AND created_at<?3 HAVING COUNT(*)>0 "
    "ON CONFLICT(family) DO UPDATE SET retired_through="
    "MAX(retired_through,excluded.retired_through);",
    "DELETE FROM replay_markers WHERE family=?1 AND expires_at<?2 AND created_at<?3;",
  };
  for (size_t i = 0; i < G_N_ELEMENTS(sql); ++i) {
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(db, sql[i], -1, &st, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int(st, 1, replay_family(c));
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, 2, now);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, 3, now - c->skew_seconds);
    if (rc == SQLITE_OK) rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return false;
  }
  return true;
}

/* A refusal for capacity names the capacity: which lane, how full it and the
 * sender's share are, and against which limits. Without this an operator
 * sees only "replay_full" and cannot tell a busy sender from a wrong lane.
 * The sender is a public key. Read-only; failures here change nothing. */
static void replay_log_full(SignetReplayCache *c, sqlite3 *db,
                            const char *sender, int64_t now) {
  sqlite3_stmt *st = NULL;
  long long lane_count = -1, sender_count = -1, unexpired = -1;
  if (sqlite3_prepare_v2(db,
        "SELECT COUNT(*), COALESCE(SUM(sender=?2),0), COALESCE(SUM(expires_at>=?3),0) "
        "FROM replay_markers WHERE lane=?1;", -1, &st, NULL) == SQLITE_OK &&
      sqlite3_bind_int(st, 1, c->lane) == SQLITE_OK &&
      sqlite3_bind_text(st, 2, sender ? sender : "", -1, SQLITE_STATIC) == SQLITE_OK &&
      sqlite3_bind_int64(st, 3, now) == SQLITE_OK &&
      sqlite3_step(st) == SQLITE_ROW) {
    lane_count = sqlite3_column_int64(st, 0);
    sender_count = sqlite3_column_int64(st, 1);
    unexpired = sqlite3_column_int64(st, 2);
  }
  sqlite3_finalize(st);
  g_warning("[signet] replay full: lane=%d sender=%s lane_markers=%lld (unexpired %lld) "
            "lane_limit=%zu sender_markers=%lld sender_limit=%zu ttl=%us skew=%us",
            (int)c->lane, sender && *sender ? sender : "-", lane_count, unexpired,
            c->max_entries, sender_count, c->max_entries_per_scope,
            (unsigned)c->ttl_seconds, (unsigned)c->skew_seconds);
}

/* Prepared and stepped under the writer transaction; other connections
 * cannot race either quota or the duplicate check with the insertion. */
static SignetReplayResult replay_mark_db(SignetReplayCache *c, sqlite3 *db,
    const char *sender, const char *id, int64_t created_at, int64_t now) {
  if (!c->skew_seconds) return SIGNET_REPLAY_INVALID;
  if (!replay_prune_db(c, db, now)) return replay_store_error(db);
  SignetReplayResult result = replay_check_db(c, db, id, created_at, now);
  if (result != SIGNET_REPLAY_OK) return result;

  sqlite3_stmt *st = NULL;
  int rc = sqlite3_prepare_v2(db,
      "INSERT INTO replay_markers(family,event_id,lane,sender,created_at,expires_at) "
      "SELECT ?1,?2,?3,?4,?5,?6 "
      "WHERE (SELECT COUNT(*) FROM replay_markers WHERE lane=?3)<?7 "
      "AND (?8=0 OR (SELECT COUNT(*) FROM replay_markers WHERE lane=?3 AND sender=?4)<?8);",
      -1, &st, NULL);
  if (rc == SQLITE_OK) rc = sqlite3_bind_int(st, 1, replay_family(c));
  if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, 2, id, -1, SQLITE_STATIC);
  if (rc == SQLITE_OK) rc = sqlite3_bind_int(st, 3, c->lane);
  if (rc == SQLITE_OK) rc = sqlite3_bind_text(st, 4, sender ? sender : "", -1, SQLITE_STATIC);
  if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, 5, created_at);
  if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, 6, now + c->ttl_seconds);
  if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, 7, (int64_t)c->max_entries);
  if (rc == SQLITE_OK) rc = sqlite3_bind_int64(st, 8, (int64_t)c->max_entries_per_scope);
  if (rc == SQLITE_OK) rc = sqlite3_step(st);
  result = rc == SQLITE_DONE
      ? (sqlite3_changes(db) == 1 ? SIGNET_REPLAY_OK : SIGNET_REPLAY_FULL)
      : replay_store_error(db);
  sqlite3_finalize(st);
  if (result == SIGNET_REPLAY_FULL) replay_log_full(c, db, sender, now);
  return result;
}

SignetReplayResult signet_replay_mark_in_connect_tx(SignetReplayCache *c,
    const char *sender, const char *id, int64_t created_at, int64_t now) {
  sqlite3 *db = signet_store_get_db(c->store);
  if (!db || sqlite3_get_autocommit(db)) return replay_store_error(db);
  return replay_mark_db(c, db, sender, id, created_at, now);
}

static SignetReplayResult replay_mark_durable(SignetReplayCache *c,
    const char *sender, const char *id, int64_t created_at, int64_t now) {
  if (now <= 0 || now > INT64_MAX - c->ttl_seconds) return SIGNET_REPLAY_INVALID;
  sqlite3 *db = signet_store_get_db(c->store);
  if (!db) return SIGNET_REPLAY_INVALID;
  sqlite3_mutex *mu = sqlite3_db_mutex(db);
  sqlite3_mutex_enter(mu);
  SignetReplayResult result = SIGNET_REPLAY_INVALID;
  if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) == SQLITE_OK) {
    result = replay_mark_db(c, db, sender, id, created_at, now);
    if (result == SIGNET_REPLAY_INVALID ||
        sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
      if (result != SIGNET_REPLAY_INVALID) result = replay_store_error(db);
      (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    }
  } else {
    result = replay_store_error(db);
  }
  sqlite3_mutex_leave(mu);
  return result;
}

SignetReplayResult signet_replay_check_and_mark(SignetReplayCache *c,
                                                const char *event_id_hex,
                                                int64_t event_created_at,
                                                int64_t now) {
  return signet_replay_check_and_mark_scoped(c, NULL, event_id_hex,
                                             event_created_at, now);
}

SignetReplayResult signet_replay_check_and_mark_scoped(SignetReplayCache *c,
                                                       const char *scope,
                                                       const char *event_id_hex,
                                                       int64_t event_created_at,
                                                       int64_t now) {
  if (!c) return SIGNET_REPLAY_OK; /* replay protection disabled */
  /* Missing/empty event id means we cannot dedup; reject rather than admit. */
  if (!event_id_hex || event_id_hex[0] == '\0') return SIGNET_REPLAY_INVALID;

  /* Defensive bound to avoid pathological memory use if caller passes junk.
   * An overlong id is malformed input, so fail closed rather than admit it. */
  if (strlen(event_id_hex) > 256) return SIGNET_REPLAY_INVALID;
  if (scope && strlen(scope) > 256) return SIGNET_REPLAY_INVALID;
  if (signet_replay_is_durable(c))
    return replay_mark_durable(c, scope, event_id_hex, event_created_at, now);

  g_mutex_lock(&c->mu);

  /* First, prune expired entries. */
  signet_replay_prune_expired_locked(c, now);

  /* Duplicate detection comes before the clock window: a redelivered,
   * already-executed request is a duplicate (dropped silently by callers)
   * even when its created_at has since left the window. */
  if (g_hash_table_contains(c->by_id, event_id_hex)) {
    g_mutex_unlock(&c->mu);
    return SIGNET_REPLAY_DUPLICATE;
  }

  SignetReplayResult skew_res = SIGNET_REPLAY_OK;
  (void)signet_replay_skew_check(c, event_created_at, now, &skew_res);
  if (skew_res != SIGNET_REPLAY_OK) {
    g_mutex_unlock(&c->mu);
    return skew_res;
  }

  /* A scope at its quota is refused: its own ids are never dropped early. */
  if (scope && c->max_entries_per_scope > 0 &&
      GPOINTER_TO_UINT(g_hash_table_lookup(c->scope_counts, scope)) >=
          c->max_entries_per_scope) {
    g_mutex_unlock(&c->mu);
    return SIGNET_REPLAY_FULL;
  }
  if (c->refuse_when_full &&
      (size_t)g_hash_table_size(c->by_id) >= c->max_entries) {
    g_mutex_unlock(&c->mu);
    return SIGNET_REPLAY_FULL;
  }

  /* Enforce bound with eviction from oldest. */
  while ((size_t)g_hash_table_size(c->by_id) >= c->max_entries && !g_queue_is_empty(c->order)) {
    SignetReplayEntry *old = (SignetReplayEntry *)g_queue_peek_head(c->order);
    if (!old) {
      (void)g_queue_pop_head(c->order);
      continue;
    }
    signet_replay_evict_entry_locked(c, old);
  }

  /* Insert new entry. */
  SignetReplayEntry *e = g_new0(SignetReplayEntry, 1);
  if (!e) {
    g_mutex_unlock(&c->mu);
    return SIGNET_REPLAY_OK;
  }

  e->id = g_strdup(event_id_hex);
  if (!e->id) {
    g_free(e);
    g_mutex_unlock(&c->mu);
    return SIGNET_REPLAY_OK;
  }

  e->seen_at = now;
  e->link = NULL;
  if (scope) {
    e->scope = g_strdup(scope);
    guint n = GPOINTER_TO_UINT(g_hash_table_lookup(c->scope_counts, scope));
    g_hash_table_insert(c->scope_counts, g_strdup(scope),
                        GUINT_TO_POINTER(n + 1));
  }

  g_queue_push_tail(c->order, e);
  e->link = g_queue_peek_tail_link(c->order);

  /* Key pointer is e->id; key is not freed separately. */
  g_hash_table_insert(c->by_id, e->id, e);

  g_mutex_unlock(&c->mu);
  return SIGNET_REPLAY_OK;
}