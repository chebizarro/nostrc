/* A full packet pipe returns ERR_MEM, leaving the first segment unsent.
 * The time waiting for a writable pipe is not time on the wire. */
#define _DEFAULT_SOURCE 1
#define _DARWIN_C_SOURCE 1
#include <assert.h>
#include <stdbool.h>
#include "lwip/init.h"
#include "lwip/netif.h"
#include "lwip/priv/tcp_priv.h"

static bool full = true;
static unsigned accepted;

static err_t output(struct netif *n, struct pbuf *packet, const ip6_addr_t *dst)
{
    (void)n; (void)packet; (void)dst;
    if (full) return ERR_MEM;
    ++accepted;
    return ERR_OK;
}

static err_t init(struct netif *n)
{
    n->output_ip6 = output;
    n->mtu = 1280;
    return ERR_OK;
}

int main(void)
{
    struct netif n = {0};
    ip_addr_t local, remote;
    lwip_init();
    tcp_slowtmr(); /* a nonzero tick gives rttest a distinguishable sample */
    assert(ipaddr_aton("fd00::1", &local) && ipaddr_aton("fd00::2", &remote));
    assert(netif_add_noaddr(&n, NULL, init, NULL));
    netif_ip6_addr_set(&n, 0, ip_2_ip6(&local));
    netif_ip6_addr_set_state(&n, 0, IP6_ADDR_PREFERRED);
    netif_set_default(&n);
    netif_set_link_up(&n);
    netif_set_up(&n);

    struct tcp_pcb *p = tcp_new_ip_type(IPADDR_TYPE_V6);
    assert(p && tcp_bind(p, &local, 0) == ERR_OK);
    assert(tcp_connect(p, &remote, 1000, NULL) == ERR_OK);
    assert(p->unsent && !p->unacked && !accepted);
    assert(p->rtime == -1 && !p->rttest);
    tcp_slowtmr();
    assert(p->rtime == -1 && !p->nrtx);

    full = false;
    assert(tcp_output(p) == ERR_OK && !p->unsent && p->unacked && accepted == 1);
    assert(p->rtime == 0 && p->rttest == tcp_ticks);
    tcp_slowtmr();
    assert(accepted == 1 && p->rtime == 1 && !p->nrtx);
    tcp_abort(p);
    netif_remove(&n);
    return 0;
}
