/* A static host beside libfipsnode.a (nostrc-n64iq.16): the host links its
 * own libgo and libnostr ahead of the archive and defines a name the
 * library uses inside (fipsd_runtime_start). The archive keeps only its API
 * global (ELF, Mach-O: localized; MinGW: renamed into "fipsnode."), so the
 * link has no duplicate definitions, the library's calls do not bind to the
 * host's copies, and a node still starts and stops. */
#include <fips/node.h>
#include "channel.h"       /* the host's libgo */
#include "nostr-event.h"   /* the host's libnostr */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <winsock2.h>
#else
#include <poll.h>
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
#define OK(x) do { int r_ = (x); if (r_) { fprintf(stderr, "%s:%d: %s -> %d (%s)\n", __FILE__, __LINE__, #x, r_, strerror(r_)); abort(); } } while (0)

/* Same name as libfipsnode's runtime start; the library must not call it. */
struct fipsd_runtime;
int fipsd_runtime_start(struct fipsd_runtime *rt);
int fipsd_runtime_start(struct fipsd_runtime *rt)
{
    (void)rt;
    fputs("libfipsnode called the host's fipsd_runtime_start\n", stderr);
    abort();
}

static void await_event(fips_node *n, fips_event_kind kind)
{
    fips_socket_t fd;
    OK(fips_node_event_fd(n, &fd));
    for (;;) {
        fips_event e;
        int r = fips_node_next_event(n, &e);
        if (r == 0 && e.kind == kind) return;
        if (r == 0) continue;
        CHECK(r == EAGAIN);
#if defined(_WIN32)
        WSAPOLLFD p = {.fd = (SOCKET)fd, .events = POLLRDNORM};
        CHECK(WSAPoll(&p, 1, 60000) == 1);
#else
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int k;
        while ((k = poll(&p, 1, 60000)) < 0 && errno == EINTR) {}
        CHECK(k == 1);
#endif
    }
}

int main(void)
{
#if defined(_WIN32)
    WSADATA wsa;
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
    /* The host's own libgo and libnostr. */
    GoChannel *ch = go_channel_create(1);
    int token = 7;
    void *got = NULL;
    CHECK(ch && go_channel_try_send(ch, &token) == 0 && go_channel_try_receive(ch, &got) == 0 && got == &token);
    go_channel_unref(ch);
    NostrEvent *ev = nostr_event_new();
    CHECK(ev);
    nostr_event_set_kind(ev, 1);
    CHECK(nostr_event_get_kind(ev) == 1);
    nostr_event_free(ev);

    /* The library's own copies run the node. */
    static const char yaml[] = "transports: {udp: {bind_addr: '127.0.0.1:0'}}\n";
    uint8_t key[32];
    memset(key, 0x77, sizeof key);
    fips_node_config *c = NULL;
    OK(fips_node_config_new(&c));
    OK(fips_node_config_set_yaml(c, yaml, 0));
    OK(fips_node_config_set_secret_key(c, key));
    OK(fips_node_config_set_workers(c, 2));
    fips_node *n = NULL;
    char error[256];
    OK(fips_node_create(c, &n, error, sizeof error));
    fips_node_config_free(c);
    OK(fips_node_start(n));
    await_event(n, FIPS_EVENT_STARTED);
    fips_node_status st;
    OK(fips_node_status_get(n, &st));
    CHECK((st.state == FIPS_NODE_RUNNING || st.state == FIPS_NODE_DEGRADED) && !strncmp(st.npub, "npub1", 5));
    OK(fips_node_stop(n, FIPS_NODE_STOP_GRACEFUL));
    await_event(n, FIPS_EVENT_STOPPED);
    fips_node_destroy(n);
    puts("libfipsnode static host with its own libgo and libnostr: ok");
    return 0;
}
