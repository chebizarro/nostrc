/* libfipsnode runtime peers (nostrc-5ectc) through the public header, against
 * the shared library and the static archive.
 *
 * Three processes, each embedding one node with
 * node.rendezvous.nostr.policy: configured_only and no peers in its YAML,
 * meet on the in-process relay fixture (never a public relay) with a
 * loopback STUN responder; every UDP endpoint is advertised as "nat", so
 * every link is made by a traversal offer the other side must answer.
 *   - A (this process) and B each add the other at run time: they link.
 *   - B restarts with the same key while A still has it added, and adds A
 *     again: they link again as promptly as the first time (nostrc-89qiv;
 *     A's handed-off traversal session with B's key used to swallow both
 *     its own new attempt and B's fresh offer, so B waited out its 120 s
 *     answer window).
 *   - The rendezvous's health (nostrc-edu77, ABI 5): A reports UP, with its
 *     relay usable and live and its advert published, by FIPS_EVENT_RENDEZVOUS
 *     and fips_node_status; before that, a node whose only relay's NIP-11
 *     document lacks NIP-40 reports FAILED and is DEGRADED, and
 *     fips_node_peer_add fails with ENETDOWN.
 *   - C adds A, which never adds C: A refuses C's offer (its log says so).
 *   - A removes B: the link stays up (as upstream's update_peers); B then
 *     restarts with the same key and adds A again: A refuses its offer.
 * The children take commands over a loopback TCP connection to the parent.
 * Every wait is on an event, a log record or a socket; WAIT_MS only bounds a
 * failure. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include <fips/node.h>
#include "nostr_relay_fixture.h"
#include "rendezvous_test_socket.h"
#include <errno.h>
#include <pthread.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Bounds a failure only. It is shorter than the 120 s answer window a
 * swallowed offer waits out, so a same-key restart that is not re-linked
 * by its own advert and offer fails here (nostrc-89qiv). */
#define WAIT_MS 60000
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "[%s] %s:%d: check failed: %s\n", who, __FILE__, __LINE__, #x); abort(); } } while (0)
#define OK(x) do { int r_ = (x); if (r_) { fprintf(stderr, "[%s] %s:%d: %s -> %d (%s)\n", who, __FILE__, __LINE__, #x, r_, strerror(r_)); abort(); } } while (0)

static const char *who = "parent";

/* ---- refusals in this node's log ---- */
#define REFUSED "refused sender="
static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t log_cv = PTHREAD_COND_INITIALIZER;
static char refused[16][FIPS_NPUB_MAX];
static size_t refused_count;

static void log_record(void *ctx, fips_log_level level, const char *module, const char *message)
{
    (void)ctx;
    if (level <= FIPS_LOG_WARN) fprintf(stderr, "[%s] %d %s: %s\n", who, (int)level, module, message);
    const char *at = strcmp(module, "nostr") ? NULL : strstr(message, REFUSED);
    if (!at) return;
    at += strlen(REFUSED);
    size_t n = strcspn(at, " ");
    pthread_mutex_lock(&log_mu);
    if (n < FIPS_NPUB_MAX && refused_count < sizeof refused / sizeof refused[0]) {
        memcpy(refused[refused_count], at, n);
        refused[refused_count++][n] = 0;
        pthread_cond_broadcast(&log_cv);
    }
    pthread_mutex_unlock(&log_mu);
}
static void refusals_clear(void)
{
    pthread_mutex_lock(&log_mu);
    refused_count = 0;
    pthread_mutex_unlock(&log_mu);
}
static bool refused_locked(const char *npub)
{
    for (size_t i = 0; i < refused_count; ++i) if (!strcmp(refused[i], npub)) return true;
    return false;
}
/* Parks until this node's log has refused an offer from `npub`. */
static void await_refusal(const char *npub)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += WAIT_MS / 1000;
    pthread_mutex_lock(&log_mu);
    int r = 0;
    while (!refused_locked(npub) && r != ETIMEDOUT) r = pthread_cond_timedwait(&log_cv, &log_mu, &deadline);
    bool seen = refused_locked(npub);
    pthread_mutex_unlock(&log_mu);
    if (!seen) fprintf(stderr, "[%s] no refused offer from %s within %d ms\n", who, npub, WAIT_MS);
    CHECK(seen);
}

