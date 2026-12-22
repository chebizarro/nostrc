#ifndef NOSTR_RELAY_PRIVATE_H
#define NOSTR_RELAY_PRIVATE_H

#include "go.h"
#include "nostr-envelope.h"
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

/* The public NIP-42 session and frame types (nostrc-7i6w); also the
 * connection-state enum and callback typedefs, previously duplicated here. */
#include "nostr-relay.h"

struct NostrRelayAuthSigner;   /* relay_auth.c */
struct NostrRelayListener;     /* relay.c */

struct _NostrRelayPrivate {
    nsync_mu mutex;
    bool closing; /* terminal admission/publication fence, guarded by mutex */

    GoContext *connection_context;
    CancelFunc connection_context_cancel;
    NostrDialPolicy dial_policy; /* immutable; resolve == NULL for legacy dials */

    char *challenge;
    uint64_t auth_generation; /* Changes on reconnect or a different challenge. */
    void (*notice_handler)(const char *);
    uint64_t queue_overflows; /* protected by mutex */
    bool (*custom_handler)(const char *);
    GoHashMap *ok_callbacks; /* event_id -> NostrRelayOkWaiter* */
    GoChannel *write_queue;
    GoChannel *subscription_channel_close_queue;
    GoChannel *debug_raw; // optional: emits summary/raw strings for debugging
    GoChannel *reconnect_now; // buffered wake channel for immediate reconnect
    GoWaitGroup workers;

    /* Reconnection with exponential backoff (nostrc-4du) */
    NostrRelayConnectionState connection_state;
    char handshake_error[192];
    NostrRelayReconnectPolicy reconnect_policy; /* zero initial delay selects legacy */
    uint64_t next_reconnect_wake_ms;
    int reconnect_attempt;           /* Number of failed reconnection attempts */
    uint64_t backoff_ms;             /* Current backoff delay in milliseconds */
    uint64_t next_reconnect_time_ms; /* Absolute time (CLOCK_MONOTONIC ms) for next reconnect */
    bool auto_reconnect;             /* Enable/disable auto-reconnection (default: true) */
    bool reconnect_requested;        /* Signal to message_loop to trigger reconnect */

    /* fp-ieg8: who owns reconnection for this relay.
     *
     * The backoff/reconnect loop lives in message_loop, which nostr_relay_connect
     * only spawns AFTER a connection succeeds. A relay whose first dial failed
     * therefore has no loop and, before fp-ieg8, was never re-dialled by anyone.
     * The pool's redial worker fills that gap, and these two fields keep the two
     * mechanisms from fighting over the same relay:
     *
     *   message_loop_active - true while a message_loop is alive and owns
     *                         reconnection. The pool leaves such relays alone.
     *   dial_in_progress    - a claim held by whichever thread is inside a
     *                         connect. Two concurrent nostr_connection_new calls
     *                         on one relay would overwrite relay->connection and
     *                         leak the loser. */
    bool message_loop_active;
    bool dial_in_progress;
    pthread_t dial_owner;
    nsync_cv dial_done_cv; /* synchronous callers join an already claimed dial */

    /* Connection-specific lease counts live in connection-private.h, protected
     * by this relay's mutex; any count reaching zero wakes retirement. */
    nsync_cv conn_leases_cv;
    uint64_t connection_installation; /* increments at each published connection */

    /* Registered callbacks: connection state, NIP-42 AUTH challenge
     * (nostrc-7og), and every ["OK","id",ok,"reason"] message.
     *
     * nostrc-flp7: each is a refcounted slot (relay.c) holding the function,
     * its user data and the owner's destroy notify. The relay holds one
     * reference while the slot is registered. An invocation takes another
     * under @mutex, in the same critical section that reads the pointer, and
     * drops it after the call returns. So an invocation that started before a
     * replace or remove keeps the slot and its user data alive until it
     * returns, and the destroy notify runs only after that. Read and swap
     * these pointers only under @mutex; never call into a slot with @mutex
     * held. */
    struct NostrRelayCallbackSlot *state_slot;
    struct NostrRelayCallbackSlot *auth_slot;
    struct NostrRelayCallbackSlot *ok_slot;
    struct NostrRelayCallbackSlot *auth_result_slot; /* nostrc-7i6w */

    /* nostrc-7i6w: the connection's NIP-42 session (relay_auth.c) and the
     * wire-order stamp of control frames. All guarded by @mutex.
     *  connection_generation - bumped when a connection starts (CONNECTING)
     *  control_sequence      - last stamped control frame, never reset
     *  auth_state            - NostrRelayAuthState of the current connection
     *  auth_state_sequence   - frame that last changed it (challenge/OK)
     *  auth_event_id         - AUTH in flight (SENT) or last answered
     *  auth_identity_generation - of the signer that produced auth_event_id
     *  auth_demanded         - ON_DEMAND: an auth-required refusal arrived
     *  auth_signer           - registration (ref held); NULL: never AUTH
     *  auth_request          - attempt being signed (ref held); its relay
     *                          pointer is non-NULL exactly while this holds it
     * Lock order: request mutex -> @mutex. Never call into a signer, cancel
     * handler or callback with @mutex held. */
    uint64_t connection_generation;
    uint64_t control_sequence;
    int auth_state;
    uint64_t auth_state_sequence;
    uint64_t auth_attempt; /* invalidates signed/queued AUTH on supersession */
    char auth_event_id[65];
    char *auth_event_challenge; /* challenge auth_event_id answers */
    uint64_t auth_identity_generation;
    bool auth_demanded;
    struct NostrRelayAuthSigner *auth_signer;
    struct NostrRelayAuthRequest *auth_request;
    /* Internal listeners (SimplePool): connected / AUTH result. */
    struct NostrRelayListener *listeners;
};

