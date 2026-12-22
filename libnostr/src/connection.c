#include "nostr-connection.h"
#include "connection-private.h"
#include "go.h"
#include "metrics-private.h"
#include "nostr-init.h"
#include "../include/security_limits_runtime.h"
#include "../include/rate_limiter.h"
#include "../include/nostr_log.h"
#include <libwebsockets.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/ssl.h>


#ifndef LWS_PROTOCOL_LIST_TERM
#define LWS_PROTOCOL_LIST_TERM { NULL, NULL, 0, 0, 0, NULL, 0 }
#endif

/* nostrc-8zpc: Increased from 1024 to 128KB. With 1024, lws fragments any
 * Nostr message >1KB into multiple LWS_CALLBACK_CLIENT_RECEIVE calls.
 * Most Nostr events (kind:0 profiles, kind:1 notes with signatures) are
 * 1-4KB, causing systematic fragmentation that the old code didn't handle. */
#define MAX_PAYLOAD_SIZE (128 * 1024)
#define MAX_HEADER_SIZE 1024

/* Forward declarations for priv refcount functions (defined later in file) */
static NostrConnectionPrivate *priv_try_ref(NostrConnectionPrivate *priv);
static void priv_unref(NostrConnectionPrivate *priv);

/* libnostr-idle-writable-busy-poll-20260817: Global count of connections whose
 * writable_pending flag is set (i.e. that have queued outbound data awaiting a
 * CLIENT_WRITEABLE callback).  The service loop's all-protocol writable
 * fallback (the nostrc-7k6 stranded-write safety net) only fires while this
 * count is non-zero, so idle connections never continuously arm POLLOUT and
 * poll can sleep for its full service timeout. */
static atomic_int g_writable_pending_conns = 0;

/* Set or clear priv->writable_pending while keeping g_writable_pending_conns
 * consistent.  MUST be called with priv->mutex held. */
static void conn_set_writable_pending_locked(NostrConnectionPrivate *priv, int pending) {
    pending = pending ? 1 : 0;
    if (priv->writable_pending == pending) return;
    priv->writable_pending = pending;
    if (pending) {
        atomic_fetch_add(&g_writable_pending_conns, 1);
    } else {
        atomic_fetch_sub(&g_writable_pending_conns, 1);
    }
}

static void conn_mark_rx_gap_locked(NostrConnection *conn, NostrConnectionPrivate *priv) {
    atomic_store(&priv->recv_overflow, true);
    if (conn->recv_channel) go_channel_close(conn->recv_channel);
}

/* Arm the read deadline only while the consumer allows socket reads. */
static void conn_arm_read_check(struct lws *wsi, NostrConnectionPrivate *priv) {
    uint64_t delay = 30000000;
    int64_t timeout = nostr_limit_ws_read_timeout_seconds();
    if (timeout > 0 && priv->last_rx_ns) {
        uint64_t elapsed = (uint64_t)lws_now_usecs() - priv->last_rx_ns;
        uint64_t limit = (uint64_t)timeout * 1000000;
        uint64_t remaining = elapsed < limit ? limit - elapsed : 1;
        if (remaining < delay) delay = remaining;
    }
    lws_set_timer_usecs(wsi, delay);
}

/* Service thread only, with priv->mutex held. LWS's reason mask lets us
 * lift our pause without modifying any receive restrictions owned by LWS. */
static void conn_apply_rx_flow_locked(NostrConnection *conn, NostrConnectionPrivate *priv,
                                      struct lws *wsi, bool immediate) {
    bool pause = priv->rx_queue_blocked || priv->rx_delivery_blocked;
    if (pause == priv->rx_paused || atomic_load(&priv->recv_overflow) ||
        !conn->recv_channel || go_channel_is_closed(conn->recv_channel)) return;
    int flags = (pause ? LWS_RXFLOW_REASON_APPLIES_DISABLE : LWS_RXFLOW_REASON_APPLIES_ENABLE) |
                LWS_RXFLOW_REASON_USER_BOOL;
    if (immediate) flags |= LWS_RXFLOW_REASON_FLAG_PROCESS_NOW;
    if (lws_rx_flow_control(wsi, flags) != 0) {
        conn_mark_rx_gap_locked(conn, priv);
        nostr_metric_counter_add("ws_rx_flow_failed", 1);
        return;
    }
    priv->rx_paused = pause;
    if (pause) {
        lws_set_timer_usecs(wsi, LWS_SET_TIMER_USEC_CANCEL);
        nostr_metric_counter_add("ws_rx_pauses", 1);
    } else {
        priv->last_rx_ns = (uint64_t)lws_now_usecs();
        conn_arm_read_check(wsi, priv);
        nostr_metric_counter_add("ws_rx_resumes", 1);
    }
}

/* nostrc-lpvj: Queue a received frame on conn->recv_channel.
 *
 * Each try_send runs under priv->mutex, and only while conn->recv_channel
 * still names a live, open channel.  Owners detach the channel by setting
 * conn->recv_channel to NULL under the same mutex (relay.c) before they
 * release it, so once detached no frame can join it: what
 * nostr_connection_recv_channel_free() drains then is everything that will
 * ever be queued there.
 *
 * LWS 4.5.8's client block parser may deliver the rest of its current input
 * after disabling new reads. Keep those frames in order until the reader
 * makes room. This FIFO holds in-flight input only: flow control gates the
 * next read, and the shared service loop never waits for the consumer.
 *
 * Returns 0 on ownership transfer, 1 on unmanaged overflow, -1 when detached
 * or closed. Lock order is priv->mutex, then the channel lock. */
static int recv_channel_enqueue(NostrConnection *conn, NostrConnectionPrivate *priv,
                                struct lws *wsi, WebSocketMessage *msg) {
    int rc = -1;
    nsync_mu_lock(&priv->mutex);
    GoChannel *chan = conn->recv_channel;
    if (chan && chan->magic == GO_CHANNEL_MAGIC && !go_channel_is_closed(chan)) {
        rc = !priv->rx_pending_head && go_channel_try_send(chan, msg) == 0 ? 0 : 1;
        if (rc == 1 && priv->rx_managed) {
            msg->rx_next = NULL;
            if (priv->rx_pending_tail) priv->rx_pending_tail->rx_next = msg;
            else priv->rx_pending_head = msg;
            priv->rx_pending_tail = msg;
            rc = 0;
        }
        if (rc == 1) {
            conn_mark_rx_gap_locked(conn, priv);
        } else if (priv->rx_managed) {
            if (priv->rx_pending_head || go_channel_get_depth(chan) >= chan->capacity)
                priv->rx_queue_blocked = true;
            conn_apply_rx_flow_locked(conn, priv, wsi, false);
        }
    }
    nsync_mu_unlock(&priv->mutex);
    return rc;
}

void nostr_connection_recv_channel_free(GoChannel *chan) {
    if (!chan) return;
    void *item = NULL;
    while (go_channel_try_receive(chan, &item) == 0) {
        WebSocketMessage *msg = item;
        if (msg) {
            free(msg->data);
            free(msg);
        }
        item = NULL;
    }
    go_channel_free(chan);
}

/* nostrc-xfjg: see connection-private.h. */
static atomic_int g_unreleased_connections = 0;

int nostr_connection_unreleased_count(void) {
    return atomic_load(&g_unreleased_connections);
}

void nostr_connection_release(NostrConnection *conn) {
    if (!conn) return;
    GoChannel *recv_ch = NULL;
    GoChannel *send_ch = NULL;
    if (conn->priv) {
        nsync_mu_lock(&conn->priv->mutex);
        recv_ch = conn->recv_channel;
        send_ch = conn->send_channel;
        conn->recv_channel = NULL;
        conn->send_channel = NULL;
        nsync_mu_unlock(&conn->priv->mutex);
    }
    /* A frame is only queued to an attached, open channel (recv: the LWS
     * callback under priv->mutex; send: a blocking send, which checks the
     * closed flag under the channel's own mutex), so after the close below
     * nothing joins either channel and the drains free all that is left. */
    if (recv_ch) go_channel_close(recv_ch);
    if (send_ch) go_channel_close(send_ch);
    nostr_connection_close(conn);
    /* Both carry WebSocketMessages: received and not read, or queued and
     * never written (the relay was torn down with a write in flight). */
    nostr_connection_recv_channel_free(recv_ch);
    nostr_connection_recv_channel_free(send_ch);
    atomic_fetch_sub(&g_unreleased_connections, 1);
}

/* The wsi of @conn is closed or about to be freed by lws (service thread).
 * Idempotent: acts only while priv->wsi still names @wsi. Never touches
 * @wsi itself: lws cancels a wsi's timers when it frees it. (This used to
 * call lws_set_timer_usecs(wsi, 0) meaning "cancel"; 0 schedules a timer due
 * now, on a wsi being destroyed. Cancel is LWS_SET_TIMER_USEC_CANCEL.) */
static void conn_wsi_gone(NostrConnection *conn, struct lws *wsi, const char *reason) {
    /* A close request can race a peer close before the service loop drains
     * it. The owner keeps priv alive until then; clear the WSI so the
     * queued request never acts on a destroyed socket. */
    NostrConnectionPrivate *closing_priv = conn->priv;
    if (closing_priv && atomic_load_explicit(&closing_priv->closing, memory_order_acquire)) {
        nsync_mu_lock(&closing_priv->mutex);
        if (closing_priv->wsi == wsi) closing_priv->wsi = NULL;
        nsync_mu_unlock(&closing_priv->mutex);
        return;
    }
    NostrConnectionPrivate *priv = priv_try_ref(conn->priv);
    if (!priv) return;
    GoChannel *recv_chan = NULL;
    nsync_mu_lock(&priv->mutex);
    if (priv->wsi != wsi) {
        /* Already handled, or a wsi this connection never adopted (a dial
         * that failed inside lws_client_connect_via_info()). */
        nsync_mu_unlock(&priv->mutex);
        priv_unref(priv);
        return;
    }
    priv->wsi = NULL;
    conn_set_writable_pending_locked(priv, 0);
    priv->established = 0;  /* Mark handshake as incomplete */
    if (priv->handshake == 0) {
        /* nostrc-oz77: refused / failed before ESTABLISHED. */
        priv->handshake = -1;
        snprintf(priv->handshake_error, sizeof(priv->handshake_error), "%s",
                 reason && *reason ? reason : "WebSocket closed before upgrade");
        nsync_cv_broadcast(&priv->handshake_cv);
        go_channel_close(priv->handshake_done);
    }
    /* Reset reassembly state to prevent stale partial data from
     * being prepended to the first message on reconnect. */
    priv->rx_reassembly_len = 0;
    if (conn->recv_channel && !priv->rx_pending_head) {
        recv_chan = conn->recv_channel;
        go_channel_ref(recv_chan);
    }
    nsync_mu_unlock(&priv->mutex);
    /* If in-flight input remains, the reader closes the channel after moving
     * the last staged frame into it. Otherwise close now so it observes EOF
     * after reading the queued EVENT/EOSE frames. */
    if (recv_chan) {
        go_channel_close(recv_chan);
        go_channel_unref(recv_chan);
    }
    priv_unref(priv);
}

