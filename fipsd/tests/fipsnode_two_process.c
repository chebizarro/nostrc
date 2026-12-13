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
 * children's output under one deadline; nothing sleeps. POSIX: posix_spawn,
 * pipes and poll(). Windows (nostrc-n64iq.18): CreateProcess with each
 * child's standard output on an overlapped named pipe, the reads in flight
 * waited on together with WaitForMultipleObjects. */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1 /* INADDR_LOOPBACK */
#endif
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

#define DEADLINE_MS 240000
#define STREAM_PORT "7000"

static long long deadline;

typedef struct child {
    const char *name;
#if defined(_WIN32)
    HANDLE process;      /* NULL until started and once reaped */
    HANDLE out;          /* its standard output's read end; NULL at end of file */
    OVERLAPPED read;     /* the read in flight on `out`, when `reading` */
    bool reading;
#else
    pid_t pid;
    int out;             /* its standard output; -1 at end of file */
#endif
    char text[8192];     /* everything it printed */
    size_t len;
} child;
#if defined(_WIN32)
static child kids[2] = {{.name = "listener"}, {.name = "connector"}};
#else
static child kids[2] = {{.name = "listener", .pid = -1, .out = -1}, {.name = "connector", .pid = -1, .out = -1}};
#endif

static void kill_children(void);
static void fail(const char *fmt, const char *arg)
{
    fprintf(stderr, "fipsnode_two_process: ");
    fprintf(stderr, fmt, arg);
    fputc('\n', stderr);
    kill_children();
    for (int i = 0; i < 2; ++i)
        fprintf(stderr, "--- %s stdout:\n%.*s", kids[i].name, (int)kids[i].len, kids[i].text);
    exit(1);
}

#if defined(_WIN32)
static long long now_ms(void) { return (long long)GetTickCount64(); }
static void fail_win(const char *what, unsigned long code)
{
    char m[128];
    snprintf(m, sizeof m, "%s: error %lu", what, code);
    fail("%s", m);
}
static void kill_children(void)
{
    for (int i = 0; i < 2; ++i)
        if (kids[i].process) TerminateProcess(kids[i].process, 1);
}

/* One argument of the child's command line, quoted the way its C runtime
 * splits it: backslashes are literal except before a quote. */
static void append_arg(char *cmd, size_t cap, const char *arg)
{
    size_t n = strlen(cmd);
#define PUT(ch) do { if (n + 2 >= cap) fail("%s", "command line too long"); cmd[n++] = (ch); } while (0)
    if (n) PUT(' ');
    bool plain = *arg && !strpbrk(arg, " \t\"");
    if (!plain) PUT('"');
    for (const char *a = arg;; ++a) {
        size_t slashes = 0;
        while (*a == '\\') { ++slashes; ++a; }
        if (!*a || *a == '"') {
            /* doubled before the closing quote or an escaped quote */
            size_t k = plain ? slashes : 2 * slashes + (*a == '"');
            for (size_t i = 0; i < k; ++i) PUT('\\');
            if (!*a) break;
            PUT('"');
        } else {
            for (size_t i = 0; i < slashes; ++i) PUT('\\');
            PUT(*a);
        }
    }
    if (!plain) PUT('"');
#undef PUT
    cmd[n] = 0;
}

/* The child writes its standard output into a named pipe (only a named
 * pipe's server end can be overlapped); its standard error is ours. */