static long elapsed_ms(const struct timespec *since)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long)((now.tv_sec - since->tv_sec) * 1000 + (now.tv_nsec - since->tv_nsec) / 1000000);
}

/* ---- sockets ---- */
static bool readable(fixture_socket fd, int timeout_ms)
{
    struct pollfd p = {.fd = fd, .events = FIXTURE_POLLIN};
    int r;
#if defined(_WIN32)
    r = fixture_poll(&p, 1, timeout_ms);
#else
    while ((r = fixture_poll(&p, 1, timeout_ms)) < 0 && errno == EINTR) {}
#endif
    return r > 0;
}
static void send_line(fixture_socket fd, const char *line)
{
    int n = (int)strlen(line);
    CHECK(send(fd, line, n, 0) == (ssize_t)n && send(fd, "\n", 1, 0) == 1);
}
/* One line, without its newline; one byte at a time so nothing is read past it. */
static void recv_line(fixture_socket fd, char *out, size_t cap)
{
    size_t n = 0;
    for (;;) {
        CHECK(readable(fd, WAIT_MS));
        char c;
        ssize_t r = recv(fd, &c, 1, 0);
        if (r < 0 && errno == EINTR) continue;
        CHECK(r == 1);
        if (c == '\n') break;
        CHECK(n + 1 < cap);
        out[n++] = c;
    }
    out[n] = 0;
}
static void expect_line(fixture_socket fd, const char *want)
{
    char line[128];
    recv_line(fd, line, sizeof line);
    if (strcmp(line, want)) fprintf(stderr, "[%s] got '%s', want '%s'\n", who, line, want);
    CHECK(!strcmp(line, want));
}
static fixture_socket tcp_listen(uint16_t *port)
{
    fixture_socket l = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof a;
    CHECK(l != FIXTURE_INVALID_SOCKET && bind(l, (struct sockaddr *)&a, sizeof a) == 0 && listen(l, 4) == 0 &&
          getsockname(l, (struct sockaddr *)&a, &len) == 0);
    *port = ntohs(a.sin_port);
    return l;
}
static fixture_socket tcp_connect(const char *port)
{
    fixture_socket s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
                            .sin_port = htons((uint16_t)atoi(port))};
    CHECK(s != FIXTURE_INVALID_SOCKET && connect(s, (struct sockaddr *)&a, sizeof a) == 0);
    return s;
}

/* ---- a loopback STUN responder: XOR-MAPPED-ADDRESS = the request's source ---- */
typedef struct {
    fixture_socket fd;
#if !defined(_WIN32)
    int stop[2];
#endif
    pthread_t thread; char url[64];
} stun_server;
static void *stun_serve(void *arg)
{
    stun_server *s = arg;
    for (;;) {
#if !defined(_WIN32)
        struct pollfd wait[] = {{s->fd, POLLIN, 0}, {s->stop[0], POLLIN, 0}};
        if (poll(wait, 2, -1) < 0) { CHECK(errno == EINTR); continue; }
        if (wait[1].revents) break;
#endif
        struct sockaddr_in from;
        socklen_t len = sizeof from;
        uint8_t req[64];
        ssize_t n = recvfrom(s->fd, (char *)req, sizeof req, 0, (struct sockaddr *)&from, &len);
#if defined(_WIN32)
        if (fixture_udp_woken(s->fd, &from, (int)n)) break;
#endif
        if (n != 20 || req[0] != 0 || req[1] != 1) continue;
        uint8_t reply[32] = {0};
        memcpy(reply, req, 20);
        reply[0] = 1; reply[3] = 12;                  /* Binding success, 12 bytes of attributes */
        reply[21] = 0x20; reply[23] = 8; reply[25] = 1; /* XOR-MAPPED-ADDRESS, IPv4 */
        uint16_t port = ntohs(from.sin_port) ^ 0x2112;
        reply[26] = (uint8_t)(port >> 8); reply[27] = (uint8_t)port;
        const uint8_t *ip = (const uint8_t *)&from.sin_addr;
        for (size_t i = 0; i < 4; ++i) reply[28 + i] = ip[i] ^ req[4 + i];
        (void)sendto(s->fd, (const char *)reply, sizeof reply, 0, (struct sockaddr *)&from, len);
    }
    return NULL;
}
static void stun_start(stun_server *s)
{
    s->fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof a;
    CHECK(s->fd != FIXTURE_INVALID_SOCKET && bind(s->fd, (struct sockaddr *)&a, sizeof a) == 0 &&
          getsockname(s->fd, (struct sockaddr *)&a, &len) == 0);
#if !defined(_WIN32)
    CHECK(pipe(s->stop) == 0);
#endif
    snprintf(s->url, sizeof s->url, "stun:127.0.0.1:%u", (unsigned)ntohs(a.sin_port));
    CHECK(pthread_create(&s->thread, NULL, stun_serve, s) == 0);
}
static void stun_stop(stun_server *s)
{
#if defined(_WIN32)
    CHECK(fixture_udp_wake(s->fd));
#else
    close(s->stop[1]);
#endif
    CHECK(pthread_join(s->thread, NULL) == 0);
#if !defined(_WIN32)
    close(s->stop[0]);
#endif
    fixture_socket_close(s->fd);
}