static int websocket_callback(struct lws *wsi, enum lws_callback_reasons reason,
                              void *user, void *in, size_t len) {
    /* The vhost TLS callback has a synthetic wsi with no connection. Handle
     * it before the detached-connection guard (nostrc-86xt). */
    if (reason == LWS_CALLBACK_OPENSSL_LOAD_EXTRA_CLIENT_VERIFY_CERTS) {
        SSL_CTX *ctx = (SSL_CTX *)user; /* lws callback contract: user, not in */
        if (!ctx || !SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) ||
            !SSL_CTX_set_ciphersuites(ctx,
                "TLS_AES_128_GCM_SHA256:TLS_CHACHA20_POLY1305_SHA256:TLS_AES_256_GCM_SHA384") ||
            !SSL_CTX_set_cipher_list(ctx,
                "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:"
                "ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305:"
                "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384"))
            return -1;
        SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_TICKET);
        SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
        /* Preserve provider defaults, including OpenSSL 3.5+ X25519MLKEM768.
         * Do not replace the groups list with a classical-only allowlist. */
        return 0;
    }
    (void)user; // not used; use opaque user data API
    NostrConnection *conn = (NostrConnection *)lws_get_opaque_user_data(wsi);

    /* nostrc-uaf: CRITICAL - Check conn validity BEFORE switch to prevent
     * heap-use-after-free. During connection close, nostr_connection_close()
     * calls lws_set_opaque_user_data(wsi, NULL) to detach, but callbacks
     * can still fire in the race window before LWS processes the detachment.
     * Without this check, we dereference freed memory at line 139. */
    if (!conn) {
        return 0; /* Connection detached, ignore callback */
    }

    switch (reason) {
    case LWS_CALLBACK_CLIENT_RECEIVE: {
        /* nostrc-priv-refcount: CRITICAL - Acquire a ref on priv before accessing.
         * This guarantees priv won't be freed while we're using it. If closing
         * flag is set (connection shutting down), priv_try_ref returns NULL and
         * we bail out cleanly. This replaces the old "capture pointer and hope"
         * approach which was a UAF waiting to happen. */
        NostrConnectionPrivate *priv = priv_try_ref(conn->priv);
        if (!priv) break; /* Connection closing, bail out */
        // Enforce hard frame cap (check total accumulated size for fragmented messages)
        size_t total_len = priv->rx_reassembly_len + len;
        if (total_len > (size_t)nostr_limit_max_frame_len()) {
            nostr_rl_log(NLOG_WARN, "ws", "drop: frame too large (%zu > %lld)", total_len, (long long)nostr_limit_max_frame_len());
            // Discard partial reassembly
            priv->rx_reassembly_len = 0;
            lws_close_reason(wsi, LWS_CLOSE_STATUS_MESSAGE_TOO_LARGE, NULL, 0);
            priv_unref(priv);
            return -1;
        }
        // Token-bucket admission: frames/sec and bytes/sec
        // DISABLED for clients - rate limiting is more useful for relay servers protecting
        // against malicious clients. Clients receiving from relays don't need this protection.
        // Can be re-enabled via NOSTR_CLIENT_RATE_LIMIT=1 environment variable.
        static int rate_limit_enabled = -1;
        if (rate_limit_enabled < 0) {
            const char *env = getenv("NOSTR_CLIENT_RATE_LIMIT");
            rate_limit_enabled = (env && env[0] == '1') ? 1 : 0;
        }
        if (rate_limit_enabled) {
            if (!tb_allow(&priv->tb_frames, 1.0) || !tb_allow(&priv->tb_bytes, (double)len)) {
                nostr_rl_log(NLOG_DEBUG, "ws", "drop: rate limit exceeded (len=%zu)", len);
                priv_unref(priv);
                return 0;
            }
        }
        // Update RX timing/progress
        uint64_t now_us = (uint64_t)lws_now_usecs();
        priv->last_rx_ns = now_us; /* store usec */
        if (priv->rx_window_start_ns == 0) {
            priv->rx_window_start_ns = now_us;
            priv->rx_window_bytes = 0;
        }
        priv->rx_window_bytes += (uint64_t)len;

        /* nostrc-8zpc: Proper WebSocket frame reassembly.
         * LWS delivers data in chunks up to rx_buffer_size. When a WebSocket
         * message exceeds this, we get multiple callbacks. We must accumulate
         * fragments and only queue the complete message to recv_channel. */
        int is_final = lws_is_final_fragment(wsi);
        size_t remaining = lws_remaining_packet_payload(wsi);

        if (is_final && priv->rx_reassembly_len == 0) {
            /* Fast path: complete message in a single callback (common case
             * now that rx_buffer_size is 128KB). No reassembly needed. */
            goto queue_message;
        }

        /* Accumulate fragment into reassembly buffer */
        size_t needed = priv->rx_reassembly_len + len + 1;
        if (needed > priv->rx_reassembly_alloc) {
            size_t new_alloc = priv->rx_reassembly_alloc;
            if (new_alloc == 0) new_alloc = 4096;
            while (new_alloc < needed) new_alloc *= 2;
            char *new_buf = (char *)realloc(priv->rx_reassembly_buf, new_alloc);
            if (!new_buf) {
                nostr_rl_log(NLOG_WARN, "ws", "drop: reassembly OOM (%zu bytes)", new_alloc);
                priv->rx_reassembly_len = 0;
                priv_unref(priv);
                return 0;
            }
            priv->rx_reassembly_buf = new_buf;
            priv->rx_reassembly_alloc = new_alloc;
        }
        memcpy(priv->rx_reassembly_buf + priv->rx_reassembly_len, in, len);
        priv->rx_reassembly_len += len;

        if (!is_final || remaining > 0) {
            /* More fragments coming - wait for complete message */
            priv_unref(priv);
            return 0;
        }

        /* Reassembly complete - use the reassembled buffer as the message */
        priv->rx_reassembly_buf[priv->rx_reassembly_len] = '\0';
        in = priv->rx_reassembly_buf;
        len = priv->rx_reassembly_len;

queue_message:;
        /* LN-03 (security review 2026-11-29): reject messages containing an
         * embedded raw NUL. The receive path hands buffers to C-string
         * parsers; an embedded NUL would silently truncate the message and
         * could admit a prefix that is not the complete frame the peer sent.
         * Fail closed rather than parse a partial message. */
        if (len != 0 && memchr(in, '\0', len) != NULL) {
            nostr_rl_log(NLOG_WARN, "ws", "drop: embedded NUL in message (len=%zu)", len);
            priv->rx_reassembly_len = 0;
            lws_close_reason(wsi, LWS_CLOSE_STATUS_INVALID_PAYLOAD, NULL, 0);
            priv_unref(priv);
            return -1;
        }
        // Allocate a copy buffer and queue as a WebSocketMessage
        WebSocketMessage *msg = (WebSocketMessage*)malloc(sizeof(WebSocketMessage));
        if (!msg) { priv->rx_reassembly_len = 0; priv_unref(priv); return -1; }
        msg->length = len;
        msg->data = (char*)malloc(len + 1);
        if (!msg->data) { free(msg); priv->rx_reassembly_len = 0; priv_unref(priv); return -1; }
        memcpy(msg->data, in, len);
        msg->data[len] = '\0';
        // Reset reassembly state
        priv->rx_reassembly_len = 0;
        int queued = recv_channel_enqueue(conn, priv, wsi, msg);
        if (queued == 0) {
            nostr_metric_counter_add("ws_rx_enqueued_bytes", (uint64_t)len);
            nostr_metric_counter_add("ws_rx_enqueued_messages", 1);
        } else {
            if (queued > 0) {
                nostr_metric_counter_add("ws_rx_drop_full", 1);
                nostr_rl_log(NLOG_WARN, "ws", "receive queue overflow; closing stream");
            }
            free(msg->data);
            free(msg);
        }
        bool gap = atomic_load(&priv->recv_overflow);
        priv_unref(priv);
        if (gap) return -1;
        break;
    }
    case LWS_CALLBACK_CLIENT_APPEND_HANDSHAKE_HEADER: {
        // Add custom headers (e.g., User-Agent) before the WebSocket handshake
        if (!in || !len) break;
        unsigned char **p = (unsigned char **)in;
        unsigned char *end = (*p) + len;

        const char *user_agent_val = "nostrc/1.0";
        if (lws_add_http_header_by_name(wsi, (unsigned char *)"User-Agent:",
                                        (unsigned char *)user_agent_val,
                                        (int)strlen(user_agent_val), p, end)) {
            return 1;
        }
        break;
    }
    case LWS_CALLBACK_ESTABLISHED_CLIENT_HTTP:
        /* HTTP response headers are not a WebSocket upgrade. In particular,
         * LWS reports this for HTTP 503 as well as for the HTTP 101 preceding
         * CLIENT_ESTABLISHED. Never publish handshake success here. */
        if (lws_http_client_http_response(wsi) != 101) {
            conn_wsi_gone(conn, wsi, "server did not upgrade to WebSocket");
            return -1;
        }
        break;
    case LWS_CALLBACK_CLIENT_ESTABLISHED: {
        /* nostrc-prqu.7: was an unconditional printf on stdout. */
        nostr_rl_log(NLOG_DEBUG, "ws", "connection established");
        // Initialize timers/progress trackers and arm periodic checks
        NostrConnectionPrivate *priv = priv_try_ref(conn->priv);
        if (priv) {
            nsync_mu_lock(&priv->mutex);
            priv->established = 1;  /* Mark handshake complete */
            priv->handshake = 1;
            nsync_cv_broadcast(&priv->handshake_cv);
        go_channel_close(priv->handshake_done);
            uint64_t now_us = (uint64_t)lws_now_usecs();
            priv->last_rx_ns = now_us;
            priv->rx_window_start_ns = now_us;
            priv->rx_window_bytes = 0;
            nsync_mu_unlock(&priv->mutex);
            priv_unref(priv);
        }
        /* Arm timer for read-timeout checks. 30s is sufficient —
         * LWS handles keepalive via PING/PONG, no per-second polling needed. */
        lws_set_timer_usecs(wsi, 30000000);
        lws_callback_on_writable(wsi); // Ensure the socket becomes writable
        break;
    }
    
    case LWS_CALLBACK_CLIENT_RECEIVE_PONG: {
        /* nostrc-ping: PONG received — the connection is alive.
         *
         * PONG frames are RFC 6455 control frames; they do NOT trigger
         * LWS_CALLBACK_CLIENT_RECEIVE, so they previously left
         * last_rx_ns and rx_window_bytes untouched.  On idle subscriptions
         * this caused the byte-count progress check to fire even though
         * the relay was healthy and responding to PINGs.
         *
         * Fix: update last_rx_ns and credit the window with at least 1 byte
         * so both the read-timeout and progress checks remain quiet. */
        NostrConnectionPrivate *priv = priv_try_ref(conn->priv);
        if (priv) {
            uint64_t now_us = (uint64_t)lws_now_usecs();
            nsync_mu_lock(&priv->mutex);
            priv->last_rx_ns   = now_us;
            /* Credit at least 1 byte to satisfy the progress window */
            priv->rx_window_bytes += (len > 0 ? (uint64_t)len : 1);
            nsync_mu_unlock(&priv->mutex);
            nostr_rl_log(NLOG_DEBUG, "ws", "pong received (payload %zu bytes)", len);
            nostr_metric_counter_add("ws_pong_received", 1);
            priv_unref(priv);
        }
        break;
    }

    case LWS_CALLBACK_EVENT_WAIT_CANCELLED: {
        NostrConnectionPrivate *priv = priv_try_ref(conn->priv);
        if (priv) {
            nsync_mu_lock(&priv->mutex);
            if (priv->wsi == wsi && priv->writable_pending) {
                conn_set_writable_pending_locked(priv, 0);
                nsync_mu_unlock(&priv->mutex);
                lws_callback_on_writable(wsi);
            } else {
                nsync_mu_unlock(&priv->mutex);
            }
            priv_unref(priv);
        }
        break;
    }

    case LWS_CALLBACK_CLIENT_WRITEABLE: {
        // Pop a message from the send_channel and send it over the WebSocket (non-blocking)
        NostrConnectionPrivate *priv = priv_try_ref(conn->priv);
        if (!priv) break;
        
        /* nostrc-uaf-lws: Acquire send_channel ref under priv->mutex.
         * Same pattern as recv_channel — relay close NULLs the pointer
         * under this mutex before freeing. */
        GoChannel *send_chan = NULL;
        nsync_mu_lock(&priv->mutex);
        struct lws *wsi_check = priv->wsi;
        if (wsi_check && wsi_check == wsi && conn->send_channel &&
            conn->send_channel->magic == GO_CHANNEL_MAGIC) {
            send_chan = conn->send_channel;
            go_channel_ref(send_chan);
        }
        nsync_mu_unlock(&priv->mutex);
        if (!send_chan) { priv_unref(priv); break; }
        
        WebSocketMessage *msg = NULL;
        if (go_channel_try_receive(send_chan, (void **)&msg) == 0 && msg) {
            // Validate message structure before use
            if (!msg->data || msg->length == 0 || msg->length > 1024*1024) {
                fprintf(stderr, "Invalid message: data=%p length=%zu\n", (void*)msg->data, msg->length);
                if (msg->data) free(msg->data);
                free(msg);
                go_channel_unref(send_chan);
                priv_unref(priv);
                return -1;
            }
            
            size_t total = LWS_PRE + msg->length;
            unsigned char *buf = (unsigned char *)malloc(total);
            if (!buf) {
                fprintf(stderr, "OOM allocating write buffer\n");
                free(msg->data);
                free(msg);
                go_channel_unref(send_chan);
                priv_unref(priv);
                return -1;
            }
            unsigned char *p = buf + LWS_PRE;

            // Copy the message data and send it over the WebSocket
            memcpy(p, msg->data, msg->length);
            // Metrics: time socket write and count TX at socket boundary
            nostr_metric_timer t_sock = {0};
            nostr_metric_timer_start(&t_sock);
            int n = lws_write(wsi, p, msg->length, LWS_WRITE_TEXT);
            NOSTR_METRIC_HISTOGRAM(h_ws_socket_write_ns, "ws_socket_write_ns");
            nostr_metric_timer_stop(&t_sock, h_ws_socket_write_ns);
            nostr_metric_counter_add("ws_socket_tx_bytes", (uint64_t)msg->length);
            nostr_metric_counter_add("ws_socket_tx_messages", 1);
            if (n < 0) {
                fprintf(stderr, "Error writing WebSocket message\n");
                free(msg->data);
                free(msg);
                free(buf);
                go_channel_unref(send_chan);
                priv_unref(priv);
                return -1;
            }

            free(buf);
            free(msg->data);
            free(msg);

            // Ask for another writable callback in case there are more messages pending
            lws_callback_on_writable(wsi);
        } else {
            /* Send queue drained.  Clear writable_pending so the service
             * loop's bounded all-protocol fallback stops arming POLLOUT for
             * this connection (libnostr-idle-writable-busy-poll-20260817).
             *
             * nostrc-75rv: then re-check the queue under the same mutex.  A
             * writer pushes to send_channel and only afterwards sets the flag
             * under priv->mutex; if that set landed between the empty
             * try_receive above and this clear (a no-op set: the flag was
             * still 1), clearing alone stranded the frame — the sweep is
             * gated on the flag and EVENT_WAIT_CANCELLED carries no
             * connection — and a REQ never reached the relay.  A push is
             * counted in the depth from the moment it claims its slot, so
             * either the writer's set comes after this section and keeps
             * the flag up, or this check sees the frame.  try_receive also
             * reports "nothing yet" for a frame whose writer has claimed
             * the slot but not finished publishing it. */
            int rearm = 0;
            nsync_mu_lock(&priv->mutex);
            if (priv->wsi == wsi) {
                conn_set_writable_pending_locked(priv, 0);
                if (go_channel_get_depth(send_chan) > 0) {
                    conn_set_writable_pending_locked(priv, 1);
                    rearm = 1;
                }
            }
            nsync_mu_unlock(&priv->mutex);
            if (rearm)
                lws_callback_on_writable(wsi);
        }
        go_channel_unref(send_chan);
        priv_unref(priv);
        break;
    }
    case LWS_CALLBACK_CLIENT_CLOSED:
    case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
    /* nostrc-flp7: a dial whose TCP connect succeeds but whose upgrade fails
     * (the peer hangs up first) gets only CLOSED_CLIENT_HTTP and WSI_DESTROY
     * from lws 4.3, never the two above. priv->wsi then kept naming the freed
     * wsi, and the owner's close made the service thread call
     * lws_wsi_close() on it, linking the freed wsi's timer into lws's sorted
     * timer list (SEGV in __lws_sul_insert / lws_dll2_remove on this
     * thread). WSI_DESTROY is the one callback lws always delivers when it
     * frees a wsi; whichever of these comes first does the work. */
    case LWS_CALLBACK_CLOSED_CLIENT_HTTP:
    case LWS_CALLBACK_WSI_DESTROY: {
        char message[192] = {0};
        if (reason == LWS_CALLBACK_CLIENT_CONNECTION_ERROR && in) {
            size_t count = len < sizeof(message) - 1 ? len : sizeof(message) - 1;
            memcpy(message, in, count);
        }
        conn_wsi_gone(conn, wsi, message);
        break;
    }
    case LWS_CALLBACK_TIMER: {
        NostrConnectionPrivate *priv = priv_try_ref(conn->priv);
        if (!priv) break;
        nsync_mu_lock(&priv->mutex);
        if (priv->wsi != wsi || !conn->recv_channel ||
            go_channel_is_closed(conn->recv_channel)) {
            nsync_mu_unlock(&priv->mutex);
            priv_unref(priv);
            break;
        }
        if (priv->rx_paused) {
            nsync_mu_unlock(&priv->mutex);
            priv_unref(priv);
            break;
        }
        bool gap = atomic_load(&priv->recv_overflow);
        nsync_mu_unlock(&priv->mutex);
        if (gap) { priv_unref(priv); return -1; }
        uint64_t now_us = (uint64_t)lws_now_usecs();
        int64_t read_to_s = nostr_limit_ws_read_timeout_seconds();
        if (read_to_s > 0) {
            uint64_t last_us = priv->last_rx_ns ? priv->last_rx_ns : now_us;
            if (now_us - last_us >= (uint64_t)read_to_s * 1000000ULL) {
                nostr_rl_log(NLOG_WARN, "ws", "read timeout: no data for %llds", (long long)read_to_s);
                nostr_metric_counter_add("ws_timeout_read", 1);
                /* A read deadline is a disconnect: closing wakes the relay
                 * reader, which reconnects and reissues the live REQs. This
                 * used to log and return without re-arming the timer, so the
                 * connection was never looked at again (nostrc-c8rjw). */
                priv_unref(priv);
                return -1;
            }
        }
        /* nostrc-ping: progress violation check removed.
         *
         * The old check measured application-data bytes per window.  On idle
         * Nostr subscriptions (no events) zero bytes flow even when the relay is
         * fully healthy and responding to PINGs.  PONG frames are control frames
         * that don't trigger LWS_CALLBACK_CLIENT_RECEIVE, so the counter stayed
         * at zero regardless of actual liveness.
         *
         * Liveness is now handled correctly by two mechanisms:
         *   1. LWS built-in PING/PONG via g_retry_bo (secs_since_valid_ping=25,
         *      secs_since_valid_hangup=55) — LWS sends WS PINGs and closes the
         *      connection if no PONG arrives within the hangup window.
         *   2. LWS_CALLBACK_CLIENT_RECEIVE_PONG updates last_rx_ns, so the
         *      read-timeout check above stays quiet on PING/PONG-only connections.
         *
         * The progress window state (rx_window_start_ns / rx_window_bytes) is
         * kept in the struct for future use but no longer evaluated here.
         */

        /* Re-arm timer at 30s — read-timeout check is sufficient; no need
         * for per-second polling now that LWS handles keepalive. */
        conn_arm_read_check(wsi, priv);
        priv_unref(priv);
        break;
    }
    default:
        break;
    }
    return 0;
}

