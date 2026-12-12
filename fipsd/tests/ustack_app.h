#ifndef FIPSD_TEST_USTACK_APP_H
#define FIPSD_TEST_USTACK_APP_H
/* The applications' side of the ustack tests (nostrc-n64iq.3/.4/.5): socket
 * calls that block up to APP_WAIT_MS and read the same on POSIX and Windows,
 * and a SIGPIPE tripwire. The stack must raise no SIGPIPE whatever the application does
 * (closing mid-stream included), so the tests count signals instead of
 * ignoring them; the applications' own writes avoid it the way an
 * application would (MSG_NOSIGNAL; SO_NOSIGPIPE, which the stack sets on the
 * application's end where it exists). */
#include "transport/sockos.h"
#include <signal.h>
#include <stddef.h>
#include <sys/socket.h>
#if !defined(_WIN32)
#include <errno.h>
#include <poll.h>
#include <unistd.h>
#endif

/* The bound on every app_recv/app_send wait. On POSIX the calls wait in
 * poll() and then do not block: on macOS a recv() blocked under SO_RCVTIMEO
 * can miss an end of stream the peer signals meanwhile and sleep out the
 * whole timeout with the EOF readable (a kernel race, reproduced on macOS 27
 * with a bare socketpair; see ustack.h), so the tests never block in a socket
 * call under a timeout. Windows keeps SO_RCVTIMEO/SO_SNDTIMEO (app_bound). */
#define APP_WAIT_MS 60000u

static inline int app_close(gof_socket_t fd)
{
#if defined(_WIN32)
    return closesocket(fd) == 0 ? 0 : -1;
#else
    return close(fd);
#endif
}
#if !defined(_WIN32)
/* Ready for `events` within APP_WAIT_MS: 0, or -1 with errno EAGAIN at the
 * bound (as SO_RCVTIMEO would report it). */
static inline int app_wait(gof_socket_t fd, short events)
{
    struct pollfd p = {.fd = fd, .events = events};
    int r;
    while ((r = poll(&p, 1, (int)APP_WAIT_MS)) < 0 && errno == EINTR) {}
    if (r == 0) errno = EAGAIN;
    return r > 0 ? 0 : -1;
}
#endif
static inline ssize_t app_recv(gof_socket_t fd, void *b, size_t n)
{
#if defined(_WIN32)
    return recv(fd, (char *)b, (int)n, 0);
#else
    for (;;) {
        if (app_wait(fd, POLLIN) != 0) return -1;
        ssize_t r = recv(fd, b, n, MSG_DONTWAIT);
        if (r >= 0 || errno != EAGAIN) return r;
    }
#endif
}
static inline ssize_t app_send(gof_socket_t fd, const void *b, size_t n)
{
#if defined(_WIN32)
    return send(fd, (const char *)b, (int)n, 0);
#else
#ifdef MSG_NOSIGNAL
    const int flags = MSG_DONTWAIT | MSG_NOSIGNAL;
#else
    const int flags = MSG_DONTWAIT;   /* SO_NOSIGPIPE on the application's end */
#endif
    for (;;) {
        if (app_wait(fd, POLLOUT) != 0) return -1;
        ssize_t r = send(fd, b, n, flags);
        if (r >= 0 || errno != EAGAIN) return r;
    }
#endif
}
/* errno for the last failed app_* call (WSAGetLastError mapped on Windows). */
static inline int app_errno(void) { return gof_socket_errno(); }
/* Every app_recv/app_send on fd returns within APP_WAIT_MS. */
static inline int app_bound(gof_socket_t fd)
{
#if defined(_WIN32)
    DWORD tv = APP_WAIT_MS;
    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const void *)&tv, sizeof tv) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const void *)&tv, sizeof tv) == 0 ? 0 : -1;
#else
    (void)fd;   /* app_wait() bounds each call */
    return 0;
#endif
}
static volatile sig_atomic_t app_sigpipes;
#ifdef SIGPIPE
static void app_on_sigpipe(int sig) { (void)sig; app_sigpipes = app_sigpipes + 1; }
#endif
static inline void app_watch_sigpipe(void)
{
#ifdef SIGPIPE
    signal(SIGPIPE, app_on_sigpipe);
#endif
}
#endif
