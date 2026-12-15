#ifndef LIBGO_FIBER_SCHED_SCHED_H
#define LIBGO_FIBER_SCHED_SCHED_H
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include "../context/context.h"
#include "../stack/stack.h"
#include "../include/libgo/fiber.h" /* for gof_sched_stats */

/* Clang exposes sanitizer features through __has_feature; GCC uses
 * __SANITIZE_THREAD__. Keep non-sanitized builds free of runtime references. */
#if defined(__has_feature)
# if __has_feature(thread_sanitizer)
#  define GOF_TSAN 1
# endif
#endif
#if defined(__SANITIZE_THREAD__) && !defined(GOF_TSAN)
# define GOF_TSAN 1
#endif
#ifndef GOF_TSAN
# define GOF_TSAN 0
#endif

/* Fiber lifecycle states.
 *
 * RUNNABLE  - on a run queue or executing on a worker.
 * PARKING   - the fiber announced it is about to park (CAS RUNNABLE->PARKING
 *             done) but its worker has not yet committed the park after the
 *             context switch.
 * BLOCKED   - parked; the worker committed the park after ctx_swap. A waker
 *             must CAS BLOCKED -> RUNNABLE and enqueue the fiber itself.
 * WOKEN     - a waker claimed the wake (from RUNNABLE or PARKING) without
 *             enqueueing: the parker observes WOKEN when its announce CAS
 *             fails and never leaves the CPU, or the owning worker's commit
 *             observes WOKEN and requeues the fiber.
 * FINISHED  - entry returned; the worker frees the fiber.
 *
 * Every waker (channel handoff/close, timer heap, netpoll readiness, select)
 * claims exactly one transition via fiber_wake_claim():
 *   RUNNABLE -> WOKEN   (wait published, park not announced; parker's
 *                        announce CAS then fails and it stays on-CPU)
 *   PARKING  -> WOKEN   (park announced, commit pending; worker requeues)
 *   BLOCKED  -> RUNNABLE (waker enqueues the fiber itself)
 * so no handoff can be lost and a fiber is never enqueued while its worker
 * is still executing it (nostrc-q9lp0). */
typedef enum { GOF_RUNNABLE=0, GOF_BLOCKED=1, GOF_FINISHED=2,
               GOF_PARKING=3, GOF_WOKEN=4 } gof_state;

typedef struct gof_fiber {
  uint64_t    id;
  const char *name;
  _Atomic gof_state state;
  gof_context ctx;
#if GOF_TSAN
  void       *tsan_fiber;
#endif
  gof_stack   stack;
  void      (*entry)(void*);
  void       *arg;
  int         w_affinity; /* preferred worker index for affinity (-1 if none) */
  /* Registry mutation is under io_mu; atomic metadata also permits scheduler
   * tracing across no-sync TSan contexts without ordering application data. */
  _Atomic gof_socket_t wait_fd; /* fd waited on (GOF_INVALID_SOCKET if none) */
  _Atomic int wait_events;/* GOF_POLL_READ/WRITE bitmask for current wait */
  /* Opt-in scheduler statistics (stats.c, nostrc-u19cz.23). role: interned
   * gof_set_role() index, 0 untagged. stats: allocated by the first worker to
   * run the fiber while statistics are on; written only by the worker running
   * the fiber, read by snapshots under the introspection registry lock. */
  _Atomic int role;
  _Atomic(struct gof_fiber_stats *) stats;
} gof_fiber;

void gof_register_channel_hooks(void);

void gof_sched_init(size_t default_stack_bytes);
void gof_sched_enqueue(gof_fiber *f);
void gof_sched_run(void);
void gof_sched_yield(void);

/* New helpers for cooperative blocking primitives.
 *
 * Park contract (nostrc-q9lp0): a caller must register its wait (channel
 * waiter node, IO registration, select registration, ...) and then call
 * gof_sched_block_current()/gof_sched_park_until() immediately after,
 * without yielding in between. Wakers treat GOF_RUNNABLE as "the wait is
 * published but the park is not yet announced" and claim the fiber WOKEN;
 * a yield in between would make the fiber genuinely runnable while that
 * claim is in flight, which the protocol is not designed for. */
