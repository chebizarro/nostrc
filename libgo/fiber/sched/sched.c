#define _XOPEN_SOURCE 700
#define _POSIX_C_SOURCE 200809L
#include "sched.h"
#include "../debug/debug.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdio.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>
#include "../io/netpoll.h"
#if GOF_TSAN
#include <sanitizer/tsan_interface.h>
#endif

/* Forward declaration for poller thread entry */
static void* poller_main(void* arg);

/* GOF_POLL=worker busy-harvest interval T_poll (design R5): bounds the extra
 * readiness latency of a busy worker's own fds. */
#define GOF_T_POLL_NS 100000ull

/* Debug logging */
#if defined(GOF_DEBUG)
#define LOGF(...) fprintf(stderr, __VA_ARGS__)
#else
#define LOGF(...) do{}while(0)
#endif

/* Private scheduler state (supports multiple scheduler threads + pollers) */
typedef struct gof_node { struct gof_node *next; gof_fiber *f; } gof_node;
typedef struct gof_sleep {
  uint64_t deadline_ns;
  gof_fiber *f;
} gof_sleep;

/* Binary min-heap for sleepers — O(log N) insert/pop, separate mutex from S.mu */
static struct {
  gof_sleep *entries;
  size_t     len;
  size_t     cap;
  pthread_mutex_t mu;
} sleepheap;
typedef struct gof_worker {
  pthread_t   tid;
  gof_context sched_ctx;  /* scheduler context for this OS thread */
#if GOF_TSAN
  _Atomic(void *) tsan_fiber; /* borrowed thread context; never destroy it */
  char tsan_started; /* publishes only worker startup / OS TLS initialization */
#endif
  /* Scheduler and fibers are distinct TSan contexts even on one OS thread.
   * Relaxed metadata accesses must not add application happens-before edges. */
  _Atomic(gof_fiber *) current; /* currently running fiber on this worker */
  gof_node   *rq_head;     /* per-worker run queue */
  gof_node   *rq_tail;
  pthread_mutex_t rq_mu;   /* protects run queue for stealing */
  atomic_int  rq_len;      /* atomic queue length for lock-free idle checks */
  _Atomic int running;     /* set to 1 while executing a fiber; written under rq_mu, read lock-free */
  int        index;        /* worker index in S.workers */
  int        last_victim;  /* rotating start for victim selection */
  /* S.mu: while idle-waiting on its cv, the gof_now_ns deadline it will wake
   * at by itself (UINT64_MAX: untimed); 0 when not waiting. */
  uint64_t   idle_until;
  pthread_cond_t cv; /* one waiter: this worker; guarded by S.mu */
  int wake_pending; /* S.mu: notification claimed for this idle wait */
#if GOF_OWNED_SETS
  gof_idle_kq ikq; /* S.idle_kqueue: this worker's idle wait set */
  uint64_t last_harvest; /* owner only: GOF_POLL=worker, last poll of ikq (R5) */
#endif
} gof_worker;
static struct {
  size_t      default_stack;
  /* sleepheap is accessed under its own sleepheap.mu, not S.mu */
  atomic_uint_fast64_t next_id;
  int         initialized;
  int         nworkers;
  gof_worker *workers;
  int         enable_steal; /* gated by GOF_WORKSTEAL=1 */
  int         affinity_enable; /* GOF_AFFINITY=1 to route to preferred worker */
  /* Cross-thread inject queue (MPSC) guarded by mutex */
  gof_node   *inj_head;
  gof_node   *inj_tail;
  pthread_mutex_t mu;
  int             cv_monotonic; /* worker cvs use CLOCK_MONOTONIC abstime */
  /* Workers idle in their own set (ikq): Darwin's kqueue (GOF_IDLE_WAIT=kqueue
   * or GOF_POLL=worker), Linux's epoll set (GOF_POLL=worker). */
  int             idle_kqueue;
  int             poll_owned;   /* GOF_POLL=worker: fds armed on worker sets, no pollers */
  /* An idle worker wakes at its recorded deadline (monotonic condvar or
   * NOTE_CRITICAL timer), so sleepers_add may skip redundant notifications. */
  int             timer_precise;
  /* One or more poller threads */
  pthread_t *poller_threads;
  int        npollers;
  int        poll_partition_enable; /* GOF_POLL_PARTITION=1 to route wakeups to partitioned workers */
  int        bootstrapped; /* only worker0 drains inject until set */
  int        idle_cursor; /* S.mu: rotate untargeted notifications across idle workers */
  atomic_int live_fibers;  /* number of fibers not yet finished */
  int        steal_min_live;   /* min live fibers before enabling stealing */
  int        steal_min_victim; /* min victim queue length to allow stealing */
  /* Stats (atomics for lock-free increments) */
  atomic_ullong steals_attempted;
  atomic_ullong steals_success;
  atomic_ullong inject_enqueues;
  atomic_ullong inject_drains;
  /* Rebalancer tunables and stats */
  int        rebalance_enable;         /* 0/1 */
  int        rebalance_threshold;      /* migrate when max_len - min_len >= threshold */
  int        rebalance_interval_ms;    /* how often worker0 attempts rebalancing */
  uint64_t   rebalance_last_ns;        /* last wall time we rebalanced */
  atomic_ullong rebalances_attempted;
  atomic_ullong rebalances_migrated;
} S;

/* gof_set_nworkers()/gof_set_npollers(), 0: the environment's. They live
 * outside S because gof_sched_init() clears S before sizing from them. */
static _Atomic int nworkers_preset;
static _Atomic int npollers_preset;

/* TLS for the current worker, and for the current poller (index+1, 0: not a
 * poller). They live outside S, which gof_sched_init() clears, and are made
 * while the process (or the library holding libgo) loads, before any thread
 * can race them (nostrc-zeewl): winpthreads can return one key to concurrent
 * first pthread_key_create() calls in a process, and a worker key shared with
 * nsync's waiter key made a plain thread queue fibers into its nsync waiter.
 * Making the process's first key here also leaves every later library's first
 * key uncontended. tls_keys_ready stays 0 if they could not be made: before
 * it, a zero key may alias another library's, whose value is no worker, so
 * cur_worker() answers NULL. */
static pthread_key_t worker_key;
static pthread_key_t poller_key;
static pthread_once_t tls_keys_once = PTHREAD_ONCE_INIT;
static _Atomic int tls_keys_ready;

static void tls_keys_create(void) {
  if (pthread_key_create(&worker_key, NULL) == 0 && pthread_key_create(&poller_key, NULL) == 0)
    atomic_store_explicit(&tls_keys_ready, 1, memory_order_release);
}
__attribute__((constructor)) static void tls_keys_at_load(void) {
  pthread_once(&tls_keys_once, tls_keys_create);
}

/* S.mu serializes the final idle predicate check and each notification.
 * Targeted work signals only the worker that can consume it (nostrc-y1y8n).
 * Untargeted work may wake any idle worker, except before worker0 has drained
 * the bootstrap queue. Claim the wait when signaling: repeated untargeted
 * notifications must not pick a worker already removed from its cv wait but
 * still waiting to reacquire S.mu. Global exit/stop still reaches all. */
/* Each returns whether it signalled a worker (for the opt-in statistics). */
static int wake_worker_locked(gof_worker *w) {
  if (!w->idle_until || w->wake_pending) return 0;
  w->wake_pending = 1;
#if GOF_OWNED_SETS
  /* R2: the wake source latches, so a worker between its idle check and
   * kevent() still sees it. */
  if (S.idle_kqueue) { gof_idle_kq_trigger(&w->ikq); return 1; }
#endif
  pthread_cond_signal(&w->cv);
  return 1;
}

static int wake_one_locked(void) {
  if (!S.bootstrapped) return wake_worker_locked(&S.workers[0]);
  for (int off = 0; off < S.nworkers; ++off) {
    int i = (S.idle_cursor + off) % S.nworkers;
    if (S.workers[i].idle_until && !S.workers[i].wake_pending) {
      S.idle_cursor = (i + 1) % S.nworkers;
      return wake_worker_locked(&S.workers[i]);
    }
  }
  return 0;
}

static void wake_all_locked(void) {
  int signalled = 0;
  for (int i = 0; i < S.nworkers; ++i) signalled += wake_worker_locked(&S.workers[i]);
  gof_wk_add(GOF_WK_sig_all, (uint64_t)signalled);
}

