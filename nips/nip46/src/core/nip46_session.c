#include "nostr/nip46/nip46_types.h"
#include "nostr/nip46/nip46_client.h"
#include "nostr/nip46/nip46_bunker.h"
#include "nostr/nip46/nip46_msg.h"
#include "nostr/nip04.h"
#include "nostr/nip44/nip44.h"
#include "nostr-keys.h"
#include "nostr-event.h"
#include "nostr-simple-pool.h"
#include "nostr-relay.h"
#include "nostr-filter.h"
#include "nostr-tag.h"
#include "nostr-subscription.h"
#include "select.h"
#include "error.h"
#include "error_codes.h"
#include "secure_buf.h"
#include "json.h"
#include <jansson.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <errno.h>
#include <unistd.h>
#include <sys/time.h>

/* Forward prototypes for local helpers */
static int csv_split(const char *csv, char ***out_vec, size_t *out_n);
static void csv_free(char **vec, size_t n);
static void acl_set_perms(NostrNip46Session *s, const char *client_pk, const char *perms_csv);
static int acl_has_perm(const NostrNip46Session *s, const char *client_pk, const char *method);

/* nostrc-32yf: Session state machine */
typedef enum {
    NIP46_STATE_DISCONNECTED = 0,  /* No pool, no connection */
    NIP46_STATE_CONNECTING,        /* Pool started, waiting for relay */
    NIP46_STATE_CONNECTED,         /* Relay connected, subscription active */
    NIP46_STATE_STOPPING           /* Shutting down */
} Nip46SessionState;

/* C2 (nostrc-ot2c.3): opaque, thread-safe cancellation handle.
 *
 * The handle is intentionally minimal: an atomic cancelled flag polled by
 * the RPC wait loop at each 500 ms slice boundary. This bounds cancel
 * latency well below the default 30 s response timeout without introducing
 * cross-thread callback lock ordering. Callers may share one handle across
 * threads; a single handle may be attached to at most one active request
 * at a time (documented at the public API). */
struct NostrNip46CancelHandle {
    int cancelled;   /* atomic via __atomic_* */
    int refcount;    /* atomic via __atomic_* */
};

NostrNip46CancelHandle *nostr_nip46_cancel_handle_new(void) {
    NostrNip46CancelHandle *h = (NostrNip46CancelHandle *)calloc(1, sizeof(*h));
    if (!h) return NULL;
    __atomic_store_n(&h->refcount, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&h->cancelled, 0, __ATOMIC_RELAXED);
    return h;
}
NostrNip46CancelHandle *nostr_nip46_cancel_handle_ref(NostrNip46CancelHandle *h) {
    if (!h) return NULL;
    __atomic_add_fetch(&h->refcount, 1, __ATOMIC_RELAXED);
    return h;
}
void nostr_nip46_cancel_handle_unref(NostrNip46CancelHandle *h) {
    if (!h) return;
    if (__atomic_sub_fetch(&h->refcount, 1, __ATOMIC_ACQ_REL) == 0) free(h);
}
void nostr_nip46_cancel_handle_cancel(NostrNip46CancelHandle *h) {
    if (!h) return;
    __atomic_store_n(&h->cancelled, 1, __ATOMIC_RELEASE);
}
int nostr_nip46_cancel_handle_is_cancelled(const NostrNip46CancelHandle *h) {
    if (!h) return 0;
    return __atomic_load_n(&((NostrNip46CancelHandle *)h)->cancelled, __ATOMIC_ACQUIRE);
}

#define NIP46_CLOSED_REASON_SIZE 192

typedef struct {
    bool observed;
    uint64_t generation;
    char closed_reason[NIP46_CLOSED_REASON_SIZE];
} Nip46ResponseRelay;

/* Pending RPC request entry - waiting for response from signer */
typedef struct PendingRequest {
    char *request_id;           /* RPC request ID to match response */
    GoChannel *response_chan;   /* Channel to send response to waiting caller */
    uint32_t timeout_ms;        /* nostrc-32yf: Per-request timeout (backward compat) */
    int64_t submit_time_us;     /* nostrc-32yf: Monotonic submit timestamp (usec) */
    int64_t deadline_us;        /* C2 nostrc-ot2c.3: absolute CLOCK_MONOTONIC (usec) */
    NostrNip46CancelHandle *cancel_handle; /* C2: optional; strong ref while attached */
    int cancelled;              /* Protected by pending_mutex */
    int delivered;              /* At most one response can win */
    char closed_reason[NIP46_CLOSED_REASON_SIZE]; /* Protected by pending_mutex */
    size_t closed_relay;
    struct PendingRequest *next;
} PendingRequest;

/* nostrc-z1fb Phase 1: unsolicited-connect waiter.
 *
 * A `nostrconnect://` client sits idle after `client_start` waiting for the
 * signer to send an unsolicited `connect` (an id the client never issued,
 * so the pending-request table cannot dispatch it). One waiter per session
 * — the QR handshake is single-use per attempt; a fresh attempt mints a
 * fresh URI and a fresh waiter. Guarded by `pending_mutex` alongside the
 * pending-request table so the callback's dispatch is one critical
 * section. */
typedef struct ConnectWaiter {
    char *expected_secret;   /* NUL-terminated; wiped + freed on cleanup */
    GoChannel *chan;         /* capacity-1; receives strdup(signer_pubkey_hex) */
    int consumed;            /* 1 once matched — single-use, prevents replay */
} ConnectWaiter;

/* nostrc-13gf: Bounded prioritized RPC work queue.
 * Replaces the old one-detached-pthread-per-async-RPC model, which could
 * spawn unbounded threads during bulk DM hydration. */
typedef struct RpcJob {
    char *method;
    char **params;
    size_t n_params;
    size_t bytes;                /* retained payload size, for the byte cap */
    NostrNip46AsyncCallback callback;
    void *user_data;
    /* C2 (nostrc-ot2c.3): optional per-request options. When present, the
     * queued job carries its own ref to the cancel handle so the caller may
     * fire-and-forget while cancellation stays effective. */
    int64_t deadline_ms;                    /* 0 = session default */
    NostrNip46CancelHandle *cancel_handle;  /* strong ref, NULL if unset */
    struct RpcJob *next;
} RpcJob;

typedef struct Nip46RpcWorker {
    struct NostrNip46Session *session;
    int dedicated_interactive;   /* worker 0 only serves interactive jobs */
    pthread_t tid;
} Nip46RpcWorker;

#define NIP46_RPC_WORKERS         3
#define NIP46_RPC_QUEUE_MAX_HI    64        /* interactive: sign/connect/get_public_key */
#define NIP46_RPC_QUEUE_MAX_LO    256       /* bulk: nip04/nip44 encrypt/decrypt */
#define NIP46_RPC_QUEUE_MAX_BYTES (8u << 20) /* total retained payload cap (8 MiB) */
#define NIP46_RPC_MAX_INTERVAL_MS 10000u    /* clamp for set_rate_limit pacing */

/* nostrc-kk9f: Session registry for callback context.
 * Maps pool pointers to their owning sessions for event dispatch. */
typedef struct SessionRegistryEntry {
    NostrSimplePool *pool;
    struct NostrNip46Session *session;
    struct SessionRegistryEntry *next;
} SessionRegistryEntry;

static pthread_mutex_t s_session_registry_mutex = PTHREAD_MUTEX_INITIALIZER;
static SessionRegistryEntry *s_session_registry = NULL;

typedef struct BunkerReply {
    char **relays;
    size_t n_relays;
    NostrNip46PublishNotify notify;
    void *notify_data;
    int accepted;
    NostrNip46CancelHandle *cancel;
    char *client, *json;
    struct BunkerReply *next;
} BunkerReply;
static void *bunker_reply_worker(void *);

/* Session struct definition */
struct NostrNip46Session {
    /* Session metadata */
    char *note;
    NostrNip46TransportMode transport_mode; /* negotiated per-peer policy */
    /* parsed URI fields */
    char *remote_pubkey_hex;   /* from bunker:// */
    char *client_pubkey_hex;   /* from nostrconnect:// */
    char *secret;              /* client transport private key */
    char *connect_token;       /* URI secret= authorization token */
    char **relays; size_t n_relays;
    /* testing/transport placeholder */
    char *last_reply_json;
    /* bunker callbacks (optional) */
    NostrNip46BunkerCallbacks cbs;
    /* ACL: per-client allowed methods (simple list) */
    struct PermEntry { char *client_pk; char **methods; size_t n_methods; struct PermEntry *next; } *acl_head;

    /* Transport infrastructure for bunker mode */
    NostrSimplePool *pool;                /* relay pool for sending/receiving */
    char *bunker_pubkey_hex;              /* our bunker identity pubkey (x-only hex) */
    char *bunker_secret_hex;              /* our bunker identity secret key (hex) */
    _Atomic int listening;               /* owner/relay/response-worker boundary */
    char *current_request_client_pubkey;  /* client pubkey for current request context */

    pthread_mutex_t bunker_mutex; /* deferred completion vs stop */
    _Atomic unsigned bunker_generation;
    pthread_cond_t bunker_reply_cond;
    pthread_t bunker_reply_thread;
    int bunker_reply_started;
    size_t bunker_reply_count;
    BunkerReply *bunker_reply_head, *bunker_reply_tail;
    NostrNip46RequestHandler request_handler;
    void *request_handler_data;
    NostrNip46BunkerRelayHandler relay_handler;
    void *relay_handler_data;

    /* Client mode transport: persistent pool and subscription for RPC */
    NostrSimplePool *client_pool;         /* Persistent pool for client RPC calls */
    Nip46ResponseRelay *response_relays;    /* Indexed by the fixed client pool relay list */
    size_t response_relay_count;
    int client_pool_started;              /* Whether client pool is running */
    pthread_mutex_t pending_mutex;        /* Protects pending_requests */
    PendingRequest *pending_requests;     /* Linked list of pending RPC requests */
    char *derived_client_pubkey;          /* Client pubkey derived from secret */

    /* nostrc-z1fb Phase 1: unsolicited-connect waiter for nostrconnect://.
     * Guarded by pending_mutex. NULL when no `await_connect` is armed. */
    ConnectWaiter *connect_waiter;

    /* nostrc-5wj9: Configurable request timeout (0 = use default) */
    uint32_t timeout_ms;

    /* nostrc-32yf: Session state machine */
    Nip46SessionState state;

    /* nostrc-prkl: Client RPC rate limiting (signer-relay flood protection).
     * Bulk operations (e.g. nip44_decrypt for every gift-wrapped DM) used to
     * publish kind-24133 requests unbounded, tripping relay rate limits. */
    pthread_mutex_t rpc_gate_mutex;
    pthread_cond_t  rpc_gate_cond;
    int      rpc_inflight;         /* currently active RPC round-trips */
    int      rpc_gate_waiters;     /* callers blocked waiting for a slot */
    int      rpc_gate_closing;     /* session teardown: reject new entrants */
    int      rpc_max_inflight;     /* 0 = NIP46_DEFAULT_MAX_INFLIGHT */
    uint32_t rpc_min_interval_ms;  /* 0 = NIP46_DEFAULT_MIN_INTERVAL_MS */
    int64_t  rpc_next_send_ms;     /* earliest monotonic time (ms) for next publish */

    /* nostrc-13gf: Reference counting + coordinated shutdown.
     * refcount is managed with __atomic builtins; nostr_nip46_session_free()
     * performs the transport/thread shutdown and drops the owner reference,
     * while short-lived borrowers (e.g. signer-service worker tasks) hold
     * refs so the memory outlives their use. */
    int refcount;
    int shutting_down;             /* set once by nostr_nip46_session_free */

    /* nostrc-13gf: bounded prioritized async RPC work queue */
    pthread_mutex_t q_mutex;
    pthread_cond_t  q_cond;
    RpcJob  *q_head_hi, *q_tail_hi;
    RpcJob  *q_head_lo, *q_tail_lo;
    size_t   q_len_hi, q_len_lo;
    size_t   q_bytes;              /* total retained payload bytes across queues */
    int      q_shutdown;
    int      q_started;            /* workers spawned lazily on first async RPC */
    int      q_n_workers;          /* how many workers actually started */
    Nip46RpcWorker q_workers[NIP46_RPC_WORKERS];
};

/* nostrc-prkl: rate limiting defaults */
#define NIP46_DEFAULT_MAX_INFLIGHT    4
#define NIP46_DEFAULT_MIN_INTERVAL_MS 150

/* nostrc-kk9f: Session registry helper functions.
 * Register a session's pool for callback lookup. */
static void session_registry_add(NostrSimplePool *pool, NostrNip46Session *session) {
    if (!pool || !session) return;

    SessionRegistryEntry *entry = (SessionRegistryEntry *)malloc(sizeof(SessionRegistryEntry));
    if (!entry) return;
    entry->pool = pool;
    entry->session = session;

    pthread_mutex_lock(&s_session_registry_mutex);
    entry->next = s_session_registry;
    s_session_registry = entry;
    pthread_mutex_unlock(&s_session_registry_mutex);
}

