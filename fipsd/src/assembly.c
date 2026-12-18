#include "assembly.h"
#include "log.h"
#include "node/lifecycle/drain.h"
#include "node/status.h"
#include "tun/lifecycle.h"
#include "tun/status.h"
#include "ipv6/shim.h"
#include <fips/proto/framing.h>
#include "native/api.h"
#include "transport/udp/udp.h"
#include "transport/ethernet/ethernet.h"
#include "transport/tcp/tcp.h"
#include "transport/tor/tor.h"
#include "transport/nym/nym.h"
#include "transport/ble/ble.h"
#include "nostr/runtime.h"
#include "mdns/mdns.h"
#include <stdlib.h>

/* These lines moved here from main.c and keep the module tag operators and
 * log checks know them by. */
#define MODULE "main"

struct fipsd_assembly {
    GoSwap *snapshots;
    fipsd_node_handlers *handlers;
    fipsd_node_options node_options;   /* the node keeps pointers into it */
    fipsd_node *node;
    fipsd_transport *udp[FIPSD_TRANSPORT_MAX], *ethernet[FIPSD_TRANSPORT_MAX], *tcp[FIPSD_TRANSPORT_MAX];
    fipsd_transport *tor[FIPSD_TRANSPORT_MAX], *nym[FIPSD_TRANSPORT_MAX], *ble[FIPSD_TRANSPORT_MAX];
    size_t udp_count, ethernet_count, tcp_count, tor_count, nym_count, ble_count;
    bool udp_ok, tcp_ok, nym_ok, ble_ok;
    fipsd_subsystem *node_subsystem;
    fipsd_control_provider provider;
    bool tun_enabled, native_enabled, nostr_enabled, lan_enabled;
    fipsd_tun *tun;
    fipsd_tun_service tun_service;     /* registered: lives as long as the runtime */
    fipsd_ipv6_shim *shim;
    bool userspace;                    /* the host is the userspace stack on a packet pipe */
    fipsd_ipv6_pipe *pipe;
    fipsd_ustack *ustack;
    fipsd_native_api *native;
    fipsd_nostr_node_driver nostr_driver;
    fipsd_nostr_runtime *rendezvous;
    fipsd_mdns_service *mdns;
};

fipsd_assembly *fipsd_assembly_create(const fipsd_config *config, GoSwap *snapshots)
{
    return fipsd_assembly_create_with(config, snapshots, NULL);
}

