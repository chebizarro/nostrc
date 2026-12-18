/* mDNS/DNS-SD LAN rendezvous needs multicast interface enumeration that is
 * not yet ported to this platform; node.rendezvous.lan.enabled fails start-up. */
#include "mdns/mdns.h"
#include "log.h"
#include <errno.h>
fipsd_mdns_service *fipsd_mdns_service_create(GoSwap *configs, fipsd_node *node, fipsd_node_handlers *handlers)
{
    (void)configs; (void)node; (void)handlers;
    FIPSD_ERROR("mdns", "node.rendezvous.lan.enabled: mDNS LAN rendezvous is not available on this platform yet");
    errno = ENOTSUP;
    return NULL;
}
fipsd_subsystem *fipsd_mdns_service_subsystem(fipsd_mdns_service *s) { (void)s; return NULL; }
void fipsd_mdns_service_destroy(fipsd_mdns_service *s) { (void)s; }

fipsd_mdns_service *fipsd_mdns_report_create(GoSwap *configs, const fips_secp *secp, const fipsd_netmon_source *source)
{
    (void)secp; (void)source;
    return fipsd_mdns_service_create(configs, NULL, NULL);
}
int fipsd_mdns_enable_snapshot(fipsd_mdns_service *s, void (*changed)(void *), void *user)
{
    (void)s; (void)changed; (void)user;
    return ENOTSUP;
}
int fipsd_mdns_snapshot(fipsd_mdns_service *s, fips_lan_snapshot *out)
{
    (void)s; (void)out;
    return ENOTSUP;
}
