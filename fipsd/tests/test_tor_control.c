/* Tor control-port client against an untrusted port (nostrc-5xicx, upstream
 * 307937c2 / 0aab98ca tor/tests/control.rs): isolated torctl fixtures drive
 * tor_control_connect_now (connect, authenticate, one GETINFO snapshot).
 * SAFECOOKIE: the proof is accepted; a wrong SERVERHASH, a refused or
 * malformed AUTHCHALLENGE and a short cookie file fail before any AUTHENTICATE
 * is sent, and the raw cookie never is. A password holding CR or LF is
 * refused at init. Replies: an overlong line, a reply over 64 KiB (650 events
 * read meanwhile included), more than 1024 data lines, malformed status codes,
 * separators and NUL bytes, EOF inside a dot body, no reply at all and a port
 * trickling 650 events forever all fail and retire the connection, the stall
 * cases at the whole-reply deadline rather than per line; the exact line and
 * data-line limits and a 650+ event body inside a reply are accepted. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1
#define _DARWIN_C_SOURCE 1
#include "transport/tor/control.h"
#include "transport/stats_common.h"
#include "torctl_fixture.h"
#include "test_tmpdir.h"
#include <sodium.h>
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static const char *dir;
static fipsd_runtime *rt;
static void *receive(GoChannel *channel)
{
    void *v = NULL; assert(go_channel_receive(channel, &v) == 0); return v;
}
static const char *write_file(const char *name, const void *bytes, size_t n)
{
    static char paths[8][512]; static size_t next;
    char *path = paths[next++ % 8]; snprintf(path, 512, "%s/%s", dir, name);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600); assert(fd >= 0);
    assert(write(fd, bytes, n) == (ssize_t)n); close(fd);
    return path;
}
/* Every command line until the connection is reported closed, joined with '|'. */
static char *transcript(torctl_fixture *f)
{
    size_t cap = 4096, used = 0; char *out = calloc(1, cap); assert(out);
    for (;;) {
        char *line = receive(f->commands);
        bool closed = !strcmp(line, "<closed>");
        if (!closed) {
            size_t n = strlen(line);
            assert(used + n + 2 < cap);
            memcpy(out + used, line, n); used += n; out[used++] = '|'; out[used] = 0;
        }
        free(line);
        if (closed) return out;
    }
}
typedef struct attempt { int rc; uint64_t elapsed_ms; fipsd_transport_stats stats; } attempt;
/* One connect_now against the started fixture; the session is closed either
 * way so the fixture reports the end of the connection. */
