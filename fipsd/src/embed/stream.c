/* libfipsnode streams (nostrc-n64iq.7/.8): connect by npub, listen and
 * accept on the userspace TCP stack. A listener's accept fiber takes each
 * inbound connection off the stack, names its peer from the snapshot and
 * queues it for the host behind a descriptor the host can poll. */
#include "embed/internal.h"
#include "transport/sockos.h"
#include <fips/identity/peer.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define ACCEPT_QUEUE 64u

int fips_stream_connect(fips_node *node, const char *npub, uint16_t port, unsigned timeout_ms, fips_socket_t *out)
{
    if (!node || !npub || !out || !port) return EINVAL;
    if (!node->assembly) return ENOTSUP;
    fips_peer_identity id;
    if (fips_peer_identity_from_npub(node->secp, npub, strlen(npub), &id) != FIPS_IDENTITY_OK) return EINVAL;
    if (!fipsnode_running_runtime(node)) return ENETDOWN;
    /* As the .fips DNS responder does for a name it answers: the dispatcher
     * learns the key for the session, the shim forwards to the address. */
    if (fipsd_node_handlers_learn_identity(fipsd_assembly_handlers(node->assembly), &id) != 0) return EAGAIN;
    (void)fipsd_ipv6_shim_learn(fipsd_assembly_shim(node->assembly), &id.node_addr);
    gof_socket_t fd = fipsd_ustack_connect(fipsd_assembly_ustack(node->assembly), NULL, &id.address, port, timeout_ms);
    if (fd == GOF_INVALID_SOCKET) return errno ? errno : EIO;
    *out = (fips_socket_t)fd;
    return 0;
}

static void accept_fiber(void *arg)
{
    fips_listener *l = arg;
    for (;;) {
        fips_ipv6_address remote;
        gof_socket_t fd = fipsd_ustack_accept_until(l->stack, &remote, 0, l->cancel);
        if (fd == GOF_INVALID_SOCKET) break;   /* closed, or the stack stopped */
        fipsnode_accepted a = {.fd = fd};
        memcpy(a.ipv6, remote.bytes, 16);
        (void)fipsnode_npub_of(l->node, a.ipv6, a.npub);
        bool queued;
        while (!(queued = fipsnode_wake_push(&l->queue, &a))) {
            /* Full: wait for the host to take one (the stack's own accept
             * queue holds further connections meanwhile), for close, or for
             * the runtime's stop, which must not wait for this fiber. */
            void *room = NULL, *cancel = NULL, *stopped = NULL;
            GoSelectCase cases[] = {{GO_SELECT_RECEIVE, l->room, NULL, &room}, {GO_SELECT_RECEIVE, l->cancel, NULL, &cancel},
                                    {GO_SELECT_RECEIVE, l->stopped, NULL, &stopped}};
            if (go_select(cases, 3) != 0) break;
        }
        if (!queued) { fipsd_socket_close(fd); break; }
    }
    /* Nothing more will be queued: a host waiting on the descriptor wakes. */
    fipsnode_wake_close(&l->queue);
    go_channel_close(l->done);
}

static void listener_free(fips_listener *l)
{
    if (l->cancel) go_channel_unref(l->cancel);
    if (l->room) go_channel_unref(l->room);
    if (l->done) go_channel_unref(l->done);
    fipsnode_wake_destroy(&l->queue);
    free(l);
}

