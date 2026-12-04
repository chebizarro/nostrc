/* A close that the libwebsockets service thread never took must still free
 * its WSI at nostr_connection_shutdown() (nostrc-wrssm; hosted grotto ASan run
 * 47284504192 leaked one in test_nip46_signed_response_admission).
 *
 * libwebsockets resolves synchronously. A lookup that fails with anything but
 * EAI_NONAME (a runner's resolver answers "wss://mock" with EAI_AGAIN) leaves
 * the client WSI with no socket, retried from a 1 s timer inside lws_service().
 * When the owner's close arrives while the service thread is inside its last
 * lws_service() call, the loop stops without taking the request, and shutdown
 * drains it. Shutdown only detached the WSI and left it to
 * lws_context_destroy(), which closes WSIs found in the fd table only: a
 * socketless one was never freed.
 *
 * This forces that order. getaddrinfo() is interposed so the dial fails with
 * EAI_AGAIN and lws's retry, on the service thread, waits until shutdown has
 * stopped the loop (the private stop hook). The close is queued in between.
 * Before the fix, LeakSanitizer reports the WSI from lws_client_connect_via_info
 * at exit (the Linux ASan builds). No sleeps decide the outcome; each wait has
 * a deadline. Symbol interposition from the executable is an ELF feature, so
 * the test is built on Linux only, where the LeakSanitizer jobs run. */
#if !defined(__linux__)
#error "test_connection_shutdown_close interposes getaddrinfo(): Linux only"
#endif
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nostr-connection.h"
#include "../src/connection-private.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
    abort(); \
} } while (0)

#define TEST_HOST "nostrc-eai-again.invalid"

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_lookups;     /* getaddrinfo() calls for TEST_HOST */
static bool g_hold;       /* the next lookup waits for g_stopped */
static bool g_held;       /* a lookup is waiting (on the service thread) */
static bool g_stopped;    /* shutdown has stopped the service loop */

int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                struct addrinfo **res) {
    if (node && strcmp(node, TEST_HOST) == 0) {
        pthread_mutex_lock(&g_mu);
        g_lookups++;
        if (g_hold) {
            g_held = true;
            pthread_cond_broadcast(&g_cv);
            while (!g_stopped) pthread_cond_wait(&g_cv, &g_mu);
        }
        pthread_mutex_unlock(&g_mu);
        return EAI_AGAIN; /* transient: lws keeps the WSI and retries */
    }
    int (*real)(const char *, const char *, const struct addrinfo *, struct addrinfo **) =
        (int (*)(const char *, const char *, const struct addrinfo *, struct addrinfo **))
            dlsym(RTLD_NEXT, "getaddrinfo");
    CHECK(real);
    return real(node, service, hints, res);
}

static void on_stop(void *data) {
    (void)data;
    pthread_mutex_lock(&g_mu);
    g_stopped = true;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

int main(void) {
    unsetenv("NOSTR_TEST_MODE"); /* the real libwebsockets path */
    nostr_connection_test_set_stop_hook(on_stop, NULL);

    /* The dial "succeeds": lws returns a WSI parked for its DNS retry. */
    NostrConnection *conn = nostr_connection_new("ws://" TEST_HOST ":9/");
    pthread_mutex_lock(&g_mu);
    CHECK(g_lookups >= 1); /* getaddrinfo() interposition is in effect */
    pthread_mutex_unlock(&g_mu);
    CHECK(conn);

    /* Hold lws's retry, which runs inside lws_service() on the service thread. */
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 10;
    pthread_mutex_lock(&g_mu);
    g_hold = true;
    while (!g_held) CHECK(pthread_cond_timedwait(&g_cv, &g_mu, &deadline) != ETIMEDOUT);
    pthread_mutex_unlock(&g_mu);

    /* The close is queued for a service thread that cannot take it before
     * shutdown stops the loop; shutdown is left to free the socketless WSI. */
    nostr_connection_release(conn);
    nostr_connection_shutdown();

    pthread_mutex_lock(&g_mu);
    CHECK(g_stopped && g_held);
    pthread_mutex_unlock(&g_mu);
    puts("test_connection_shutdown_close: OK");
    return 0;
}
