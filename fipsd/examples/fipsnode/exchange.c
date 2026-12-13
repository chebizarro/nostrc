/* fipsnode-exchange: a FIPS node embedded in an ordinary, unprivileged
 * process with libfipsnode (<fips/node.h>), exchanging a payload with another
 * node over a stream. Run it twice to have two processes talk over the mesh.
 *
 *   fipsnode-exchange [options] listen PORT
 *   fipsnode-exchange [options] connect NPUB PORT
 *
 *   --bind ADDR:PORT        the node's UDP transport address (default 127.0.0.1:0)
 *   --peer NPUB@ADDR:PORT   a peer to link to over UDP; the program waits until
 *                           the route to it is usable before going on
 *   --bytes N               bytes each end sends (default 1048576)
 *   --timeout SECONDS       give up after this long (default 60)
 *
 * `listen` accepts one stream on PORT, `connect` opens one to PORT on the node
 * NPUB. Then both ends send N bytes and read the other's N bytes until end of
 * stream, at the same time, from one poll() loop that also watches the node's
 * event descriptor (on Windows the same loop, over select(): see below). A
 * sender's payload is derived from its npub (payload_* below), so checking
 * the bytes against the remote npub the library reports also checks who sent
 * them.
 *
 * Standard output carries one line per step, for scripts (diagnostics go to
 * standard error; the exit status is 0 on success):
 *   node NPUB IPV6           the node runs: its identity and fd00::/8 address
 *   ready NPUB IPV6 PORT     listening (and the --peer route is usable)
 *   accepted NPUB            a stream arrived from NPUB (listen)
 *   connected NPUB           the stream to NPUB is open (connect)
 *   received NPUB BYTES      the peer's payload arrived intact
 *   done
 * (On Windows the lines end in \r\n. A line can reach a pipe in pieces: a
 * reader acts on complete lines.)
 *
 * Two processes on one host:
 *   $ fipsnode-exchange --bind 127.0.0.1:9100 listen 7000
 *   node npub1xyz... fd8f:...
 *   ready npub1xyz... fd8f:... 7000
 *   $ fipsnode-exchange --peer npub1xyz...@127.0.0.1:9100 connect npub1xyz... 7000
 *
 * Build: see README.md (pkg-config libfipsnode or libfipsnode-static). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#include <fips/node.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 /* macOS: the library sets SO_NOSIGPIPE on the descriptors it returns */
#endif

/* ---- the calls that differ between POSIX and Windows ----
 * The descriptors are sockets on both (a SOCKET on Windows). */
#if defined(_WIN32)
typedef unsigned long nfds_t;
#define SHUT_WR SD_SEND
static long long now_ms(void) { return (long long)GetTickCount64(); }
static int set_nonblocking(fips_socket_t s) { u_long on = 1; return ioctlsocket(s, FIONBIO, &on) ? -1 : 0; }
static void close_socket(fips_socket_t s) { closesocket(s); }
/* The last socket call's error as an errno value. */
static int socket_errno(void)
{
    switch (WSAGetLastError()) {
    case WSAEWOULDBLOCK: return EWOULDBLOCK;
    case WSAEINTR: return EINTR;
    case WSAECONNRESET: return ECONNRESET;
    case WSAECONNABORTED: return ECONNABORTED;
    case WSAENOTCONN: return ENOTCONN;
    case WSAESHUTDOWN: return EPIPE;
    case WSAENOBUFS: return ENOBUFS;
    case WSAEINVAL: return EINVAL;
    default: return EIO;
    }
}
/* poll() for Windows, over select() rather than WSAPoll(): WSAPoll() reports
 * POLLHUP as soon as the peer shuts down its side, whatever was asked for, so
 * an end still waiting for POLLOUT after its peer finished would spin.
 * select() calls a socket writable only once a send can proceed. */
