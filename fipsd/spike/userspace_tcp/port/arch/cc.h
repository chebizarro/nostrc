#ifndef FIPSD_SPIKE_ARCH_CC_H
#define FIPSD_SPIKE_ARCH_CC_H
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <sys/time.h>
#define LWIP_ERRNO_STDINCLUDE 1
#define LWIP_TIMEVAL_PRIVATE 0
#define LWIP_PLATFORM_DIAG(x) do { printf x; } while (0)
#define LWIP_PLATFORM_ASSERT(x) do { fprintf(stderr, "lwIP assert: %s (%s:%d)\n", x, __FILE__, __LINE__); abort(); } while (0)
#define LWIP_RAND() ((u32_t)arc4random())
#endif
