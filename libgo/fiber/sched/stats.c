/* Opt-in scheduler placement and wake statistics (nostrc-u19cz.23).
 *
 * Measurement only: nothing here feeds a scheduling decision. While off, the
 * scheduler pays one relaxed load of gof_stats_on per site (sched.h).
 *
 * Per-fiber counters live in a gof_fiber_stats the fiber's first run allocates
 * while statistics are on. Exactly one worker writes them at a time, the one
 * running the fiber, so updates are relaxed load/store pairs, not RMWs; a
 * fiber moves between workers only through the run-queue locks and the
 * q9lp0 claim CAS, which order one worker's updates before the next one's.
 * Snapshots read them concurrently (hence atomics) under the introspection
 * registry lock, which keeps the fiber alive.
 *
 * Reset windows: a reset bumps stats_gen. A writer that finds its fiber's gen stale
 * zeroes its own counters before counting (it is their only writer), and a
 * snapshot ignores fibers whose gen is stale, so no writer is ever raced by a
 * second writer. */
#define _POSIX_C_SOURCE 200809L
#include "sched.h"
#include "../debug/debug.h"
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define ROLES   GOF_STATS_MAX_ROLES
#define WORKERS GOF_STATS_MAX_WORKERS

_Atomic int gof_stats_on;
_Atomic uint64_t gof_wake_counters[GOF_WK_COUNT];

typedef struct gof_fiber_stats {
  _Atomic uint64_t gen;
  _Atomic uint64_t runs, migrations, run_ns, max_ns;
  _Atomic uint64_t on_worker[WORKERS];
  _Atomic uint64_t with_role[ROLES];
  int last_worker; /* writer-private: the previous run's worker, -1 none */
} gof_fiber_stats;

typedef struct role_agg {
  uint64_t fibers, runs, migrations, run_ns, max_ns;
  uint64_t on_worker[WORKERS];
  uint64_t with_role[ROLES];
} role_agg;

static pthread_mutex_t stats_mu = PTHREAD_MUTEX_INITIALIZER;
static const char *role_labels[ROLES]; /* stats_mu; [0] unused (untagged) */
static int nroles = 1;                 /* stats_mu */
static _Atomic int nroles_pub = 1;     /* the same, for the per-run scan */
static _Atomic int role_where[ROLES];  /* worker + 1 where the role last started a run; 0 none */
static role_agg retired[ROLES];        /* stats_mu: fibers that finished in the window */
static _Atomic uint64_t stats_gen = 1;
static uint64_t window_start_ns;       /* stats_mu */
static _Atomic int stats_chosen;       /* the API decided before the scheduler read the env */

static uint64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static uint64_t ld(_Atomic uint64_t *p) { return atomic_load_explicit(p, memory_order_relaxed); }
static void st(_Atomic uint64_t *p, uint64_t v) { atomic_store_explicit(p, v, memory_order_relaxed); }
static void bump(_Atomic uint64_t *p) { st(p, ld(p) + 1); } /* single writer */

void gof_stats_init_from_env(void) {
  pthread_mutex_lock(&stats_mu);
  if (!window_start_ns) window_start_ns = mono_ns();
  pthread_mutex_unlock(&stats_mu);
  if (atomic_load(&stats_chosen)) return;
  const char *env = getenv("GOF_SCHED_STATS");
  atomic_store_explicit(&gof_stats_on, env && atoi(env) != 0, memory_order_relaxed);
}

int gof_sched_stats_set_enabled(int enable) {
  atomic_store(&stats_chosen, 1);
  pthread_mutex_lock(&stats_mu);
  if (!window_start_ns) window_start_ns = mono_ns();
  pthread_mutex_unlock(&stats_mu);
  return atomic_exchange_explicit(&gof_stats_on, enable ? 1 : 0, memory_order_relaxed);
}

int gof_sched_stats_enabled(void) { return gof_stats_enabled_fast(); }

