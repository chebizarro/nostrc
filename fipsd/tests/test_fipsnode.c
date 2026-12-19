/* libfipsnode through its public header only (nostrc-n64iq.7/.8). Built
 * twice: against the shared library and against the static archive.
 *
 *   api   one node in this process: configuration and identity override,
 *         one node per process (EBUSY), events through the pollable
 *         descriptor, a stream to the node's own npub (out through the
 *         userspace stack, the shim hairpins it back) accepted through the
 *         listener's descriptor with the remote npub, accept woken by
 *         close and by stop, start-once, a new node after destroy, and
 *         the state as a level: RUNNING from a start whose transport binds,
 *         DEGRADED while it cannot, then RUNNING with FIPS_EVENT_STATE;
 *         the runtime-peer calls' arguments and ENOTSUP without a Nostr
 *         rendezvous, and its health NONE (ABI 5); fips_node_peer_connect's
 *         contract (ABI 4).
 *   pair  two nodes in two processes over UDP 127.0.0.1: the child dials
 *         the parent; the parent learns the child's npub from its PEER_UP
 *         event, checks the peer status, connects by npub and exchanges
 *         1 MiB both ways; the child checks the npub its accept reports. The
 *         child says its listener is up over a loopback TCP connection to
 *         the parent. The pair also rebinds its listener with closed,
 *         established and half-closed streams on the same port. On Windows too
 *         (nostrc-n64iq.11): libgo's completion port, lwIP, the loopback TCP
 *         stream pairs. (The out-of-tree pkg-config variant is nostrc-n64iq.9.)
 *   connect  two nodes in two processes, neither configured with the other
 *         (nostrc-zgxad): the parent dials the child by npub, transport and
 *         address with fips_node_peer_connect over UDP, sees its PEER_UP, finds
 *         the peer unconfigured, connects again (live: not dialled) and
 *         exchanges a stream with it; the child checks the npub it accepts.
 *   startstop  fips_node_stop() from this thread while fips_node_start() runs
 *         on another (nostrc-w66or), repeated: the stop follows the start's
 *         first log record (the sink is synchronous, so the start is under
 *         way), and every round ends STOPPED with its STOPPED event, the
 *         runtime thread joined (the seam-driven case is
 *         FipsNodeStartStopRaceTest). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#endif
#include <fips/node.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#define POLL WSAPoll
#define CLOSE_SOCKET closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#define POLL poll
#define CLOSE_SOCKET close
#endif

#define WAIT_MS 60000
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
#define OK(x) do { int r_ = (x); if (r_) { fprintf(stderr, "%s:%d: %s -> %d (%s)\n", __FILE__, __LINE__, #x, r_, strerror(r_)); abort(); } } while (0)

static const char *who = "test";
static void log_record(void *ctx, fips_log_level level, const char *module, const char *message)
{
    (void)ctx;
    if (level <= FIPS_LOG_WARN) fprintf(stderr, "[%s] %d %s: %s\n", who, (int)level, module, message);
}

static bool readable(fips_socket_t fd, int timeout_ms)
{
#if defined(_WIN32)
    WSAPOLLFD p = {.fd = (SOCKET)fd, .events = POLLRDNORM};
#else
    struct pollfd p = {.fd = fd, .events = POLLIN};
#endif
    int r;
    while ((r = POLL(&p, 1, timeout_ms)) < 0 && errno == EINTR) {}
    return r > 0;
}

/* The next event of `kind` (and npub, when given), waiting on the event
 * descriptor; other events are skipped. */
static fips_event await_event(fips_node *node, fips_event_kind kind, const char *npub)
{
    fips_socket_t fd;
    OK(fips_node_event_fd(node, &fd));
    for (;;) {
        fips_event e;
        int r = fips_node_next_event(node, &e);
        if (r == EAGAIN) {
            if (!readable(fd, WAIT_MS)) { fprintf(stderr, "[%s] no event %d within %d ms\n", who, kind, WAIT_MS); abort(); }
            continue;
        }
        OK(r);
        if (e.kind == kind && (!npub || !strcmp(npub, e.npub))) return e;
    }
}

static int send_all(fips_socket_t fd, const uint8_t *b, size_t n)
{
    while (n) {
#if defined(_WIN32)
        int w = send((SOCKET)fd, (const char *)b, (int)(n > 65536 ? 65536 : n), 0);
#elif defined(MSG_NOSIGNAL)
        ssize_t w = send(fd, b, n, MSG_NOSIGNAL);
#else
        ssize_t w = send(fd, b, n, 0);
#endif
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        b += w; n -= (size_t)w;
    }
    return 0;
}
static long recv_some(fips_socket_t fd, uint8_t *b, size_t n)
{
    /* Wait in poll, never in recv under a timeout (macOS end-of-stream race). */
    if (!readable(fd, WAIT_MS)) return -1;
#if defined(_WIN32)
    return recv((SOCKET)fd, (char *)b, (int)n, 0);
#else
    ssize_t r;
    while ((r = recv(fd, b, n, 0)) < 0 && errno == EINTR) {}
    return (long)r;
#endif
}
static uint8_t pattern(size_t i) { return (uint8_t)((uint32_t)i * 2654435761u >> 13); }
static void shut_wr(fips_socket_t fd)
{
#if defined(_WIN32)
    CHECK(shutdown((SOCKET)fd, SD_SEND) == 0);
#else
    CHECK(shutdown(fd, SHUT_WR) == 0);
#endif
}