static int poll(struct pollfd *fds, nfds_t n, int timeout_ms)
{
    fd_set in, out, err;
    FD_ZERO(&in); FD_ZERO(&out); FD_ZERO(&err);
    for (nfds_t i = 0; i < n; ++i) {
        if (fds[i].events & POLLIN) FD_SET(fds[i].fd, &in);
        if (fds[i].events & POLLOUT) FD_SET(fds[i].fd, &out);
        FD_SET(fds[i].fd, &err);
    }
    struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = timeout_ms % 1000 * 1000};
    if (select(0, &in, &out, &err, &tv) == SOCKET_ERROR) return -1;
    int ready = 0;
    for (nfds_t i = 0; i < n; ++i) {
        fds[i].revents = (short)((FD_ISSET(fds[i].fd, &in) ? POLLIN : 0) | (FD_ISSET(fds[i].fd, &out) ? POLLOUT : 0) |
                                 (FD_ISSET(fds[i].fd, &err) ? POLLERR : 0));
        if (fds[i].revents) ++ready;
    }
    return ready;
}
#else
static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static int set_nonblocking(int s) { return fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK); }
static void close_socket(int s) { close(s); }
static int socket_errno(void) { return errno; }
#endif

/* ---- the payload: xorshift32 seeded with the FNV-1a hash of the sender's npub ---- */
typedef struct payload { uint32_t x; } payload;
static void payload_init(payload *p, const char *npub)
{
    uint32_t h = 2166136261u;
    for (const char *c = npub; *c; ++c) h = (h ^ (uint8_t)*c) * 16777619u;
    p->x = h ? h : 1;
}
static uint8_t payload_next(payload *p)
{
    uint32_t x = p->x;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    p->x = x;
    return (uint8_t)(x >> 24);
}

/* ---- one deadline for the whole run ---- */
static long long deadline_ms;
/* What is left of it, at least 1 ms (0 means "no bound" to the library). */
static unsigned left_ms(void)
{
    long long left = deadline_ms - now_ms();
    return left < 1 ? 1u : left > INT_MAX ? (unsigned)INT_MAX : (unsigned)left;
}
/* poll() until the deadline: >0 ready, 0 or an errno value when not. */
static int wait_fds(struct pollfd *fds, nfds_t n)
{
    for (;;) {
        if (now_ms() >= deadline_ms) return ETIMEDOUT;
        int r = poll(fds, n, (int)left_ms());
        if (r > 0) return 0;
        if (r < 0 && (r = socket_errno()) != EINTR) return r;
    }
}

/* ---- the node's log and events ---- */
static void log_record(void *ctx, fips_log_level level, const char *module, const char *message)
{
    static const char *const names[] = {"error", "warn", "info", "debug", "trace"};
    (void)ctx;
    fprintf(stderr, "fipsnode %s %s: %s\n", names[level], module, message);
}

/* Takes every queued event. Events are hints (the status calls tell the
 * state); this program only reports them. false once the node has stopped. */
static bool drain_events(fips_node *node)
{
    static const char *const names[] = {"?", "started", "stopped", "peer-up", "peer-down", "session-up",
                                        "session-down", "path-mtu", "handshake-failed", "overflow", "state"};
    bool running = true;
    fips_event e;
    while (fips_node_next_event(node, &e) == 0) {
        const char *name = (unsigned)e.kind < sizeof names / sizeof *names ? names[e.kind] : "?";
        fprintf(stderr, "event %s %s %u\n", name, e.npub[0] ? e.npub : "-", (unsigned)e.value);
        if (e.kind == FIPS_EVENT_STOPPED) running = false;
    }
    return running;
}

/* Waits until a stream to `npub` can flow, re-reading its status after each
 * batch of events. The event descriptor is level-triggered, so an event that
 * lands between the status read and poll() still wakes it. */
static int await_route(fips_node *node, fips_socket_t efd, const char *npub)
{
    for (;;) {
        fips_peer_status ps;
        int r = fips_node_peer_status(node, npub, &ps);
        if (r) return r;
        if (ps.route_usable) return 0;
        struct pollfd p = {.fd = efd, .events = POLLIN};
        if ((r = wait_fds(&p, 1))) return r;
        if (!drain_events(node)) return ENETDOWN;
    }
}

/* Waits for one inbound stream: the listener's descriptor is readable while a
 * connection waits (or once the node stopped: accept then says ECANCELED). */
static int await_accept(fips_node *node, fips_socket_t efd, fips_listener *l, fips_socket_t *s,
                        char npub[FIPS_NPUB_MAX])
{
    fips_socket_t lfd;
    int r = fips_listener_fd(l, &lfd);
    while (!r) {
        struct pollfd p[2] = {{.fd = efd, .events = POLLIN}, {.fd = lfd, .events = POLLIN}};
        if ((r = wait_fds(p, 2))) break;
        if (p[0].revents && !drain_events(node)) return ENETDOWN;
        if (p[1].revents) return fips_stream_accept(l, left_ms(), s, npub, NULL);
    }
    return r;
}

