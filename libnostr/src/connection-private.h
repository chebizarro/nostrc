#ifndef CONNECTION_PRIVATE_H
#define CONNECTION_PRIVATE_H

#define NOSTR_CONNECT_RESULT_TIMEOUT_MS 30000U
/* Ordered subscription delivery's existing replay policy; not a socket deadline. */
#define NOSTR_RX_PAUSE_MS 1000U

#include "../include/rate_limiter.h"
#include "nostr-connection.h"
#include "nsync.h"
#include <libwebsockets.h>
#ifndef _WIN32
#include <arpa/inet.h>
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

struct _NostrConnectionPrivate {
    /* nostrc-priv-refcount: Atomic refcount for lifetime correctness.
     * Callbacks must acquire a ref before accessing priv fields.
     * When closing is set, priv_try_ref() fails and no new refs can be taken.
     * The priv struct is freed when refs drops to 0 AND closing is set. */
    atomic_int refs;
    atomic_int closing;
    struct _NostrConnectionPrivate *close_next; /* service-thread close queue */
    struct _NostrConnection *close_conn;
    struct lws *wsi;
    int enable_compression;
    struct lws_context *context;
    nsync_mu mutex;
    atomic_bool recv_overflow; /* latched for this socket's lifetime */
    /* Receive-flow state under mutex; only the LWS service thread applies it. */
    bool rx_managed;
    bool rx_queue_blocked;
    bool rx_delivery_blocked;
    bool rx_paused;
    struct WebSocketMessage *rx_pending_head, *rx_pending_tail;
    bool rx_work_queued; /* these two fields are guarded by g_lws_mutex */
    struct _NostrConnectionPrivate *rx_work_next;
    unsigned relay_leases; /* protected by the owning relay's mutex */
    pthread_t service_thread;
    int running;
    int test_mode; // when set, no real network; helpers short-circuit
    /* Ingress rate limiting */
    nostr_token_bucket tb_bytes;
    nostr_token_bucket tb_frames;
    /* Timeout & progress tracking */
    uint64_t last_rx_ns;
    uint64_t rx_window_start_ns;
    uint64_t rx_window_bytes;
    int writable_pending;
    int established; /* Set when WebSocket handshake completes (LWS_CALLBACK_CLIENT_ESTABLISHED) */
    /* nostrc-oz77: outcome of the first handshake, for
     * nostr_connection_wait_handshake(): 0 pending, 1 established, -1 failed
     * (refused, TLS, HTTP upgrade..., or closed first). Written under mutex
     * by the LWS callback and nostr_connection_close(); handshake_cv is
     * broadcast on every change. */
    int handshake;
    char handshake_error[192];
    nsync_cv handshake_cv;
    GoChannel *handshake_done; /* closed on outcome; allows cancellable select */
    /* WebSocket message reassembly buffer for fragmented frames (nostrc-8zpc) */
    char *rx_reassembly_buf;	/* Dynamically allocated reassembly buffer */
    size_t rx_reassembly_len;	/* Current bytes accumulated */
    size_t rx_reassembly_alloc; /* Allocated size of reassembly buffer */

    /* Persisted connect parameters (nostrc-dns-lifetime): pointers passed to
     * lws_client_connect_via_info() must outlive the transient request object. */
    char connect_host[256];
    char connect_address[INET6_ADDRSTRLEN]; /* optional pinned destination */
    char connect_path[512];
    int connect_port;
    int connect_use_ssl;
    lws_retry_bo_t idle_policy; /* owned for the life of the WSI */
};

struct _NostrConnection;
NostrConnection *nostr_connection_new_with_dial_options(const char *url, GoContext *cancel,
                                                        const NostrDialPolicy *policy,
                                                        uint16_t ping_seconds,
                                                        uint16_t hangup_seconds);
int nostr_connection_wait_handshake(struct _NostrConnection *conn, uint32_t timeout_ms);
bool nostr_connection_set_delivery_blocked(struct _NostrConnection *conn, bool blocked);
int nostr_connection_wait_handshake_with_context(struct _NostrConnection *conn,
                                                uint32_t timeout_ms, GoContext *cancel);
/* nostrc-wrssm: test seam. When set, nostr_connection_shutdown() calls @hook
 * after it has stopped the service loop and before it joins the service
 * thread, so a test can hold that thread inside lws_service() until then. */
typedef void (*NostrConnectionStopHook)(void *data);
void nostr_connection_test_set_stop_hook(NostrConnectionStopHook hook, void *data);

// Struct to hold WebSocket message
typedef struct WebSocketMessage {
    char *data;
    size_t length;
    struct WebSocketMessage *rx_next; /* Only used for the in-flight receive batch. */
} WebSocketMessage;

/* nostrc-lpvj: Frees the WebSocketMessages still queued in a recv_channel,
 * then releases the caller's reference (go_channel_free).  Only for a channel
 * already detached from its connection (conn->recv_channel set to NULL under
 * conn->priv->mutex): the LWS callback queues frames only under that mutex
 * and only to an attached channel, so nothing can join it afterwards.
 * Every owner that releases a connection's recv_channel uses this instead of
 * go_channel_free(), or the frames the relay had not read yet leak. */
struct GoChannel;
void nostr_connection_recv_channel_free(struct GoChannel *chan);

/* nostrc-xfjg: Lets a connection go for good, the one way every owner does it
 * (relay.c: close, free, a failed dial, a reconnect).  Detaches both channels
 * under conn->priv->mutex (the LWS callback then queues nothing more and takes
 * no new reference), closes them (waking a blocked reader or writer), hands
 * the WSI to the service thread (nostr_connection_close) and frees what is
 * still queued in each channel -- received frames and frames never written --
 * before releasing the owner's references.  The caller must ensure nobody
 * else still uses @conn's channels through the owner's pointer (relay.c: the
 * workers have exited, or hold no lease on it).  NULL-safe; @conn must not be
 * used afterwards. */
void nostr_connection_release(struct _NostrConnection *conn);

/* nostrc-xfjg: Connections made by nostr_connection_new() that have not been
 * through nostr_connection_release() yet.  For tests: a released connection
 * leaks nothing, so this returning to its earlier value shows every
 * connection was let go (the old one of a reconnect used to keep its channels
 * forever). */
int nostr_connection_unreleased_count(void);

#endif // CONNECTION_PRIVATE_H
