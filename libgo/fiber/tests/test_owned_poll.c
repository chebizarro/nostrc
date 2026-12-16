/* Worker-owned netpoll, GOF_POLL=worker (wave 41 design
 * docs/designs/libgo-scheduler-worker-pollers-2026-12-15.md, stage 2, rules
 * R4-R7; nostrc-u19cz.18). Each scenario sets GOF_POLL=worker unless the
 * environment already chose a mode (GOF_POLL=thread runs the same checks
 * against the poller threads, which the idle scenario then fails).
 *
 *   idle     2 workers; 1,000 readinesses 1 ms apart (the design's P6 shape:
 *            a busy-spaced plain-thread writer) reach a parked reader with no
 *            poller signal and <= 1.2 process context switches each (two
 *            with a poller thread: its wake, then the worker's). The writer
 *            is a child process (forked before any libgo thread exists), so
 *            its preemptions, which follow host load, are not counted.
 *   starve   <W> workers each running a yielding fiber plus one I/O reader
 *            (wave 26's starvation case, which failed an idle-only owned
 *            poll): all 200 readinesses harvested while the yielders run; busy
 *            harvests stay within 10k/s per busy worker (T_poll = 100 us).
 *   indep    2 workers; a reader parked on one gets 20 readinesses before
 *            releasing the non-yielding spinner on the other.
 *   stale    a reader's timed wait expires on worker A (A is busy, so idle
 *            worker B serves the deadline and the reader moves to B); it then
 *            waits on B while its one-shot is still armed on A. One byte:
 *            one run on B, no double enqueue (A's stale event is ignored).
 *   reuse    a reader times out on a descriptor (a one-shot stays armed),
 *            the descriptor is closed and the number reused, with and
 *            without gof_io_reset_fd: the new wait sees no stale readiness.
 *   stop     4 workers each idle in its own set, 4 readers parked untimed:
 *            gof_request_stop cancels the readers and joins every worker. */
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
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#else
#include <dirent.h>
#endif

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static gof_socket_t watch_fd = GOF_INVALID_SOCKET; /* parks counted on it (mu) */
static int parked;
static int finished;
static _Atomic unsigned set_idlers; /* bit per worker that idled in its own set */

