#ifndef LIBNOSTR_TEST_SOCKET_H
#define LIBNOSTR_TEST_SOCKET_H

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET TestSocket;
typedef int TestSocklen;
#define TEST_SOCKET_INVALID INVALID_SOCKET
#define test_socket_close closesocket
static inline int test_socket_init(void)
{
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data);
}
static inline void test_socket_cleanup(void) { WSACleanup(); }
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int TestSocket;
typedef socklen_t TestSocklen;
#define TEST_SOCKET_INVALID (-1)
#define test_socket_close close
static inline int test_socket_init(void) { return 0; }
static inline void test_socket_cleanup(void) {}
#endif

#endif