static inline gof_worker* cur_worker(void) {
  if (!atomic_load_explicit(&tls_keys_ready, memory_order_acquire)) return NULL;
  return (gof_worker*)pthread_getspecific(worker_key);
}

int gof_sched_current_poller_index(void) {
  if (!atomic_load_explicit(&tls_keys_ready, memory_order_acquire)) return -1;
  void *val = pthread_getspecific(poller_key);
  if (!val) return -1;
  int idx = (int)((intptr_t)val) - 1;
  return idx;
}

void gof_sched_set_affinity_enabled(int enable) {
  if (!S.initialized) gof_sched_init(0);
  pthread_mutex_lock(&S.mu);
  S.affinity_enable = enable ? 1 : 0;
  pthread_mutex_unlock(&S.mu);
}

int gof_sched_get_affinity_enabled(void) {
  if (!S.initialized) gof_sched_init(0);
  pthread_mutex_lock(&S.mu);
  int v = S.affinity_enable;
  pthread_mutex_unlock(&S.mu);
  return v;
}

void gof_sched_set_rebalance_params(int enable, int threshold, int interval_ms) {
  if (!S.initialized) gof_sched_init(0);
  if (threshold < 1) threshold = 1;
  if (interval_ms < 1) interval_ms = 1;
  pthread_mutex_lock(&S.mu);
  S.rebalance_enable = enable ? 1 : 0;
  S.rebalance_threshold = threshold;
  S.rebalance_interval_ms = interval_ms;
  pthread_mutex_unlock(&S.mu);
}

void gof_sched_get_rebalance_params(int *enable, int *threshold, int *interval_ms) {
  if (!S.initialized) gof_sched_init(0);
  pthread_mutex_lock(&S.mu);
  if (enable) *enable = S.rebalance_enable;
  if (threshold) *threshold = S.rebalance_threshold;
  if (interval_ms) *interval_ms = S.rebalance_interval_ms;
  pthread_mutex_unlock(&S.mu);
}

static int rq_len_trylocked(gof_worker *w) {
  int len = 0;
  for (gof_node *t = w->rq_head; t; t = t->next) ++len;
  return len;
}

static int try_get_rq_len(gof_worker *w, int *out_len) {
  if (pthread_mutex_trylock(&w->rq_mu) != 0) return 0;
  *out_len = rq_len_trylocked(w);
  pthread_mutex_unlock(&w->rq_mu);
  return 1;
}

/* Forward declarations to satisfy maybe_rebalance() */
static uint64_t gof_now_ns(void);
static int rq_steal_one(struct gof_worker *from, struct gof_worker *to);

static void maybe_rebalance(void) {
  if (!S.rebalance_enable || S.nworkers <= 1) return;
  uint64_t now = gof_now_ns();
  uint64_t interval_ns = (uint64_t)S.rebalance_interval_ms * 1000000ull;
  if (interval_ns == 0) interval_ns = 1000000ull; /* 1ms minimum */
  if (now - S.rebalance_last_ns < interval_ns) return;
  S.rebalance_last_ns = now;
  /* Identify busiest and idlest workers using trylock snapshots to avoid contention */
  int max_len = -1, min_len = 1<<30;
  int max_i = -1, min_i = -1;
  for (int i = 0; i < S.nworkers; ++i) {
    int l;
    if (!try_get_rq_len(&S.workers[i], &l)) continue;
    if (l > max_len) { max_len = l; max_i = i; }
    if (l < min_len) { min_len = l; min_i = i; }
  }
  if (max_i < 0 || min_i < 0) return;
  if (max_len - min_len < S.rebalance_threshold) return;
  atomic_fetch_add(&S.rebalances_attempted, 1);
  /* Migrate a single task using the same safe stealing primitive */
  if (rq_steal_one(&S.workers[max_i], &S.workers[min_i])) {
    atomic_fetch_add(&S.rebalances_migrated, 1);
    /* Only the destination needs to observe this targeted migration. */
    pthread_mutex_lock(&S.mu);
    if (wake_worker_locked(&S.workers[min_i])) GOF_WK(sig_worker);
    pthread_mutex_unlock(&S.mu);
  }
}

void gof_sched_set_steal_params(int enable, int min_live, int min_victim) {
  if (!S.initialized) gof_sched_init(0);
  if (min_live < 0) min_live = 0;
  if (min_victim < 2) min_victim = 2;
  pthread_mutex_lock(&S.mu);
  S.enable_steal = enable ? 1 : 0;
  S.steal_min_live = min_live;
  S.steal_min_victim = min_victim;
  pthread_mutex_unlock(&S.mu);
}

void gof_sched_get_steal_params(int *enable, int *min_live, int *min_victim) {
  if (enable) *enable = 0;
  if (min_live) *min_live = 0;
  if (min_victim) *min_victim = 0;
  if (!S.initialized) gof_sched_init(0);
  pthread_mutex_lock(&S.mu);
  if (enable) *enable = S.enable_steal;
  if (min_live) *min_live = S.steal_min_live;
  if (min_victim) *min_victim = S.steal_min_victim;
  pthread_mutex_unlock(&S.mu);
}

/* Internal: stats snapshot */
void gof_sched_get_stats(gof_sched_stats *out) {
  if (!out) return;
  pthread_mutex_lock(&S.mu);
  out->nworkers = S.nworkers;
  out->enable_steal = S.enable_steal;
  out->affinity_enable = S.affinity_enable;
  out->steal_min_live = S.steal_min_live;
  out->steal_min_victim = S.steal_min_victim;
  out->live_fibers = (uint64_t)atomic_load(&S.live_fibers);
  out->steals_attempted = (uint64_t)atomic_load(&S.steals_attempted);
  out->steals_success = (uint64_t)atomic_load(&S.steals_success);
  out->inject_enqueues = (uint64_t)atomic_load(&S.inject_enqueues);
  out->inject_drains = (uint64_t)atomic_load(&S.inject_drains);
  /* Rebalancer snapshot */
  out->rebalance_enable = S.rebalance_enable;
  out->rebalance_threshold = S.rebalance_threshold;
  out->rebalance_interval_ms = S.rebalance_interval_ms;
  out->rebalances_attempted = (uint64_t)atomic_load(&S.rebalances_attempted);
  out->rebalances_migrated = (uint64_t)atomic_load(&S.rebalances_migrated);
  pthread_mutex_unlock(&S.mu);
}

static void rq_push_to(gof_worker *W, gof_fiber *f) {
  gof_node *n = (gof_node*)malloc(sizeof(*n));
  if (!n) { fprintf(stderr, "[gof] FATAL: malloc failed in rq_push_to\n"); abort(); }
  n->next = NULL; n->f = f;
  pthread_mutex_lock(&W->rq_mu);
  if (!W->rq_tail) { W->rq_head = W->rq_tail = n; }
  else { W->rq_tail->next = n; W->rq_tail = n; }
  atomic_fetch_add_explicit(&W->rq_len, 1, memory_order_relaxed);
  pthread_mutex_unlock(&W->rq_mu);
}
static void rq_push(gof_fiber *f) {
  gof_worker *W = cur_worker();
  rq_push_to(W, f);
}
static __attribute__((unused)) gof_fiber* rq_pop(void) {
  gof_worker *W = cur_worker();
  pthread_mutex_lock(&W->rq_mu);
  gof_node *n = W->rq_head; if (!n) { pthread_mutex_unlock(&W->rq_mu); return NULL; }
  W->rq_head = n->next; if (!W->rq_head) W->rq_tail = NULL;
  atomic_fetch_sub_explicit(&W->rq_len, 1, memory_order_relaxed);
  pthread_mutex_unlock(&W->rq_mu);
  gof_fiber *f = n->f; free(n); return f;
}

/* Atomically pop a fiber and mark the worker as running under rq_mu.
 * This prevents thieves from stealing between pop and running flag set. */
