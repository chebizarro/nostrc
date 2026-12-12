#include "ipv6/pipe.h"
#include "fiber_errno.h"
#include "select.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

struct fipsd_ipv6_pipe {
    uint16_t mtu;
    GoChannel *outbound, *inbound;     /* host -> shim reader; shim writer -> host */
    GoChannel *writable;               /* capacity 1: room toward the mesh again */
    _Atomic bool attached, open, addressed;
    _Atomic bool want_room;            /* a send was refused EAGAIN since the last wake */
    uint8_t address[16];               /* written before `addressed` is released */
    const _Atomic uint64_t *_Atomic host_drops;
    _Atomic uint64_t sent, send_full, send_closed, drained, received;
};
#define COUNT(p, f) atomic_fetch_add_explicit(&(p)->f, 1, memory_order_relaxed)

/* A refused sender arms want_room and then tries once more; the reader takes
 * a packet and then disarms. Either the reader's exchange sees the flag (and
 * wakes the sender) or the sender's retry sees the room the reader made. */
static void wake_writer(fipsd_ipv6_pipe *p)
{
    if (atomic_exchange(&p->want_room, false)) (void)go_channel_try_send(p->writable, p);
}
static void free_all(GoChannel *c)
{
    void *v;
    while (go_channel_try_receive(c, &v) == 0) free(v);
}
fipsd_ipv6_pipe *fipsd_ipv6_pipe_create(const fipsd_ipv6_pipe_config *cfg)
{
    uint16_t mtu = cfg && cfg->mtu ? cfg->mtu : FIPSD_IPV6_PIPE_MTU_DEFAULT;
    if (mtu < FIPSD_IPV6_PIPE_MTU_DEFAULT) { errno = EINVAL; return NULL; }
    size_t depth = cfg && cfg->depth ? cfg->depth : FIPSD_IPV6_HOST_QUEUE_DEFAULT;
    fipsd_ipv6_pipe *p = calloc(1, sizeof *p);
    if (!p) { errno = ENOMEM; return NULL; }
    p->mtu = mtu;
    p->outbound = go_channel_create(depth); p->inbound = go_channel_create(depth);
    p->writable = go_channel_create(1);
    if (!p->outbound || !p->inbound || !p->writable) { fipsd_ipv6_pipe_destroy(p); errno = ENOMEM; return NULL; }
    return p;
}
void fipsd_ipv6_pipe_destroy(fipsd_ipv6_pipe *p)
{
    if (!p) return;
    if (p->outbound) { free_all(p->outbound); go_channel_unref(p->outbound); }
    if (p->inbound) { free_all(p->inbound); go_channel_unref(p->inbound); }
    if (p->writable) go_channel_unref(p->writable);
    free(p);
}

int fipsd_ipv6_pipe_send(fipsd_ipv6_pipe *p, const uint8_t *packet, size_t len)
{
    if (!p || !packet || !len) { fipsd_io_set_errno(EINVAL); return -1; }
    if (len > p->mtu) { fipsd_io_set_errno(EMSGSIZE); return -1; }
    if (!atomic_load_explicit(&p->open, memory_order_acquire)) { COUNT(p, send_closed); fipsd_io_set_errno(EPIPE); return -1; }
    fipsd_ipv6_packet *pk = malloc(sizeof *pk + len);
    if (!pk) { fipsd_io_set_errno(ENOMEM); return -1; }
    pk->len = len; memcpy(pk->bytes, packet, len);
    if (go_channel_try_send(p->outbound, pk) != 0) {
        atomic_store(&p->want_room, true);
        if (go_channel_try_send(p->outbound, pk) != 0) { free(pk); COUNT(p, send_full); fipsd_io_set_errno(EAGAIN); return -1; }
    }
    COUNT(p, sent);
    return 0;
}
GoChannel *fipsd_ipv6_pipe_inbound(fipsd_ipv6_pipe *p) { return p->inbound; }
GoChannel *fipsd_ipv6_pipe_writable(fipsd_ipv6_pipe *p) { return p->writable; }
fipsd_ipv6_packet *fipsd_ipv6_pipe_try_receive(fipsd_ipv6_pipe *p)
{
    void *v = NULL;
    return go_channel_try_receive(p->inbound, &v) == 0 ? v : NULL;
}
void fipsd_ipv6_packet_free(fipsd_ipv6_packet *packet) { free(packet); }
uint16_t fipsd_ipv6_pipe_mtu(const fipsd_ipv6_pipe *p) { return p->mtu; }
bool fipsd_ipv6_pipe_address(const fipsd_ipv6_pipe *p, fips_ipv6_address *out)
{
    if (!p || !atomic_load_explicit(&p->addressed, memory_order_acquire)) return false;
    if (out) memcpy(out->bytes, p->address, 16);
    return true;
}
fipsd_ipv6_pipe_counters fipsd_ipv6_pipe_counters_read(const fipsd_ipv6_pipe *p)
{
#define LOAD(f) atomic_load_explicit(&p->f, memory_order_relaxed)
    const _Atomic uint64_t *drops = atomic_load_explicit(&p->host_drops, memory_order_acquire);
    return (fipsd_ipv6_pipe_counters){.sent = LOAD(sent), .send_full = LOAD(send_full), .send_closed = LOAD(send_closed),
        .drained = LOAD(drained), .received = LOAD(received),
        .host_drops = drops ? atomic_load_explicit(drops, memory_order_relaxed) : 0};
#undef LOAD
}