void gof_set_role(const char *role) {
  gof_fiber *f = gof_sched_current();
  if (!f) return;
  int idx = 0;
  if (role) {
    pthread_mutex_lock(&stats_mu);
    for (int i = 1; i < nroles && !idx; ++i)
      if (!strcmp(role_labels[i], role)) idx = i;
    if (!idx && nroles < ROLES) {
      role_labels[nroles] = role;
      idx = nroles++;
      atomic_store_explicit(&nroles_pub, nroles, memory_order_relaxed);
    }
    pthread_mutex_unlock(&stats_mu);
  }
  atomic_store_explicit(&f->role, idx, memory_order_relaxed);
}

static gof_fiber_stats *fiber_stats(gof_fiber *f) {
  gof_fiber_stats *s = atomic_load_explicit(&f->stats, memory_order_acquire);
  if (s) return s;
  s = calloc(1, sizeof(*s));
  if (!s) return NULL;
  s->last_worker = -1;
  atomic_store_explicit(&f->stats, s, memory_order_release);
  return s;
}

uint64_t gof_stats_run_begin(gof_fiber *f, int worker, int nworkers) {
  gof_fiber_stats *s = fiber_stats(f);
  if (!s || worker < 0 || worker >= WORKERS) return 0;
  (void)nworkers;
  uint64_t gen = atomic_load_explicit(&stats_gen, memory_order_acquire);
  if (atomic_load_explicit(&s->gen, memory_order_relaxed) != gen) {
    st(&s->runs, 0); st(&s->migrations, 0); st(&s->run_ns, 0); st(&s->max_ns, 0);
    for (int i = 0; i < WORKERS; ++i) st(&s->on_worker[i], 0);
    for (int i = 0; i < ROLES; ++i) st(&s->with_role[i], 0);
    s->last_worker = -1;
    atomic_store_explicit(&s->gen, gen, memory_order_release);
  }
  bump(&s->runs);
  bump(&s->on_worker[worker]);
  if (s->last_worker >= 0 && s->last_worker != worker) bump(&s->migrations);
  s->last_worker = worker;
  int role = atomic_load_explicit(&f->role, memory_order_relaxed);
  int n = atomic_load_explicit(&nroles_pub, memory_order_relaxed);
  for (int r = 1; r < n; ++r)
    if (r != role && atomic_load_explicit(&role_where[r], memory_order_relaxed) == worker + 1)
      bump(&s->with_role[r]);
  if (role > 0) atomic_store_explicit(&role_where[role], worker + 1, memory_order_relaxed);
  uint64_t now = mono_ns();
  return now ? now : 1;
}

void gof_stats_run_end(gof_fiber *f, uint64_t begin_ns) {
  gof_fiber_stats *s = atomic_load_explicit(&f->stats, memory_order_relaxed);
  if (!s) return;
  uint64_t now = mono_ns(), dt = now > begin_ns ? now - begin_ns : 0;
  st(&s->run_ns, ld(&s->run_ns) + dt);
  if (dt > ld(&s->max_ns)) st(&s->max_ns, dt);
}

void gof_stats_note_late(uint64_t late_ns) {
  atomic_fetch_add_explicit(&gof_wake_counters[GOF_WK_timed_late_ns], late_ns, memory_order_relaxed);
  _Atomic uint64_t *max = &gof_wake_counters[GOF_WK_timed_late_max_ns];
  uint64_t cur = ld(max);
  while (late_ns > cur &&
         !atomic_compare_exchange_weak_explicit(max, &cur, late_ns, memory_order_relaxed,
                                                memory_order_relaxed)) {}
}

static void add_fiber(role_agg *a, gof_fiber_stats *s) {
  a->fibers++;
  a->runs += ld(&s->runs);
  a->migrations += ld(&s->migrations);
  a->run_ns += ld(&s->run_ns);
  uint64_t m = ld(&s->max_ns);
  if (m > a->max_ns) a->max_ns = m;
  for (int i = 0; i < WORKERS; ++i) a->on_worker[i] += ld(&s->on_worker[i]);
  for (int i = 0; i < ROLES; ++i) a->with_role[i] += ld(&s->with_role[i]);
}