/* ---- nodes ---- */
static fips_node *node_start(const char *relay, const char *stun, uint8_t key_byte, size_t cache)
{
    char yaml[1024];
    snprintf(yaml, sizeof yaml,
             "node:\n"
             "  rendezvous:\n"
             "    nostr:\n"
             "      enabled: true\n"
             "      policy: configured_only\n"
             "      advertise: true\n"
             "      advert_relays: ['%s']\n"
             "      dm_relays: ['%s']\n"
             "      stun_servers: ['%s']\n"
             "      share_local_candidates: false\n"
             "      startup_sweep_delay_secs: 0\n"
             "      advert_cache_max_entries: %zu\n"
             "transports: {udp: {bind_addr: '127.0.0.1:0', advertise_on_nostr: true}}\n",
             relay, relay, stun, cache);
    fips_node_config *c = NULL;
    OK(fips_node_config_new(&c));
    OK(fips_node_config_set_yaml(c, yaml, 0));
    uint8_t key[32];
    memset(key, key_byte, sizeof key);
    OK(fips_node_config_set_secret_key(c, key));
    OK(fips_node_config_set_log(c, log_record, NULL, FIPS_LOG_DEBUG));
    OK(fips_node_config_set_workers(c, 2));
    fips_node *n = NULL;
    char error[256];
    int r = fips_node_create(c, &n, error, sizeof error);
    if (r) fprintf(stderr, "[%s] create: %s\n", who, error);
    OK(r);
    fips_node_config_free(c);
    return n;
}
static void npub_of(fips_node *n, char out[FIPS_NPUB_MAX])
{
    fips_node_status st;
    OK(fips_node_status_get(n, &st));
    CHECK(!strncmp(st.npub, "npub1", 5));
    strcpy(out, st.npub);
}
/* The next event of `kind` for `npub`, waiting on the event descriptor. */
static void await_event(fips_node *node, fips_event_kind kind, const char *npub)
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
        if (e.kind == kind && (!npub || !strcmp(npub, e.npub))) return;
    }
}
/* The value of the next event of `kind`. */
static uint32_t await_event_value(fips_node *node, fips_event_kind kind)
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
        if (e.kind == kind) return e.value;
    }
}
static bool link_up(fips_node *n, const char *npub)
{
    fips_peer_status ps;
    OK(fips_node_peer_status(n, npub, &ps));
    CHECK(!ps.configured);
    return ps.link_up;
}

/* ---- rendezvous health (nostrc-edu77) ---- */
/* The next FIPS_EVENT_RENDEZVOUS with value `want`; STARTED's value (1:
 * degraded) and any FIPS_EVENT_STATE on the way are passed back. */
static void await_rendezvous(fips_node *node, fips_rendezvous_state want, int *started, int *state)
{
    fips_socket_t fd;
    OK(fips_node_event_fd(node, &fd));
    for (;;) {
        fips_event e;
        int r = fips_node_next_event(node, &e);
        if (r == EAGAIN) {
            if (!readable(fd, WAIT_MS)) { fprintf(stderr, "[%s] no rendezvous event %d within %d ms\n", who, want, WAIT_MS); abort(); }
            continue;
        }
        OK(r);
        if (e.kind == FIPS_EVENT_STARTED && started) *started = (int)e.value;
        if (e.kind == FIPS_EVENT_STATE && state) *state = (int)e.value;
        if (e.kind == FIPS_EVENT_RENDEZVOUS && e.value == (uint32_t)want) return;
    }
}
/* A node whose only relay is not capable (its NIP-11 document lacks NIP-40):
 * the rendezvous fails, the node says so and is DEGRADED, and a runtime
 * peer is refused rather than queued for an actor that is not running. */
