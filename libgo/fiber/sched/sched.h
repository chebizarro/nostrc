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

/* Background mode: externally callable worker loop for pthread_create */
void *gof_worker_main_external(void *arg);

/* Wake all idle workers (used during shutdown / stop request) */
void gof_sched_wake_all(void);

/* Check if background stop has been requested (provided by api.c) */
int gof_bg_stop_requested(void);
int gof_bg_running(void);

#endif /* LIBGO_FIBER_SCHED_SCHED_H */