static uint64_t now_ns(void) {
  struct timespec ts;
  assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void sleep_ms(unsigned ms) {
  struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
  nanosleep(&ts, NULL);
}
static int poll_worker(void) {
  const char *mode = getenv("GOF_POLL");
  return mode && !strcmp(mode, "worker");
}
/* The worker running the caller now. noinline: glibc declares pthread_self()
 * const, so an inlined copy could reuse the thread from before a park the
 * fiber resumed from on another worker. */
__attribute__((noinline)) static int worker_index(void) {
  char name[16] = {0};
  int index = -1;
  assert(pthread_getname_np(pthread_self(), name, sizeof(name)) == 0);
  return sscanf(name, "gof-w%d", &index) == 1 ? index : -1;
}

void gof_trace_on_block(gof_socket_t fd, int events) {
  (void)events;
  pthread_mutex_lock(&mu);
  if (fd == watch_fd) {
    ++parked;
    pthread_cond_broadcast(&cv); /* only then: a waiter here is a switch too */
  }
  pthread_mutex_unlock(&mu);
}
/* libgo's weak seam: a worker is about to block in its own set. */
void gof_sched_idle_seam(int worker, int timed) {
  (void)timed;
  atomic_fetch_or(&set_idlers, 1u << worker);
}
static void watch(gof_socket_t fd) {
  pthread_mutex_lock(&mu);
  watch_fd = fd;
  parked = 0;
  pthread_mutex_unlock(&mu);
}
static void await_parked(int n) {
  pthread_mutex_lock(&mu);
  while (parked < n) pthread_cond_wait(&cv, &mu);
  pthread_mutex_unlock(&mu);
}
static int parks(void) {
  pthread_mutex_lock(&mu);
  int n = parked;
  pthread_mutex_unlock(&mu);
  return n;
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
static void start(int workers) {
  assert(gof_set_nworkers(workers) == 0);
  assert(gof_start_background(0) == 0);
  gof_sched_stats_set_enabled(1);
}
static void stop(void) {
  gof_request_stop();
  assert(gof_join_background() == 0);
}
static gof_wake_stats wake_stats(void) {
  gof_wake_stats w;
  gof_sched_wake_stats(&w);
  return w;
}
static const gof_role_stats *role(gof_role_stats *roles, size_t n, const char *name) {
  for (size_t i = 0; i < n; ++i)
    if (!strcmp(roles[i].role, name)) return &roles[i];
  return NULL;
}
/* Process context switches (the design's P6 counter). */
static long context_switches(void) {
#if defined(__APPLE__)
  task_events_info_data_t e;
  mach_msg_type_number_t c = TASK_EVENTS_INFO_COUNT;
  assert(task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&e, &c) == KERN_SUCCESS);
  return e.csw;
#else
  long total = 0;
  DIR *d = opendir("/proc/self/task");
  assert(d);
  struct dirent *de;
  char path[300], line[256];
  while ((de = readdir(d))) {
    if (de->d_name[0] == '.') continue;
    snprintf(path, sizeof path, "/proc/self/task/%s/status", de->d_name);
    FILE *f = fopen(path, "r");
    if (!f) continue;
    while (fgets(line, sizeof line, f)) {
      long v;
      if (sscanf(line, "voluntary_ctxt_switches: %ld", &v) == 1 ||
          sscanf(line, "nonvoluntary_ctxt_switches: %ld", &v) == 1)
        total += v;
    }
    fclose(f);
  }
  closedir(d);
  return total;
#endif
}

/* ── idle ───────────────────────────────────────────────────────────────── */
#define IDLE_EVENTS 1000
static gof_socket_t idle_sv[2];
static int go_pipe[2];
static pid_t writer_pid;
static void idle_reader(void *arg) {
  (void)arg;
  gof_set_role("reader");
  for (int i = 0; i < IDLE_EVENTS; ++i) {
    char byte;
    assert(gof_read(idle_sv[0], &byte, 1) == 1);
  }
  done();
}
/* Called before any libgo thread exists: the child only blocks for the go
 * byte, then sends busy-spaced and exits. */
static void fork_idle_writer(void) {
  assert(test_socketpair(SOCK_DGRAM, idle_sv) == 0 && pipe(go_pipe) == 0);
  writer_pid = fork();
  assert(writer_pid >= 0);
  if (writer_pid > 0) return;
  char go;
  if (read(go_pipe[0], &go, 1) != 1) _exit(1);
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  uint64_t t0 = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
  for (int i = 0; i < IDLE_EVENTS; ++i) {
    uint64_t at = t0 + (uint64_t)i * 1000000ull, t;
    do {
      clock_gettime(CLOCK_MONOTONIC, &ts);
      t = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    } while (t < at);
    char byte = 1;
    if (send(idle_sv[1], &byte, 1, 0) != 1) _exit(1);
  }
  _exit(0);
}
static int scenario_idle(void) {
  start(2);
  watch(idle_sv[0]);
  assert(gof_spawn(idle_reader, NULL, 0));
  await_parked(1);
  watch(GOF_INVALID_SOCKET); /* parks no longer wake this thread */
  sleep_ms(50);
  gof_sched_stats_reset();
  /* This thread blocks once until the reader is done; the window's other
   * switches are the readiness path's. */
  long c0 = context_switches();
  char go = 1;
  assert(write(go_pipe[1], &go, 1) == 1);
  await_finished(1);
  long c1 = context_switches();
  int status = 0;
  assert(waitpid(writer_pid, &status, 0) == writer_pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  gof_wake_stats w = wake_stats();
  /* A reader that falls behind (a sanitizer pause) takes several datagrams
   * per readiness: count switches per readiness the workers delivered. */
  uint64_t readiness = w.sig_poller ? w.enq_poller : w.owned_events;
  double csw = readiness ? (double)(c1 - c0) / (double)readiness : 0;
  printf("idle: %d datagrams, %llu readinesses: csw/readiness %.3f; sig_poller %llu, enq_poller %llu, "
         "poll_returns %llu, owned_events %llu, idle_io %llu, enq_local %llu\n",
         IDLE_EVENTS, (unsigned long long)readiness, csw, (unsigned long long)w.sig_poller,
         (unsigned long long)w.enq_poller, (unsigned long long)w.poll_returns,
         (unsigned long long)w.owned_events, (unsigned long long)w.idle_io, (unsigned long long)w.enq_local);
  assert(w.sig_poller == 0 && w.enq_poller == 0 && w.poll_returns == 0);
  /* Every readiness ran the reader where it waited, from its worker's set. */
  assert(w.owned_events >= IDLE_EVENTS / 2 && w.enq_local == w.owned_events);
  assert(csw <= 1.2);
  stop();
  return 0;
}

/* ── starve ─────────────────────────────────────────────────────────────── */
#define STARVE_READS 200
#define MAX_WORKERS 4
static int nworkers;
static gof_socket_t hold_sv[MAX_WORKERS][2], io_sv[2];
static int claimed[MAX_WORKERS]; /* mu */
static int claims, probed, yielding; /* mu */
static _Atomic int yielding_stop;
static _Atomic uint64_t sent_at;
static uint64_t io_lat[STARVE_READS];
static void yielder_probe(void *arg) {
  (void)arg;
  int w = worker_index();
  assert(w >= 0 && w < nworkers);
  pthread_mutex_lock(&mu);
  int mine = !claimed[w];
  if (mine) { claimed[w] = 1; ++claims; }
  ++probed;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  if (!mine) return;
  /* Park until every worker has its fiber; readiness returns us here. */
  char byte;
  assert(gof_read(hold_sv[w][0], &byte, 1) == 1);
  assert(worker_index() == w);
  gof_set_role("yielder");
  pthread_mutex_lock(&mu);
  ++yielding;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  while (!atomic_load(&yielding_stop)) gof_yield();
  done();
}
static void io_reader(void *arg) {
  (void)arg;
  gof_set_role("reader");
  for (int i = 0; i < STARVE_READS; ++i) {
    char byte;
    assert(gof_read(io_sv[0], &byte, 1) == 1 && byte == (char)i);
    io_lat[i] = now_ns() - atomic_load(&sent_at);
  }
  done();
}
static int scenario_starve(int workers) {
  assert(workers >= 1 && workers <= MAX_WORKERS);
  nworkers = workers;
  start(workers);
  for (int w = 0; w < workers; ++w) assert(test_socketpair(SOCK_STREAM, hold_sv[w]) == 0);
  /* One yielding fiber per worker: probes park on the worker they landed on
   * while the others are still idle (so notifications spread them). */
  int probes = 0;
  while (claims < workers) {
    assert(++probes <= 5000);
    assert(gof_spawn(yielder_probe, NULL, 0));
    pthread_mutex_lock(&mu);
    while (probed < probes) pthread_cond_wait(&cv, &mu);
    pthread_mutex_unlock(&mu);
  }
  for (int w = 0; w < workers; ++w) {
    char byte = 0;
    assert(test_raw_write(hold_sv[w][1], &byte, 1) == 1);
  }
  pthread_mutex_lock(&mu);
  while (yielding < workers) pthread_cond_wait(&cv, &mu);
  pthread_mutex_unlock(&mu);
  assert(test_socketpair(SOCK_STREAM, io_sv) == 0);
  watch(io_sv[0]);
  assert(gof_spawn(io_reader, NULL, 0));
  await_parked(1);
  gof_sched_stats_reset();
  uint64_t t0 = now_ns();
  for (int i = 0; i < STARVE_READS; ++i) {
    await_parked(i + 1);
    atomic_store(&sent_at, now_ns());
    char byte = (char)i;
    assert(test_raw_write(io_sv[1], &byte, 1) == 1);
  }
  await_finished(1);
  double secs = (double)(now_ns() - t0) / 1e9;
  gof_wake_stats w = wake_stats();
  atomic_store(&yielding_stop, 1);
  await_finished(1 + workers);
  uint64_t max = 0;
  for (int i = 0; i < STARVE_READS; ++i) if (io_lat[i] > max) max = io_lat[i];
  double empty_rate = (double)w.harvest_empty / secs / workers;
  printf("starve: W=%d (%d probes): %d readinesses, max latency %.1f us; harvests %llu (%llu empty, "
         "%.0f/s per busy worker), owned_events %llu, sig_poller %llu\n",
         workers, probes, STARVE_READS, max / 1e3, (unsigned long long)w.harvests,
         (unsigned long long)w.harvest_empty, empty_rate, (unsigned long long)w.owned_events,
         (unsigned long long)w.sig_poller);
  if (poll_worker()) {
    /* Each byte was sent only after its reader committed the park. With a
     * runnable yielder on every worker, only busy harvests can deliver it. */
    assert(w.sig_poller == 0 && w.idle_io == 0);
    assert(w.owned_events == STARVE_READS);
    assert(w.harvests - w.harvest_empty == STARVE_READS);
    assert(empty_rate <= 10000.0 * 1.01); /* T_poll = 100 us, per worker */
  }
  stop();
  return 0;
}

/* ── indep ──────────────────────────────────────────────────────────────── */
#define INDEP_READS 20
static int reader_worker = -1;  /* mu */
static int spinner_worker = -1; /* mu */
static _Atomic int spin_release;
static int spinning; /* mu */
static uint64_t indep_lat[INDEP_READS];
static void indep_reader(void *arg) {
  (void)arg;
  pthread_mutex_lock(&mu);
  reader_worker = worker_index();
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  for (int i = 0; i < INDEP_READS; ++i) {
    char byte;
    assert(gof_read(io_sv[0], &byte, 1) == 1 && byte == (char)i);
    indep_lat[i] = now_ns() - atomic_load(&sent_at);
  }
  done();
}
static void spin_probe(void *arg) {
  (void)arg;
  int w = worker_index();
  pthread_mutex_lock(&mu);
  int mine = w != reader_worker && spinner_worker < 0;
  if (mine) spinner_worker = w;
  ++probed;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  if (!mine) return;
  /* No scheduler yield until the other worker has delivered every read.
   * CTest is the watchdog if those reads depend on this worker. */
  pthread_mutex_lock(&mu);
  spinning = 1;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  while (!atomic_load(&spin_release)) { }
  done();
}
static int scenario_indep(void) {
  start(2);
  assert(test_socketpair(SOCK_STREAM, io_sv) == 0);
  watch(io_sv[0]);
  assert(gof_spawn(indep_reader, NULL, 0));
  await_parked(1);
  int probes = 0;
  for (;;) {
    pthread_mutex_lock(&mu);
    int found = spinner_worker >= 0;
    pthread_mutex_unlock(&mu);
    if (found) break;
    assert(++probes <= 5000);
    assert(gof_spawn(spin_probe, NULL, 0));
    pthread_mutex_lock(&mu);
    while (probed < probes) pthread_cond_wait(&cv, &mu);
    pthread_mutex_unlock(&mu);
  }
  pthread_mutex_lock(&mu);
  while (!spinning) pthread_cond_wait(&cv, &mu);
  pthread_mutex_unlock(&mu);
  gof_sched_stats_reset();
  for (int i = 0; i < INDEP_READS; ++i) {
    await_parked(i + 1);
    atomic_store(&sent_at, now_ns());
    char byte = (char)i;
    assert(test_raw_write(io_sv[1], &byte, 1) == 1);
  }
  await_finished(1);
  gof_wake_stats w = wake_stats();
  atomic_store(&spin_release, 1);
  await_finished(2);
  uint64_t max = 0;
  for (int i = 0; i < INDEP_READS; ++i) if (indep_lat[i] > max) max = indep_lat[i];
  printf("indep: reader on worker %d, spinner on worker %d (%d probes): %d readinesses during the spin, "
         "max latency %.1f us\n", reader_worker, spinner_worker, probes, INDEP_READS, max / 1e3);
  if (poll_worker()) assert(w.owned_events == INDEP_READS && w.sig_poller == 0);
  stop();
  return 0;
}

/* ── stale ──────────────────────────────────────────────────────────────── */
static gof_socket_t stale_sv[2];
static int stale_from = -1, stale_to = -1; /* mu */
static int stale_spinners, stale_base;     /* mu: spinners spawned, parks before the untimed wait */
static int spun;                           /* spinners that ended (mu) */
static void spinner(void *arg) {
  uint64_t until = now_ns() + (uint64_t)(uintptr_t)arg * 1000000ull;
  while (now_ns() < until) { }
  pthread_mutex_lock(&mu);
  ++spun;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
}
static void stale_reader(void *arg) {
  (void)arg;
  int from = -1, to = -1, attempts = 0;
  while (from == to && attempts < 20) {
    ++attempts;
    from = worker_index();
    /* Our worker turns busy for 30 ms; the other one serves our deadline. */
    assert(gof_spawn(spinner, (void *)(uintptr_t)30, 0));
    char byte;
    assert(gof_recvfrom(stale_sv[0], &byte, 1, 0, NULL, NULL, 2) == -1 && test_errno() == ETIMEDOUT);
    to = worker_index();
    if (from == to) {
      gof_wake_stats w = wake_stats();
      printf("stale: attempt %d: the deadline was served on its own worker %d (sleepers_add %llu, skipped %llu, "
             "sig_sleepers %llu, enq_timer %llu, timed_timeout %llu)\n", attempts, from,
             (unsigned long long)w.sleepers_add, (unsigned long long)w.sleepers_redundant,
             (unsigned long long)w.sig_sleepers, (unsigned long long)w.enq_timer,
             (unsigned long long)w.timed_timeout);
    }
  }
  assert(from != to);
  pthread_mutex_lock(&mu);
  stale_from = from;
  stale_to = to;
  stale_spinners = attempts;
  stale_base = parked;
  pthread_mutex_unlock(&mu);
  gof_set_role("reader");
  char byte;
  assert(gof_read(stale_sv[0], &byte, 1) == 1 && byte == 7);
  done();
}
static int scenario_stale(void) {
  start(2);
  assert(test_socketpair(SOCK_STREAM, stale_sv) == 0);
  watch(stale_sv[0]);
  assert(gof_spawn(stale_reader, NULL, 0));
  /* The untimed park on the second worker has committed, and every spinner
   * ended, so both workers idle in their sets. */
  pthread_mutex_lock(&mu);
  while (stale_to < 0 || parked <= stale_base || spun < stale_spinners) pthread_cond_wait(&cv, &mu);
  int before = parked;
  pthread_mutex_unlock(&mu);
  sleep_ms(50);
  assert(parks() == before);
  gof_sched_stats_reset();
  char byte = 7;
  assert(test_raw_write(stale_sv[1], &byte, 1) == 1);
  await_finished(1);
  sleep_ms(20); /* the stale one-shot's worker has handled it too */
  gof_wake_stats w = wake_stats();
  gof_role_stats roles[GOF_STATS_MAX_ROLES];
  size_t n = gof_sched_role_stats(roles, GOF_STATS_MAX_ROLES);
  const gof_role_stats *rd = role(roles, n, "reader");
  assert(rd);
  printf("stale: timed out on worker %d, waited on %d: reader runs %llu (on %d: %llu); owned_events %llu, "
         "idle_io %llu, enq_local %llu, requeue_woken %llu\n",
         stale_from, stale_to, (unsigned long long)rd->runs, stale_to,
         (unsigned long long)rd->on_worker[stale_to], (unsigned long long)w.owned_events,
         (unsigned long long)w.idle_io, (unsigned long long)w.enq_local,
         (unsigned long long)w.requeue_woken);
  assert(rd->runs == 1 && rd->on_worker[stale_to] == 1);
  if (poll_worker()) {
    /* The owner's event ran the reader; the stale one (if it fired) did not. */
    assert(w.owned_events >= 1 && w.owned_events <= 2 && w.enq_local == 1);
  }
  stop();
  return 0;
}

/* ── reuse ──────────────────────────────────────────────────────────────── */
static gof_socket_t reuse_sv[2];
static _Atomic int reuse_read; /* the byte the second reader got, -1 none */
static void timeout_reader(void *arg) {
  (void)arg;
  char byte;
  assert(gof_recvfrom(reuse_sv[0], &byte, 1, 0, NULL, NULL, 5) == -1 && test_errno() == ETIMEDOUT);
  done();
}
static void reuse_reader(void *arg) {
  (void)arg;
  char byte;
  assert(gof_read(reuse_sv[0], &byte, 1) == 1);
  atomic_store(&reuse_read, byte);
  done();
}
static int scenario_reuse(void) {
  start(1);
  int target = finished;
  for (int round = 0; round < 2; ++round) {
    assert(test_socketpair(SOCK_STREAM, reuse_sv) == 0);
    gof_socket_t number = reuse_sv[0];
    /* A timed-out wait leaves its one-shot armed in the worker's set. */
    assert(gof_spawn(timeout_reader, NULL, 0));
    await_finished(++target);
    /* Close; give the number to a fresh connected socket. */
    assert(test_close(reuse_sv[0]) == 0 && test_close(reuse_sv[1]) == 0);
    gof_socket_t fresh[2];
    assert(test_socketpair(SOCK_STREAM, fresh) == 0);
    if (fresh[0] != number) {
      assert(dup2(fresh[0], number) == number);
      assert(test_close(fresh[0]) == 0);
    }
    reuse_sv[0] = number;
    reuse_sv[1] = fresh[1];
    if (round == 1) assert(gof_io_reset_fd(number) == 0); /* the owner's contract */
    atomic_store(&reuse_read, -1);
    watch(number);
    assert(gof_spawn(reuse_reader, NULL, 0));
    await_parked(1);
    sleep_ms(30); /* a stale readiness would end the wait (and park again) */
    assert(atomic_load(&reuse_read) == -1 && parks() == 1);
    char byte = (char)(round + 1);
    assert(test_raw_write(reuse_sv[1], &byte, 1) == 1);
    await_finished(++target);
    assert(atomic_load(&reuse_read) == round + 1 && parks() == 1);
    printf("reuse: round %d (%s): descriptor %d reused, one park, no stale readiness\n", round,
           round ? "reset" : "no reset", (int)number);
    assert(test_close(reuse_sv[0]) == 0 && test_close(reuse_sv[1]) == 0);
  }
  stop();
  return 0;
}

/* ── stop ───────────────────────────────────────────────────────────────── */
#define STOP_READERS 4
static gof_socket_t stop_sv[STOP_READERS][2];
static _Atomic int cancelled;
static void stop_reader(void *arg) {
  char byte;
  if (gof_read(stop_sv[(uintptr_t)arg][0], &byte, 1) == -1 && test_errno() == ECANCELED)
    atomic_fetch_add(&cancelled, 1);
}
static int scenario_stop(void) {
  start(4);
  watch(GOF_INVALID_SOCKET);
  for (uintptr_t i = 0; i < STOP_READERS; ++i) {
    assert(test_socketpair(SOCK_STREAM, stop_sv[i]) == 0);
    assert(gof_spawn(stop_reader, (void *)i, 0));
  }
  sleep_ms(100);
  if (poll_worker()) assert(atomic_load(&set_idlers) == 0xFu);
  stop();
  printf("stop: %d readers cancelled, every worker joined (idled in its set: 0x%x)\n",
         atomic_load(&cancelled), atomic_load(&set_idlers));
  assert(atomic_load(&cancelled) == STOP_READERS);
  return 0;
}

int main(int argc, char **argv) {
  const char *scenario = argc > 1 ? argv[1] : "idle";
  setvbuf(stdout, NULL, _IOLBF, 0); /* keep the report when an assertion aborts */
  test_net_init();
  alarm(50); /* a lost wake blocks for good: fail before the ctest timeout */
  assert(setenv("GOF_POLL", "worker", 0) == 0);
  if (!strcmp(scenario, "idle")) {
    fork_idle_writer();
    return scenario_idle();
  }
  if (!strcmp(scenario, "starve")) return scenario_starve(argc > 2 ? atoi(argv[2]) : 2);
  if (!strcmp(scenario, "indep")) return scenario_indep();
  if (!strcmp(scenario, "stale")) return scenario_stale();
  if (!strcmp(scenario, "reuse")) return scenario_reuse();
  if (!strcmp(scenario, "stop")) return scenario_stop();
  fprintf(stderr, "unknown scenario %s\n", scenario);
  return 2;
}
