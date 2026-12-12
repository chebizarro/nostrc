#ifndef FIPSD_GATEWAY_NET_H
#define FIPSD_GATEWAY_NET_H
/* Network setup for the gateway, the port of upstream src/gateway/net.rs
 * (nostrc-iq1n9.3): the IPv6 forwarding and proxy NDP prerequisites, the
 * `local <pool> dev lo` route and the proxy NDP entries for virtual IPs.
 * Routes and neighbour entries are made with `ip`, as upstream does; the
 * runner is injected so tests can stand in for it. Every call here blocks:
 * a fiber reaches them through go_blocking_submit. */
#include "gateway/nat.h"
#include "config/config.h"
#include <nsync.h>

#define FIPSD_GW_SYSCTL_CONF "/proc/sys/net/ipv6/conf"

/* 1 forwarding is on, 0 off, -1 unreadable (errno). path NULL: the sysctl. */
int fipsd_gw_ipv6_forwarding(const char *path);
/* Whether proxy NDP is on for lan_interface under conf: 1 on (all/ or the
 * interface's own proxy_ndp is set), 0 off, -1 when neither file reads. */
int fipsd_gw_proxy_on(const char *conf, const char *lan_interface);
/* Warn when proxy NDP is off for lan_interface. */
void fipsd_gw_check_proxy(const char *lan_interface);
/* The interface's index, 0 when it does not exist. */
uint32_t fipsd_gw_iface_index(const char *name);
/* Wait up to timeout_ms for interface name to exist, woken by rtnetlink link
 * notifications rather than by polling. cancel_fd (or -1) readable ends the
 * wait. 0 found, ETIMEDOUT, ECANCELED, or another errno. */
int fipsd_gw_wait_interface(const char *name, unsigned timeout_ms, int cancel_fd);

/* Run argv: its exit status (0 success), or -1 with errno when it could not
 * run. Its output, stdout and stderr together, is captured into err (what
 * fits; NUL-terminated). */
typedef int (*fipsd_gw_cmd_fn)(void *user, const char *const *argv, char *err, size_t cap);
int fipsd_gw_cmd_spawn(void *user, const char *const *argv, char *err, size_t cap);

/* Owned children of the asynchronous NDP changes. Abort prevents any
 * subsequent spawn and kills every child not yet reaped by its runner. */
typedef struct fipsd_gw_child fipsd_gw_child;
typedef struct fipsd_gw_cmd_group {
    nsync_mu mu;
    fipsd_gw_child *children;
    int abort_read, abort_write;
    bool aborted;
} fipsd_gw_cmd_group;
int fipsd_gw_cmd_group_init(fipsd_gw_cmd_group *group);
void fipsd_gw_cmd_group_clear(fipsd_gw_cmd_group *group);
void fipsd_gw_cmd_group_abort(fipsd_gw_cmd_group *group);
typedef struct fipsd_gw_net {
    char lan_interface[64];
    char pool_cidr[64];
    struct in6_addr *proxy; size_t nproxy, cap; /* proxy NDP entries added this run */
    nsync_mu proxy_mu;                          /* protects entry tracking, not subprocesses */
    fipsd_gw_cmd_group *ndp_group;               /* optional, only for async NDP */
    bool route_added;                           /* added or taken over: cleanup removes it */
    fipsd_gw_cmd_fn run; void *user;
} fipsd_gw_net;
void fipsd_gw_net_init(fipsd_gw_net *net, const char *lan_interface, const char *pool_cidr, fipsd_gw_cmd_fn run, void *user);
void fipsd_gw_net_clear(fipsd_gw_net *net);
/* `ip -6 route add local <pool> dev lo`. An existing route, most likely left
 * by an earlier run that did not clean up, is taken over so this run's
 * cleanup removes it (upstream 61e94307). 0, or -1 with err. */
int fipsd_gw_net_add_pool_route(fipsd_gw_net *net, char *err, size_t cap);
int fipsd_gw_net_add_proxy_ndp(fipsd_gw_net *net, const struct in6_addr *addr, char *err, size_t cap);
int fipsd_gw_net_remove_proxy_ndp(fipsd_gw_net *net, const struct in6_addr *addr, char *err, size_t cap);
/* Remove every proxy NDP entry on the LAN interface that lies inside the
 * pool, whoever added it (`ip -6 neigh show proxy dev <lan>`), and return
 * how many were removed; entries outside the pool are left alone. An earlier
 * run that did not clean up leaves entries no later run would otherwise
 * remove. Run at start, before any address is issued, and at cleanup
 * (upstream sweep_proxy). */
size_t fipsd_gw_net_sweep_proxy(fipsd_gw_net *net);
/* Remove every proxy entry added this run, sweep the pool's, and remove the
 * route added or taken over this run. */
void fipsd_gw_net_cleanup(fipsd_gw_net *net);
/* Whether addr lies inside cidr (`addr/len`); false when cidr does not parse. */
bool fipsd_gw_in_cidr(const struct in6_addr *addr, const char *cidr);
/* The interface `ip -6 route get <addr>` names after `dev`: 1 with it in dev,
 * 0 when the answer names none, -1 when the lookup failed (err). */
int fipsd_gw_net_route_dev(fipsd_gw_net *net, const struct in6_addr *addr, char *dev, size_t dev_cap, char *err, size_t cap);
/* Warn about each port forward whose target the host routes out of mesh_if,
 * the daemon's TUN, and return how many there were (upstream 381f1f8d
 * warn_mesh_forwards): the forward chain drops mesh traffic that would leave
 * by the mesh again, so such a forward loads and installs its rule but never
 * carries a connection. A warning, not a refusal; an unanswered lookup is not
 * checked. */
/* gateway.conntrack is removed and ignored (upstream 381f1f8d, cf3eade6): it
 * never had an effect, the host's own conntrack timeouts apply. A config
 * that sets it still loads; this names each key set, comma-separated, into
 * out and returns how many, and fips-gateway warns once at start. */
size_t fipsd_gw_conntrack_keys(const fipsd_config *config, char *out, size_t cap);
size_t fipsd_gw_net_warn_mesh_forwards(fipsd_gw_net *net, const fipsd_gw_port_forward *forwards, size_t n, const char *mesh_if);

/* Proxy NDP outcomes, latched per direction; an error naming its address
 * counts as the same error for every address. */
typedef struct fipsd_gw_ndp_log { fipsd_gw_retry_log add, remove; } fipsd_gw_ndp_log;
fipsd_gw_retry_report fipsd_gw_ndp_observe(fipsd_gw_ndp_log *log, bool add, const struct in6_addr *addr, int rc, const char *err);
/* Log an outcome as upstream's report_proxy_ndp. */
void fipsd_gw_report_proxy_ndp(fipsd_gw_retry_report report, bool add, const struct in6_addr *addr, int rc, const char *err);
#endif
