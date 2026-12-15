/* Idle wake-bracket probe (wave 27's u19cz.18 method, committed for wave 41,
 * nostrc-u19cz.23). One worker, one poller, and a plain writer thread. The
 * reader fiber gof_read()s one-byte datagrams; the writer sends datagram i
 * only after the reader's park for it committed (gof_trace_on_block) and a
 * further spacing (default 8 ms), so the worker sits idle in its condvar when
 * the byte lands. Prints JSON: each readiness window (CLOCK_MONOTONIC ns
 * before the send, after the read), the libgo threads (Linux: tid and comm),
 * and with GOF_SCHED_STATS=1 the libgo wake counters over exactly the windows.
 * fipsd/tests/perf_loopback.py --wake-bracket brackets kernel sched_wakeup
 * events with the windows on Linux; elsewhere it reports the counters. */
#if defined(__linux__)
#define _GNU_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#endif
#include "libgo/fiber.h"
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* Checked in every build type: these calls are the probe's work, so they
 * cannot sit inside assert(), which NDEBUG (Release) compiles out. */
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); abort(); } } while (0)

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int sv[2];
static int parks, reads, rounds;
static uint64_t *sent_ns, *read_ns;

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void gof_trace_on_block(gof_socket_t fd, int events) {
  (void)events;
  if (fd != sv[0]) return;
  pthread_mutex_lock(&mu);
  ++parks;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
}

static void reader(void *arg) {
  (void)arg;
  gof_set_role("reader");
  for (int i = 0; i < rounds; ++i) {
    unsigned char byte;
    ssize_t n = gof_read(sv[0], &byte, 1);
    uint64_t t = now_ns();
    if (n != 1 || byte != (unsigned char)i) { fprintf(stderr, "read %d: %zd\n", i, n); abort(); }
    pthread_mutex_lock(&mu);
    read_ns[i] = t;
    ++reads;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
  }
}

static void print_threads(void) {
  printf("\"threads\":[");
#if defined(__linux__)
  DIR *d = opendir("/proc/self/task");
  int first = 1;
  for (struct dirent *e; d && (e = readdir(d));) {
    if (e->d_name[0] == '.') continue;
    char path[sizeof "/proc/self/task//comm" + sizeof e->d_name], comm[32] = "";
    snprintf(path, sizeof(path), "/proc/self/task/%s/comm", e->d_name);
    FILE *f = fopen(path, "r");
    if (!f) continue;
    if (fgets(comm, sizeof(comm), f)) comm[strcspn(comm, "\n")] = '\0';
    fclose(f);
    printf("%s{\"tid\":%s,\"comm\":\"%s\"}", first ? "" : ",", e->d_name, comm);
    first = 0;
  }
  if (d) closedir(d);
#endif
  printf("],");
}

int main(int argc, char **argv) {
  rounds = argc > 1 ? atoi(argv[1]) : 200;
  int spacing_ms = argc > 2 ? atoi(argv[2]) : 8;
  if (rounds < 1 || rounds > 100000 || spacing_ms < 0 || spacing_ms > 1000) {
    fprintf(stderr, "usage: %s [ROUNDS [SPACING_MS]]\n", argv[0]);
    return 2;
  }
  sent_ns = calloc((size_t)rounds, sizeof(*sent_ns));
  read_ns = calloc((size_t)rounds, sizeof(*read_ns));
  CHECK(sent_ns && read_ns);
  CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
  CHECK(gof_set_nworkers(1) == 0 && gof_set_npollers(1) == 0);
  CHECK(gof_start_background(0) == 0);
  CHECK(gof_spawn(reader, NULL, 0));
  int stats = gof_sched_stats_enabled();
  for (int i = 0; i < rounds; ++i) {
    pthread_mutex_lock(&mu);
    while (parks <= i) pthread_cond_wait(&cv, &mu);
    pthread_mutex_unlock(&mu);
    struct timespec gap = {spacing_ms / 1000, (long)(spacing_ms % 1000) * 1000000L};
    while (nanosleep(&gap, &gap) != 0 && errno == EINTR) {}
    if (i == 0 && stats) gof_sched_stats_reset(); /* the window: the sends and reads only */
    unsigned char byte = (unsigned char)i;
    sent_ns[i] = now_ns();
    CHECK(write(sv[1], &byte, 1) == 1);
  }
  pthread_mutex_lock(&mu);
  while (reads < rounds) pthread_cond_wait(&cv, &mu);
  pthread_mutex_unlock(&mu);
  char *json = NULL;
  if (stats) {
    size_t need = gof_sched_stats_json(NULL, 0);
    json = malloc(need + 1);
    CHECK(json);
    gof_sched_stats_json(json, need + 1);
  }
  printf("{\"rounds\":%d,\"spacing_ms\":%d,\"parks\":%d,\"reads\":%d,", rounds, spacing_ms, parks, reads);
  print_threads();
  printf("\"windows\":[");
  for (int i = 0; i < rounds; ++i)
    printf("%s[%llu,%llu]", i ? "," : "", (unsigned long long)sent_ns[i], (unsigned long long)read_ns[i]);
  printf("],\"sched_stats\":%s}\n", json ? json : "null");
  fflush(stdout);
  free(json);
  gof_request_stop();
  gof_join_background();
  close(sv[0]);
  close(sv[1]);
  return 0;
}