static void spawn(child *c, char *const argv[])
{
    static unsigned serial;
    char pipe_name[96];
    snprintf(pipe_name, sizeof pipe_name, "\\\\.\\pipe\\fipsnode-two-process-%lu-%u",
             (unsigned long)GetCurrentProcessId(), serial++);
    c->out = CreateNamedPipeA(pipe_name, PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                              PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 0, 65536, 0, NULL);
    if (c->out == INVALID_HANDLE_VALUE) { c->out = NULL; fail_win("CreateNamedPipe", GetLastError()); }
    if (!(c->read.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL))) fail_win("CreateEvent", GetLastError());
    SECURITY_ATTRIBUTES inherit = {.nLength = sizeof inherit, .bInheritHandle = TRUE};
    HANDLE w = CreateFileA(pipe_name, GENERIC_WRITE, 0, &inherit, OPEN_EXISTING, 0, NULL);
    if (w == INVALID_HANDLE_VALUE) fail_win("open the pipe's client end", GetLastError());
    HANDLE err = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_ERROR_HANDLE), GetCurrentProcess(), &err, 0, TRUE,
                         DUPLICATE_SAME_ACCESS))
        err = NULL; /* we have no standard error, so neither does the child */
    char cmd[4096] = "";
    for (char *const *a = argv; *a; ++a) append_arg(cmd, sizeof cmd, *a);
    STARTUPINFOA si = {.cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdOutput = w, .hStdError = err};
    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessA(argv[0], cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    DWORD code = GetLastError();
    CloseHandle(w); /* the child's copy is the only writer left: its exit is our end of file */
    if (err) CloseHandle(err);
    if (!ok) fail_win("CreateProcess", code);
    CloseHandle(pi.hThread);
    c->process = pi.hProcess;
}
static bool has_output(const child *c) { return c->out != NULL; }

static void end_of_output(child *c)
{
    CloseHandle(c->out);
    CloseHandle(c->read.hEvent);
    c->out = NULL;
    c->reading = false;
}
/* Starts a read into c->text unless one is in flight. */
static void start_read(child *c)
{
    if (!c->out || c->reading) return;
    if (c->len + 1 >= sizeof c->text) fail("%s printed too much", c->name);
    if (ReadFile(c->out, c->text + c->len, (DWORD)(sizeof c->text - 1 - c->len), NULL, &c->read) ||
        GetLastError() == ERROR_IO_PENDING)
        c->reading = true; /* done now or later, it completes through the event */
    else if (GetLastError() == ERROR_BROKEN_PIPE) end_of_output(c);
    else fail_win("ReadFile", GetLastError());
}
static void finish_read(child *c)
{
    DWORD got = 0;
    c->reading = false;
    if (GetOverlappedResult(c->out, &c->read, &got, FALSE)) c->len += got;
    else if (GetLastError() == ERROR_BROKEN_PIPE) end_of_output(c);
    else fail_win("read a child's output", GetLastError());
    c->text[c->len] = 0;
}

/* Reads whatever the children printed, waiting up to the deadline; false
 * when both have closed their output. */
static bool pump(void)
{
    HANDLE events[2];
    child *who[2];
    DWORD n = 0;
    for (int i = 0; i < 2; ++i) {
        start_read(&kids[i]);
        if (kids[i].reading) { events[n] = kids[i].read.hEvent; who[n++] = &kids[i]; }
    }
    if (!n) return false;
    long long left = deadline - now_ms();
    if (left <= 0) fail("%s", "deadline passed");
    DWORD r = WaitForMultipleObjects(n, events, FALSE, (DWORD)left);
    if (r == WAIT_FAILED) fail_win("WaitForMultipleObjects", GetLastError());
    for (DWORD i = 0; r != WAIT_TIMEOUT && i < n; ++i)
        if (HasOverlappedIoCompleted(&who[i]->read)) finish_read(who[i]);
    return true;
}

/* Its exit status, waiting up to the deadline. */
static int reap(child *c)
{
    long long left = deadline - now_ms();
    if (left <= 0 || WaitForSingleObject(c->process, (DWORD)left) != WAIT_OBJECT_0)
        fail("the %s did not exit by the deadline", c->name);
    DWORD code = 1;
    if (!GetExitCodeProcess(c->process, &code)) fail_win("GetExitCodeProcess", GetLastError());
    CloseHandle(c->process);
    c->process = NULL;
    return (int)code;
}

