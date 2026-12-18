#ifndef FIPSD_ASSEMBLY_H
#define FIPSD_ASSEMBLY_H
/* The FIPS node assembly (nostrc-n64iq.6): everything that makes a running
 * node out of a loaded configuration, shared by fipsd's main and the embedded
 * node library (nostrc-n64iq.7) so the two cannot drift. It builds, in this
 * order, the protocol handlers (with the graceful-drain Disconnect), the node,
 * the transports (UDP, Ethernet, TCP, Tor, Nym, BLE), the host interface, the
 * native datagram API (node.native_api.enabled),
 * the Nostr rendezvous runtime and node driver (node.rendezvous.nostr.enabled)
 * and mDNS (node.rendezvous.lan.enabled), and chains the control provider
 * (handlers, then TUN, then native API).
 *
 * The host interface is the TUN device and its IPv6 shim (tun.enabled; fipsd),
 * or, with fipsd_assembly_options.userspace_stack (the embedded node), a
 * packet pipe, the shim on it and the userspace TCP stack (ustack/ustack.h)
 * whatever tun.enabled says: no device, no privilege, streams as descriptors.
 *
 * The host keeps what belongs to a daemon: logging and its file, the umask,
 * loading and reloading the configuration (fipsd_config_service, SIGHUP), the
 * .fips DNS responder, the control socket and the runtime itself (signals,
 * Windows service hooks). Its subsystems go around the assembly's: before it
 * (configuration reload), between its host interface and the rest (the DNS
 * responder reads the TUN's mesh side at start) and after it (control).
 *
 * Lifecycle: create -> register into the host's runtime -> runtime start ->
 * started() -> runtime run -> runtime destroy -> destroy. */
#include "config/config.h"
#include "control/control.h"
#include "node/context.h"
#include "node/handlers/handlers.h"
#include "runtime.h"
#include "tun/tun.h"
#include "ipv6/pipe.h"
#include "ipv6/shim.h"
#include "ustack/ustack.h"

typedef struct fipsd_assembly fipsd_assembly;

/* `config` is the snapshot `snapshots` holds; both outlive the assembly.
 * A piece that cannot be built (an invalid transport, a failed allocation)
 * is not reported here: fipsd_assembly_register() refuses the assembly, as
 * the daemon's start-up always has. NULL only when out of memory. */
fipsd_assembly *fipsd_assembly_create(const fipsd_config *config, GoSwap *snapshots);
typedef struct fipsd_assembly_options {
    bool userspace_stack;   /* a packet pipe and the userspace TCP stack instead of a TUN */
    unsigned quiesce_ms;    /* with it: the graceful stop's stream quiesce bound; 0: the stack's default */
    /* With it: the node's control notices (no datagrams) the shim does not
     * consume (owned fipsd_node_notice *, released with
     * fipsd_node_notice_free; a full channel drops them and counts the
     * shim's passthrough_drops), for the embedded node's events; NULL frees
     * them. */
    GoChannel *notices;
} fipsd_assembly_options;
/* fipsd_assembly_create with options (NULL: fipsd's defaults). One userspace
 * stack per process: a second one makes fipsd_assembly_register() refuse. */
fipsd_assembly *fipsd_assembly_create_with(const fipsd_config *config, GoSwap *snapshots,
                                           const fipsd_assembly_options *options);
/* After the runtime is destroyed: every piece, in dependency order. NULL is a no-op. */
void fipsd_assembly_destroy(fipsd_assembly *assembly);

/* Registers, in order: the node; the host interface (the TUN service when
 * tun.enabled; with the userspace stack, the shim's subsystem and then the
 * stack's, so a graceful drain quiesces and stops the stack, then stops the
 * shim, which carries the pipe's last packets into the node, and then drains
 * the node); then the host's `after_host` subsystems (NULL entries skipped);
 * the native API, the
 * Nostr rendezvous runtime and mDNS when enabled. 0, or -1 when a required
 * piece is missing or a registration fails (the host reports start-up
 * failure). Register host subsystems that must start first before this call,
 * and the control socket after it. */
int fipsd_assembly_register(fipsd_assembly *assembly, fipsd_runtime *runtime,
                            fipsd_subsystem *const *after_host, size_t after_host_count);
/* After fipsd_runtime_start() succeeded: warns about a degraded node and
 * queues the configured peers for dialing. */
void fipsd_assembly_started(fipsd_assembly *assembly);

/* NULL when the handlers could not be created. */
fipsd_node_handlers *fipsd_assembly_handlers(const fipsd_assembly *assembly);
fipsd_node *fipsd_assembly_node(const fipsd_assembly *assembly);
/* NULL unless tun.enabled (and the device could be created). */
fipsd_tun *fipsd_assembly_tun(const fipsd_assembly *assembly);
/* NULL unless the userspace stack was asked for (and could be created). */
fipsd_ipv6_pipe *fipsd_assembly_pipe(const fipsd_assembly *assembly);
fipsd_ustack *fipsd_assembly_ustack(const fipsd_assembly *assembly);
/* The IPv6 shim on the TUN or the pipe; NULL without a host interface. */
fipsd_ipv6_shim *fipsd_assembly_shim(const fipsd_assembly *assembly);
/* The Nostr rendezvous runtime; NULL unless node.rendezvous.nostr.enabled
 * (and it could be created on this platform). */
struct fipsd_nostr_runtime *fipsd_assembly_rendezvous(const fipsd_assembly *assembly);
struct fipsd_mdns_service *fipsd_assembly_mdns(const fipsd_assembly *assembly);
/* The chained control provider; meaningful only with handlers. */
fipsd_control_provider fipsd_assembly_provider(const fipsd_assembly *assembly);
#endif