GoChannel *nostr_connection_get_send_channel(const NostrConnection *conn) {
    if (!conn) return NULL;
    return conn->send_channel;
}

GoChannel *nostr_connection_get_recv_channel(const NostrConnection *conn) {
    if (!conn) return NULL;
    return conn->recv_channel;
}

bool nostr_connection_is_running(const NostrConnection *conn) {
    if (!conn || !conn->priv) return false;
    return conn->priv->running != 0;
}

static const struct lws_protocols protocols[] = {
    {
        .name = "wss",
        .callback = websocket_callback,
        .per_session_data_size = 0,
        .rx_buffer_size = MAX_PAYLOAD_SIZE,
        .id = 0,
        .user = NULL,
        .tx_packet_size = 0,
    },
    LWS_PROTOCOL_LIST_TERM
};

/* retry_table used by g_retry_table below */

/* nostrc-ping: WebSocket keepalive policy.
 *
 * Must be a static global — lws_context_creation_info and
 * lws_client_connect_info store a POINTER to this struct and access it
 * long after nostr_connection_new() has returned.  A local variable would
 * become a dangling pointer the moment the function exited, causing UB.
 *
 * secs_since_valid_ping   — send WS PING after this much silence (default 25s)
 * secs_since_valid_hangup — close after this long without a PONG (default 55s)
 * Both come from security_limits_runtime.h and are set once, before the first
 * connection, by connection_runtime_init_once().
 *
 * Relay subscriptions carry zero application bytes when no events arrive.
 * PING/PONG is the only correct liveness signal for idle connections.
 */
static const uint32_t g_retry_table[] = {1000, 2000, 3000};
static lws_retry_bo_t g_retry_bo = {
    .retry_ms_table       = g_retry_table,
    .retry_ms_table_count = LWS_ARRAY_SIZE(g_retry_table),
    .conceal_count        = 3,
    .secs_since_valid_ping   = 25,
    .secs_since_valid_hangup = 55,
    .jitter_percent          = 5,
};

/* Shared libwebsockets context & service thread.
 *
 * nostrc-jc2o: created on first use and kept for the life of the process,
 * never destroyed when the last connection closes. lws_context_destroy()
 * is not safe to run mid-process: an lws built with LWS_WITH_PLUGINS
 * (Homebrew's, for one) always loads the protocol plugins in its
 * test-server plugin dir and mounts all of them on its internal "system"
 * vhost, whatever the creation info says. One of them, lws_raw_test, keeps
 * a zero-initialised fifo fd when it has no "fifo-path" pvo and close()s it
 * on PROTOCOL_DESTROY, so every context teardown closed the process's fd 0.
 * The next context then opened /dev/urandom as fd 0 ("ZERO RANDOM FD"),
 * client TLS init failed and every later connection with it. Keeping one
 * context also spares each reconnect a context + TLS re-init. */
static struct lws_context *g_lws_context = NULL;

/* nostrc-e7ajy: libnostr's own lws log context. A context created without
 * info.log_cx binds to lws's process-global log context, and every wsi/vhost
 * lifecycle tag adjusts that context's refcount without a lock unless lws is
 * built with LWS_MAX_SMP > 1 (Ubuntu's 4.3.x and Homebrew's 5.x are not).
 * Another lws context serviced on another thread in the same process (an
 * embedded server, or the loopback relays in our tests) then races us on that
 * counter: an update is lost and lwsl_refcount_cx()'s assert(refcount) aborts.
 * A private log context keeps our counter on our threads alone (it is touched
 * only on context creation, before the service thread starts, and on the
 * service thread), and stops us rewriting the host's global log level. */
