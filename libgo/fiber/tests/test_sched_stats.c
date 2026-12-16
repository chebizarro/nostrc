/* Opt-in scheduler statistics (nostrc-u19cz.23): off they count nothing; on
 * they attribute runs to roles and workers, survive fiber exit, restart on
 * reset, and count one poller enqueue per idle readiness. */
#define _POSIX_C_SOURCE 200809L
/* The assertions carry the test's calls; keep them in Release too. */
#undef NDEBUG
#include "libgo/fiber.h"
#include "libgo/fiber_chan.h"
#include "test_net.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PINGS 500
#define READS 50

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int finished;
static gof_chan_t *to_pong, *to_ping;

static void done(void) {
  pthread_mutex_lock(&mu);
  ++finished;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
}
static void await_finished(int n) {
  pthread_mutex_lock(&mu);
  while (finished < n) pthread_cond_wait(&cv, &mu);
  pthread_mutex_unlock(&mu);
}

static void ping(void *arg) {
  (void)arg;
  gof_set_role("ping");
  for (intptr_t i = 0; i < PINGS; ++i) {
    void *v;
    assert(gof_chan_send(to_pong, (void *)(i + 1)) == 0);
    assert(gof_chan_recv(to_ping, &v) == 0 && v == (void *)(i + 1));
  }
  done();
}
static void pong(void *arg) {
  (void)arg;
  gof_set_role("pong");
  for (int i = 0; i < PINGS; ++i) {
    void *v;
    assert(gof_chan_recv(to_pong, &v) == 0);
    assert(gof_chan_send(to_ping, v) == 0);
  }
  done();
}

static const gof_role_stats *find(const gof_role_stats *r, size_t n, const char *role) {
  for (size_t i = 0; i < n; ++i)
    if (!strcmp(r[i].role, role)) return &r[i];
  return NULL;
}
static int index_of(const gof_role_stats *r, size_t n, const char *role) {
  for (size_t i = 0; i < n; ++i)
    if (!strcmp(r[i].role, role)) return (int)i;
  return -1;
}

static void run_pingpong(void) {
  to_pong = gof_chan_make(0);
  to_ping = gof_chan_make(0);
  assert(to_pong && to_ping);
  int before = finished;
  assert(gof_spawn(pong, NULL, 0));
  assert(gof_spawn(ping, NULL, 0));
  await_finished(before + 2);
}

#if !defined(_WIN32)
static gof_socket_t sv[2];
static int parked; /* committed parks on sv[0] (mu) */
void gof_trace_on_block(gof_socket_t fd, int events) {
  (void)events;
  if (fd != sv[0]) return;
  pthread_mutex_lock(&mu);
  ++parked;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
}
static void reader(void *arg) {
  (void)arg;
  gof_set_role("reader");
  for (int i = 0; i < READS; ++i) {
    char byte;
    assert(gof_read(sv[0], &byte, 1) == 1 && byte == (char)i);
  }
  done();
}
#endif

