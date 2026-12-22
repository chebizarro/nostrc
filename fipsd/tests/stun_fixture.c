#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "stun_fixture.h"
#include "transport/udp/io.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void *serve(void *arg)
{
    stun_fixture *f = arg; unsigned received = 0;
    for (;;) {
#if !defined(_WIN32)
        struct pollfd wait[] = {{f->fd, POLLIN, 0}, {f->stop[0], POLLIN, 0}};
        assert(poll(wait, 2, -1) > 0); if (wait[1].revents) break;
#endif
        struct sockaddr_in from; socklen_t len = sizeof from; uint8_t bytes[64];
        ssize_t n = recvfrom(f->fd, (char *)bytes, sizeof bytes, 0, (struct sockaddr *)&from, &len);
#if defined(_WIN32)
        if (fixture_udp_woken(f->fd, &from, (int)n)) break;
#endif
        if (f->hairpin && n == 24 && !memcmp(bytes, "NPTC", 4)) {
            (void)go_channel_try_send(f->hairpin, f);
            continue;
        }
        assert(n == 20 && bytes[0] == 0 && bytes[1] == 1);
        stun_request *r = calloc(1, sizeof *r); assert(r);
        fipsd_udp_endpoint ep = {.len = len}; memcpy(&ep.address, &from, len);
        assert(fipsd_udp_endpoint_addr(&ep, &r->source)); memcpy(r->request, bytes, 20);
        assert(!go_channel_try_send(f->requests, r));
        if (++received <= f->drop || f->blackhole) continue;
        uint8_t reply[32] = {0}; memcpy(reply, bytes, 20); reply[0] = 1; reply[3] = 12;
        reply[21] = 0x20; reply[23] = 8; reply[25] = 1;
        /* Both mapped endpoints are the same dead end in shared-NAT mode. */
        uint16_t mapped_port = from.sin_port;
        if (f->hairpin) {
            struct sockaddr_in listener; socklen_t listener_len = sizeof listener;
            assert(!getsockname(f->fd, (struct sockaddr *)&listener, &listener_len));
            mapped_port = listener.sin_port;
        }
        uint16_t port = ntohs(mapped_port) ^ 0x2112; reply[26] = (uint8_t)(port >> 8); reply[27] = (uint8_t)port;
        const uint8_t *ip = (const uint8_t *)&from.sin_addr;
        for (size_t i = 0; i < 4; ++i) reply[28 + i] = ip[i] ^ bytes[4 + i];
        assert(sendto(f->fd, (const char *)reply, sizeof reply, 0, (struct sockaddr *)&from, len) == sizeof reply);
    }
    return NULL;
}
static void start(stun_fixture *f, unsigned drop, bool blackhole, bool shared_nat)
{
    *f = (stun_fixture){.drop = drop, .blackhole = blackhole};
    f->requests = go_channel_create(64); assert(f->requests);
    if (shared_nat) { f->hairpin = go_channel_create(1); assert(f->hairpin); }
#if defined(_WIN32)
    WSADATA wsa; assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#else
    assert(!pipe(f->stop));
#endif
    f->fd = socket(AF_INET, SOCK_DGRAM, 0); assert(f->fd != FIXTURE_INVALID_SOCKET);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(!bind(f->fd, (struct sockaddr *)&a, sizeof a)); socklen_t len = sizeof a;
    assert(!getsockname(f->fd, (struct sockaddr *)&a, &len));
    snprintf(f->url, sizeof f->url, "stun:127.0.0.1:%u", ntohs(a.sin_port));
    assert(fips_transport_addr_from_string(f->url + 5, strlen(f->url + 5), &f->address) == FIPS_OK);
    assert(!pthread_create(&f->thread, NULL, serve, f));
}
void stun_fixture_start(stun_fixture *f, unsigned drop, bool blackhole)
{ start(f, drop, blackhole, false); }
void stun_fixture_start_shared_nat(stun_fixture *f)
{ start(f, 0, false, true); }
void stun_fixture_stop(stun_fixture *f)
{
#if defined(_WIN32)
    assert(fixture_udp_wake(f->fd));
#else
    assert(write(f->stop[1], "x", 1) == 1);
#endif
    assert(!pthread_join(f->thread, NULL));
    fixture_socket_close(f->fd);
#if defined(_WIN32)
    assert(WSACleanup() == 0);
#else
    close(f->stop[0]); close(f->stop[1]);
#endif
    if (f->hairpin) go_channel_unref(f->hairpin);
    void *p; while (!go_channel_try_receive(f->requests, &p)) free(p); go_channel_unref(f->requests);
}