#define NOSTR_LWS_LOG_LEVEL (LLL_USER | LLL_ERR | LLL_HEADER | LLL_CLIENT)
#if defined(LWS_LIBRARY_VERSION_NUMBER) && LWS_LIBRARY_VERSION_NUMBER >= 4003000
#define NOSTR_LWS_HAVE_LOG_CX 1
static lws_log_cx_t g_nostr_lws_log_cx = {
    .u.emit = lwsl_emit_stderr,
    .lll_flags = NOSTR_LWS_LOG_LEVEL,
};
#endif
static pthread_t g_lws_service_thread;
static int g_lws_running = 0;
static int g_lws_stopping = 0;
static pthread_once_t g_runtime_once = PTHREAD_ONCE_INIT;

static void connection_runtime_init_once(void) {
    g_retry_bo.secs_since_valid_ping = (uint16_t)nostr_limit_ws_ping_seconds();
    g_retry_bo.secs_since_valid_hangup = (uint16_t)nostr_limit_ws_hangup_seconds();
    /* Register crypto cleanup BEFORE network cleanup (atexit is LIFO). */
    OPENSSL_init_ssl(0, NULL);
    if (atexit(nostr_connection_shutdown) != 0) abort();
}

void nostr_connection_runtime_init(void) {
    pthread_once(&g_runtime_once, connection_runtime_init_once);
}
static pthread_mutex_t g_lws_mutex = PTHREAD_MUTEX_INITIALIZER;
static NostrConnectionPrivate *g_close_requests = NULL; /* guarded by g_lws_mutex */
static NostrConnectionPrivate *g_rx_work; /* pending receive-flow updates, same lock */

/* ── priv graveyard (nostrc-3pcgj) ─────────────────────────────────────
 * priv_try_ref() has a read-then-ref window: a thread reads conn->priv and
 * can be preempted before its atomic_fetch_add on refs. If the last
 * reference drops in that window and priv were freed immediately, the
 * stranded thread would run atomics on freed heap. Deferring the free by
 * PRIV_GRAVEYARD_DELAY_NS guarantees the stray try_ref instead observes
 * closing==1 on still-valid memory and backs out safely. */
#define PRIV_GRAVEYARD_DELAY_NS (2000000000ULL)  /* 2 seconds */

typedef struct DeferredPriv {
    NostrConnectionPrivate *priv;
    uint64_t                death_ns;
    struct DeferredPriv    *next;
} DeferredPriv;

static pthread_mutex_t g_priv_graveyard_mu = PTHREAD_MUTEX_INITIALIZER;
static DeferredPriv   *g_priv_graveyard_head = NULL;

static uint64_t priv_graveyard_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void priv_graveyard_add(NostrConnectionPrivate *priv) {
    DeferredPriv *node = (DeferredPriv *)malloc(sizeof(DeferredPriv));
    if (!node) return; /* OOM: leak priv rather than reintroduce the UAF */
    node->priv = priv;
    node->death_ns = priv_graveyard_now_ns();
    pthread_mutex_lock(&g_priv_graveyard_mu);
    node->next = g_priv_graveyard_head;
    g_priv_graveyard_head = node;
    pthread_mutex_unlock(&g_priv_graveyard_mu);
}

/* Reap privs dead for longer than the delay. Called from the service loop
 * and from nostr_connection_new() (amortized). */
static void priv_graveyard_reap(void) {
    uint64_t cutoff = priv_graveyard_now_ns() - PRIV_GRAVEYARD_DELAY_NS;
    pthread_mutex_lock(&g_priv_graveyard_mu);
    DeferredPriv **pp = &g_priv_graveyard_head;
    while (*pp) {
        DeferredPriv *node = *pp;
        if (node->death_ns <= cutoff) {
            *pp = node->next;
            free(node->priv->rx_reassembly_buf);
            go_channel_free(node->priv->handshake_done);
            free(node->priv);
            free(node);
        } else {
            pp = &node->next;
        }
    }
    pthread_mutex_unlock(&g_priv_graveyard_mu);
}

/* nostrc-priv-refcount: Refcounted lifetime management for NostrConnectionPrivate.
 *
 * The problem: LWS callbacks capture `conn` from lws_get_opaque_user_data(wsi)
 * as a local variable. Another thread can call nostr_connection_close() which
 * frees conn->priv while the callback is still running. Any subsequent access
 * to priv->mutex (nsync_mu) corrupts heap metadata → malloc_consolidate crash.
 *
 * The solution: priv is refcounted. Callbacks call priv_try_ref() at entry and
 * priv_unref() at exit. priv_try_ref() fails if closing flag is set, preventing
 * new refs after shutdown begins. priv is only freed when refs==0 AND closing==1.
 *
 * Pattern:
 *   NostrConnectionPrivate *priv = priv_try_ref(conn->priv);
 *   if (!priv) return;  // closing, bail out
 *   ... use priv safely ...
 *   priv_unref(priv);
 */

/* Try to acquire a reference to priv. Returns priv on success, NULL if closing.
 * Uses acquire-release semantics to ensure visibility of closing flag. */
static NostrConnectionPrivate *priv_try_ref(NostrConnectionPrivate *priv) {
    if (!priv) return NULL;
    /* Check closing flag first - if set, no new refs allowed */
    if (atomic_load_explicit(&priv->closing, memory_order_acquire)) {
        return NULL;
    }
    /* Increment refs. We use relaxed here because the closing check above
     * provides the necessary synchronization. */
    atomic_fetch_add_explicit(&priv->refs, 1, memory_order_relaxed);
    /* Double-check closing after incrementing refs (TOCTOU protection).
     * If closing was set between our check and increment, undo and fail. */
    if (atomic_load_explicit(&priv->closing, memory_order_acquire)) {
        atomic_fetch_sub_explicit(&priv->refs, 1, memory_order_relaxed);
        return NULL;
    }
    return priv;
}

/* Release a reference to priv. If this is the last ref and closing is set,
 * free the priv struct. */
static void priv_unref(NostrConnectionPrivate *priv) {
    if (!priv) return;
    int old_refs = atomic_fetch_sub_explicit(&priv->refs, 1, memory_order_acq_rel);
    if (old_refs == 1) {
        /* We were the last ref. Check if closing is set. */
        if (atomic_load_explicit(&priv->closing, memory_order_acquire)) {
            /* Safe to free - no more refs and closing is set. Defer the
             * actual free through the priv graveyard (below): a thread may
             * have read conn->priv and been preempted before priv_try_ref's
             * fetch_add; freeing now would let it run atomics on freed
             * memory. The graveyard delay guarantees that stray try_ref
             * observes closing==1 on still-valid memory and backs out
             * (nostrc-3pcgj). */
            priv_graveyard_add(priv);
        }
        /* If closing is not set, someone else will free when they set closing */
    }
}

/* The reader only posts desired state; the service loop owns WSI calls.
 * A work item owns a private-data ref, not a WSI or a connection pointer. */
static void conn_schedule_rx_flow(NostrConnectionPrivate *priv) {
    pthread_mutex_lock(&g_lws_mutex);
    if (g_lws_context && g_lws_running && !priv->rx_work_queued && priv_try_ref(priv)) {
        priv->rx_work_queued = true;
        priv->rx_work_next = g_rx_work;
        g_rx_work = priv;
        lws_cancel_service(g_lws_context);
    }
    pthread_mutex_unlock(&g_lws_mutex);
}

bool nostr_connection_set_delivery_blocked(NostrConnection *conn, bool blocked) {
    if (!conn) return false;
    NostrConnectionPrivate *priv = conn->priv;
    nsync_mu_lock(&priv->mutex);
    bool active = priv->established && priv->wsi && !atomic_load(&priv->recv_overflow) &&
                  conn->recv_channel && !go_channel_is_closed(conn->recv_channel);
    bool changed = priv->rx_delivery_blocked != blocked;
    if (active) priv->rx_delivery_blocked = blocked;
    nsync_mu_unlock(&priv->mutex);
    if (active && changed) conn_schedule_rx_flow(priv);
    return active;
}

static NostrConnectionPrivate *conn_pop_rx_work(void) {
    pthread_mutex_lock(&g_lws_mutex);
    NostrConnectionPrivate *priv = g_rx_work;
    if (priv) {
        g_rx_work = priv->rx_work_next;
        priv->rx_work_queued = false;
        priv->rx_work_next = NULL;
    }
    pthread_mutex_unlock(&g_lws_mutex);
    return priv;
}

/* Mark priv as closing and release the owner's reference.
 * After this call, priv_try_ref() will fail for all callers.
 * The priv struct will be freed when the last ref is released. */
static void priv_close_and_unref(NostrConnectionPrivate *priv) {
    if (!priv) return;
    /* Set closing flag - this prevents new refs from being acquired */
    atomic_store_explicit(&priv->closing, 1, memory_order_release);
    /* Release the owner's reference */
    priv_unref(priv);
}

/* Deferred cleanup queue - DEPRECATED but kept for conn struct cleanup.
 * With priv refcounting, priv is freed when last ref drops.
 * The conn struct still needs deferred cleanup because it's accessed
 * by LWS callbacks before we can NULL the opaque data. */
#define CONN_GRAVEYARD_DELAY_NS (2000000000ULL)  /* 2 seconds */

typedef struct DeferredConn {
    NostrConnection        *conn;   /* The conn struct itself (may be NULL) */
    NostrConnectionPrivate *priv;   /* The private state (may be NULL) */
    uint64_t                death_ns; /* Monotonic timestamp when added */
    struct DeferredConn    *next;
} DeferredConn;
static DeferredConn *g_deferred_cleanup_head = NULL;

static uint64_t conn_graveyard_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* hq-5ejm4: Connection request queue — moves lws_client_connect_via_info()
 * off caller threads and onto the LWS service thread.  Callers enqueue a
 * request and block on a per-request result channel.  The service loop drains
 * the queue between lws_service() iterations. */
typedef struct {
    char host[256];
    char path[512];
    char address[INET6_ADDRSTRLEN];
    int port;
    int use_ssl;
    NostrConnection *conn;   /* pre-allocated by caller */
    GoChannel *result;        /* capacity-1 channel: carries (intptr_t)1 ok, 0 fail */
    atomic_int refs;          /* caller + queued/service ownership */
    atomic_int cancelled;     /* caller timed out or shutdown cancelled request */
    atomic_int started;       /* service thread has dequeued and may touch conn */
} ConnectionRequest;

static GoChannel *g_conn_request_queue = NULL; /* capacity 32, created under g_lws_mutex */

static void connection_request_ref(ConnectionRequest *req) {
    if (req) atomic_fetch_add_explicit(&req->refs, 1, memory_order_relaxed);
}

static void connection_request_unref(ConnectionRequest *req) {
    if (!req) return;
    if (atomic_fetch_sub_explicit(&req->refs, 1, memory_order_acq_rel) == 1) {
        if (req->result) {
            go_channel_close(req->result);
            go_channel_free(req->result);
        }
        free(req);
    }
}

static void connection_request_cancel(ConnectionRequest *req) {
    if (req) atomic_store_explicit(&req->cancelled, 1, memory_order_release);
}

static int connection_request_is_cancelled(ConnectionRequest *req) {
    return req && atomic_load_explicit(&req->cancelled, memory_order_acquire) != 0;
}

static int connection_request_started(ConnectionRequest *req) {
    return req && atomic_load_explicit(&req->started, memory_order_acquire) != 0;
}

/* Must hold g_lws_mutex when calling.
 * Either or both of conn/priv may be NULL. */
