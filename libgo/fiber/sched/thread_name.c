/* Names for the threads libgo creates (nostrc-u19cz.23), so tracers such as
 * perf sched_wakeup filters, top -H and sample can tell workers from pollers.
 * Kept apart from sched.c: the setname prototypes need _GNU_SOURCE (glibc)
 * or the Darwin extensions, which sched.c's strict POSIX feature macros hide. */
#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif
#include "sched.h"
#include <pthread.h>
#include <stdio.h>

void gof_name_thread(const char *prefix, int index) {
#if defined(__linux__) || defined(__APPLE__)
  char name[16]; /* Linux comm: 15 bytes plus NUL */
  snprintf(name, sizeof(name), "%s%d", prefix, index);
#if defined(__linux__)
  (void)pthread_setname_np(pthread_self(), name);
#else
  (void)pthread_setname_np(name);
#endif
#else
  (void)prefix;
  (void)index;
#endif
}