int main(void) {
  test_net_init();
  assert(gof_set_nworkers(1) == 0);
  assert(gof_start_background(0) == 0);
  /* Off by default. A suite-wide GOF_SCHED_STATS=1 run turns it on: check
   * that the environment was honoured, then switch it off and start a clean
   * window. Off, nothing counts. */
  const char *env = getenv("GOF_SCHED_STATS");
  assert(gof_sched_stats_enabled() == (env && atoi(env) != 0));
  if (gof_sched_stats_enabled()) {
    assert(gof_sched_stats_set_enabled(0) == 1);
    gof_sched_stats_reset();
  }
  run_pingpong();
  gof_wake_stats w;
  gof_sched_wake_stats(&w);
  const uint64_t *words = (const uint64_t *)&w;
  for (size_t i = 0; i < sizeof(w) / sizeof(*words); ++i) assert(words[i] == 0);
  gof_role_stats roles[GOF_STATS_MAX_ROLES];
  size_t n = gof_sched_role_stats(roles, GOF_STATS_MAX_ROLES);
  for (size_t i = 0; i < n; ++i) assert(roles[i].runs == 0 && roles[i].fibers == 0);

  /* On: two finished fibers are reported by role, on the only worker. */
  assert(gof_sched_stats_set_enabled(1) == 0);
  gof_sched_stats_reset();
  run_pingpong();
  n = gof_sched_role_stats(roles, GOF_STATS_MAX_ROLES);
  const gof_role_stats *pi = find(roles, n, "ping"), *po = find(roles, n, "pong");
  int pong_index = index_of(roles, n, "pong");
  assert(pi && po && pong_index > 0 && !strcmp(roles[0].role, "(untagged)"));
  assert(pi->fibers == 1 && po->fibers == 1);
  /* Each exchange parks each side at least once; the worker never changes. */
  assert(pi->runs >= PINGS && po->runs >= PINGS);
  assert(pi->on_worker[0] == pi->runs && pi->migrations == 0);
  assert(pi->run_ns > 0 && pi->max_quantum_ns > 0 && pi->max_quantum_ns <= pi->run_ns);
  /* Only ping's very first run can precede pong's first. */
  assert(pi->with_role[pong_index] + 1 >= pi->runs);
  gof_sched_wake_stats(&w);
  assert(w.enq_local > 0 && w.poll_returns == 0);

  /* JSON: snprintf semantics, and the roles it names. */
  size_t need = gof_sched_stats_json(NULL, 0);
  char *json = malloc(need + 1);
  assert(json && gof_sched_stats_json(json, need + 1) == need && strlen(json) == need);
  assert(json[0] == '{' && json[need - 1] == '}');
  assert(strstr(json, "\"role\":\"ping\"") && strstr(json, "\"with\":{\"ping\":"));
  assert(strstr(json, "\"enabled\":true") && strstr(json, "\"poll_returns\":0"));
  char small[8];
  assert(gof_sched_stats_json(small, sizeof(small)) >= sizeof(small) && strlen(small) == sizeof(small) - 1);
  free(json);

  /* Reset starts a new window. */
  gof_sched_stats_reset();
  n = gof_sched_role_stats(roles, GOF_STATS_MAX_ROLES);
  for (size_t i = 0; i < n; ++i) assert(roles[i].runs == 0 && roles[i].fibers == 0);
  gof_sched_wake_stats(&w);
  assert(w.enq_local == 0 && w.sleepers_add == 0);

#if !defined(_WIN32)
  /* Idle readiness: write only after the reader's park committed, so every
   * readiness claims a BLOCKED fiber and the poller enqueues it exactly once,
   * signalling the worker if it was already idle. */
  assert(test_socketpair(SOCK_STREAM, sv) == 0);
  int before = finished;
  assert(gof_spawn(reader, NULL, 0));
  for (int i = 0; i < READS; ++i) {
    pthread_mutex_lock(&mu);
    while (parked <= i) pthread_cond_wait(&cv, &mu);
    pthread_mutex_unlock(&mu);
    char byte = (char)i;
    assert(test_raw_write(sv[1], &byte, 1) == 1);
  }
  await_finished(before + 1);
  gof_sched_wake_stats(&w);
  const char *poll_mode = getenv("GOF_POLL");
  if (poll_mode && !strcmp(poll_mode, "worker")) {
    /* GOF_POLL=worker (nostrc-u19cz.18): the worker takes each readiness
     * from its own set and enqueues locally; no poller thread exists. */
    assert(w.enq_poller == 0 && w.sig_poller == 0 && w.poll_returns == 0);
    assert(w.owned_events >= READS && w.enq_local >= READS);
  } else {
    assert(w.enq_poller == READS);
    assert(w.sig_poller + w.poller_target_busy == READS);
    assert(w.poll_returns >= READS && w.poll_events >= READS);
  }
  n = gof_sched_role_stats(roles, GOF_STATS_MAX_ROLES);
  const gof_role_stats *rd = find(roles, n, "reader");
  assert(rd && rd->fibers == 1 && rd->runs >= READS + 1);
  test_close(sv[0]);
  test_close(sv[1]);
#endif

  /* Off again: counting stops, the window is kept. */
  gof_sched_wake_stats(&w);
  uint64_t kept = w.enq_local;
  assert(gof_sched_stats_set_enabled(0) == 1);
  run_pingpong();
  gof_sched_wake_stats(&w);
  assert(w.enq_local == kept);

  gof_request_stop();
  assert(gof_join_background() == 0);
  puts("sched stats: off counts nothing; roles, workers, reset, JSON and idle readiness accounted");
  return 0;
}
