#ifndef FIPSD_NOSTR_SWEEP_WAIT_H
#define FIPSD_NOSTR_SWEEP_WAIT_H

#include <stdbool.h>
#if defined(_WIN32)
#include <winsock2.h>
#include <windows.h>
typedef HANDLE fn_sweep_wait;
#else
typedef int fn_sweep_wait[2];
#endif

/* The actor owns this wait source. Signal it before joining the timer
 * worker, and destroy it after the join. The wait is relative on both OSes.
 * fn_sweep_wait_for returns 0 on elapsed/interrupted, 1 on stop, -1 on error. */
bool fn_sweep_wait_init(fn_sweep_wait *stop);
int fn_sweep_wait_for(fn_sweep_wait *stop, int ms);
void fn_sweep_wait_stop(fn_sweep_wait *stop);
void fn_sweep_wait_destroy(fn_sweep_wait *stop);

#endif