static void unusable_relay(fixture *relays, const char *stun)
{
    fips_node *n = node_start(fixture_url(relays, 0), stun, 0x66, 64);
    char other[FIPS_NPUB_MAX];
    npub_of(n, other);
    fips_node_destroy(n);
    fixture_nip11(relays, 1, 0, true);
    n = node_start(fixture_url(relays, 1), stun, 0x65, 64);
    fips_node_status st;
    OK(fips_node_status_get(n, &st));
    CHECK(st.rendezvous == FIPS_RENDEZVOUS_CONNECTING && st.relays == 1 && !st.relays_usable && !st.relays_live);
    OK(fips_node_start(n));
    int started = -1, state = -1;
    await_rendezvous(n, FIPS_RENDEZVOUS_FAILED, &started, &state);
    CHECK(started == 0 || started == 1);
    /* RUNNING at start: the failure follows as DEGRADED, right after it. */
    if (started == 0 && state != FIPS_NODE_DEGRADED) CHECK(await_event_value(n, FIPS_EVENT_STATE) == FIPS_NODE_DEGRADED);
    OK(fips_node_status_get(n, &st));
    CHECK(st.state == FIPS_NODE_DEGRADED && st.rendezvous == FIPS_RENDEZVOUS_FAILED);
    CHECK(st.relays == 1 && st.relays_usable == 0 && st.relays_live == 0 && st.advert_published == 0);
    CHECK(fips_node_peer_add(n, other, 0) == ENETDOWN);
    OK(fips_node_peer_remove(n, other));
    OK(fips_node_stop(n, FIPS_NODE_STOP_GRACEFUL));
    fips_node_destroy(n);
}
/* A running node's rendezvous comes UP on its live relay and publishes its
 * advert: each change is a FIPS_EVENT_RENDEZVOUS. */
static void rendezvous_up(fips_node *n)
{
    fips_node_status st;
    for (;;) {
        await_rendezvous(n, FIPS_RENDEZVOUS_UP, NULL, NULL);
        OK(fips_node_status_get(n, &st));
        if (st.rendezvous == FIPS_RENDEZVOUS_UP && st.advert_published) break;
    }
    CHECK(st.state == FIPS_NODE_RUNNING && st.relays == 1 && st.relays_usable == 1 && st.relays_live == 1);
}

/* ---- the children ---- */
static int child(const char *role, const char *relay, const char *stun, const char *parent, const char *port)
{
    who = role;
    bool b = !strcmp(role, "b");
    fips_node *n = node_start(relay, stun, b ? 0x62 : 0x63, 64);
    OK(fips_node_start(n));
    await_event(n, FIPS_EVENT_STARTED, NULL);
    char self[FIPS_NPUB_MAX], line[128];
    npub_of(n, self);
    fixture_socket ctl = tcp_connect(port);
    snprintf(line, sizeof line, "%s %s", role, self);
    send_line(ctl, line);

    expect_line(ctl, "add");
    OK(fips_node_peer_add(n, parent, 0));
    OK(fips_node_peer_add(n, parent, 0));   /* idempotent */
    if (b) {
        await_event(n, FIPS_EVENT_PEER_UP, parent);
        send_line(ctl, "up");
        /* nostrc-89qiv: restart with the same key while the parent still has
         * this node added, and add it again: the two link again. */
        expect_line(ctl, "bounce");
        fips_node_destroy(n);
        n = node_start(relay, stun, 0x62, 64);
        OK(fips_node_start(n));
        await_event(n, FIPS_EVENT_STARTED, NULL);
        OK(fips_node_peer_add(n, parent, 0));
        await_event(n, FIPS_EVENT_PEER_UP, parent);
        send_line(ctl, "up");
        /* Removed by the parent: restart with the same key and ask again. */
        expect_line(ctl, "restart");
        fips_node_destroy(n);
        n = node_start(relay, stun, 0x62, 64);
        OK(fips_node_peer_add(n, parent, 0));   /* before start */
        OK(fips_node_start(n));
    }
    send_line(ctl, "ok");
    expect_line(ctl, "quit");
    /* Neither C nor the restarted B was answered. */
    CHECK(!link_up(n, parent));
    fixture_socket_close(ctl);
    fips_node_destroy(n);
    printf("libfipsnode rendezvous child %s: ok\n", role);
    return 0;
}