static gof_fiber* rq_pop_mark_running(gof_worker *W) {
  pthread_mutex_lock(&W->rq_mu);
  gof_node *n = W->rq_head;
  if (!n) { pthread_mutex_unlock(&W->rq_mu); return NULL; }
  W->rq_head = n->next; if (!W->rq_head) W->rq_tail = NULL;
  atomic_fetch_sub_explicit(&W->rq_len, 1, memory_order_relaxed);
  W->running = 1;
  pthread_mutex_unlock(&W->rq_mu);
  gof_fiber *f = n->f; free(n); return f;
}
static int rq_steal_one(gof_worker *from, gof_worker *to) {
  /* Preserve victim's head (next-to-run) to keep FIFO order deterministic. */
  gof_node *stolen_node = NULL;
  /* Do not attempt stealing when the system has too few live fibers; keeps tiny tests deterministic */
  if (atomic_load(&S.live_fibers) < S.steal_min_live) {
    return 0;
  }
  atomic_fetch_add(&S.steals_attempted, 1);
  if (pthread_mutex_trylock(&from->rq_mu) != 0) {
    /* Contended victim, skip to reduce lock contention */
    return 0;
  }
  /* Do not steal from a worker that is actively running a fiber. */
  if (from->running) {
    pthread_mutex_unlock(&from->rq_mu);
    return 0;
  }
  gof_node *head = from->rq_head;
  /* Only steal if there are at least steal_min_victim items queued to minimize reordering on small queues */
  int need = S.steal_min_victim;
  int have = 0;
  for (gof_node *t = head; t && have < need; t = t->next) ++have;
  if (have >= need) {
    /* Steal the second node */
    stolen_node = head->next;
    head->next = stolen_node->next;
    if (from->rq_tail == stolen_node) {
      from->rq_tail = head;
    }
    atomic_fetch_sub_explicit(&from->rq_len, 1, memory_order_relaxed);
  }
  pthread_mutex_unlock(&from->rq_mu);
  if (stolen_node) {
    gof_fiber *f = stolen_node->f; free(stolen_node);
    rq_push_to(to, f);
    atomic_fetch_add(&S.steals_success, 1);
    return 1;
  }
  return 0;
}

static void fiber_entry_tramp(void *arg) {
  gof_fiber *self = (gof_fiber*)arg;
  LOGF("[gof] fiber %llu enter entry=%p arg=%p\n", (unsigned long long)self->id, (void*)self->entry, self->arg);
  self->entry(self->arg);
  atomic_store_explicit(&self->state, GOF_FINISHED, memory_order_release);
  /* Switch back to scheduler */
  LOGF("[gof] fiber %llu finished, switching to scheduler\n", (unsigned long long)self->id);
  gof_worker *W = cur_worker();
#if GOF_TSAN
  __tsan_switch_to_fiber(atomic_load_explicit(&W->tsan_fiber, memory_order_relaxed),
                         __tsan_switch_to_fiber_no_sync);
#endif
  gof_ctx_swap(&self->ctx, &W->sched_ctx);
}

