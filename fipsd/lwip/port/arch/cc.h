#ifndef FIPSD_LWIP_ARCH_CC_H
#define FIPSD_LWIP_ARCH_CC_H
/* Compiler and platform glue for fipsd's lwIP build (nostrc-n64iq.2). */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define LWIP_ERRNO_STDINCLUDE 1
#define LWIP_TIMEVAL_PRIVATE 0
#define LWIP_PLATFORM_DIAG(x) do { printf x; } while (0)
#define LWIP_PLATFORM_ASSERT(x) \
    do { fprintf(stderr, "lwIP assert: %s (%s:%d)\n", x, __FILE__, __LINE__); abort(); } while (0)
/* TCP initial sequence numbers and ephemeral ports: libsodium's CSPRNG. */
uint32_t fipsd_lwip_port_rand(void);
#define LWIP_RAND() ((u32_t)fipsd_lwip_port_rand())
#endif