static void deferred_cleanup_add(NostrConnection *conn,
                                 NostrConnectionPrivate *priv) {
    DeferredConn *node = malloc(sizeof(DeferredConn));
    if (!node) return; /* leak on OOM, but better than crash */
    node->conn = conn;
    node->priv = priv;
    node->death_ns = conn_graveyard_now_ns();
    node->next = g_deferred_cleanup_head;
    g_deferred_cleanup_head = node;
}

/* Must hold g_lws_mutex when calling.
 * nostrc-conn-graveyard: Only free connections that have been dead for
 * at least CONN_GRAVEYARD_DELAY_NS. This ensures any in-flight LWS
 * callbacks have completed before we free the memory they're accessing. */
static void deferred_cleanup_process(void) {
    uint64_t cutoff = conn_graveyard_now_ns() - CONN_GRAVEYARD_DELAY_NS;
    DeferredConn **pp = &g_deferred_cleanup_head;
    while (*pp) {
        DeferredConn *node = *pp;
        if (node->death_ns <= cutoff) {
            /* Old enough to free */
            *pp = node->next;
            if (node->priv) {
                free(node->priv->rx_reassembly_buf);
                free(node->priv);
            }
            /* nostrc-conn-uaf: Free the conn struct (was previously freed
             * immediately, causing use-after-free in LWS callbacks). */
            free(node->conn);
            free(node);
            /* Continue from same position since we removed current node */
        } else {
            /* Not old enough yet, skip */
            pp = &node->next;
        }
    }
}

static struct lws_context_creation_info connection_context_info(void) {
    struct lws_context_creation_info context_info;
    memset(&context_info, 0, sizeof(context_info));
    context_info.retry_and_idle_policy = &g_retry_bo;
    context_info.port = CONTEXT_PORT_NO_LISTEN;
    context_info.protocols = protocols;
    context_info.gid = -1;
    context_info.uid = -1;
    context_info.options = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT |
                           LWS_SERVER_OPTION_VALIDATE_UTF8;
    /* nostrc-0d0d (privacy charter PD-6): no TLS session resumption.  lws
     * built with LWS_WITH_TLS_SESSIONS (Homebrew's 4.5, among others) keeps a
     * client session cache per vhost, keyed by host and port, and offers the
     * cached session on the next connection to that relay.  Every libnostr
     * connection shares this one context, so a relay could link connections
     * made for different accounts or purposes, even across IP address
     * changes.  Turn the cache off (lws then neither stores nor offers a
     * session) and ask for no TLS 1.2 tickets.  The cost is a full handshake
     * on each reconnect.  (The SSL_CTX settings in websocket_callback's
     * LOAD_EXTRA_CLIENT_VERIFY_CERTS case never run: nostrc-86xt.)
     * tests/test_connection_tls_no_resumption. */
#ifdef LWS_SERVER_OPTION_DISABLE_TLS_SESSION_CACHE
    context_info.options |= LWS_SERVER_OPTION_DISABLE_TLS_SESSION_CACHE;
#endif
    context_info.ssl_client_options_set = SSL_OP_NO_TICKET;
    context_info.fd_limit_per_thread = 4096;
    context_info.pt_serv_buf_size = 32 * 1024;
#ifdef NOSTR_LWS_HAVE_LOG_CX
    context_info.log_cx = &g_nostr_lws_log_cx; /* nostrc-e7ajy */
#endif
    return context_info;
}

/* Service-thread-owned, destroyed with the shared context. Explicit port-zero
 * proxy settings prevent LWS from inheriting proxies from the environment.
 * The default vhost keeps the legacy proxy configuration. */
static struct lws_vhost *connection_direct_vhost(struct lws_context *ctx) {
    static struct lws_vhost *direct;
    if (!direct) {
        struct lws_context_creation_info info = connection_context_info();
        info.vhost_name = "nostrc-direct";
        info.http_proxy_address = ":0";
#if defined(LWS_WITH_SOCKS5)
        info.socks_proxy_address = ":0";
#endif
        direct = lws_create_vhost(ctx, &info);
    }
    return direct;
}

/* hq-5ejm4: Process a connection request on the LWS service thread.
 * Called WITHOUT g_lws_mutex held — safe to do synchronous DNS inside
 * lws_client_connect_via_info() without blocking other mutex users. */
static void service_loop_process_connect_request(ConnectionRequest *req,
                                                  struct lws_context *ctx) {
    if (req) atomic_store_explicit(&req->started, 1, memory_order_release);
    if (!req || connection_request_is_cancelled(req) || !req->conn || !req->conn->priv) {
        if (req && req->result) {
            (void)go_channel_send(req->result, (void *)(intptr_t)0);
        }
        return;
    }

    /* Persist connect parameters on the connection private state so pointers
     * passed into libwebsockets outlive the transient ConnectionRequest. */
    snprintf(req->conn->priv->connect_host, sizeof(req->conn->priv->connect_host), "%s", req->host);
    snprintf(req->conn->priv->connect_path, sizeof(req->conn->priv->connect_path), "%s", req->path);
    req->conn->priv->connect_port = req->port;
    req->conn->priv->connect_use_ssl = req->use_ssl;

    struct lws_client_connect_info ci;
    memset(&ci, 0, sizeof(ci));
    ci.context = ctx;
    ci.address = req->conn->priv->connect_host;
    if (req->address[0]) {
        ci.vhost = connection_direct_vhost(ctx);
        if (!ci.vhost) {
            (void)go_channel_send(req->result, (void *)(intptr_t)0);
            return;
        }
        memcpy(req->conn->priv->connect_address, req->address, sizeof req->address);
        ci.address = req->conn->priv->connect_address;
    }
    ci.port = req->conn->priv->connect_port;
    ci.path = req->conn->priv->connect_path;
    ci.host = req->conn->priv->connect_host;
    ci.origin = req->conn->priv->connect_host;
    ci.ssl_connection = req->conn->priv->connect_use_ssl ? LCCSCF_USE_SSL : 0;
    if (req->address[0]) ci.ssl_connection |= LCCSCF_HTTP_NO_FOLLOW_REDIRECT;
    /* NIP-01 has no WebSocket subprotocol. Keep the local lws callback
     * binding separate from the protocol list offered on the wire. */
    ci.local_protocol_name = "wss";
    ci.protocol = NULL;
    /* nostrc-flp7: no ci.pwsi. lws writes through it (the wsi, and NULL on a
     * failed dial) outside priv->mutex, and can do so after the close path
     * has released priv. priv->wsi is set below, on this thread, before any
     * later callback for the wsi can run; the opaque pointer is set here so
     * even callbacks during the connect call find the connection. */
    ci.opaque_user_data = req->conn;
    ci.userdata = req->conn;
    /* nostrc-ping: Apply keepalive policy to each client connection.
     * Without this, LWS only uses the policy at context level (server).
     * Setting it here enables per-client WS PING/PONG. */
    ci.retry_and_idle_policy = req->conn->priv->idle_policy.secs_since_valid_ping
        ? &req->conn->priv->idle_policy : &g_retry_bo;

    struct lws *wsi = lws_client_connect_via_info(&ci);

    intptr_t ok = (wsi != NULL) ? 1 : 0;
    if (wsi) {
        nsync_mu_lock(&req->conn->priv->mutex);
        req->conn->priv->wsi = wsi;
        nsync_mu_unlock(&req->conn->priv->mutex);
        tb_init(&req->conn->priv->tb_bytes,
                (double)nostr_limit_max_bytes_per_sec(),
                (double)nostr_limit_max_bytes_per_sec());
        tb_init(&req->conn->priv->tb_frames,
                (double)nostr_limit_max_frames_per_sec(),
                (double)nostr_limit_max_frames_per_sec());
    }

    /* Signal the blocked caller.  If the caller timed out, the request still
     * holds the queued/service reference until this function returns, so the
     * result channel remains valid and this non-blocking capacity-1 send is safe. */
    (void)go_channel_send(req->result, (void *)ok);
}

static void *lws_service_loop(void *arg) {
    (void)arg;
    for (;;) {
        // Read context and running flag under mutex, but DO NOT hold the mutex
        // while calling into libwebsockets service loop.
        pthread_mutex_lock(&g_lws_mutex);
        int running = g_lws_running;
        struct lws_context *ctx = g_lws_context;
        GoChannel *queue = g_conn_request_queue;
        /* Leave requests owned by the queue if the service loop is stopping;
         * never unlink entries that this iteration will not process. */
        NostrConnectionPrivate *close_requests = NULL;
        if (running && ctx) {
            close_requests = g_close_requests;
            g_close_requests = NULL;
        }
        /* nostrc-conn-graveyard: Opportunistically reap old deferred connections.
         * This ensures connections are freed even while other connections are active,
         * as long as they've been dead for at least CONN_GRAVEYARD_DELAY_NS. */
        deferred_cleanup_process();
        priv_graveyard_reap(); /* nostrc-3pcgj: same treatment for priv structs */
        pthread_mutex_unlock(&g_lws_mutex);

        if (!running || !ctx) {
            break;
        }

        /* Only the LWS service thread may shut down a WSI. A queued Nostr
         * CLOSE may have been abandoned by relay cancellation, so socket
         * shutdown is the non-blocking teardown guarantee. */
        while (close_requests) {
            NostrConnectionPrivate *priv = close_requests;
            close_requests = priv->close_next;
            NostrConnection *conn = priv->close_conn;
            struct lws *wsi = priv->wsi; /* callbacks run on this same thread */
            if (wsi) {
                lws_set_timer_usecs(wsi, LWS_SET_TIMER_USEC_CANCEL);
                lws_set_opaque_user_data(wsi, NULL);
                priv->wsi = NULL;
                /* We own the WSI between service calls. An async kill uses
                 * the WSI timeout slot: on Windows the next service call can
                 * advance a writable upgrade and replace that timeout before
                 * it fires, leaving a detached connection open. */
                lws_wsi_close(wsi, LWS_TO_KILL_SYNC);
            }
            conn->priv = NULL;
            priv_close_and_unref(priv);
            pthread_mutex_lock(&g_lws_mutex);
            deferred_cleanup_add(conn, NULL);
            pthread_mutex_unlock(&g_lws_mutex);
        }

        /* nostrc-snap: Process AT MOST ONE connection request per iteration.
         *
         * lws_client_connect_via_info() does SYNCHRONOUS DNS resolution.
         * The old code drained ALL pending requests in a tight while loop,
         * blocking for seconds per request.  With query_thread_func creating
         * temp relays for disconnected relays, 5-10 connection requests
         * easily queue up, blocking the service loop for 10-50 seconds.
         *
         * During that time, lws_service() is NEVER called:
         *   - No LWS_CALLBACK_CLIENT_RECEIVE → no incoming events
         *   - No LWS_CALLBACK_CLIENT_WRITEABLE → send_channel fills up →
         *     write_operations blocks → write_queue fills up →
         *     nostr_relay_write() blocks anything writing from main thread
         *     → UI freezes
         *
         * Fix: process one request, then call lws_service() to keep
         * existing connections alive.  Pending requests are processed
         * in subsequent event-loop iterations. */
        if (queue) {
            ConnectionRequest *req = NULL;
            if (go_channel_try_receive(queue, (void **)&req) == 0 && req) {
                service_loop_process_connect_request(req, ctx);
                connection_request_unref(req); /* drop queued/service ownership */
                /* Enqueue wakeups can coalesce. In particular, a cancelled
                 * request creates no socket activity to wake the next dial.
                 * lws_service() ignores its timeout argument: preserve one
                 * wakeup after consuming work so the queue cannot strand its
                 * remaining entries. The empty-queue iteration does not rearm. */
                lws_cancel_service(ctx);
            }
        }

        // Service events without holding our mutex to avoid deadlocks with
        // threads calling lws_cancel_service() or other lws APIs.
        lws_service(ctx, 50);

        NostrConnectionPrivate *rx;
        while ((rx = conn_pop_rx_work()) != NULL) {
            nsync_mu_lock(&rx->mutex);
            struct lws *wsi = rx->wsi;
            bool close_wsi = false;
            if (wsi && !atomic_load(&rx->closing)) {
                NostrConnection *conn = lws_get_opaque_user_data(wsi);
                if (conn) conn_apply_rx_flow_locked(conn, rx, wsi, true);
                close_wsi = atomic_load(&rx->recv_overflow);
            }
            nsync_mu_unlock(&rx->mutex);
            if (close_wsi) lws_wsi_close(wsi, LWS_TO_KILL_ASYNC);
            priv_unref(rx);
        }

        /* Robustly flush queued outgoing frames. The per-connection
         * writable_pending drain runs in LWS_CALLBACK_EVENT_WAIT_CANCELLED and
         * only fires when that callback's wsi matches the connection's wsi;
         * after a client reconnect (or when the cancel delivers a context-level
         * wsi) a queued write can be stranded with writable_pending set but the
         * CLIENT_WRITEABLE callback never requested — e.g. a short-lived client
         * whose larger publish frame never reaches the relay (nostrc-7k6).
         *
         * libnostr-idle-writable-busy-poll-20260817: The fallback is now
         * BOUNDED.  The old unconditional all-protocol writable request made
         * every established (always-writable) TCP socket return POLLOUT
         * immediately, so lws_service never slept and an idle process
         * busy-polled a full core (~80k poll calls / 4s observed on edge-01).
         * We only arm the sweep while at least one connection actually has a
         * pending queued write; writable_pending is cleared when the queue
         * drains (CLIENT_WRITEABLE with empty send_channel), on wait-cancel
         * handoff, and on close/error, so the sweep self-terminates and idle
         * sockets let poll block for the full 50 ms timeout. */
        if (atomic_load(&g_writable_pending_conns) > 0) {
            lws_callback_on_writable_all_protocol(ctx, &protocols[0]);
        }
    }
    return NULL;
}