static uint64_t gof_now_ns(void) {
  struct timespec ts;
#if defined(CLOCK_MONOTONIC)
  clock_gettime(CLOCK_MONOTONIC, &ts);
#else
  clock_gettime(CLOCK_REALTIME, &ts);
#endif
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ── Min-heap helpers (operate under sleepheap.mu) ─────────────────── */
static void heap_swap(size_t a, size_t b) {
  gof_sleep tmp = sleepheap.entries[a];
  sleepheap.entries[a] = sleepheap.entries[b];
  sleepheap.entries[b] = tmp;
}
static void heap_sift_up(size_t i) {
  while (i > 0) {
    size_t p = (i - 1) / 2;
    if (sleepheap.entries[p].deadline_ns <= sleepheap.entries[i].deadline_ns) break;
    heap_swap(p, i);
    i = p;
  }
}
static void heap_sift_down(size_t i) {
  for (;;) {
    size_t min = i, l = 2*i+1, r = 2*i+2;
    if (l < sleepheap.len && sleepheap.entries[l].deadline_ns < sleepheap.entries[min].deadline_ns) min = l;
    if (r < sleepheap.len && sleepheap.entries[r].deadline_ns < sleepheap.entries[min].deadline_ns) min = r;
    if (min == i) break;
    heap_swap(i, min);
    i = min;
  }
}
static void heap_ensure_cap(void) {
  if (sleepheap.len < sleepheap.cap) return;
  size_t newcap = sleepheap.cap ? sleepheap.cap * 2 : 64;
  gof_sleep *p = (gof_sleep*)realloc(sleepheap.entries, newcap * sizeof(gof_sleep));
  if (!p) { fprintf(stderr, "[gof] FATAL: realloc failed in heap_ensure_cap\n"); abort(); }
  sleepheap.entries = p;
  sleepheap.cap = newcap;
}

/* ── Unified wake claim (nostrc-q9lp0) ────────────────────────────────
 * Every waker (channel handoff, channel close, timer, netpoll readiness)
 * claims exactly one state transition through this function so the park
 * protocol in gof_sched_block_current()/gof_sched_park_until() cannot lose
 * a wakeup and a fiber is never enqueued while its worker is still
 * executing it:
 *
 *   RUNNABLE -> WOKEN   the fiber published its wait but has not announced
 *                       the park; its announce CAS (RUNNABLE->PARKING) will
 *                       fail with WOKEN and it stays on-CPU. No enqueue.
 *   PARKING  -> WOKEN   the park is announced but the owning worker has not
 *                       committed it; the worker's commit observes WOKEN
 *                       and requeues. No enqueue here.
 *   BLOCKED  -> RUNNABLE the fiber is fully parked; the CALLER enqueues.
 *
 * A single CAS per attempt (never a separate flag store) is what closes
 * the pre-park window: the claim is atomic with the state the parker and
 * the commit base their decisions on.
 *
 * Returns:
 *   2 - claimed from GOF_BLOCKED; the CALLER must enqueue the fiber.
 *   1 - claimed without enqueue (WOKEN); the parker or its worker's commit
 *       will keep/requeue the fiber.
 *   0 - not claimed (already woken by someone else, or finished). */
static int fiber_wake_claim(gof_fiber *f) {
  for (;;) {
    gof_state s = atomic_load_explicit(&f->state, memory_order_seq_cst);
    if (s == GOF_BLOCKED) {
      if (atomic_compare_exchange_weak_explicit(&f->state, &s, GOF_RUNNABLE,
                                                memory_order_seq_cst,
                                                memory_order_seq_cst))
        return 2;
      continue;
    }
    if (s == GOF_PARKING || s == GOF_RUNNABLE) {
      if (atomic_compare_exchange_weak_explicit(&f->state, &s, GOF_WOKEN,
                                                memory_order_seq_cst,
                                                memory_order_seq_cst))
        return 1;
      continue;
    }
    return 0; /* GOF_WOKEN (already claimed) or GOF_FINISHED */
  }
}

static void sleepers_add(gof_fiber *f, uint64_t deadline_ns) {
  pthread_mutex_lock(&sleepheap.mu);
  heap_ensure_cap();
  size_t idx = sleepheap.len++;
  sleepheap.entries[idx].deadline_ns = deadline_ns;
  sleepheap.entries[idx].f = f;
  heap_sift_up(idx);
  pthread_mutex_unlock(&sleepheap.mu);
  /* nostrc-e08s7: a worker that entered the untimed idle wait before this
   * sleeper existed would otherwise never learn about the new deadline and
   * sleep past it (or forever, when no other work arrives). The signal is
   * redundant only when every idle worker is already due to wake by this
   * deadline on a monotonic wait: each then re-derives its wait from the
   * heap, which holds this sleeper, as the signalled one would; any worker
   * waiting untimed or longer still gets it. Every timed park used to wake a
   * worker that found nothing and slept again (nostrc-u19cz.14: a fipsd
   * dispatcher parks per packet at moderate rates, and on a VM each such
   * wake is an IPI). The REALTIME fallback (macOS condvars) can oversleep
   * its recorded deadline by half the wait, so it always signals; Darwin's
   * kqueue idle wait (NOTE_CRITICAL timer) is precise and skips like Linux
   * (nostrc-u19cz.21). */
  GOF_WK(sleepers_add);
  pthread_mutex_lock(&S.mu);
  int redundant = S.timer_precise;
  for (int i = 0; i < S.nworkers && redundant; ++i) {
    uint64_t until = S.workers[i].idle_until;
    if (until == UINT64_MAX || until > deadline_ns) redundant = 0;
  }
  if (redundant) {
    GOF_WK(sleepers_redundant);
  } else if (S.idle_kqueue) {
    /* R3 (wave 30 O6): notify EVERY idle worker due later than this
     * deadline, not one. One notified worker may then pick up other work
     * and run past the deadline while the rest sleep on their later
     * deadlines (or untimed). Workers already due by then wake anyway. */
    uint64_t signalled = 0;
    for (int i = 0; i < S.nworkers; ++i) {
      uint64_t until = S.workers[i].idle_until;
      if (until > deadline_ns) signalled += (uint64_t)wake_worker_locked(&S.workers[i]);
    }
    gof_wk_add(GOF_WK_sig_sleepers, signalled);
  } else if (wake_one_locked()) {
    GOF_WK(sig_sleepers);
  }
  pthread_mutex_unlock(&S.mu);
}

#if GOF_OWNED_SETS
/* R1: called with S.mu held after the final idle check, idle_until already
 * recorded; drops S.mu, blocks in W's own set until its wake source fires or
 * `deadline` (0: untimed) passes, and retakes S.mu. A notification sent in
 * between latches in the set (R2), so it cannot be lost. */
static int idle_block_kqueue(gof_worker *W, uint64_t deadline) {
  pthread_mutex_unlock(&S.mu);
  gof_sched_idle_seam(W->index, deadline != 0);
  uint64_t timeout = 0;
  if (deadline) {
    uint64_t now = gof_now_ns();
    timeout = deadline > now ? deadline - now : 1;
  }
  /* GOF_POLL=worker: readiness in the set is dispatched inside the wait,
   * on this worker and without S.mu (R7), onto its own run queue. */
  int r = gof_idle_kq_wait(&W->ikq, timeout);
  if (S.poll_owned) W->last_harvest = gof_now_ns(); /* the wait was a harvest */
  pthread_mutex_lock(&S.mu);
  return r;
}

/* After an idle wait returned, under S.mu: was it notified? A trigger sent
 * after kevent() returned for another reason is still latched; retrieve it
 * now, while no new one can be sent (idle_until is 0), or the next wait
 * would end at once. */
static int idle_end_kqueue(gof_worker *W, int r) {
  int signalled = W->wake_pending;
  W->idle_until = 0;
  W->wake_pending = 0;
  if (signalled && !(r & GOF_IDLE_KQ_WOKEN)) gof_idle_kq_consume(&W->ikq);
  return signalled;
}
#endif

static void sleepers_wake_ready(uint64_t now_ns) {
  pthread_mutex_lock(&sleepheap.mu);
  while (sleepheap.len > 0 && sleepheap.entries[0].deadline_ns <= now_ns) {
    gof_fiber *f = sleepheap.entries[0].f;
    /* Pop min: move last element to root, sift down */
    sleepheap.entries[0] = sleepheap.entries[--sleepheap.len];
    if (sleepheap.len > 0) heap_sift_down(0);
    if (f) {
      /* Claim UNDER the heap lock (nostrc-q9lp0 review): the claim is the
       * only thing that can make a blocked fiber runnable, so winning it
       * here guarantees the fiber cannot run, finish and be freed before
       * we enqueue it below. Claiming after unlocking raced exactly that
       * (use-after-free). WOKEN claims need no enqueue: the parker or its
       * worker's commit keeps/requeues the fiber. */
      int claim = fiber_wake_claim(f);
      if (claim == 2) {
        LOGF("[gof] wake fiber %llu\n", (unsigned long long)f->id);
        atomic_fetch_add_explicit(&gof_unparks, 1, memory_order_relaxed);
        GOF_WK(enq_timer);
        pthread_mutex_unlock(&sleepheap.mu);
        rq_push(f);
        pthread_mutex_lock(&sleepheap.mu);
      }
    }
  }
  pthread_mutex_unlock(&sleepheap.mu);
}

/* Remove cancelled deadlines, not just their fiber pointers: a completed I/O
 * wait must not keep idle workers on a stale timer (or delay stop/join). */
static void sleepers_cancel(gof_fiber *f) {
  if (!f) return;
  pthread_mutex_lock(&sleepheap.mu);
  size_t kept = 0;
  for (size_t i = 0; i < sleepheap.len; ++i) {
    if (sleepheap.entries[i].f != f) sleepheap.entries[kept++] = sleepheap.entries[i];
  }
  if (kept != sleepheap.len) {
    sleepheap.len = kept;
    for (size_t i = kept / 2; i > 0; --i) heap_sift_down(i - 1);
  }
  pthread_mutex_unlock(&sleepheap.mu);
}

/* GOF_POLL=worker (wave 41 design stage 2, nostrc-u19cz.18; POSIX, opt-in):
 * every worker idles in, and harvests, its own set, which also holds the
 * one-shots of the fds its fibers wait on. Darwin extends the stage 1 kqueue
 * (opened here when GOF_IDLE_WAIT did not already); Linux opens an epoll set
 * with an eventfd wake source. Falls back to poller threads if a set can't
 * be created. Windows keeps IOCP and its pollers. */
static void poll_owned_init(void) {
#if GOF_OWNED_SETS
  const char *mode = getenv("GOF_POLL");
  if (!mode || strcmp(mode, "worker") != 0) return;
  if (!S.idle_kqueue) {
    int opened = 0;
    while (opened < S.nworkers && gof_idle_kq_open(&S.workers[opened].ikq) == 0) ++opened;
    if (opened < S.nworkers) {
      fprintf(stderr, "[gof] GOF_POLL=worker: cannot create a worker poll set; using poller threads\n");
      while (opened > 0) gof_idle_kq_close(&S.workers[--opened].ikq);
      return;
    }
    S.idle_kqueue = 1;
  }
  S.poll_owned = 1;
  /* Both idle waits are precise (NOTE_CRITICAL; epoll_pwait2, or a rounded-up
   * ms timeout recorded as the deadline), so sleepers_add may skip. */
  S.timer_precise = 1;
#endif
}

void gof_sched_init(size_t default_stack_bytes) {
  if (S.initialized) return;
  memset(&S, 0, sizeof(S));
  S.default_stack = default_stack_bytes ? default_stack_bytes : (256 * 1024);
  S.next_id = 1;
  S.initialized = 1;
  LOGF("[gof] sched_init default_stack=%zu\n", S.default_stack);
  /* Initialize sleepheap mutex */
  pthread_mutex_init(&sleepheap.mu, NULL);
  /* Initialize netpoll backend early */
  (void)gof_netpoll_init();
  /* Init synchronization primitives. The idle-loop deadline is computed
   * from CLOCK_MONOTONIC (gof_now_ns), so the condvar must wait against the
   * same clock; converting a monotonic remaining duration to a REALTIME
   * abstime is skewed by wall-clock adjustments (nostrc-val0v B7). */
  pthread_mutex_init(&S.mu, NULL);
  pthread_condattr_t cvattr;
  pthread_condattr_init(&cvattr);
#if defined(CLOCK_MONOTONIC) && !defined(__APPLE__)
  /* macOS uses the REALTIME duration-conversion fallback below, or its own
   * kqueue idle wait (GOF_IDLE_WAIT=kqueue). */
  if (pthread_condattr_setclock(&cvattr, CLOCK_MONOTONIC) == 0)
    S.cv_monotonic = 1;
#endif
  /* Made at load (tls_keys_at_load); this covers a toolchain without
   * constructors. A scheduler cannot run without them. */
  pthread_once(&tls_keys_once, tls_keys_create);
  if (!atomic_load_explicit(&tls_keys_ready, memory_order_acquire)) {
    fprintf(stderr, "[gof] FATAL: cannot create the scheduler's TLS keys\n");
    abort();
  }
  atomic_store(&S.steals_attempted, 0);
  atomic_store(&S.steals_success, 0);
  atomic_store(&S.inject_enqueues, 0);
  atomic_store(&S.inject_drains, 0);
  gof_stats_init_from_env();
  /* Determine number of workers */
  const char *env = getenv("GOF_NWORKERS");
  int preset = atomic_load(&nworkers_preset);
  int n = preset > 0 ? preset : (env ? atoi(env) : 1);
  if (n < 1) n = 1;
  if (n > 64) n = 64;
  S.nworkers = n;
  const char *steal = getenv("GOF_WORKSTEAL");
  S.enable_steal = (steal && atoi(steal) != 0) ? 1 : 0;
  /* Affinity routing default (on) */
  const char *aff = getenv("GOF_AFFINITY");
  S.affinity_enable = (aff == NULL) ? 1 : (atoi(aff) != 0);
  /* Poller partitioning default (on) */
  const char *pp = getenv("GOF_POLL_PARTITION");
  S.poll_partition_enable = (pp == NULL) ? 1 : (atoi(pp) != 0);
  /* Tunable stealing thresholds (defaults: live>=4, victim_len>=3) */
  const char *min_live = getenv("GOF_STEAL_MIN_LIVE");
  const char *min_victim = getenv("GOF_STEAL_MIN_VICTIM");
  S.steal_min_live = (min_live && atoi(min_live) >= 0) ? atoi(min_live) : 4;
  S.steal_min_victim = (min_victim && atoi(min_victim) >= 0) ? atoi(min_victim) : 3;
  if (S.steal_min_victim < 2) S.steal_min_victim = 2; /* need at least 2 to steal the second */
  /* Rebalancer defaults from env */
  const char *reb_en = getenv("GOF_REBALANCE");
  const char *reb_th = getenv("GOF_REBALANCE_THRESHOLD");
  const char *reb_iv = getenv("GOF_REBALANCE_INTERVAL_MS");
  S.rebalance_enable = reb_en ? atoi(reb_en) : 0;
  S.rebalance_threshold = reb_th ? atoi(reb_th) : 4;
  if (S.rebalance_threshold < 1) S.rebalance_threshold = 1;
  S.rebalance_interval_ms = reb_iv ? atoi(reb_iv) : 10;
  if (S.rebalance_interval_ms < 1) S.rebalance_interval_ms = 1;
  S.rebalance_last_ns = 0;
  atomic_store(&S.rebalances_attempted, 0);
  atomic_store(&S.rebalances_migrated, 0);
  S.workers = (gof_worker*)calloc((size_t)S.nworkers, sizeof(gof_worker));
  for (int i = 0; i < S.nworkers; ++i) {
    pthread_mutex_init(&S.workers[i].rq_mu, NULL);
    pthread_cond_init(&S.workers[i].cv, &cvattr);
    S.workers[i].running = 0;
    S.workers[i].index = i;
    S.workers[i].last_victim = i;
  }
  pthread_condattr_destroy(&cvattr);
#if defined(__APPLE__)
  /* Opt-in (nostrc-u19cz.21): each worker idles in its own kqueue with a
   * NOTE_CRITICAL deadline instead of a REALTIME condvar timed wait. Falls
   * back to the condvars if a kqueue can't be created. Ignored elsewhere. */
  const char *idle_wait = getenv("GOF_IDLE_WAIT");
  if (idle_wait && strcmp(idle_wait, "kqueue") == 0) {
    int opened = 0;
    while (opened < S.nworkers && gof_idle_kq_open(&S.workers[opened].ikq) == 0) ++opened;
    if (opened == S.nworkers) {
      S.idle_kqueue = 1;
    } else {
      fprintf(stderr, "[gof] GOF_IDLE_WAIT=kqueue: cannot create a kqueue; using condvars\n");
      while (opened > 0) close(S.workers[--opened].ikq.kq);
    }
  }
#endif
  S.timer_precise = S.cv_monotonic || S.idle_kqueue;
  /* Determine number of pollers (default 1, <= nworkers). If pre-set via API, honor it. */
  int np = atomic_load(&npollers_preset);
  if (np < 1) {
    const char *env_np = getenv("GOF_NPOLLERS");
    np = env_np ? atoi(env_np) : 1;
  }
  if (np < 1) np = 1;
  if (np > S.nworkers) np = S.nworkers;
  S.npollers = np;
  poll_owned_init();
  S.poller_threads = (pthread_t*)calloc((size_t)S.npollers, sizeof(pthread_t));
  /* R6: GOF_POLL=worker starts no poller threads. */
  for (int i = 0; i < S.npollers && !S.poll_owned; ++i) {
    pthread_create(&S.poller_threads[i], NULL, poller_main, (void*)(intptr_t)i);
    pthread_detach(S.poller_threads[i]);
  }
}

int gof_sched_is_initialized(void) {
  return S.initialized;
}

void gof_sched_set_nworkers_preinit(int n) {
  if (S.initialized) return; /* no-op after init */
  atomic_store(&nworkers_preset, n);
}

void gof_sched_set_npollers_preinit(int n) {
  if (S.initialized) return; /* no-op after init */
  if (n < 1) n = 1;
  atomic_store(&npollers_preset, n);
}

int gof_sched_get_npollers_value(void) {
  if (S.npollers > 0) return S.npollers;
  int preset = atomic_load(&npollers_preset);
  return preset > 0 ? preset : 1; /* before init */
}

gof_fiber* gof_fiber_create(void (*fn)(void*), void *arg, size_t stack_bytes) {
  gof_fiber *f = (gof_fiber*)calloc(1, sizeof(*f));
  if (!f) return NULL;
  f->id = atomic_fetch_add_explicit(&S.next_id, 1, memory_order_relaxed);
  f->state = GOF_RUNNABLE;
  f->entry = fn;
  f->arg = arg;
  f->w_affinity = -1;
  f->wait_fd = GOF_INVALID_SOCKET;
  f->wait_events = 0;
  size_t sz = stack_bytes ? stack_bytes : S.default_stack;
  if (gof_stack_alloc(&f->stack, sz) != 0) { free(f); return NULL; }
  void *base = f->stack.base;
  size_t size = f->stack.size;
  if (gof_ctx_init_bootstrap(&f->ctx, base, size, fiber_entry_tramp, f) != 0) {
    gof_stack_free(&f->stack); free(f); return NULL;
  }
#if GOF_TSAN
  f->tsan_fiber = __tsan_create_fiber(0);
#endif
  LOGF("[gof] fiber_create id=%llu stack=[%p..+%zu]\n", (unsigned long long)f->id, base, size);
  atomic_fetch_add(&S.live_fibers, 1);
  gof_introspect_register(f);

  return f;
}

void gof_sched_enqueue(gof_fiber *f) {
  /* Prefer local fast-path if called from a scheduler worker thread. */
  gof_worker *W = cur_worker();
  /* Cancel any pending timed park for this fiber to avoid double-wake. */
  sleepers_cancel(f);
  if (W) { rq_push_to(W, f); GOF_WK(enq_local); return; }
  /* External thread: prefer affinity if set, else route through inject queue and signal. */
  if (S.affinity_enable && f && f->w_affinity >= 0 && f->w_affinity < S.nworkers) {
    gof_worker *WA = &S.workers[f->w_affinity];
    rq_push_to(WA, f);
    GOF_WK(enq_external);
    pthread_mutex_lock(&S.mu);
    /* Only WA can drain its queue when stealing is disabled. */
    if (wake_worker_locked(WA)) GOF_WK(sig_external);
    pthread_mutex_unlock(&S.mu);
    return;
  }
  gof_node *n = (gof_node*)malloc(sizeof(*n));
  if (!n) { fprintf(stderr, "[gof] FATAL: malloc failed in gof_sched_enqueue\\n"); abort(); }
  n->next = NULL; n->f = f;
  GOF_WK(enq_inject);
  pthread_mutex_lock(&S.mu);
  if (!S.inj_tail) { S.inj_head = S.inj_tail = n; }
  else { S.inj_tail->next = n; S.inj_tail = n; }
  if (wake_one_locked()) GOF_WK(sig_inject);
  pthread_mutex_unlock(&S.mu);
  atomic_fetch_add(&S.inject_enqueues, 1);
}

static void drain_inject_queue(void) {
  /* Move all injected runnables to the calling worker's local run queue */
  pthread_mutex_lock(&S.mu);
  /* During bootstrap, only worker 0 should drain to keep initial order deterministic */
  if (!S.bootstrapped) {
    gof_worker *Wcur = cur_worker();
    if (Wcur != &S.workers[0]) {
      pthread_mutex_unlock(&S.mu);
      return;
    }
  }
  gof_node *n = S.inj_head; S.inj_head = S.inj_tail = NULL;
  gof_worker *W = cur_worker();
  int drained = 0;
  while (n) {
    gof_node *next = n->next;
    /* While holding S.mu, enqueue to W's run queue to avoid exit race */
    rq_push_to(W, n->f);
    free(n);
    n = next;
    drained++;
  }
  if (!S.bootstrapped) {
    /* Mark bootstrap as done after worker0 performed the first drain */
    S.bootstrapped = 1;
  }
  pthread_mutex_unlock(&S.mu);
  if (drained > 0) atomic_fetch_add(&S.inject_drains, (unsigned long long)drained);
}

static void* worker_main(void *arg) {
  /* Set TLS for this worker */
  gof_worker *W = (gof_worker*)arg;
  pthread_setspecific(worker_key, W);
  /* Bind this OS thread's own context (the Windows thread fiber). */
  gof_ctx_thread_enter(&W->sched_ctx);
#if GOF_TSAN
  atomic_store_explicit(&W->tsan_fiber, __tsan_get_current_fiber(), memory_order_relaxed);
  /* Fibers may predate this pthread. Publish its TLS initialization once, not
   * application writes at each switch (which would hide inter-fiber races). */
  __tsan_release(&W->tsan_started);
#endif
  /* Simple loop until no runnables remain */
  for(;;) {
    /* Drain any cross-thread injections first */
    drain_inject_queue();
    /* Wake any sleepers that are ready now */
    uint64_t loop_now = gof_now_ns();
    sleepers_wake_ready(loop_now);
#if GOF_OWNED_SETS
    /* R5: a busy worker polls its own set every T_poll; the readied fibers
     * join its own queue. A time bound, not a turn count (the wave 26
     * prototype harvested per turn). An idle worker's blocking wait is
     * itself the harvest before idling, so there is no separate poll then. */
    if (S.poll_owned && loop_now - W->last_harvest >= GOF_T_POLL_NS) {
      W->last_harvest = loop_now;
      int got = gof_idle_kq_harvest(&W->ikq);
      if (gof_stats_enabled_fast()) {
        GOF_WK(harvests);
        if (!got) GOF_WK(harvest_empty);
      }
    }
#endif
    /* Periodically rebalance from worker 0 */
    if (W->index == 0) { maybe_rebalance(); }
    gof_fiber *f = rq_pop_mark_running(W);
    if (!f && S.nworkers > 1 && S.enable_steal) {
      /* Attempt to steal one task from other workers using rotating start */
      int start = (W->last_victim + 1) % S.nworkers;
      for (int off = 0; off < S.nworkers && !f; ++off) {
        int vi = (start + off) % S.nworkers;
        gof_worker *V = &S.workers[vi];
        if (V == W) continue;
        if (rq_steal_one(V, W)) {
          f = rq_pop_mark_running(W);
          W->last_victim = vi;
        }
      }
    }
    if (!f) {
      /* Idle: wait on condition variable until either inject queue gets items or next sleeper is due. */
      pthread_mutex_lock(&S.mu);
      int exit_sched = 0;
      int signalled_wake = 0; /* statistics: the last wait ended on a signal */
      for (;;) {
        int have_inject = (S.inj_head != NULL);
        /* Check sleepheap under its own lock (quick peek at len) */
        pthread_mutex_lock(&sleepheap.mu);
        int have_sleepers = (sleepheap.len > 0);
        uint64_t next_deadline = have_sleepers ? sleepheap.entries[0].deadline_ns : 0;
        pthread_mutex_unlock(&sleepheap.mu);
        int have_live = (atomic_load(&S.live_fibers) > 0);
        /* Work THIS worker can actually take: its own queue, or (when
         * stealing is enabled) a victim with enough queued items. Checking
         * ANY worker's queue made a wrongly-signaled worker break out of
         * the wait, find nothing it may take, and spin at 100% CPU forever
         * while the target worker slept (nostrc-y1y8n). The steal clause
         * must mirror rq_steal_one()'s own gates: a live-fiber COUNT (not
         * the 0/1 have_live flag) against steal_min_live, and skip victims
         * that are currently running a fiber — otherwise the wake/steal
         * loop spins under non-default steal tuning. */
        int have_runnables =
          (atomic_load_explicit(&W->rq_len, memory_order_relaxed) > 0);
        int nlive = atomic_load(&S.live_fibers);
        if (!have_runnables && S.enable_steal && nlive >= S.steal_min_live) {
          for (int i = 0; i < S.nworkers && !have_runnables; ++i) {
            if (i == W->index) continue;
            gof_worker *V = &S.workers[i];
            if (!atomic_load_explicit(&V->running, memory_order_relaxed) &&
                atomic_load_explicit(&V->rq_len, memory_order_relaxed) >= S.steal_min_victim)
              have_runnables = 1;
          }
        }
        if (have_inject || have_runnables) {
          break; /* will drain after unlocking */
        }
        if (!have_sleepers) {
          /* Empty foreground runs finish. Background workers stay alive until
           * stop, after all claimed I/O cancellations have been consumed. */
          if (gof_bg_stop_requested() && !gof_io_have_waiters()) { exit_sched = 1; break; }
          if (!gof_bg_running() && !gof_io_have_waiters() && !have_live) { exit_sched = 1; break; }
          /* Otherwise, wait indefinitely for injected work */
          if (signalled_wake) GOF_WK(wasted_wakes);
          GOF_WK(idle_untimed);
          W->idle_until = UINT64_MAX;
          int io_wake = 0;
#if GOF_OWNED_SETS
          if (S.idle_kqueue) {
            int r = idle_block_kqueue(W, 0);
            signalled_wake = idle_end_kqueue(W, r);
            io_wake = (r & GOF_IDLE_KQ_IO) != 0;
          } else
#endif
          {
            pthread_cond_wait(&W->cv, &S.mu);
            signalled_wake = W->wake_pending;
            W->idle_until = 0;
            W->wake_pending = 0;
          }
          if (signalled_wake) GOF_WK(untimed_signalled);
          else if (io_wake) GOF_WK(idle_io);
          else GOF_WK(untimed_spurious);
          continue;
        }
        uint64_t now = gof_now_ns();
        if (next_deadline <= now) {
          /* sleeper due; break to outer to handle wake */
          break;
        }
        if (signalled_wake) GOF_WK(wasted_wakes);
        GOF_WK(idle_timed);
        W->idle_until = next_deadline;
        int timed_out, io_wake = 0;
#if GOF_OWNED_SETS
        if (S.idle_kqueue) {
#if defined(__linux__)
          /* epoll_wait's ms fallback (no epoll_pwait2) wakes at the deadline
           * rounded up to a ms: record that, so sleepers_add's skip (R3)
           * notifies this worker for any deadline before it. */
          if (!gof_idle_kq_ns_timeout()) {
            uint64_t ms = (next_deadline - now + 999999ull) / 1000000ull;
            W->idle_until = now + ms * 1000000ull;
          }
#endif
          /* A relative NOTE_CRITICAL timer (Darwin) or epoll_pwait2 timeout
           * (Linux) on the monotonic deadline: no REALTIME conversion and no
           * gettimeofday on this path. */
          int r = idle_block_kqueue(W, W->idle_until);
          signalled_wake = idle_end_kqueue(W, r);
          timed_out = (r & GOF_IDLE_KQ_EXPIRED) != 0;
          io_wake = (r & GOF_IDLE_KQ_IO) != 0;
        } else
#endif
        {
          /* Timed wait until next deadline or until signaled. next_deadline
           * is monotonic (gof_now_ns); pass it directly when the condvar uses
           * the monotonic clock, otherwise fall back to a duration conversion
           * onto CLOCK_REALTIME. */
          struct timespec abstime;
          if (S.cv_monotonic) {
            abstime.tv_sec = (time_t)(next_deadline / 1000000000ull);
            abstime.tv_nsec = (long)(next_deadline % 1000000000ull);
          } else {
            uint64_t ns = next_deadline - now;
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            uint64_t cur_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
            uint64_t abs_ns = cur_ns + ns;
            abstime.tv_sec = (time_t)(abs_ns / 1000000000ull);
            abstime.tv_nsec = (long)(abs_ns % 1000000000ull);
          }
          int wait_rc = pthread_cond_timedwait(&W->cv, &S.mu, &abstime);
          signalled_wake = W->wake_pending;
          W->idle_until = 0;
          W->wake_pending = 0;
          timed_out = wait_rc == ETIMEDOUT;
        }
        if (gof_stats_enabled_fast()) {
          if (signalled_wake) {
            GOF_WK(timed_signalled);
          } else if (io_wake) {
            GOF_WK(idle_io);
          } else if (timed_out) {
            GOF_WK(timed_timeout);
            uint64_t woke = gof_now_ns();
            if (woke > next_deadline) gof_stats_note_late(woke - next_deadline);
          } else {
            GOF_WK(timed_spurious);
          }
        }
        /* loop and re-check predicate */
      }
      pthread_mutex_unlock(&S.mu);
      if (exit_sched) {
        break; /* Exit scheduler loop cleanly */
      }
      continue;
    }
    atomic_store_explicit(&W->current, f, memory_order_relaxed);
    /* Update fiber affinity to this worker for locality */
    if (f) f->w_affinity = W->index;
    LOGF("[gof] switch to fiber id=%llu\n", (unsigned long long)f->id);
    atomic_fetch_add_explicit(&gof_ctx_switches, 1, memory_order_relaxed);
    /* Opt-in statistics bracket the run; begin returns 0 while off. */
    uint64_t stats_begin = gof_stats_enabled_fast() ? gof_stats_run_begin(f, W->index, S.nworkers) : 0;
    /* A context switch is not user synchronization. Queue locks and the
     * park/wake protocol provide the actual ordering; don't hide races
     * between otherwise independent fibers by adding a switch HB edge. */
#if GOF_TSAN
    __tsan_switch_to_fiber(f->tsan_fiber, __tsan_switch_to_fiber_no_sync);
    __tsan_acquire(&W->tsan_started);
#endif
    gof_ctx_swap(&W->sched_ctx, &f->ctx);
    /* Returned from fiber (yield/finish/block). Account the run before any
     * state transition below can hand f to another worker. */
    if (stats_begin) gof_stats_run_end(f, stats_begin);
    pthread_mutex_lock(&W->rq_mu);
    W->running = 0;
    pthread_mutex_unlock(&W->rq_mu);
    gof_state fstate = atomic_load_explicit(&f->state, memory_order_acquire);
    if (fstate == GOF_PARKING) {
      /* Commit the park (nostrc-q9lp0): only now, after the context switch,
       * is the fiber truly off this worker, so only now may it become
       * visible to wakers as BLOCKED. Wakers that claimed PARKING -> WOKEN
       * left the requeue to us; enqueuing a fiber we might still be
       * executing would corrupt its context. */
      /* Snapshot before publishing BLOCKED: a waker can then resume/free f
       * on another worker. The trace reports a committed, off-CPU I/O park. */
      gof_socket_t wait_fd = atomic_load_explicit(&f->wait_fd, memory_order_relaxed);
      int wait_events = atomic_load_explicit(&f->wait_events, memory_order_relaxed);
      gof_state expected = GOF_PARKING;
      if (atomic_compare_exchange_strong_explicit(&f->state, &expected, GOF_BLOCKED,
                                                  memory_order_seq_cst,
                                                  memory_order_seq_cst)) {
        /* Parked; a later waker claims BLOCKED -> RUNNABLE and enqueues. */
        if (wait_fd != GOF_INVALID_SOCKET) gof_trace_on_block(wait_fd, wait_events);
      } else {
        /* Claimed WOKEN between the announce and this commit: requeue. */
        goto requeue_woken;
      }
    } else if (fstate == GOF_WOKEN) {
      /* A waker claimed PARKING -> WOKEN before our load. We own the
       * requeue; wakers never enqueue WOKEN fibers. */
      goto requeue_woken;
    } else if (fstate == GOF_RUNNABLE) {
      LOGF("[gof] fiber %llu yielded; requeue\n", (unsigned long long)f->id);
      GOF_WK(requeue_yield);
      rq_push(f);
    } else if (fstate == GOF_FINISHED) {
      LOGF("[gof] fiber %llu cleanup\n", (unsigned long long)f->id);
      gof_stats_retire(f);
      gof_introspect_unregister(f);
      gof_stats_release(f);
#if GOF_TSAN
      /* Back on the worker's own TSan context before freeing the fiber. */
      __tsan_destroy_fiber(f->tsan_fiber);
#endif
      gof_ctx_destroy(&f->ctx);
      gof_stack_free(&f->stack);
      free(f);
      if (atomic_fetch_sub(&S.live_fibers, 1) == 1) {
        /* nostrc-e08s7: that was the last fiber. Idle workers sit in an
         * untimed pthread_cond_wait until inject work or a sleeper appears;
         * nothing else wakes them once the last fiber exits, so
         * gof_sched_run()'s join hung forever with >1 workers. */
        pthread_mutex_lock(&S.mu);
        wake_all_locked();
        pthread_mutex_unlock(&S.mu);
      }
    } else {
      /* GOF_BLOCKED should not be observable here (block/park announce
       * PARKING); treat as parked. */
      LOGF("[gof] fiber %llu blocked\n", (unsigned long long)f->id);
    }
    atomic_store_explicit(&W->current, NULL, memory_order_relaxed);
    continue;

requeue_woken:
    atomic_store_explicit(&f->state, GOF_RUNNABLE, memory_order_seq_cst);
    sleepers_cancel(f);
    LOGF("[gof] fiber %llu woken during park; requeue\n", (unsigned long long)f->id);
    GOF_WK(requeue_woken);
    rq_push(f);
    atomic_store_explicit(&W->current, NULL, memory_order_relaxed);
  }
  gof_ctx_thread_leave(&W->sched_ctx);
  pthread_setspecific(worker_key, NULL);
  return NULL;
}

/* A worker thread libgo created itself (not the caller's, which stays worker
 * 0 under gof_run): name it for tracers before it runs anything. */
static void* worker_thread_main(void *arg) {
  gof_name_thread("gof-w", ((gof_worker*)arg)->index);
  return worker_main(arg);
}

int gof_sched_nworkers(void) {
  return S.nworkers;
}

void gof_sched_run(void) {
  /* Create additional workers if configured (>1). The current thread becomes worker 0. */
  if (S.nworkers <= 0) {
    S.nworkers = 1;
    S.workers = (gof_worker*)calloc(1, sizeof(gof_worker));
  }
  /* Launch worker threads 1..n-1 (checked: a failed create must not leave
   * an indeterminate tid for the join below — nostrc-val0v) */
  int created = 1; /* worker 0 runs on this thread */
  for (int i = 1; i < S.nworkers; ++i) {
    if (pthread_create(&S.workers[i].tid, NULL, worker_thread_main, &S.workers[i]) != 0) {
      fprintf(stderr, "[gof] WARNING: failed to start worker %d; continuing with %d\n",
              i, created);
      break;
    }
    created++;
  }
  /* Run worker 0 on this thread */
  (void)pthread_setspecific(worker_key, &S.workers[0]);
  (void)worker_main(&S.workers[0]);
  /* Join remaining workers to prevent use-after-free on scheduler state */
  for (int i = 1; i < created; ++i) {
    pthread_join(S.workers[i].tid, NULL);
  }
}

void gof_sched_yield(void) {
  gof_worker *W = cur_worker();
  gof_fiber *self = W ? atomic_load_explicit(&W->current, memory_order_relaxed) : NULL;
  if (!self) return; /* not in fiber */
  /* Mark runnable and switch to scheduler; scheduler will requeue once */
  atomic_store_explicit(&self->state, GOF_RUNNABLE, memory_order_release);
  LOGF("[gof] fiber %llu yield\n", (unsigned long long)self->id);
#if GOF_TSAN
  __tsan_switch_to_fiber(atomic_load_explicit(&W->tsan_fiber, memory_order_relaxed),
                         __tsan_switch_to_fiber_no_sync);
#endif
  gof_ctx_swap(&self->ctx, &W->sched_ctx);
}

gof_fiber* gof_sched_current(void) {
  gof_worker *W = cur_worker();
  return W ? atomic_load_explicit(&W->current, memory_order_relaxed) : NULL;
}

void gof_sched_block_current(void) {
  gof_worker *W = cur_worker();
  gof_fiber *self = W ? atomic_load_explicit(&W->current, memory_order_relaxed) : NULL;
  if (!self) return;
  /* Announce the park atomically (nostrc-q9lp0). The caller published its
   * wait (channel waiter node, IO registration, ...) before calling us, so
   * a waker may already have claimed RUNNABLE->WOKEN; the announce then
   * fails and we never leave the CPU — the caller re-checks its wait. If
   * the claim lands after the announce, the worker's post-swap commit
   * observes WOKEN and requeues us. */
  gof_state expected = GOF_RUNNABLE;
  if (!atomic_compare_exchange_strong_explicit(&self->state, &expected, GOF_PARKING,
                                               memory_order_seq_cst,
                                               memory_order_seq_cst)) {
    /* WOKEN: a waker claimed us before the announce. */
    atomic_store_explicit(&self->state, GOF_RUNNABLE, memory_order_seq_cst);
    return;
  }
  /* Switch to scheduler without enqueuing */
  LOGF("[gof] fiber %llu block\n", (unsigned long long)self->id);
#if GOF_TSAN
  __tsan_switch_to_fiber(atomic_load_explicit(&W->tsan_fiber, memory_order_relaxed),
                         __tsan_switch_to_fiber_no_sync);
#endif
  gof_ctx_swap(&self->ctx, &W->sched_ctx);
}

void gof_sched_make_runnable(gof_fiber *f) {
  if (!f) return;
  /* Claim the wake through the shared protocol (nostrc-q9lp0); only a
   * BLOCKED->RUNNABLE claim enqueues here. PARKING/RUNNABLE claims are
   * requeued by the owning worker's commit / consumed by the parker. */
  int claim = fiber_wake_claim(f);
  if (claim == 0) return; /* someone else already woke this fiber */
  if (claim == 1) return; /* WOKEN: parker or its worker's commit requeues;
                           * crucially do NOT sleepers_cancel here — the
                           * fiber may already have been requeued and have
                           * registered a NEW timer entry (nostrc-q9lp0). */
  /* claim == 2 (BLOCKED -> RUNNABLE): the fiber cannot register a new
   * sleeper until we enqueue it, so cancelling its stale entry now is
   * safe and required. */
  gof_worker *W = cur_worker();
  sleepers_cancel(f);
  if (W) { rq_push_to(W, f); GOF_WK(enq_local); return; }
  /* External thread (e.g., poller): prefer to enqueue to affinity worker if any */
  if (S.affinity_enable && f && f->w_affinity >= 0 && f->w_affinity < S.nworkers) {
    gof_worker *WA = &S.workers[f->w_affinity];
    int from_poller = gof_stats_enabled_fast() && gof_sched_current_poller_index() >= 0;
    rq_push_to(WA, f);
    if (from_poller) GOF_WK(enq_poller); else GOF_WK(enq_external);
    pthread_mutex_lock(&S.mu);
    if (wake_worker_locked(WA)) {
      if (from_poller) GOF_WK(sig_poller); else GOF_WK(sig_external);
    } else if (from_poller) {
      GOF_WK(poller_target_busy);
    }
    pthread_mutex_unlock(&S.mu);
    return;
  }
  /* Otherwise, route through global inject queue and signal */
  gof_node *n = (gof_node*)malloc(sizeof(*n));
  if (!n) { fprintf(stderr, "[gof] FATAL: malloc failed in gof_sched_make_runnable\n"); abort(); }
  n->next = NULL; n->f = f;
  GOF_WK(enq_inject);
  pthread_mutex_lock(&S.mu);
  if (!S.inj_tail) { S.inj_head = S.inj_tail = n; }
  else { S.inj_tail->next = n; S.inj_tail = n; }
  if (wake_one_locked()) GOF_WK(sig_inject);
  pthread_mutex_unlock(&S.mu);
}

/* Poller enqueue. A fiber with a worker affinity goes back to that worker,
 * whichever poller saw its readiness: every poller waits on the one shared
 * set, and on Darwin each readiness wakes all of them, so the poller index
 * says nothing about where the fiber lives (nostrc-u19cz.24). Routing to the
 * poller's partition instead moved I/O fibers among workers 0..npollers-1 on
 * every readiness. The partition only places fibers without an affinity. */
void gof_sched_make_runnable_from_poller(gof_fiber *f, int poller_index) {
  if (!f) return;
  if (!S.poll_partition_enable || S.npollers <= 0 || poller_index < 0 ||
      poller_index >= S.nworkers) {
    gof_sched_make_runnable(f);
    return;
  }
  /* Claim the wake through the shared protocol (nostrc-q9lp0), exactly as
   * gof_sched_make_runnable(). */
  int claim = fiber_wake_claim(f);
  if (claim == 0) return; /* someone else already woke this fiber */
  if (claim == 1) return; /* WOKEN: see gof_sched_make_runnable */
  /* claim == 2: cancel the stale sleeper before enqueue (see above). */
  /* If called accidentally from a worker, use fast path */
  gof_worker *W = cur_worker();
  sleepers_cancel(f);
  if (W) { rq_push_to(W, f); GOF_WK(enq_local); return; }
  /* npollers <= nworkers, so poller_index is its partition's first worker. */
  int target = poller_index;
  if (S.affinity_enable && f->w_affinity >= 0 && f->w_affinity < S.nworkers)
    target = f->w_affinity;
  gof_worker *WT = &S.workers[target];
  rq_push_to(WT, f);
  GOF_WK(enq_poller);
  pthread_mutex_lock(&S.mu);
  if (wake_worker_locked(WT)) GOF_WK(sig_poller);
  else GOF_WK(poller_target_busy);
  pthread_mutex_unlock(&S.mu);
}

void gof_sched_park_until(uint64_t deadline_ns) {
  gof_worker *W = cur_worker();
  gof_fiber *self = W ? atomic_load_explicit(&W->current, memory_order_relaxed) : NULL;
  if (!self) return;
  /* Same claim-based protocol as gof_sched_block_current() (nostrc-q9lp0),
   * with the sleeper registered before the announce so the timer waker
   * participates in the claim protocol too. */
  sleepers_add(self, deadline_ns);
  gof_state expected = GOF_RUNNABLE;
  if (!atomic_compare_exchange_strong_explicit(&self->state, &expected, GOF_PARKING,
                                               memory_order_seq_cst,
                                               memory_order_seq_cst)) {
    /* WOKEN (e.g. the deadline was already past and the timer claimed us):
     * never left the CPU. */
    atomic_store_explicit(&self->state, GOF_RUNNABLE, memory_order_seq_cst);
    sleepers_cancel(self);
    return;
  }
  atomic_fetch_add_explicit(&gof_parks, 1, memory_order_relaxed);
  LOGF("[gof] fiber %llu park until %llu\n", (unsigned long long)self->id, (unsigned long long)deadline_ns);
#if GOF_TSAN
  __tsan_switch_to_fiber(atomic_load_explicit(&W->tsan_fiber, memory_order_relaxed),
                         __tsan_switch_to_fiber_no_sync);
#endif
  gof_ctx_swap(&self->ctx, &W->sched_ctx);
}

void gof_sched_unpark_ready(void) {
  sleepers_wake_ready(gof_now_ns());
}

/* Dedicated poller thread: waits for IO readiness and wakes fibers via callback path */
static void* poller_main(void* arg) {
  int idx = (int)(intptr_t)arg;
  pthread_setspecific(poller_key, (void*)((intptr_t)idx + 1));
  gof_name_thread("gof-poll", idx);
  for(;;) {
    int events = gof_netpoll_wait(-1);
    /* Callback path enqueues runnables and signals condvar */
    if (gof_stats_enabled_fast()) {
      GOF_WK(poll_returns);
      if (events > 0) gof_wk_add(GOF_WK_poll_events, (uint64_t)events);
    }
  }
  return NULL;
}

/* ── Background mode support ─────────────────────────────────────────── */

void *gof_worker_main_external(void *arg) {
  /* arg is the worker index (intptr_t) */
  int idx = (int)(intptr_t)arg;
  if (idx < 0 || idx >= S.nworkers) return NULL;
  gof_worker *W = &S.workers[idx];
  pthread_setspecific(worker_key, W);
  gof_name_thread("gof-w", idx);
  return worker_main(W);
}

void gof_sched_wake_all(void) {
  if (!S.initialized) return;
  pthread_mutex_lock(&S.mu);
  wake_all_locked();
  pthread_mutex_unlock(&S.mu);
}

int gof_sched_poll_owned(void) {
  return S.poll_owned;
}

int gof_sched_current_worker_index(void) {
  gof_worker *W = cur_worker();
  return W ? W->index : -1;
}

int gof_sched_worker_pollfd(int worker) {
#if GOF_OWNED_SETS
  if (S.poll_owned && worker >= 0 && worker < S.nworkers) return S.workers[worker].ikq.kq;
#else
  (void)worker;
#endif
  return -1;
}

/* Weak default for gof_bg_stop_requested if api.c is not linked */
int __attribute__((weak)) gof_bg_stop_requested(void) {
  return 0;
}

int __attribute__((weak)) gof_bg_running(void) {
  return 0;
}
