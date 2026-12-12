/* Two unprivileged processes, each embedding a FIPS node, exchange data
 * through the example program fipsd/examples/fipsnode/exchange.c
 * (nostrc-n64iq.9). Drives a fipsnode-exchange binary through its
 * line-per-step standard output:
 *
 *   fipsnode_two_process EXCHANGE [BYTES]
 *
 * starts `EXCHANGE --bind 127.0.0.1:P listen 7000`, reads its `ready` line,
 * then starts `EXCHANGE --peer NPUB@127.0.0.1:P connect NPUB 7000` and
 * checks both transcripts: each side received the other's BYTES intact
 * (the example verifies the payload against the sender's npub) and the
 * listener's accept named the connecting process's npub. Every wait is on the
 * children's pipes (poll) under one deadline; nothing sleeps. POSIX only. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1 /* INADDR_LOOPBACK */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEADLINE_MS 240000
#define STREAM_PORT "7000"

extern char **environ;
static long long deadline;
static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

typedef struct child {
    const char *name;
    pid_t pid;
    int out;             /* its standard output; -1 at end of file */
    char text[8192];     /* everything it printed */
    size_t len;
} child;
static child kids[2] = {{.name = "listener", .pid = -1, .out = -1}, {.name = "connector", .pid = -1, .out = -1}};

static void fail(const char *fmt, const char *arg)
{
    fprintf(stderr, "fipsnode_two_process: ");
    fprintf(stderr, fmt, arg);
    fputc('\n', stderr);
    for (int i = 0; i < 2; ++i) {
        if (kids[i].pid > 0) kill(kids[i].pid, SIGKILL);
        fprintf(stderr, "--- %s stdout:\n%.*s", kids[i].name, (int)kids[i].len, kids[i].text);
    }
    exit(1);
}

static void spawn(child *c, char *const argv[])
{
    int p[2];
    if (pipe(p)) fail("pipe: %s", strerror(errno));
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, p[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&fa, p[0]);
    posix_spawn_file_actions_addclose(&fa, p[1]);
    for (int i = 0; i < 2; ++i)
        if (kids[i].out >= 0) posix_spawn_file_actions_addclose(&fa, kids[i].out);
    int r = posix_spawn(&c->pid, argv[0], &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(p[1]);
    if (r) fail("spawn: %s", strerror(r));
    c->out = p[0];
}

/* Reads whatever the children printed, waiting up to the deadline; false
 * when both have closed their output. */
static bool pump(void)
{
    struct pollfd p[2];
    nfds_t n = 0;
    child *who[2];
    for (int i = 0; i < 2; ++i)
        if (kids[i].out >= 0) { p[n] = (struct pollfd){.fd = kids[i].out, .events = POLLIN}; who[n++] = &kids[i]; }
    if (!n) return false;
    long long left = deadline - now_ms();
    if (left <= 0) fail("%s", "deadline passed");
    int r = poll(p, n, (int)left);
    if (r < 0 && errno != EINTR) fail("poll: %s", strerror(errno));
    for (nfds_t i = 0; r > 0 && i < n; ++i) {
        if (!p[i].revents) continue;
        child *c = who[i];
        if (c->len + 1 >= sizeof c->text) fail("%s printed too much", c->name);
        ssize_t got = read(c->out, c->text + c->len, sizeof c->text - 1 - c->len);
        if (got > 0) c->len += (size_t)got;
        else if (got == 0 || errno != EINTR) { close(c->out); c->out = -1; }
        c->text[c->len] = 0;
    }
    return true;
}

/* The line of `c`'s output that starts with "<word> ", or NULL. */
static const char *line(const child *c, const char *word)
{
    size_t w = strlen(word);
    for (const char *l = c->text; *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : l + strlen(l))
        if (!strncmp(l, word, w) && (l[w] == ' ' || l[w] == '\n')) return l + w + (l[w] == ' ');
    return NULL;
}
/* The first space-separated field of a line. */
static void field(const char *l, char *out, size_t cap)
{
    size_t n = strcspn(l, " \n");
    if (n >= cap) n = cap - 1;
    memcpy(out, l, n);
    out[n] = 0;
}

static int free_udp_port(void)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof a;
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) || getsockname(s, (struct sockaddr *)&a, &len))
        fail("UDP port: %s", strerror(errno));
    close(s);
    return ntohs(a.sin_port);
}

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 3) {
        fputs("usage: fipsnode_two_process EXCHANGE [BYTES]\n", stderr);
        return 2;
    }
    char *exe = argv[1], *bytes = argc > 2 ? argv[2] : "1048576", *timeout = "200";
    deadline = now_ms() + DEADLINE_MS;
    char bind_addr[32];
    snprintf(bind_addr, sizeof bind_addr, "127.0.0.1:%d", free_udp_port());

    char *listen_argv[] = {exe, "--bind", bind_addr, "--bytes", bytes, "--timeout", timeout, "listen", STREAM_PORT, NULL};
    spawn(&kids[0], listen_argv);
    const char *ready;
    while (!(ready = line(&kids[0], "ready")))
        if (!pump() || kids[0].out < 0) fail("%s", "the listener ended before it was ready");
    char server[128], peer[192];
    field(ready, server, sizeof server);
    snprintf(peer, sizeof peer, "%s@%s", server, bind_addr);

    char *connect_argv[] = {exe, "--peer", peer, "--bytes", bytes, "--timeout", timeout, "connect", server, STREAM_PORT, NULL};
    spawn(&kids[1], connect_argv);
    while (pump()) {}
    for (int i = 0; i < 2; ++i) {
        int status;
        while (waitpid(kids[i].pid, &status, 0) < 0)
            if (errno != EINTR) fail("waitpid: %s", strerror(errno));
        kids[i].pid = -1;
        if (!WIFEXITED(status) || WEXITSTATUS(status)) fail("the %s failed", kids[i].name);
    }

    /* The transcripts: who each side says it talked to, and what it got. */
    char client[128], expect[256];
    const char *l = line(&kids[1], "node");
    if (!l) fail("%s", "the connector printed no node line");
    field(l, client, sizeof client);
    if (!strncmp(client, server, sizeof client) || strncmp(client, "npub1", 5) || strncmp(server, "npub1", 5))
        fail("%s", "the two nodes do not have distinct npubs");
    snprintf(expect, sizeof expect, "%s\n", client);
    if (!(l = line(&kids[0], "accepted")) || strncmp(l, expect, strlen(expect)))
        fail("the listener's accept did not name the connector %s", client);
    snprintf(expect, sizeof expect, "%s %s\n", client, bytes);
    if (!(l = line(&kids[0], "received")) || strncmp(l, expect, strlen(expect)))
        fail("the listener did not receive the connector's %s bytes", bytes);
    snprintf(expect, sizeof expect, "%s\n", server);
    if (!(l = line(&kids[1], "connected")) || strncmp(l, expect, strlen(expect)))
        fail("the connector did not report its stream to %s", server);
    snprintf(expect, sizeof expect, "%s %s\n", server, bytes);
    if (!(l = line(&kids[1], "received")) || strncmp(l, expect, strlen(expect)))
        fail("the connector did not receive the listener's %s bytes", bytes);
    if (!line(&kids[0], "done") || !line(&kids[1], "done")) fail("%s", "a side did not finish");
    printf("two processes exchanged %s bytes each way: %s <-> %s\n", bytes, server, client);
    return 0;
}
