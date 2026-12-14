#include "nostr/sweep_wait.h"

#if defined(_WIN32)
bool fn_sweep_wait_init(fn_sweep_wait *stop)
{
    *stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    return *stop != NULL;
}
int fn_sweep_wait_for(fn_sweep_wait *stop, int ms)
{
    DWORD result = WaitForSingleObject(*stop, (DWORD)ms);
    return result == WAIT_OBJECT_0 ? 1 : result == WAIT_TIMEOUT ? 0 : -1;
}
void fn_sweep_wait_stop(fn_sweep_wait *stop) { SetEvent(*stop); }
void fn_sweep_wait_destroy(fn_sweep_wait *stop) { CloseHandle(*stop); }
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

bool fn_sweep_wait_init(fn_sweep_wait *stop)
{
    if (pipe(*stop) != 0) return false;
    if (fcntl((*stop)[0], F_SETFD, FD_CLOEXEC) == 0 &&
        fcntl((*stop)[1], F_SETFD, FD_CLOEXEC) == 0) return true;
    fn_sweep_wait_destroy(stop);
    return false;
}
int fn_sweep_wait_for(fn_sweep_wait *stop, int ms)
{
    struct pollfd fd = {.fd = (*stop)[0], .events = POLLIN};
    int rc = poll(&fd, 1, ms);
    return rc < 0 && errno == EINTR ? 0 : rc;
}
void fn_sweep_wait_stop(fn_sweep_wait *stop)
{
    close((*stop)[1]);
    (*stop)[1] = -1;
}
void fn_sweep_wait_destroy(fn_sweep_wait *stop)
{
    if ((*stop)[1] >= 0) close((*stop)[1]);
    close((*stop)[0]);
}
#endif