fipsd_assembly *fipsd_assembly_create_with(const fipsd_config *config, GoSwap *snapshots,
                                           const fipsd_assembly_options *options)
{
    fipsd_assembly *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    a->snapshots = snapshots;
    /* Protocol handlers run on the node's dispatcher fiber (nostrc-9keoz.6);
     * the control provider reads their published snapshots. */
    fipsd_node_handlers_config handlers_config;
    fipsd_node_handlers_config_default(&handlers_config);
    a->handlers = fipsd_node_handlers_create(&handlers_config);
    if (a->handlers) fipsd_node_handlers_install(a->handlers, &a->node_options);
    /* Graceful drain (nostrc-qtpj9.9): the shutdown Disconnect at drain entry. */
    if (a->handlers && !a->node_options.drain) a->node_options.drain = fipsd_lifecycle_drain_via_handlers;
    a->node = a->handlers ? fipsd_node_create(snapshots, &a->node_options) : NULL;
    fipsd_transport_registry *transports = a->node ? fipsd_node_transports(a->node) : NULL;
    a->udp_ok = a->node && fipsd_udp_register_config(transports, config, a->udp, &a->udp_count) == 0;
    bool ethernet_ok = a->udp_ok && fipsd_ethernet_register_config(transports, config, a->ethernet, &a->ethernet_count) == 0;
    a->tcp_ok = ethernet_ok && fipsd_tcp_register_config(transports, config, a->tcp, &a->tcp_count) == 0;
    /* Proxied stream owners (nostrc-gfi8h.4): Tor always, Nym when built in. */
    bool tor_ok = a->tcp_ok && fipsd_tor_register_config(transports, config, a->tor, &a->tor_count) == 0;
    a->nym_ok = tor_ok && fipsd_nym_register_config(transports, config, a->nym, &a->nym_count) == 0;
    /* BLE (nostrc-gfi8h.6.1) over this build's platform backend; without one a
     * configured instance is ignored with a warning, as upstream. */
    a->ble_ok = a->nym_ok && fipsd_ble_register_config(transports, config, a->ble, &a->ble_count) == 0;
    /* Asking for the subsystem seals the transport registry. */
    a->node_subsystem = a->udp_ok ? fipsd_node_subsystem(a->node) : NULL;
    a->provider = a->handlers ? fipsd_node_handlers_provider(a->handlers) : (fipsd_control_provider){0};
    a->userspace = options && options->userspace_stack;
    a->tun_enabled = !a->userspace && fipsd_config_bool(fipsd_config_get(config, "tun.enabled"));
    fipsd_tun_config tun_config = {
        .name = fipsd_config_string(fipsd_config_get(config, "tun.name")),
        .mtu = (uint16_t)fipsd_config_uint(fipsd_config_get(config, "tun.mtu")),
        .transport_mtu = fipsd_tun_transport_mtu(config)};
    a->tun = a->tun_enabled ? fipsd_tun_create(&tun_config, NULL, NULL) : NULL;
    if (a->tun) fipsd_tun_service_init(&a->tun_service, a->tun, a->node);
    if (a->tun) a->provider = fipsd_tun_provider(a->tun, a->provider);
    /* The embedded host (nostrc-n64iq.3): the shim on a packet pipe, lwIP behind it. */
    a->pipe = a->userspace ? fipsd_ipv6_pipe_create(&(fipsd_ipv6_pipe_config){0}) : NULL;
    if (a->tun || a->pipe) {
        /* The packet adapter between the host's frames and the node's
         * sessions (nostrc-9nxwk.2); seeded with the configured transport
         * budget, the device's own MTU input. */
        uint32_t budget = tun_config.transport_mtu > UINT16_MAX ? UINT16_MAX : tun_config.transport_mtu;
        fipsd_ipv6_shim_config shim_config = {.tun = a->tun, .pipe = a->pipe, .node = a->pipe ? a->node : NULL,
            .handlers = a->handlers, .passthrough = a->pipe && options ? options->notices : NULL,
            .passthrough_control_only = a->pipe && options && options->notices,
            .payload_limit = fips_framing_payload_limit((uint16_t)budget),
            .host_queue = (size_t)fipsd_config_uint(fipsd_config_get(config, "node.buffers.host_channel")),
            .firewall_scope_check = a->tun != NULL};
        a->shim = a->handlers ? fipsd_ipv6_shim_create(&shim_config) : NULL;
        if (a->shim && a->tun) fipsd_tun_service_set_shim(&a->tun_service, a->shim);
    }
    fipsd_ustack_config ustack_config = {.quiesce_ms = options ? options->quiesce_ms : 0};
    a->ustack = a->pipe && a->shim ? fipsd_ustack_create(&ustack_config) : NULL;
    if (a->ustack && fipsd_ustack_attach(a->ustack, a->pipe) != 0) { fipsd_ustack_destroy(a->ustack); a->ustack = NULL; }
    /* Native datagram API (nostrc-9nxwk.4): off by default; layers its
     * flows and listeners onto the control snapshot for show_native_flows. */
    a->native_enabled = fipsd_config_bool(fipsd_config_get(config, "node.native_api.enabled"));
    a->native = a->native_enabled && a->node && a->handlers ? fipsd_native_api_create(snapshots, a->node, a->handlers) : NULL;
    if (a->native) a->provider = fipsd_native_api_provider(a->native, a->provider);
    a->nostr_enabled = fipsd_config_bool(fipsd_config_get(config, "node.rendezvous.nostr.enabled"));
    a->rendezvous = a->nostr_enabled && a->node ? fipsd_nostr_runtime_create(config, NULL,
        fipsd_node_get_context(a->node), fipsd_nostr_node_driver_init(&a->nostr_driver,
            fipsd_node_get_context(a->node), a->handlers, fipsd_node_transports(a->node))) : NULL;
    /* mDNS LAN rendezvous (nostrc-9nxwk.5): off by default, as upstream. */
    a->lan_enabled = fipsd_config_bool(fipsd_config_get(config, "node.rendezvous.lan.enabled"));
    a->mdns = a->lan_enabled && a->node && a->handlers ? fipsd_mdns_service_create(snapshots, a->node, a->handlers) : NULL;
    return a;
}

