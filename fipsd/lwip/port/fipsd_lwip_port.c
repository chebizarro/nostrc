/* What lwIP asks its host for (nostrc-n64iq.2): a millisecond clock for its
 * timers and a random source for initial sequence numbers and ports. */
#include <sodium.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif
#include "lwip/opt.h"
#include "lwip/sys.h"

u32_t sys_now(void)
{
#ifdef _WIN32
    return (u32_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
#endif
}

uint32_t fipsd_lwip_port_rand(void)
{
    return randombytes_random();
}
