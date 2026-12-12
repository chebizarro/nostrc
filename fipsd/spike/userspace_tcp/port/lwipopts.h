#ifndef FIPSD_SPIKE_LWIPOPTS_H
#define FIPSD_SPIKE_LWIPOPTS_H
/* Spike nostrc-28k61: fipsd's lwIP configuration (fipsd/lwip/port) plus a
 * route hook, needed only because the in-process test puts two nodes' netifs
 * in one lwIP instance. Production has one instance per process and no hook. */
#include "fipsd_lwipopts.h"
#define LWIP_HOOK_FILENAME          "ustack_hooks.h"
#define LWIP_HOOK_IP6_ROUTE(src, dest) ustack_route_hook((src), (dest))
#endif
