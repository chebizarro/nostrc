/* nostrc-qdoh7: errno is TLS of the OS worker, not of a fiber. libgo switches
 * fibers without a happens-before edge (sched.c), so two independent fibers
 * that run one after the other on a worker are concurrent to TSan, and any
 * instrumented errno access libgo makes on a fiber races with the errno the
 * application's fibers use. Here one worker runs fiber A, which uses errno
 * as application code does and yields, then fiber B, whose first wait on a
 * fresh descriptor arms it (epoll MOD fails ENOENT, then ADD). libgo's own errno
 * accesses must not be instrumented (io.c), so under TSan this passes only
 * when they are not. In other builds it checks the wait's outcome. */
#define _POSIX_C_SOURCE 200809L
#include "libgo/fiber.h"
#include <assert.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

static atomic_int a_done, b_result = -1;
#if !defined(_WIN32)
static atomic_int b_port; /* B's port, once it is bound */
#endif

/* As application code does before strtoul: an instrumented errno write.
 * Then A stays alive (a yield, never a finish, whose release the scheduler
 * acquires) and, once B is bound, wakes B's wait with one datagram. */
static void fiber_a(void *arg) {
    (void)arg;
    errno = 0;
    char *end;
    unsigned long v = strtoul("42", &end, 10);
    assert(v == 42 && errno == 0 && *end == 0);
#if !defined(_WIN32)
    int port;
    while ((port = atomic_load(&b_port)) == 0) gof_yield();
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd >= 0);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                             .sin_addr.s_addr = htonl(0x7f000001u) /* 127.0.0.1 */};
    assert(sendto(fd, "x", 1, 0, (struct sockaddr *)&to, sizeof to) == 1);
    close(fd);
#endif
    atomic_store(&a_done, 1);
}

/* Not synchronized with A before its wait: spawned independently, and the
 * wait has no deadline, so no timer the scheduler shares. Its first wait on
 * the fresh descriptor arms it, as the daemon's control accept does. */
static void fiber_b(void *arg) {
    (void)arg;
#if !defined(_WIN32)
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd >= 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000001u) /* 127.0.0.1 */};
    assert(bind(fd, (struct sockaddr *)&a, sizeof a) == 0);
    socklen_t len = sizeof a;
    assert(getsockname(fd, (struct sockaddr *)&a, &len) == 0);
    assert(gof_io_reset_fd(fd) == 0);
    atomic_store(&b_port, ntohs(a.sin_port));
    char byte;
    ssize_t n = gof_recvfrom(fd, &byte, 1, 0, NULL, NULL, -1);
    atomic_store(&b_result, n == 1 && byte == 'x' ? 0 : 1);
    assert(gof_io_reset_fd(fd) == 0);
    close(fd);
#else
    atomic_store(&b_result, 0);
#endif
}

int main(void) {
#if defined(_WIN32)
    (void)_putenv_s("GOF_NWORKERS", "1");
#else
    assert(setenv("GOF_NWORKERS", "1", 1) == 0);
#endif
    gof_init(0);
    assert(gof_spawn(fiber_a, NULL, 0));
    assert(gof_spawn(fiber_b, NULL, 0));
    gof_run();
    assert(atomic_load(&a_done) == 1);
    assert(atomic_load(&b_result) == 0);
    printf("worker errno: fibers A and B shared one worker without a reported race\n");
    return 0;
}