static fips_node_config *config_for(const char *yaml)
{
    fips_node_config *c = NULL;
    OK(fips_node_config_new(&c));
    OK(fips_node_config_set_yaml(c, yaml, 0));
    OK(fips_node_config_set_log(c, log_record, NULL, FIPS_LOG_WARN));
    OK(fips_node_config_set_workers(c, 2));
    return c;
}

static const char yaml_k1[] =
    "node: {identity: {nsec: '4444444444444444444444444444444444444444444444444444444444444444'}}\n"
    "transports: {udp: {bind_addr: '127.0.0.1:0'}}\n";
static const char yaml_nokey[] = "transports: {udp: {bind_addr: '127.0.0.1:0'}}\n";

/* npub of a configuration, from create (no start). */
static void npub_of_config(fips_node_config *c, char out[FIPS_NPUB_MAX])
{
    fips_node *n = NULL;
    OK(fips_node_create(c, &n, NULL, 0));
    fips_node_status st;
    OK(fips_node_status_get(n, &st));
    CHECK(st.state == FIPS_NODE_CREATED && !strncmp(st.npub, "npub1", 5) && st.ipv6[0] == 0xfd);
    strcpy(out, st.npub);
    fips_node_destroy(n);
}

/* A thread blocked in fips_stream_accept. start_waiter knows it is inside
 * when its own probe gets EBUSY; a waiter that hits the probe instead waits
 * for it to end. Each side parks on the other; neither spins. */
typedef struct waiter {
    fips_listener *l;
    int result;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    unsigned attempts, probes;
    bool waiting;              /* the waiter met a probe and waits for its end */
} waiter;
static void *accept_waiter(void *arg)
{
    waiter *w = arg;
    fips_socket_t fd;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        unsigned probes = w->probes;
        ++w->attempts;
        pthread_cond_broadcast(&w->cv);
        pthread_mutex_unlock(&w->mu);
        if ((w->result = fips_stream_accept(w->l, 0, &fd, NULL, NULL)) != EBUSY) return NULL;
        pthread_mutex_lock(&w->mu);
        w->waiting = true;
        while (w->probes == probes) pthread_cond_wait(&w->cv, &w->mu);
        w->waiting = false;
        pthread_mutex_unlock(&w->mu);
    }
}
/* Returns once `w`'s thread is inside fips_stream_accept on its listener. */
static void start_waiter(pthread_t *t, waiter *w)
{
    CHECK(pthread_mutex_init(&w->mu, NULL) == 0 && pthread_cond_init(&w->cv, NULL) == 0);
    CHECK(pthread_create(t, NULL, accept_waiter, w) == 0);
    pthread_mutex_lock(&w->mu);
    while (!w->attempts) pthread_cond_wait(&w->cv, &w->mu);
    pthread_mutex_unlock(&w->mu);
    for (;;) {
        /* Between the waiter's attempt and its wait the probe times out;
         * once it is waiting, the probe is refused. */
        fips_socket_t fd;
        int r = fips_stream_accept(w->l, 1, &fd, NULL, NULL);
        pthread_mutex_lock(&w->mu);
        ++w->probes;
        pthread_cond_broadcast(&w->cv);
        if (r != EBUSY && w->waiting) {
            /* It met this probe: let it go first, or the next probe may
             * meet it again. */
            unsigned attempts = w->attempts;
            while (w->attempts == attempts) pthread_cond_wait(&w->cv, &w->mu);
        }
        pthread_mutex_unlock(&w->mu);
        if (r == EBUSY) return;
        CHECK(r == ETIMEDOUT);
    }
}
static void join_waiter(pthread_t t, waiter *w, int expected)
{
    CHECK(pthread_join(t, NULL) == 0 && w->result == expected);
    pthread_cond_destroy(&w->cv);
    pthread_mutex_destroy(&w->mu);
}

/* A UDP socket holding a loopback port, so that a node's bind there is refused. */
static fips_socket_t udp_hold(unsigned *port)
{
    fips_socket_t s = (fips_socket_t)socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(s != FIPS_INVALID_SOCKET);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof a;
    CHECK(bind(s, (struct sockaddr *)&a, sizeof a) == 0 && getsockname(s, (struct sockaddr *)&a, &len) == 0);
    *port = ntohs(a.sin_port);
    return s;
}