int fipsd_ipv6_pipe_attach(fipsd_ipv6_pipe *p, const _Atomic uint64_t *host_drops)
{
    bool expected = false;
    if (!atomic_compare_exchange_strong(&p->attached, &expected, true)) { errno = EBUSY; return -1; }
    atomic_store_explicit(&p->host_drops, host_drops, memory_order_release);
    return 0;
}
void fipsd_ipv6_pipe_detach(fipsd_ipv6_pipe *p)
{
    atomic_store_explicit(&p->open, false, memory_order_release);
    atomic_store_explicit(&p->host_drops, NULL, memory_order_release);
    atomic_store_explicit(&p->attached, false, memory_order_release);
}
void fipsd_ipv6_pipe_open(fipsd_ipv6_pipe *p, const uint8_t address[16])
{
    free_all(p->outbound); free_all(p->inbound);
    if (!atomic_load_explicit(&p->addressed, memory_order_relaxed)) {
        memcpy(p->address, address, 16);
        atomic_store_explicit(&p->addressed, true, memory_order_release);
    }
    atomic_store_explicit(&p->open, true, memory_order_release);
    wake_writer(p);
}
void fipsd_ipv6_pipe_close(fipsd_ipv6_pipe *p)
{
    atomic_store_explicit(&p->open, false, memory_order_release);
    wake_writer(p);   /* a host waiting for room learns EPIPE on its next send */
}
void fipsd_ipv6_pipe_took(fipsd_ipv6_pipe *p) { wake_writer(p); }
GoChannel *fipsd_ipv6_pipe_outbound(fipsd_ipv6_pipe *p) { return p->outbound; }
fipsd_ipv6_packet *fipsd_ipv6_pipe_take_drain(fipsd_ipv6_pipe *p)
{
    void *v = NULL;
    if (go_channel_try_receive(p->outbound, &v) != 0) return NULL;
    COUNT(p, drained);
    wake_writer(p);
    return v;
}
int fipsd_ipv6_pipe_write(fipsd_ipv6_pipe *p, fipsd_ipv6_packet *pk, GoChannel *stop)
{
    if (pk->len > p->mtu) { free(pk); fipsd_io_set_errno(EMSGSIZE); return -1; }
    if (go_channel_try_send(p->inbound, pk) == 0) { COUNT(p, received); return 0; }
    while (!go_channel_is_closed(stop)) {
        void *ignored = NULL;
        GoSelectCase cases[] = {{GO_SELECT_SEND, p->inbound, pk, NULL}, {GO_SELECT_RECEIVE, stop, NULL, &ignored}};
        if (go_select(cases, 2) == 0) { COUNT(p, received); return 0; }
    }
    free(pk); fipsd_io_set_errno(ECANCELED); return -1;
}