gof_fiber* gof_sched_current(void);
void       gof_sched_block_current(void);
void       gof_sched_make_runnable(gof_fiber *f);
/* Poller-partition-aware make runnable: called from poller thread when fd ready. */
void       gof_sched_make_runnable_from_poller(gof_fiber *f, int poller_index);

/* Internal: scheduler-driven parking (used by timers/netpoll) */
void       gof_sched_park_until(uint64_t deadline_ns);
void       gof_sched_unpark_ready(void);

/* Return current poller index if called from poller thread, else -1 */
int        gof_sched_current_poller_index(void);

gof_fiber* gof_fiber_create(void (*fn)(void*), void *arg, size_t stack_bytes);

/* Internal: stats snapshot */
void gof_sched_get_stats(gof_sched_stats *out);

/* Internal: runtime configuration of work-stealing */
void gof_sched_set_steal_params(int enable, int min_live, int min_victim);
void gof_sched_get_steal_params(int *enable, int *min_live, int *min_victim);

/* Internal: runtime configuration of periodic rebalancing */
void gof_sched_set_rebalance_params(int enable, int threshold, int interval_ms);
void gof_sched_get_rebalance_params(int *enable, int *threshold, int *interval_ms);

/* Internal: configure number of netpollers. Set function is only effective before gof_sched_init. */
void gof_sched_set_npollers_preinit(int n);
void gof_sched_set_nworkers_preinit(int n);
int  gof_sched_get_npollers_value(void);

/* Internal: affinity toggle */
void gof_sched_set_affinity_enabled(int enable);
int  gof_sched_get_affinity_enabled(void);

/* Query whether the scheduler has been initialized */
int gof_sched_is_initialized(void);

/* ── Opt-in scheduler statistics (stats.c, nostrc-u19cz.23) ──────────────
 * Off by default: every site below costs one relaxed load of gof_stats_on and
 * a predictable branch. Nothing here changes a scheduling decision. */
#define GOF_WAKE_COUNTERS(X) \
  X(enq_local)          /* claim or spawn pushed onto the calling worker's own queue */ \
  X(enq_timer)          /* timer-heap scan pushed onto the scanning worker's queue */ \
  X(enq_poller)         /* poller thread pushed onto a target worker */ \
  X(enq_external)       /* plain thread (crypto completion, executor) pushed onto affinity */ \
  X(enq_inject)         /* untargeted: global inject queue */ \
  X(requeue_yield)      /* fiber yielded and was requeued */ \
  X(requeue_woken)      /* woken between park announce and commit; requeued */ \
  X(sig_poller)         /* poller -> idle worker condvar signal */ \
  X(poller_target_busy) /* poller push needed no signal: target running or already notified */ \
  X(sig_external)       /* plain thread -> idle worker targeted signal */ \
  X(sig_worker)         /* worker thread -> another idle worker, targeted (rebalance) */ \
  X(sig_inject)         /* untargeted signal for inject work */ \
  X(sig_sleepers)       /* sleepers_add signalled an idle worker */ \
  X(sig_all)            /* stop / last-fiber broadcast, per worker signalled */ \
  X(sleepers_add)       /* timed parks registered */ \
  X(sleepers_redundant) /* ...whose signal was skipped: every idle worker already due */ \
  X(idle_timed)         /* timed condvar waits entered */ \
  X(idle_untimed)       /* untimed condvar waits entered */ \
  X(timed_timeout)      /* timed wait returned at its deadline, unsignalled */ \
  X(timed_signalled)    /* timed wait returned after a signal */ \
  X(timed_spurious)     /* timed wait returned early, unsignalled */ \
  X(untimed_signalled)  \
  X(untimed_spurious)   \
  X(wasted_wakes)       /* signalled, found nothing to run, waited again */ \
  X(timed_late_ns)      /* sum over timeouts of (return time - deadline) */ \
  X(timed_late_max_ns)  /* maximum of the same */ \
  X(poll_returns)       /* poller thread returns from netpoll (kernel -> poller wakes) */ \
  X(poll_events)        /* readiness events those returns carried */