static attempt connect_once(torctl_fixture *f, const char *auth, const char *cookie_path, uint32_t reply_ms)
{
    attempt a; memset(&a, 0, sizeof a);
    tor_control c;
    assert(tor_control_init(&c, "t", &a.stats, f->addr, auth, cookie_path, 0, 0) == 0);
    if (reply_ms) c.reply_ms = reply_ms;
    uint64_t t0 = fipsd_transport_now_ms();
    a.rc = tor_control_connect_now(&c, rt);
    a.elapsed_ms = fipsd_transport_now_ms() - t0;
    if (a.rc == 0) { fipsd_tor_monitoring m; assert(tor_control_snapshot(&c, &m)); }
    tor_control_destroy(&c); /* closes a session no monitor took */
    return a;
}
static uint8_t cookie[32];
static const char *cookie_auth(void)
{
    static char auth[600];
    snprintf(auth, sizeof auth, "cookie:%s", write_file("cookie", cookie, 32));
    return auth;
}
static void cookie_fixture(torctl_fixture *f)
{
    memset(f, 0, sizeof *f);
    f->use_cookie = true; f->report_close = true; memcpy(f->cookie, cookie, 32);
}
static void safecookie(void)
{
    torctl_fixture f; cookie_fixture(&f); torctl_fixture_start(&f, NULL);
    attempt a = connect_once(&f, cookie_auth(), NULL, 0);
    char *log = transcript(&f);
    assert(a.rc == 0 && f.authenticated == 1 && f.raw_cookie == 0);
    /* AUTHCHALLENGE SAFECOOKIE <64 hex nonce>, then AUTHENTICATE <64 hex proof>. */
    assert(!strncmp(log, "AUTHCHALLENGE SAFECOOKIE ", 25) && log[25 + 64] == '|');
    char *auth = strstr(log, "|AUTHENTICATE "); assert(auth && auth[14 + 64] == '|');
    char raw[65]; sodium_bin2hex(raw, sizeof raw, cookie, 32);
    assert(!strstr(log, raw)); /* the cookie itself never crossed the connection */
    free(log); torctl_fixture_stop(&f);
    /* A port that cannot prove it holds the cookie gets nothing derived from it. */
    cookie_fixture(&f); f.bad_server_hash = true; torctl_fixture_start(&f, NULL);
    a = connect_once(&f, cookie_auth(), NULL, 0); log = transcript(&f);
    assert(a.rc == -1 && a.stats.control_errors == 1 && !strstr(log, "AUTHENTICATE") && f.raw_cookie == 0);
    free(log); torctl_fixture_stop(&f);
    /* No fallback to plain COOKIE when AUTHCHALLENGE is refused. */
    cookie_fixture(&f); f.refuse_challenge = true; torctl_fixture_start(&f, NULL);
    a = connect_once(&f, cookie_auth(), NULL, 0); log = transcript(&f);
    assert(a.rc == -1 && !strstr(log, "AUTHENTICATE") && f.raw_cookie == 0);
    free(log); torctl_fixture_stop(&f);
    /* Malformed AUTHCHALLENGE replies. */
    static const char *const malformed[] = {
        "250 AUTHCHALLENGE SERVERNONCE=" "00112233445566778899AABBCCDDEEFF00112233445566778899AABBCCDDEEFF\r\n",
        "250 AUTHCHALLENGE SERVERHASH=" "00112233445566778899AABBCCDDEEFF00112233445566778899AABBCCDDEEFF\r\n",
        "250 AUTHCHALLENGE SERVERHASH=zz112233445566778899AABBCCDDEEFF00112233445566778899AABBCCDDEEFF"
            " SERVERNONCE=00112233445566778899AABBCCDDEEFF00112233445566778899AABBCCDDEEFF\r\n",
        "250 AUTHCHALLENGE SERVERHASH=00112233 SERVERNONCE=00112233445566778899AABBCCDDEEFF00112233445566778899AABBCCDDEEFF\r\n",
        "250 AUTHCHALLENGEX SERVERHASH=00112233445566778899AABBCCDDEEFF00112233445566778899AABBCCDDEEFF"
            " SERVERNONCE=00112233445566778899AABBCCDDEEFF00112233445566778899AABBCCDDEEFF\r\n",
        "250 OK\r\n",
    };
    for (size_t i = 0; i < sizeof malformed / sizeof malformed[0]; ++i) {
        cookie_fixture(&f); f.script_on = "AUTHCHALLENGE"; f.script = malformed[i]; f.script_len = strlen(malformed[i]);
        torctl_fixture_start(&f, NULL);
        a = connect_once(&f, cookie_auth(), NULL, 0); log = transcript(&f);
        assert(a.rc == -1 && !strstr(log, "AUTHENTICATE"));
        free(log); torctl_fixture_stop(&f);
    }
    /* A cookie file of the wrong size sends no proof at all. */
    cookie_fixture(&f); torctl_fixture_start(&f, NULL);
    char short_auth[600]; snprintf(short_auth, sizeof short_auth, "cookie:%s", write_file("short", cookie, 31));
    a = connect_once(&f, short_auth, NULL, 0); log = transcript(&f);
    assert(a.rc == -1 && !strstr(log, "AUTH"));
    free(log); torctl_fixture_stop(&f);
    puts("safecookie: proof accepted, wrong SERVERHASH / refused / malformed AUTHCHALLENGE / short cookie refused before AUTHENTICATE, raw cookie never sent: ok");
}
static void passwords(void)
{
    fipsd_transport_stats s; memset(&s, 0, sizeof s); tor_control c;
    static const char *const bad[] = {"password:a\r\nSIGNAL HALT", "password:a\nb", "password:\r", "password:x\r\n"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i)
        assert(tor_control_init(&c, "t", &s, "127.0.0.1:9051", bad[i], NULL, 0, 0) == -1);
    assert(tor_control_init(&c, "t", &s, "127.0.0.1:9051", "password:with \"quote\" and \\", NULL, 0, 0) == 0);
    tor_control_destroy(&c);
    assert(tor_control_init(&c, "t", &s, "127.0.0.1:9051", "bogus", NULL, 0, 0) == -1);
    puts("password: CR/LF refused before any command is built: ok");
}
static char *repeat_lines(const char *line, size_t count, const char *tail, size_t *len)
{
    size_t n = strlen(line), t = strlen(tail);
    char *out = malloc(n * count + t + 1); assert(out);
    for (size_t i = 0; i < count; ++i) memcpy(out + i * n, line, n);
    memcpy(out + n * count, tail, t + 1); *len = n * count + t;
    return out;
}
/* A GETINFO snapshot reply of `len` bytes; rc expected; the connection always ends. */
static attempt scripted_reply(const char *text, size_t len, torctl_script mode, uint32_t reply_ms, int expect)
{
    torctl_fixture f; memset(&f, 0, sizeof f);
    f.report_close = true; f.script_on = "GETINFO status/"; f.script = text; f.script_len = len; f.script_mode = mode;
    torctl_fixture_start(&f, NULL);
    attempt a = connect_once(&f, "password:test\"pa\\ss", NULL, reply_ms);
    char *log = transcript(&f);
    assert(a.rc == expect && strstr(log, "GETINFO status/"));
    if (expect) assert(a.stats.control_errors == 1);
    free(log); torctl_fixture_stop(&f);
    return a;
}
static void replies(void)
{
    char *s; size_t n;
    /* A line of exactly 8 KiB, CR LF included, is accepted; one byte more is not. */
    char *line = malloc(TOR_CONTROL_MAX_LINE + 2); assert(line);
    memcpy(line, "250-version=", 12); memset(line + 12, 'v', TOR_CONTROL_MAX_LINE - 14);
    memcpy(line + TOR_CONTROL_MAX_LINE - 2, "\r\n", 3);
    s = repeat_lines(line, 1, "250 OK\r\n", &n); (void)scripted_reply(s, n, TORCTL_TEXT, 0, 0); free(s);
    memcpy(line + TOR_CONTROL_MAX_LINE - 2, "v\r\n", 4);
    s = repeat_lines(line, 1, "250 OK\r\n", &n); (void)scripted_reply(s, n, TORCTL_TEXT, 0, -1); free(s);
    /* No terminator at all within the line cap. */
    s = repeat_lines("x", TOR_CONTROL_MAX_LINE + 10, "", &n); (void)scripted_reply(s, n, TORCTL_TEXT, 0, -1); free(s);
    free(line);
    /* 1024 data lines are accepted, 1025 are not. */
    s = repeat_lines("250-dormant=0\r\n", 1024, "250 OK\r\n", &n); (void)scripted_reply(s, n, TORCTL_TEXT, 0, 0); free(s);
    s = repeat_lines("250-dormant=0\r\n", 1025, "250 OK\r\n", &n); (void)scripted_reply(s, n, TORCTL_TEXT, 0, -1); free(s);
    /* ... and dot-body lines count as data lines. */
    s = repeat_lines("x\r\n", 1100, ".\r\n250 OK\r\n", &n); memcpy(s, "250+", 4);
    (void)scripted_reply(s, n, TORCTL_TEXT, 0, -1); free(s);
    /* Over 64 KiB in lines each under the line cap and the data-line cap. */
    char big[1024]; memset(big, 'b', sizeof big); memcpy(big, "250-version=", 12); memcpy(big + 1021, "\r\n", 3);
    s = repeat_lines(big, 70, "250 OK\r\n", &n); (void)scripted_reply(s, n, TORCTL_TEXT, 0, -1); free(s);
    /* 650 events read meanwhile are charged to the reply. */
    char event[1024]; memset(event, 'e', sizeof event); memcpy(event, "650 BW 1 1 ", 11); memcpy(event + 1021, "\r\n", 3);
    s = repeat_lines(event, 70, "250 OK\r\n", &n); (void)scripted_reply(s, n, TORCTL_TEXT, 0, -1); free(s);
    /* Malformed framing. */
    static const char *const framing[] = {"25x OK\r\n", "250*OK\r\n", "25\r\n", "\r\n", "250-version=1\r\n2500 OK\r\n"};
    for (size_t i = 0; i < sizeof framing / sizeof framing[0]; ++i)
        (void)scripted_reply(framing[i], strlen(framing[i]), TORCTL_TEXT, 0, -1);
    static const char nul[] = "250-version=0.4\0evil\r\n250 OK\r\n";
    (void)scripted_reply(nul, sizeof nul - 1, TORCTL_TEXT, 0, -1);
    /* The port closes inside a dot body. */
    static const char cut[] = "250+version=\r\nline\r\n";
    (void)scripted_reply(cut, strlen(cut), TORCTL_CLOSE, 0, -1);
    /* A 650+ event with a dot body inside a reply is skipped, and the reply read. */
    static const char body[] = "650+HS_DESC_CONTENT x y z\r\nhs-descriptor 3\r\n..escaped\r\n.\r\n650 OK\r\n"
        "250-version=0.4.9.15\r\n250 OK\r\n";
    (void)scripted_reply(body, strlen(body), TORCTL_TEXT, 0, 0);
    puts("replies: 8 KiB line / 1024 data lines accepted, overlong line, >64 KiB reply (events included), >1024 data lines, bad framing, NUL refused; 650+ body skipped: ok");
    /* No reply at all, and a port trickling 650 lines forever: both end at
     * the whole-reply deadline (300 ms here), the latter although every line
     * arrives well within it (a per-line wait would never end). */
    attempt a = scripted_reply(NULL, 0, TORCTL_STALL, 300, -1);
    assert(a.elapsed_ms >= 300 && a.elapsed_ms < 10000);
    a = scripted_reply(NULL, 0, TORCTL_TRICKLE, 300, -1);
    assert(a.elapsed_ms >= 300 && a.elapsed_ms < 10000);
    puts("replies: stalled and trickling ports end at one absolute reply deadline: ok");
}
/* Opt-in against a real tor (FIPSD_TOR_CONTROL=<control socket or host:port>,
 * FIPSD_TOR_COOKIE=<CookieAuthFile>), e.g. one started with DisableNetwork 1
 * and a Unix ControlPort: SAFECOOKIE authenticates and the snapshot reads. */
