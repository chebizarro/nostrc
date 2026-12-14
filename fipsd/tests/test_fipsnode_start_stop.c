/* fips_node_stop() during fips_node_start() (nostrc-w66or), on a copy of
 * libfipsnode's sources built with its test seams (FIPSNODE_TEST_SEAMS).
 *
 * The seam holds the starting thread after pthread_create(), before it
 * publishes the runtime thread. Meanwhile a second thread calls
 * fips_node_stop(), which must wait (the stop_waiting seam says it does), and
 * the runtime thread reports the node running (its STARTED event). Released,
 * the start returns 0 and the stop must drain the runtime and join its thread:
 * the node ends STOPPED and joined, with its STOPPED event. Before the fix the
 * stop woke on the runtime thread's report, found no thread to join and
 * returned 0 with the node still running. Every wait is on a condition or a
 * descriptor; WAIT_MS only bounds a failure. */
#define _POSIX_C_SOURCE 200809L
#include "embed/internal.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <winsock2.h>
#else
#include <poll.h>
#endif

#define WAIT_MS 60000
#define ROUNDS 20
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
#define OK(x) do { int r_ = (x); if (r_) { fprintf(stderr, "%s:%d: %s -> %d (%s)\n", __FILE__, __LINE__, #x, r_, strerror(r_)); abort(); } } while (0)

void (*fipsnode_seam_after_thread_create)(fips_node *node);
void (*fipsnode_seam_stop_waiting)(fips_node *node);

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static bool stop_waiting, stop_returned;
static int stop_result = -1;
static pthread_t stopper;

static void wait_for(bool *flag)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += WAIT_MS / 1000;
    pthread_mutex_lock(&mu);
    int r = 0;
    while (!*flag && r != ETIMEDOUT) r = pthread_cond_timedwait(&cv, &mu, &deadline);
    bool seen = *flag;
    pthread_mutex_unlock(&mu);
    CHECK(seen);
}
static void set_flag(bool *flag)
{
    pthread_mutex_lock(&mu);
    *flag = true;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
}

static bool readable(fips_socket_t fd, int timeout_ms)
{
#if defined(_WIN32)
    WSAPOLLFD p = {.fd = (SOCKET)fd, .events = POLLRDNORM};
    return WSAPoll(&p, 1, timeout_ms) > 0;
#else
    struct pollfd p = {.fd = fd, .events = POLLIN};
    int r;
    while ((r = poll(&p, 1, timeout_ms)) < 0 && errno == EINTR) {}
    return r > 0;
#endif
}
/* The next event of `kind`, waiting on the event descriptor. */
static fips_event next_event(fips_node *node, fips_event_kind kind)
{
    fips_socket_t fd;
    OK(fips_node_event_fd(node, &fd));
    for (;;) {
        fips_event e;
        int r = fips_node_next_event(node, &e);
        if (r == EAGAIN) { CHECK(readable(fd, WAIT_MS)); continue; }
        OK(r);
        if (e.kind == kind) return e;
    }
}

static void *stop_thread(void *arg)
{
    int r = fips_node_stop(arg, FIPS_NODE_STOP_GRACEFUL);
    pthread_mutex_lock(&mu);
    stop_result = r;
    stop_returned = true;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    return NULL;
}
static void on_stop_waiting(fips_node *node)
{
    (void)node;
    set_flag(&stop_waiting);
}
/* The starting thread, after pthread_create(): start the stop, see it wait,
 * and let the runtime thread report the node running before going on. */
static void on_thread_created(fips_node *node)
{
    CHECK(pthread_create(&stopper, NULL, stop_thread, node) == 0);
    wait_for(&stop_waiting);
    (void)next_event(node, FIPS_EVENT_STARTED);
    /* The runtime thread has reported; the stop still waits for the start. */
    pthread_mutex_lock(&mu);
    bool returned = stop_returned;
    pthread_mutex_unlock(&mu);
    CHECK(!returned);
}

static void log_record(void *ctx, fips_log_level level, const char *module, const char *message)
{
    (void)ctx;
    if (level <= FIPS_LOG_WARN) fprintf(stderr, "%d %s: %s\n", (int)level, module, message);
}

static fips_node *node_create(void)
{
    static const char yaml[] = "transports: {udp: {bind_addr: '127.0.0.1:0'}}\n";
    fips_node_config *c = NULL;
    OK(fips_node_config_new(&c));
    OK(fips_node_config_set_yaml(c, yaml, 0));
    uint8_t key[32];
    memset(key, 0x47, sizeof key);
    OK(fips_node_config_set_secret_key(c, key));
    OK(fips_node_config_set_log(c, log_record, NULL, FIPS_LOG_WARN));
    OK(fips_node_config_set_workers(c, 2));
    fips_node *n = NULL;
    OK(fips_node_create(c, &n, NULL, 0));
    fips_node_config_free(c);
    return n;
}

static void round_once(void)
{
    stop_waiting = stop_returned = false;
    stop_result = -1;
    fips_node *n = node_create();
    OK(fips_node_start(n));
    CHECK(pthread_join(stopper, NULL) == 0);
    CHECK(stop_returned && stop_result == 0);
    nsync_mu_lock(&n->mu);
    bool stopped = n->state == FIPS_NODE_STOPPED, joined = n->joined && n->thread_created && !n->stopping;
    nsync_mu_unlock(&n->mu);
    CHECK(stopped && joined);
    fips_node_status st;
    OK(fips_node_status_get(n, &st));
    CHECK(st.state == FIPS_NODE_STOPPED);
    CHECK(next_event(n, FIPS_EVENT_STOPPED).value == 0);
    fips_node_destroy(n);
}

int main(void)
{
#if defined(_WIN32)
    WSADATA wsa;
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
    fipsnode_seam_after_thread_create = on_thread_created;
    fipsnode_seam_stop_waiting = on_stop_waiting;
    for (int i = 0; i < ROUNDS; ++i) round_once();
#if defined(_WIN32)
    CHECK(WSACleanup() == 0);
#endif
    puts("libfipsnode start/stop race: ok");
    return 0;
}