#if defined(_WIN32)
typedef HANDLE child_process;
static child_process spawn(char *const argv[])
{
    char self[MAX_PATH], cmd[1024];
    DWORD n = GetModuleFileNameA(NULL, self, sizeof self);
    CHECK(n > 0 && n < sizeof self);
    size_t off = (size_t)snprintf(cmd, sizeof cmd, "\"%s\"", self);
    for (size_t i = 1; argv[i]; ++i) {
        CHECK(off < sizeof cmd && !strchr(argv[i], '"'));
        off += (size_t)snprintf(cmd + off, sizeof cmd - off, " \"%s\"", argv[i]);
    }
    CHECK(off < sizeof cmd);
    STARTUPINFOA si = {.cb = sizeof si};
    PROCESS_INFORMATION pi;
    CHECK(CreateProcessA(self, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi));
    CloseHandle(pi.hThread);
    return pi.hProcess;
}
static bool child_ok(child_process process)
{
    DWORD code;
    bool ok = WaitForSingleObject(process, WAIT_MS) == WAIT_OBJECT_0 &&
        GetExitCodeProcess(process, &code) && code == 0;
    CloseHandle(process);
    return ok;
}
#else
typedef pid_t child_process;
static child_process spawn(char *const argv[])
{
    extern char **environ;
    pid_t pid;
    CHECK(posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) == 0);
    return pid;
}
static bool child_ok(pid_t pid)
{
    int status = 0;
    return waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

#endif

/* The calls' contract on a node that never starts: arguments, the runtime
 * peer bound (advert_cache_max_entries less the configured peers), and
 * idempotence, before start. */
static void contract(const char *relay, const char *stun)
{
    fips_node *n = node_start(relay, stun, 0x61, 2);
    char self[FIPS_NPUB_MAX], b[FIPS_NPUB_MAX], c[FIPS_NPUB_MAX], d[FIPS_NPUB_MAX];
    npub_of(n, self);
    fips_node_destroy(n);
    n = node_start(relay, stun, 0x62, 2); npub_of(n, b); fips_node_destroy(n);
    n = node_start(relay, stun, 0x63, 2); npub_of(n, c); fips_node_destroy(n);
    n = node_start(relay, stun, 0x64, 2); npub_of(n, d); fips_node_destroy(n);
    n = node_start(relay, stun, 0x61, 2);
    CHECK(fips_node_peer_add(NULL, b, 0) == EINVAL && fips_node_peer_remove(NULL, b) == EINVAL);
    CHECK(fips_node_peer_add(n, NULL, 0) == EINVAL && fips_node_peer_remove(n, NULL) == EINVAL);
    CHECK(fips_node_peer_add(n, "npub1notvalid", 0) == EINVAL && fips_node_peer_remove(n, "npub1notvalid") == EINVAL);
    CHECK(fips_node_peer_add(n, b, 1) == EINVAL);
    CHECK(fips_node_peer_add(n, self, 0) == EINVAL);
    OK(fips_node_peer_remove(n, b));            /* never added */
    OK(fips_node_peer_add(n, b, 0));
    OK(fips_node_peer_add(n, b, 0));            /* again: no second entry */
    OK(fips_node_peer_add(n, c, 0));
    CHECK(fips_node_peer_add(n, d, 0) == ENOSPC);
    OK(fips_node_peer_remove(n, b));
    OK(fips_node_peer_remove(n, b));
    OK(fips_node_peer_add(n, d, 0));
    fips_node_destroy(n);
}

static void scenario(const char *self)
{
    fixture *relays = fixture_start();
    stun_server stun;
    stun_start(&stun);
    const char *relay = fixture_url(relays, 0);
    contract(relay, stun.url);
    unusable_relay(relays, stun.url);

    fips_node *a = node_start(relay, stun.url, 0x61, 64);
    OK(fips_node_start(a));
    await_event(a, FIPS_EVENT_STARTED, NULL);
    rendezvous_up(a);
    char npub_a[FIPS_NPUB_MAX], npub_b[FIPS_NPUB_MAX], npub_c[FIPS_NPUB_MAX];
    npub_of(a, npub_a);

    uint16_t port;
    fixture_socket l = tcp_listen(&port);
    char port_arg[16];
    snprintf(port_arg, sizeof port_arg, "%u", (unsigned)port);
    char *argv_b[] = {(char *)self, "child", "b", (char *)relay, stun.url, npub_a, port_arg, NULL};
    char *argv_c[] = {(char *)self, "child", "c", (char *)relay, stun.url, npub_a, port_arg, NULL};
    child_process pid_b = spawn(argv_b), pid_c = spawn(argv_c);
    fixture_socket ctl_b = FIXTURE_INVALID_SOCKET, ctl_c = FIXTURE_INVALID_SOCKET;
    for (int i = 0; i < 2; ++i) {
        CHECK(readable(l, WAIT_MS));
        fixture_socket s = accept(l, NULL, NULL);
        CHECK(s != FIXTURE_INVALID_SOCKET);
        char line[128];
        recv_line(s, line, sizeof line);
        if (!strncmp(line, "b ", 2)) { ctl_b = s; strcpy(npub_b, line + 2); }
        else { CHECK(!strncmp(line, "c ", 2)); ctl_c = s; strcpy(npub_c, line + 2); }
    }
    fixture_socket_close(l);
    CHECK(ctl_b != FIXTURE_INVALID_SOCKET && ctl_c != FIXTURE_INVALID_SOCKET);

    /* A and B add each other: a traversal links them. */
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    OK(fips_node_peer_add(a, npub_b, 0));
    send_line(ctl_b, "add");
    await_event(a, FIPS_EVENT_PEER_UP, npub_b);
    expect_line(ctl_b, "up");
    printf("first link in %ld ms\n", elapsed_ms(&t0));
    CHECK(link_up(a, npub_b));

    /* B restarts with the same key while A still has it added, at once, so
     * A's traversal session from the first link is still handed-off: the
     * new advert and offer link them again (nostrc-89qiv). Before the fix
     * nothing re-linked them inside B's 120 s answer window, so PEER_UP
     * never came within WAIT_MS. The time taken is a printed metric, not a
     * check: completion is the event. */
    clock_gettime(CLOCK_MONOTONIC, &t0);
    send_line(ctl_b, "bounce");
    await_event(a, FIPS_EVENT_PEER_DOWN, npub_b);
    await_event(a, FIPS_EVENT_PEER_UP, npub_b);
    expect_line(ctl_b, "up");
    printf("same-key restart re-linked in %ld ms\n", elapsed_ms(&t0));
    CHECK(link_up(a, npub_b));

    /* C adds A; A, which did not add C, refuses its offer. */
    send_line(ctl_c, "add");
    expect_line(ctl_c, "ok");
    await_refusal(npub_c);
    CHECK(!link_up(a, npub_c));

    /* A removes B: the link stays; B's next offer (from the same key, after
     * a restart) is refused. */
    refusals_clear();
    OK(fips_node_peer_remove(a, npub_b));
    OK(fips_node_peer_remove(a, npub_b));
    CHECK(link_up(a, npub_b));
    send_line(ctl_b, "restart");
    await_event(a, FIPS_EVENT_PEER_DOWN, npub_b);
    expect_line(ctl_b, "ok");
    await_refusal(npub_b);
    CHECK(!link_up(a, npub_b));

    send_line(ctl_b, "quit");
    send_line(ctl_c, "quit");
    CHECK(child_ok(pid_b) && child_ok(pid_c));
    fixture_socket_close(ctl_b); fixture_socket_close(ctl_c);

    OK(fips_node_stop(a, FIPS_NODE_STOP_GRACEFUL));
    CHECK(fips_node_peer_add(a, npub_b, 0) == ENETDOWN);
    OK(fips_node_peer_remove(a, npub_b));
    fips_node_destroy(a);
    stun_stop(&stun);
    fixture_destroy(relays);
    puts("libfipsnode rendezvous: ok");
}

int main(int argc, char **argv)
{
#if defined(_WIN32)
    WSADATA wsa;
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#else
    signal(SIGPIPE, SIG_IGN);   /* the control connections */
#endif
    int result = 0;
    if (argc == 1) scenario(argv[0]);
    else if (argc == 7 && !strcmp(argv[1], "child")) result = child(argv[2], argv[3], argv[4], argv[5], argv[6]);
    else { fprintf(stderr, "usage: %s\n", argv[0]); result = 2; }
#if defined(_WIN32)
    CHECK(WSACleanup() == 0);
#endif
    return result;
}