static int free_udp_port(void)
{
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) fail("%s", "WSAStartup failed");
    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int len = sizeof a;
    if (s == INVALID_SOCKET || bind(s, (struct sockaddr *)&a, sizeof a) || getsockname(s, (struct sockaddr *)&a, &len))
        fail_win("UDP port", (unsigned long)WSAGetLastError());
    closesocket(s);
    WSACleanup();
    return ntohs(a.sin_port);
}
#else
extern char **environ;
static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static void kill_children(void)
{
    for (int i = 0; i < 2; ++i)
        if (kids[i].pid > 0) kill(kids[i].pid, SIGKILL);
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
static bool has_output(const child *c) { return c->out >= 0; }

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

/* Its exit status (it has closed its output: it is exiting). */
static int reap(child *c)
{
    int status;
    while (waitpid(c->pid, &status, 0) < 0)
        if (errno != EINTR) fail("waitpid: %s", strerror(errno));
    c->pid = -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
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
#endif

/* What follows "<word>" on the first complete line of `c`'s output that is
 * "<word>" or starts with "<word> ", or NULL. A line counts once its "\n"
 * ("\r\n" from Windows' text-mode stdout) has arrived: a write can reach the
 * pipe in pieces. */
static const char *line(const child *c, const char *word)
{
    size_t w = strlen(word);
    for (const char *l = c->text, *end; (end = strchr(l, '\n')); l = end + 1)
        if (!strncmp(l, word, w) && (l[w] == ' ' || l + w == end || (l[w] == '\r' && l + w + 1 == end)))
            return l + w + (l[w] == ' ');
    return NULL;
}
/* Whether the rest of a line, from line(), is exactly `want`. */
static bool rest_is(const char *l, const char *want)
{
    size_t n = strlen(want);
    return l && !strncmp(l, want, n) && (l[n] == '\n' || (l[n] == '\r' && l[n + 1] == '\n'));
}
/* The first space-separated field of a line. */
static void field(const char *l, char *out, size_t cap)
{
    size_t n = strcspn(l, " \r\n");
    if (n >= cap) n = cap - 1;
    memcpy(out, l, n);
    out[n] = 0;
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
        if (!pump() || !has_output(&kids[0])) fail("%s", "the listener ended before it was ready");
    char server[128], peer[192];
    field(ready, server, sizeof server);
    snprintf(peer, sizeof peer, "%s@%s", server, bind_addr);

    char *connect_argv[] = {exe, "--peer", peer, "--bytes", bytes, "--timeout", timeout, "connect", server, STREAM_PORT, NULL};
    spawn(&kids[1], connect_argv);
    while (pump()) {}
    for (int i = 0; i < 2; ++i)
        if (reap(&kids[i])) fail("the %s failed", kids[i].name);

    /* The transcripts: who each side says it talked to, and what it got. */
    char client[128], expect[256];
    const char *l = line(&kids[1], "node");
    if (!l) fail("%s", "the connector printed no node line");
    field(l, client, sizeof client);
    if (!strncmp(client, server, sizeof client) || strncmp(client, "npub1", 5) || strncmp(server, "npub1", 5))
        fail("%s", "the two nodes do not have distinct npubs");
    if (!rest_is(line(&kids[0], "accepted"), client))
        fail("the listener's accept did not name the connector %s", client);
    snprintf(expect, sizeof expect, "%s %s", client, bytes);
    if (!rest_is(line(&kids[0], "received"), expect))
        fail("the listener did not receive the connector's %s bytes", bytes);
    if (!rest_is(line(&kids[1], "connected"), server))
        fail("the connector did not report its stream to %s", server);
    snprintf(expect, sizeof expect, "%s %s", server, bytes);
    if (!rest_is(line(&kids[1], "received"), expect))
        fail("the connector did not receive the listener's %s bytes", bytes);
    if (!line(&kids[0], "done") || !line(&kids[1], "done")) fail("%s", "a side did not finish");
    printf("two processes exchanged %s bytes each way: %s <-> %s\n", bytes, server, client);
    return 0;
}