enum {
#define GOF_WK_ENUM(name) GOF_WK_##name,
  GOF_WAKE_COUNTERS(GOF_WK_ENUM)
#undef GOF_WK_ENUM
  GOF_WK_COUNT
};
extern _Atomic int gof_stats_on;
extern _Atomic uint64_t gof_wake_counters[GOF_WK_COUNT];
static inline int gof_stats_enabled_fast(void) {
  return atomic_load_explicit(&gof_stats_on, memory_order_relaxed);
}
static inline void gof_wk_add(int counter, uint64_t n) {
  if (gof_stats_enabled_fast())
    atomic_fetch_add_explicit(&gof_wake_counters[counter], n, memory_order_relaxed);
}
#define GOF_WK(name) gof_wk_add(GOF_WK_##name, 1)
/* Called only while gof_stats_enabled_fast(): bracket one run of f on worker
 * `worker` (of `nworkers`). begin returns a nonzero start time for end. */
uint64_t gof_stats_run_begin(gof_fiber *f, int worker, int nworkers);
void     gof_stats_run_end(gof_fiber *f, uint64_t begin_ns);
/* A timed idle wait returned `late_ns` after its deadline. */
void     gof_stats_note_late(uint64_t late_ns);
/* The worker is about to free f: fold its counters into its role. */
void     gof_stats_retire(gof_fiber *f);
/* ...and, once it left the registry, free its counters. */
void     gof_stats_release(gof_fiber *f);
/* Read once at scheduler init: GOF_SCHED_STATS=1 turns statistics on unless
 * gof_sched_stats_set_enabled() already chose. */
void     gof_stats_init_from_env(void);
/* debug/introspect.c: call fn for every registered fiber under the registry
 * lock, so a fiber cannot be unregistered (and freed) while fn runs. fn must
 * not take scheduler locks that a worker holds while unregistering. */
void     gof_introspect_foreach(void (*fn)(gof_fiber *f, void *user), void *user);
/* Name a libgo-created thread for tracers (gof-wN, gof-pollN). Not applied to
 * a caller's thread that becomes worker 0 under gof_run(). */
void     gof_name_thread(const char *prefix, int index);
int      gof_sched_nworkers(void);

#if defined(__APPLE__)
/* Darwin per-worker idle wait (idle_kqueue.c; GOF_IDLE_WAIT=kqueue,
 * nostrc-u19cz.21): a kqueue with a latched EVFILT_USER wake source and a
 * one-shot NOTE_CRITICAL deadline timer. Only the owning worker waits on or
 * re-arms it; any thread may trigger it. */
typedef struct {
  int kq;
  int timer_armed; /* owner only: the deadline timer may still be queued */
} gof_idle_kq;
enum { GOF_IDLE_KQ_WOKEN = 1, GOF_IDLE_KQ_EXPIRED = 2 };
int  gof_idle_kq_open(gof_idle_kq *q);
void gof_idle_kq_trigger(gof_idle_kq *q);
/* Block until the wake source fires or timeout_ns passes (0: untimed);
 * returns GOF_IDLE_KQ_* bits (0: spurious). */
int  gof_idle_kq_wait(gof_idle_kq *q, uint64_t timeout_ns);
/* Retrieve a trigger that latched after the last wait returned. */
void gof_idle_kq_consume(gof_idle_kq *q);
/* Test seam (weak no-op): on the worker, after it dropped S.mu for a kqueue
 * idle wait and before it blocks. */
void gof_sched_idle_seam(int worker, int timed);
#endif

/* Background mode: externally callable worker loop for pthread_create */
void *gof_worker_main_external(void *arg);

/* Wake all idle workers (used during shutdown / stop request) */
void gof_sched_wake_all(void);

/* Check if background stop has been requested (provided by api.c) */
int gof_bg_stop_requested(void);
int gof_bg_running(void);

#endif /* LIBGO_FIBER_SCHED_SCHED_H */