int fipsd_assembly_register(fipsd_assembly *a, fipsd_runtime *rt, fipsd_subsystem *const *after_host, size_t after_host_count)
{
    if (!a || !rt || !a->node_subsystem || !a->udp_ok || !a->tcp_ok || !a->nym_ok || !a->ble_ok ||
        (a->tun_enabled && !a->tun) || (a->tun && !a->shim) || (a->userspace && !a->ustack))
        return -1;
    if (fipsd_runtime_register(rt, a->node_subsystem) != 0) return -1;
    if (a->tun && fipsd_runtime_register(rt, &a->tun_service.subsystem) != 0) return -1;
    if (a->ustack && (fipsd_runtime_register(rt, fipsd_ipv6_shim_subsystem(a->shim)) != 0 ||
                      fipsd_runtime_register(rt, fipsd_ustack_subsystem(a->ustack)) != 0))
        return -1;
    for (size_t i = 0; i < after_host_count; ++i)
        if (after_host[i] && fipsd_runtime_register(rt, after_host[i]) != 0) return -1;
    if (a->native_enabled && (!a->native || fipsd_runtime_register(rt, fipsd_native_api_subsystem(a->native)) != 0)) return -1;
    if (a->nostr_enabled && (!a->rendezvous || fipsd_runtime_register(rt, fipsd_nostr_runtime_subsystem(a->rendezvous)) != 0)) return -1;
    if (a->lan_enabled && (!a->mdns || fipsd_runtime_register(rt, fipsd_mdns_service_subsystem(a->mdns)) != 0)) return -1;
    return 0;
}

void fipsd_assembly_started(fipsd_assembly *a)
{
    GoRefPtr node_status = fipsd_node_status_load(fipsd_node_status_slot(a->node));
    const fipsd_node_status *state = node_status.ptr;
    /* A start that resolved FAILED has already failed fipsd_runtime_start. */
    if (state && state->state == FIPSD_NODE_DEGRADED)
        FIPSD_WARN(MODULE, "node degraded: serving without one or more configured children");
    if (fipsd_node_handlers_dial_configured(a->handlers) != 0)
        FIPSD_WARN(MODULE, "configured peers could not be queued for dialing");
    go_refptr_release(&node_status);
}

void fipsd_assembly_destroy(fipsd_assembly *a)
{
    if (!a) return;
    fipsd_ustack_destroy(a->ustack);
    fipsd_ipv6_shim_destroy(a->shim);
    fipsd_ipv6_pipe_destroy(a->pipe);
    fipsd_native_api_destroy(a->native);
    fipsd_tun_destroy(a->tun);
    fipsd_nostr_runtime_destroy(a->rendezvous);
    fipsd_mdns_service_destroy(a->mdns);
    fipsd_node_destroy(a->node);
    fipsd_node_handlers_destroy(a->handlers);
    for (size_t i = 0; i < a->udp_count; ++i) fipsd_udp_destroy(a->udp[i]);
    for (size_t i = 0; i < a->ethernet_count; ++i) fipsd_ethernet_destroy(a->ethernet[i]);
    for (size_t i = 0; i < a->tcp_count; ++i) fipsd_tcp_destroy(a->tcp[i]);
    for (size_t i = 0; i < a->tor_count; ++i) fipsd_tor_destroy(a->tor[i]);
    for (size_t i = 0; i < a->nym_count; ++i) fipsd_nym_destroy(a->nym[i]);
    for (size_t i = 0; i < a->ble_count; ++i) fipsd_ble_destroy(a->ble[i]);
    free(a);
}

fipsd_node_handlers *fipsd_assembly_handlers(const fipsd_assembly *a) { return a ? a->handlers : NULL; }
fipsd_node *fipsd_assembly_node(const fipsd_assembly *a) { return a ? a->node : NULL; }
fipsd_tun *fipsd_assembly_tun(const fipsd_assembly *a) { return a ? a->tun : NULL; }
fipsd_ipv6_pipe *fipsd_assembly_pipe(const fipsd_assembly *a) { return a ? a->pipe : NULL; }
fipsd_ustack *fipsd_assembly_ustack(const fipsd_assembly *a) { return a ? a->ustack : NULL; }
fipsd_ipv6_shim *fipsd_assembly_shim(const fipsd_assembly *a) { return a ? a->shim : NULL; }
fipsd_mdns_service *fipsd_assembly_mdns(const fipsd_assembly *a) { return a ? a->mdns : NULL; }
fipsd_nostr_runtime *fipsd_assembly_rendezvous(const fipsd_assembly *a) { return a ? a->rendezvous : NULL; }
fipsd_control_provider fipsd_assembly_provider(const fipsd_assembly *a)
{ return a ? a->provider : (fipsd_control_provider){0}; }