static void scenario_api(void)
{
    CHECK(fips_node_abi_version() >= FIPS_NODE_ABI_VERSION && fips_node_version()[0]);
    char error[256];
    fips_node *n = NULL;
    /* A configuration that does not parse names the problem. */
    fips_node_config *bad = config_for("node: [unclosed\n");
    CHECK(fips_node_create(bad, &n, error, sizeof error) == EINVAL && error[0] && !n);
    fips_node_config_free(bad);
    CHECK(fips_node_create(NULL, &n, error, sizeof error) == EINVAL);

    /* The host's secret key overrides node.identity.nsec. */
    uint8_t k1[32], k2[32];
    memset(k1, 0x44, sizeof k1); memset(k2, 0x55, sizeof k2);
    char npub1[FIPS_NPUB_MAX], npub2[FIPS_NPUB_MAX], npub3[FIPS_NPUB_MAX];
    fips_node_config *c1 = config_for(yaml_k1);
    npub_of_config(c1, npub1);
    fips_node_config *c2 = config_for(yaml_k1);
    OK(fips_node_config_set_secret_key(c2, k2));
    npub_of_config(c2, npub2);
    fips_node_config *c3 = config_for(yaml_nokey);
    OK(fips_node_config_set_secret_key(c3, k1));
    npub_of_config(c3, npub3);
    CHECK(strcmp(npub1, npub2) && !strcmp(npub1, npub3));
    fips_node_config_free(c2); fips_node_config_free(c3);

    /* One node per process. */
    OK(fips_node_create(c1, &n, error, sizeof error));
    fips_node *second = NULL;
    CHECK(fips_node_create(c1, &second, NULL, 0) == EBUSY && !second);
    fips_socket_t efd;
    OK(fips_node_event_fd(n, &efd));
    CHECK(!readable(efd, 0));
    fips_listener *l = NULL;
    fips_socket_t s;
    CHECK(fips_stream_listen(n, 443, &l) == ENETDOWN);
    CHECK(fips_stream_connect(n, npub1, 443, 1000, &s) == ENETDOWN);
    fips_connect_outcome outcome = FIPS_CONNECT_PATH_CANDIDATE;
    CHECK(fips_node_peer_connect(n, npub2, "udp", "127.0.0.1:9", 0, &outcome) == ENETDOWN);

    OK(fips_node_start(n));
    CHECK(readable(efd, 0));
    /* Its one transport binds during start: healthy, not degraded (nostrc-n64iq.17). */
    fips_event e = await_event(n, FIPS_EVENT_STARTED, NULL);
    CHECK(e.value == 0);
    fips_node_status st;
    OK(fips_node_status_get(n, &st));
    CHECK(st.state == FIPS_NODE_RUNNING && !strcmp(st.npub, npub1));
    CHECK(fips_node_start(n) == EALREADY);
    fips_peer_status ps;
    CHECK(fips_node_peer_status(n, "npub1notvalid", &ps) == EINVAL);
    OK(fips_node_peer_status(n, npub2, &ps));
    CHECK(!ps.configured && !ps.link_up && !ps.session_up && !ps.route_usable && ps.ipv6[0] == 0xfd);
    /* Runtime peers (ABI 3) live in the Nostr rendezvous, which this node has
     * not (the rendezvous itself: test_fipsnode_rendezvous.c, POSIX). */
    CHECK(fips_node_peer_add(n, npub2, 0) == ENOTSUP && fips_node_peer_remove(n, npub2) == ENOTSUP);
    CHECK(fips_node_peer_add(NULL, npub2, 0) == EINVAL && fips_node_peer_remove(NULL, npub2) == EINVAL);
    CHECK(fips_node_peer_add(n, NULL, 0) == EINVAL && fips_node_peer_remove(n, NULL) == EINVAL);
    CHECK(fips_node_peer_add(n, "npub1notvalid", 0) == EINVAL && fips_node_peer_remove(n, "npub1notvalid") == EINVAL);
    CHECK(fips_node_peer_add(n, npub2, 1) == EINVAL && fips_node_peer_add(n, npub1, 0) == EINVAL);
    /* No rendezvous, no rendezvous health (ABI 5). */
    {
        fips_node_status none;
        OK(fips_node_status_get(n, &none));
        CHECK(none.rendezvous == FIPS_RENDEZVOUS_NONE && !none.relays && !none.relays_usable &&
              !none.relays_live && !none.advert_published);
    }
    /* fips_node_peer_connect (ABI 4): refusals dial nothing (the dial itself:
     * scenario_connect). */
    CHECK(fips_node_peer_connect(NULL, npub2, "udp", "127.0.0.1:9", 0, &outcome) == EINVAL);
    CHECK(fips_node_peer_connect(n, NULL, "udp", "127.0.0.1:9", 0, &outcome) == EINVAL);
    CHECK(fips_node_peer_connect(n, "npub1notvalid", "udp", "127.0.0.1:9", 0, &outcome) == EINVAL);
    CHECK(fips_node_peer_connect(n, npub1, "udp", "127.0.0.1:9", 0, &outcome) == EINVAL); /* itself */
    CHECK(fips_node_peer_connect(n, npub2, "udp", "127.0.0.1:9", 1, &outcome) == EINVAL);
    CHECK(fips_node_peer_connect(n, npub2, NULL, "127.0.0.1:9", 0, &outcome) == EINVAL);
    CHECK(fips_node_peer_connect(n, npub2, "", "127.0.0.1:9", 0, &outcome) == EINVAL);
    CHECK(fips_node_peer_connect(n, npub2, "udp", NULL, 0, &outcome) == EINVAL);
    CHECK(fips_node_peer_connect(n, npub2, "udp", "", 0, &outcome) == EINVAL);
    CHECK(fips_node_peer_connect(n, npub2, "udp", "\xff:9", 0, &outcome) == EINVAL); /* not UTF-8 */
    CHECK(fips_node_peer_connect(n, npub2, "tcp", "127.0.0.1:9", 0, &outcome) == ENODEV); /* none configured */
    CHECK(fips_node_peer_connect(n, npub2, "4242", "127.0.0.1:9", 0, &outcome) == ENODEV);
    CHECK(outcome == FIPS_CONNECT_PATH_CANDIDATE); /* untouched by a refusal */
    OK(fips_node_peer_status(n, npub2, &ps));
    CHECK(!ps.configured && !ps.link_up);

    /* A stream to the node's own npub, accepted through the listener's descriptor. */
    OK(fips_stream_listen(n, 0, &l));
    uint16_t port = fips_listener_port(l);
    CHECK(port != 0);
    fips_socket_t lfd;
    OK(fips_listener_fd(l, &lfd));
    CHECK(!readable(lfd, 0));
    fips_socket_t c;
    OK(fips_stream_connect(n, npub1, port, WAIT_MS, &c));
    CHECK(readable(lfd, WAIT_MS));
    char remote[FIPS_NPUB_MAX];
    uint8_t remote_ip[16];
    OK(fips_stream_accept(l, WAIT_MS, &s, remote, remote_ip));
    CHECK(!strcmp(remote, npub1) && !memcmp(remote_ip, st.ipv6, 16));
    CHECK(!readable(lfd, 0));
    static uint8_t buf[1 << 16];
    for (size_t i = 0; i < sizeof buf; ++i) buf[i] = pattern(i);
    CHECK(send_all(c, buf, sizeof buf) == 0);
    shut_wr(c);
    size_t got = 0;
    long r;
    uint8_t in[8192];
    while ((r = recv_some(s, in, sizeof in)) > 0) {
        for (long i = 0; i < r; ++i) CHECK(in[i] == pattern(got + (size_t)i));
        got += (size_t)r;
    }
    CHECK(r == 0 && got == sizeof buf);
    CHECK(send_all(s, (const uint8_t *)"ok", 2) == 0);
    shut_wr(s);
    char reply[4] = {0};
    CHECK(recv_some(c, (uint8_t *)reply, sizeof reply) == 2 && !memcmp(reply, "ok", 2) && recv_some(c, in, 1) == 0);
    CLOSE_SOCKET(c); CLOSE_SOCKET(s);
    OK(fips_node_status_get(n, &st));

    /* Close wakes an accept another thread waits in. */
    fips_listener *l2 = NULL;
    OK(fips_stream_listen(n, 0, &l2));
    waiter w2 = {.l = l2};
    pthread_t t2;
    start_waiter(&t2, &w2);
    fips_listener_close(l2);
    join_waiter(t2, &w2, ECANCELED);

    /* So does a stop, which also makes the listener's descriptor readable. */
    waiter w = {.l = l};
    pthread_t t;
    start_waiter(&t, &w);
    OK(fips_node_stop(n, FIPS_NODE_STOP_GRACEFUL));
    join_waiter(t, &w, ECANCELED);
    CHECK(readable(lfd, 0));
    e = await_event(n, FIPS_EVENT_STOPPED, NULL);
    CHECK(e.value == 0);
    OK(fips_node_status_get(n, &st));
    CHECK(st.state == FIPS_NODE_STOPPED);
    OK(fips_node_stop(n, FIPS_NODE_STOP_GRACEFUL));
    CHECK(fips_stream_connect(n, npub1, port, 1000, &s) == ENETDOWN);
    CHECK(fips_node_peer_connect(n, npub2, "udp", "127.0.0.1:9", 0, &outcome) == ENETDOWN);
    fips_listener_close(l);
    fips_node_destroy(n);

    /* A new node once the old one is gone, stopped immediately; destroy
     * closes the listener left open. */
    OK(fips_node_create(c1, &n, NULL, 0));
    OK(fips_node_start(n));
    OK(fips_stream_listen(n, 443, &l));
    OK(fips_node_stop(n, FIPS_NODE_STOP_IMMEDIATE));
    fips_node_destroy(n);
    fips_node_config_free(c1);

    /* A transport that cannot bind at start leaves the node DEGRADED; once it
     * binds (the watcher retries), the node is RUNNING and says so with
     * FIPS_EVENT_STATE (nostrc-n64iq.17). */
    unsigned held_port;
    fips_socket_t held = udp_hold(&held_port);
    char yaml[256];
    snprintf(yaml, sizeof yaml, "transports: {udp: {bind_addr: '127.0.0.1:%u'}}\n", held_port);
    fips_node_config *c4 = config_for(yaml);
    OK(fips_node_create(c4, &n, NULL, 0));
    fips_node_config_free(c4);
    OK(fips_node_start(n));
    e = await_event(n, FIPS_EVENT_STARTED, NULL);
    CHECK(e.value == 1);
    OK(fips_node_status_get(n, &st));
    CHECK(st.state == FIPS_NODE_DEGRADED);
    CLOSE_SOCKET(held);
    e = await_event(n, FIPS_EVENT_STATE, NULL);
    CHECK(e.value == FIPS_NODE_RUNNING);
    OK(fips_node_status_get(n, &st));
    CHECK(st.state == FIPS_NODE_RUNNING);
    OK(fips_node_stop(n, FIPS_NODE_STOP_GRACEFUL));
    OK(fips_node_status_get(n, &st));
    CHECK(st.state == FIPS_NODE_STOPPED);
    fips_node_destroy(n);
    puts("libfipsnode api: ok");
}