/* Sends our payload and checks the peer's, both at once, on a non-blocking
 * stream: neither end can fill its buffers waiting for the other to read. */
static int exchange(fips_node *node, fips_socket_t efd, fips_socket_t s, const char *self, const char *peer,
                    unsigned long long bytes, unsigned long long *got)
{
    if (set_nonblocking(s) < 0) return socket_errno();
    payload tx, rx;
    payload_init(&tx, self);
    payload_init(&rx, peer);
    char out[16384], in[16384];
    size_t out_len = 0, out_off = 0;
    unsigned long long unsent = bytes;
    bool sent = false, eof = false;
    *got = 0;
    while (!sent || !eof) {
        if (!sent && out_off == out_len) {
            if (!unsent) {
                if (shutdown(s, SHUT_WR) < 0) return socket_errno(); /* FIN after the last byte */
                sent = true;
                continue;
            }
            out_len = unsent < sizeof out ? (size_t)unsent : sizeof out;
            for (size_t i = 0; i < out_len; ++i) out[i] = (char)payload_next(&tx);
            out_off = 0;
            unsent -= out_len;
        }
        struct pollfd p[2] = {{.fd = efd, .events = POLLIN},
                              {.fd = s, .events = (short)((eof ? 0 : POLLIN) | (sent ? 0 : POLLOUT))}};
        int r = wait_fds(p, 2);
        if (r) return r;
        if (p[0].revents && !drain_events(node)) return ENETDOWN;
        if (!eof && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = recv(s, in, sizeof in, 0);
            int e = n < 0 ? socket_errno() : 0;
            if (n == 0) eof = true;
            else if (n < 0 && e != EAGAIN && e != EWOULDBLOCK && e != EINTR) return e;
            for (ssize_t i = 0; i < n; ++i)
                if (*got + (unsigned long long)i >= bytes || (uint8_t)in[i] != payload_next(&rx)) return EBADMSG;
            if (n > 0) *got += (unsigned long long)n;
        }
        if (!sent && (p[1].revents & (POLLOUT | POLLHUP | POLLERR))) {
            ssize_t n = send(s, out + out_off, out_len - out_off, MSG_NOSIGNAL);
            int e = n < 0 ? socket_errno() : 0;
            if (n > 0) out_off += (size_t)n;
            else if (n < 0 && e != EAGAIN && e != EWOULDBLOCK && e != EINTR) return e;
        }
    }
    return *got == bytes ? 0 : EBADMSG;
}

static int usage(void)
{
    fputs("usage: fipsnode-exchange [--bind ADDR:PORT] [--peer NPUB@ADDR:PORT] [--bytes N] [--timeout SECONDS]\n"
          "                         listen PORT | connect NPUB PORT\n", stderr);
    return 2;
}
/* Values go into single-quoted YAML scalars: refuse what would end one. */
static bool plain(const char *s) { return s && *s && !strpbrk(s, "'\n\r"); }

int main(int argc, char **argv)
{
    const char *bind = "127.0.0.1:0", *peer = NULL, *target = NULL;
    unsigned long long bytes = 1u << 20;
    long timeout_s = 60, port = 0;
    int i = 1;
    for (; i + 1 < argc && argv[i][0] == '-'; i += 2) {
        if (!strcmp(argv[i], "--bind")) bind = argv[i + 1];
        else if (!strcmp(argv[i], "--peer")) peer = argv[i + 1];
        else if (!strcmp(argv[i], "--bytes")) bytes = strtoull(argv[i + 1], NULL, 10);
        else if (!strcmp(argv[i], "--timeout")) timeout_s = strtol(argv[i + 1], NULL, 10);
        else return usage();
    }
    bool listening = i + 2 == argc && !strcmp(argv[i], "listen");
    if (!listening && !(i + 3 == argc && !strcmp(argv[i], "connect"))) return usage();
    if (!listening) target = argv[i + 1];
    port = strtol(argv[argc - 1], NULL, 10);
    char peer_npub[FIPS_NPUB_MAX] = "";
    const char *peer_addr = peer ? strchr(peer, '@') : NULL;
    if (peer && (!peer_addr || (size_t)(peer_addr - peer) >= sizeof peer_npub)) return usage();
    if (peer) memcpy(peer_npub, peer, (size_t)(peer_addr++ - peer));
    if (port < 1 || port > 65535 || timeout_s < 1 || !plain(bind) || (peer && (!plain(peer_npub) || !plain(peer_addr))))
        return usage();
    /* A line per step, out as it happens. Windows' C runtime has no line
     * buffering (_IOLBF is full buffering there), so stdout is unbuffered
     * there; as on any pipe, a reader acts on complete lines. Winsock must be
     * started before this program's own socket calls. */
#if defined(_WIN32)
    setvbuf(stdout, NULL, _IONBF, 0);
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) return 1;
#else
    setvbuf(stdout, NULL, _IOLBF, 0);
