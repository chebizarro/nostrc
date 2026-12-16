/* Linux per-worker poll set (GOF_POLL=worker, nostrc-u19cz.18; wave 41 design
 * docs/designs/libgo-scheduler-worker-pollers-2026-12-15.md, stage 2, rules
 * R1, R2, R4, R5). Darwin's counterpart is idle_kqueue.c.
 *
 * Each worker owns an epoll set holding:
 *   - an eventfd wake source, level-triggered: a trigger stays readable
 *     until the owner reads it, so a notification sent between the worker's
 *     final idle check (under S.mu) and its epoll_pwait2() is not lost;
 *   - io.c's fd one-shots (EPOLLET | EPOLLONESHOT, data.fd), armed on the set
 *     of the worker whose fiber waits (R4).
 * The idle wait blocks in the set with the earliest sleeper deadline as an
 * epoll_pwait2() ns timeout (kernel 5.11+, glibc 2.35+); without it the
 * timeout falls back to epoll_wait() ms, rounded up, and sched.c records the
 * rounded deadline so sleepers_add's skip stays correct. The owner dispatches
 * fd readiness itself without holding S.mu (R7). */
#if defined(__linux__)
#define _GNU_SOURCE 1
#endif
#include "sched.h"

#if defined(__linux__)
#include "../io/netpoll.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define WAKE_TAG UINT64_MAX /* data.u64 of the wake source; fds use data.fd */
#define IDLE_EP_EVENTS 64

#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 35))
#define HAVE_EPOLL_PWAIT2 1
#elif defined(SYS_epoll_pwait2)
#define HAVE_EPOLL_PWAIT2 1
static int epoll_pwait2(int ep, struct epoll_event *evs, int max, const struct timespec *ts,
                        const void *sigmask) {
  return (int)syscall(SYS_epoll_pwait2, ep, evs, max, ts, sigmask, (size_t)0);
}
#else
#define HAVE_EPOLL_PWAIT2 0
#endif

/* -1 unknown, 0 ENOSYS (ms fallback), 1 epoll_pwait2 works. Probed once by
 * the first gof_idle_kq_open (init, before any worker runs). */
static _Atomic int ns_timeout = -1;

/* errno belongs to the OS worker, not the TSan fiber context the worker last
 * switched from (nostrc-qdoh7); read it without instrumentation, as
 * netpoll_epoll.c does. Nothing runs between the failed call and this. */
__attribute__((noinline, no_sanitize("thread"))) static int idle_ep_errno(void) { return errno; }

int gof_idle_kq_ns_timeout(void) { return atomic_load_explicit(&ns_timeout, memory_order_relaxed) == 1; }

static void probe_pwait2(int ep) {
  if (atomic_load_explicit(&ns_timeout, memory_order_relaxed) >= 0) return;
  int ok = 0;
#if HAVE_EPOLL_PWAIT2
  struct epoll_event ev;
  struct timespec zero = {0, 0};
  ok = epoll_pwait2(ep, &ev, 1, &zero, NULL) >= 0 || idle_ep_errno() != ENOSYS;
#else
  (void)ep;
#endif
  atomic_store_explicit(&ns_timeout, ok, memory_order_relaxed);
}

int gof_idle_kq_open(gof_idle_kq *q) {
  q->kq = epoll_create1(EPOLL_CLOEXEC);
  q->efd = -1;
  if (q->kq < 0) return -1;
  q->efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  struct epoll_event ev = {0};
  ev.events = EPOLLIN; /* level-triggered: the latch */
  ev.data.u64 = WAKE_TAG;
  if (q->efd < 0 || epoll_ctl(q->kq, EPOLL_CTL_ADD, q->efd, &ev) != 0) {
    gof_idle_kq_close(q);
    return -1;
  }
  probe_pwait2(q->kq);
  return 0;
}

void gof_idle_kq_close(gof_idle_kq *q) {
  if (q->efd >= 0) close(q->efd);
  if (q->kq >= 0) close(q->kq);
  q->efd = q->kq = -1;
}

void gof_idle_kq_trigger(gof_idle_kq *q) {
  uint64_t one = 1;
  /* Only EAGAIN (counter at its maximum) can fail: it is already readable. */
  (void)!write(q->efd, &one, sizeof one);
}

void gof_idle_kq_consume(gof_idle_kq *q) {
  uint64_t v;
  (void)!read(q->efd, &v, sizeof v); /* EAGAIN: nothing latched */
}

/* Dispatch the fd readiness among evs; returns how many; *woken when the
 * wake source was among them (already reset). */
static int dispatch(gof_idle_kq *q, const struct epoll_event *evs, int n, int *woken) {
  int fds = 0;
  for (int i = 0; i < n; ++i) {
    if (evs[i].data.u64 == WAKE_TAG) {
      gof_idle_kq_consume(q);
      if (woken) *woken = 1;
      continue;
    }
    int events = 0;
    if (evs[i].events & EPOLLIN)  events |= GOF_POLL_READ;
    if (evs[i].events & EPOLLOUT) events |= GOF_POLL_WRITE;
    if (evs[i].events & (EPOLLHUP | EPOLLERR)) events |= GOF_POLL_READ | GOF_POLL_WRITE;
    if (!events) continue;
    gof_netpoll_dispatch(evs[i].data.fd, events);
    ++fds;
  }
  if (fds) gof_wk_add(GOF_WK_owned_events, (uint64_t)fds);
  return fds;
}

int gof_idle_kq_wait(gof_idle_kq *q, uint64_t timeout_ns) {
  struct epoll_event evs[IDLE_EP_EVENTS];
  int n;
#if HAVE_EPOLL_PWAIT2
  if (gof_idle_kq_ns_timeout()) {
    struct timespec ts = {(time_t)(timeout_ns / 1000000000ull), (long)(timeout_ns % 1000000000ull)};
    n = epoll_pwait2(q->kq, evs, IDLE_EP_EVENTS, timeout_ns ? &ts : NULL, NULL);
  } else
#endif
  {
    int ms = -1;
    if (timeout_ns) {
      uint64_t up = (timeout_ns + 999999ull) / 1000000ull;
      ms = up > (uint64_t)INT32_MAX ? INT32_MAX : (int)up;
    }
    n = epoll_wait(q->kq, evs, IDLE_EP_EVENTS, ms);
  }
  if (n < 0) {
    int err = idle_ep_errno();
    if (err == EINTR) return 0; /* spurious: the caller re-checks */
    fprintf(stderr, "[gof] FATAL: idle epoll wait failed (errno %d)\n", err);
    abort();
  }
  if (n == 0) return timeout_ns ? GOF_IDLE_KQ_EXPIRED : 0;
  int woken = 0;
  int result = dispatch(q, evs, n, &woken) ? GOF_IDLE_KQ_IO : 0;
  if (woken) result |= GOF_IDLE_KQ_WOKEN;
  return result;
}

int gof_idle_kq_harvest(gof_idle_kq *q) {
  struct epoll_event evs[IDLE_EP_EVENTS];
  int n = epoll_wait(q->kq, evs, IDLE_EP_EVENTS, 0);
  if (n <= 0) return 0; /* EINTR or nothing ready: the next harvest retries */
  return dispatch(q, evs, n, NULL);
}

/* Test seam: runs on the worker between dropping S.mu and blocking. */
__attribute__((weak)) void gof_sched_idle_seam(int worker, int timed) {
  (void)worker;
  (void)timed;
}
#endif
