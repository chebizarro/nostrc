#ifndef NOSTRC_TEST_LOOPBACK_H
#define NOSTRC_TEST_LOOPBACK_H

#include "../../libnostr/tests/test_socket.h"

#include <string.h>
#include <strings.h>
#ifndef _WIN32
#include <arpa/inet.h>
#endif

/* header includes its leading CRLF; the returned pointer starts there. */
static inline char *nostrc_test_find_header(char *request, const char *header)
{
    size_t length = strlen(header);
    for (char *line = strstr(request, "\r\n"); line; line = strstr(line + 2, "\r\n")) {
        if (line[2] == '\r' || line[2] == '\0')
            break;
        if (strncasecmp(line, header, length) == 0)
            return line;
    }
    return NULL;
}

/* Wake a blocking accept after publishing the stop flag. The owner keeps
 * the listener open until its worker has exited. */
static inline int nostrc_test_wake_listener(unsigned short port)
{
    TestSocket client = socket(AF_INET, SOCK_STREAM, 0);
    if (client == TEST_SOCKET_INVALID)
        return -1;
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    if (inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) != 1) {
        test_socket_close(client);
        return -1;
    }
    address.sin_port = htons(port);
    int result = connect(client, (struct sockaddr *)&address, sizeof address);
    test_socket_close(client);
    return result;
}

#endif