#define PAIR_PORT 7000
#define PAIR_BYTES (1u << 20)

static int free_udp_port(void)
{
    fips_socket_t s = (fips_socket_t)socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(s != FIPS_INVALID_SOCKET);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof a;
    CHECK(bind(s, (struct sockaddr *)&a, sizeof a) == 0 && getsockname(s, (struct sockaddr *)&a, &len) == 0);
    CLOSE_SOCKET(s);
    return ntohs(a.sin_port);
}

/* The child's "listening" signal: one byte over a loopback TCP connection
 * to the parent's listener, whose port the child gets as an argument. */
static fips_socket_t ready_listen(char port[16])
{
    fips_socket_t l = (fips_socket_t)socket(AF_INET, SOCK_STREAM, 0);
    CHECK(l != FIPS_INVALID_SOCKET);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof a;
    CHECK(bind(l, (struct sockaddr *)&a, sizeof a) == 0 && listen(l, 1) == 0 &&
          getsockname(l, (struct sockaddr *)&a, &len) == 0);
    snprintf(port, 16, "%u", (unsigned)ntohs(a.sin_port));
    return l;
}
static fips_socket_t ready_signal_open(const char *port)
{
    fips_socket_t s = (fips_socket_t)socket(AF_INET, SOCK_STREAM, 0);
    CHECK(s != FIPS_INVALID_SOCKET);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
                            .sin_port = htons((uint16_t)atoi(port))};
    CHECK(connect(s, (struct sockaddr *)&a, sizeof a) == 0 && send_all(s, (const uint8_t *)"L", 1) == 0);
    return s;
}
static void ready_signal(const char *port) { CLOSE_SOCKET(ready_signal_open(port)); }
static fips_socket_t ready_wait_open(fips_socket_t l)
{
    CHECK(readable(l, WAIT_MS));
    fips_socket_t s = (fips_socket_t)accept(l, NULL, NULL);
    CHECK(s != FIPS_INVALID_SOCKET);
    uint8_t byte = 0;
    CHECK(recv_some(s, &byte, 1) == 1 && byte == 'L');
    CLOSE_SOCKET(l);
    return s;
}
static void ready_wait(fips_socket_t l) { CLOSE_SOCKET(ready_wait_open(l)); }

