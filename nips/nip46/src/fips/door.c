#include "door.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int door_set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    if (flags == -1 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) return errno;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) == -1) return errno;
    return 0;
}

int door_wake_open(DoorWake *wake)
{
    int fds[2];
    if (pipe(fds)) return errno;
    int rc = door_set_nonblocking(fds[0]);
    if (!rc) rc = door_set_nonblocking(fds[1]);
    if (rc) { close(fds[0]); close(fds[1]); return rc; }
    *wake = (DoorWake){fds[0], fds[1]};
    return 0;
}

void door_wake_close(DoorWake *wake)
{
    if (wake->rd >= 0) close(wake->rd);
    if (wake->wr >= 0) close(wake->wr);
    *wake = (DoorWake){-1, -1};
}

void door_wake_signal(const DoorWake *wake)
{
    char byte = 0;
    while (write(wake->wr, &byte, 1) < 0 && errno == EINTR) {}
}

void door_wake_drain(const DoorWake *wake)
{
    char buf[64];
    ssize_t n;
    do { n = read(wake->rd, buf, sizeof buf); } while (n > 0 || (n < 0 && errno == EINTR));
}

int64_t door_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

struct timespec door_until(int64_t ms)
{
    return (struct timespec){(time_t)(ms / 1000), (long)(ms % 1000) * 1000000};
}

int door_wait_ms(int64_t now, int64_t deadline)
{
    if (deadline == INT64_MAX) return -1;
    if (deadline <= now) return 0;
    return deadline - now > INT_MAX ? INT_MAX : (int)(deadline - now);
}

int door_frame(DoorFrame *f, Nip46Ws *ws, Nip46WsEvent op, const void *bytes, size_t len, int64_t deadline)
{
    int rc = nip46_ws_encode(ws, op, bytes, len, &f->bytes, &f->len);
    if (!rc) { f->off = 0; f->deadline = deadline; }
    return rc;
}

int door_text(DoorFrame *f, Nip46Ws *ws, json_t *message, int64_t deadline)
{
    char *text = message ? json_dumps(message, JSON_COMPACT) : NULL;
    json_decref(message);
    if (!text) return ENOMEM;
    int rc = door_frame(f, ws, NIP46_WS_TEXT, text, strlen(text), deadline);
    free(text);
    return rc;
}

void door_frame_clear(DoorFrame *f)
{
    free(f->bytes);
    *f = (DoorFrame){0};
}