typedef struct _NostrRelayWriteRequest {
    char *msg;
    GoChannel *answer;
    uint64_t auth_attempt; /* 0 for ordinary writes */
    uint64_t connection_generation;
} NostrRelayWriteRequest;

typedef void (*NostrRelayOkCallback)(bool, char *);

typedef struct _NostrRelayOkResult {
    bool ok;
    bool disconnected; /* Local transport loss, not a relay's OK false. */
    char *reason;
} NostrRelayOkResult;

typedef struct _NostrRelayOkWaiter {
    atomic_uint refs; /* caller + map (including a detached failure iterator) */
    GoChannel *done; /* carries NostrRelayOkResult* */
} NostrRelayOkWaiter;

/* nostrc-vpha: test seam. When set, nostr_relay_connect() calls @hook after
 * its dial succeeds and before it publishes the connection, so a test can
 * hold two dials there and force their race. NULL (the default) otherwise. */
typedef void (*NostrRelayDialHook)(struct NostrRelay *relay, void *data);
void nostr_relay_test_set_dial_hook(NostrRelayDialHook hook, void *data);
/* nostrc-vpha B1: test seam. When set, the message loop's reconnect calls
 * @hook after its own dial succeeds and before it installs (or, when a
 * nostr_relay_connect() published one meanwhile, adopts) a connection. */
void nostr_relay_test_set_reconnect_hook(NostrRelayDialHook hook, void *data);
/* Private barriers after detaching an old connection / before a leased write. */
void nostr_relay_test_set_retire_hook(NostrRelayDialHook hook, void *data);
void nostr_relay_test_set_lease_hook(NostrRelayDialHook hook, void *data);
void nostr_relay_test_set_pending_ok_hook(NostrRelayDialHook hook, void *data);
void nostr_relay_test_set_loop_exit_hook(NostrRelayDialHook hook, void *data);

/* nostrc-xbso: releases the caller's reference on an answer channel of
 * nostr_relay_write() it will not read (any more): closes it, so the writer's
 * answer fails to send and the writer frees it, frees an answer the writer
 * sent before the close (an Error left in the channel was never freed: its
 * last unref frees no items), and unrefs. */
void nostr_relay_write_answer_release(GoChannel *answer);

/* Shared relay control-frame dispatch used by relay.c and relay_optimized.c.
 * Handles NOTICE, EOSE, AUTH, CLOSED, OK, and COUNT. EVENT remains on each
 * receive path so optimized event verification/batching can stay local. */
void nostr_relay_dispatch_control_envelope(struct NostrRelay *relay,
                                           NostrEnvelope *envelope);

/* Worker thread argument struct (nostrc-o56)
 * Used to pass a pre-ref'd context to worker threads to eliminate the race
 * between thread startup and context freeing. The context is ref'd BEFORE
 * spawning the thread, so the worker owns a valid reference from the start. */
typedef struct _NostrRelayWorkerArg {
    struct NostrRelay *relay;
    GoContext *ctx;  /* Pre-ref'd context - worker MUST unref when done */
} NostrRelayWorkerArg;

/* ========================================================================
 * fp-ieg8: dial coordination between a relay and a pool that re-dials it.
 *
 * Internal on purpose. These are the primitives NostrSimplePool's redial
 * worker needs to retry a relay whose initial connect failed without
 * stepping on the relay's own reconnect loop. Not part of the installed
 * API surface -- callers outside libnostr have nostr_relay_reconnect_now().
 * ======================================================================== */

/**
 * nostr_relay_reconnect_is_self_managed:
 *
 * True while this relay has a live message_loop, i.e. it connected at least
 * once and its own backoff loop is responsible for reconnecting it. False for
 * a relay whose first dial failed (no loop was ever spawned) or whose loop has
 * exited -- those are the relays nobody retries unless the pool does.
 */
bool nostr_relay_has_reconnect_policy(struct NostrRelay *relay);
bool nostr_relay_reconnect_is_self_managed(struct NostrRelay *relay);

/**
 * nostr_relay_dial_try_claim:
 *
 * Claims the exclusive right to call nostr_relay_connect() on @relay.
 * Returns false when another thread is already inside a dial, when the relay's
 * own loop owns reconnection, when auto-reconnect is disabled, or when the
 * connection context has been cancelled (the relay is being torn down).
 *
 * Every claim that succeeds must be released with nostr_relay_dial_release().
 */
