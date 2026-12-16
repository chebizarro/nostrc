/* A poller wake returns a fiber to the worker it last ran on, whichever of
 * several pollers saw the readiness (nostrc-u19cz.24). All pollers wait on the
 * one shared kqueue/epoll set (Darwin wakes every one of them per readiness),
 * so the poller that reports an event is arbitrary. Partition routing sent a
 * fiber whose worker lay outside that poller's partition to the partition's
 * first worker: with 3 pollers and 4 workers, a reader on worker 3 moved to
 * worker 1 or 2 whenever poller 1 or 2 reported its readiness.
 *
 * 4 workers, 3 pollers. Probe fibers report the worker they run on (libgo
 * names its workers gof-w<N>) until one lands on worker 3; that one becomes
 * the reader. Each byte is written only after the reader's park committed,
 * so every readiness goes through a poller. Every run must be on worker 3.
 * With GOF_POLL=worker (nostrc-u19cz.18) no poller runs: worker 3 takes the
 * readiness from its own set, and every run must still be on worker 3. */
#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif
/* The assertions carry the test's calls; keep them in Release too. */
#undef NDEBUG
#include "libgo/fiber.h"
#include "test_net.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WORKERS 4
#define POLLERS 3
#define TARGET 3
#define READS 200
#define MAX_PROBES 2000

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static gof_socket_t sv[2];
static int parked;     /* committed parks on sv[0] (mu) */
static int probed;     /* probes that reported (mu) */
static int last_probe; /* worker of the latest probe (mu) */
static int reader_done;

void gof_trace_on_block(gof_socket_t fd, int events) {
  (void)events;
  if (fd != sv[0]) return;
  pthread_mutex_lock(&mu);
  ++parked;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
}

static int worker_index(void) {
  char name[16] = {0};
  int index = -1;
  assert(pthread_getname_np(pthread_self(), name, sizeof(name)) == 0);
  return sscanf(name, "gof-w%d", &index) == 1 ? index : -1;
}

static void probe(void *arg) {
  (void)arg;
  int w = worker_index();
  assert(w >= 0 && w < WORKERS);
  if (w == TARGET) gof_set_role("reader");
  pthread_mutex_lock(&mu);
  last_probe = w;
  ++probed;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  if (w != TARGET) return;
  for (int i = 0; i < READS; ++i) {
    char byte;
    assert(gof_read(sv[0], &byte, 1) == 1 && byte == (char)i);
  }
  pthread_mutex_lock(&mu);
  reader_done = 1;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
}

int main(void) {
  test_net_init();
  assert(gof_set_nworkers(WORKERS) == 0);
  assert(gof_set_npollers(POLLERS) == 0);
  assert(gof_start_background(0) == 0);
  assert(gof_get_npollers() == POLLERS);
  gof_sched_stats_set_enabled(1);
  assert(test_socketpair(SOCK_STREAM, sv) == 0);

  int found = 0, probes = 0;
  while (!found && probes < MAX_PROBES) {
    assert(gof_spawn(probe, NULL, 0));
    ++probes;
    pthread_mutex_lock(&mu);
    while (probed < probes) pthread_cond_wait(&cv, &mu);
    found = last_probe == TARGET;
    pthread_mutex_unlock(&mu);
  }
  assert(found);
  /* The window starts with the reader on worker 3 and not yet parked. */
  for (int i = 0; i < READS; ++i) {
    pthread_mutex_lock(&mu);
    while (parked <= i) pthread_cond_wait(&cv, &mu);
    if (i == 0) gof_sched_stats_reset();
    pthread_mutex_unlock(&mu);
    char byte = (char)i;
    assert(test_raw_write(sv[1], &byte, 1) == 1);
  }
  pthread_mutex_lock(&mu);
  while (!reader_done) pthread_cond_wait(&cv, &mu);
  pthread_mutex_unlock(&mu);

  gof_wake_stats w;
  gof_sched_wake_stats(&w);
  gof_role_stats roles[GOF_STATS_MAX_ROLES];
  size_t n = gof_sched_role_stats(roles, GOF_STATS_MAX_ROLES);
  const gof_role_stats *rd = NULL;
  for (size_t i = 0; i < n; ++i)
    if (!strcmp(roles[i].role, "reader")) rd = &roles[i];
  assert(rd);
  printf("poller route: %d probe(s) to reach worker %d; reader runs %llu, on worker %d %llu, "
         "migrations %llu; poller enqueues %llu\n",
         probes, TARGET, (unsigned long long)rd->runs, TARGET,
         (unsigned long long)rd->on_worker[TARGET], (unsigned long long)rd->migrations,
         (unsigned long long)w.enq_poller);
  /* Every readiness reached the reader through a poller (or worker 3's own
   * set), and every run of the reader (one per readiness) started on worker 3. */
  const char *poll_mode = getenv("GOF_POLL");
  if (poll_mode && !strcmp(poll_mode, "worker"))
    assert(w.enq_poller == 0 && w.poll_returns == 0 && w.owned_events >= READS);
  else
    assert(w.enq_poller == READS);
  assert(rd->runs == READS);
  assert(rd->on_worker[TARGET] == READS);
  assert(rd->migrations == 0);

  test_close(sv[0]);
  test_close(sv[1]);
  gof_request_stop();
  assert(gof_join_background() == 0);
  return 0;
}