/* Before the fiber leaves the registry: fold it into its role and hide it from
 * snapshots (gen 0 is never current), so no snapshot counts it twice. */
void gof_stats_retire(gof_fiber *f) {
  gof_fiber_stats *s = atomic_load_explicit(&f->stats, memory_order_relaxed);
  if (!s) return;
  pthread_mutex_lock(&stats_mu);
  if (ld(&s->gen) == atomic_load(&stats_gen) && ld(&s->runs)) {
    int role = atomic_load_explicit(&f->role, memory_order_relaxed);
    add_fiber(&retired[role > 0 && role < ROLES ? role : 0], s);
  }
  atomic_store_explicit(&s->gen, 0, memory_order_release);
  pthread_mutex_unlock(&stats_mu);
}

/* After the fiber left the registry (no snapshot can reach it). */
void gof_stats_release(gof_fiber *f) {
  free(atomic_exchange_explicit(&f->stats, NULL, memory_order_relaxed));
}

void gof_sched_stats_reset(void) {
  pthread_mutex_lock(&stats_mu);
  atomic_fetch_add_explicit(&stats_gen, 1, memory_order_release);
  memset(retired, 0, sizeof(retired));
  for (int i = 0; i < GOF_WK_COUNT; ++i) st(&gof_wake_counters[i], 0);
  window_start_ns = mono_ns();
  pthread_mutex_unlock(&stats_mu);
}

typedef struct collect { role_agg *agg; uint64_t gen; } collect;
static void collect_one(gof_fiber *f, void *user) {
  collect *c = user;
  gof_fiber_stats *s = atomic_load_explicit(&f->stats, memory_order_acquire);
  if (!s || atomic_load_explicit(&s->gen, memory_order_acquire) != c->gen || !ld(&s->runs)) return;
  int role = atomic_load_explicit(&f->role, memory_order_relaxed);
  add_fiber(&c->agg[role > 0 && role < ROLES ? role : 0], s);
}

/* Caller holds stats_mu. agg has ROLES entries. */
static int collect_locked(role_agg *agg) {
  memcpy(agg, retired, sizeof(retired));
  collect c = {agg, atomic_load(&stats_gen)};
  gof_introspect_foreach(collect_one, &c); /* lock order: stats_mu -> registry */
  return nroles;
}

static const char *label_locked(int i) { return i ? role_labels[i] : "(untagged)"; }

size_t gof_sched_role_stats(gof_role_stats *out, size_t max) {
  role_agg *agg = calloc(ROLES, sizeof(*agg));
  if (!agg) return 0;
  pthread_mutex_lock(&stats_mu);
  int n = collect_locked(agg);
  for (int i = 0; out && i < n && (size_t)i < max; ++i) {
    gof_role_stats *o = &out[i];
    memset(o, 0, sizeof(*o));
    o->role = label_locked(i);
    o->fibers = agg[i].fibers; o->runs = agg[i].runs; o->migrations = agg[i].migrations;
    o->run_ns = agg[i].run_ns; o->max_quantum_ns = agg[i].max_ns;
    memcpy(o->on_worker, agg[i].on_worker, sizeof(o->on_worker));
    memcpy(o->with_role, agg[i].with_role, sizeof(o->with_role));
  }
  pthread_mutex_unlock(&stats_mu);
  free(agg);
  return (size_t)n;
}

void gof_sched_wake_stats(gof_wake_stats *out) {
  if (!out) return;
  uint64_t v[GOF_WK_COUNT];
  for (int i = 0; i < GOF_WK_COUNT; ++i) v[i] = ld(&gof_wake_counters[i]);
  _Static_assert(sizeof(gof_wake_stats) == sizeof(v), "gof_wake_stats mirrors GOF_WAKE_COUNTERS");
  memcpy(out, v, sizeof(v));
}