int fips_stream_listen(fips_node *node, uint16_t port, fips_listener **out)
{
    if (!node || !out) return EINVAL;
    if (!node->assembly) return ENOTSUP;
    fipsd_runtime *rt = fipsnode_running_runtime(node);
    if (!rt) return ENETDOWN;
    fips_listener *l = calloc(1, sizeof *l);
    if (!l) return ENOMEM;
    l->node = node;
    int r = fipsnode_wake_init(&l->queue, sizeof(fipsnode_accepted), ACCEPT_QUEUE, NULL);
    if (r) { free(l); return r; }
    l->cancel = go_channel_create(0);
    l->room = go_channel_create(1);
    l->done = go_channel_create(0);
    if (!l->cancel || !l->room || !l->done) { listener_free(l); return ENOMEM; }
    l->stack = fipsd_ustack_listen(fipsd_assembly_ustack(node->assembly), NULL, port);
    if (!l->stack) { r = errno ? errno : EIO; listener_free(l); return r; }
    l->port = fipsd_ustack_listener_port(l->stack);
    l->stopped = go_context_done(fipsd_runtime_context(rt));
    /* Spawned under the lock teardown takes first (spawn_closed), so the
     * fiber is one the runtime waits for, never one left unscheduled. */
    nsync_mu_lock(&node->mu);
    if ((node->state != FIPS_NODE_RUNNING && node->state != FIPS_NODE_DEGRADED) || node->spawn_closed)
        r = ENETDOWN;
    else if (fipsd_runtime_spawn(rt, accept_fiber, l) != 0)
        r = ENOMEM;
    if (r == 0) {
        l->pumping = true;
        l->next = node->listeners;
        node->listeners = l;
    }
    nsync_mu_unlock(&node->mu);
    if (r) {
        fipsd_ustack_listener_close(l->stack);
        listener_free(l);
        return r;
    }
    *out = l;
    return 0;
}

uint16_t fips_listener_port(const fips_listener *l) { return l ? l->port : 0; }

int fips_listener_fd(fips_listener *l, fips_socket_t *out)
{
    if (!l || !out) return EINVAL;
    *out = (fips_socket_t)l->queue.rd;
    return 0;
}

int fips_stream_accept(fips_listener *l, unsigned timeout_ms, fips_socket_t *out, char npub[FIPS_NPUB_MAX],
                       uint8_t ipv6[16])
{
    if (!l || !out) return EINVAL;
    nsync_mu_lock(&l->queue.mu);
    bool busy = l->accepting > 0;
    if (!busy) ++l->accepting;
    nsync_mu_unlock(&l->queue.mu);
    if (busy) return EBUSY;
    fipsnode_accepted a;
    int r = fipsnode_wake_wait_pop(&l->queue, &a, timeout_ms);
    if (r == 0) {
        (void)go_channel_try_send(l->room, l);
        *out = (fips_socket_t)a.fd;
        if (npub) memcpy(npub, a.npub, FIPS_NPUB_MAX);
        if (ipv6) memcpy(ipv6, a.ipv6, 16);
    }
    nsync_mu_lock(&l->queue.mu);
    --l->accepting;
    nsync_cv_broadcast(&l->queue.cv);
    nsync_mu_unlock(&l->queue.mu);
    return r;
}

/* After the accept fiber has left (or never ran). */
static void listener_close(fips_listener *l)
{
    go_channel_close(l->cancel);
    fipsnode_wake_close(&l->queue);
    nsync_mu_lock(&l->queue.mu);
    while (l->accepting) nsync_cv_wait(&l->queue.cv, &l->queue.mu);
    nsync_mu_unlock(&l->queue.mu);
    if (l->pumping) { void *v = NULL; (void)go_channel_receive(l->done, &v); }
    /* With the stack stopped this is a no-op and the stack's destroy frees it. */
    fipsd_ustack_listener_close(l->stack);
    fipsnode_accepted a;
    while (fipsnode_wake_pop(&l->queue, &a) == 0) fipsd_socket_close(a.fd);
    listener_free(l);
}

void fips_listener_close(fips_listener *l)
{
    if (!l) return;
    fips_node *node = l->node;
    nsync_mu_lock(&node->mu);
    for (fips_listener **p = &node->listeners; *p; p = &(*p)->next)
        if (*p == l) { *p = l->next; break; }
    nsync_mu_unlock(&node->mu);
    listener_close(l);
}

void fipsnode_listeners_free(fips_node *node)
{
    nsync_mu_lock(&node->mu);
    fips_listener *l = node->listeners;
    node->listeners = NULL;
    nsync_mu_unlock(&node->mu);
    while (l) {
        fips_listener *next = l->next;
        listener_close(l);
        l = next;
    }
}
