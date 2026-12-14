#ifndef FIPSD_RENDEZVOUS_TEST_SOCKET_H
#define FIPSD_RENDEZVOUS_TEST_SOCKET_H

#include <stdbool.h>
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET fixture_socket;
#define FIXTURE_INVALID_SOCKET INVALID_SOCKET
#define fixture_socket_close closesocket
#define fixture_poll WSAPoll
#define FIXTURE_POLLIN POLLRDNORM
#else
#include <arpa/inet.h>
#include <poll.h>
#include <unistd.h>
typedef int fixture_socket;
#define FIXTURE_INVALID_SOCKET (-1)
#define fixture_socket_close close
#define fixture_poll poll
#define FIXTURE_POLLIN POLLIN
#endif

#if defined(_WIN32)
/* The STUN fixture binds loopback only. Send a short wake datagram from its
 * own socket, avoiding a pipe (unusable with WSAPoll) or a receive timeout. */
static inline bool fixture_udp_wake(fixture_socket fd)
{
    struct sockaddr_in local;
    socklen_t len = sizeof local;
    return getsockname(fd, (struct sockaddr *)&local, &len) == 0 &&
           sendto(fd, "x", 1, 0, (struct sockaddr *)&local, len) == 1;
}
static inline bool fixture_udp_woken(fixture_socket fd, const struct sockaddr_in *from, int bytes)
{
    struct sockaddr_in local;
    socklen_t len = sizeof local;
    return bytes == 1 && getsockname(fd, (struct sockaddr *)&local, &len) == 0 &&
           from->sin_port == local.sin_port && from->sin_addr.s_addr == local.sin_addr.s_addr;
}
#endif
#endif