typedef struct jbuf { char *buf; size_t cap, len; } jbuf;
static void jput(jbuf *b, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char *at = b->len < b->cap ? b->buf + b->len : NULL;
  int n = vsnprintf(at, at ? b->cap - b->len : 0, fmt, ap);
  va_end(ap);
  if (n > 0) b->len += (size_t)n;
}
static void jstr(jbuf *b, const char *s) {
  jput(b, "\"");
  for (; *s; ++s) {
    unsigned char c = (unsigned char)*s;
    if (c == '"' || c == '\\') jput(b, "\\%c", c);
    else if (c < 0x20) jput(b, "\\u%04x", c);
    else jput(b, "%c", c);
  }
  jput(b, "\"");
}

size_t gof_sched_stats_json(char *buf, size_t cap) {
  jbuf b = {buf, buf ? cap : 0, 0};
  role_agg *agg = calloc(ROLES, sizeof(*agg));
  int nw = gof_sched_nworkers();
  if (nw < 0) nw = 0;
  if (nw > WORKERS) nw = WORKERS;
  pthread_mutex_lock(&stats_mu);
  int n = agg ? collect_locked(agg) : 0;
  uint64_t window = mono_ns() - window_start_ns;
  jput(&b, "{\"enabled\":%s,\"window_ns\":%llu,\"nworkers\":%d,\"roles\":[",
       gof_stats_enabled_fast() ? "true" : "false", (unsigned long long)window, nw);
  for (int i = 0; i < n; ++i) {
    role_agg *a = &agg[i];
    jput(&b, "%s{\"role\":", i ? "," : "");
    jstr(&b, label_locked(i));
    jput(&b, ",\"fibers\":%llu,\"runs\":%llu,\"migrations\":%llu,\"run_ns\":%llu,\"max_quantum_ns\":%llu,"
             "\"on_worker\":[",
         (unsigned long long)a->fibers, (unsigned long long)a->runs, (unsigned long long)a->migrations,
         (unsigned long long)a->run_ns, (unsigned long long)a->max_ns);
    for (int w = 0; w < nw; ++w) jput(&b, "%s%llu", w ? "," : "", (unsigned long long)a->on_worker[w]);
    jput(&b, "],\"with\":{");
    int first = 1;
    for (int r = 1; r < n; ++r) {
      if (r == i) continue;
      jput(&b, "%s", first ? "" : ",");
      jstr(&b, label_locked(r));
      jput(&b, ":%llu", (unsigned long long)a->with_role[r]);
      first = 0;
    }
    jput(&b, "}}");
  }
  pthread_mutex_unlock(&stats_mu);
  free(agg);
  jput(&b, "],\"wakes\":{");
  static const char *const names[] = {
#define GOF_WK_NAME(name) #name,
    GOF_WAKE_COUNTERS(GOF_WK_NAME)
#undef GOF_WK_NAME
  };
  for (int i = 0; i < GOF_WK_COUNT; ++i)
    jput(&b, "%s\"%s\":%llu", i ? "," : "", names[i], (unsigned long long)ld(&gof_wake_counters[i]));
  gof_sched_stats sched = {0};
  if (gof_sched_is_initialized()) gof_sched_get_stats(&sched); /* never initializes it */
  jput(&b, "},\"steals_attempted\":%llu,\"steals_success\":%llu}",
       (unsigned long long)sched.steals_attempted, (unsigned long long)sched.steals_success);
  if (b.cap) b.buf[b.len < b.cap ? b.len : b.cap - 1] = '\0';
  return b.len;
}

void gof_sched_stats_dump(int fd) {
  size_t need = gof_sched_stats_json(NULL, 0);
  char *text = malloc(need + 2);
  if (!text) return;
  size_t len = gof_sched_stats_json(text, need + 1);
  if (len > need) len = need; /* a role appeared between the two passes */
  text[len] = '\n';
  size_t off = 0;
  while (off < len + 1) {
    long w = (long)write(fd, text + off, (unsigned)(len + 1 - off));
    if (w <= 0) break;
    off += (size_t)w;
  }
  free(text);
}
