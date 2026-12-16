#include "netpoll.h"
#ifdef __APPLE__
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>

static int kq = -1;
/* Written on the thread that installs it (first IO wait) and read on the
 * poller thread; plain access raced under TSan (nostrc-ci). */
static _Atomic gof_netpoll_ready_cb ready_cb = NULL;

void gof_netpoll_set_ready_callback(gof_netpoll_ready_cb cb) {
  atomic_store_explicit(&ready_cb, cb, memory_order_release);
}

int gof_netpoll_init(void) {
  if (kq != -1) return 0;
  kq = kqueue();
  return kq == -1 ? -1 : 0;
}

/* Re-adding an existing one-shot knote updates it (the filter's touch
 * re-evaluates it), so a plain arm after a low-water one clears NOTE_LOWAT. */
static int arm_in(int set, int fd, int events, int64_t write_lowat) {
  struct kevent kev[2];
  int n = 0;
  if (events & GOF_POLL_READ)
    EV_SET(&kev[n++], fd, EVFILT_READ, EV_ADD | EV_ENABLE | EV_ONESHOT, 0, 0, NULL);
  if (events & GOF_POLL_WRITE)
    EV_SET(&kev[n++], fd, EVFILT_WRITE, EV_ADD | EV_ENABLE | EV_ONESHOT,
           write_lowat > 0 ? NOTE_LOWAT : 0, write_lowat > 0 ? (intptr_t)write_lowat : 0, NULL);
  if (n == 0) return 0;

  return kevent(set, kev, n, NULL, 0, NULL);
}

static int arm(int fd, int events, int64_t write_lowat) {
  if (kq == -1 && gof_netpoll_init() != 0)
    return -1;
  return arm_in(kq, fd, events, write_lowat);
}

int gof_netpoll_arm_in(int set, int fd, int events, int64_t write_lowat) {
  return arm_in(set, fd, events, write_lowat);
}

/* Both filters, one change each: a failed EV_DELETE (ENOENT: never armed on
 * this set, or removed when the descriptor closed) must not skip the other. */
void gof_netpoll_forget_in(int set, int fd) {
  struct kevent kev;
  EV_SET(&kev, fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
  (void)kevent(set, &kev, 1, NULL, 0, NULL);
  EV_SET(&kev, fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
  (void)kevent(set, &kev, 1, NULL, 0, NULL);
}

void gof_netpoll_dispatch(int fd, int events) {
  gof_netpoll_ready_cb cb = atomic_load_explicit(&ready_cb, memory_order_acquire);
  if (cb && events) cb(fd, events);
}

int gof_netpoll_arm(int fd, int events, uint64_t deadline_ns) {
  (void)deadline_ns;
  return arm(fd, events, 0);
}

int gof_netpoll_arm_lowat(int fd, int events, int64_t write_lowat) {
  return arm(fd, events, write_lowat);
}

int gof_netpoll_wait(int timeout_ms) {
  if (kq == -1) return -1;

  struct kevent kevs[64];
  struct timespec ts;
  struct timespec *tsp = NULL;
  if (timeout_ms >= 0) {
    ts.tv_sec  = timeout_ms / 1000;
    ts.tv_nsec = (timeout_ms % 1000) * 1000000;
    tsp = &ts;
  }

  int n = kevent(kq, NULL, 0, kevs, 64, tsp);
  gof_netpoll_ready_cb cb = atomic_load_explicit(&ready_cb, memory_order_acquire);
  for (int i = 0; i < n && cb; ++i) {
    int events = 0;
    if (kevs[i].filter == EVFILT_READ)  events |= GOF_POLL_READ;
    if (kevs[i].filter == EVFILT_WRITE) events |= GOF_POLL_WRITE;
    if (events) cb((int)kevs[i].ident, events);
  }
  return n;
}

void gof_netpoll_close(int fd) {
  if (kq == -1) return;
  gof_netpoll_forget_in(kq, fd);
}

#elif !defined(__linux__) && !defined(_WIN32)
/* Fallback stubs when neither epoll nor IOCP applies (non-Apple, non-Linux, non-Windows). */
int  gof_netpoll_init(void) { return 0; }
int  gof_netpoll_arm(int fd, int events, uint64_t deadline_ns) { (void)fd; (void)events; (void)deadline_ns; return 0; }
int  gof_netpoll_wait(int timeout_ms) { (void)timeout_ms; return 0; }
void gof_netpoll_close(int fd) { (void)fd; }
void gof_netpoll_set_ready_callback(gof_netpoll_ready_cb cb) { (void)cb; }
int  gof_netpoll_arm_in(int set, int fd, int events, int64_t write_lowat) {
  (void)set; (void)fd; (void)events; (void)write_lowat; return 0;
}
void gof_netpoll_forget_in(int set, int fd) { (void)set; (void)fd; }
void gof_netpoll_dispatch(int fd, int events) { (void)fd; (void)events; }
#endif
