/* Darwin per-worker idle wait (GOF_IDLE_WAIT=kqueue, nostrc-u19cz.21; wave 41
 * design docs/designs/libgo-scheduler-worker-pollers-2026-12-15.md, stage 1,
 * rules R1-R3).
 *
 * Each worker owns a kqueue holding two knotes:
 *   - EVFILT_USER ident 0, EV_CLEAR: the wake source. NOTE_TRIGGER latches
 *     until the owner retrieves it, so a notification sent between the
 *     worker's final idle check (under S.mu) and its kevent() call is not
 *     lost: kevent() returns at once.
 *   - EVFILT_TIMER ident 1, one-shot, NOTE_NSECONDS | NOTE_CRITICAL: the
 *     deadline. Darwin's condvar timed waits (REALTIME and relative alike)
 *     and kevent() timeouts run 25-50% of the wait late; NOTE_CRITICAL opts
 *     out of timer coalescing and measured 22-25 us late at 1 ms (design P5).
 * Only the owning worker waits on or re-arms its set; other threads only
 * trigger the wake source. Kept apart from sched.c: <sys/event.h> needs the
 * Darwin extensions, which sched.c's strict POSIX feature macros hide.
 *
 * GOF_POLL=worker (stage 2, rules R4-R5, nostrc-u19cz.18): io.c also arms
 * its fds' EVFILT_READ/EVFILT_WRITE one-shots here (any thread may register;
 * idents are fds, so they never collide with the two knotes above, whose
 * filters differ). The owner dispatches their readiness itself, from its
 * idle wait and from its busy harvests, without holding S.mu (R7). */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif
#include "sched.h"

#if defined(__APPLE__)
#include "../io/netpoll.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/event.h>
#include <unistd.h>

#define IDLE_KQ_WAKE  0 /* EVFILT_USER ident */
#define IDLE_KQ_TIMER 1 /* EVFILT_TIMER ident */

/* errno belongs to the OS worker, not the TSan fiber context the worker last
 * switched from (nostrc-qdoh7); read it without instrumentation, as
 * netpoll_epoll.c does. Nothing runs between the failed kevent and this. */
__attribute__((noinline, no_sanitize("thread"))) static int idle_kq_errno(void) { return errno; }

int gof_idle_kq_open(gof_idle_kq *q) {
  q->kq = kqueue();
  q->timer_armed = 0;
  if (q->kq < 0) return -1;
  struct kevent kev;
  EV_SET(&kev, IDLE_KQ_WAKE, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
  if (kevent(q->kq, &kev, 1, NULL, 0, NULL) != 0) {
    close(q->kq);
    q->kq = -1;
    return -1;
  }
  return 0;
}

void gof_idle_kq_trigger(gof_idle_kq *q) {
  struct kevent kev;
  EV_SET(&kev, IDLE_KQ_WAKE, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
  /* Cannot fail on a live kqueue with the knote registered at open. */
  (void)kevent(q->kq, &kev, 1, NULL, 0, NULL);
}

void gof_idle_kq_close(gof_idle_kq *q) {
  if (q->kq >= 0) close(q->kq);
  q->kq = -1;
}

int gof_idle_kq_ns_timeout(void) { return 1; }

/* Hand the fd readiness among `events` to io.c; returns how many. */
static int dispatch_fds(const struct kevent *events, int n) {
  int fds = 0;
  for (int i = 0; i < n; ++i) {
    if (events[i].flags & EV_ERROR) continue;
    int ev = events[i].filter == EVFILT_READ ? GOF_POLL_READ
           : events[i].filter == EVFILT_WRITE ? GOF_POLL_WRITE : 0;
    if (!ev) continue;
    gof_netpoll_dispatch((int)events[i].ident, ev);
    ++fds;
  }
  if (fds) gof_wk_add(GOF_WK_owned_events, (uint64_t)fds);
  return fds;
}

/* One kevent() call: (re)arms or removes the deadline timer and waits. A
 * timer left armed by a wait that ended on its wake source is deleted first,
 * together with any expiry it has queued, so it can never end a later wait. */
#define IDLE_KQ_EVENTS 64
static int idle_kq_wait(gof_idle_kq *q, uint64_t timeout_ns, const struct timespec *poll) {
  struct kevent changes[2], events[IDLE_KQ_EVENTS];
  int nchanges = 0;
  if (q->timer_armed) {
    EV_SET(&changes[nchanges++], IDLE_KQ_TIMER, EVFILT_TIMER, EV_DELETE, 0, 0, NULL);
    q->timer_armed = 0;
  }
  if (timeout_ns) {
    EV_SET(&changes[nchanges++], IDLE_KQ_TIMER, EVFILT_TIMER, EV_ADD | EV_ONESHOT,
           NOTE_NSECONDS | NOTE_CRITICAL, (int64_t)timeout_ns, NULL);
    q->timer_armed = 1;
  }
  int n = kevent(q->kq, changes, nchanges, events, IDLE_KQ_EVENTS, poll);
  if (n < 0) {
    int err = idle_kq_errno();
    if (err == EINTR) return 0; /* spurious: the caller re-checks */
    fprintf(stderr, "[gof] FATAL: idle kevent failed (errno %d)\n", err);
    abort();
  }
  int result = 0;
  for (int i = 0; i < n; ++i) {
    if (events[i].flags & EV_ERROR) continue; /* a change failed: spurious */
    if (events[i].filter == EVFILT_USER) result |= GOF_IDLE_KQ_WOKEN;
    if (events[i].filter == EVFILT_TIMER) { result |= GOF_IDLE_KQ_EXPIRED; q->timer_armed = 0; }
  }
  if (dispatch_fds(events, n)) result |= GOF_IDLE_KQ_IO;
  return result;
}

int gof_idle_kq_wait(gof_idle_kq *q, uint64_t timeout_ns) {
  return idle_kq_wait(q, timeout_ns, NULL);
}

void gof_idle_kq_consume(gof_idle_kq *q) {
  static const struct timespec zero = {0, 0};
  (void)idle_kq_wait(q, 0, &zero);
}

/* No changes: a busy worker leaves its (idle-only) deadline timer alone. A
 * stale expiry or trigger it retrieves is harmless; the wake source only
 * fires while the worker is in the idle protocol, which consumes its own. */
int gof_idle_kq_harvest(gof_idle_kq *q) {
  static const struct timespec zero = {0, 0};
  struct kevent events[IDLE_KQ_EVENTS];
  int n = kevent(q->kq, NULL, 0, events, IDLE_KQ_EVENTS, &zero);
  if (n <= 0) return 0; /* EINTR or nothing ready: the next harvest retries */
  for (int i = 0; i < n; ++i)
    if (events[i].filter == EVFILT_TIMER && !(events[i].flags & EV_ERROR)) q->timer_armed = 0;
  return dispatch_fds(events, n);
}

/* Test seam: runs on the worker between dropping S.mu and blocking. */
__attribute__((weak)) void gof_sched_idle_seam(int worker, int timed) {
  (void)worker;
  (void)timed;
}
#endif
