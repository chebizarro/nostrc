#ifndef FIPSD_SPIKE_USTACK_HOOKS_H
#define FIPSD_SPIKE_USTACK_HOOKS_H
/* Picks the outgoing netif by source address before lwIP's on-link check, so
 * that, with several nodes' netifs in one stack, a SYN from node A to node B's
 * fd00:: address leaves through A's packet pipe instead of short-circuiting. */
struct netif;
struct ip6_addr;
struct netif *ustack_route_hook(const struct ip6_addr *src, const struct ip6_addr *dest);
#endif