#endif
    deadline_ms = now_ms() + timeout_s * 1000;

    /* 1. The node's configuration: fipsd's YAML, in memory. No identity is
     *    given, so the node makes a fresh one (fips_node_config_set_secret_key
     *    keeps one across runs). */
    char yaml[1024];
    int len = snprintf(yaml, sizeof yaml, "transports:\n  udp: {bind_addr: '%s'}\n", bind);
    if (peer)
        len += snprintf(yaml + len, sizeof yaml - (size_t)len,
                        "peers:\n  - npub: '%s'\n    addresses: [{transport: udp, addr: '%s'}]\n", peer_npub, peer_addr);
    if (len >= (int)sizeof yaml) return usage();
    fips_node_config *config = NULL;
    fips_node *node = NULL;
    fips_listener *listener = NULL;
    fips_socket_t efd = FIPS_INVALID_SOCKET, s = FIPS_INVALID_SOCKET;
    char error[256] = "", remote[FIPS_NPUB_MAX] = "", ip[INET6_ADDRSTRLEN] = "";
    unsigned long long got = 0;
    const char *step = "configure";
    int r = fips_node_config_new(&config);
    if (!r) r = fips_node_config_set_yaml(config, yaml, 0);
    if (!r) r = fips_node_config_set_log(config, log_record, NULL, FIPS_LOG_WARN);

    /* 2. Create and start it. The event descriptor exists from create. */
    if (!r && (r = fips_node_create(config, &node, error, sizeof error))) step = "create";
    fips_node_config_free(config);
    if (!r && !(r = fips_node_event_fd(node, &efd)) && (r = fips_node_start(node))) step = "start";
    fips_node_status st = {0};
    if (!r && !(r = fips_node_status_get(node, &st))) {
        inet_ntop(AF_INET6, st.ipv6, ip, sizeof ip);
        printf("node %s %s\n", st.npub, ip);
    }

    /* 3. Listen first, so nothing that arrives once the peer is linked is
     *    refused; then wait for the peer's route. */
    if (!r && listening && (r = fips_stream_listen(node, (uint16_t)port, &listener))) step = "listen";
    if (!r && peer && (r = await_route(node, efd, peer_npub))) step = "wait for the peer's route";
    if (!r && listening) {
        printf("ready %s %s %ld\n", st.npub, ip, port);
        if ((r = await_accept(node, efd, listener, &s, remote))) step = "accept";
        else if (!remote[0]) { r = EACCES; step = "name the remote node"; }
        else printf("accepted %s\n", remote);
    } else if (!r) {
        /* Blocks up to the timeout (a GUI host would call it off its main loop). */
        if ((r = fips_stream_connect(node, target, (uint16_t)port, left_ms(), &s))) step = "connect";
        else { snprintf(remote, sizeof remote, "%s", target); printf("connected %s\n", remote); }
    }

    /* 4. Exchange the payloads. */
    if (!r && (r = exchange(node, efd, s, st.npub, remote, bytes, &got))) step = "exchange";
    if (!r) printf("received %s %llu\n", remote, got);

    /* 5. Close, stop (graceful: what was written is delivered first), destroy. */
    if (s != FIPS_INVALID_SOCKET) close_socket(s);
    fips_listener_close(listener);
    if (node) {
        fips_node_stop(node, FIPS_NODE_STOP_GRACEFUL);
        drain_events(node);
        fips_node_destroy(node);
    }
    if (r) {
        fprintf(stderr, "fipsnode-exchange: %s: %s%s%s", step, strerror(r), error[0] ? ": " : "", error);
        if (got) fprintf(stderr, " (%llu bytes received)", got);
        fputc('\n', stderr);
        return 1;
    }
    puts("done");
    return 0;
}