// Minimal URL parser for ws/wss URLs: scheme://host[:port][/path]
static void parse_ws_url(const char *url, int *use_ssl, char *host, size_t host_sz,
                         int *port, char *path, size_t path_sz) {
    if (!url || !host || !path || !use_ssl || !port) return;
    *use_ssl = 0;
    *port = 0;
    host[0] = '\0';
    path[0] = '\0';

    const char *p = url;
    if (!strncmp(p, "wss://", 6)) {
        *use_ssl = 1;
        p += 6;
    } else if (!strncmp(p, "ws://", 5)) {
        *use_ssl = 0;
        p += 5;
    }

    // host[:port][/<path>]
    const char *host_start = p;
    const char *host_end = host_start;
    while (*host_end && *host_end != ':' && *host_end != '/') host_end++;
    size_t host_len = (size_t)(host_end - host_start);
    if (host_len >= host_sz) host_len = host_sz - 1;
    memcpy(host, host_start, host_len);
    host[host_len] = '\0';

    const char *after_host = host_end;
    if (*after_host == ':') {
        after_host++;
        char port_buf[8] = {0};
        size_t i = 0;
        while (*after_host && *after_host != '/' && i < sizeof port_buf - 1) {
            if (*after_host < '0' || *after_host > '9') break;
            port_buf[i++] = *after_host++;
        }
        *port = atoi(port_buf);
    }
    if (*after_host == '\0') {
        snprintf(path, path_sz, "/");
    } else if (*after_host == '/') {
        snprintf(path, path_sz, "%s", after_host);
    } else {
        snprintf(path, path_sz, "/");
    }
    if (*port == 0) *port = *use_ssl ? 443 : 80;
}

typedef struct {
    const NostrDialPolicy *policy;
    GoContext *cancel;
    char first[INET6_ADDRSTRLEN];
    bool rejected;
} DialAdmission;

static bool connection_admit_address(const char *address, void *data) {
    DialAdmission *admission = data;
    if (admission->rejected) return false;
    unsigned char bytes[16];
    char numeric[INET6_ADDRSTRLEN];
    int family = address && inet_pton(AF_INET, address, bytes) == 1 ? AF_INET : AF_INET6;
    if ((admission->cancel && go_context_is_canceled(admission->cancel)) ||
        !address || (family == AF_INET6 && inet_pton(AF_INET6, address, bytes) != 1) ||
        !inet_ntop(family, bytes, numeric, sizeof numeric) ||
        !admission->policy->allow_address(numeric, admission->policy->user_data)) {
        admission->rejected = true;
        return false;
    }
    if (!admission->first[0]) strcpy(admission->first, numeric);
    return true;
}

/* The legacy parser silently truncates and accepts malformed authorities.
 * Validate the policy input before calling it so admission and LWS agree
 * on the origin, and never pass a partial or ambiguous authority to TLS. */
