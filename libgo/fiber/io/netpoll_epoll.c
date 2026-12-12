#include "netpoll.h"
#ifdef __linux__
#include <sys/epoll.h>
#include <unistd.h>
#include <errno.h>
#include <stdatomic.h>

static int epfd = -1;

/* errno belongs to the OS worker, not the TSan fiber, and sched.c switches
 * fibers without a happens-before edge, so an instrumented errno access here
 * races with the errno any other fiber on the worker uses (nostrc-qdoh7).
 * This load never suspends: no other fiber runs on the worker between the
 * failed epoll_ctl and it. Exclude only it from instrumentation, as io.c's
 * accessors do. */
__attribute__((noinline, no_sanitize("thread"))) static int netpoll_errno(void) { return errno; }
/* Written on the installing thread, read on the poller thread; plain
 * access raced under TSan (nostrc-ci). */
static _Atomic gof_netpoll_ready_cb ready_cb = NULL;

void gof_netpoll_set_ready_callback(gof_netpoll_ready_cb cb) {
  atomic_store_explicit(&ready_cb, cb, memory_order_release);
}

int gof_netpoll_init(void) {
  if (epfd != -1) return 0;
  epfd = epoll_create1(EPOLL_CLOEXEC);
  return epfd == -1 ? -1 : 0;
}

int gof_netpoll_arm(int fd, int events, uint64_t deadline_ns) {
  (void)deadline_ns;
  if (epfd == -1 && gof_netpoll_init() != 0)
    return -1;

  struct epoll_event ev = {0};
  if (events & GOF_POLL_READ)  ev.events |= EPOLLIN;
  if (events & GOF_POLL_WRITE) ev.events |= EPOLLOUT;
  ev.events |= EPOLLET | EPOLLONESHOT;
  ev.data.fd = fd;

  if (epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev) != 0) {
    if (netpoll_errno() == ENOENT)
      return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
    return -1;
  }
  return 0;
}

int gof_netpoll_wait(int timeout_ms) {
  if (epfd == -1) return -1;

  struct epoll_event evs[64];
  int n = epoll_wait(epfd, evs, 64, timeout_ms);
  gof_netpoll_ready_cb cb = atomic_load_explicit(&ready_cb, memory_order_acquire);
  for (int i = 0; i < n && cb; ++i) {
    int events = 0;
    if (evs[i].events & EPOLLIN)  events |= GOF_POLL_READ;
    if (evs[i].events & EPOLLOUT) events |= GOF_POLL_WRITE;
    if (evs[i].events & (EPOLLHUP | EPOLLERR)) events |= GOF_POLL_READ | GOF_POLL_WRITE;
    if (events) cb(evs[i].data.fd, events);
  }
  return n;
}

void gof_netpoll_close(int fd) {
  if (epfd != -1) epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
}

#endif