static void send_byte(fips_socket_t fd, uint8_t byte) { CHECK(send_all(fd, &byte, 1) == 0); }
static void expect_byte(fips_socket_t fd, uint8_t want)
{
    uint8_t byte;
    CHECK(recv_some(fd, &byte, 1) == 1 && byte == want);
}

/* This executable again, with argv; `keep_out` is closed in the child. */
#if defined(_WIN32)
typedef HANDLE child_t;
static child_t child_spawn(char *const argv[], fips_socket_t keep_out)
{
    (void)keep_out;   /* nothing is inherited */
    char self[MAX_PATH], cmd[1024];
    DWORD n = GetModuleFileNameA(NULL, self, sizeof self);
    CHECK(n > 0 && n < sizeof self);
    size_t off = (size_t)snprintf(cmd, sizeof cmd, "\"%s\"", self);
    for (size_t i = 1; argv[i]; ++i) {   /* no argument holds a quote */
        CHECK(off < sizeof cmd);
        off += (size_t)snprintf(cmd + off, sizeof cmd - off, " \"%s\"", argv[i]);
    }
    CHECK(off < sizeof cmd);
    STARTUPINFOA si = {.cb = sizeof si};
    PROCESS_INFORMATION pi;
    CHECK(CreateProcessA(self, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi));
    CloseHandle(pi.hThread);
    return pi.hProcess;
}
static bool child_ok(child_t c)
{
    DWORD code = 1;
    bool ok = WaitForSingleObject(c, INFINITE) == WAIT_OBJECT_0 && GetExitCodeProcess(c, &code) && code == 0;
    CloseHandle(c);
    return ok;
}
#else
typedef pid_t child_t;
static child_t child_spawn(char *const argv[], fips_socket_t keep_out)
{
    extern char **environ;
    posix_spawn_file_actions_t actions;
    pid_t child;
    CHECK(posix_spawn_file_actions_init(&actions) == 0 && posix_spawn_file_actions_addclose(&actions, keep_out) == 0);
    CHECK(posix_spawn(&child, argv[0], &actions, NULL, argv, environ) == 0);
    posix_spawn_file_actions_destroy(&actions);
    return child;
}
static bool child_ok(child_t c)
{
    int status = 0;
    return waitpid(c, &status, 0) == c && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
#endif

/* The child: dials the parent, serves the echo, then exercises same-port restarts. */
static int pair_child(const char *parent_npub, const char *parent_port, const char *ready_port)
{
    who = "child";
    char yaml[1024];
    snprintf(yaml, sizeof yaml,
             "node: {identity: {nsec: '6666666666666666666666666666666666666666666666666666666666666666'}}\n"
             "transports: {udp: {bind_addr: '127.0.0.1:0'}}\n"
             "peers: [{npub: '%s', addresses: [{transport: udp, addr: '127.0.0.1:%s'}]}]\n",
             parent_npub, parent_port);
    fips_node_config *c = config_for(yaml);
    fips_node *n = NULL;
    char error[256];
    if (fips_node_create(c, &n, error, sizeof error)) { fprintf(stderr, "child: %s\n", error); return 1; }
    fips_node_config_free(c);
    OK(fips_node_start(n));
    fips_listener *l = NULL;
    OK(fips_stream_listen(n, PAIR_PORT, &l));
    /* The node dialled the parent during start; tell it the listener is up. */
    fips_socket_t sync = ready_signal_open(ready_port);
    fips_peer_status ps;
    OK(fips_node_peer_status(n, parent_npub, &ps));
    CHECK(ps.configured);
    fips_socket_t s;
    char remote[FIPS_NPUB_MAX];
    OK(fips_stream_accept(l, WAIT_MS, &s, remote, NULL));
    CHECK(!strcmp(remote, parent_npub));
    static uint8_t in[16384];
    for (size_t left = PAIR_BYTES; left;) {
        long r = recv_some(s, in, left < sizeof in ? left : sizeof in);
        CHECK(r > 0 && send_all(s, in, (size_t)r) == 0);
        left -= (size_t)r;
    }
    /* The listener side closes first, so it retains TIME_WAIT after peer EOF. */
    shut_wr(s);
    CHECK(recv_some(s, in, 1) == 0);
    CLOSE_SOCKET(s);
    fips_listener_close(l);
    OK(fips_stream_listen(n, PAIR_PORT, &l));
    send_byte(sync, 'C');

    OK(fips_stream_accept(l, WAIT_MS, &s, remote, NULL));
    CHECK(!strcmp(remote, parent_npub));
    expect_byte(s, 'a');
    fips_listener_close(l);
    OK(fips_stream_listen(n, PAIR_PORT, &l));
    fips_listener *dup = NULL;
    CHECK(fips_stream_listen(n, PAIR_PORT, &dup) == EADDRINUSE);
    /* The established stream remains bidirectional after the rebind. */
    send_byte(s, 'b');
    expect_byte(s, 'c');
    shut_wr(s);
    expect_byte(sync, 'F'); /* peer saw EOF but still has its write end open */
    fips_listener_close(l);
    OK(fips_stream_listen(n, PAIR_PORT, &l));
    send_byte(sync, 'H');

    fips_socket_t fresh;
    OK(fips_stream_accept(l, WAIT_MS, &fresh, remote, NULL));
    CHECK(!strcmp(remote, parent_npub));
    expect_byte(fresh, 'n');
    expect_byte(s, 'd'); /* old and new streams still have distinct routing */
    send_byte(fresh, 'y');
    CHECK(recv_some(s, in, 1) == 0);
    CLOSE_SOCKET(s);
    CLOSE_SOCKET(fresh);
    CLOSE_SOCKET(sync);
    fips_listener_close(l);
    fips_node_destroy(n);
    puts("libfipsnode pair child: ok");
    return 0;
}

typedef struct reader { fips_socket_t fd; size_t got; int bad; } reader;
static void *read_echo(void *arg)
{
    reader *rd = arg;
    static uint8_t in[16384];
    long r;
    while ((r = recv_some(rd->fd, in, sizeof in)) > 0) {
        for (long i = 0; i < r; ++i) if (in[i] != pattern(rd->got + (size_t)i)) rd->bad = 1;
        rd->got += (size_t)r;
    }
    if (r < 0) rd->bad = 1;
    return NULL;
}

static void scenario_pair(const char *self)
{
    who = "parent";
    int port = free_udp_port();
    char yaml[512];
    snprintf(yaml, sizeof yaml,
             "node: {identity: {nsec: '5555555555555555555555555555555555555555555555555555555555555555'}}\n"
             "transports: {udp: {bind_addr: '127.0.0.1:%d'}}\n", port);
    fips_node_config *c = config_for(yaml);
    fips_node *n = NULL;
    OK(fips_node_create(c, &n, NULL, 0));
    fips_node_config_free(c);
    fips_node_status st;
    OK(fips_node_status_get(n, &st));
    OK(fips_node_start(n));
    (void)await_event(n, FIPS_EVENT_STARTED, NULL);

    char port_arg[16], ready_arg[16];
    fips_socket_t ready = ready_listen(ready_arg);
    snprintf(port_arg, sizeof port_arg, "%d", port);
    char *argv[] = {(char *)self, "pair-child", st.npub, port_arg, ready_arg, NULL};
    child_t child = child_spawn(argv, ready);

    /* The child's npub, from the event its link raises. */
    fips_event e = await_event(n, FIPS_EVENT_PEER_UP, NULL);
    CHECK(!strncmp(e.npub, "npub1", 5) && e.ipv6[0] == 0xfd);
    char peer[FIPS_NPUB_MAX];
    strcpy(peer, e.npub);
    fips_peer_status ps;
    OK(fips_node_peer_status(n, peer, &ps));
    CHECK(!ps.configured && ps.link_up && ps.route_usable && !memcmp(ps.ipv6, e.ipv6, 16));
    OK(fips_node_status_get(n, &st));
    CHECK(st.peers >= 1);

    /* Once the child says it listens, a refused connect is a bug: no retry. */
    fips_socket_t sync = ready_wait_open(ready);
    fips_socket_t s;
    OK(fips_stream_connect(n, peer, PAIR_PORT, WAIT_MS, &s));
    reader rd = {.fd = s};
    pthread_t t;
    CHECK(pthread_create(&t, NULL, read_echo, &rd) == 0);
    static uint8_t buf[16384];
    for (size_t off = 0; off < PAIR_BYTES; off += sizeof buf) {
        for (size_t i = 0; i < sizeof buf; ++i) buf[i] = pattern(off + i);
        CHECK(send_all(s, buf, sizeof buf) == 0);
    }
    CHECK(pthread_join(t, NULL) == 0 && !rd.bad && rd.got == PAIR_BYTES);
    shut_wr(s);
    OK(fips_node_peer_status(n, peer, &ps));
    CHECK(ps.session_up && ps.route_usable);
    CLOSE_SOCKET(s);
    expect_byte(sync, 'C');

    OK(fips_stream_connect(n, peer, PAIR_PORT, WAIT_MS, &s));
    send_byte(s, 'a');
    expect_byte(s, 'b');
    send_byte(s, 'c');
    uint8_t eof;
    CHECK(recv_some(s, &eof, 1) == 0);
    send_byte(sync, 'F');
    expect_byte(sync, 'H');

    fips_socket_t fresh;
    OK(fips_stream_connect(n, peer, PAIR_PORT, WAIT_MS, &fresh));
    send_byte(fresh, 'n');
    send_byte(s, 'd');
    shut_wr(s);
    expect_byte(fresh, 'y');
    CLOSE_SOCKET(fresh);
    CLOSE_SOCKET(s);
    CLOSE_SOCKET(sync);
    CHECK(child_ok(child));
    fips_node_destroy(n);
    puts("libfipsnode pair: ok");
}

/* scenario_connect's child: a node with a UDP transport on the given port
 * (TCP is not on Windows yet) and no peers, which accepts one stream, checks
 * its npub and echoes it. */
static int connect_child(const char *udp_port, const char *ready_port, const char *parent_npub)
{
    who = "connect-child";
    char yaml[1024];
    snprintf(yaml, sizeof yaml,
             "node: {identity: {nsec: '6666666666666666666666666666666666666666666666666666666666666666'}}\n"
             "transports: {udp: {bind_addr: '127.0.0.1:%s'}}\n",
             udp_port);
    fips_node_config *c = config_for(yaml);
    fips_node *n = NULL;
    char error[256];
    if (fips_node_create(c, &n, error, sizeof error)) { fprintf(stderr, "connect-child: %s\n", error); return 1; }
    fips_node_config_free(c);
    OK(fips_node_start(n));
    fips_event e = await_event(n, FIPS_EVENT_STARTED, NULL);
    CHECK(e.value == 0); /* the transport bound */
    fips_listener *l = NULL;
    OK(fips_stream_listen(n, PAIR_PORT, &l));
    ready_signal(ready_port);
    fips_socket_t s;
    char remote[FIPS_NPUB_MAX];
    OK(fips_stream_accept(l, WAIT_MS, &s, remote, NULL));
    CHECK(!strcmp(remote, parent_npub));
    fips_peer_status ps;
    OK(fips_node_peer_status(n, parent_npub, &ps));
    CHECK(!ps.configured && ps.link_up);
    static uint8_t in[16384];
    long r;
    while ((r = recv_some(s, in, sizeof in)) > 0) CHECK(send_all(s, in, (size_t)r) == 0);
    CHECK(r == 0);
    shut_wr(s);
    CHECK(recv_some(s, in, 1) == 0);
    CLOSE_SOCKET(s);
    fips_listener_close(l);
    fips_node_destroy(n);
    puts("libfipsnode connect child: ok");
    return 0;
}

static void scenario_connect(const char *self)
{
    who = "parent";
    char child_npub[FIPS_NPUB_MAX];
    fips_node_config *cc = config_for(
        "node: {identity: {nsec: '6666666666666666666666666666666666666666666666666666666666666666'}}\n"
        "transports: {udp: {bind_addr: '127.0.0.1:0'}}\n");
    npub_of_config(cc, child_npub);
    fips_node_config_free(cc);
    fips_node_config *c = config_for(
        "node: {identity: {nsec: '5555555555555555555555555555555555555555555555555555555555555555'}}\n"
        "transports: {udp: {bind_addr: '127.0.0.1:0'}}\n");
    fips_node *n = NULL;
    OK(fips_node_create(c, &n, NULL, 0));
    fips_node_config_free(c);
    fips_node_status st;
    OK(fips_node_status_get(n, &st));
    OK(fips_node_start(n));
    (void)await_event(n, FIPS_EVENT_STARTED, NULL);

    char udp_arg[16], ready_arg[16], addr[32];
    snprintf(udp_arg, sizeof udp_arg, "%d", free_udp_port());
    fips_socket_t ready = ready_listen(ready_arg);
    char *argv[] = {(char *)self, "connect-child", udp_arg, ready_arg, st.npub, NULL};
    child_t child = child_spawn(argv, ready);
    ready_wait(ready);

    /* Neither side knows the other: this call is the only dial. */
    fips_peer_status ps;
    OK(fips_node_peer_status(n, child_npub, &ps));
    CHECK(!ps.configured && !ps.link_up);
    snprintf(addr, sizeof addr, "127.0.0.1:%s", udp_arg);
    fips_connect_outcome outcome = FIPS_CONNECT_PATH_CANDIDATE;
    OK(fips_node_peer_connect(n, child_npub, "udp", addr, 0, &outcome));
    CHECK(outcome == FIPS_CONNECT_DIALING);
    fips_event e = await_event(n, FIPS_EVENT_PEER_UP, child_npub);
    CHECK(e.ipv6[0] == 0xfd);
    OK(fips_node_peer_status(n, child_npub, &ps));
    CHECK(!ps.configured && ps.link_up && !memcmp(ps.ipv6, e.ipv6, 16));
    /* Idempotent: the link is live, so the same address dials nothing more. */
    OK(fips_node_peer_connect(n, child_npub, "udp", addr, 0, &outcome));
    CHECK(outcome == FIPS_CONNECT_PEER_LIVE);
    OK(fips_node_peer_connect(n, child_npub, "udp", addr, 0, NULL));

    fips_socket_t s;
    OK(fips_stream_connect(n, child_npub, PAIR_PORT, WAIT_MS, &s));
    reader rd = {.fd = s};
    pthread_t t;
    CHECK(pthread_create(&t, NULL, read_echo, &rd) == 0);
    static uint8_t buf[16384];
    for (size_t off = 0; off < (1u << 16); off += sizeof buf) {
        for (size_t i = 0; i < sizeof buf; ++i) buf[i] = pattern(off + i);
        CHECK(send_all(s, buf, sizeof buf) == 0);
    }
    shut_wr(s);
    CHECK(pthread_join(t, NULL) == 0 && !rd.bad && rd.got == (1u << 16));
    CLOSE_SOCKET(s);
    CHECK(child_ok(child));
    fips_node_destroy(n);
    puts("libfipsnode connect: ok");
}

/* ---- startstop (nostrc-w66or) ---- */
#define STARTSTOP_ROUNDS 40
static pthread_mutex_t ss_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ss_cv = PTHREAD_COND_INITIALIZER;
static bool ss_armed, ss_logged;
static void ss_log(void *ctx, fips_log_level level, const char *module, const char *message)
{
    log_record(ctx, level, module, message);
    pthread_mutex_lock(&ss_mu);
    if (ss_armed && !ss_logged) { ss_logged = true; pthread_cond_broadcast(&ss_cv); }
    pthread_mutex_unlock(&ss_mu);
}
typedef struct { fips_node *node; int result; } ss_start;
static void *ss_starter(void *arg)
{
    ss_start *s = arg;
    s->result = fips_node_start(s->node);
    return NULL;
}
static void scenario_startstop(void)
{
    for (unsigned i = 0; i < STARTSTOP_ROUNDS; ++i) {
        fips_node_config *c = config_for(yaml_k1);
        OK(fips_node_config_set_log(c, ss_log, NULL, FIPS_LOG_DEBUG));
        fips_node *n = NULL;
        OK(fips_node_create(c, &n, NULL, 0));
        fips_node_config_free(c);
        pthread_mutex_lock(&ss_mu);
        ss_armed = true; ss_logged = false;
        pthread_mutex_unlock(&ss_mu);
        ss_start s = {.node = n, .result = -1};
        pthread_t t;
        CHECK(pthread_create(&t, NULL, ss_starter, &s) == 0);
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += WAIT_MS / 1000;
        pthread_mutex_lock(&ss_mu);
        int r = 0;
        while (!ss_logged && r != ETIMEDOUT) r = pthread_cond_timedwait(&ss_cv, &ss_mu, &deadline);
        bool logged = ss_logged;
        ss_armed = false;
        pthread_mutex_unlock(&ss_mu);
        CHECK(logged);
        OK(fips_node_stop(n, i % 2 ? FIPS_NODE_STOP_IMMEDIATE : FIPS_NODE_STOP_GRACEFUL));
        fips_node_status st;
        OK(fips_node_status_get(n, &st));
        CHECK(st.state == FIPS_NODE_STOPPED);
        CHECK(pthread_join(t, NULL) == 0);
        OK(s.result);
        CHECK(await_event(n, FIPS_EVENT_STOPPED, NULL).value == 0);
        OK(fips_node_stop(n, FIPS_NODE_STOP_GRACEFUL));
        fips_node_destroy(n);
    }
    puts("libfipsnode startstop: ok");
}

int main(int argc, char **argv)
{
#if defined(_WIN32)
    WSADATA wsa;
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#else
    /* The library must not need the host to ignore SIGPIPE; leave it default. */
    signal(SIGPIPE, SIG_DFL);
#endif
    const char *mode = argc > 1 ? argv[1] : "api";
    if (!strcmp(mode, "api")) { scenario_api(); return 0; }
    if (!strcmp(mode, "pair")) { scenario_pair(argv[0]); return 0; }
    if (!strcmp(mode, "pair-child") && argc == 5) return pair_child(argv[2], argv[3], argv[4]);
    if (!strcmp(mode, "connect")) { scenario_connect(argv[0]); return 0; }
    if (!strcmp(mode, "connect-child") && argc == 5) return connect_child(argv[2], argv[3], argv[4]);
    if (!strcmp(mode, "startstop")) { scenario_startstop(); return 0; }
    fprintf(stderr, "usage: %s [api|pair|connect|startstop]\n", argv[0]);
    return 2;
}
