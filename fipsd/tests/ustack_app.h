#ifndef FIPSD_TEST_USTACK_APP_H
#define FIPSD_TEST_USTACK_APP_H
/* The applications' side of the ustack tests (nostrc-n64iq.3/.4): plain
 * blocking socket calls that read the same on POSIX and Windows, and a SIGPIPE
 * tripwire. The stack must raise no SIGPIPE whatever the application does
 * (closing mid-stream included), so the tests count signals instead of
 * ignoring them; the applications' own writes avoid it the way an
 * application would (MSG_NOSIGNAL; SO_NOSIGPIPE, which the stack sets on the
 * application's end where it exists). */
#include "transport/sockos.h"
#include <signal.h>
#include <stddef.h>
#include <sys/socket.h>
#if !defined(_WIN32)
#include <sys/time.h>
#include <unistd.h>
#endif

static inline int app_close(gof_socket_t fd)
{
#if defined(_WIN32)
    return closesocket(fd) == 0 ? 0 : -1;
#else
    return close(fd);
#endif
}
static inline ssize_t app_recv(gof_socket_t fd, void *b, size_t n)
{
#if defined(_WIN32)
    return recv(fd, (char *)b, (int)n, 0);
#else
    return recv(fd, b, n, 0);
#endif
}
static inline ssize_t app_send(gof_socket_t fd, const void *b, size_t n)
{
#if defined(_WIN32)
    return send(fd, (const char *)b, (int)n, 0);
#elif defined(MSG_NOSIGNAL)
    return send(fd, b, n, MSG_NOSIGNAL);
#else
    return send(fd, b, n, 0);
#endif
}
/* errno for the last failed app_* call (WSAGetLastError mapped on Windows). */
static inline int app_errno(void) { return gof_socket_errno(); }
/* Every blocking call on fd returns within ms. */
static inline int app_bound(gof_socket_t fd, unsigned ms)
{
#if defined(_WIN32)
    DWORD tv = ms;
#else
    struct timeval tv = {.tv_sec = ms / 1000u, .tv_usec = (ms % 1000u) * 1000u};
#endif
    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const void *)&tv, sizeof tv) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const void *)&tv, sizeof tv) == 0 ? 0 : -1;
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