static bool connection_validate_policy_url(const char *url, size_t path_size) {
    if (!url || strncmp(url, "wss://", 6) != 0) return false;
    const char *start = url + 6;
    const char *p = start;
    for (; (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
           (*p >= '0' && *p <= '9') || *p == '.' || *p == '-'; ++p) {}
    /* LWS 4.3 stores the TLS verification name in a 128-byte buffer.
     * Refuse longer names instead of verifying a truncated identity. */
    if (p == start || p - start > 127) return false;
    if (*p == ':') {
        const char *digits = ++p;
        unsigned port = 0;
        for (; *p >= '0' && *p <= '9'; ++p) {
            if (p - digits == 5) return false;
            port = port * 10 + (unsigned)(*p - '0');
        }
        if (!port || port > 65535) return false;
    }
    if (*p && *p != '/') return false;
    if (strlen(p) >= path_size) return false;
    for (; *p; ++p)
        if ((unsigned char)*p <= ' ' || *p == 127 || *p == '#') return false;
    return true;
}

/* Runs before enqueue, outside the LWS service thread. Only the copied
 * numeric result crosses the queue boundary. Check all answers before any
 * socket can be opened, even if the first answer was already approved. */
static bool connection_resolve_dial_address(ConnectionRequest *req,
                                            const NostrDialPolicy *policy,
                                            GoContext *cancel) {
    DialAdmission admission = { .policy = policy, .cancel = cancel };
    if ((cancel && go_context_is_canceled(cancel)) ||
        !policy->resolve(req->host, (unsigned)req->port, cancel,
                          connection_admit_address, &admission, policy->user_data) ||
        admission.rejected || !admission.first[0] ||
        (cancel && go_context_is_canceled(cancel)))
        return false;
    memcpy(req->address, admission.first, sizeof req->address);
    return true;
}

NostrConnection *nostr_connection_new(const char *url) {
    return nostr_connection_new_with_context(url, NULL);
}

NostrConnection *nostr_connection_new_with_context(const char *url, GoContext *cancel) {
    return nostr_connection_new_with_dial_options(url, cancel, NULL, 0, 0);
}

NostrConnection *nostr_connection_new_with_dial_policy(const char *url, GoContext *cancel,
                                                      const NostrDialPolicy *policy) {
    return nostr_connection_new_with_dial_options(url, cancel, policy, 0, 0);
}

NostrConnection *nostr_connection_new_with_dial_options(const char *url, GoContext *cancel,
                                                        const NostrDialPolicy *policy,
                                                        uint16_t ping_seconds,
                                                        uint16_t hangup_seconds) {
    if (policy && (!policy->resolve || !policy->allow_address)) return NULL;
    nostr_connection_runtime_init();
    if (cancel && go_context_is_canceled(cancel)) return NULL;
    // Ensure global initialization runs (pulls in init.o and enables metrics auto-init)
    nostr_global_init();

    /* Amortized priv-graveyard reaping even when the service loop is idle
     * (nostrc-3pcgj). */
    priv_graveyard_reap();

    /* Phase 1: Alloc + parse (no lock) */
    NostrConnection *conn = calloc(1, sizeof(NostrConnection));
    NostrConnectionPrivate *priv = calloc(1, sizeof(NostrConnectionPrivate));
    if (!conn || !priv) {
        free(conn);
        free(priv);
        return NULL;
    }
    conn->priv = priv;
    if (ping_seconds) {
        priv->idle_policy = g_retry_bo;
        priv->idle_policy.secs_since_valid_ping = ping_seconds;
        priv->idle_policy.secs_since_valid_hangup = hangup_seconds;
    }
    atomic_init(&priv->recv_overflow, false);
    conn->priv->enable_compression = 0;
    /* nostrc-priv-refcount: Initialize refcount to 1 (owner's ref).
     * Callbacks will acquire additional refs via priv_try_ref().
     * The owner releases via priv_close_and_unref() in nostr_connection_close(). */
    atomic_store_explicit(&conn->priv->refs, 1, memory_order_relaxed);
    atomic_store_explicit(&conn->priv->closing, 0, memory_order_relaxed);
    nsync_mu_init(&conn->priv->mutex);
    nsync_cv_init(&conn->priv->handshake_cv);
    priv->handshake_done = go_channel_create(1);

    // Check for test mode: bypass real network and event loop
    const char *test_env = getenv("NOSTR_TEST_MODE");
    int test_mode = (test_env && *test_env && strcmp(test_env, "0") != 0) ? 1 : 0;

    if (test_mode) {
        if (policy) goto fail;
        fprintf(stderr, "[nostr] NOSTR_TEST_MODE=1: offline mode enabled (no network I/O)\n");
        conn->priv->test_mode = 1;
        conn->recv_channel = go_channel_create(256);
        conn->send_channel = go_channel_create(16);
        atomic_fetch_add(&g_unreleased_connections, 1);
        // No context / thread in test mode
        return conn;
    }

    /* Create channels BEFORE enqueue — websocket_callback may fire
     * immediately after lws_client_connect_via_info returns on the
     * service thread, so recv_channel must exist. */
    /* nostrc-kw9r: Bump recv_channel from 256 → 2048.
     * At startup relays burst hundreds of stored events.  The LWS service
     * thread is a singleton shared by ALL connections — when even one
     * recv_channel is full the retry/drop loop blocks every connection.
     * 2048 pointers ≈ 16 KB, trivial memory for 8× headroom. */
    conn->recv_channel = go_channel_create(2048);
    conn->send_channel = go_channel_create(16);

    ConnectionRequest *req = calloc(1, sizeof(ConnectionRequest));
    if (!req) goto fail;
    if (policy && !connection_validate_policy_url(url, sizeof req->path)) {
        free(req);
        goto fail;
    }
    parse_ws_url(url, &req->use_ssl, req->host, sizeof req->host,
                 &req->port, req->path, sizeof req->path);
    if (policy && !connection_resolve_dial_address(req, policy, cancel)) {
        free(req);
        goto fail;
    }

    /* Phase 2: Ensure shared context (fast mutex — microseconds, not seconds) */
    struct lws_context_creation_info context_info = connection_context_info();

    pthread_mutex_lock(&g_lws_mutex);
    if (g_lws_stopping) {
        pthread_mutex_unlock(&g_lws_mutex);
        free(req);
        goto fail;
    }
    if (!g_lws_context) {
#ifndef NOSTR_LWS_HAVE_LOG_CX
        /* Pre-4.3 lws has only the global level: set it once, not per dial. */
        lws_set_log_level(NOSTR_LWS_LOG_LEVEL, NULL);
#endif
        g_lws_context = lws_create_context(&context_info);
        if (!g_lws_context) {
            pthread_mutex_unlock(&g_lws_mutex);
            free(req);
            go_channel_close(conn->recv_channel);
            go_channel_free(conn->recv_channel);
            go_channel_close(conn->send_channel);
            go_channel_free(conn->send_channel);
            go_channel_free(priv->handshake_done);
            free(priv);
            free(conn);
            return NULL;
        }
        g_lws_running = 1;
        int thread_rc = pthread_create(&g_lws_service_thread, NULL, lws_service_loop, NULL);
        if (thread_rc != 0) {
            struct lws_context *failed_ctx = g_lws_context;
            g_lws_context = NULL;
            g_lws_running = 0;
            pthread_mutex_unlock(&g_lws_mutex);
            lws_context_destroy(failed_ctx);
            free(req);
            go_channel_close(conn->recv_channel);
            go_channel_free(conn->recv_channel);
            go_channel_close(conn->send_channel);
            go_channel_free(conn->send_channel);
            go_channel_free(priv->handshake_done);
            free(priv);
            free(conn);
            return NULL;
        }
    }
    if (!g_conn_request_queue) {
        g_conn_request_queue = go_channel_create(32);
    }
    pthread_mutex_unlock(&g_lws_mutex);

    /* Phase 3: Enqueue connection request + block on result.
     * Legacy dials may still resolve synchronously in LWS. The service
     * thread calls LWS without holding g_lws_mutex. */
    req->conn = conn;
    req->result = go_channel_create(1);
    atomic_init(&req->refs, 1);      /* caller ownership */
    atomic_init(&req->cancelled, 0);
    atomic_init(&req->started, 0);
    if (!req->result) { connection_request_unref(req); goto fail; }

    connection_request_ref(req);     /* queued/service ownership */
    GoSelectCase enqueue_cases[2] = {
        { .op = GO_SELECT_SEND, .chan = g_conn_request_queue, .value = req },
        { .op = GO_SELECT_RECEIVE, .chan = cancel ? go_context_done(cancel) : NULL }
    };
    GoSelectResult enqueue_sel = go_select_timeout(enqueue_cases, cancel ? 2 : 1,
                                                   NOSTR_CONNECT_RESULT_TIMEOUT_MS);
    if (enqueue_sel.selected_case != 0 || !enqueue_sel.ok) {
        /* Queue full/stalled or closed (shutting down). */
        connection_request_cancel(req);
        connection_request_unref(req); /* queued/service ownership was not transferred */
        connection_request_unref(req); /* caller ownership */
        goto fail;
    }

    /* Wake the service thread so it drains the queue promptly */
    pthread_mutex_lock(&g_lws_mutex);
    if (g_lws_context) lws_cancel_service(g_lws_context);
    pthread_mutex_unlock(&g_lws_mutex);

    /* Wait for the LWS service thread to initiate the connection, but do not
     * block forever if the service loop dies or stalls.  On timeout we mark the
     * request cancelled; the queued/service reference keeps req/result alive
     * until the service loop either drains or skips it. */
    void *result_val = NULL;
    GoSelectCase result_cases[2] = {
        { .op = GO_SELECT_RECEIVE, .chan = req->result, .recv_buf = &result_val },
        { .op = GO_SELECT_RECEIVE, .chan = cancel ? go_context_done(cancel) : NULL }
    };
    GoSelectResult result_sel = go_select_timeout(result_cases, cancel ? 2 : 1,
                                                  NOSTR_CONNECT_RESULT_TIMEOUT_MS);
    if (result_sel.selected_case != 0 || !result_sel.ok) {
        connection_request_cancel(req);
        if (connection_request_started(req)) {
            /* The service thread may already be inside lws_client_connect_via_info()
             * using req->conn/priv.  Do not free that connection underneath it;
             * wait for its acknowledgement, which keeps the timeout path safe
             * even though this rare in-flight case cannot be cancelled by us. */
            (void)go_channel_receive(req->result, &result_val);
        } else {
            connection_request_unref(req); /* caller ownership */
            goto fail;
        }
    }
    intptr_t ok = (intptr_t)result_val;
    connection_request_unref(req); /* caller ownership */

    if (!ok) goto fail;

    atomic_fetch_add(&g_unreleased_connections, 1);
    return conn;

fail:
    /* The shared context stays up (see g_lws_context). */
    if (conn->recv_channel) { go_channel_close(conn->recv_channel); nostr_connection_recv_channel_free(conn->recv_channel); }
    if (conn->send_channel) { go_channel_close(conn->send_channel); go_channel_free(conn->send_channel); }
    go_channel_free(priv->handshake_done);
    free(priv);
    free(conn);
    return NULL;
}

static _Atomic(NostrConnectionStopHook) g_stop_hook;
static _Atomic(void *) g_stop_hook_data;
void nostr_connection_test_set_stop_hook(NostrConnectionStopHook hook, void *data) {
    atomic_store(&g_stop_hook_data, data);
    atomic_store(&g_stop_hook, hook);
}

/* Terminal, never an ordinary last-socket close: some LWS plugin builds are
 * unsafe to destroy/recreate mid-process. Call after relay owners have drained.
 * No network thread may still run when OpenSSL performs global cleanup. */
void nostr_connection_shutdown(void) {
    pthread_mutex_lock(&g_lws_mutex);
    if (g_lws_stopping) {
        pthread_mutex_unlock(&g_lws_mutex);
        return;
    }
    g_lws_stopping = 1;
    int join = g_lws_running;
    g_lws_running = 0;
    if (g_lws_context) lws_cancel_service(g_lws_context);
    pthread_mutex_unlock(&g_lws_mutex);
    NostrConnectionStopHook stop_hook = atomic_load(&g_stop_hook);
    if (stop_hook) stop_hook(atomic_load(&g_stop_hook_data));
    if (join) pthread_join(g_lws_service_thread, NULL);

    /* With the service thread joined, its queue and WSIs are exclusively ours. */
    NostrConnectionPrivate *rx;
    while ((rx = conn_pop_rx_work()) != NULL) priv_unref(rx);
    ConnectionRequest *req = NULL;
    while (g_conn_request_queue &&
           go_channel_try_receive(g_conn_request_queue, (void **)&req) == 0) {
        connection_request_cancel(req);
        go_channel_send(req->result, NULL);
        connection_request_unref(req);
    }
    /* A close queued while the service thread was inside lws_service() for
     * its last iteration was never taken. Free its WSI here, as the service
     * thread would have: lws_context_destroy() closes only WSIs with a socket
     * in the fd table, and a client between DNS retries has none yet, so a
     * merely detached WSI leaked (nostrc-wrssm). Detached first, so its
     * close callbacks find no connection. */
    while (g_close_requests) {
        NostrConnectionPrivate *priv = g_close_requests;
        g_close_requests = priv->close_next;
        NostrConnection *conn = priv->close_conn;
        struct lws *wsi = priv->wsi;
        priv->wsi = NULL;
        if (wsi) {
            lws_set_opaque_user_data(wsi, NULL);
            lws_wsi_close(wsi, LWS_TO_KILL_SYNC);
        }
        conn->priv = NULL;
        priv_close_and_unref(priv);
        deferred_cleanup_add(conn, NULL);
    }
    if (g_lws_context) lws_context_destroy(g_lws_context);
    g_lws_context = NULL;
    if (g_conn_request_queue) {
        go_channel_close(g_conn_request_queue);
        go_channel_free(g_conn_request_queue);
        g_conn_request_queue = NULL;
    }
    /* All callbacks/owners have drained: no grace period is needed now. */
    while (g_deferred_cleanup_head) {
        DeferredConn *node = g_deferred_cleanup_head;
        g_deferred_cleanup_head = node->next;
        if (node->priv) {
            free(node->priv->rx_reassembly_buf);
            go_channel_free(node->priv->handshake_done);
            free(node->priv);
        }
        free(node->conn);
        free(node);
    }
    pthread_mutex_lock(&g_priv_graveyard_mu);
    while (g_priv_graveyard_head) {
        DeferredPriv *node = g_priv_graveyard_head;
        g_priv_graveyard_head = node->next;
        free(node->priv->rx_reassembly_buf);
        go_channel_free(node->priv->handshake_done);
        free(node->priv);
        free(node);
    }
    pthread_mutex_unlock(&g_priv_graveyard_mu);
}

// Coroutine for processing incoming WebSocket messages
void *websocket_receive_coroutine(void *arg) {
    NostrConnection *conn = (NostrConnection *)arg;
    while (1) {
        WebSocketMessage *msg;
        if (go_channel_receive(conn->recv_channel, (void **)&msg) == 0) {
            printf("Received message: %s\n", msg->data); // Process the message
            free(msg->data);
            free(msg);
        }
    }
}

// Coroutine for processing outgoing WebSocket messages
void *websocket_send_coroutine(void *arg) {
    NostrConnection *conn = (NostrConnection *)arg;
    while (1) {
        WebSocketMessage *msg;
        /* go_channel_receive blocks until message or channel close.
         * When channel is closed, it returns non-zero and we exit. */
        if (go_channel_receive(conn->send_channel, (void **)&msg) != 0) {
            break; /* Channel closed, exit coroutine */
        }
        /* nostrc-send-uaf: Check conn->priv before accessing. The connection
         * may have been closed by another thread, which sets priv->wsi to NULL
         * and eventually frees priv. */
        NostrConnectionPrivate *priv = conn->priv;
        if (priv && priv->wsi) {
            lws_callback_on_writable(priv->wsi);
        }
    }
    return NULL;
}

/* nostrc-oz77: lws connects asynchronously, so nostr_connection_new()
 * returning a connection only means the dial started. This waits for the
 * outcome of the WebSocket handshake. Returns 1 established, -1 failed
 * (refused, TLS, upgrade, or the connection was closed), 0 timed out. */
int nostr_connection_wait_handshake(NostrConnection *conn, uint32_t timeout_ms) {
    return nostr_connection_wait_handshake_with_context(conn, timeout_ms, NULL);
}

int nostr_connection_wait_handshake_with_context(NostrConnection *conn,
                                                uint32_t timeout_ms, GoContext *cancel) {
    if (!conn) return -1;
    NostrConnectionPrivate *priv = priv_try_ref(conn->priv);
    if (!priv) return -1;   /* already closing */
    if (priv->test_mode) {
        priv_unref(priv);
        return 1;
    }
    GoSelectCase cases[2] = {
        { .op = GO_SELECT_RECEIVE, .chan = priv->handshake_done },
        { .op = GO_SELECT_RECEIVE, .chan = cancel ? go_context_done(cancel) : NULL }
    };
    GoSelectResult selected = go_select_timeout(cases, cancel ? 2 : 1, timeout_ms);
    nsync_mu_lock(&priv->mutex);
    int outcome = selected.selected_case == 1 ? -1 : priv->handshake;
    nsync_mu_unlock(&priv->mutex);
    priv_unref(priv);
    return outcome;
}

void nostr_connection_interrupt(NostrConnection *conn) {
    if (!conn) return;
    NostrConnectionPrivate *priv = conn->priv;
    if (priv) {
        nsync_mu_lock(&priv->mutex);
        if (priv->handshake == 0) priv->handshake = -1;
        go_channel_close(priv->handshake_done);
        nsync_cv_broadcast(&priv->handshake_cv);
        nsync_mu_unlock(&priv->mutex);
    }
    if (conn->recv_channel) go_channel_close(conn->recv_channel);
    if (conn->send_channel) go_channel_close(conn->send_channel);
}

void nostr_connection_close(NostrConnection *conn) {
    if (!conn) return;
    nostr_connection_interrupt(conn);
    NostrConnectionPrivate *priv = conn->priv;
    if (priv && atomic_exchange_explicit(&priv->closing, 1, memory_order_acq_rel)) return;
    /* Wake nostr_connection_wait_handshake(): this connection will not
     * complete a handshake any more. */
    if (conn->priv && !conn->priv->test_mode) {
        nsync_mu_lock(&conn->priv->mutex);
        if (conn->priv->handshake == 0) {
            conn->priv->handshake = -1;
            nsync_cv_broadcast(&conn->priv->handshake_cv);
        }
        nsync_mu_unlock(&conn->priv->mutex);
    }
    // Ownership note:
    // - connection_close() closes channels to wake waiters but MUST NOT free them.
    // - nostr_relay_close() is responsible for freeing conn->recv_channel/send_channel
    //   after all workers have exited (see relay.c) to prevent use-after-free.
    // Close channels to unblock any waiters; do not free here to avoid UAF.
    if (conn->recv_channel) go_channel_close(conn->recv_channel);
    if (conn->send_channel) go_channel_close(conn->send_channel);

    if (conn->priv && conn->priv->test_mode) {
        // No libwebsockets context or thread in test mode
        // Use priv_close_and_unref for consistency (refs should be 1 here)
        priv_close_and_unref(conn->priv);
        conn->priv = NULL;
        free(conn);
        return;
    } else if (conn->priv) {
        /* Clear any pending-write accounting for this connection so the
         * global writable-pending count cannot leak a permanently non-zero
         * value (which would re-enable the service-loop POLLOUT sweep
         * forever).  (libnostr-idle-writable-busy-poll-20260817) */
        nsync_mu_lock(&conn->priv->mutex);
        conn_set_writable_pending_locked(conn->priv, 0);
        WebSocketMessage *pending = priv->rx_pending_head;
        priv->rx_pending_head = priv->rx_pending_tail = NULL;
        nsync_mu_unlock(&conn->priv->mutex);
        while (pending) {
            WebSocketMessage *next = pending->rx_next;
            free(pending->data);
            free(pending);
            pending = next;
        }

        /* Keep the owner's private-state reference until the service thread
         * has detached and requested actual WSI shutdown. This also lets a
         * peer-close callback clear priv->wsi before the request is handled. */
        pthread_mutex_lock(&g_lws_mutex);
        priv->close_conn = conn;
        priv->close_next = g_close_requests;
        g_close_requests = priv;
        if (g_lws_context) lws_cancel_service(g_lws_context);
        pthread_mutex_unlock(&g_lws_mutex);
    } else {
        /* conn->priv == NULL: the LWS service thread already detached this
         * connection and handed conn to the deferred-cleanup graveyard,
         * which owns its free (CONN_GRAVEYARD_DELAY_NS). Freeing here would
         * double-free once that delay elapses (nostrc-3pcgj). A connection
         * that never had a priv cannot reach this branch: every published
         * connection gets one in nostr_connection_new(). */
    }
}

void nostr_connection_write_message(NostrConnection *conn, GoContext *ctx, char *message, Error **err) {
    if (!conn || !message) {
        if (err) {
            *err = new_error(1, "Invalid connection or message");
        }
        return;
    }

    // In test mode, pretend the write succeeded without touching websockets
    if (conn->priv && conn->priv->test_mode) {
        return;
    }

    if (!conn->priv) {
        if (err) {
            *err = new_error(1, "connection state unavailable");
        }
        return;
    }

    if (!conn->send_channel) {
        if (err) {
            *err = new_error(1, "send channel unavailable");
        }
        return;
    }

    nsync_mu_lock(&conn->priv->mutex);
    struct lws *wsi = conn->priv->wsi;
    nsync_mu_unlock(&conn->priv->mutex);
    if (!wsi) {
        if (err) {
            *err = new_error(1, "connection not established or already closed");
        }
        return;
    }

    // Prepare the message to send
    size_t message_length = strlen(message);
    WebSocketMessage *msg = malloc(sizeof(WebSocketMessage));
    if (!msg) {
        if (err) {
            *err = new_error(1, "Memory allocation failure for WebSocketMessage");
        }
        return;
    }

    msg->data = malloc(message_length + 1);
    if (!msg->data) {
        free(msg);
        if (err) {
            *err = new_error(1, "Memory allocation failure for message data");
        }
        return;
    }

    strcpy(msg->data, message);
    msg->length = message_length;

    /* nostrc-ws1: Use context-aware send so that relay shutdown (context
     * cancellation) can unblock a worker stuck waiting for space in
     * send_channel.  Previously ctx was ignored ((void)ctx), so
     * write_operations could block forever in go_channel_send() while
     * relay_free_impl waited for the worker → main-thread deadlock. */
    if (go_channel_send_with_context(conn->send_channel, msg, ctx) != 0) {
        free(msg->data);
        free(msg);
        if (err) {
            *err = new_error(1, "failed to enqueue message (channel closed or context canceled)");
        }
        return;
    }
    // Metrics: count enqueued bytes/messages for TX
    nostr_metric_counter_add("ws_tx_enqueued_bytes", (uint64_t)message_length);
    nostr_metric_counter_add("ws_tx_enqueued", 1);

    nsync_mu_lock(&conn->priv->mutex);
    struct lws *wsi_again = conn->priv->wsi;
    if (wsi_again) {
        conn_set_writable_pending_locked(conn->priv, 1);
    }
    nsync_mu_unlock(&conn->priv->mutex);
    if (!wsi_again) {
        if (err) {
            *err = new_error(1, "connection closed before write could schedule");
        }
        return;
    }

    pthread_mutex_lock(&g_lws_mutex);
    struct lws_context *lws_ctx = g_lws_context;
    if (lws_ctx) lws_cancel_service(lws_ctx);
    pthread_mutex_unlock(&g_lws_mutex);

    if (err) *err = NULL;
}

void nostr_connection_read_message(NostrConnection *conn, GoContext *ctx, char *buffer, size_t buffer_size, Error **err) {
    if (!conn || !buffer) {
        if (err) {
            *err = new_error(1, "Invalid connection or buffer");
        }
        return;
    }

    // In test mode, simulate no data and request caller to stop waiting
    if (conn->priv && conn->priv->test_mode) {
        if (err) *err = new_error(1, "test mode: no data");
        return;
    }

    /* nostrc-uaf-lws: Acquire recv_channel ref under priv->mutex to prevent
     * use-after-free.  The relay close path NULLs conn->recv_channel under
     * this mutex before freeing, so if we see a non-NULL pointer and take
     * a ref, the channel can't be freed until we unref. */
    GoChannel *recv_chan = NULL;
    if (conn->priv) {
        nsync_mu_lock(&conn->priv->mutex);
        if (conn->recv_channel && conn->recv_channel->magic == GO_CHANNEL_MAGIC) {
            recv_chan = conn->recv_channel;
            go_channel_ref(recv_chan);
            conn->priv->rx_managed = true;
        }
        nsync_mu_unlock(&conn->priv->mutex);
    }
    if (!recv_chan) {
        if (err) *err = new_error(1, "recv channel invalid or closed");
        return;
    }

    // Also validate ctx->done channel if context is provided
    GoChannel *done_chan = ctx ? ctx->done : NULL;
    if (ctx && (!done_chan || done_chan->magic != GO_CHANNEL_MAGIC)) {
        if (err) *err = new_error(1, "context done channel invalid");
        go_channel_unref(recv_chan);
        return;
    }

    /* Wait on either an incoming message or context cancellation.
     *
     * nostrc-imgdef: REPLACED the 1ms polling loop with proper go_select.
     * The polling loop (nostrc-b0h-revert) was introduced because go_select
     * had a race where messages arrived before waiters were registered.
     * That race is now fixed in select.c — the double-check pattern
     * (try → register → try again) guarantees no lost wakeups.
     *
     * Benefits: eliminates 1ms latency floor, removes CPU-burning spin,
     * and reduces overall system load that contributed to timing-sensitive
     * heap corruption in nsync waiter drain paths. */
    WebSocketMessage *msg = NULL;
    if (ctx) {
        GoChannel *done_chan_sel = ctx->done;
        void *dummy = NULL;
        GoSelectCase cases[2] = {
            { GO_SELECT_RECEIVE, recv_chan,     NULL, (void **)&msg },
            { GO_SELECT_RECEIVE, done_chan_sel, NULL, (void **)&dummy },
        };
        int ncases = (done_chan_sel && done_chan_sel->magic == GO_CHANNEL_MAGIC) ? 2 : 1;
        int sel = go_select(cases, (size_t)ncases);
        if (sel < 0) {
            /* All channels invalid/closed */
            if (err) *err = new_error(1, "Receive failed: all channels closed");
            go_channel_unref(recv_chan);
            return;
        }
        if (sel == 1) {
            /* Context canceled */
            if (err) *err = new_error(1, "Context canceled");
            go_channel_unref(recv_chan);
            return;
        }
        /* sel == 0: got a message (may be NULL if channel closed) */
        if (msg == NULL) {
            if (err) *err = new_error(1, "Receive channel closed");
            go_channel_unref(recv_chan);
            return;
        }
    } else {
        if (go_channel_receive(recv_chan, (void **)&msg) != 0 || !msg) {
            if (err) *err = new_error(1, "Failed to receive message or channel closed");
            go_channel_unref(recv_chan);
            return;
        }
    }

    NostrConnectionPrivate *priv = conn->priv;
    nsync_mu_lock(&priv->mutex);
    bool drained = false;
    if (conn->recv_channel == recv_chan && !go_channel_is_closed(recv_chan)) {
        while (priv->rx_pending_head) {
            WebSocketMessage *pending = priv->rx_pending_head;
            /* The consumer may free pending immediately after the send. */
            WebSocketMessage *next = pending->rx_next;
            if (go_channel_try_send(recv_chan, pending) != 0) break;
            priv->rx_pending_head = next;
            if (!next) {
                priv->rx_pending_tail = NULL;
                if (!priv->wsi) go_channel_close(recv_chan);
            }
        }
        drained = priv->rx_queue_blocked && !priv->rx_pending_head &&
                  go_channel_get_depth(recv_chan) <= recv_chan->capacity / 2;
        if (drained) priv->rx_queue_blocked = false;
    }
    nsync_mu_unlock(&priv->mutex);
    if (drained) conn_schedule_rx_flow(priv);
    if (atomic_load(&priv->recv_overflow)) {
        if (err) *err = new_error(1, "receive queue overflow");
        if (msg) {
            free(msg->data);
            free(msg);
        }
        go_channel_unref(recv_chan);
        return;
    }

    if (msg) {
        // Validate message structure before use
        if (!msg->data && msg->length > 0) {
            // Corrupted message: length > 0 but data is NULL
            if (err) *err = new_error(1, "Corrupted message: data is NULL");
            free(msg);
            go_channel_unref(recv_chan);
            return;
        }

        if (msg->length > 0 && msg->data) {
            // Check if the buffer can accommodate the message and the null terminator
            if (msg->length < buffer_size) {
                strncpy(buffer, msg->data, msg->length);
                buffer[msg->length] = '\0'; // Ensure null termination
            } else {
                // Handle case where message exceeds buffer size
                if (err) {
                    *err = new_error(1, "Buffer too small to hold message");
                }
                // Free memory and return early to avoid issues
                if (msg->data) free(msg->data);
                free(msg);
                go_channel_unref(recv_chan);
                return;
            }
        }

        // Metrics: count dequeued RX bytes/messages delivered to caller
        nostr_metric_counter_add("ws_rx_dequeued_bytes", (uint64_t)msg->length);
        nostr_metric_counter_add("ws_rx_dequeued_messages", 1);

        // Free message memory
        if (msg->data) free(msg->data);
        free(msg);
    }
    go_channel_unref(recv_chan);
}
