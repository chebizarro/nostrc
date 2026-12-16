/* Darwin per-worker kqueue idle wait (GOF_IDLE_WAIT=kqueue, nostrc-u19cz.21;
 * wave 41 design stage 1, rules R1-R3). Each scenario sets GOF_IDLE_WAIT
 * itself; on Darwin it also checks that the workers really idled in their
 * kqueues (the idle seam ran). Elsewhere the variable is ignored: skip,
 * deadline and stop hold for Linux's monotonic condvars too; earlier and
 * seam are Darwin-only and exit 77 (skipped).
 *
 *   skip     2 workers; 1,000 timed parks whose deadlines are later than
 *            every idle worker's skip the sleeper signal (base Darwin
 *            signalled, and woke a worker for nothing, on every park).
 *   deadline the other worker idles untimed while a 2 ms sleeper is added
 *            and its own worker spins: verify cross-worker service during
 *            the spin and actual idle timer expirations. Wall-clock
 *            lateness is diagnostic, not a scheduler invariant.
 *   earlier  3 workers; a deadline earlier than two idle workers' (both
 *            untimed, then both in timed waits) notifies both (R3, wave 30
 *            O6), not one.
 *   stop     4 workers in their kqueues; the last fiber's exit returns
 *            gof_run (foreground).
 *   stop-bg  the same for gof_request_stop with no fibers (background).
 *   seam     a readiness pushed and notified after the worker's final idle
 *            check, before it blocks, still wakes it (the wake latches).
 *
 * GOF_POLL=worker (stage 2, nostrc-u19cz.18) runs every scenario with the
 * workers idling in their own sets on Linux too (epoll + eventfd), so
 * earlier and seam run there as well. In that mode a readiness needs no
 * notification (the worker's own set reports it), so seam's mid-window wake
 * is an untargeted spawn from a plain thread instead, whose fiber then
 * writes the byte the reader waits for. */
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
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SKIPPED 77

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static gof_socket_t watch_fd = GOF_INVALID_SOCKET; /* parks counted on it (mu) */
static int parked;
static int finished;
static _Atomic unsigned seam_workers; /* bit per worker that idled in its kqueue */
static _Atomic int seam_armed;

static int poll_worker(void) {
  const char *mode = getenv("GOF_POLL");
  return mode && !strcmp(mode, "worker");
}
/* Workers idle in their own sets: Darwin always (the scenarios set
 * GOF_IDLE_WAIT=kqueue), Linux with GOF_POLL=worker. */
static int owned_sets(void) {
#if defined(__APPLE__)
  return 1;
#else
  return poll_worker();
#endif
}