bool nostr_relay_dial_try_claim(struct NostrRelay *relay);

/**
 * nostr_relay_wait_for_dial:
 *
 * Blocks until no other thread holds @relay's dial claim, so a synchronous
 * caller that lost the claim joins the attempt in flight (nostrc-1h2ze).
 * Returns at once when no dial is claimed, or when the calling thread is the
 * one dialling (a state callback re-entering the pool during its own dial).
 * Starts no dial and does not wait out a backoff. The caller keeps @relay
 * alive for the duration.
 */
void nostr_relay_wait_for_dial(struct NostrRelay *relay);

/**
 * nostr_relay_dial_release:
 * @connected: whether the dial established a connection
 *
 * Releases the claim and records the outcome in the relay's existing backoff
 * state, so a pool-driven dial advances reconnect_attempt / next_reconnect_ms
 * exactly the way message_loop's own reconnect does. On failure the relay is
 * left in NOSTR_RELAY_STATE_BACKOFF with next_reconnect_time_ms set, which is
 * what nostr_relay_get_next_reconnect_ms() reports to the redial worker.
 */
void nostr_relay_dial_release(struct NostrRelay *relay, bool connected);

/* ========================================================================
 * nostrc-7i6w: NIP-42 session internals (relay_auth.c) and relay listeners.
 * ======================================================================== */

/* Stamps one control frame on the reader thread: takes the next sequence and
 * snapshots the generations and NIP-42 state, under the relay mutex. */
void nostr_relay_stamp_frame(struct NostrRelay *relay, NostrRelayFrameInfo *out);

/* Under relay->priv->mutex: forget the session for a new connection or a new
 * challenge. Returns the attempt in flight, stolen; the caller cancels it
 * with nostr_relay_auth_request_cancel_stolen() after unlocking. */
struct NostrRelayAuthRequest *nostr_relay_auth_reset_locked(struct NostrRelay *relay,
                                                           bool new_connection,
                                                           uint64_t sequence);
void nostr_relay_auth_request_cancel_stolen(struct NostrRelayAuthRequest *request);

/* Reader-thread hooks, called without the relay mutex. */
void nostr_relay_auth_after_challenge(struct NostrRelay *relay);
/* True when @event_id was this connection's AUTH (consumed by the session). */
bool nostr_relay_auth_on_ok(struct NostrRelay *relay, const char *event_id, bool ok,
                            const char *reason, const NostrRelayFrameInfo *frame);
/* A CLOSED or OK false; acts on an "auth-required:" refusal. */
void nostr_relay_auth_on_refusal(struct NostrRelay *relay, const char *reason);
/* nostr_relay_write() of an ["AUTH",{...}] frame written by the caller
 * itself (hand-rolled AUTH): if it answers the current challenge, the session
 * tracks it as SENT so its OK is correlated like nostr_relay_send_auth(). */
uint64_t nostr_relay_auth_observe_frame(struct NostrRelay *relay, const char *frame,
                                       uint64_t *connection_generation);
/* Generation-fenced, nonblocking AUTH queue admission; does not observe raw
 * frames again. The writer validates the same token when leasing a connection. */
GoChannel *nostr_relay_write_auth(struct NostrRelay *relay, const char *frame,
                                 uint64_t attempt, uint64_t connection_generation);
/* Private deterministic test barrier between signature admission and enqueue. */
void nostr_relay_test_set_auth_write_hook(NostrRelayDialHook hook, void *data);
/* First step of relay teardown: cancels the attempt, drops the signer. */
void nostr_relay_auth_teardown(struct NostrRelay *relay);
/* relay.c: the public AUTH result callback, then listeners. No locks held. */
void nostr_relay_emit_auth_result(struct NostrRelay *relay, const NostrRelayAuthResult *result);

typedef enum {
    NOSTR_RELAY_LISTEN_CONNECTED = 1,   /* a connection became CONNECTED */
    NOSTR_RELAY_LISTEN_AUTH_RESULT = 2, /* an AUTH ended (accepted/rejected/failed) */
    NOSTR_RELAY_LISTEN_DISCONNECTED = 3,
    NOSTR_RELAY_LISTEN_REDIAL_WAKE = 4
} NostrRelayListenEvent;
typedef void (*NostrRelayListenFunc)(struct NostrRelay *relay, NostrRelayListenEvent event,
                                     void *user_data);
/* Adds a listener; @user_data is owned (refcounted by the caller, @destroy
 * releases it after removal and after any call in progress returns).
 * Returns an opaque handle for nostr_relay_remove_listener(), or NULL (then
 * @destroy has run). Listeners run on relay worker threads, no locks held. */
void *nostr_relay_add_listener(struct NostrRelay *relay, NostrRelayListenFunc fn,
                               void *user_data, NostrRelayDestroyNotify destroy);
void nostr_relay_remove_listener(struct NostrRelay *relay, void *handle);
void nostr_relay_notify_listeners(struct NostrRelay *relay, NostrRelayListenEvent event);

#endif // NOSTR_RELAY_PRIVATE_H