static void real_tor(void)
{
    const char *addr = getenv("FIPSD_TOR_CONTROL"), *cookie_path = getenv("FIPSD_TOR_COOKIE");
    if (!addr || !cookie_path) return;
    fipsd_transport_stats s; memset(&s, 0, sizeof s); tor_control c;
    char auth[1100]; snprintf(auth, sizeof auth, "cookie:%s", cookie_path);
    assert(tor_control_init(&c, "real", &s, addr, auth, NULL, 0, 0) == 0);
    assert(tor_control_connect_now(&c, rt) == 0);
    fipsd_tor_monitoring m; assert(tor_control_snapshot(&c, &m) && strcmp(m.version, "unknown"));
    printf("real tor %s: SAFECOOKIE authenticated, version %s, bootstrap %u%%: ok\n", addr, m.version, (unsigned)m.bootstrap);
    tor_control_destroy(&c);
}
static GoChannel *finished;
static void run(void *arg)
{
    (void)arg;
    safecookie(); passwords(); replies(); real_tor();
    assert(go_channel_send(finished, finished) == 0);
}
static int start(fipsd_subsystem *sub, fipsd_runtime *r) { (void)sub; (void)r; return 0; }
static void stop(fipsd_subsystem *sub, fipsd_runtime *r) { (void)sub; (void)r; }
int main(void)
{
    dir = fipsd_test_tmpdir(NULL);
    for (size_t i = 0; i < 32; ++i) cookie[i] = (uint8_t)(0x40 + 3 * i);
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.workers = 2; rc.handle_signals = false;
    rt = fipsd_runtime_create(&rc); assert(rt);
    finished = go_channel_create(1); assert(finished);
    fipsd_subsystem sub = {.name = "torctl-test", .start = start, .stop = stop};
    assert(!fipsd_runtime_register(rt, &sub) && !fipsd_runtime_start(rt));
    assert(fipsd_runtime_spawn(rt, run, NULL) == 0);
    assert(receive(finished) == finished);
    fipsd_runtime_shutdown(rt); assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    fipsd_runtime_destroy(rt); go_channel_unref(finished);
    return 0;
}