static uint64_t now_ns(void) {
  struct timespec ts;
  assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void spin_ms(unsigned ms) { /* busy, never yields */
  uint64_t until = now_ns() + (uint64_t)ms * 1000000ull;
  while (now_ns() < until) { }
}
static void settle(void) { /* let every worker reach its idle wait */
  struct timespec ts = {0, 50 * 1000000L};
  nanosleep(&ts, NULL);
}

void gof_trace_on_block(gof_socket_t fd, int events) {
  (void)events;
  pthread_mutex_lock(&mu);
  if (fd == watch_fd) ++parked;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
}
static void await_parked(int n) {
  pthread_mutex_lock(&mu);
  while (parked < n) pthread_cond_wait(&cv, &mu);
  pthread_mutex_unlock(&mu);
}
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
static uint64_t sig_sleepers(void) {
  gof_wake_stats w;
  gof_sched_wake_stats(&w);
  return w.sig_sleepers;
}

/* The seam: on a worker, after it dropped the scheduler lock for a kqueue
 * idle wait and before kevent(). Armed once by the seam scenario. */
static gof_socket_t seam_sv[2];
static void seam_writer(void *arg) {
  (void)arg;
  char byte = 2;
  assert(test_raw_write(seam_sv[1], &byte, 1) == 1);
}
static void *seam_spawner(void *arg) { /* off the worker: an untargeted wake */
  (void)arg;
  gof_wake_stats w;
  gof_sched_wake_stats(&w);
  uint64_t before = w.sig_inject;
  assert(gof_spawn(seam_writer, NULL, 0));
  gof_sched_wake_stats(&w);
  assert(w.sig_inject == before + 1); /* the idle worker was notified */
  return NULL;
}
void gof_sched_idle_seam(int worker, int timed) {
  (void)timed;
  atomic_fetch_or(&seam_workers, 1u << worker);
  if (!atomic_exchange(&seam_armed, 0)) return;
  if (poll_worker()) {
    /* The worker's own set would report the byte without any notification;
     * notify it through the wake source instead, and let the woken fiber
     * write the byte. A lost wake leaves the worker blocked for good. */
    pthread_t t;
    assert(pthread_create(&t, NULL, seam_spawner, NULL) == 0);
    assert(pthread_join(t, NULL) == 0);
    return;
  }
  /* Make this worker's fiber ready and wait until the poller has queued it
   * and notified this worker, all before the worker blocks. */
  gof_wake_stats w;
  gof_sched_wake_stats(&w);
  uint64_t before = w.sig_poller;
  char byte = 2;
  assert(test_raw_write(seam_sv[1], &byte, 1) == 1);
  uint64_t give_up = now_ns() + 5000000000ull;
  do {
    gof_sched_wake_stats(&w);
    assert(now_ns() < give_up);
  } while (w.sig_poller == before);
}
static void expect_kqueue_idle(unsigned workers_mask) {
  if (owned_sets()) assert((atomic_load(&seam_workers) & workers_mask) == workers_mask);
}

static void start(int workers) {
  assert(gof_set_nworkers(workers) == 0);
  assert(gof_start_background(0) == 0);
  gof_sched_stats_set_enabled(1);
}
static void stop(void) {
  gof_request_stop();
  assert(gof_join_background() == 0);
}

/* ── skip ───────────────────────────────────────────────────────────────── */
#define PARKS 1000
static gof_socket_t anchor_sv[2], rd_sv[2];
static void anchor(void *arg) { /* holds the earliest deadline: 30 s */
  (void)arg;
  char byte;
  assert(gof_recvfrom(anchor_sv[0], &byte, 1, 0, NULL, NULL, 30000) == 1);
  done();
}
static void timed_reader(void *arg) { /* each park's deadline: 60 s */
  (void)arg;
  for (int i = 0; i < PARKS; ++i) {
    char byte;
    assert(gof_recvfrom(rd_sv[0], &byte, 1, 0, NULL, NULL, 60000) == 1 && byte == (char)i);
  }
  done();
}
static int scenario_skip(void) {
  start(2);
  assert(test_socketpair(SOCK_STREAM, anchor_sv) == 0 && test_socketpair(SOCK_STREAM, rd_sv) == 0);
  watch_fd = anchor_sv[0];
  assert(gof_spawn(anchor, NULL, 0));
  await_parked(1);
  pthread_mutex_lock(&mu);
  watch_fd = rd_sv[0];
  parked = 0;
  pthread_mutex_unlock(&mu);
  assert(gof_spawn(timed_reader, NULL, 0));
  await_parked(1);
  settle();
  gof_sched_stats_reset();
  for (int i = 0; i < PARKS; ++i) {
    await_parked(i + 1);
    char byte = (char)i;
    assert(test_raw_write(rd_sv[1], &byte, 1) == 1);
  }
  await_finished(1);
  gof_wake_stats w;
  gof_sched_wake_stats(&w);
  printf("skip: %d timed parks: sleepers_add %llu, skipped %llu, sig_sleepers %llu, wasted_wakes %llu\n",
         PARKS, (unsigned long long)w.sleepers_add, (unsigned long long)w.sleepers_redundant,
         (unsigned long long)w.sig_sleepers, (unsigned long long)w.wasted_wakes);
  assert(w.sleepers_add >= PARKS - 1);
  assert(w.sig_sleepers <= 10 && w.wasted_wakes <= 10);
  char byte = 0;
  assert(test_raw_write(anchor_sv[1], &byte, 1) == 1);
  await_finished(2);
  expect_kqueue_idle(0x3);
  stop();
  return 0;
}

/* ── deadline ───────────────────────────────────────────────────────────── */
#define SAMPLES 60
static uint64_t late_ns[SAMPLES];
static int spun; /* spinners that ended (mu) */
static _Atomic int deadline_spinning[SAMPLES];
static int cross_worker; /* written by sleeper, observed after done() */

/* A fiber can resume on another pthread after a park. */
__attribute__((noinline)) static int worker_index(void) {
  char name[16] = {0};
  int index = -1;
  assert(pthread_getname_np(pthread_self(), name, sizeof(name)) == 0);
  assert(sscanf(name, "gof-w%d", &index) == 1);
  return index;
}

static void deadline_spinner(void *arg) {
  _Atomic int *spinning = arg;
  atomic_store(spinning, 1);
  spin_ms(30);
  atomic_store(spinning, 0);
}
static void spinner(void *arg) {
  spin_ms((unsigned)(uintptr_t)arg);
  pthread_mutex_lock(&mu);
  ++spun;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
}
static void sleeper(void *arg) {
  (void)arg;
  for (int i = 0; i < SAMPLES; ++i) {
    int owner = worker_index();
    assert(gof_spawn(deadline_spinner, &deadline_spinning[i], 0));
    uint64_t due = now_ns() + 2000000ull;
    gof_sleep_ms(2);
    uint64_t woke = now_ns();
    assert(woke >= due);
    late_ns[i] = woke - due;
    if (worker_index() != owner && atomic_load(&deadline_spinning[i])) ++cross_worker;
    gof_sleep_ms(40); /* the spinner ends; both workers idle again */
  }
  done();
}
static int cmp_u64(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return x < y ? -1 : x > y;
}
static int scenario_deadline(void) {
  start(2);
  settle();
  assert(gof_spawn(sleeper, NULL, 0));
  await_finished(1);
  qsort(late_ns, SAMPLES, sizeof(*late_ns), cmp_u64);
  uint64_t p50 = late_ns[SAMPLES / 2], p90 = late_ns[SAMPLES * 9 / 10], max = late_ns[SAMPLES - 1];
  gof_wake_stats w;
  gof_sched_wake_stats(&w);
  printf("deadline: %d sleeps, %d resumed on the other worker during the spin; "
         "late p50 %.1f us, p90 %.1f us, max %.1f us\n",
         SAMPLES, cross_worker, p50 / 1e3, p90 / 1e3, max / 1e3);
  /* Host preemption can move the spin relative to the expiry. Demand an
   * observed overlap, not that the host schedules both threads in every
   * 2 ms sample. The separate earlier test checks notification fanout. */
  assert(cross_worker > 0 && w.timed_timeout > 0);
  expect_kqueue_idle(0x3);
  stop();
  return 0;
}

/* ── earlier ────────────────────────────────────────────────────────────── */
static uint64_t early_late_ns[2];
static uint64_t early_sig[2];
static gof_socket_t p2_sv[2];
static void early_sleep(int phase) {
  /* Our worker turns busy for 60 ms; the 5 ms deadline needs the others. */
  uint64_t before = sig_sleepers();
  assert(gof_spawn(spinner, (void *)(uintptr_t)60, 0));
  uint64_t due = now_ns() + 5000000ull;
  gof_sleep_ms(5);
  uint64_t woke = now_ns();
  early_sig[phase] = sig_sleepers() - before;
  early_late_ns[phase] = woke > due ? woke - due : 0;
}
static void early1(void *arg) { (void)arg; early_sleep(0); done(); }
static void early2(void *arg) {
  (void)arg;
  char byte;
  assert(gof_read(p2_sv[0], &byte, 1) == 1); /* parked untimed until phase 2 */
  early_sleep(1);
  done();
}
static int scenario_earlier(void) {
  if (!owned_sets()) {
    puts("earlier: idle waits in worker sets only (Darwin, or GOF_POLL=worker); skipped");
    return SKIPPED;
  }
  start(3);
  assert(test_socketpair(SOCK_STREAM, p2_sv) == 0 && test_socketpair(SOCK_STREAM, anchor_sv) == 0);
  watch_fd = p2_sv[0];
  assert(gof_spawn(early2, NULL, 0));
  await_parked(1);
  /* Phase 1: both other workers idle untimed (no sleeper exists). */
  settle();
  assert(gof_spawn(early1, NULL, 0));
  await_finished(1);
  pthread_mutex_lock(&mu); /* its spinner must not keep a worker busy */
  while (spun < 1) pthread_cond_wait(&cv, &mu);
  pthread_mutex_unlock(&mu);
  /* Phase 2: the anchor's 30 s deadline puts every idle worker in a timed
   * wait; a 5 ms deadline is earlier than both other workers'. */
  pthread_mutex_lock(&mu);
  watch_fd = anchor_sv[0];
  parked = 0;
  pthread_mutex_unlock(&mu);
  assert(gof_spawn(anchor, NULL, 0));
  await_parked(1);
  settle();
  char byte = 1;
  assert(test_raw_write(p2_sv[1], &byte, 1) == 1);
  await_finished(2);
  printf("earlier: untimed phase: %llu worker(s) notified, late %.1f us; timed phase: %llu notified, late %.1f us\n",
         (unsigned long long)early_sig[0], early_late_ns[0] / 1e3, (unsigned long long)early_sig[1],
         early_late_ns[1] / 1e3);
  assert(early_sig[0] == 2 && early_sig[1] == 2);
  /* Served while the sleeper's own worker was still spinning. */
  assert(early_late_ns[0] < 30000000ull && early_late_ns[1] < 30000000ull);
  assert(test_raw_write(anchor_sv[1], &byte, 1) == 1);
  await_finished(3);
  expect_kqueue_idle(0x7);
  stop();
  return 0;
}

/* ── stop / stop-bg ─────────────────────────────────────────────────────── */
static void last_fiber(void *arg) {
  (void)arg;
  gof_sleep_ms(50); /* every worker reaches its idle wait meanwhile */
  expect_kqueue_idle(0xF);
}
static int scenario_stop(int background) {
  assert(gof_set_nworkers(4) == 0);
  if (background) {
    assert(gof_start_background(0) == 0);
    settle();
    expect_kqueue_idle(0xF);
    stop();
  } else {
    gof_init(0);
    assert(gof_spawn(last_fiber, NULL, 0));
    gof_run();
  }
  printf("stop%s: every worker idled in its wait and returned\n", background ? "-bg" : "");
  return 0;
}

/* ── seam ───────────────────────────────────────────────────────────────── */
static void seam_reader(void *arg) {
  (void)arg;
  char byte;
  assert(gof_read(seam_sv[0], &byte, 1) == 1 && byte == 1);
  atomic_store(&seam_armed, 1); /* the next idle entry runs the seam */
  assert(gof_read(seam_sv[0], &byte, 1) == 1 && byte == 2);
  done();
}
static int scenario_seam(void) {
  if (!owned_sets()) {
    puts("seam: idle waits in worker sets only (Darwin, or GOF_POLL=worker); skipped");
    return SKIPPED;
  }
  start(1);
  assert(test_socketpair(SOCK_STREAM, seam_sv) == 0);
  watch_fd = seam_sv[0];
  assert(gof_spawn(seam_reader, NULL, 0));
  await_parked(1);
  char byte = 1;
  assert(test_raw_write(seam_sv[1], &byte, 1) == 1);
  /* The reader's second park idles the worker; the seam readies it before
   * the worker blocks. A lost notification leaves it blocked: time out. */
  struct timespec deadline;
  assert(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
  deadline.tv_sec += 10;
  pthread_mutex_lock(&mu);
  while (finished < 1) assert(pthread_cond_timedwait(&cv, &mu, &deadline) == 0);
  pthread_mutex_unlock(&mu);
  assert(!atomic_load(&seam_armed));
  puts("seam: a wake sent between the idle check and the blocking wait was not lost");
  stop();
  return 0;
}

int main(int argc, char **argv) {
  const char *scenario = argc > 1 ? argv[1] : "skip";
  test_net_init();
  /* A lost wake leaves a worker or this thread blocked for good: fail
   * (SIGALRM) well before the ctest timeout instead. */
  alarm(50);
  assert(setenv("GOF_IDLE_WAIT", "kqueue", 1) == 0);
  if (!strcmp(scenario, "skip")) return scenario_skip();
  if (!strcmp(scenario, "deadline")) return scenario_deadline();
  if (!strcmp(scenario, "earlier")) return scenario_earlier();
  if (!strcmp(scenario, "stop")) return scenario_stop(0);
  if (!strcmp(scenario, "stop-bg")) return scenario_stop(1);
  if (!strcmp(scenario, "seam")) return scenario_seam();
  fprintf(stderr, "unknown scenario %s\n", scenario);
  return 2;
}
