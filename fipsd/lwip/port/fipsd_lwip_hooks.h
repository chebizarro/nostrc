#ifndef FIPSD_LWIP_HOOKS_H
#define FIPSD_LWIP_HOOKS_H
/* lwIP hooks (LWIP_HOOK_FILENAME in fipsd_lwipopts.h). */
struct netif;
struct ip6_addr;
/* LWIP_HOOK_IP6_ROUTE: the netif that holds the source address, or NULL.
 * The userspace stack (fipsd/src/ustack) gives each packet pipe, one per node,
 * its own netif carrying that node's fd00::/8 address. lwIP's own routing
 * treats every configured address as on-link (an implied /64) before it looks
 * at the source, so with two nodes in one process a SYN from A to B's address
 * would leave through B's pipe instead of A's and never cross the mesh. With
 * one netif lwIP returns before consulting the hook. */
struct netif *fipsd_lwip_route_by_source(const struct ip6_addr *src, const struct ip6_addr *dest);
#endif
