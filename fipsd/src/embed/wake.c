/* Wake queues (nostrc-n64iq.8): what the host polls. The descriptor is
 * readable exactly while the queue holds an item or is closed: the queue
 * writes one byte when that becomes true and reads its bytes back when it
 * becomes false, under the queue's mutex, so the host's event loop wakes
 * once per transition and never spins on a stale byte. */
#include "embed/internal.h"
#include "transport/sockos.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <winsock2.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#if defined(_WIN32)
/* A connected loopback TCP pair, both ends non-blocking and not inherited.
 * Loopback delivery is not immediate, so a drain may read nothing yet: the
 * byte is counted in `outstanding` and read back on a later drain. */
static int wake_pair(gof_socket_t *rd, gof_socket_t *wr)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int len = sizeof a;
    gof_socket_t l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP), r = GOF_INVALID_SOCKET, w = GOF_INVALID_SOCKET;
    int ok = l != GOF_INVALID_SOCKET && !bind(l, (struct sockaddr *)&a, len) &&
             !getsockname(l, (struct sockaddr *)&a, &len) && !listen(l, 1) &&
             (w = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) != GOF_INVALID_SOCKET &&
             !connect(w, (struct sockaddr *)&a, len) && (r = accept(l, NULL, NULL)) != GOF_INVALID_SOCKET;
    int error = ok ? 0 : gof_socket_errno();
    if (l != GOF_INVALID_SOCKET) closesocket(l);
    u_long on = 1;
    if (ok && (ioctlsocket(r, FIONBIO, &on) || ioctlsocket(w, FIONBIO, &on) ||
               fipsd_socket_prepare(r) || fipsd_socket_prepare(w))) { ok = 0; error = EIO; }
    if (!ok) {
        if (r != GOF_INVALID_SOCKET) closesocket(r);
        if (w != GOF_INVALID_SOCKET) closesocket(w);
        return error ? error : EIO;
    }
    *rd = r; *wr = w;
    return 0;
}
static bool wake_write(gof_socket_t s) { char b = 1; return send(s, &b, 1, 0) == 1; }
static size_t wake_read(gof_socket_t s, size_t n)
{
    char b[16];
    int r = recv(s, b, (int)(n < sizeof b ? n : sizeof b), 0);
    return r > 0 ? (size_t)r : 0;
}
#else
static int wake_pair(gof_socket_t *rd, gof_socket_t *wr)
{
    int p[2];
    if (pipe(p) != 0) return errno;
    if (fipsd_socket_prepare(p[0]) || fipsd_socket_prepare(p[1])) {
        int error = errno;
        close(p[0]); close(p[1]);
        return error;
    }
    *rd = p[0]; *wr = p[1];
    return 0;
}
static bool wake_write(gof_socket_t s)
{
    ssize_t r;
    do { r = write(s, "", 1); } while (r < 0 && errno == EINTR);
    return r == 1;
}
static size_t wake_read(gof_socket_t s, size_t n)
{
    char b[16];
    ssize_t r;
    do { r = read(s, b, n < sizeof b ? n : sizeof b); } while (r < 0 && errno == EINTR);
    return r > 0 ? (size_t)r : 0;
}
#endif

/* Under mu: make the descriptor's readability match the queue. */
static void sync_wake(fipsnode_wake *q)
{
    bool want = q->count > 0 || q->closed;
    if (want && q->outstanding == 0) {
        /* One byte in an empty pipe or socket cannot be refused. */
        if (wake_write(q->wr)) q->outstanding = 1;
    } else if (!want) {
        while (q->outstanding > 0) {
            size_t n = wake_read(q->rd, q->outstanding);
            if (!n) break;
            q->outstanding -= n;
        }
    }
}

int fipsnode_wake_init(fipsnode_wake *q, size_t item_size, size_t cap, void (*overflow)(void *, uint32_t))
{
    memset(q, 0, sizeof *q);
    q->rd = q->wr = GOF_INVALID_SOCKET;
    q->items = calloc(cap, item_size);
    if (!q->items) return ENOMEM;
    q->item_size = item_size; q->cap = cap; q->overflow = overflow;
    int error = wake_pair(&q->rd, &q->wr);
    if (error) { free(q->items); q->items = NULL; return error; }
    return 0;
}

void fipsnode_wake_destroy(fipsnode_wake *q)
{
    if (!q->items) return;
    fipsd_socket_close(q->rd);
    fipsd_socket_close(q->wr);
    free(q->items);
    q->items = NULL;
}

static void *slot(fipsnode_wake *q, size_t i) { return q->items + ((q->head + i) % q->cap) * q->item_size; }
/* Under mu, with room: the overflow report first, so it lands after the
 * items that fit and before any later one. */
static void report_drops(fipsnode_wake *q)
{
    if (!q->dropped || !q->overflow || q->count == q->cap) return;
    q->overflow(slot(q, q->count), q->dropped);
    ++q->count; q->dropped = 0;
}

bool fipsnode_wake_push(fipsnode_wake *q, const void *item)
{
    nsync_mu_lock(&q->mu);
    bool queued = false;
    if (!q->closed) {
        report_drops(q);
        if (q->count < q->cap) {
            memcpy(slot(q, q->count), item, q->item_size);
            ++q->count; queued = true;
        } else if (q->overflow && q->dropped < UINT32_MAX) {
            ++q->dropped;
        }
        sync_wake(q);
        nsync_cv_broadcast(&q->cv);
    }
    nsync_mu_unlock(&q->mu);
    return queued;
}

/* Under mu. */
static int take(fipsnode_wake *q, void *item)
{
    int r = 0;
    if (q->count) {
        memcpy(item, slot(q, 0), q->item_size);
        q->head = (q->head + 1) % q->cap; --q->count;
        report_drops(q);
    } else {
        r = q->closed ? ECANCELED : EAGAIN;
    }
    sync_wake(q);
    return r;
}

int fipsnode_wake_pop(fipsnode_wake *q, void *item)
{
    nsync_mu_lock(&q->mu);
    int r = take(q, item);
    nsync_mu_unlock(&q->mu);
    return r;
}

int fipsnode_wake_wait_pop(fipsnode_wake *q, void *item, unsigned timeout_ms)
{
    nsync_time deadline = timeout_ms ? nsync_time_add(nsync_time_now(), nsync_time_ms(timeout_ms)) : nsync_time_no_deadline;
    nsync_mu_lock(&q->mu);
    int r;
    while ((r = take(q, item)) == EAGAIN) {
        if (nsync_cv_wait_with_deadline(&q->cv, &q->mu, deadline, NULL) != 0) {
            r = take(q, item);
            if (r == EAGAIN) r = ETIMEDOUT;
            break;
        }
    }
    nsync_mu_unlock(&q->mu);
    return r;
}

void fipsnode_wake_close(fipsnode_wake *q)
{
    nsync_mu_lock(&q->mu);
    q->closed = true;
    sync_wake(q);
    nsync_cv_broadcast(&q->cv);
    nsync_mu_unlock(&q->mu);
}