/* Unregister a session's pool */
static void session_registry_remove(NostrSimplePool *pool) {
    if (!pool) return;

    pthread_mutex_lock(&s_session_registry_mutex);
    SessionRegistryEntry **pp = &s_session_registry;
    while (*pp) {
        if ((*pp)->pool == pool) {
            SessionRegistryEntry *entry = *pp;
            *pp = entry->next;
            free(entry);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&s_session_registry_mutex);
}

/* Look up a session by pool pointer */
static NostrNip46Session *session_registry_find(NostrSimplePool *pool) {
    if (!pool) return NULL;

    NostrNip46Session *result = NULL;
    pthread_mutex_lock(&s_session_registry_mutex);
    for (SessionRegistryEntry *e = s_session_registry; e; e = e->next) {
        if (e->pool == pool) {
            result = e->session;
            break;
        }
    }
    pthread_mutex_unlock(&s_session_registry_mutex);
    return result;
}

/* nostrc-kk9f: Pending request helper functions.
 * Create a new pending request with a response channel.
 * nostrc-32yf: Now records per-request timeout and submit time. */
static PendingRequest *pending_request_new_ex(const char *request_id,
                                              int64_t deadline_us,
                                              NostrNip46CancelHandle *cancel_handle) {
    if (!request_id) return NULL;

    PendingRequest *pr = (PendingRequest *)calloc(1, sizeof(PendingRequest));
    if (!pr) return NULL;

    pr->request_id = strdup(request_id);
    if (!pr->request_id) {
        free(pr);
        return NULL;
    }

    /* Create channel with capacity 1 - we expect exactly one response */
    pr->response_chan = go_channel_create(1);
    if (!pr->response_chan) {
        free(pr->request_id);
        free(pr);
        return NULL;
    }

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    pr->submit_time_us = (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
    if (deadline_us <= 0) deadline_us = pr->submit_time_us + (int64_t)NOSTR_NIP46_DEFAULT_TIMEOUT_MS * 1000;
    pr->deadline_us = deadline_us;
    /* Preserve legacy field for the deliver() timeout arithmetic and
     * for backward-compatible white-box tests that only pass a relative
     * timeout via pending_request_new(). */
    int64_t remaining_us = deadline_us - pr->submit_time_us;
    if (remaining_us < 0) remaining_us = 0;
    pr->timeout_ms = (uint32_t)((remaining_us + 999) / 1000);
    pr->cancel_handle = cancel_handle ? nostr_nip46_cancel_handle_ref(cancel_handle) : NULL;
    pr->cancelled = 0;
    pr->next = NULL;
    /* Honor a handle that was already cancelled before the request was
     * registered — the very next deliver/wait sees it and terminates. */
    if (pr->cancel_handle &&
        nostr_nip46_cancel_handle_is_cancelled(pr->cancel_handle)) {
        pr->cancelled = 1;
    }
    return pr;
}

/* Backward-compatible constructor kept for the white-box lifetime test and
 * legacy callers that carry only a relative timeout. Leaves deadline_us
 * at 0 so pending_request_deliver's fallback recomputes the deadline from
 * submit_time_us + timeout_ms — preserving the ability of white-box tests
 * to rewind submit_time_us to force expiry without a wall-clock sleep. */
static PendingRequest *pending_request_new(const char *request_id, uint32_t timeout_ms) {
    PendingRequest *pr = pending_request_new_ex(request_id, 0, NULL);
    if (!pr) return NULL;
    pr->timeout_ms = timeout_ms;
    pr->deadline_us = 0;
    return pr;
}

/* Called under pending_mutex. A connection with no REQ boundary yet can
 * still serve replies if established. An undialable relay that never served
 * the REQ must not mask a terminal CLOSED on the relays that did. */
static bool all_response_relays_closed(const NostrNip46Session *s, size_t *closed_relay) {
    if (!s->response_relay_count ||
        s->response_relay_count != s->client_pool->relay_count) return false;
    bool have_closed = false;
    for (size_t i = 0; i < s->response_relay_count; i++) {
        NostrRelay *relay = s->client_pool->relays[i];
        const Nip46ResponseRelay *state = &s->response_relays[i];
        bool current = state->observed &&
            state->generation == nostr_relay_get_connection_generation(relay);
        if (current && state->closed_reason[0]) {
            *closed_relay = i;
            have_closed = true;
        } else if (current || nostr_relay_is_established(relay)) {
            return false;
        }
    }
    return have_closed;
}

static void pending_request_close_response(NostrNip46Session *s, PendingRequest *req,
                                           size_t closed_relay) {
    if (req->delivered || req->cancelled || req->closed_reason[0]) return;
    memcpy(req->closed_reason, s->response_relays[closed_relay].closed_reason,
           sizeof(req->closed_reason));
    req->closed_relay = closed_relay;
    go_channel_close(req->response_chan);
}

/* Add a pending request to the session's list. */
static void pending_request_add(NostrNip46Session *s, PendingRequest *req) {
    if (!s || !req) return;

    pthread_mutex_lock(&s->pending_mutex);
    if (__atomic_load_n(&s->shutting_down, __ATOMIC_ACQUIRE)) {
        req->cancelled = 1;
        go_channel_close(req->response_chan);
    }
    size_t closed_relay;
    if (all_response_relays_closed(s, &closed_relay))
        pending_request_close_response(s, req, closed_relay);
    req->next = s->pending_requests;
    s->pending_requests = req;
    pthread_mutex_unlock(&s->pending_mutex);
}

/* Find and remove a pending request by ID. Returns the request or NULL.
 * Caller takes ownership of returned request. */
static PendingRequest *pending_request_find_and_remove(NostrNip46Session *s, const char *id) {
    if (!s || !id) return NULL;

    PendingRequest *result = NULL;
    pthread_mutex_lock(&s->pending_mutex);
    PendingRequest **pp = &s->pending_requests;
    while (*pp) {
        if ((*pp)->request_id && strcmp((*pp)->request_id, id) == 0) {
            result = *pp;
            *pp = result->next;
            result->next = NULL;
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&s->pending_mutex);
    return result;
}

/* Delivery and terminalization share one lock. The waiter remains the sole
 * owner until it unlinks the request; callbacks never retain a raw pointer
 * beyond this critical section. This also deduplicates relay delivery. */
static int pending_request_deliver(NostrNip46Session *s, const char *id,
                                   char *response_json) {
    int accepted = 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t now_us = (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
    pthread_mutex_lock(&s->pending_mutex);
    for (PendingRequest *pr = s->pending_requests; pr; pr = pr->next) {
        if (strcmp(pr->request_id, id)) continue;
        int64_t effective_deadline = pr->deadline_us
            ? pr->deadline_us
            : pr->submit_time_us + (int64_t)pr->timeout_ms * 1000;
        if (!pr->cancelled && !pr->delivered && !pr->closed_reason[0] &&
            now_us < effective_deadline &&
            !(pr->cancel_handle && nostr_nip46_cancel_handle_is_cancelled(pr->cancel_handle)) &&
            go_channel_try_send(pr->response_chan, response_json) == 0) {
            pr->delivered = 1;
            accepted = 1;
        }
        break;
    }
    pthread_mutex_unlock(&s->pending_mutex);
    return accepted;
}

static void pending_request_free(PendingRequest *pr) {
    if (!pr) return;
    if (pr->response_chan) {
        go_channel_close(pr->response_chan);
        void *abandoned = NULL;
        if (go_channel_try_receive(pr->response_chan, &abandoned) == 0)
            free(abandoned);
        go_channel_free(pr->response_chan);
    }
    if (pr->cancel_handle) nostr_nip46_cancel_handle_unref(pr->cancel_handle);
    free(pr->request_id);
    free(pr);
}

/* Called only by the request owner after it stops waiting. */
static void pending_request_cancel(NostrNip46Session *s, const char *request_id) {
    pending_request_free(pending_request_find_and_remove(s, request_id));
}

/* Common helpers */
static NostrNip46Session *session_new(const char *note) {
    NostrNip46Session *s = (NostrNip46Session *)calloc(1, sizeof(*s));
    if (!s) return NULL;
    pthread_mutex_init(&s->pending_mutex, NULL);
    pthread_mutex_init(&s->bunker_mutex, NULL);
    pthread_cond_init(&s->bunker_reply_cond, NULL);
    /* nostrc-prkl: RPC rate limiting gate */
    pthread_mutex_init(&s->rpc_gate_mutex, NULL);
    pthread_cond_init(&s->rpc_gate_cond, NULL);
    s->rpc_inflight = 0;
    s->rpc_gate_waiters = 0;
    s->rpc_gate_closing = 0;
    s->rpc_max_inflight = 0;      /* use default */
    s->rpc_min_interval_ms = 0;   /* use default */
    s->rpc_next_send_ms = 0;
    /* nostrc-13gf: refcount + async work queue */
    s->refcount = 1;
    s->shutting_down = 0;
    pthread_mutex_init(&s->q_mutex, NULL);
    pthread_cond_init(&s->q_cond, NULL);
    /* Standard NIP-46 uses NIP-44 v2. Compatibility transports require
     * an explicit per-session selection before transport starts. */
    s->transport_mode = NOSTR_NIP46_TRANSPORT_NIP44_V2;
    if (note) s->note = strdup(note);
    return s;
}

/* Accept common public key encodings used across modules: 
 * - 64 hex (x-only) 
 * - 66 hex (33B compressed SEC1) 
 * - 130 hex (65B uncompressed SEC1)
 */
static int is_valid_pubkey_hex_relaxed(const char *hex) {
    if (!hex) return 0;
    size_t n = strlen(hex);
    if (!(n == 64 || n == 66 || n == 130)) return 0;
    for (size_t i=0;i<n;++i) {
        char c = hex[i];
        if (!((c>='0'&&c<='9')||(c>='a'&&c<='f')||(c>='A'&&c<='F'))) return 0;
    }
    return 1;
}

/* --- Hex helpers and SEC1 -> x-only conversion --- */
static int hex_nibble(char c){
    if (c>='0' && c<='9') return c - '0';
    if (c>='a' && c<='f') return 10 + (c - 'a');
    if (c>='A' && c<='F') return 10 + (c - 'A');
    return -1;
}
static int hex_to_bytes_exact(const char *hex, unsigned char *out, size_t outlen){
    if (!hex || !out) return -1;
    size_t n = strlen(hex);
    if (n != outlen*2) return -1;
    for (size_t i=0;i<outlen;i++){
        int h = hex_nibble(hex[2*i]);
        int l = hex_nibble(hex[2*i+1]);
        if (h<0 || l<0) return -1;
        out[i] = (unsigned char)((h<<4) | l);
    }
    return 0;
}
/* Accept 64/66/130 hex and output 32-byte x-only pubkey */
static int parse_peer_xonly32(const char *hex, unsigned char out32[32]){
    if (!hex || !out32) return -1;
    size_t n = strlen(hex);
    if (n == 64){
        return hex_to_bytes_exact(hex, out32, 32);
    } else if (n == 66){
        unsigned char comp[33];
        if (hex_to_bytes_exact(hex, comp, 33) != 0) return -1;
        /* SEC1 compressed: first byte 0x02 or 0x03, next 32 are x */
        if (!(comp[0] == 0x02 || comp[0] == 0x03)) return -1;
        memcpy(out32, comp+1, 32);
        return 0;
    } else if (n == 130){
        unsigned char uncmp[65];
        if (hex_to_bytes_exact(hex, uncmp, 65) != 0) return -1;
        /* SEC1 uncompressed: first byte 0x04, next 32 are x, next 32 are y */
        if (uncmp[0] != 0x04) return -1;
        memcpy(out32, uncmp+1, 32);
        return 0;
    }
    return -1;
}
static int parse_sk32(const char *hex, unsigned char out32[32]){
    if (!hex || !out32) return -1;
    return hex_to_bytes_exact(hex, out32, 32);
}

/* Bunker sessions retain the identity key used when relay transport starts.
 * Prefer that key thereafter so encryption and event signing cannot drift if
 * the generic session secret is changed. Client/local sessions use secret. */
static const char *nip46_transport_secret_hex(const NostrNip46Session *s) {
    if (!s) return NULL;
    return s->bunker_secret_hex ? s->bunker_secret_hex : s->secret;
}

static int nip46_base64_value(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return (int)(c - 'A');
    if (c >= 'a' && c <= 'z') return 26 + (int)(c - 'a');
    if (c >= '0' && c <= '9') return 52 + (int)(c - '0');
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* Validate one complete canonical RFC 4648 base64 component without decoding.
 * This prevents a configured NIP-04 mode from accepting a different envelope
 * merely because the lower-level decoder ignores a suffix or unused bits. */
static int nip46_is_canonical_base64(const char *s, size_t len) {
    if (!s || len == 0 || (len & 3u) != 0) return 0;

    size_t padding = 0;
    if (s[len - 1] == '=') padding++;
    if (len > 1 && s[len - 2] == '=') padding++;
    if (padding > 2) return 0;

    const size_t data_len = len - padding;
    for (size_t i = 0; i < data_len; ++i) {
        if (nip46_base64_value((unsigned char)s[i]) < 0) return 0;
    }
    for (size_t i = data_len; i < len; ++i) {
        if (s[i] != '=') return 0;
    }

    if (padding == 1) {
        int v = nip46_base64_value((unsigned char)s[len - 2]);
        if (v < 0 || (v & 0x03) != 0) return 0;
    } else if (padding == 2) {
        int v = nip46_base64_value((unsigned char)s[len - 3]);
        if (v < 0 || (v & 0x0f) != 0) return 0;
    }
    return 1;
}

static int nip46_is_exact_nip04_legacy(const char *ciphertext) {
    if (!ciphertext || strncmp(ciphertext, "v=2:", 4) == 0) return 0;
    const char *q = strstr(ciphertext, "?iv=");
    if (!q || q == ciphertext || strstr(q + 4, "?iv=") != NULL) return 0;
    return nip46_is_canonical_base64(ciphertext, (size_t)(q - ciphertext)) &&
           nip46_is_canonical_base64(q + 4, strlen(q + 4));
}

static int nip46_is_exact_nip04_aead(const char *ciphertext) {
    return ciphertext && strncmp(ciphertext, "v=2:", 4) == 0 &&
           nip46_is_canonical_base64(ciphertext + 4, strlen(ciphertext + 4));
}

/* nostrc-13gf: Final destructor - runs when the last reference drops.
 * All transport and worker threads are already stopped by the shutdown in
 * nostr_nip46_session_free(); only memory and sync primitives remain. */
static void session_destroy(NostrNip46Session *s) {
    if (!s) return;
    if (s->note) { memset(s->note, 0, strlen(s->note)); free(s->note); }
    if (s->remote_pubkey_hex) { free(s->remote_pubkey_hex); }
    if (s->client_pubkey_hex) { free(s->client_pubkey_hex); }
    if (s->secret) { secure_wipe(s->secret, strlen(s->secret)); free(s->secret); }
    if (s->connect_token) { secure_wipe(s->connect_token, strlen(s->connect_token)); free(s->connect_token); }
    if (s->relays) { for (size_t i=0;i<s->n_relays;++i) free(s->relays[i]); free(s->relays); }
    if (s->last_reply_json) free(s->last_reply_json);
    /* free ACL */
    struct PermEntry *it = s->acl_head; while (it) { struct PermEntry *nx = it->next; if (it->client_pk) free(it->client_pk); if (it->methods){ for(size_t i=0;i<it->n_methods;++i) free(it->methods[i]); free(it->methods);} free(it); it = nx; }
    if (s->bunker_pubkey_hex) { free(s->bunker_pubkey_hex); }
    if (s->bunker_secret_hex) { secure_wipe(s->bunker_secret_hex, strlen(s->bunker_secret_hex)); free(s->bunker_secret_hex); }
    if (s->current_request_client_pubkey) { free(s->current_request_client_pubkey); }
    /* cancel and free leftover pending requests */
    pthread_mutex_lock(&s->pending_mutex);
    PendingRequest *pr = s->pending_requests;
    while (pr) {
        PendingRequest *next = pr->next;
        pending_request_free(pr);
        pr = next;
    }
    s->pending_requests = NULL;
    pthread_mutex_unlock(&s->pending_mutex);
    pthread_mutex_destroy(&s->pending_mutex);
    pthread_mutex_destroy(&s->bunker_mutex);
    pthread_cond_destroy(&s->bunker_reply_cond);
    pthread_mutex_destroy(&s->rpc_gate_mutex);
    pthread_cond_destroy(&s->rpc_gate_cond);
    pthread_mutex_destroy(&s->q_mutex);
    pthread_cond_destroy(&s->q_cond);
    if (s->derived_client_pubkey) { free(s->derived_client_pubkey); }
    if (s->connect_waiter) {
        if (s->connect_waiter->expected_secret) {
            memset(s->connect_waiter->expected_secret, 0,
                   strlen(s->connect_waiter->expected_secret));
            free(s->connect_waiter->expected_secret);
        }
        if (s->connect_waiter->chan) {
            /* Drain any dangling delivery to prevent a leaked signer_pubkey. */
            go_channel_close(s->connect_waiter->chan);
            void *pending = NULL;
            if (go_channel_try_receive(s->connect_waiter->chan, &pending) == 0)
                free(pending);
            go_channel_free(s->connect_waiter->chan);
        }
        free(s->connect_waiter);
        s->connect_waiter = NULL;
    }
    free(s);
}

NostrNip46Session *nostr_nip46_session_ref(NostrNip46Session *s) {
    if (!s) return NULL;
    __atomic_add_fetch(&s->refcount, 1, __ATOMIC_RELAXED);
    return s;
}

void nostr_nip46_session_unref(NostrNip46Session *s) {
    if (!s) return;
    if (__atomic_sub_fetch(&s->refcount, 1, __ATOMIC_ACQ_REL) == 0) {
        session_destroy(s);
    }
}

/* Forward declaration: flush + join the async work queue (defined with the
 * queue implementation below). */
static void nip46_rpc_queue_shutdown(NostrNip46Session *s);

/* nostrc-13gf: Owner shutdown + unref.
 *
 * Shutdown order matters for crash-free teardown while RPCs are active:
 *  1. mark state STOPPING (new RPC entrants reject fast);
 *  2. close the rate-limit gate (queued sync callers bail out);
 *  3. cancel pending requests (in-flight waiters wake via closed channels);
 *  4. flush + join the async work queue (workers exit);
 *  5. drain the gate (wait until every sync entrant has left);
 *  6. only now stop/free the relay pools nobody can be using;
 *  7. drop the owner reference - memory is freed when borrowers finish. */
void nostr_nip46_session_free(NostrNip46Session *s) {
    if (!s) return;

    int already = __atomic_exchange_n(&s->shutting_down, 1, __ATOMIC_ACQ_REL);
    if (already) {
        /* Repeated free(): pure no-op. Only the caller that wins the 0->1
         * transition owns (and below consumes) the owner reference; dropping
         * another ref here could destroy a session that borrowers (workers,
         * signer-service tasks) still hold. */
        fprintf(stderr, "[nip46] session_free: already shutting down (ignored)\n");
        return;
    }

    s->state = NIP46_STATE_STOPPING;

    /* 2. close the gate */
    pthread_mutex_lock(&s->rpc_gate_mutex);
    s->rpc_gate_closing = 1;
    pthread_cond_broadcast(&s->rpc_gate_cond);
    pthread_mutex_unlock(&s->rpc_gate_mutex);

    /* 3. wake in-flight response waiters */
    nostr_nip46_client_cancel_all(s);

    /* 4. stop async workers */
    nip46_rpc_queue_shutdown(s);

    /* 5. drain the gate; periodically re-cancel to catch stragglers that
     * registered a pending request after the first cancel_all pass. */
    pthread_mutex_lock(&s->rpc_gate_mutex);
    while (s->rpc_inflight > 0 || s->rpc_gate_waiters > 0) {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += 250 * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&s->rpc_gate_cond, &s->rpc_gate_mutex, &deadline);
        if (s->rpc_inflight > 0) {
            pthread_mutex_unlock(&s->rpc_gate_mutex);
            nostr_nip46_client_cancel_all(s);
            pthread_mutex_lock(&s->rpc_gate_mutex);
        }
    }
    pthread_mutex_unlock(&s->rpc_gate_mutex);

    nostr_nip46_bunker_stop(s);

    /* 6. transport teardown - nobody is inside the RPC path anymore */
    nostr_nip46_client_stop(s);
    if (s->pool) {
        /* nostrc-zcll.7: unregister the bunker pool so the middleware can
         * no longer find this session. Paired with session_registry_add
         * in bunker_listen. */
        session_registry_remove(s->pool);
        nostr_simple_pool_stop(s->pool);
        nostr_simple_pool_free(s->pool);
        s->pool = NULL;
    }

    /* 7. drop the owner reference */
    nostr_nip46_session_unref(s);
}

/* Client API */
NostrNip46Session *nostr_nip46_client_new(void) {
    return session_new("client");
}

int nostr_nip46_client_connect(NostrNip46Session *s,
                               const char *bunker_uri,
                               const char *requested_perms_csv) {
    (void)requested_perms_csv;
    if (!s || !bunker_uri) return -1;
    /* Reset stored fields */
    if (s->remote_pubkey_hex) { free(s->remote_pubkey_hex); s->remote_pubkey_hex=NULL; }
    if (s->client_pubkey_hex) { free(s->client_pubkey_hex); s->client_pubkey_hex=NULL; }
    if (s->connect_token) { secure_wipe(s->connect_token, strlen(s->connect_token)); free(s->connect_token); s->connect_token=NULL; }
    if (s->relays) { for(size_t i=0;i<s->n_relays;++i) free(s->relays[i]); free(s->relays); s->relays=NULL; s->n_relays=0; }

    if (strncmp(bunker_uri, "bunker://", 9) == 0) {
        NostrNip46BunkerURI u; if (nostr_nip46_uri_parse_bunker(bunker_uri, &u) != 0) return -1;
        if (!is_valid_pubkey_hex_relaxed(u.remote_signer_pubkey_hex)) { nostr_nip46_uri_bunker_free(&u); return -1; }
        s->remote_pubkey_hex = u.remote_signer_pubkey_hex; u.remote_signer_pubkey_hex=NULL;
        s->connect_token = u.secret; u.secret=NULL;
        s->relays = u.relays; s->n_relays = u.n_relays; u.relays=NULL; u.n_relays=0;
        /* A bunker URI never supplies a transport private key. Generate one
         * for client sessions unless the caller already installed one. */
        if (!s->secret && s->note && strcmp(s->note, "client") == 0) {
            s->secret = nostr_key_generate_private();
            if (!s->secret) {
                nostr_nip46_uri_bunker_free(&u);
                return -1;
            }
        }
        fprintf(stderr, "[nip46] client_connect: parsed bunker URI, %zu relays:\n", s->n_relays);
        for (size_t i = 0; i < s->n_relays && s->relays; i++) {
            fprintf(stderr, "  relay[%zu]: %s\n", i, s->relays[i] ? s->relays[i] : "(null)");
        }
        nostr_nip46_uri_bunker_free(&u);
        return 0;
    } else if (strncmp(bunker_uri, "nostrconnect://", 15) == 0) {
        NostrNip46ConnectURI u; if (nostr_nip46_uri_parse_connect(bunker_uri, &u) != 0) return -1;
        if (!is_valid_pubkey_hex_relaxed(u.client_pubkey_hex)) { nostr_nip46_uri_connect_free(&u); return -1; }
        s->client_pubkey_hex = u.client_pubkey_hex; u.client_pubkey_hex=NULL;
        s->connect_token = u.secret; u.secret=NULL;
        s->relays = u.relays; s->n_relays = u.n_relays; u.relays=NULL; u.n_relays=0;
        nostr_nip46_uri_connect_free(&u);
        return 0;
    }
    return -1;
}

/* nostrc-rrfr: Set the signer's pubkey after receiving connect response */
int nostr_nip46_client_set_signer_pubkey(NostrNip46Session *s, const char *signer_pubkey_hex) {
    if (!s || !signer_pubkey_hex) return -1;
    if (strlen(signer_pubkey_hex) != 64) {
        fprintf(stderr, "[nip46] set_signer_pubkey: invalid pubkey length %zu (expected 64)\n",
                strlen(signer_pubkey_hex));
        return -1;
    }
    /* Free existing if any */
    if (s->remote_pubkey_hex) {
        free(s->remote_pubkey_hex);
    }
    s->remote_pubkey_hex = strdup(signer_pubkey_hex);
    if (!s->remote_pubkey_hex) return -1;
    fprintf(stderr, "[nip46] set_signer_pubkey: stored signer pubkey %s\n", signer_pubkey_hex);
    return 0;
}

/* nostrc-1wfi: Set the client's secret key directly for ECDH encryption.
 * This bypasses URI parsing and sets the secret that's used for NIP-04/NIP-44. */
int nostr_nip46_client_set_secret(NostrNip46Session *s, const char *secret_hex) {
    if (!s || !secret_hex) return -1;
    if (strlen(secret_hex) != 64) {
        fprintf(stderr, "[nip46] set_secret: invalid secret length %zu (expected 64)\n",
                strlen(secret_hex));
        return -1;
    }
    /* Validate it's actually a valid hex string */
    for (size_t i = 0; i < 64; i++) {
        char c = secret_hex[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            fprintf(stderr, "[nip46] set_secret: invalid hex character at position %zu\n", i);
            return -1;
        }
    }
    /* LN-10 (security review 2026-11-29): duplicate first so a failed
     * allocation cannot drop the existing secret; wipe with a non-elidable
     * primitive (memset before free is a dead store the compiler may remove). */
    char *replacement = strdup(secret_hex);
    if (!replacement) return -1;
    if (s->secret) {
        secure_wipe(s->secret, strlen(s->secret));
        free(s->secret);
    }
    s->secret = replacement;
    return 0;
}

int nostr_nip46_client_get_public_key(NostrNip46Session *s, char **out_user_pubkey_hex) {
    if (!s || !out_user_pubkey_hex) return -1;
    /* If a client pubkey was provided (nostrconnect://), prefer it. */
    if (s->client_pubkey_hex) {
        size_t n = strlen(s->client_pubkey_hex);
        char *dup = (char*)malloc(n+1); if (!dup) return -1; memcpy(dup, s->client_pubkey_hex, n+1);
        *out_user_pubkey_hex = dup; return 0;
    }
    /* For bunker:// URIs, the remote_pubkey_hex IS the user's pubkey (the signer's key).
     * The secret= parameter in bunker URIs is an auth token, NOT a private key.
     * So we should return remote_pubkey_hex BEFORE trying to derive from secret. */
    if (s->remote_pubkey_hex) {
        size_t n = strlen(s->remote_pubkey_hex);
        char *dup = (char*)malloc(n+1); if (!dup) return -1; memcpy(dup, s->remote_pubkey_hex, n+1);
        *out_user_pubkey_hex = dup; return 0;
    }
    /* If we have our secret (and no remote pubkey), derive the x-only user pubkey.
     * This only applies when the session was initialized with set_secret() directly. */
    if (s->secret) {
        char *pk = nostr_key_get_public(s->secret);
        if (!pk) return -1;
        *out_user_pubkey_hex = pk; /* already allocated */
        return 0;
    }
    return -1;
}

/* nostrc-kk9f: Event callback for persistent client pool.
 * Routes incoming NIP-46 responses to pending RPC requests.
 * Decrypts the event, parses the response, matches by ID, and dispatches via channel. */
/* nostrc-z1fb Phase 1: try to deliver an inbound plaintext to the
 * unsolicited-connect waiter. Returns 1 iff consumed (waiter matched or
 * definitively rejected the event as ours), 0 otherwise. */
static int nip46_try_deliver_unsolicited_connect(NostrNip46Session *s,
                                                 const char *sender_pubkey_hex,
                                                 const char *plaintext_json);

static void nip46_process_client_event(NostrIncomingEvent *incoming) {
    if (!incoming || !incoming->event || !incoming->relay) return;

    NostrEvent *ev = incoming->event;
    if (nostr_event_get_kind(ev) != NOSTR_EVENT_KIND_NIP46) return;

    const char *content = nostr_event_get_content(ev);
    const char *sender_pubkey = nostr_event_get_pubkey(ev);
    if (!content || !sender_pubkey) return;

    fprintf(stderr, "[nip46] persistent_cb: received response from %s\n", sender_pubkey);

    /* Find the session for this relay's pool.
     * We need to iterate through pools to find one that contains this relay. */
    NostrNip46Session *session = NULL;
    pthread_mutex_lock(&s_session_registry_mutex);
    for (SessionRegistryEntry *e = s_session_registry; e; e = e->next) {
        if (e->pool) {
            /* Check if this relay belongs to the pool */
            for (size_t i = 0; i < e->pool->relay_count; i++) {
                if (e->pool->relays[i] == incoming->relay) {
                    session = nostr_nip46_session_ref(e->session);
                    break;
                }
            }
            if (session) break;
        }
    }
    pthread_mutex_unlock(&s_session_registry_mutex);

    if (!session) {
        fprintf(stderr, "[nip46] persistent_cb: no session found for relay\n");
        return;
    }

    if (!session->secret) {
        fprintf(stderr, "[nip46] persistent_cb: session has no secret for decryption\n");
        goto done;
    }

    /* nostrc-nip46-fix: Validate sender is the expected signer.
     * Without this check, a response from any signer on the relay could be accepted,
     * leading to "wrong" error responses if multiple signers are on the same relay. */
    if (session->remote_pubkey_hex) {
        if (strcmp(sender_pubkey, session->remote_pubkey_hex) != 0) {
            fprintf(stderr, "[nip46] persistent_cb: ignoring response from unexpected signer %s (expected %s)\n",
                    sender_pubkey, session->remote_pubkey_hex);
            goto done;
        }
    }

    /* C4 (nostrc-ot2c.5): admit only responses whose OUTER envelope names
     * us as recipient. A NIP-46 response MUST carry a ["p", <client_pk>]
     * tag with our derived client pubkey; without this check any event
     * with the right kind + author would be handed to decrypt using our
     * private key, which is a needless attacker oracle even when the
     * ciphertext will fail to open. */
    if (session->derived_client_pubkey) {
        NostrTags *tags = (NostrTags *)nostr_event_get_tags(ev);
        int p_tag_matches = 0;
        if (tags) {
            size_t ntags = nostr_tags_size(tags);
            for (size_t i = 0; i < ntags; i++) {
                NostrTag *t = nostr_tags_get(tags, i);
                if (!t || nostr_tag_size(t) < 2) continue;
                const char *k = nostr_tag_get_key(t);
                const char *v = nostr_tag_get_value(t);
                if (k && v && !strcmp(k, "p") &&
                    !strcmp(v, session->derived_client_pubkey)) {
                    p_tag_matches = 1;
                    break;
                }
            }
        }
        if (!p_tag_matches) {
            fprintf(stderr, "[nip46] persistent_cb: dropping response with no p-tag for our client pk %s\n",
                    session->derived_client_pubkey);
            goto done;
        }
    }

    /* C4: verify the outer event signature BEFORE handing the content to
     * the crypto oracle. libnostr's relay ingest may already validate on
     * receive; the extra check here is defence-in-depth and makes the
     * admission policy independent of transport-layer configuration. */
    if (!nostr_event_check_signature(ev)) {
        fprintf(stderr, "[nip46] persistent_cb: dropping response with bad signature from %s\n",
                sender_pubkey);
        goto done;
    }

    /* Decrypt only with the session-negotiated transport. Never infer a
     * different mode from attacker-controlled ciphertext shape. */
    char *response_json = NULL;
    if (nostr_nip46_transport_decrypt(
            session, sender_pubkey, content, &response_json) != 0 ||
        !response_json) {
        fprintf(stderr, "[nip46] persistent_cb: decrypt failed (mode=%s)\n",
                nostr_nip46_transport_mode_name(session->transport_mode));
        goto done;
    }

    if (!nostr_json_is_valid(response_json)) {
        fprintf(stderr, "[nip46] persistent_cb: invalid JSON\n");
        free(response_json);
        goto done;
    }

    /* Extract response ID */
    char *resp_id = NULL;
    if (nostr_json_get_string(response_json, "id", &resp_id) != 0 || !resp_id) {
        fprintf(stderr, "[nip46] persistent_cb: no id field in response\n");
        free(response_json);
        goto done;
    }

    if (!pending_request_deliver(session, resp_id, response_json)) {
        /* nostrc-z1fb Phase 1: no pending request owns this id — check for
         * an unsolicited-connect waiter. The signer-side `connect` request
         * carries an id the client never issued, so it lands here. */
        if (!nip46_try_deliver_unsolicited_connect(session, sender_pubkey,
                                                   response_json)) {
            free(response_json);
        } else {
            free(response_json);
        }
    }
    free(resp_id);
done:
    nostr_nip46_session_unref(session);
}

/* SimplePool transfers the event to middleware. A pending request retains
 * copied/decrypted JSON, never this envelope. */
static void nip46_persistent_client_cb(NostrIncomingEvent *incoming) {
    nip46_process_client_event(incoming);
    if (incoming) { nostr_event_free(incoming->event); incoming->event = NULL; }
}

static int64_t nip46_now_ms(void);

/* nostrc-4cp/F25 + C3 (nostrc-ot2c.4): relay lifecycle callback.
 *
 * Every CONNECTED transition signals the connect channel so a start-up
 * waiter can count "N relays up" without a polling loop. DISCONNECTED /
 * BACKOFF transitions are logged so a reconnect story is observable in
 * the trace instead of quietly disappearing between OK/CLOSED frames. */
static void nip46_relay_state_cb(NostrRelay *relay,
                                 NostrRelayConnectionState old_state,
                                 NostrRelayConnectionState new_state,
                                 void *user_data) {
    (void)old_state;
    GoChannel *chan = (GoChannel *)user_data;
    const char *url = relay ? nostr_relay_get_url_const(relay) : "(unknown)";
    if (new_state == NOSTR_RELAY_STATE_CONNECTED) {
        if (chan) go_channel_try_send(chan, (void *)(intptr_t)1);
        fprintf(stderr, "[nip46] relay_state: %s CONNECTED\n", url);
    } else if (new_state == NOSTR_RELAY_STATE_DISCONNECTED) {
        fprintf(stderr, "[nip46] relay_state: %s DISCONNECTED\n", url);
    } else if (new_state == NOSTR_RELAY_STATE_BACKOFF) {
        fprintf(stderr, "[nip46] relay_state: %s BACKOFF (reconnecting)\n", url);
    }
}

/* Destroy notify for the connect channel: every relay's state callback holds
 * its own reference, because removing the callback does not wait for a
 * nip46_relay_state_cb() already running on a libnostr worker, which still
 * sends on the channel (nostrc-tw7f, as nostrc-flp7). */
static void nip46_connect_chan_unref(void *chan) {
    go_channel_unref((GoChannel *)chan);
}

/* nostrc-32yf: Query session state (internal) */
static Nip46SessionState nip46_get_state(const NostrNip46Session *s) {
    if (!s) return NIP46_STATE_DISCONNECTED;
    return s->state;
}

/* nostrc-32yf: Query session state (public API, maps internal enum) */
NostrNip46State nostr_nip46_client_get_state_public(const NostrNip46Session *s) {
    return (NostrNip46State)nip46_get_state(s);
}

static void diagnostic_text(char *out, size_t cap, const char *text, size_t length) {
    size_t i = 0;
    for (; text && i < length && i < cap - 1 && text[i]; ++i) {
        unsigned char c = (unsigned char)text[i];
        out[i] = c >= 32 && c < 127 ? (char)c : '?';
    }
    out[i] = 0;
}

static void diagnostic_relays(NostrNip46IdentityDiagnostic *d, NostrSimplePool *pool) {
    if (!d || !pool) return;
    d->relay_count = pool->relay_count;
    if (d->relay_count > NOSTR_NIP46_DIAGNOSTIC_RELAYS) {
        d->relay_count = NOSTR_NIP46_DIAGNOSTIC_RELAYS;
        d->relays_truncated = 1;
    }
    for (size_t i = 0; i < d->relay_count; i++) {
        const char *url = nostr_relay_get_url_const(pool->relays[i]);
        const char *scheme = url ? strstr(url, "://") : NULL;
        if (!scheme) continue;
        const char *authority = scheme + 3;
        size_t n = strcspn(authority, "/?#");
        if (memchr(authority, '@', n)) continue;
        diagnostic_text(d->relays[i].origin, sizeof(d->relays[i].origin),
                        url, (size_t)(authority - url) + n);
    }
}

static void diagnostic_relay_failure(NostrNip46IdentityDiagnostic *d, size_t i,
                                     NostrRelay *relay) {
    if (!d || i >= d->relay_count) return;
    NostrNip46RelayDiagnostic *r = &d->relays[i];
    char reason[192];
    if (r->outcome == NOSTR_NIP46_RELAY_NO_OK) {
        char *challenge = nostr_relay_get_auth_challenge(relay, NULL);
        if (challenge) {
            snprintf(r->reason, sizeof(r->reason), "relay requested NIP-42 AUTH; no OK observed");
            free(challenge);
        }
        return;
    }
    if (r->outcome != NOSTR_NIP46_RELAY_NOT_REACHED) return;
    if (nostr_relay_copy_handshake_error(relay, reason, sizeof(reason)))
        diagnostic_text(r->reason, sizeof(r->reason), reason, strlen(reason));
    else if (!r->reason[0])
        snprintf(r->reason, sizeof(r->reason), "WebSocket not established before publish");
}

static void nip46_response_boundary(NostrNip46Session *s, NostrRelay *relay,
                                    const char *state, const char *reason,
                                    const NostrPoolCallbackInfo *info) {
    pthread_mutex_lock(&s->pending_mutex);
    size_t i = 0;
    while (i < s->response_relay_count && s->client_pool->relays[i] != relay) i++;
    if (i == s->response_relay_count ||
        info->frame.connection_generation != nostr_relay_get_connection_generation(relay))
        goto done;
    /* Rate limits, transient errors and AUTH-gated REQs still have a pool
     * recovery path on this connection; they are not terminal here. */
    bool terminal = !strcmp(state, "CLOSED") &&
        info->recovery == NOSTR_POOL_RECOVERY_RECONNECT;
    Nip46ResponseRelay *entry = &s->response_relays[i];
    entry->observed = true;
    entry->generation = info->frame.connection_generation;
    entry->closed_reason[0] = '\0';
    if (!terminal) goto done;
    if (!reason || !*reason) reason = "response subscription CLOSED";
    diagnostic_text(entry->closed_reason, sizeof(entry->closed_reason), reason, strlen(reason));
    size_t closed_relay;
    if (all_response_relays_closed(s, &closed_relay))
        for (PendingRequest *pr = s->pending_requests; pr; pr = pr->next)
            pending_request_close_response(s, pr, i);
done:
    pthread_mutex_unlock(&s->pending_mutex);
}

static void nip46_response_subscription_cb(NostrRelay *relay, const char *state,
                                           const char *reason, void *data) {
    NostrNip46Session *s = data;
    NostrPoolCallbackInfo info;
    if (nostr_simple_pool_get_callback_info(s->client_pool, &info))
        nip46_response_boundary(s, relay, state, reason, &info);
}

/* Start the persistent relay connection for efficient RPC calls. */
static int client_start(NostrNip46Session *s, NostrNip46IdentityDiagnostic *diagnostic) {
    if (!s) return -1;

    if (s->client_pool_started) {
        fprintf(stderr, "[nip46] client_start: already running\n");
        return 0;
    }

    s->state = NIP46_STATE_CONNECTING;

    if (!s->secret) {
        fprintf(stderr, "[nip46] client_start: ERROR: no secret set\n");
        return -1;
    }
    if (!s->relays || s->n_relays == 0) {
        fprintf(stderr, "[nip46] client_start: ERROR: no relays configured\n");
        return -1;
    }

    /* Derive client pubkey from secret */
    if (!s->derived_client_pubkey) {
        s->derived_client_pubkey = nostr_key_get_public(s->secret);
        if (!s->derived_client_pubkey) {
            fprintf(stderr, "[nip46] client_start: ERROR: failed to derive pubkey\n");
            return -1;
        }
    }

    /* Create persistent pool */
    s->client_pool = nostr_simple_pool_new();
    if (!s->client_pool) {
        fprintf(stderr, "[nip46] client_start: ERROR: failed to create pool\n");
        return -1;
    }

    nostr_simple_pool_set_event_middleware(s->client_pool, nip46_persistent_client_cb);

    GoChannel *connect_chan = go_channel_create(1);
    if (!connect_chan) {
        fprintf(stderr, "[nip46] client_start: ERROR: failed to create connect channel\n");
        nostr_simple_pool_free(s->client_pool);
        s->client_pool = NULL;
        return -1;
    }

    /* Connect to all relays and register event-driven state callbacks before
     * starting the pool so the first CONNECTED transition cannot be missed. */
    for (size_t i = 0; i < s->n_relays; i++) {
        nostr_simple_pool_ensure_relay(s->client_pool, s->relays[i]);
    }
    for (size_t i = 0; i < s->client_pool->relay_count; i++) {
        NostrRelay *relay = s->client_pool->relays[i];
        if (!relay) continue;
        nostr_relay_set_state_callback_full(relay, nip46_relay_state_cb,
                                            go_channel_ref(connect_chan),
                                            nip46_connect_chan_unref);
        if (nostr_relay_is_connected(relay)) {
            go_channel_try_send(connect_chan, (void *)(intptr_t)1);
        }
    }

    /* C3: register the session in the pool->session registry BEFORE the
     * pool is started. Persistent event middleware might dispatch as soon
     * as any relay handshake completes; this ordering keeps ownership
     * discoverable and prevents dropping the very first response. */
    session_registry_add(s->client_pool, s);

    nostr_simple_pool_start(s->client_pool);

    /* Wait for connection signal via channel select with 5s timeout */
    GoSelectCase connect_cases[1];
    connect_cases[0].op = GO_SELECT_RECEIVE;
    connect_cases[0].chan = connect_chan;
    void *connect_recv = NULL;
    connect_cases[0].recv_buf = &connect_recv;

    GoSelectResult conn_sel = go_select_timeout(connect_cases, 1, 5000);

    int connected = (conn_sel.selected_case == 0 && conn_sel.ok);

    /* nostrc-koso + C3: With multiple relays we still need every relay to
     * come up (or the 3 s grace bound to expire) before the RPC publish
     * would start missing them. Every CONNECTED transition wakes us via
     * nip46_relay_state_cb, so this wait is purely event-driven — the
     * only "time" here is the outer 3 s cap on a permanently-broken
     * relay, NOT a polling interval. */
    if (connected && s->client_pool->relay_count > 1) {
        int64_t start_ms = nip46_now_ms();
        while (nip46_now_ms() - start_ms < 3000) {
            size_t up = 0;
            for (size_t i = 0; i < s->client_pool->relay_count; i++) {
                NostrRelay *r = s->client_pool->relays[i];
                if (r && nostr_relay_is_connected(r)) up++;
            }
            if (up >= s->client_pool->relay_count) break;
            int64_t remain = 3000 - (nip46_now_ms() - start_ms);
            if (remain <= 0) break;
            connect_recv = NULL;
            GoSelectResult r = go_select_timeout(connect_cases, 1, (uint32_t)remain);
            /* Loop reacts to the next CONNECTED signal or exits on cap. */
            if (r.selected_case < 0) break;
        }
    }

    for (size_t i = 0; i < s->client_pool->relay_count; i++) {
        if (s->client_pool->relays[i]) {
            nostr_relay_set_state_callback(s->client_pool->relays[i], NULL, NULL);
        }
    }
    go_channel_close(connect_chan);
    go_channel_unref(connect_chan); /* a relay may still hold its reference */

    if (!connected) {
        diagnostic_relays(diagnostic, s->client_pool);
        if (diagnostic) {
            for (size_t i = 0; i < diagnostic->relay_count; i++)
                diagnostic_relay_failure(diagnostic, i, s->client_pool->relays[i]);
        }
        fprintf(stderr, "[nip46] client_start: ERROR: relay connection timeout\n");
        s->state = NIP46_STATE_DISCONNECTED;
        session_registry_remove(s->client_pool);
        nostr_simple_pool_stop(s->client_pool);
        nostr_simple_pool_free(s->client_pool);
        s->client_pool = NULL;
        return -1;
    }

    s->response_relay_count = s->client_pool->relay_count;
    s->response_relays = calloc(s->response_relay_count, sizeof(*s->response_relays));
    if (!s->response_relays) {
        nostr_nip46_client_stop(s);
        return -1;
    }
    nostr_simple_pool_set_subscription_callback(s->client_pool, nip46_response_subscription_cb, s);

    /* Set up subscription for responses */
    NostrFilters *filters = nostr_filters_new();
    NostrFilter *f = nostr_filter_new();
    int kinds[] = { NOSTR_EVENT_KIND_NIP46 };
    nostr_filter_set_kinds(f, kinds, 1);

    NostrTags *filter_tags = nostr_tags_new(1,
        nostr_tag_new("p", s->derived_client_pubkey, NULL));
    nostr_filter_set_tags(f, filter_tags);
    nostr_filter_set_since_i64(f, (int64_t)time(NULL) - 60);

    NostrFilter f_copy = *f;
    free(f);
    nostr_filters_add(filters, &f_copy);

    nostr_simple_pool_subscribe(s->client_pool, (const char **)s->relays,
                                s->n_relays, *filters, true);
    nostr_filters_free(filters);

    /* C3: session already registered before pool start; no re-registration. */
    s->client_pool_started = 1;
    s->state = NIP46_STATE_CONNECTED;
    fprintf(stderr, "[nip46] client_start: persistent pool started with %zu relay(s)\n",
            s->n_relays);
    return 0;
}

int nostr_nip46_client_start(NostrNip46Session *s) {
    return client_start(s, NULL);
}


/* nostrc-j2yu: Stop the persistent relay connection */
void nostr_nip46_client_stop(NostrNip46Session *s) {
    if (!s) return;

    s->state = NIP46_STATE_STOPPING;

    if (s->client_pool) {
        /* nostrc-kk9f: Unregister from session registry before cleanup */
        session_registry_remove(s->client_pool);

        nostr_simple_pool_stop(s->client_pool);
        nostr_simple_pool_free(s->client_pool);
        s->client_pool = NULL;
    }
    free(s->response_relays);
    s->response_relays = NULL;
    s->response_relay_count = 0;
    s->client_pool_started = 0;
    s->state = NIP46_STATE_DISCONNECTED;
    fprintf(stderr, "[nip46] client_stop: persistent pool stopped\n");
}

/* nostrc-j2yu: Check if persistent pool is running */
int nostr_nip46_client_is_running(NostrNip46Session *s) {
    if (!s) return 0;
    return s->client_pool_started;
}

/* nostrc-5wj9: Configurable request timeout */
void nostr_nip46_client_set_timeout(NostrNip46Session *s, uint32_t timeout_ms) {
    if (!s) return;
    s->timeout_ms = timeout_ms;
}

uint32_t nostr_nip46_client_get_timeout(const NostrNip46Session *s) {
    if (!s || s->timeout_ms == 0) return NOSTR_NIP46_DEFAULT_TIMEOUT_MS;
    return s->timeout_ms;
}

/* nostrc-5wj9: Helper to get effective timeout for current session */
static uint32_t nip46_effective_timeout(const NostrNip46Session *s) {
    if (s && s->timeout_ms > 0) return s->timeout_ms;
    return NOSTR_NIP46_DEFAULT_TIMEOUT_MS;
}

/* Forward declaration for RPC helper used by sign_event and other calls.
 * The _opts variant carries C2 (nostrc-ot2c.3) per-request deadline and
 * cancellation-handle options; the legacy signature stays as a wrapper.
 * nostrc-8hc9: _opts_ex threads an optional out_err pointer so callers
 * that need to distinguish transport / timeout / signer-denied / decode
 * failures can. The other two names are thin wrappers that pass NULL. */
static char *nip46_rpc_call(NostrNip46Session *s, const char *method,
                            const char **params, size_t n_params,
                            char **out_response_pubkey);
static char *nip46_rpc_call_opts(NostrNip46Session *s, const char *method,
                                 const char **params, size_t n_params,
                                 const NostrNip46RequestOptions *opts,
                                 char **out_response_pubkey);
static char *nip46_rpc_call_opts_ex(NostrNip46Session *s, const char *method,
                                    const char **params, size_t n_params,
                                    const NostrNip46RequestOptions *opts,
                                    char **out_response_pubkey,
                                    NostrNip46RpcError *out_err, NostrNip46IdentityDiagnostic *diagnostic,
                                    char (*closed_reason)[NIP46_CLOSED_REASON_SIZE]);

int nostr_nip46_client_sign_event_opts(NostrNip46Session *s,
                                       const char *event_json,
                                       const NostrNip46RequestOptions *opts,
                                       char **out_signed_event_json) {
    if (!s || !event_json || !out_signed_event_json) return -1;
    *out_signed_event_json = NULL;
    const char *params[1] = { event_json };
    char *result = nip46_rpc_call_opts(s, "sign_event", params, 1, opts, NULL);
    if (!result) return -1;
    *out_signed_event_json = result;
    return 0;
}

int nostr_nip46_client_sign_event(NostrNip46Session *s, const char *event_json, char **out_signed_event_json) {
    return nostr_nip46_client_sign_event_opts(s, event_json, NULL, out_signed_event_json);
}

int nostr_nip46_client_ping(NostrNip46Session *s) {
    (void)s; return 0;
}

/* nostrc-3l6f: Simplified RPC helper using persistent subscription.
 *
 * This function uses the persistent pool and event dispatch mechanism:
 * 1. Ensure client_start() was called to establish persistent connection
 * 2. Create a PendingRequest with a response channel
 * 3. Register the request with the session's pending list
 * 4. Build and publish the request event via the pool
 * 5. Wait for response on the channel with timeout
 * 6. Return the result or NULL on timeout
 *
 * The persistent subscription callback (nip46_persistent_client_cb) handles
 * incoming responses and dispatches them to the correct pending request.
 *
 * Returns the "result" field from the response on success, or NULL on error.
 * If out_response_pubkey is non-NULL, it receives the pubkey of the responding event.
 * Caller must free the returned strings. */
/* nostrc-prkl: Rate-limit gate helpers.
 *
 * Two mechanisms combined:
 *  - in-flight cap: at most N RPC round-trips concurrently (excess callers
 *    block on the condvar until a slot frees up);
 *  - pacing: successive request publishes are spaced by a minimum interval.
 *    Each acquirer reserves the next send slot under the mutex, so a burst
 *    of callers is serialized into an evenly-paced trickle. */
static int64_t nip46_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Sleep until an absolute monotonic deadline, retrying on EINTR / early wake. */
static void nip46_sleep_until_ms(int64_t deadline_ms) {
    for (;;) {
        int64_t now = nip46_now_ms();
        if (now >= deadline_ms) return;
        int64_t remain = deadline_ms - now;
        struct timespec ts;
        ts.tv_sec = (time_t)(remain / 1000);
        ts.tv_nsec = (long)(remain % 1000) * 1000000L;
        nanosleep(&ts, NULL); /* EINTR or early return: loop re-checks clock */
    }
}

/* nostrc-13gf: Interactive methods get priority over bulk crypto traffic. */
static int nip46_method_is_interactive(const char *method) {
    return method && (strcmp(method, "sign_event") == 0 ||
                      strcmp(method, "connect") == 0 ||
                      strcmp(method, "get_public_key") == 0 ||
                      strcmp(method, "ping") == 0);
}

/* Returns 0 when a slot was acquired, -1 when the session is closing.
 * nostrc-13gf: bulk (non-interactive) callers may only occupy max-1 slots,
 * so an interactive sign_event/connect never queues behind a decrypt storm. */
static int nip46_rpc_gate_acquire(NostrNip46Session *s, const char *method) {
    int interactive = nip46_method_is_interactive(method);
    pthread_mutex_lock(&s->rpc_gate_mutex);
    int max_inflight = s->rpc_max_inflight > 0 ? s->rpc_max_inflight
                                               : NIP46_DEFAULT_MAX_INFLIGHT;
    int my_limit = interactive ? max_inflight
                               : (max_inflight > 1 ? max_inflight - 1 : max_inflight);
    while (!s->rpc_gate_closing && s->rpc_inflight >= my_limit) {
        s->rpc_gate_waiters++;
        pthread_cond_wait(&s->rpc_gate_cond, &s->rpc_gate_mutex);
        s->rpc_gate_waiters--;
    }
    if (s->rpc_gate_closing) {
        /* Wake the teardown drain (it waits on the same condvar). */
        pthread_cond_broadcast(&s->rpc_gate_cond);
        pthread_mutex_unlock(&s->rpc_gate_mutex);
        fprintf(stderr, "[nip46] %s: session closing - RPC rejected\n", method);
        return -1;
    }
    s->rpc_inflight++;

    uint32_t interval = s->rpc_min_interval_ms > 0 ? s->rpc_min_interval_ms
                                                   : NIP46_DEFAULT_MIN_INTERVAL_MS;
    int64_t now = nip46_now_ms();
    int64_t slot = s->rpc_next_send_ms > now ? s->rpc_next_send_ms : now;
    s->rpc_next_send_ms = slot + (int64_t)interval;
    pthread_mutex_unlock(&s->rpc_gate_mutex);

    if (slot > now) {
        fprintf(stderr, "[nip46] %s: rate limit - pacing %lld ms before publish\n",
                method, (long long)(slot - now));
        nip46_sleep_until_ms(slot);
    }
    return 0;
}

static void nip46_rpc_gate_release(NostrNip46Session *s) {
    pthread_mutex_lock(&s->rpc_gate_mutex);
    if (s->rpc_inflight > 0) s->rpc_inflight--;
    /* Broadcast: wakes both queued callers and a draining teardown. */
    pthread_cond_broadcast(&s->rpc_gate_cond);
    pthread_mutex_unlock(&s->rpc_gate_mutex);
}

/* nostrc-prkl: Public tuning knob for the client RPC rate limit.
 * max_inflight <= 0 or min_interval_ms == 0 keep the built-in defaults. */
void nostr_nip46_client_set_rate_limit(NostrNip46Session *s,
                                       int max_inflight,
                                       uint32_t min_interval_ms) {
    if (!s) return;
    /* nostrc-13gf: clamp the interval - pacing sleeps hold a gate slot and
     * are not interruptible, so an absurd interval must not be able to
     * stall teardown for minutes. */
    if (min_interval_ms > NIP46_RPC_MAX_INTERVAL_MS)
        min_interval_ms = NIP46_RPC_MAX_INTERVAL_MS;
    pthread_mutex_lock(&s->rpc_gate_mutex);
    s->rpc_max_inflight = max_inflight > 0 ? max_inflight : 0;
    s->rpc_min_interval_ms = min_interval_ms;
    pthread_cond_broadcast(&s->rpc_gate_cond);
    pthread_mutex_unlock(&s->rpc_gate_mutex);
}

static char *nip46_rpc_call_impl(NostrNip46Session *s, const char *method,
                                 const char **params, size_t n_params,
                                 const NostrNip46RequestOptions *opts,
                                 char **out_response_pubkey,
                                 NostrNip46RpcError *out_err, NostrNip46IdentityDiagnostic *diagnostic,
                                    char (*closed_reason)[NIP46_CLOSED_REASON_SIZE]);

/* nostrc-8hc9: classify a NIP-46 response's `error` string.
 *
 * The signer returns a free-form message; there is no wire-level error
 * code. We inspect the string case-insensitively for well-known bunker
 * denial/protocol vocabulary and default UNKNOWN → DENIED, because a
 * signer that answered ≠ ok is more likely to keep refusing than to
 * suddenly recover. Callers that latch on DENIED should still time out
 * the latch so a fixed permission grant recovers on its own. */
static NostrNip46RpcError nip46_classify_error_string(const char *err) {
    /* The keyword table lives in nip46_msg.c so other clients share it. */
    return nostr_nip46_error_classify(err) == NOSTR_NIP46_ERROR_CLASS_PROTOCOL
               ? NOSTR_NIP46_RPC_ERR_PROTOCOL : NOSTR_NIP46_RPC_ERR_DENIED;
}

/* nostrc-qpow: Publish an RPC event and wait briefly for the relay's OK so
 * delivery failures are visible instead of silent. Some general-purpose
 * relays reject kind-24133 with policy demands (e.g. "pow: 28 bits needed")
 * — without OK feedback the request just vanished and the caller burned the
 * full response timeout.
 *
 * A matching response can still complete the call when a relay stays
 * silent. Missing OK never counts as confirmed delivery. Only an explicit
 * rate-limited NACK schedules publication retry. */
enum { RPC_IO_FAILED = -3, RPC_RATE_LIMIT = -2, RPC_REJECTED = -1,
       RPC_NO_OK = 0, RPC_ACCEPTED = 1 };

static int nip46_publish_rpc_event(NostrRelay *relay, NostrEvent *ev,
                                   const char *method, const char *req_id,
                                   char **out_reason, NostrNip46IdentityDiagnostic *d, size_t index) {
    Error *perr = NULL;
    bool accepted = nostr_relay_publish_and_wait(relay, ev, 2000, &perr);
    const char *url = nostr_relay_get_url_const(relay);
    NostrNip46RelayDiagnostic *entry = d && index < d->relay_count ? &d->relays[index] : NULL;
    if (accepted) {
        if (entry) {
            entry->outcome = NOSTR_NIP46_RELAY_ACCEPTED;
            entry->reason[0] = 0;
        }
        fprintf(stderr, "[nip46] %s: req=%s accepted by %s\n", method, req_id, url);
        if (perr) free_error(perr);
        return 1;
    }
    const char *msg = (perr && perr->message) ? perr->message : "";
    int rc;
    const char *rejection = "relay rejected event ";
    bool relay_result = strncmp(msg, rejection, strlen(rejection)) == 0;
    bool rejected = relay_result && perr && perr->code != ERR_WEBSOCKET_CLOSED;
    const char *reason = relay_result ? strstr(msg, ": ") : NULL;
    reason = reason ? reason + 2 : msg;
    if (rejected && strncmp(reason, "rate-limited:", 13) == 0) {
        /* nostrc-rl46: transient — NIP-01 machine-readable prefix asking us
         * to slow down and retry, NOT a permanent rejection. */
        fprintf(stderr, "[nip46] %s: req=%s rate-limited by %s (will back off and retry): %s\n",
                method, req_id, url, msg);
        if (out_reason) {
            free(*out_reason);
            *out_reason = strdup(msg);
        }
        rc = -2;
    } else if (rejected) {
        fprintf(stderr, "[nip46] %s: req=%s REJECTED by %s: %s\n", method, req_id, url, msg);
        if (out_reason) {
            free(*out_reason);
            *out_reason = strdup(msg);
        }
        rc = -1;
    } else if (!strcmp(msg, "timed out waiting for relay OK") ||
               !strcmp(msg, "EVENT write timed out")) {
        fprintf(stderr, "[nip46] %s: req=%s no OK from %s within 2s (continuing): %s\n",
                method, req_id, url, *msg ? msg : "(timeout)");
        rc = RPC_NO_OK;
    } else {
        fprintf(stderr, "[nip46] %s: req=%s transport failure on %s: %s\n",
                method, req_id, url, msg);
        rc = RPC_IO_FAILED;
    }
    if (entry) {
        entry->outcome = rc == RPC_NO_OK ? NOSTR_NIP46_RELAY_NO_OK :
            rc == RPC_IO_FAILED ? NOSTR_NIP46_RELAY_NOT_REACHED : NOSTR_NIP46_RELAY_REJECTED;
        diagnostic_text(entry->reason, sizeof(entry->reason), reason, strlen(reason));
    }
    if (perr) free_error(perr);
    return rc;
}

/* nostrc-rl46: A relay answered 'rate-limited:' — honor it globally by
 * pushing the session's next-send slot out, so the rest of a bulk RPC storm
 * (e.g. a DM nip44_decrypt backlog) actually slows down instead of feeding
 * the limiter one rejected event per pacing slot. */
static void nip46_rpc_note_rate_limited(NostrNip46Session *s) {
    if (!s) return;
    pthread_mutex_lock(&s->rpc_gate_mutex);
    int64_t floor_ms = nip46_now_ms() + 2000;
    if (s->rpc_next_send_ms < floor_ms) s->rpc_next_send_ms = floor_ms;
    pthread_mutex_unlock(&s->rpc_gate_mutex);
}

/* nostrc-prkl: Throttled entry point - every client RPC (sign_event,
 * nip44_encrypt/decrypt, connect, get_public_key, sync and async variants)
 * funnels through here, so the gate bounds total signer-relay traffic.
 * C2 (nostrc-ot2c.3): the _opts variant plumbs a per-request absolute
 * deadline and cancellation handle all the way down to the response wait
 * loop. The legacy signature keeps behaviour unchanged for existing callers. */
static char *nip46_rpc_call(NostrNip46Session *s, const char *method,
                            const char **params, size_t n_params,
                            char **out_response_pubkey) {
    return nip46_rpc_call_opts(s, method, params, n_params, NULL, out_response_pubkey);
}

static char *nip46_rpc_call_impl(NostrNip46Session *s, const char *method,
                                 const char **params, size_t n_params,
                                 const NostrNip46RequestOptions *opts,
                                 char **out_response_pubkey,
                                 NostrNip46RpcError *out_err, NostrNip46IdentityDiagnostic *diagnostic,
                                    char (*closed_reason)[NIP46_CLOSED_REASON_SIZE]);

static char *nip46_rpc_call_opts(NostrNip46Session *s, const char *method,
                                 const char **params, size_t n_params,
                                 const NostrNip46RequestOptions *opts,
                                 char **out_response_pubkey) {
    return nip46_rpc_call_opts_ex(s, method, params, n_params, opts,
                                  out_response_pubkey, NULL, NULL, NULL);
}

static char *nip46_rpc_call_opts_ex(NostrNip46Session *s, const char *method,
                                    const char **params, size_t n_params,
                                    const NostrNip46RequestOptions *opts,
                                    char **out_response_pubkey,
                                    NostrNip46RpcError *out_err, NostrNip46IdentityDiagnostic *diagnostic,
                                    char (*closed_reason)[NIP46_CLOSED_REASON_SIZE]) {
    if (out_response_pubkey) *out_response_pubkey = NULL;
    if (out_err) *out_err = NOSTR_NIP46_RPC_OK;
    if (!s || !method) {
        /* Bad-argument shape → PROTOCOL. There's no wire involvement
         * so TRANSPORT/TIMEOUT would be misleading. */
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return NULL;
    }
    /* Fast-path: pre-cancelled handle should never reach the gate. */
    if (opts && opts->cancel_handle &&
        nostr_nip46_cancel_handle_is_cancelled(opts->cancel_handle)) {
        fprintf(stderr, "[nip46] %s: pre-cancelled - skipping RPC\n", method);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_TIMEOUT;
        return NULL;
    }
    if (nip46_rpc_gate_acquire(s, method) != 0) {
        /* Session is closing — no wire attempt was made. Report
         * TRANSPORT so callers treat it like an unreachable signer. */
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_TRANSPORT;
        return NULL;
    }
    /* Re-check cancellation after the gate; a queued caller may have been
     * cancelled while blocked waiting for a slot. */
    if (opts && opts->cancel_handle &&
        nostr_nip46_cancel_handle_is_cancelled(opts->cancel_handle)) {
        nip46_rpc_gate_release(s);
        fprintf(stderr, "[nip46] %s: cancelled at gate - skipping RPC\n", method);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_TIMEOUT;
        return NULL;
    }
    char *result = nip46_rpc_call_impl(s, method, params, n_params, opts,
                                       out_response_pubkey, out_err, diagnostic, closed_reason);
    nip46_rpc_gate_release(s);
    return result;
}

static void nip46_report_response_closed(const PendingRequest *pr, NostrNip46RpcError *out_err,
                                         NostrNip46IdentityDiagnostic *diagnostic,
                                         char (*reason)[NIP46_CLOSED_REASON_SIZE]) {
    if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_TRANSPORT;
    if (reason) memcpy(*reason, pr->closed_reason, sizeof(*reason));
    if (diagnostic) {
        diagnostic->outcome = NOSTR_NIP46_IDENTITY_TRANSPORT;
        if (pr->closed_relay < diagnostic->relay_count)
            memcpy(diagnostic->relays[pr->closed_relay].reason, pr->closed_reason,
                   sizeof(pr->closed_reason));
    }
}

static char *nip46_rpc_call_impl(NostrNip46Session *s, const char *method,
                                 const char **params, size_t n_params,
                                 const NostrNip46RequestOptions *opts,
                                 char **out_response_pubkey,
                                 NostrNip46RpcError *out_err, NostrNip46IdentityDiagnostic *diagnostic,
                                    char (*closed_reason)[NIP46_CLOSED_REASON_SIZE]) {
    if (out_response_pubkey) *out_response_pubkey = NULL;
    if (out_err) *out_err = NOSTR_NIP46_RPC_OK;
    if (!s || !method) {
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return NULL;
    }

    /* nostrc-32yf: Reject calls during shutdown */
    if (s->state == NIP46_STATE_STOPPING) {
        fprintf(stderr, "[nip46] %s: ERROR: session is stopping\n", method);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_TRANSPORT;
        return NULL;
    }

    /* Validate session state */
    const char *peer = s->remote_pubkey_hex;
    if (!peer) {
        fprintf(stderr, "[nip46] %s: ERROR: no remote pubkey in session\n", method);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return NULL;
    }
    if (!s->secret) {
        fprintf(stderr, "[nip46] %s: ERROR: no secret key in session\n", method);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return NULL;
    }
    if (s->n_relays == 0 || !s->relays) {
        fprintf(stderr, "[nip46] %s: ERROR: no relays in session\n", method);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_TRANSPORT;
        return NULL;
    }

    /* nostrc-3l6f: Ensure persistent pool is started (thread-safe).
     * Multiple nip44 decrypt threads can call nip46_rpc_call concurrently.
     * Use pending_mutex to serialize the pool start and prevent double-start.
     * Holding mutex during client_start is safe — other RPC calls need the pool
     * anyway and will wait. No deadlock: pool_mutex is a different lock. */
    if (!s->client_pool_started) {
        pthread_mutex_lock(&s->pending_mutex);
        if (!s->client_pool_started) {
            fprintf(stderr, "[nip46] %s: starting persistent pool\n", method);
            int rc = client_start(s, diagnostic);
            pthread_mutex_unlock(&s->pending_mutex);
            if (rc != 0) {
                fprintf(stderr, "[nip46] %s: ERROR: failed to start persistent pool\n", method);
                if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_TRANSPORT;
                if (diagnostic) diagnostic->outcome = NOSTR_NIP46_IDENTITY_TRANSPORT;
                return NULL;
            }
        } else {
            pthread_mutex_unlock(&s->pending_mutex);
        }
    }

    fprintf(stderr, "[nip46] %s: building request\n", method);

    /* A fresh random ID prevents cross-thread counter races and stale-response
     * collisions across process/session restarts. */
    char req_id[65];
    char *generated_id = nostr_nip46_request_id_generate();
    if (!generated_id) {
        fprintf(stderr, "[nip46] %s: ERROR: failed to generate request id\n", method);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return NULL;
    }
    memcpy(req_id, generated_id, sizeof(req_id));
    free(generated_id);
    fprintf(stderr, "[nip46] %s: request id = %s\n", method, req_id);
    char *req = nostr_nip46_request_build(req_id, method, params, n_params);
    if (!req) {
        fprintf(stderr, "[nip46] %s: ERROR: failed to build request JSON\n", method);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return NULL;
    }

    char *cipher = NULL;
    if (nostr_nip46_transport_encrypt(
            s, peer, req, &cipher) != 0 || !cipher) {
        fprintf(stderr, "[nip46] %s: transport encryption failed (mode=%s)\n",
                method, nostr_nip46_transport_mode_name(s->transport_mode));
        secure_wipe(req, strlen(req));
        free(req);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return NULL;
    }
    secure_wipe(req, strlen(req));
    free(req);

    /* nostrc-3l6f + C2: Create pending request with the request-specific
     * deadline. If opts->deadline_ms is provided it is treated as an
     * absolute CLOCK_MONOTONIC ms; otherwise we fall back to now +
     * session default so the pending struct still stores an absolute
     * deadline usable by the shared delivery path. */
    int64_t deadline_us = 0;
    if (opts && opts->deadline_ms > 0) {
        deadline_us = opts->deadline_ms * 1000;
    } else {
        uint32_t timeout = nip46_effective_timeout(s);
        deadline_us = (nip46_now_ms() + (int64_t)timeout) * 1000;
    }
    PendingRequest *pr = pending_request_new_ex(
        req_id, deadline_us, opts ? opts->cancel_handle : NULL);
    if (!pr) {
        fprintf(stderr, "[nip46] %s: ERROR: failed to create pending request\n", method);
        free(cipher);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return NULL;
    }

    /* Add pending request to session BEFORE publishing to avoid race */
    diagnostic_relays(diagnostic, s->client_pool);
    pending_request_add(s, pr);
    pthread_mutex_lock(&s->pending_mutex);
    bool response_already_closed = pr->closed_reason[0] != 0;
    pthread_mutex_unlock(&s->pending_mutex);
    if (response_already_closed) {
        nip46_report_response_closed(pr, out_err, diagnostic, closed_reason);
        pending_request_cancel(s, req_id);
        return NULL;
    }

    /* Build kind 24133 request event */
    NostrEvent *req_ev = nostr_event_new();
    nostr_event_set_kind(req_ev, NOSTR_EVENT_KIND_NIP46);
    nostr_event_set_content(req_ev, cipher);
    nostr_event_set_created_at(req_ev, (int64_t)time(NULL));

    /* Use derived client pubkey from persistent pool */
    if (!s->derived_client_pubkey) {
        s->derived_client_pubkey = nostr_key_get_public(s->secret);
        if (!s->derived_client_pubkey) {
            fprintf(stderr, "[nip46] %s: ERROR: failed to derive client pubkey\n", method);
            pending_request_cancel(s, req_id);
            free(cipher);
            nostr_event_free(req_ev);
            if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
            return NULL;
        }
    }
    nostr_event_set_pubkey(req_ev, s->derived_client_pubkey);

    NostrTags *tags = nostr_tags_new(1, nostr_tag_new("p", peer, NULL));
    nostr_event_set_tags(req_ev, tags);

    /* Sign the request event */
    unsigned char sk_sign[32];
    if (parse_sk32(s->secret, sk_sign) != 0) {
        fprintf(stderr, "[nip46] %s: ERROR: failed to parse secret for signing\n", method);
        pending_request_cancel(s, req_id);
        free(cipher);
        nostr_event_free(req_ev);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return NULL;
    }

    nostr_secure_buf sb = secure_alloc(32);
    if (!sb.ptr) {
        fprintf(stderr, "[nip46] %s: ERROR: failed to allocate secure buffer\n", method);
        secure_wipe(sk_sign, sizeof(sk_sign));
        pending_request_cancel(s, req_id);
        free(cipher);
        nostr_event_free(req_ev);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return NULL;
    }
    memcpy(sb.ptr, sk_sign, 32);
    secure_wipe(sk_sign, sizeof(sk_sign));

    if (nostr_event_sign_secure(req_ev, &sb) != 0) {
        fprintf(stderr, "[nip46] %s: ERROR: failed to sign request event\n", method);
        secure_free(&sb);
        pending_request_cancel(s, req_id);
        free(cipher);
        nostr_event_free(req_ev);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return NULL;
    }
    secure_free(&sb);
    free(cipher);

    /* nostrc-3l6f: Publish request via persistent pool to all connected relays.
     * nostrc-koso: track per-relay publish state and keep the event alive —
     * relays still connecting get a late publish during the response wait
     * below, so the request reaches signers that listen on a single relay.
     * nostrc-qpow: wait briefly for each relay's OK so explicit rejections
     * (e.g. \"pow: 28 bits needed\" on general-purpose relays) are detected
     * instead of silently losing the request and burning the full timeout. */
    fprintf(stderr, "[nip46] %s: publishing via persistent pool (%zu relay(s))\n",
            method, s->client_pool->relay_count);

    size_t pool_relay_count = s->client_pool->relay_count;
    unsigned char *published_to =
        (unsigned char *)calloc(pool_relay_count ? pool_relay_count : 1, 1);
    /* nostrc-rl46: per-relay backoff state for transient 'rate-limited:' NACKs */
    int64_t *retry_at_ms =
        (int64_t *)calloc(pool_relay_count ? pool_relay_count : 1, sizeof(int64_t));
    unsigned char *rl_attempts =
        (unsigned char *)calloc(pool_relay_count ? pool_relay_count : 1, 1);
    int acknowledged = 0;
    int unconfirmed = 0;
    int nacked = 0;      /* permanently rejected by the relay */
    char *reject_reason = NULL;
    for (size_t i = 0; i < pool_relay_count && nip46_now_ms() < deadline_us / 1000; i++) {
        NostrRelay *relay = s->client_pool->relays[i];
        if (relay && nostr_relay_is_established(relay)) {
            int prc = nip46_publish_rpc_event(relay, req_ev, method, req_id, &reject_reason, diagnostic, i);
            if (prc == -2 && retry_at_ms && rl_attempts) {
                /* transient: leave unattempted, schedule a backoff retry */
                rl_attempts[i] = 1;
                retry_at_ms[i] = nip46_now_ms() + 2000;
                nip46_rpc_note_rate_limited(s);
            } else {
                if (published_to) published_to[i] = 1; /* final — never re-publish */
                if (prc == RPC_ACCEPTED) acknowledged++;
                else if (prc == RPC_NO_OK) unconfirmed++;
                else if (prc != RPC_IO_FAILED) nacked++;
            }
        }
    }

    /* Wait for response on channel with the configured per-session timeout.
     * nostrc-koso: wait in slices; between slices, publish to relays that
     * finished connecting after the initial publish attempt.
     * NOTE: no subscription is created here — responses arrive via the ONE
     * persistent per-relay subscription opened in nostr_nip46_client_start()
     * and are dispatched to this request's channel by request id. */
    fprintf(stderr, "[nip46] %s: req=%s waiting for response via persistent subscription (timeout=%u ms)\n",
            method, req_id, pr->timeout_ms);

    void *recv_buf = NULL;
    GoSelectCase response_cases[1];
    response_cases[0].op = GO_SELECT_RECEIVE;
    response_cases[0].chan = pr->response_chan;
    response_cases[0].recv_buf = &recv_buf;

    GoSelectResult response_sel = { .selected_case = -1, .ok = false };
    /* C2: absolute deadline covers the whole wait phase; deadline_us is
     * either supplied via opts or the session default. */
    int64_t deadline_ms = pr->deadline_us
        ? pr->deadline_us / 1000
        : pr->submit_time_us / 1000 + pr->timeout_ms;
    int cancelled_by_handle = 0;
    while (nip46_now_ms() < deadline_ms) {
        /* C2: interrupt the wait as soon as the caller cancels. */
        if (opts && opts->cancel_handle &&
            nostr_nip46_cancel_handle_is_cancelled(opts->cancel_handle)) {
            cancelled_by_handle = 1;
            break;
        }
        int64_t remaining_ms = deadline_ms - nip46_now_ms();
        if (remaining_ms <= 0) break;
        uint32_t slice = (uint32_t)remaining_ms;
        if (slice > 500) slice = 500;
        response_sel = go_select_timeout(response_cases, 1, slice);
        if (response_sel.selected_case == 0) break;
        /* Late publish: relays that connected after the first attempt, plus
         * nostrc-rl46 backoff retries for relays that answered rate-limited. */
        size_t unattempted = 0;
        int64_t now_ms = nip46_now_ms();
        for (size_t i = 0; i < pool_relay_count && published_to; i++) {
            NostrRelay *relay = s->client_pool->relays[i];
            int due = (!retry_at_ms || retry_at_ms[i] == 0 || now_ms >= retry_at_ms[i]);
            if (!published_to[i] && relay && nostr_relay_is_established(relay) && due && nip46_now_ms() < deadline_ms) {
                fprintf(stderr, "[nip46] %s: %s to %s\n", method,
                        (rl_attempts && rl_attempts[i]) ? "rate-limit retry" : "late publish",
                        nostr_relay_get_url_const(relay));
                int prc = nip46_publish_rpc_event(relay, req_ev, method, req_id, &reject_reason, diagnostic, i);
                if (prc == -2 && retry_at_ms && rl_attempts && rl_attempts[i] < 3) {
                    rl_attempts[i]++;
                    retry_at_ms[i] = nip46_now_ms() + 2000 * (int64_t)rl_attempts[i];
                    nip46_rpc_note_rate_limited(s);
                } else {
                    published_to[i] = 1;
                    if (prc == RPC_ACCEPTED) acknowledged++;
                    else if (prc == RPC_NO_OK) unconfirmed++;
                    else if (prc != RPC_IO_FAILED) {
                        nacked++;
                        if (prc == -2) nip46_rpc_note_rate_limited(s);
                    }
                }
            }
            if (!published_to[i]) unattempted++;
        }
        /* nostrc-qpow: every relay we will ever reach has explicitly rejected
         * the request — waiting out the full timeout is pointless. */
        if (acknowledged == 0 && unconfirmed == 0 && nacked > 0 && unattempted == 0) {
            fprintf(stderr, "[nip46] %s: aborting wait - every relay rejected the request\n",
                    method);
            break;
        }
    }
    free(published_to);
    free(retry_at_ms);
    free(rl_attempts);
    nostr_event_free(req_ev);

    pthread_mutex_lock(&s->pending_mutex);
    response_already_closed = pr->closed_reason[0] != 0;
    pthread_mutex_unlock(&s->pending_mutex);
    if (response_already_closed) {
        nip46_report_response_closed(pr, out_err, diagnostic, closed_reason);
        free(reject_reason);
        pending_request_cancel(s, req_id);
        return NULL;
    }

    if (response_sel.selected_case < 0) {
        if (diagnostic) {
            for (size_t i = 0; i < diagnostic->relay_count; i++)
                diagnostic_relay_failure(diagnostic, i, s->client_pool->relays[i]);
            diagnostic->outcome = cancelled_by_handle ? NOSTR_NIP46_IDENTITY_CANCELLED :
                acknowledged ? NOSTR_NIP46_IDENTITY_UNANSWERED :
                unconfirmed ? NOSTR_NIP46_IDENTITY_NO_OK :
                nacked ? NOSTR_NIP46_IDENTITY_REJECTED : NOSTR_NIP46_IDENTITY_TRANSPORT;
        }
        if (cancelled_by_handle) {
            fprintf(stderr, "[nip46] %s: cancelled by caller handle\n", method);
            if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_TIMEOUT;
        } else if (acknowledged == 0 && unconfirmed == 0 && nacked > 0) {
            fprintf(stderr, "[nip46] %s: ERROR: all relays rejected the request: %s\n",
                    method, reject_reason ? reject_reason : "(unknown reason)");
            if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_TRANSPORT;
        } else if (acknowledged == 0 && unconfirmed == 0) {
            fprintf(stderr, "[nip46] %s: ERROR: no relay ever connected to publish to\n", method);
            if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_TRANSPORT;
        } else {
            fprintf(stderr, "[nip46] %s: timed out waiting for response after %u ms\n",
                    method, pr->timeout_ms);
            if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_TIMEOUT;
        }
        free(reject_reason);
        pending_request_cancel(s, req_id);
        return NULL;
    }
    free(reject_reason);

    char *result = NULL;
    int recv_ok = (response_sel.selected_case == 0 && response_sel.ok) ? 0 : -1;
    if (recv_ok != 0 || !recv_buf) {
        /* Channel closed without response (session shutdown or relay disconnect) */
        fprintf(stderr, "[nip46] %s: channel closed without response\n", method);
        pending_request_cancel(s, req_id);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_TRANSPORT;
        return NULL;
    }

    /* Got response JSON from channel */
    char *response_json = (char *)recv_buf;
    if (!response_json) {
        fprintf(stderr, "[nip46] %s: received NULL response\n", method);
        pending_request_cancel(s, req_id);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return NULL;
    }

    /* Parse response to extract result or error */
    if (!nostr_json_is_valid(response_json)) {
        fprintf(stderr, "[nip46] %s: invalid response JSON\n", method);
        free(response_json);
        /* Clean up channel since we received the response */
        pending_request_cancel(s, req_id);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return NULL;
    }

    /* Check for error. nostrc-8hc9: classify the signer's `error` string
     * so callers can distinguish policy denials from protocol errors. */
    char *err_msg = NULL;
    if (nostr_json_has_key(response_json, "error") &&
        nostr_json_get_type(response_json, "error") == NOSTR_JSON_STRING &&
        nostr_json_get_string(response_json, "error", &err_msg) == 0 && err_msg && *err_msg) {
        char safe_error[192];
        diagnostic_text(safe_error, sizeof(safe_error), err_msg, strlen(err_msg));
        fprintf(stderr, "[nip46] %s: received error response: %s\n", method, safe_error);
        if (diagnostic) {
            diagnostic->outcome = NOSTR_NIP46_IDENTITY_SIGNER_ERROR;
            memcpy(diagnostic->signer_error, safe_error, strlen(safe_error) + 1);
        }
        if (out_err) *out_err = nip46_classify_error_string(err_msg);
        free(err_msg);
        free(response_json);
        pending_request_cancel(s, req_id);
        return NULL;
    }
    free(err_msg);

    /* Extract result */
    if (nostr_json_get_string(response_json, "result", &result) != 0 || !result) {
        fprintf(stderr, "[nip46] %s: no result field in response\n", method);
        free(response_json);
        pending_request_cancel(s, req_id);
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return NULL;
    }

    free(response_json);
    fprintf(stderr, "[nip46] %s: SUCCESS\n", method);

    /* Clean up pending request (channel already drained) */
    pending_request_cancel(s, req_id);

    /* Note: out_response_pubkey not supported in simplified version.
     * The callback dispatches response JSON, not the sender pubkey.
     * This could be enhanced by including sender info in the channel message. */
    (void)out_response_pubkey;

    return result;
}

/* nostrc-13gf: Async RPC via a bounded, prioritized, per-session work queue.
 *
 * Replaces the old one-detached-pthread-per-request model:
 *  - a fixed pool of NIP46_RPC_WORKERS threads (spawned lazily on first use;
 *    worker 0 serves ONLY interactive jobs so sign/connect never starve);
 *  - two FIFO queues (interactive / bulk) with hard caps - overflow fails
 *    the request immediately instead of growing without bound;
 *  - coordinated shutdown: nip46_rpc_queue_shutdown() flushes queued jobs
 *    (callbacks fire with an error) and joins the workers. */

static void rpc_job_free(RpcJob *job) {
    if (!job) return;
    if (job->cancel_handle) nostr_nip46_cancel_handle_unref(job->cancel_handle);
    free(job->method);
    if (job->params) {
        for (size_t i = 0; i < job->n_params; i++)
            free(job->params[i]);
        free(job->params);
    }
    free(job);
}

/* Pop the next eligible job. Interactive first; bulk only for non-dedicated
 * workers. Caller holds q_mutex. */
static RpcJob *rpc_queue_pop_locked(NostrNip46Session *s, int dedicated_interactive) {
    RpcJob *job = NULL;
    if (s->q_head_hi) {
        job = s->q_head_hi;
        s->q_head_hi = job->next;
        if (!s->q_head_hi) s->q_tail_hi = NULL;
        s->q_len_hi--;
    } else if (!dedicated_interactive && s->q_head_lo) {
        job = s->q_head_lo;
        s->q_head_lo = job->next;
        if (!s->q_head_lo) s->q_tail_lo = NULL;
        s->q_len_lo--;
    }
    if (job) {
        job->next = NULL;
        s->q_bytes = s->q_bytes >= job->bytes ? s->q_bytes - job->bytes : 0;
    }
    return job;
}

/* Preserve the published caller-owned callback contract. Result and error are
 * transferred exactly once to a non-NULL callback; otherwise discarded here. */
static void nip46_async_deliver(NostrNip46Session *s,
                                NostrNip46AsyncCallback callback,
                                void *user_data,
                                char *result,
                                const char *error_literal) {
    char *error = error_literal ? strdup(error_literal) : NULL;
    if (!callback) {
        free(result);
        free(error);
        return;
    }
    callback(s, result, error, user_data);
}

/* Worker threads are DETACHED and each holds a session reference taken at
 * spawn time.  There is deliberately no pthread_join anywhere:
 *  - teardown cannot deadlock on self-join when a job/flush callback
 *    triggers nostr_nip46_session_free() from a worker thread;
 *  - the session memory stays alive until the last worker exits and drops
 *    its reference (session_destroy only frees memory, never joins).
 * Workers never touch relay pools outside nip46_rpc_call, and every RPC
 * runs inside the rate-limit gate, so the shutdown drain in
 * nostr_nip46_session_free() still guarantees pools are only freed once
 * no worker is inside the transport. */
static void *nip46_rpc_worker_main(void *arg) {
    Nip46RpcWorker *w = (Nip46RpcWorker *)arg;
    NostrNip46Session *s = w->session; /* ref held by spawner on our behalf */

    for (;;) {
        pthread_mutex_lock(&s->q_mutex);
        RpcJob *job = NULL;
        while (!s->q_shutdown &&
               (job = rpc_queue_pop_locked(s, w->dedicated_interactive)) == NULL) {
            pthread_cond_wait(&s->q_cond, &s->q_mutex);
        }
        if (!job && s->q_shutdown) {
            pthread_mutex_unlock(&s->q_mutex);
            break;
        }
        pthread_mutex_unlock(&s->q_mutex);

        NostrNip46RequestOptions job_opts = {
            .deadline_ms = job->deadline_ms,
            .cancel_handle = job->cancel_handle,
        };
        char closed_reason[NIP46_CLOSED_REASON_SIZE] = {0};
        char *result = nip46_rpc_call_opts_ex(s, job->method,
                                             (const char **)job->params, job->n_params,
                                             &job_opts, NULL, NULL, NULL, &closed_reason);
        const char *err = NULL;
        if (!result) {
            err = (job->cancel_handle &&
                   nostr_nip46_cancel_handle_is_cancelled(job->cancel_handle))
                ? "cancelled" : closed_reason[0] ? closed_reason : "RPC call failed";
        }
        nip46_async_deliver(s, job->callback, job->user_data, result, err);
        rpc_job_free(job);
    }

    /* Drop the worker's reference LAST - may run session_destroy. */
    nostr_nip46_session_unref(s);
    return NULL;
}

/* Spawn workers on first use. Caller holds q_mutex. Returns 0 when at least
 * one worker is available. Partial creation failure is tolerated: we keep
 * whatever workers started instead of attempting a racy rollback. */
static int rpc_queue_start_locked(NostrNip46Session *s) {
    if (s->q_started) return s->q_n_workers > 0 ? 0 : -1;
    if (s->q_shutdown) return -1;

    int n = 0;
    for (int i = 0; i < NIP46_RPC_WORKERS; i++) {
        s->q_workers[i].session = s;
        s->q_workers[i].dedicated_interactive = (i == 0);
        nostr_nip46_session_ref(s); /* worker's reference */
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        int rc = pthread_create(&s->q_workers[i].tid, &attr,
                                nip46_rpc_worker_main, &s->q_workers[i]);
        pthread_attr_destroy(&attr);
        if (rc != 0) {
            nostr_nip46_session_unref(s); /* undo the worker's reference */
            break;
        }
        n++;
    }
    if (n == 1) {
        /* A lone worker must serve both queues or bulk jobs would starve. */
        s->q_workers[0].dedicated_interactive = 0;
    }
    s->q_n_workers = n;
    s->q_started = 1;
    fprintf(stderr, "[nip46] rpc queue: started %d worker(s)\n", n);
    return n > 0 ? 0 : -1;
}

/* Flush all queued jobs (fail their callbacks) and release the workers.
 * Does NOT join: detached workers observe q_shutdown, exit, and drop their
 * session references on their own schedule. */
static void nip46_rpc_queue_shutdown(NostrNip46Session *s) {
    if (!s) return;

    pthread_mutex_lock(&s->q_mutex);
    s->q_shutdown = 1;
    RpcJob *flush_hi = s->q_head_hi;
    RpcJob *flush_lo = s->q_head_lo;
    s->q_head_hi = s->q_tail_hi = NULL;
    s->q_head_lo = s->q_tail_lo = NULL;
    s->q_len_hi = s->q_len_lo = 0;
    s->q_bytes = 0;
    pthread_cond_broadcast(&s->q_cond);
    pthread_mutex_unlock(&s->q_mutex);

    RpcJob *lists[2] = { flush_hi, flush_lo };
    for (int l = 0; l < 2; l++) {
        RpcJob *job = lists[l];
        while (job) {
            RpcJob *next = job->next;
            nip46_async_deliver(s, job->callback, job->user_data, NULL,
                                "session closing");
            rpc_job_free(job);
            job = next;
        }
    }
}

/* C2: async gate + queue; the _opts variant is the canonical entrypoint. */
static void nip46_rpc_call_async_opts(NostrNip46Session *s, const char *method,
                                       const char **params, size_t n_params,
                                       const NostrNip46RequestOptions *opts,
                                       NostrNip46AsyncCallback callback,
                                       void *user_data);

static void nip46_rpc_call_async(NostrNip46Session *s, const char *method,
                                  const char **params, size_t n_params,
                                  NostrNip46AsyncCallback callback,
                                  void *user_data) {
    nip46_rpc_call_async_opts(s, method, params, n_params, NULL, callback, user_data);
}

static void nip46_rpc_call_async_opts(NostrNip46Session *s, const char *method,
                                       const char **params, size_t n_params,
                                       const NostrNip46RequestOptions *opts,
                                       NostrNip46AsyncCallback callback,
                                       void *user_data) {
    if (!s || !method) {
        nip46_async_deliver(s, callback, user_data, NULL, "invalid arguments");
        return;
    }
    /* C2: reject pre-cancelled fire-and-forget jobs immediately. */
    if (opts && opts->cancel_handle &&
        nostr_nip46_cancel_handle_is_cancelled(opts->cancel_handle)) {
        nip46_async_deliver(s, callback, user_data, NULL, "cancelled");
        return;
    }

    RpcJob *job = (RpcJob *)calloc(1, sizeof(RpcJob));
    if (!job) {
        nip46_async_deliver(s, callback, user_data, NULL, "out of memory");
        return;
    }
    job->method = strdup(method);
    job->callback = callback;
    job->user_data = user_data;
    if (opts) {
        job->deadline_ms = opts->deadline_ms;
        if (opts->cancel_handle)
            job->cancel_handle = nostr_nip46_cancel_handle_ref(opts->cancel_handle);
    }
    if (!job->method) {
        rpc_job_free(job);
        nip46_async_deliver(s, callback, user_data, NULL, "out of memory");
        return;
    }
    if (params && n_params > 0) {
        job->params = (char **)calloc(n_params, sizeof(char *));
        if (!job->params) {
            rpc_job_free(job);
            nip46_async_deliver(s, callback, user_data, NULL, "out of memory");
            return;
        }
        job->n_params = n_params;
        for (size_t i = 0; i < n_params; i++) {
            job->params[i] = params[i] ? strdup(params[i]) : NULL;
            if (params[i] && !job->params[i]) {
                rpc_job_free(job);
                nip46_async_deliver(s, callback, user_data, NULL, "out of memory");
                return;
            }
            if (job->params[i]) job->bytes += strlen(job->params[i]);
        }
    }
    job->bytes += strlen(job->method) + sizeof(*job);

    int interactive = nip46_method_is_interactive(method);

    pthread_mutex_lock(&s->q_mutex);
    if (s->q_shutdown) {
        pthread_mutex_unlock(&s->q_mutex);
        rpc_job_free(job);
        nip46_async_deliver(s, callback, user_data, NULL, "session closing");
        return;
    }
    if (rpc_queue_start_locked(s) != 0) {
        pthread_mutex_unlock(&s->q_mutex);
        rpc_job_free(job);
        nip46_async_deliver(s, callback, user_data, NULL, "failed to start rpc workers");
        return;
    }
    size_t cap = interactive ? NIP46_RPC_QUEUE_MAX_HI : NIP46_RPC_QUEUE_MAX_LO;
    size_t len = interactive ? s->q_len_hi : s->q_len_lo;
    if (len >= cap || s->q_bytes + job->bytes > NIP46_RPC_QUEUE_MAX_BYTES) {
        pthread_mutex_unlock(&s->q_mutex);
        fprintf(stderr, "[nip46] %s: rpc queue full (%zu jobs / %zu bytes) - rejecting request\n",
                method, len, s->q_bytes);
        rpc_job_free(job);
        nip46_async_deliver(s, callback, user_data, NULL, "rpc queue full");
        return;
    }
    s->q_bytes += job->bytes;
    if (interactive) {
        if (s->q_tail_hi) s->q_tail_hi->next = job; else s->q_head_hi = job;
        s->q_tail_hi = job;
        s->q_len_hi++;
    } else {
        if (s->q_tail_lo) s->q_tail_lo->next = job; else s->q_head_lo = job;
        s->q_tail_lo = job;
        s->q_len_lo++;
    }
    /* Broadcast, not signal: a signal could wake only the dedicated
     * interactive worker for a bulk job it will not take, stranding it. */
    pthread_cond_broadcast(&s->q_cond);
    pthread_mutex_unlock(&s->q_mutex);
}

/* nostrc-5wj9: Public async API implementations */

void nostr_nip46_client_sign_event_async_opts(NostrNip46Session *s,
                                              const char *event_json,
                                              const NostrNip46RequestOptions *opts,
                                              NostrNip46AsyncCallback callback,
                                              void *user_data) {
    if (!s || !event_json) {
        nip46_async_deliver(s, callback, user_data, NULL,
                            "session or event_json is NULL");
        return;
    }
    const char *params[1] = { event_json };
    nip46_rpc_call_async_opts(s, "sign_event", params, 1, opts, callback, user_data);
}
void nostr_nip46_client_sign_event_async(NostrNip46Session *s,
                                          const char *event_json,
                                          NostrNip46AsyncCallback callback,
                                          void *user_data) {
    nostr_nip46_client_sign_event_async_opts(s, event_json, NULL, callback, user_data);
}

void nostr_nip46_client_connect_rpc_async_opts(NostrNip46Session *s,
                                               const char *connect_secret,
                                               const char *perms,
                                               const NostrNip46RequestOptions *opts,
                                               NostrNip46AsyncCallback callback,
                                               void *user_data) {
    if (!s) {
        nip46_async_deliver(s, callback, user_data, NULL, "session is NULL");
        return;
    }
    if (!s->remote_pubkey_hex) {
        nip46_async_deliver(s, callback, user_data, NULL, "no remote_pubkey_hex");
        return;
    }
    const char *params[3];
    params[0] = s->remote_pubkey_hex;
    params[1] = connect_secret ? connect_secret : (s->connect_token ? s->connect_token : "");
    params[2] = perms ? perms : "";
    nip46_rpc_call_async_opts(s, "connect", params, 3, opts, callback, user_data);
}
void nostr_nip46_client_connect_rpc_async(NostrNip46Session *s,
                                           const char *connect_secret,
                                           const char *perms,
                                           NostrNip46AsyncCallback callback,
                                           void *user_data) {
    nostr_nip46_client_connect_rpc_async_opts(s, connect_secret, perms, NULL, callback, user_data);
}

void nostr_nip46_client_get_public_key_rpc_async_opts(NostrNip46Session *s,
                                                      const NostrNip46RequestOptions *opts,
                                                      NostrNip46AsyncCallback callback,
                                                      void *user_data) {
    if (!s) {
        nip46_async_deliver(s, callback, user_data, NULL, "session is NULL");
        return;
    }
    nip46_rpc_call_async_opts(s, "get_public_key", NULL, 0, opts, callback, user_data);
}
void nostr_nip46_client_get_public_key_rpc_async(NostrNip46Session *s,
                                                  NostrNip46AsyncCallback callback,
                                                  void *user_data) {
    nostr_nip46_client_get_public_key_rpc_async_opts(s, NULL, callback, user_data);
}

/* nostrc-5wj9: Cancel all pending RPC requests.
 * Closes all pending request channels, causing blocked threads to wake
 * with a "channel closed" result. */
void nostr_nip46_client_cancel_all(NostrNip46Session *s) {
    if (!s) return;

    /* nostrc-13gf: Close channels IN PLACE instead of detaching the list.
     * The woken waiter then finds its entry via pending_request_cancel()
     * and frees it (single owner) - the old detach approach leaked every
     * cancelled request because the waiter could no longer find it.
     * go_channel_close() is idempotent, so the waiter's second close of an
     * already-closed channel is harmless. Entries whose waiters never wake
     * are freed by the session destructor's leftover sweep. */
    pthread_mutex_lock(&s->pending_mutex);
    for (PendingRequest *pr = s->pending_requests; pr; pr = pr->next) {
        pr->cancelled = 1;
        if (pr->response_chan) {
            go_channel_close(pr->response_chan);
        }
    }
    pthread_mutex_unlock(&s->pending_mutex);
}

/* nostrc-nip46-rpc: Send connect RPC to remote signer.
 * This must be called after parsing bunker:// URI but before other operations.
 * The session must have: remote_pubkey_hex, secret (client key), relays.
 * On success, returns "ack" or the connect secret. Caller must free. */
int nostr_nip46_client_connect_rpc_opts(NostrNip46Session *s,
                                        const char *connect_secret,
                                        const char *perms,
                                        const NostrNip46RequestOptions *opts,
                                        char **out_result) {
    if (!s || !out_result) return -1;
    *out_result = NULL;
    if (!s->remote_pubkey_hex) return -1;
    const char *params[3] = {
        s->remote_pubkey_hex,
        connect_secret ? connect_secret : (s->connect_token ? s->connect_token : ""),
        perms ? perms : ""
    };
    char *result = nip46_rpc_call_opts(s, "connect", params, 3, opts, NULL);
    if (!result) return -1;
    *out_result = result;
    return 0;
}

int nostr_nip46_client_connect_rpc(NostrNip46Session *s,
                                   const char *connect_secret,
                                   const char *perms,
                                   char **out_result) {
    return nostr_nip46_client_connect_rpc_opts(s, connect_secret, perms, NULL, out_result);
}

/* nostrc-nip46-rpc: Send get_public_key RPC to remote signer.
 * Returns the user's actual pubkey (may differ from remote_signer_pubkey).
 * On success, returns hex pubkey. Caller must free. */
int nostr_nip46_client_get_public_key_rpc_diagnostic(NostrNip46Session *s,
        const NostrNip46RequestOptions *opts, char **out_user_pubkey_hex,
        NostrNip46IdentityDiagnostic *diagnostic) {
    if (diagnostic) memset(diagnostic, 0, sizeof(*diagnostic));
    if (out_user_pubkey_hex) *out_user_pubkey_hex = NULL;
    if (!s || !out_user_pubkey_hex) return -1;
    char *result = nip46_rpc_call_opts_ex(s, "get_public_key", NULL, 0, opts, NULL, NULL, diagnostic, NULL);
    if (!result && diagnostic && opts &&
        nostr_nip46_cancel_handle_is_cancelled(opts->cancel_handle))
        diagnostic->outcome = NOSTR_NIP46_IDENTITY_CANCELLED;
    if (!result) return -1;
    if (strlen(result) != 64) {
        fprintf(stderr, "[nip46] get_public_key_rpc: ERROR: invalid pubkey length %zu\n",
                strlen(result));
        free(result);
        return -1;
    }
    *out_user_pubkey_hex = result;
    if (diagnostic) diagnostic->outcome = NOSTR_NIP46_IDENTITY_OK;
    return 0;
}

int nostr_nip46_client_get_public_key_rpc_opts(NostrNip46Session *s,
        const NostrNip46RequestOptions *opts, char **out_user_pubkey_hex) {
    return nostr_nip46_client_get_public_key_rpc_diagnostic(s, opts, out_user_pubkey_hex, NULL);
}

int nostr_nip46_client_get_public_key_rpc(NostrNip46Session *s, char **out_user_pubkey_hex) {
    return nostr_nip46_client_get_public_key_rpc_opts(s, NULL, out_user_pubkey_hex);
}

/* Local transport crypto for kind-24133 protocol messages. */
static int nip46_transport_encrypt_mode(
    NostrNip46Session *s, NostrNip46TransportMode mode,
    const char *peer_pubkey_hex, const char *plaintext,
    char **out_ciphertext) {
    if (out_ciphertext) *out_ciphertext = NULL;
    const char *local_secret = nip46_transport_secret_hex(s);
    if (!local_secret || !peer_pubkey_hex || !plaintext || !out_ciphertext) {
        return -1;
    }

    if (mode == NOSTR_NIP46_TRANSPORT_NIP44_V2) {
        unsigned char sk[32] = {0};
        unsigned char pk[32] = {0};
        int rc = -1;
        if (parse_sk32(local_secret, sk) == 0 &&
            parse_peer_xonly32(peer_pubkey_hex, pk) == 0) {
            rc = nostr_nip44_encrypt_v2(
                sk, pk, (const uint8_t *)plaintext, strlen(plaintext),
                out_ciphertext);
        }
        secure_wipe(sk, sizeof(sk));
        secure_wipe(pk, sizeof(pk));
        return rc;
    }

    if (mode == NOSTR_NIP46_TRANSPORT_NIP04_LEGACY ||
        mode == NOSTR_NIP46_TRANSPORT_NIP04_AEAD_V2_EXTENSION) {
        nostr_secure_buf secret = secure_alloc(32);
        char *error = NULL;
        int rc = -1;
        if (secret.ptr &&
            parse_sk32(local_secret, (unsigned char *)secret.ptr) == 0) {
            if (mode == NOSTR_NIP46_TRANSPORT_NIP04_LEGACY) {
                rc = nostr_nip04_encrypt_legacy_secure(
                    plaintext, peer_pubkey_hex, &secret,
                    out_ciphertext, &error);
            } else {
                rc = nostr_nip04_encrypt_secure(
                    plaintext, peer_pubkey_hex, &secret,
                    out_ciphertext, &error);
            }
        }
        if (secret.ptr) secure_free(&secret);
        free(error);
        return rc;
    }
    return -1;
}

static int nip46_transport_decrypt_mode(
    NostrNip46Session *s, NostrNip46TransportMode mode,
    const char *peer_pubkey_hex, const char *ciphertext,
    char **out_plaintext) {
    if (out_plaintext) *out_plaintext = NULL;
    const char *local_secret = nip46_transport_secret_hex(s);
    if (!local_secret || !peer_pubkey_hex || !ciphertext || !out_plaintext) {
        return -1;
    }

    if (mode == NOSTR_NIP46_TRANSPORT_NIP44_V2) {
        unsigned char sk[32] = {0};
        unsigned char pk[32] = {0};
        uint8_t *plain = NULL;
        size_t plain_len = 0;
        int rc = -1;
        if (parse_sk32(local_secret, sk) == 0 &&
            parse_peer_xonly32(peer_pubkey_hex, pk) == 0 &&
            nostr_nip44_decrypt_v2(sk, pk, ciphertext,
                                   &plain, &plain_len) == 0 &&
            plain) {
            char *result = (char *)malloc(plain_len + 1);
            if (result) {
                memcpy(result, plain, plain_len);
                result[plain_len] = '\0';
                *out_plaintext = result;
                rc = 0;
            }
        }
        if (plain) {
            secure_wipe(plain, plain_len);
            free(plain);
        }
        secure_wipe(sk, sizeof(sk));
        secure_wipe(pk, sizeof(pk));
        return rc;
    }

    if (mode == NOSTR_NIP46_TRANSPORT_NIP04_LEGACY ||
        mode == NOSTR_NIP46_TRANSPORT_NIP04_AEAD_V2_EXTENSION) {
        const int exact_shape =
            mode == NOSTR_NIP46_TRANSPORT_NIP04_LEGACY
                ? nip46_is_exact_nip04_legacy(ciphertext)
                : nip46_is_exact_nip04_aead(ciphertext);
        if (!exact_shape) {
            return -1;
        }

        nostr_secure_buf secret = secure_alloc(32);
        char *error = NULL;
        int rc = -1;
        if (secret.ptr &&
            parse_sk32(local_secret, (unsigned char *)secret.ptr) == 0) {
            rc = nostr_nip04_decrypt_secure(
                ciphertext, peer_pubkey_hex, &secret,
                out_plaintext, &error);
        }
        if (secret.ptr) secure_free(&secret);
        free(error);
        return rc;
    }
    return -1;
}

int nostr_nip46_transport_encrypt(
    NostrNip46Session *s, const char *peer_pubkey_hex,
    const char *plaintext, char **out_ciphertext) {
    if (out_ciphertext) *out_ciphertext = NULL;
    return s ? nip46_transport_encrypt_mode(
                   s, s->transport_mode, peer_pubkey_hex,
                   plaintext, out_ciphertext) : -1;
}

int nostr_nip46_transport_decrypt(
    NostrNip46Session *s, const char *peer_pubkey_hex,
    const char *ciphertext, char **out_plaintext) {
    if (out_plaintext) *out_plaintext = NULL;
    return s ? nip46_transport_decrypt_mode(
                   s, s->transport_mode, peer_pubkey_hex,
                   ciphertext, out_plaintext) : -1;
}

/* Algorithm-specific compatibility APIs remain explicit and do not mutate the
 * session transport policy. New transport code uses the unified APIs above. */
int nostr_nip46_client_nip04_encrypt(
    NostrNip46Session *s, const char *peer_pubkey_hex,
    const char *plaintext, char **out_ciphertext) {
    return nip46_transport_encrypt_mode(
        s, NOSTR_NIP46_TRANSPORT_NIP04_AEAD_V2_EXTENSION,
        peer_pubkey_hex, plaintext, out_ciphertext);
}

int nostr_nip46_client_nip04_decrypt(
    NostrNip46Session *s, const char *peer_pubkey_hex,
    const char *ciphertext, char **out_plaintext) {
    return nip46_transport_decrypt_mode(
        s, NOSTR_NIP46_TRANSPORT_NIP04_AEAD_V2_EXTENSION,
        peer_pubkey_hex, ciphertext, out_plaintext);
}

int nostr_nip46_client_nip44_encrypt(
    NostrNip46Session *s, const char *peer_pubkey_hex,
    const char *plaintext, char **out_ciphertext) {
    return nip46_transport_encrypt_mode(
        s, NOSTR_NIP46_TRANSPORT_NIP44_V2,
        peer_pubkey_hex, plaintext, out_ciphertext);
}

int nostr_nip46_client_nip44_decrypt(
    NostrNip46Session *s, const char *peer_pubkey_hex,
    const char *ciphertext, char **out_plaintext) {
    return nip46_transport_decrypt_mode(
        s, NOSTR_NIP46_TRANSPORT_NIP44_V2,
        peer_pubkey_hex, ciphertext, out_plaintext);
}

/* nostrc-u1qh: NIP-46 content encrypt/decrypt via REMOTE SIGNER RPC.
 *
 * These delegate to the remote signer which holds the user's actual private key.
 * The client NEVER has the user's key — s->secret is only the NIP-46 transport
 * key for encrypting protocol messages between client and bunker.
 *
 * NIP-46 RPC method signatures:
 *   nip04_encrypt(peer_pubkey_hex, plaintext)  -> ciphertext
 *   nip04_decrypt(peer_pubkey_hex, ciphertext) -> plaintext
 *   nip44_encrypt(peer_pubkey_hex, plaintext)  -> ciphertext
 *   nip44_decrypt(peer_pubkey_hex, ciphertext) -> plaintext
 *
 * IMPORTANT: Do NOT confuse with the transport-level local-crypto functions above
 * (nostr_nip46_client_nip04_encrypt, etc.) which use s->secret for encrypting
 * NIP-46 protocol messages. Those are for internal/test use only. */

int nostr_nip46_client_nip04_encrypt_rpc(NostrNip46Session *s, const char *peer_pubkey_hex, const char *plaintext, char **out_ciphertext) {
    if (!s || !peer_pubkey_hex || !plaintext || !out_ciphertext) return -1;
    *out_ciphertext = NULL;
    const char *params[2] = { peer_pubkey_hex, plaintext };
    char *result = nip46_rpc_call(s, "nip04_encrypt", params, 2, NULL);
    if (!result) return -1;
    *out_ciphertext = result;
    return 0;
}

int nostr_nip46_client_nip04_decrypt_rpc(NostrNip46Session *s, const char *peer_pubkey_hex, const char *ciphertext, char **out_plaintext) {
    if (!s || !peer_pubkey_hex || !ciphertext || !out_plaintext) return -1;
    *out_plaintext = NULL;
    const char *params[2] = { peer_pubkey_hex, ciphertext };
    char *result = nip46_rpc_call(s, "nip04_decrypt", params, 2, NULL);
    if (!result) return -1;
    *out_plaintext = result;
    return 0;
}

int nostr_nip46_client_nip44_encrypt_rpc_ex(NostrNip46Session *s,
                                            const char *peer_pubkey_hex,
                                            const char *plaintext,
                                            char **out_ciphertext,
                                            NostrNip46RpcError *out_err) {
    if (out_ciphertext) *out_ciphertext = NULL;
    if (out_err) *out_err = NOSTR_NIP46_RPC_OK;
    if (!s || !peer_pubkey_hex || !plaintext || !out_ciphertext) {
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return -1;
    }
    const char *params[2] = { peer_pubkey_hex, plaintext };
    char *result = nip46_rpc_call_opts_ex(s, "nip44_encrypt", params, 2,
                                          NULL, NULL, out_err, NULL, NULL);
    if (!result) return -1;
    *out_ciphertext = result;
    return 0;
}

int nostr_nip46_client_nip44_encrypt_rpc(NostrNip46Session *s, const char *peer_pubkey_hex, const char *plaintext, char **out_ciphertext) {
    /* nostrc-8hc9: thin wrapper over _ex; discards error class for
     * callers that only care about success/failure. */
    return nostr_nip46_client_nip44_encrypt_rpc_ex(
        s, peer_pubkey_hex, plaintext, out_ciphertext, NULL);
}

int nostr_nip46_client_nip44_decrypt_rpc_ex(NostrNip46Session *s,
                                            const char *peer_pubkey_hex,
                                            const char *ciphertext,
                                            char **out_plaintext,
                                            NostrNip46RpcError *out_err) {
    if (out_plaintext) *out_plaintext = NULL;
    if (out_err) *out_err = NOSTR_NIP46_RPC_OK;
    if (!s || !peer_pubkey_hex || !ciphertext || !out_plaintext) {
        if (out_err) *out_err = NOSTR_NIP46_RPC_ERR_PROTOCOL;
        return -1;
    }
    const char *params[2] = { peer_pubkey_hex, ciphertext };
    char *result = nip46_rpc_call_opts_ex(s, "nip44_decrypt", params, 2,
                                          NULL, NULL, out_err, NULL, NULL);
    if (!result) return -1;
    *out_plaintext = result;
    return 0;
}

int nostr_nip46_client_nip44_decrypt_rpc(NostrNip46Session *s, const char *peer_pubkey_hex, const char *ciphertext, char **out_plaintext) {
    /* nostrc-8hc9: thin wrapper over _ex; discards error class for
     * callers that only care about success/failure. */
    return nostr_nip46_client_nip44_decrypt_rpc_ex(
        s, peer_pubkey_hex, ciphertext, out_plaintext, NULL);
}

/* Binary-safe NIP-44 over NIP-46.
 *
 * NIP-46 carries params as JSON strings, so a plaintext that is not valid
 * UTF-8 cannot ride nip44_encrypt/nip44_decrypt at all: an encoder either
 * rejects it or substitutes U+FFFD, and the bunker then encrypts corrupted
 * bytes with nobody noticing. The _b64 method pair moves only the *plaintext*
 * side over standard base64; the ciphertext stays an ordinary NIP-44 v2
 * payload, byte-identical to what nip44_encrypt would produce for the same
 * bytes. Distinct method names, not a flag: a bunker that does not know them
 * answers with an error rather than silently encrypting the base64 text as if
 * it were the plaintext.
 *
 * Provided by nostr_nip44_core; strict and canonical on decode, so a mangled
 * response fails instead of yielding a shorter plaintext. */
extern int nip44_base64_encode(const uint8_t *buf, size_t len, char **out_b64);
extern int nip44_base64_decode(const char *b64, uint8_t **out_buf, size_t *out_len);

int nostr_nip46_client_nip44_encrypt_b64_rpc(NostrNip46Session *s, const char *peer_pubkey_hex,
                                             const uint8_t *plaintext, size_t plaintext_len,
                                             char **out_ciphertext) {
    if (!s || !peer_pubkey_hex || !plaintext || plaintext_len == 0 || !out_ciphertext) return -1;
    *out_ciphertext = NULL;
    char *pt_b64 = NULL;
    if (nip44_base64_encode(plaintext, plaintext_len, &pt_b64) != 0 || !pt_b64) return -1;
    const char *params[2] = { peer_pubkey_hex, pt_b64 };
    char *result = nip46_rpc_call(s, "nip44_encrypt_b64", params, 2, NULL);
    /* The encoded plaintext is as sensitive as the plaintext. */
    memset(pt_b64, 0, strlen(pt_b64));
    free(pt_b64);
    if (!result) return -1;
    *out_ciphertext = result;
    return 0;
}

int nostr_nip46_client_nip44_decrypt_b64_rpc(NostrNip46Session *s, const char *peer_pubkey_hex,
                                             const char *ciphertext,
                                             uint8_t **out_plaintext, size_t *out_plaintext_len) {
    if (!s || !peer_pubkey_hex || !ciphertext || !out_plaintext || !out_plaintext_len) return -1;
    *out_plaintext = NULL;
    *out_plaintext_len = 0;
    const char *params[2] = { peer_pubkey_hex, ciphertext };
    char *result = nip46_rpc_call(s, "nip44_decrypt_b64", params, 2, NULL);
    if (!result) return -1;
    uint8_t *pt = NULL;
    size_t pt_len = 0;
    int rc = nip44_base64_decode(result, &pt, &pt_len);
    memset(result, 0, strlen(result));
    free(result);
    if (rc != 0 || !pt) return -1;
    *out_plaintext = pt;
    *out_plaintext_len = pt_len;
    return 0;
}

static int bunker_dispatch_deferred(NostrNip46Session *, const char *, const char *, const char *, int64_t, const char *);

/* Bunker API */
NostrNip46Session *nostr_nip46_bunker_new(const NostrNip46BunkerCallbacks *cbs) {
    NostrNip46Session *s = session_new("bunker");
    if (!s) return NULL;
    if (cbs) {
        s->cbs = *cbs; /* shallow copy of function pointers and user_data */
    } else {
        memset(&s->cbs, 0, sizeof(s->cbs));
    }
    return s;
}

/* Callback for incoming NIP-46 events from the relay pool.
 *
 * nostrc-zcll.7 (final acceptance fix): the bunker session's pool middleware
 * used to be a no-op logger. Any real RPC (`get_public_key`, `sign_event`)
 * that a client posted to the bunker was silently dropped because nothing
 * called `nostr_nip46_bunker_handle_cipher` on the incoming event. That
 * broke the QR / nostrconnect:// flow after the initial `connect`: the
 * broker's `get_public_key` timed out even though the signer received it.
 *
 * The dispatch here mirrors the client-side `nip46_persistent_client_cb`:
 * look up the session from the pool via the registry, verify the event is
 * addressed to us, hand the ciphertext to `bunker_handle_cipher`, then
 * build+sign+publish the encrypted reply event through the same pool. The
 * session's ACL still gates `sign_event` (via `handle_cipher`), so a rogue
 * client cannot obtain a signature merely by reaching the middleware.
 */
static void nip46_process_bunker_event(NostrIncomingEvent *incoming) {
    if (!incoming || !incoming->event || !incoming->relay) return;

    NostrEvent *ev = incoming->event;
    if (nostr_event_get_kind(ev) != NOSTR_EVENT_KIND_NIP46) return;

    const char *content = nostr_event_get_content(ev);
    const char *sender_pubkey = nostr_event_get_pubkey(ev);
    if (!content || !sender_pubkey) return;

    if (getenv("NOSTR_DEBUG")) {
        const char *id = ev->id;
        fprintf(stderr,
                "[nip46] received kind %d event id=%s from=%s\n",
                NOSTR_EVENT_KIND_NIP46, id ? id : "(null)", sender_pubkey);
    }

    /* Find the bunker session whose pool owns this relay. Take a ref so the
     * session can't be torn down while we're using it. */
    NostrNip46Session *session = NULL;
    pthread_mutex_lock(&s_session_registry_mutex);
    for (SessionRegistryEntry *e = s_session_registry; e; e = e->next) {
        if (e->pool) {
            pthread_mutex_lock(&e->pool->pool_mutex);
            for (size_t i = 0; i < e->pool->relay_count; i++) {
                if (e->pool->relays[i] == incoming->relay) {
                    session = nostr_nip46_session_ref(e->session);
                    break;
                }
            }
            pthread_mutex_unlock(&e->pool->pool_mutex);
            if (session) break;
        }
    }
    pthread_mutex_unlock(&s_session_registry_mutex);
    if (!session) return;

    /* Only bunker-listening sessions dispatch RPCs here; client sessions
     * use their own persistent-client callback. */
    if (!session->listening ||
        !session->bunker_pubkey_hex || !session->bunker_secret_hex ||
        !session->pool) {
        nostr_nip46_session_unref(session);
        return;
    }

    /* Ignore our own echoed events (relays may fan an EVENT we published
     * back to our own subscription). */
    if (!strcmp(sender_pubkey, session->bunker_pubkey_hex)) {
        nostr_nip46_session_unref(session);
        return;
    }

    /* Require a p-tag naming this bunker; the subscription filter should
     * already guarantee this, but defence in depth. */
    NostrTags *tags = (NostrTags *)nostr_event_get_tags(ev);
    int p_tag_matches = 0;
    if (tags) {
        size_t ntags = nostr_tags_size(tags);
        for (size_t i = 0; i < ntags; i++) {
            NostrTag *t = nostr_tags_get(tags, i);
            if (!t || nostr_tag_size(t) < 2) continue;
            const char *k = nostr_tag_get_key(t);
            const char *v = nostr_tag_get_value(t);
            if (k && v && !strcmp(k, "p") &&
                !strcmp(v, session->bunker_pubkey_hex)) {
                p_tag_matches = 1;
                break;
            }
        }
    }
    if (!p_tag_matches) {
        nostr_nip46_session_unref(session);
        return;
    }

    /* Verify the outer event signature before handing the content to the
     * decrypt/handle path. Defence in depth even when the pool has already
     * verified. */
    if (!nostr_event_check_signature(ev)) {
        if (getenv("NOSTR_DEBUG")) {
            fprintf(stderr,
                    "[nip46] event_middleware: dropping event with bad "
                    "signature from %s\n", sender_pubkey);
        }
        nostr_nip46_session_unref(session);
        return;
    }

    if (session->request_handler) {
        bunker_dispatch_deferred(session, sender_pubkey, content, ev->id,
                                   nostr_event_get_created_at(ev), nostr_relay_get_url_const(incoming->relay));
        nostr_nip46_session_unref(session);
        return;
    }

    /* Legacy dispatch. */
    char *cipher_reply = NULL;
    int rc = nostr_nip46_bunker_handle_cipher(session, sender_pubkey, content,
                                              &cipher_reply);
    if (rc != 0 || !cipher_reply) {
        if (cipher_reply) free(cipher_reply);
        nostr_nip46_session_unref(session);
        return;
    }

    /* Build the reply event (kind 24133, ciphertext content, p-tag to
     * sender), sign with the bunker key, and publish through the pool. */
    NostrEvent *rep = nostr_event_new();
    if (!rep) {
        free(cipher_reply);
        nostr_nip46_session_unref(session);
        return;
    }
    nostr_event_set_kind(rep, NOSTR_EVENT_KIND_NIP46);
    nostr_event_set_pubkey(rep, session->bunker_pubkey_hex);
    nostr_event_set_content(rep, cipher_reply);
    nostr_event_set_created_at(rep, (int64_t)time(NULL));
    NostrTags *rep_tags = nostr_tags_new(1,
        nostr_tag_new("p", sender_pubkey, NULL));
    if (rep_tags) nostr_event_set_tags(rep, rep_tags);

    nostr_secure_buf sb = secure_alloc(32);
    if (sb.ptr &&
        parse_sk32(session->bunker_secret_hex, (unsigned char *)sb.ptr) == 0 &&
        nostr_event_sign_secure(rep, &sb) == 0) {
        int published = 0;
        pthread_mutex_lock(&session->pool->pool_mutex);
        for (size_t i = 0; i < session->pool->relay_count; i++) {
            NostrRelay *rel = session->pool->relays[i];
            if (rel && nostr_relay_is_connected(rel)) {
                nostr_relay_publish(rel, rep);
                published++;
            }
        }
        pthread_mutex_unlock(&session->pool->pool_mutex);
        if (getenv("NOSTR_DEBUG")) {
            fprintf(stderr,
                    "[nip46] event_middleware: published reply to %d "
                    "relay(s) (recipient=%s)\n",
                    published, sender_pubkey);
        }
    } else if (getenv("NOSTR_DEBUG")) {
        fprintf(stderr,
                "[nip46] event_middleware: sign/publish reply failed\n");
    }
    if (sb.ptr) secure_free(&sb);
    nostr_event_free(rep);
    free(cipher_reply);
    nostr_nip46_session_unref(session);

}

static void nip46_event_middleware(NostrIncomingEvent *incoming) {
    nip46_process_bunker_event(incoming);
    /* Deferred handlers retain immutable RPC data, not the pool envelope. */
    if (incoming) { nostr_event_free(incoming->event); incoming->event = NULL; }
}

static void bunker_relay_notify(NostrRelay *relay, const char *state, const char *reason, void *data) {
    NostrNip46Session *s = data;
    if (reason && !strncmp(reason, "auth-required:", 14)) state = "AUTH";
    if (s->relay_handler) s->relay_handler(nostr_relay_get_url_const(relay), state, s->relay_handler_data);
}
static void bunker_relay_state(NostrRelay *relay, NostrRelayConnectionState old_state, NostrRelayConnectionState state, void *data) {
    (void)old_state;
    if (state != NOSTR_RELAY_STATE_CONNECTED) bunker_relay_notify(relay, "OFFLINE", NULL, data);
}
static void bunker_relay_auth(NostrRelay *relay, const char *challenge, void *data) {
    (void)challenge;
    /* Fail closed: this server does not silently sign a relay AUTH request. */
    bunker_relay_notify(relay, "AUTH", NULL, data);
}

int nostr_nip46_bunker_listen(NostrNip46Session *s, const char *const *relays, size_t n_relays) {
    if (!s || !relays || n_relays == 0) return -1;

    /* Bunker requires a secret key for decryption and signing */
    if (!nip46_transport_secret_hex(s)) {
        if (getenv("NOSTR_DEBUG")) {
            fprintf(stderr, "[nip46] bunker_listen: no secret set, cannot listen\n");
        }
        return -1;
    }

    /* Derive bunker public key from secret if not already set */
    if (!s->bunker_pubkey_hex) {
        char *pk = nostr_key_get_public(nip46_transport_secret_hex(s));
        if (!pk) {
            if (getenv("NOSTR_DEBUG")) {
                fprintf(stderr, "[nip46] bunker_listen: failed to derive pubkey\n");
            }
            return -1;
        }
        s->bunker_pubkey_hex = pk;
    }

    /* Store secret hex for transport operations */
    if (!s->bunker_secret_hex && s->secret) {
        s->bunker_secret_hex = strdup(s->secret);
    }

    /* Create relay pool if not already created */
    if (!s->pool) {
        s->pool = nostr_simple_pool_new();
        if (!s->pool) {
            if (getenv("NOSTR_DEBUG")) {
                fprintf(stderr, "[nip46] bunker_listen: failed to create pool\n");
            }
            return -1;
        }
        /* Set event middleware to receive incoming events */
        nostr_simple_pool_set_event_middleware(s->pool, nip46_event_middleware);
    }

    /* Store relays in session for later use */
    if (s->relays) {
        for (size_t i = 0; i < s->n_relays; ++i) free(s->relays[i]);
        free(s->relays);
    }
    s->relays = (char **)malloc(n_relays * sizeof(char *));
    if (!s->relays) return -1;
    s->n_relays = n_relays;
    for (size_t i = 0; i < n_relays; ++i) {
        s->relays[i] = strdup(relays[i]);
        if (!s->relays[i]) {
            /* Cleanup on failure */
            for (size_t j = 0; j < i; ++j) free(s->relays[j]);
            free(s->relays);
            s->relays = NULL;
            s->n_relays = 0;
            return -1;
        }
    }

    /* Ensure all relays are connected */
    for (size_t i = 0; i < n_relays; ++i) {
        if (relays[i] && *relays[i]) {
            if (s->request_handler) nostr_simple_pool_ensure_relay_async(s->pool, relays[i]);
            else nostr_simple_pool_ensure_relay(s->pool, relays[i]);
        }
    }

    if (s->request_handler) {
        nostr_simple_pool_set_subscription_callback(s->pool, bunker_relay_notify, s);
        /* RPC admission happens after authenticated decryption. Do not derive
         * recovery from envelopes which have not passed that admission. */
        if (!nostr_simple_pool_set_recovery_window(s->pool, 600)) return -1;
        for (size_t i = 0; i < s->pool->relay_count; i++) {
            nostr_relay_set_state_callback_full(s->pool->relays[i], bunker_relay_state,
                nostr_nip46_session_ref(s), (NostrRelayDestroyNotify)nostr_nip46_session_unref);
            nostr_relay_set_auth_callback_full(s->pool->relays[i], bunker_relay_auth,
                nostr_nip46_session_ref(s), (NostrRelayDestroyNotify)nostr_nip46_session_unref);
        }
    }

    /* Build a filter for kind 24133 events tagged with our pubkey */
    NostrFilters *filters = nostr_filters_new();
    if (!filters) return -1;

    NostrFilter *f = nostr_filter_new();
    if (!f) {
        nostr_filters_free(filters);
        return -1;
    }

    /* Filter for NIP-46 kind */
    int kinds[] = { NOSTR_EVENT_KIND_NIP46 };
    nostr_filter_set_kinds(f, kinds, 1);

    /* Filter for events tagged with our pubkey (p-tag) */
    NostrTags *filter_tags = nostr_tags_new(1, nostr_tag_new("p", s->bunker_pubkey_hex, NULL));
    if (filter_tags) {
        nostr_filter_set_tags(f, filter_tags);
    }

    if (s->request_handler) nostr_filter_set_since(f, (int64_t)time(NULL) - 600);

    /* Move filter into filters collection */
    NostrFilter f_copy = *f;
    free(f); /* free the shell, contents moved */
    if (!nostr_filters_add(filters, &f_copy)) {
        nostr_filters_free(filters);
        return -1;
    }

    /* Subscribe to all relays */
    if (s->request_handler)
        nostr_simple_pool_subscribe_async(s->pool, (const char **)relays, n_relays, *filters, false /* adapter owns replay */);
    else nostr_simple_pool_subscribe(s->pool, (const char **)relays, n_relays, *filters, true);

    /* nostrc-zcll.7: register the bunker pool so `nip46_event_middleware`
     * can look up this session from an incoming event's relay pointer and
     * dispatch RPCs. Idempotent — safe if already registered. */
    session_registry_add(s->pool, s);

    /* Register before the first frame can arrive. */
    s->listening = 1;
    if (s->request_handler && !s->bunker_reply_started) {
        if (pthread_create(&s->bunker_reply_thread, NULL, bunker_reply_worker, s)) {
            s->listening = 0; return -1;
        }
        s->bunker_reply_started = 1;
    }
    nostr_simple_pool_start(s->pool);

    /* Free the filters wrapper (subscription made a copy) */
    nostr_filters_free(filters);

    s->listening = 1;

    if (getenv("NOSTR_DEBUG")) {
        fprintf(stderr, "[nip46] bunker_listen: listening on %zu relay(s) for pubkey %s\n",
                n_relays, s->bunker_pubkey_hex);
    }

    return 0;
}
int nostr_nip46_bunker_reconfigure_relays(NostrNip46Session *s, const char *const *relays, size_t count) {
    if (!s || !s->request_handler || !s->listening || !s->pool || !relays || !count || count > 256) return -1;
    char **copy = calloc(count, sizeof(*copy));
    if (!copy) return -1;
    for (size_t i = 0; i < count; i++) {
        if (!relays[i] || !(copy[i] = strdup(relays[i]))) {
            for (size_t j = 0; j < i; j++) free(copy[j]);
            free(copy); return -1;
        }
    }
    for (size_t i = 0; i < s->n_relays; i++) {
        int keep = 0;
        for (size_t j = 0; j < count; j++) if (!strcmp(s->relays[i], copy[j])) keep = 1;
        if (!keep) nostr_simple_pool_remove_relay(s->pool, s->relays[i]);
    }
    for (size_t i = 0; i < count; i++) {
        int known = 0;
        for (size_t j = 0; j < s->n_relays; j++) if (!strcmp(copy[i], s->relays[j])) known = 1;
        if (known) continue;
        nostr_simple_pool_ensure_relay_async(s->pool, copy[i]);
        /* The pool reconciles its existing filters onto this new relay. Do not
         * subscribe the whole pool again (that duplicates unaffected REQs). */
        pthread_mutex_lock(&s->pool->pool_mutex);
        for (size_t j = 0; j < s->pool->relay_count; j++) {
            NostrRelay *r = s->pool->relays[j];
            if (strcmp(nostr_relay_get_url_const(r), copy[i])) continue;
            nostr_relay_set_state_callback_full(r, bunker_relay_state,
                nostr_nip46_session_ref(s), (NostrRelayDestroyNotify)nostr_nip46_session_unref);
            nostr_relay_set_auth_callback_full(r, bunker_relay_auth,
                nostr_nip46_session_ref(s), (NostrRelayDestroyNotify)nostr_nip46_session_unref);
        }
        pthread_mutex_unlock(&s->pool->pool_mutex);
    }
    for (size_t i = 0; i < s->n_relays; i++) free(s->relays[i]);
    free(s->relays); s->relays = copy; s->n_relays = count;
    return 0;
}

static int is_unreserved(int c) {
    return (c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='-'||c=='.'||c=='_'||c=='~'||c==':'||c=='/';
}
static char *percent_encode(const char *s) {
    if (!s) return NULL; size_t n=strlen(s);
    char *out=(char*)malloc(n*3+1); if(!out) return NULL; size_t j=0;
    for(size_t i=0;i<n;++i){ unsigned char c=(unsigned char)s[i]; if(is_unreserved(c)){ out[j++]=c; } else { static const char hex[]="0123456789ABCDEF"; out[j++]='%'; out[j++]=hex[(c>>4)&0xF]; out[j++]=hex[c&0xF]; } }
    out[j]='\0'; return out;
}
int nostr_nip46_bunker_issue_bunker_uri(NostrNip46Session *s, const char *remote_signer_pubkey_hex, const char *const *relays, size_t n_relays, const char *secret, char **out_uri) {
    (void)s; if(!remote_signer_pubkey_hex||!out_uri) return -1; *out_uri=NULL;
    /* Calculate capacity: bunker:// (9) + pubkey (64) + separator (1) +
     * For each relay: "relay=" (6) + encoded_url (up to 3x length) + "&" (1)
     * For secret: "secret=" (7) + encoded_secret (up to 3x length) + "&" (1) */
    size_t cap = 16 + 64 + 1;
    if (relays && n_relays > 0) {
        for (size_t i = 0; i < n_relays; ++i) {
            if (relays[i]) cap += 8 + strlen(relays[i]) * 3;  /* "relay=" + 3x URL + "&" */
        }
    }
    if (secret) cap += 10 + strlen(secret) * 3;  /* "secret=" + 3x secret + "&" */
    char *buf=(char*)malloc(cap); if(!buf) return -1; size_t len=0;
    len += snprintf(buf+len, cap-len, "bunker://%s", remote_signer_pubkey_hex);
    int first=1;
    if (relays && n_relays>0) {
        for (size_t i=0;i<n_relays;++i) {
            if (!relays[i]) continue; char *enc = percent_encode(relays[i]); if(!enc){ free(buf); return -1; }
            len += snprintf(buf+len, cap-len, "%srelay=%s", first?"?":"&", enc);
            first=0; free(enc);
        }
    }
    if (secret && *secret) {
        char *encs = percent_encode(secret); if(!encs){ free(buf); return -1; }
        len += snprintf(buf+len, cap-len, "%ssecret=%s", first?"?":"&", encs);
        secure_wipe(encs, strlen(encs)); free(encs);
    }
    *out_uri = buf; return 0;
}

/* Helper: publish an encrypted NIP-46 response event to relays.
 * client_pubkey_hex: the recipient's pubkey (for p-tag and encryption)
 * plaintext_json: the response JSON to encrypt
 * Returns 0 on success, -1 on failure
 */
static int nip46_publish_response(NostrNip46Session *s, const char *client_pubkey_hex, const char *plaintext_json, NostrNip46CancelHandle *cancel,
                                 const char *const *destinations, size_t n_destinations) {
    if (s && s->request_handler && !n_destinations) return -1;
    if (!s || !client_pubkey_hex || !plaintext_json || nostr_nip46_cancel_handle_is_cancelled(cancel)) return -1;
    if (!s->pool || !s->bunker_secret_hex || !s->bunker_pubkey_hex) {
        if (getenv("NOSTR_DEBUG")) {
            fprintf(stderr, "[nip46] publish_response: transport not initialized\n");
        }
        return -1;
    }

    char *cipher = NULL;
    if (nostr_nip46_transport_encrypt(
            s, client_pubkey_hex, plaintext_json, &cipher) != 0 ||
        !cipher) {
        if (getenv("NOSTR_DEBUG")) {
            fprintf(stderr,
                    "[nip46] publish_response: encrypt failed (mode=%s)\n",
                    nostr_nip46_transport_mode_name(s->transport_mode));
        }
        return -1;
    }

    /* Build the NIP-46 response event (kind 24133) */
    NostrEvent *ev = nostr_event_new();
    if (!ev) {
        free(cipher);
        return -1;
    }

    nostr_event_set_kind(ev, NOSTR_EVENT_KIND_NIP46);
    nostr_event_set_pubkey(ev, s->bunker_pubkey_hex);
    nostr_event_set_content(ev, cipher);
    nostr_event_set_created_at(ev, (int64_t)time(NULL));

    /* Add p-tag for the client pubkey (recipient) */
    NostrTags *tags = nostr_tags_new(1, nostr_tag_new("p", client_pubkey_hex, NULL));
    if (tags) {
        nostr_event_set_tags(ev, tags);
    }

    /* Sign the event with our bunker key */
    nostr_secure_buf sb_sign = secure_alloc(32);
    if (!sb_sign.ptr || parse_sk32(s->bunker_secret_hex, (unsigned char*)sb_sign.ptr) != 0) {
        if (sb_sign.ptr) secure_free(&sb_sign);
        nostr_event_free(ev);
        free(cipher);
        return -1;
    }

    if (nostr_event_sign_secure(ev, &sb_sign) != 0) {
        secure_free(&sb_sign);
        nostr_event_free(ev);
        free(cipher);
        if (getenv("NOSTR_DEBUG")) {
            fprintf(stderr, "[nip46] publish_response: signing failed\n");
        }
        return -1;
    }
    secure_free(&sb_sign);

    /* Legacy sessions retain their transport contract. Request-aware replies
     * are restricted to their authenticated delivery or approved client relays. */
    int published = 0;
    pthread_mutex_t *pool_mutex = &s->pool->pool_mutex;
    pthread_mutex_lock(pool_mutex);
    size_t relay_count = s->pool->relay_count;
    NostrRelay **relays = calloc(relay_count, sizeof(*relays));
    if (relays) for (size_t i = 0; i < relay_count; i++) relays[i] = nostr_relay_ref(s->pool->relays[i]);
    else relay_count = 0;
    pthread_mutex_unlock(pool_mutex);
    /* ACK waits must not hold the pool mutex: its dispatcher must remain able
     * to admit another client's request while publication is outstanding. */
    for (size_t i = 0; i < relay_count; ++i) {
        if ((s->request_handler && !s->listening) || nostr_nip46_cancel_handle_is_cancelled(cancel)) break;
        NostrRelay *relay = relays[i];
        int selected = !s->request_handler;
        for (size_t j = 0; relay && j < n_destinations; j++)
            if (!strcmp(nostr_relay_get_url_const(relay), destinations[j])) selected = 1;
        if (selected && relay && nostr_relay_is_connected(relay)) {
            if (s->request_handler) {
                /* Only the dedicated response worker waits for OK; never the
                 * relay dispatcher or signer's main context. */
                if (nostr_relay_publish_and_wait(relay, ev, 3000, NULL)) published++;
                else if (s->relay_handler) s->relay_handler(nostr_relay_get_url_const(relay), "REJECTED", s->relay_handler_data);
            } else { nostr_relay_publish(relay, ev); published++; }
            if (getenv("NOSTR_DEBUG")) {
                const char *url = nostr_relay_get_url_const(relay);
                fprintf(stderr, "[nip46] published response to relay: %s\n", url ? url : "(unknown)");
            }
        }
    }
    for (size_t i = 0; i < relay_count; i++) nostr_relay_unref(relays[i]);
    free(relays);

    free(cipher);
    nostr_event_free(ev);

    if (getenv("NOSTR_DEBUG")) {
        fprintf(stderr, "[nip46] publish_response: published to %d relay(s)\n", published);
    }

    return published > 0 ? 0 : -1;
}

static void bunker_reply_free(BunkerReply *reply) {
    if (reply->notify) reply->notify(reply->accepted, reply->notify_data);
    for (size_t i = 0; i < reply->n_relays; i++) free(reply->relays[i]);
    free(reply->relays);
    nostr_nip46_cancel_handle_unref(reply->cancel);
    free(reply->client); secure_wipe(reply->json, strlen(reply->json)); free(reply->json); free(reply);
}
static void *bunker_reply_worker(void *data) {
    NostrNip46Session *s = data;
    pthread_mutex_lock(&s->bunker_mutex);
    while (s->listening) {
        if (!s->bunker_reply_head) { pthread_cond_wait(&s->bunker_reply_cond, &s->bunker_mutex); continue; }
        BunkerReply *reply = s->bunker_reply_head;
        s->bunker_reply_head = reply->next;
        if (!s->bunker_reply_head) s->bunker_reply_tail = NULL;
        s->bunker_reply_count--;
        pthread_mutex_unlock(&s->bunker_mutex);
        reply->accepted = !nip46_publish_response(s, reply->client, reply->json, reply->cancel,
            (const char *const *)reply->relays, reply->n_relays);
        bunker_reply_free(reply);
        pthread_mutex_lock(&s->bunker_mutex);
    }
    pthread_mutex_unlock(&s->bunker_mutex); return NULL;
}

static int reply_destinations(BunkerReply *reply, const char *const *relays, size_t count) {
    if (!count) return 0;
    if (!relays || count > 64 || !(reply->relays = calloc(count, sizeof(char *)))) return -1;
    for (size_t i = 0; i < count; i++) {
        if (!relays[i] || !(reply->relays[i] = strdup(relays[i]))) return -1;
        reply->n_relays++;
    }
    return 0;
}
int nostr_nip46_bunker_connect_response(NostrNip46Session *s, const char *client, const char *secret,
    const char *const *relays, size_t count, NostrNip46CancelHandle *cancel,
    NostrNip46PublishNotify notify, void *data) {
    if (!s || !s->request_handler || !count || !is_valid_pubkey_hex_relaxed(client) || !secret || !*secret || strlen(secret) > 1024) return -1;
    char *id = nostr_nip46_request_id_generate();
    json_t *value = json_string(secret);
    char *encoded = value ? json_dumps(value, JSON_ENCODE_ANY | JSON_COMPACT) : NULL;
    json_decref(value);
    char *json = id && encoded ? nostr_nip46_response_build_ok(id, encoded) : NULL;
    free(id); if (encoded) { secure_wipe(encoded, strlen(encoded)); free(encoded); }
    if (!json) return -1;
    BunkerReply *reply = calloc(1, sizeof(*reply));
    if (!reply) { secure_wipe(json, strlen(json)); free(json); return -1; }
    reply->client = strdup(client); reply->json = json;
    reply->cancel = nostr_nip46_cancel_handle_ref(cancel);
    if (reply_destinations(reply, relays, count)) { bunker_reply_free(reply); return -1; }
    pthread_mutex_lock(&s->bunker_mutex);
    int rc = -1;
    if (reply->client && s->listening && s->bunker_reply_count < 1024) {
        if (s->bunker_reply_tail) s->bunker_reply_tail->next = reply; else s->bunker_reply_head = reply;
        s->bunker_reply_tail = reply; s->bunker_reply_count++; rc = 0;
        reply->notify = notify; reply->notify_data = data;
        pthread_cond_signal(&s->bunker_reply_cond);
    }
    pthread_mutex_unlock(&s->bunker_mutex);
    if (rc) bunker_reply_free(reply);
    return rc;
}

struct NostrNip46BunkerRequest {
    int refs, completed;
    NostrNip46Session *session;
    unsigned generation;
    NostrNip46Request rpc;
    char *client, *event_id, *relay;
    int64_t created_at;
};

int nostr_nip46_bunker_get_transport_pubkey(const NostrNip46Session *s, char **out_hex) {
    if (!s || !out_hex || !s->bunker_pubkey_hex) return -1;
    *out_hex = strdup(s->bunker_pubkey_hex); return *out_hex ? 0 : -1;
}
int nostr_nip46_bunker_set_transport_key(NostrNip46Session *s, const unsigned char key[32]) {
    if (!s || !key || s->listening) return -1;
    char hex[65];
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) { hex[2*i] = digits[key[i] >> 4]; hex[2*i+1] = digits[key[i] & 15]; }
    hex[64] = 0;
    char *pk = nostr_key_get_public(hex);
    if (!pk) { secure_wipe(hex, sizeof(hex)); return -1; }
    char *sk = strdup(hex);
    secure_wipe(hex, sizeof(hex));
    if (!sk) { free(pk); return -1; }
    if (s->bunker_secret_hex) { secure_wipe(s->bunker_secret_hex, strlen(s->bunker_secret_hex)); free(s->bunker_secret_hex); }
    free(s->bunker_pubkey_hex);
    s->bunker_secret_hex = sk; s->bunker_pubkey_hex = pk;
    return 0;
}
int nostr_nip46_bunker_set_request_handler(NostrNip46Session *s, NostrNip46RequestHandler cb, void *data) {
    if (!s || s->listening) return -1;
    s->request_handler = cb; s->request_handler_data = data; return 0;
}
int nostr_nip46_bunker_set_relay_handler(NostrNip46Session *s, NostrNip46BunkerRelayHandler cb, void *data) {
    if (!s || s->listening) return -1;
    s->relay_handler = cb; s->relay_handler_data = data; return 0;
}
void nostr_nip46_bunker_stop(NostrNip46Session *s) {
    if (!s) return;
    pthread_mutex_lock(&s->bunker_mutex);
    s->listening = 0; s->bunker_generation++;
    pthread_cond_broadcast(&s->bunker_reply_cond);
    pthread_mutex_unlock(&s->bunker_mutex);
    if (s->bunker_reply_started) {
        pthread_join(s->bunker_reply_thread, NULL); s->bunker_reply_started = 0;
    }
    while (s->bunker_reply_head) {
        BunkerReply *reply = s->bunker_reply_head; s->bunker_reply_head = reply->next; bunker_reply_free(reply);
    }
    s->bunker_reply_tail = NULL; s->bunker_reply_count = 0;
    if (s->pool) {
        session_registry_remove(s->pool);
        nostr_simple_pool_stop(s->pool);
        nostr_simple_pool_free(s->pool);
        s->pool = NULL;
    }
}
NostrNip46BunkerRequest *nostr_nip46_bunker_request_ref(NostrNip46BunkerRequest *r) {
    if (r) __atomic_add_fetch(&r->refs, 1, __ATOMIC_RELAXED);
    return r;
}
void nostr_nip46_bunker_request_unref(NostrNip46BunkerRequest *r) {
    if (!r || __atomic_sub_fetch(&r->refs, 1, __ATOMIC_ACQ_REL)) return;
    for (size_t i = 0; r->rpc.params && i < r->rpc.n_params; i++)
        if (r->rpc.params[i]) secure_wipe(r->rpc.params[i], strlen(r->rpc.params[i]));
    nostr_nip46_request_free(&r->rpc); free(r->client); free(r->event_id); free(r->relay);
    nostr_nip46_session_unref(r->session); free(r);
}
const NostrNip46Request *nostr_nip46_bunker_request_rpc(const NostrNip46BunkerRequest *r) { return r ? &r->rpc : NULL; }
const char *nostr_nip46_bunker_request_client(const NostrNip46BunkerRequest *r) { return r ? r->client : NULL; }
const char *nostr_nip46_bunker_request_event_id(const NostrNip46BunkerRequest *r) { return r ? r->event_id : NULL; }
const char *nostr_nip46_bunker_request_relay(const NostrNip46BunkerRequest *r) { return r ? r->relay : NULL; }
int64_t nostr_nip46_bunker_request_created_at(const NostrNip46BunkerRequest *r) { return r ? r->created_at : 0; }
int nostr_nip46_bunker_request_complete(NostrNip46BunkerRequest *r, const char *result, const char *error) {
    return nostr_nip46_bunker_request_complete_full(r, result, error, NULL, NULL, NULL);
}
int nostr_nip46_bunker_request_complete_full(NostrNip46BunkerRequest *r, const char *result, const char *error,
    NostrNip46CancelHandle *cancel, NostrNip46PublishNotify notify, void *data) {
    if (!r || (!result && !error)) return -1;
    if (__atomic_exchange_n(&r->completed, 1, __ATOMIC_ACQ_REL)) return -1;
    char *json = error ? nostr_nip46_response_build_err(r->rpc.id, error) : nostr_nip46_response_build_ok(r->rpc.id, result);
    if (!json) return -1;
    NostrNip46Session *s = r->session;
    pthread_mutex_lock(&s->bunker_mutex);
    int rc = -1;
    if (s->listening && r->generation == s->bunker_generation && s->bunker_reply_count < 1024) {
        BunkerReply *reply = calloc(1, sizeof(*reply));
        if (reply) {
            reply->client = strdup(r->client); reply->json = json;
            if (reply->client && !reply_destinations(reply, (const char *const *)&r->relay, r->relay ? 1 : 0)) {
                reply->cancel = nostr_nip46_cancel_handle_ref(cancel);
                reply->notify = notify; reply->notify_data = data;
                if (s->bunker_reply_tail) s->bunker_reply_tail->next = reply; else s->bunker_reply_head = reply;
                s->bunker_reply_tail = reply; s->bunker_reply_count++; json = NULL; rc = 0;
                pthread_cond_signal(&s->bunker_reply_cond);
            } else { reply->json = NULL; free(reply->client); for (size_t i = 0; i < reply->n_relays; i++) free(reply->relays[i]); free(reply->relays); free(reply); }
        }
    }
    pthread_mutex_unlock(&s->bunker_mutex);
    if (json) { secure_wipe(json, strlen(json)); free(json); }
    return rc;
}
static int bunker_dispatch_deferred(NostrNip46Session *s, const char *client, const char *cipher, const char *event_id, int64_t created_at, const char *relay) {
    if (!s || !s->request_handler || !is_valid_pubkey_hex_relaxed(client) || strlen(cipher) > 262144) return -1;
    char *plain = NULL;
    if (nostr_nip46_transport_decrypt(s, client, cipher, &plain) || !plain) return -1;
    NostrNip46BunkerRequest *r = calloc(1, sizeof(*r));
    if (!r) { secure_wipe(plain, strlen(plain)); free(plain); return -1; }
    r->refs = 1;
    int rc = nostr_nip46_request_parse(plain, &r->rpc);
    /* The legacy parser accepts object parameters for older consumers. The
     * request-aware wire boundary accepts only NIP-46 string parameters. */
    json_t *root = rc ? NULL : json_loads(plain, JSON_REJECT_DUPLICATES, NULL);
    json_t *params = root ? json_object_get(root, "params") : NULL;
    bool valid_params = json_is_array(params);
    for (size_t i = 0; valid_params && i < json_array_size(params); i++)
        valid_params = json_is_string(json_array_get(params, i));
    json_decref(root);
    secure_wipe(plain, strlen(plain)); free(plain);
    if (rc || !r->rpc.id || !r->rpc.method || strlen(r->rpc.id) > 128 || strlen(r->rpc.method) > 64 || r->rpc.n_params > 16) {
        nostr_nip46_request_free(&r->rpc); free(r); return -1;
    }
    r->session = nostr_nip46_session_ref(s); r->generation = s->bunker_generation;
    r->client = strdup(client); r->event_id = event_id ? strdup(event_id) : NULL;
    r->created_at = created_at; r->relay = relay ? strdup(relay) : NULL;
    if (!r->client || (event_id && !r->event_id)) { nostr_nip46_bunker_request_unref(r); return -1; }
    if (valid_params) s->request_handler(r, s->request_handler_data);
    else nostr_nip46_bunker_request_complete(r, NULL, "invalid_params");
    nostr_nip46_bunker_request_unref(r);
    return 1; /* deferred; never enter the legacy ACL/crypto dispatcher */
}

int nostr_nip46_bunker_reply(NostrNip46Session *s, const NostrNip46Request *req, const char *result_or_json, const char *error_or_null) {
    if (!s || !req || !req->id || s->request_handler) return -1;
    char *json = NULL;
    if (error_or_null) {
        json = nostr_nip46_response_build_err(req->id, error_or_null);
    } else {
        if (!result_or_json) return -1;
        json = nostr_nip46_response_build_ok(req->id, result_or_json);
    }
    if (!json) return -1;
    if (s->last_reply_json) { free(s->last_reply_json); }
    s->last_reply_json = strdup(json); /* keep a copy for tests/introspection */

    /* Publish the response over the relay transport if available.
     * We need the client pubkey to encrypt to. Priority:
     * 1. current_request_client_pubkey (set during handle_cipher)
     * 2. client_pubkey_hex (from nostrconnect:// URI)
     * 3. remote_pubkey_hex (from bunker:// URI) */
    int rc = 0;
    const char *recipient = s->current_request_client_pubkey ? s->current_request_client_pubkey :
                           (s->client_pubkey_hex ? s->client_pubkey_hex : s->remote_pubkey_hex);
    if (s->pool && s->listening && recipient) {
        rc = nip46_publish_response(s, recipient, json, NULL, NULL, 0);
        if (rc != 0 && getenv("NOSTR_DEBUG")) {
            fprintf(stderr, "[nip46] bunker_reply: failed to publish response\n");
        }
    } else if (getenv("NOSTR_DEBUG")) {
        fprintf(stderr, "[nip46] bunker_reply: transport not ready, response stored locally only\n");
    }

    free(json);
    return rc;
}

int nostr_nip46_bunker_handle_cipher(NostrNip46Session *s,
                                     const char *client_pubkey_hex,
                                     const char *ciphertext,
                                     char **out_cipher_reply) {
    if (!s || !client_pubkey_hex || !ciphertext || !out_cipher_reply) return -1;
    *out_cipher_reply = NULL;
    if (s->request_handler)
        return bunker_dispatch_deferred(s, client_pubkey_hex, ciphertext, NULL, (int64_t)time(NULL), NULL);
    if (!s->secret) return -1; /* legacy account secret */

    /* Store client pubkey for response routing (used by bunker_reply if transport is active) */
    if (s->current_request_client_pubkey) {
        free(s->current_request_client_pubkey);
    }
    s->current_request_client_pubkey = strdup(client_pubkey_hex);

    /* 1) Decrypt only with the negotiated session transport. */
    char *plain = NULL;
    if (nostr_nip46_transport_decrypt(
            s, client_pubkey_hex, ciphertext, &plain) != 0 || !plain) {
        if (getenv("NOSTR_DEBUG")) {
            fprintf(stderr, "[nip46] decrypt failed (mode=%s)\n",
                    nostr_nip46_transport_mode_name(s->transport_mode));
        }
        return -1;
    }

    /* 2) Parse request */
    NostrNip46Request req = {0};
    if (nostr_nip46_request_parse(plain, &req) != 0 || !req.id || !req.method) {
        free(plain);
        nostr_nip46_request_free(&req);
        return -1;
    }
    if (getenv("NOSTR_DEBUG")) {
        fprintf(stderr, "[nip46] parsed method: %s, n_params=%zu\n", req.method, req.n_params);
    }

    /* 3) Dispatch */
    char *reply_json = NULL;
    if (strcmp(req.method, "get_public_key") == 0) {
        char *pub = nostr_key_get_public(s->secret);
        if (!pub) { nostr_nip46_request_free(&req); free(plain); return -1; }
        /* Build JSON string token for result: "<hex>" */
        size_t cap = strlen(pub) + 3;
        char *quoted = (char*)malloc(cap);
        if (!quoted) { free(pub); nostr_nip46_request_free(&req); free(plain); return -1; }
        snprintf(quoted, cap, "\"%s\"", pub);
        reply_json = nostr_nip46_response_build_ok(req.id, quoted);
        free(quoted);
        free(pub);
    } else if (strcmp(req.method, "sign_event") == 0) {
        /* enforce ACL: require permission for client */
        if (!acl_has_perm(s, client_pubkey_hex, "sign_event")) {
            reply_json = nostr_nip46_response_build_err(req.id, "forbidden");
        } else {
        if (req.n_params < 1 || !req.params || !req.params[0]) { nostr_nip46_request_free(&req); free(plain); return -1; }
        if (s->cbs.sign_cb) {
            char *signed_event_json = s->cbs.sign_cb(req.params[0], s->cbs.user_data);
            if (!signed_event_json) {
                reply_json = nostr_nip46_response_build_err(req.id, "signing_failed");
            } else {
                reply_json = nostr_nip46_response_build_ok(req.id, signed_event_json);
                free(signed_event_json);
            }
        } else {
            /* Real signing path using libnostr */
            if (!s->secret) { nostr_nip46_request_free(&req); free(plain); return -1; }
            NostrEvent *ev = nostr_event_new();
            if (!ev) { nostr_nip46_request_free(&req); free(plain); return -1; }
            int prc = nostr_event_deserialize(ev, req.params[0]);
            if (prc != 0) {
                nostr_event_free(ev);
                reply_json = nostr_nip46_response_build_err(req.id, "invalid_event_json");
            } else {
                /* Ensure pubkey matches bunker secret */
                char *bunker_pk_x = nostr_key_get_public(s->secret);
                if (!bunker_pk_x) {
                    nostr_event_free(ev);
                    nostr_nip46_request_free(&req); free(plain); return -1;
                }
                nostr_event_set_pubkey(ev, bunker_pk_x);
                free(bunker_pk_x);
                /* sign with secure key */
                nostr_secure_buf sb2 = secure_alloc(32);
                if (!sb2.ptr || parse_sk32(s->secret, (unsigned char*)sb2.ptr) != 0) { if (sb2.ptr) secure_free(&sb2); nostr_event_free(ev); nostr_nip46_request_free(&req); free(plain); return -1; }
                if (nostr_event_sign_secure(ev, &sb2) != 0) {
                    secure_free(&sb2);
                    reply_json = nostr_nip46_response_build_err(req.id, "signing_failed");
                } else {
                    secure_free(&sb2);
                    char *signed_json = nostr_event_serialize(ev);
                    if (!signed_json) {
                        reply_json = nostr_nip46_response_build_err(req.id, "serialize_failed");
                    } else {
                        /* nostrc-zcll.7: NIP-46 spec requires sign_event's
                         * `result` to be a JSON STRING containing the signed
                         * event JSON, not a nested object. Encode via
                         * jansson so `response_build_ok`'s `json_loads`
                         * lands a string in `result`. */
                        json_t *sj = json_string(signed_json);
                        char *sj_enc = sj ? json_dumps(sj, JSON_ENCODE_ANY | JSON_COMPACT) : NULL;
                        if (sj) json_decref(sj);
                        if (!sj_enc) {
                            reply_json = nostr_nip46_response_build_err(req.id, "serialize_failed");
                        } else {
                            reply_json = nostr_nip46_response_build_ok(req.id, sj_enc);
                            free(sj_enc);
                        }
                        free(signed_json);
                    }
                }
                nostr_event_free(ev);
            }
        }
        }
    } else if (strcmp(req.method, "nip44_encrypt") == 0 ||
               strcmp(req.method, "nip44_decrypt") == 0) {
        /* nostrc-pvha: portable-home wrap-seed self-encrypt round-trip.
         *
         * The client asks the bunker to nip44_encrypt / nip44_decrypt
         * against a peer pubkey using the bunker's own private key. For
         * the porthome enrollment path the peer is the account's own
         * pubkey (self-encrypt); the bunker doesn't know that, and
         * doesn't need to — the shape is generic "encrypt/decrypt with
         * my key toward `peer`". No callback is supplied by the
         * standin, so we derive the shared key from `s->secret` +
         * `peer` and use libnostr's nip44 v2 primitives directly.
         *
         * ACL: default-perms include nip44_encrypt / nip44_decrypt (see
         * acl_set_perms below). A client that connected with a narrower
         * perms= list does not gain these methods by accident. */
        int is_enc = (strcmp(req.method, "nip44_encrypt") == 0);
        if (!acl_has_perm(s, client_pubkey_hex, req.method)) {
            reply_json = nostr_nip46_response_build_err(req.id, "forbidden");
        } else if (req.n_params < 2 || !req.params ||
                   !req.params[0] || !req.params[1]) {
            reply_json = nostr_nip46_response_build_err(req.id, "invalid_params");
        } else {
            const char *peer = req.params[0];
            const char *payload = req.params[1];
            unsigned char sk[32] = {0};
            unsigned char pk[32] = {0};
            char *result = NULL;
            int op_rc = -1;
            if (parse_sk32(s->secret, sk) == 0 &&
                parse_peer_xonly32(peer, pk) == 0) {
                if (is_enc) {
                    op_rc = nostr_nip44_encrypt_v2(
                        sk, pk, (const uint8_t *)payload,
                        strlen(payload), &result);
                } else {
                    uint8_t *plain = NULL;
                    size_t plain_len = 0;
                    op_rc = nostr_nip44_decrypt_v2(sk, pk, payload,
                                                   &plain, &plain_len);
                    if (op_rc == 0 && plain) {
                        result = (char *)malloc(plain_len + 1);
                        if (result) {
                            memcpy(result, plain, plain_len);
                            result[plain_len] = '\0';
                        } else {
                            op_rc = -1;
                        }
                        secure_wipe(plain, plain_len);
                        free(plain);
                    } else if (plain) {
                        secure_wipe(plain, plain_len);
                        free(plain);
                    }
                }
            }
            secure_wipe(sk, sizeof(sk));
            secure_wipe(pk, sizeof(pk));
            if (op_rc != 0 || !result) {
                free(result);
                reply_json = nostr_nip46_response_build_err(
                    req.id, is_enc ? "encrypt_failed" : "decrypt_failed");
            } else {
                /* NIP-46 spec: result is a JSON STRING. Encode via
                 * jansson so response_build_ok's json_loads lands a
                 * string in `result`. */
                json_t *js = json_string(result);
                char *js_enc = js ? json_dumps(js, JSON_ENCODE_ANY | JSON_COMPACT)
                                  : NULL;
                if (js) json_decref(js);
                if (!js_enc) {
                    reply_json = nostr_nip46_response_build_err(req.id, "serialize_failed");
                } else {
                    reply_json = nostr_nip46_response_build_ok(req.id, js_enc);
                    free(js_enc);
                }
                /* Wipe plaintext before free — it is either the wrap
                 * seed itself (decrypt) or its base64 wrap (encrypt);
                 * both are as sensitive as the seed. */
                secure_wipe(result, strlen(result));
                free(result);
            }
        }
    } else if (strcmp(req.method, "connect") == 0) {
        /* NIP-46 connect params: [remote_signer_pubkey, secret, permissions]
         * ACL should be set for the CLIENT'S pubkey (from event author), not params[0].
         * params[0] = remote signer pubkey (ignored by bunker, it's our own pubkey)
         * params[1] = optional connect secret
         * params[2] = optional permissions CSV */
        const char *perms = (req.n_params > 2 && req.params && req.params[2]) ? req.params[2] : NULL;
        int allowed = 1;
        if (s->cbs.authorize_cb) {
            /* Pass the CLIENT's pubkey (from event) and requested permissions */
            allowed = s->cbs.authorize_cb(client_pubkey_hex, perms, s->cbs.user_data);
        }
        if (allowed) {
            /* Set ACL for the CLIENT's pubkey with the requested permissions */
            if (is_valid_pubkey_hex_relaxed(client_pubkey_hex)) {
                acl_set_perms(s, client_pubkey_hex, perms);
                if (getenv("NOSTR_DEBUG")) {
                    fprintf(stderr, "[nip46] connect: granted perms '%s' to client %s\n",
                            perms ? perms : "(all)", client_pubkey_hex);
                }
            }
            reply_json = nostr_nip46_response_build_ok(req.id, "\"ack\"");
        } else {
            reply_json = nostr_nip46_response_build_err(req.id, "denied");
        }
    } else {
        reply_json = nostr_nip46_response_build_err(req.id, "method_not_supported");
    }

    /* Save last reply (plaintext) for tests that may introspect it */
    if (s->last_reply_json) { free(s->last_reply_json); s->last_reply_json=NULL; }
    if (reply_json) {
        s->last_reply_json = strdup(reply_json);
    }

    /* 4) Encrypt the reply with the same session-owned mode. */
    char *cipher = NULL;
    int rc = reply_json
                 ? nostr_nip46_transport_encrypt(
                       s, client_pubkey_hex, reply_json, &cipher)
                 : -1;
    if (rc == 0 && cipher) {
        *out_cipher_reply = cipher;
    } else {
        free(cipher);
        rc = -1;
        if (getenv("NOSTR_DEBUG")) {
            fprintf(stderr, "[nip46] encrypt failed (mode=%s)\n",
                    nostr_nip46_transport_mode_name(s->transport_mode));
        }
    }

    /* 5) Cleanup */
    free(reply_json);
    nostr_nip46_request_free(&req);
    free(plain);
    return rc;
}

/* Getters */
static char *dupstr(const char *s){ if(!s) return NULL; size_t n=strlen(s); char *o=(char*)malloc(n+1); if(!o) return NULL; memcpy(o,s,n+1); return o; }
int nostr_nip46_session_get_remote_pubkey(const NostrNip46Session *s, char **out_hex){ if(!s||!out_hex) return -1; *out_hex = dupstr(s->remote_pubkey_hex); return 0; }
int nostr_nip46_session_get_client_pubkey(const NostrNip46Session *s, char **out_hex){ if(!s||!out_hex) return -1; *out_hex = dupstr(s->client_pubkey_hex); return 0; }
int nostr_nip46_session_get_secret(const NostrNip46Session *s, char **out_secret){ if(!s||!out_secret) return -1; *out_secret = dupstr(s->secret); return 0; }
int nostr_nip46_session_get_connect_token(const NostrNip46Session *s, char **out_token){ if(!s||!out_token) return -1; *out_token = dupstr(s->connect_token); return 0; }
int nostr_nip46_session_get_relays(const NostrNip46Session *s, char ***out_relays, size_t *out_n){ if(!s||!out_relays||!out_n) return -1; *out_relays=NULL; *out_n=0; if(!s->relays||s->n_relays==0) return 0; char **arr=(char**)malloc(sizeof(char*)*s->n_relays); if(!arr) return -1; for(size_t i=0;i<s->n_relays;++i){ arr[i]=dupstr(s->relays[i]); if(!arr[i]){ for(size_t j=0;j<i;++j) free(arr[j]); free(arr); return -1; } } *out_relays=arr; *out_n=s->n_relays; return 0; }

int nostr_nip46_session_set_transport_mode(
    NostrNip46Session *s, NostrNip46TransportMode mode) {
    if (!s) return -1;
    if (mode != NOSTR_NIP46_TRANSPORT_NIP44_V2 &&
        mode != NOSTR_NIP46_TRANSPORT_NIP04_LEGACY &&
        mode != NOSTR_NIP46_TRANSPORT_NIP04_AEAD_V2_EXTENSION) {
        return -1;
    }
    /* Strict AEAD-only builds compile the legacy CBC decrypt path out of
     * nip04 entirely; a session negotiated to the legacy transport could
     * encrypt but never decrypt inbound traffic. Refuse the mode up front. */
    if (mode == NOSTR_NIP46_TRANSPORT_NIP04_LEGACY &&
        !nostr_nip04_legacy_decrypt_enabled()) {
        return -1;
    }
    if (s->client_pool_started || s->listening) return -1;
    s->transport_mode = mode;
    return 0;
}

NostrNip46TransportMode nostr_nip46_session_get_transport_mode(
    const NostrNip46Session *s) {
    return s ? s->transport_mode : (NostrNip46TransportMode)0;
}

const char *nostr_nip46_transport_mode_name(NostrNip46TransportMode mode) {
    switch (mode) {
        case NOSTR_NIP46_TRANSPORT_NIP44_V2:
            return "nip44-v2";
        case NOSTR_NIP46_TRANSPORT_NIP04_LEGACY:
            return "nip04-legacy-cbc";
        case NOSTR_NIP46_TRANSPORT_NIP04_AEAD_V2_EXTENSION:
            return "nip04-aead-v2-extension";
        default:
            return "unsupported";
    }
}

/* Set relays on a session directly (takes ownership of the relay strings) */
int nostr_nip46_session_set_relays(NostrNip46Session *s, const char *const *relays, size_t n_relays) {
    if (!s) return -1;
    /* Free existing relays */
    if (s->relays) {
        for (size_t i = 0; i < s->n_relays; i++) free(s->relays[i]);
        free(s->relays);
        s->relays = NULL;
        s->n_relays = 0;
    }
    if (!relays || n_relays == 0) return 0;
    /* Copy relays */
    s->relays = (char **)malloc(n_relays * sizeof(char *));
    if (!s->relays) return -1;
    for (size_t i = 0; i < n_relays; i++) {
        s->relays[i] = dupstr(relays[i]);
        if (!s->relays[i]) {
            for (size_t j = 0; j < i; j++) free(s->relays[j]);
            free(s->relays);
            s->relays = NULL;
            s->n_relays = 0;
            return -1;
        }
    }
    s->n_relays = n_relays;
    fprintf(stderr, "[nip46] set_relays: set %zu relays\n", n_relays);
    return 0;
}

int nostr_nip46_session_take_last_reply_json(NostrNip46Session *s, char **out_json){ if(!s||!out_json) return -1; *out_json=NULL; if(!s->last_reply_json) return 0; *out_json = s->last_reply_json; s->last_reply_json=NULL; return 0; }

/* --- ACL helpers --- */
static int csv_split(const char *csv, char ***out_vec, size_t *out_n){ if(out_vec) *out_vec=NULL; if(out_n) *out_n=0; if(!csv||!*csv||!out_vec) return 0; size_t n=1; for(const char *p=csv; *p; ++p){ if(*p==',') n++; }
    char **vec=(char**)calloc(n, sizeof(char*)); if(!vec) return -1; size_t idx=0; const char *start=csv; for(const char *p=csv; ; ++p){ if(*p==','||*p=='\0'){ size_t len=(size_t)(p-start); char *s=(char*)malloc(len+1); if(!s){ csv_free(vec, idx); return -1; } memcpy(s,start,len); s[len]='\0'; vec[idx++]=s; if(*p=='\0') break; start=p+1; } }
    *out_vec=vec; if(out_n) *out_n=idx; return 0; }
static void csv_free(char **vec, size_t n){ if(!vec) return; for(size_t i=0;i<n;++i) free(vec[i]); free(vec); }
static void acl_set_perms(NostrNip46Session *s, const char *client_pk, const char *perms_csv){
    if(!s||!client_pk) return;
    /* remove existing */
    struct PermEntry **pp=&s->acl_head;
    while(*pp){
        if(strcmp((*pp)->client_pk, client_pk)==0){
            struct PermEntry *old=*pp;
            *pp=old->next;
            if(old->methods) {
                for(size_t i=0;i<old->n_methods;++i) free(old->methods[i]);
                free(old->methods);
            }
            free(old->client_pk);
            free(old);
            break;
        }
        pp=&(*pp)->next;
    }
    struct PermEntry *e=(struct PermEntry*)calloc(1,sizeof(*e));
    if(!e) return;
    e->client_pk=strdup(client_pk);
    if(perms_csv && *perms_csv){
        /* Client requested specific permissions */
        if(csv_split(perms_csv, &e->methods, &e->n_methods)!=0){
            e->methods=NULL;
            e->n_methods=0;
        }
    } else {
        /* No permissions specified - grant standard NIP-46 methods as default.
         * This matches behavior of most bunker implementations. */
        static const char *default_perms[] = {
            "sign_event", "get_public_key", "nip04_encrypt", "nip04_decrypt",
            "nip44_encrypt", "nip44_decrypt"
        };
        size_t n_default = sizeof(default_perms)/sizeof(default_perms[0]);
        e->methods = (char**)malloc(n_default * sizeof(char*));
        if(e->methods){
            e->n_methods = n_default;
            for(size_t i=0;i<n_default;++i){
                e->methods[i] = strdup(default_perms[i]);
            }
        }
    }
    e->next=s->acl_head;
    s->acl_head=e;
}
/* nostrc-zcll.7 final acceptance: NIP-46 URI perms carry method[:qualifier]
 * tokens (e.g. `sign_event:1` grants sign_event for kind 1). The stored ACL
 * token therefore does not always equal the bare method name a caller
 * passes to `acl_has_perm`; a strict strcmp mistakenly denies every
 * qualified grant. Match against the leading `method` prefix — the entry
 * grants at least that method — and continue treating an unqualified stored
 * token as an exact match. */
static int acl_has_perm(const NostrNip46Session *s, const char *client_pk, const char *method){
    if(!s||!client_pk||!method) return 0;
    size_t method_len = strlen(method);
    for(const struct PermEntry *it=s->acl_head; it; it=it->next){
        if(it->client_pk && strcmp(it->client_pk, client_pk)==0){
            if(it->n_methods==0) return 0;
            for(size_t i=0;i<it->n_methods;++i){
                const char *stored = it->methods[i];
                if(!stored) continue;
                if(strcmp(stored, method)==0) return 1;
                if(strncmp(stored, method, method_len)==0 &&
                   stored[method_len] == ':') return 1;
            }
            return 0;
        }
    }
    return 0;
}

/* ==========================================================================
 * nostrc-z1fb Phase 1: nostrconnect:// client-initiated QR login
 * ========================================================================== */

/* Constant-time equality on NUL-terminated strings. Returns 1 if equal, 0
 * otherwise. Length is compared first (leaks only the length equality
 * decision, not any content), then bytes are XORed into an accumulator.
 * Callers use this on the pairing secret which is public-length-safe. */
static int nip46_ct_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    size_t la = strlen(a), lb = strlen(b);
    if (la != lb) return 0;
    unsigned char diff = 0;
    for (size_t i = 0; i < la; ++i) diff |= (unsigned char)(a[i] ^ b[i]);
    return diff == 0;
}

/* Try to deliver an inbound plaintext NIP-46 message to the connect waiter.
 * Accepts both interop shapes:
 *   {"id":"…","method":"connect","params":[<client_pk>,<secret>,<perms>]}
 *   {"id":"…","result":"<secret>"}
 * On secret match (constant-time): sets session->remote_pubkey_hex from the
 * event author, signals the waiter with a heap copy of the signer pubkey,
 * and marks the waiter consumed. Wrong secret is silently dropped so
 * timing/logging never reveals whether a probe hit the right session. */
static int nip46_try_deliver_unsolicited_connect(NostrNip46Session *s,
                                                 const char *sender_pubkey_hex,
                                                 const char *plaintext_json) {
    if (!s || !sender_pubkey_hex || !plaintext_json) return 0;
    if (!nostr_json_is_valid(plaintext_json)) return 0;

    /* Extract the candidate secret. Prefer the request shape's params[1]. */
    char *candidate = NULL;
    NostrNip46Request req = {0};
    int is_connect_request = 0;
    if (nostr_nip46_request_parse(plaintext_json, &req) == 0 &&
        req.method && strcmp(req.method, "connect") == 0) {
        is_connect_request = 1;
        /* NIP-46 spec: params = [remote_signer_pubkey, secret, perms].
         * Some signers omit remote_signer_pubkey and start with secret. */
        if (req.n_params >= 2 && req.params[1])
            candidate = strdup(req.params[1]);
        else if (req.n_params >= 1 && req.params[0])
            candidate = strdup(req.params[0]);
    }
    nostr_nip46_request_free(&req);

    if (!candidate) {
        /* Fallback: response-shape {"id":…,"result":"<secret>"}. */
        NostrNip46Response resp = {0};
        if (nostr_nip46_response_parse(plaintext_json, &resp) == 0 &&
            resp.result && !resp.error) {
            candidate = strdup(resp.result);
        }
        nostr_nip46_response_free(&resp);
    }

    if (!candidate) return 0;

    pthread_mutex_lock(&s->pending_mutex);
    ConnectWaiter *w = s->connect_waiter;
    if (!w || w->consumed || !w->expected_secret) {
        pthread_mutex_unlock(&s->pending_mutex);
        memset(candidate, 0, strlen(candidate));
        free(candidate);
        return 0;
    }
    int match = nip46_ct_streq(candidate, w->expected_secret);
    memset(candidate, 0, strlen(candidate));
    free(candidate);
    if (!match) {
        pthread_mutex_unlock(&s->pending_mutex);
        fprintf(stderr, "[nip46] await_connect: wrong-secret event dropped (still waiting)\n");
        /* Consumed = we recognised it as ours to inspect (dropped either way);
         * returning 1 tells the callback not to fall through to a stale
         * response path. But since there is no such path (the callback just
         * frees), returning 0 is equivalent. Keep it explicit: 1. */
        return 1;
    }
    /* Match — record signer pubkey and signal. */
    w->consumed = 1;
    /* Wipe expected_secret NOW so a leak of the session between match and
     * cleanup cannot re-expose the pairing token. */
    memset(w->expected_secret, 0, strlen(w->expected_secret));
    free(w->expected_secret);
    w->expected_secret = NULL;

    char *signer_copy = strdup(sender_pubkey_hex);
    /* remote_pubkey_hex is only set here; pins subsequent responses via the
     * existing sender-check in nip46_persistent_client_cb. */
    if (s->remote_pubkey_hex) free(s->remote_pubkey_hex);
    s->remote_pubkey_hex = strdup(sender_pubkey_hex);
    if (!signer_copy) {
        /* Best-effort: still wake the waiter with a NULL so it can fail cleanly. */
        go_channel_try_send(w->chan, NULL);
    } else {
        if (go_channel_try_send(w->chan, signer_copy) != 0) {
            /* Channel full or closed — the waiter already gave up. */
            free(signer_copy);
        }
    }
    pthread_mutex_unlock(&s->pending_mutex);
    fprintf(stderr, "[nip46] await_connect: matched, signer=%s\n", sender_pubkey_hex);
    return 1;
}

/* Test-only ingest: bypasses relay pool / crypto, invokes the same dispatch. */
int nostr_nip46_client_test_ingest_plaintext(NostrNip46Session *s,
                                             const char *sender_pubkey_hex,
                                             const char *plaintext_json) {
    if (!s || !sender_pubkey_hex || !plaintext_json) return -1;
    if (!nostr_json_is_valid(plaintext_json)) return -1;

    /* First: extract id and try pending-request delivery (same order as the
     * real callback). Duplicate the payload so ownership matches the real
     * path (delivery consumes the pointer on success). */
    char *resp_id = NULL;
    if (nostr_json_get_string(plaintext_json, "id", &resp_id) == 0 && resp_id) {
        char *dup_for_pending = strdup(plaintext_json);
        if (dup_for_pending) {
            if (pending_request_deliver(s, resp_id, dup_for_pending)) {
                free(resp_id);
                return 0;
            }
            free(dup_for_pending);
        }
    }
    free(resp_id);
    return nip46_try_deliver_unsolicited_connect(s, sender_pubkey_hex, plaintext_json)
               ? 1 : 0;
}

static int nip46_bytes_to_hex(const unsigned char *in, size_t n, char *out_hex_2n_plus_1) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        out_hex_2n_plus_1[2*i]   = hex[(in[i] >> 4) & 0xF];
        out_hex_2n_plus_1[2*i+1] = hex[in[i] & 0xF];
    }
    out_hex_2n_plus_1[2*n] = '\0';
    return 0;
}

int nostr_nip46_client_new_qr_session(NostrNip46Session *s,
                                      const char *const *relays,
                                      size_t n_relays,
                                      const char *perms_csv,
                                      const char *name,
                                      char **out_uri) {
    if (!s || !relays || !n_relays || !out_uri) return -1;
    *out_uri = NULL;

    /* 1) Ephemeral client keypair. */
    char *priv_hex = nostr_key_generate_private();
    if (!priv_hex) return -1;
    char *pub_hex = nostr_key_get_public(priv_hex);
    if (!pub_hex) { memset(priv_hex, 0, strlen(priv_hex)); free(priv_hex); return -1; }

    /* 2) 16-byte pairing secret. */
    unsigned char sec_bytes[16];
    if (RAND_bytes(sec_bytes, sizeof(sec_bytes)) != 1) {
        memset(priv_hex, 0, strlen(priv_hex)); free(priv_hex); free(pub_hex);
        return -1;
    }
    char sec_hex[33];
    nip46_bytes_to_hex(sec_bytes, sizeof(sec_bytes), sec_hex);
    memset(sec_bytes, 0, sizeof(sec_bytes));

    /* 3) Duplicate relays into the session. */
    char **relay_dup = (char **)calloc(n_relays, sizeof(char *));
    if (!relay_dup) {
        memset(priv_hex, 0, strlen(priv_hex)); free(priv_hex); free(pub_hex);
        memset(sec_hex, 0, sizeof(sec_hex));
        return -1;
    }
    for (size_t i = 0; i < n_relays; ++i) {
        if (!relays[i]) { relay_dup[i] = NULL; continue; }
        relay_dup[i] = strdup(relays[i]);
        if (!relay_dup[i]) {
            for (size_t j = 0; j < i; ++j) free(relay_dup[j]);
            free(relay_dup);
            memset(priv_hex, 0, strlen(priv_hex)); free(priv_hex); free(pub_hex);
            memset(sec_hex, 0, sizeof(sec_hex));
            return -1;
        }
    }

    /* 4) Build URI FIRST (so any failure leaves the session untouched). */
    NostrNip46ConnectURI in = {0};
    in.client_pubkey_hex = pub_hex;
    in.relays = relay_dup;
    in.n_relays = n_relays;
    in.secret = sec_hex;
    in.perms_csv = (char *)perms_csv;
    in.name = (char *)name;
    char *uri = NULL;
    if (nostr_nip46_uri_build_connect(&in, &uri) != 0 || !uri) {
        for (size_t i = 0; i < n_relays; ++i) free(relay_dup[i]);
        free(relay_dup);
        memset(priv_hex, 0, strlen(priv_hex)); free(priv_hex); free(pub_hex);
        memset(sec_hex, 0, sizeof(sec_hex));
        return -1;
    }

    /* 5) Adopt into the session (replace anything previously set). */
    if (s->secret) { secure_wipe(s->secret, strlen(s->secret)); free(s->secret); }
    s->secret = priv_hex;
    if (s->client_pubkey_hex) free(s->client_pubkey_hex);
    s->client_pubkey_hex = pub_hex;
    if (s->connect_token) { secure_wipe(s->connect_token, strlen(s->connect_token)); free(s->connect_token); }
    s->connect_token = strdup(sec_hex);
    memset(sec_hex, 0, sizeof(sec_hex));
    if (s->relays) {
        for (size_t i = 0; i < s->n_relays; ++i) free(s->relays[i]);
        free(s->relays);
    }
    s->relays = relay_dup;
    s->n_relays = n_relays;

    if (!s->connect_token) {
        /* strdup failure on the token — undo. */
        memset(uri, 0, strlen(uri)); free(uri);
        return -1;
    }
    *out_uri = uri;
    return 0;
}

int nostr_nip46_client_await_connect(NostrNip46Session *s,
                                     const char *expected_secret,
                                     uint32_t timeout_ms,
                                     char **out_signer_pubkey_hex) {
    if (!s || !expected_secret || !*expected_secret || !out_signer_pubkey_hex)
        return -1;
    *out_signer_pubkey_hex = NULL;

    /* Arm the waiter. Refuse a second concurrent wait: the design mints
     * a fresh URI + waiter per attempt and the previous waiter must be
     * consumed / timed-out before the next one arms. */
    ConnectWaiter *w = (ConnectWaiter *)calloc(1, sizeof(*w));
    if (!w) return -1;
    w->expected_secret = strdup(expected_secret);
    w->chan = go_channel_create(1);
    if (!w->expected_secret || !w->chan) {
        if (w->expected_secret) { memset(w->expected_secret, 0, strlen(w->expected_secret)); free(w->expected_secret); }
        if (w->chan) go_channel_free(w->chan);
        free(w);
        return -1;
    }

    pthread_mutex_lock(&s->pending_mutex);
    if (s->connect_waiter) {
        pthread_mutex_unlock(&s->pending_mutex);
        fprintf(stderr, "[nip46] await_connect: waiter already armed\n");
        memset(w->expected_secret, 0, strlen(w->expected_secret));
        free(w->expected_secret);
        go_channel_free(w->chan);
        free(w);
        return -1;
    }
    s->connect_waiter = w;
    pthread_mutex_unlock(&s->pending_mutex);

    /* Wait with the caller-supplied timeout. */
    void *recv_buf = NULL;
    GoSelectCase cases[1];
    cases[0].op = GO_SELECT_RECEIVE;
    cases[0].chan = w->chan;
    cases[0].recv_buf = &recv_buf;
    GoSelectResult sel = go_select_timeout(cases, 1, timeout_ms);

    /* Detach the waiter under the same lock so the dispatch cannot signal
     * after we return. */
    pthread_mutex_lock(&s->pending_mutex);
    s->connect_waiter = NULL;
    int consumed = w->consumed;
    pthread_mutex_unlock(&s->pending_mutex);

    int rc = -1;
    if (sel.selected_case == 0 && sel.ok && recv_buf) {
        *out_signer_pubkey_hex = (char *)recv_buf;
        recv_buf = NULL;
        rc = 0;
    } else if (consumed) {
        /* Match happened but channel returned nothing (allocation failure). */
        rc = -1;
    } else {
        fprintf(stderr, "[nip46] await_connect: timed out after %u ms\n", timeout_ms);
        rc = -1;
    }

    /* Cleanup waiter. Any late signal that raced with the detach lands in
     * a closed channel; drain it. */
    if (w->expected_secret) {
        memset(w->expected_secret, 0, strlen(w->expected_secret));
        free(w->expected_secret);
    }
    if (w->chan) {
        go_channel_close(w->chan);
        void *late = NULL;
        if (go_channel_try_receive(w->chan, &late) == 0) free(late);
        go_channel_free(w->chan);
    }
    free(w);
    return rc;
}

/* ==========================================================================
 * nostrc-z1fb Phase 1: bunker consumes a nostrconnect:// URI
 * ========================================================================== */

int nostr_nip46_bunker_connect_to_client(NostrNip46Session *s,
                                         const char *nostrconnect_uri) {
    if (!s || !nostrconnect_uri) return -1;
    if (strncmp(nostrconnect_uri, "nostrconnect://", 15) != 0) return -1;

    NostrNip46ConnectURI u = {0};
    if (nostr_nip46_uri_parse_connect(nostrconnect_uri, &u) != 0) return -1;
    if (!u.client_pubkey_hex || !u.n_relays || !u.secret) {
        nostr_nip46_uri_connect_free(&u);
        return -1;
    }

    /* Ensure bunker has a signing key. If the caller has not supplied one
     * via set_secret / an existing session, mint a fresh identity. */
    if (!nip46_transport_secret_hex(s)) {
        if (s->request_handler) { nostr_nip46_uri_connect_free(&u); return -1; }
        char *sk = nostr_key_generate_private();
        if (!sk) { nostr_nip46_uri_connect_free(&u); return -1; }
        s->secret = sk;
    }
    if (!s->bunker_secret_hex) {
        s->bunker_secret_hex = strdup(s->secret);
        if (!s->bunker_secret_hex) { nostr_nip46_uri_connect_free(&u); return -1; }
    }
    if (!s->bunker_pubkey_hex) {
        s->bunker_pubkey_hex = nostr_key_get_public(s->bunker_secret_hex);
        if (!s->bunker_pubkey_hex) { nostr_nip46_uri_connect_free(&u); return -1; }
    }

    /* Grant ACL for the client so subsequent sign_event/get_public_key from
     * this client are honoured. */
    if (!s->request_handler && is_valid_pubkey_hex_relaxed(u.client_pubkey_hex)) {
        acl_set_perms(s, u.client_pubkey_hex, u.perms_csv);
    }

    /* Bring up the relay transport if not already listening. */
    if (!s->listening) {
        int rc = nostr_nip46_bunker_listen(s, (const char *const *)u.relays, u.n_relays);
        if (rc != 0) { nostr_nip46_uri_connect_free(&u); return -1; }
    }

    /* Wait briefly for at least one pool relay to complete its WebSocket
     * handshake before publishing. `nostr_relay_is_connected` returns true
     * as soon as `wsi != NULL` — set synchronously by
     * lws_client_connect_via_info before the HTTP upgrade completes — so
     * publishing on it can enqueue an EVENT into a socket the relay never
     * acknowledged, and the caller sees a "success" that produced nothing.
     * `nostr_relay_is_established` waits for the actual handshake. Cap at
     * 3 s so a permanently broken relay does not stall the caller. Bounded
     * backoff, not a polling interval. (nostrc-fix-nip46-await-dispatch) */
    if (s->pool) {
        int64_t start_ms = nip46_now_ms();
        while (nip46_now_ms() - start_ms < 3000) {
            int any_up = 0;
            pthread_mutex_lock(&s->pool->pool_mutex);
            for (size_t i = 0; i < s->pool->relay_count; i++) {
                if (s->pool->relays[i] &&
                    nostr_relay_is_established(s->pool->relays[i])) {
                    any_up = 1;
                    break;
                }
            }
            pthread_mutex_unlock(&s->pool->pool_mutex);
            if (any_up) break;
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 50 * 1000000L };
            nanosleep(&ts, NULL);
        }
    }

    /* Build the connect request event: params = [client_pk, secret, perms]. */
    char *req_id = nostr_nip46_request_id_generate();
    if (!req_id) { nostr_nip46_uri_connect_free(&u); return -1; }
    const char *params[3];
    size_t n_params = 0;
    params[n_params++] = u.client_pubkey_hex;
    params[n_params++] = u.secret;
    if (u.perms_csv && *u.perms_csv) params[n_params++] = u.perms_csv;

    char *req_json = nostr_nip46_request_build(req_id, "connect", params, n_params);
    free(req_id);
    if (!req_json) { nostr_nip46_uri_connect_free(&u); return -1; }

    int rc = nip46_publish_response(s, u.client_pubkey_hex, req_json, NULL, (const char *const *)u.relays, u.n_relays);
    /* nip46_publish_response encrypts + signs + publishes; the "response"
     * naming is historical — the transport is the same for signer-initiated
     * connect requests. */
    secure_wipe(req_json, strlen(req_json));
    free(req_json);
    nostr_nip46_uri_connect_free(&u);
    return rc;
}
