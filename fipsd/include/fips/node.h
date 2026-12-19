#ifndef FIPS_NODE_H
#define FIPS_NODE_H
/* libfipsnode: an embedded FIPS node (nostrc-n64iq.7/.8).
 *
 * A FIPS mesh node that runs inside the host's process with no daemon, no TUN
 * device and no privilege. It is built from the same sources as fipsd (the
 * node, its transports, the Nostr rendezvous and mDNS when configured), with
 * the IPv6 shim on an in-process packet pipe and a userspace TCP stack behind
 * it. Streams are ordinary connected SOCK_STREAM descriptors carrying TCP over
 * the node's fd00::/8 address, so they interoperate with TUN-mode fipsd peers
 * and a host can hand them to OpenSSL's SSL_set_fd() unchanged.
 *
 * Link with pkg-config: `pkg-config --cflags --libs libfipsnode` (shared) or
 * `pkg-config --cflags --libs libfipsnode-static` (static archive; it defines
 * FIPS_NODE_STATIC).
 *
 * Conventions
 *   - Handles are opaque. Structures the library fills (fips_node_status,
 *     fips_peer_status, fips_event, fips_lan_snapshot) are fixed-size: later versions only give
 *     meaning to their reserved space, so their size never changes.
 *   - Every function that can fail returns 0 or a positive errno value (as
 *     pthreads does); it does not rely on the caller's errno. Results come
 *     back through out-parameters, which are left untouched on failure unless
 *     documented otherwise.
 *   - Strings are NUL-terminated UTF-8; npubs are NIP-19 bech32 public keys
 *     ("npub1..."), at most FIPS_NPUB_MAX bytes including the NUL.
 *
 * Process model
 *   One node per process at a time: the fiber scheduler and the userspace TCP
 *   stack are process-wide. fips_node_create() fails with EBUSY while another
 *   node exists; once that one is destroyed a new one may be created. A node
 *   starts at most once; to run again, destroy it and create a new one.
 *   The library runs the node on threads it owns: a runtime thread created by
 *   fips_node_start() and the fiber scheduler's workers, which it starts from
 *   that thread with every asynchronous signal blocked (POSIX), so the host's
 *   signal handling is unaffected. It installs no signal handlers, does not
 *   modify the environment, and ignores fipsd's FIPSD_WORKERS/GOF_NWORKERS
 *   variables. The scheduler and the stack are private to the library (their
 *   symbols are not exported), so a host that uses libgo itself runs its own,
 *   unaffected by the node's start and stop.
 *
 * Embedding rules
 *   No TUN, no control or native API socket, no DNS responder, no privilege
 *   drop, no umask change, no configuration reload. The library writes no files. It logs only
 *   through the host's callback (none: logging is discarded) and ignores the
 *   configuration's log file. It reads files only under the host's state
 *   directory (fips_node_config_set_state_dir): the peer ACL files peers.allow,
 *   peers.deny and hosts.
 *
 * Thread safety
 *   Every function may be called from any thread, except that
 *   fips_node_destroy() and fips_listener_close() must not race other calls on
 *   the same handle (other than the documented wake-up of a blocked
 *   fips_stream_accept()), and no function may be called from the log
 *   callback. A fips_node_config is not synchronised: build it on one thread. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  if defined(FIPS_NODE_BUILDING)
#    define FIPS_NODE_API __declspec(dllexport)
#  elif defined(FIPS_NODE_STATIC)
#    define FIPS_NODE_API
#  else
#    define FIPS_NODE_API __declspec(dllimport)
#  endif
#elif defined(__GNUC__) || defined(__clang__)
#  define FIPS_NODE_API __attribute__((visibility("default")))
#else
#  define FIPS_NODE_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* The interface version this header describes. It increases whenever a
 * function or a meaning is added; fips_node_abi_version() reports the
 * library's. A library serves every header with a version up to its own.
 *   2: FIPS_EVENT_STATE; RUNNING and DEGRADED follow the node while it runs.
 *   3: fips_node_peer_add and fips_node_peer_remove (runtime peers).
 *   4: fips_node_peer_connect (a dial to a peer at a given address).
 *   5: the Nostr rendezvous's health: fips_node_status.rendezvous and its
 *      relay counts, FIPS_EVENT_RENDEZVOUS, DEGRADED once the rendezvous has
 *      failed, and ENETDOWN from fips_node_peer_add on a failed one.
 *   6: LAN snapshot, LAN_CHANGED event and report-only browser mode. */
#define FIPS_NODE_ABI_VERSION 6u
FIPS_NODE_API unsigned fips_node_abi_version(void);
/* The library's release, e.g. "0.1.1". */
FIPS_NODE_API const char *fips_node_version(void);

#define FIPS_NPUB_MAX 64u

/* A stream or wake-up descriptor: an int on POSIX, a SOCKET on Windows. */
#if defined(_WIN32)
typedef uintptr_t fips_socket_t;
#  define FIPS_INVALID_SOCKET (~(fips_socket_t)0)
#else
typedef int fips_socket_t;
#  define FIPS_INVALID_SOCKET (-1)
#endif

typedef struct fips_node fips_node;
typedef struct fips_node_config fips_node_config;
typedef struct fips_listener fips_listener;

/* ---- configuration ---------------------------------------------------- */

typedef enum fips_log_level {
    FIPS_LOG_ERROR = 0,
    FIPS_LOG_WARN = 1,
    FIPS_LOG_INFO = 2,
    FIPS_LOG_DEBUG = 3,
    FIPS_LOG_TRACE = 4
} fips_log_level;
/* One record: `module` names the subsystem ("node", "udp", "ustack", ...),
 * `message` is the text without a timestamp or newline. Called from the
 * library's threads, one record at a time; keep it short and do not call into
 * the library from it. */
typedef void (*fips_log_fn)(void *ctx, fips_log_level level, const char *module, const char *message);

/* ENOMEM, EINVAL (NULL). */
FIPS_NODE_API int fips_node_config_new(fips_node_config **out);
/* Wipes the secret key it may hold. NULL is a no-op. */
FIPS_NODE_API void fips_node_config_free(fips_node_config *config);
/* The node configuration in fipsd's YAML: node.identity, transports, peers,
 * node.rendezvous (nostr, lan), node.buffers and so on. Copied; `len` 0 means
 * strlen(yaml). The tun, dns, node.control and node.native_api sections and
 * node.log_file are ignored. Parsed by fips_node_create(). EINVAL (NULL), ENOMEM. */
FIPS_NODE_API int fips_node_config_set_yaml(fips_node_config *config, const char *yaml, size_t len);
/* The node's identity as a 32-byte secp256k1 secret key; overrides
 * node.identity.nsec in the YAML. Copied, and wiped on free. Without a key
 * and without node.identity.nsec the node gets a fresh ephemeral identity at
 * start. EINVAL (NULL). */
FIPS_NODE_API int fips_node_config_set_secret_key(fips_node_config *config, const uint8_t key[32]);
/* The only directory the library reads files from (see "Embedding rules").
 * NULL (the default): none, and no peer ACL applies. Copied. EINVAL, ENOMEM. */
FIPS_NODE_API int fips_node_config_set_state_dir(fips_node_config *config, const char *path);
/* Log records up to `max_level` go to `fn` (NULL: discarded, the default).
 * EINVAL (NULL config, level out of range). */
FIPS_NODE_API int fips_node_config_set_log(fips_node_config *config, fips_log_fn fn, void *ctx,
                                           fips_log_level max_level);
/* Fiber scheduler workers; 0 (the default): the number of online CPUs. Only
 * the first scheduler start in a process sizes it. EINVAL (negative or above
 * 64). */
FIPS_NODE_API int fips_node_config_set_workers(fips_node_config *config, int workers);
/* The graceful stop's bounds in milliseconds (0: the default):
 *   quiesce_ms: how long fips_node_stop() waits for the streams' data in
 *     flight to be delivered and acknowledged before resetting what remains
 *     (default 5000);
 *   grace_ms: how long it then waits for the node's own fibers to finish
 *     (default 5000). EINVAL (NULL). */
FIPS_NODE_API int fips_node_config_set_stop_bounds(fips_node_config *config, unsigned quiesce_ms,
                                                   unsigned grace_ms);

/* Enable an mDNS-only browser instead of a mesh node (default false).
 * Browses even without a UDP transport and never advertises or dials. No
 * FIPS identity, state directory, responder, transport, STUN, Nostr actor
 * or TCP stack is opened. From YAML only the LAN service type and scope
 * (including its existing Nostr app fallback) are used; LAN is enabled
 * regardless of lan.enabled. Peer and stream operations that require a mesh
 * return ENOTSUP. Create returns ENOTSUP where mDNS is not implemented.
 * EINVAL for a NULL configuration. */
FIPS_NODE_API int fips_node_config_set_lan_report_only(fips_node_config *config, bool enabled);

/* ---- lifecycle -------------------------------------------------------- */

/* Builds a node from `config` (which the caller still owns and may free
 * afterwards). The configuration is parsed and validated here; on EINVAL a
 * description goes into `error` when `error_len` is not 0. Errors: EINVAL (no
 * configuration, invalid YAML or values), EBUSY (another node exists in this
 * process), ENOMEM, EIO (a node piece could not be built; see the log). */
FIPS_NODE_API int fips_node_create(const fips_node_config *config, fips_node **out,
                                   char *error, size_t error_len);
/* Starts the node and returns once it runs (its identity is loaded, the
 * transports are bound or failed, configured peers are being dialled) or its
 * start failed. In report-only mode waits for mDNS socket startup, not for
 * any particular interface or advert. Errors: EALREADY (started before), EIO (start-up failed: the
 * node is FAILED; see the log), EAGAIN or ENOMEM (no runtime thread). */
FIPS_NODE_API int fips_node_start(fips_node *node);

#define FIPS_NODE_STOP_GRACEFUL 0u   /* quiesce streams, then disconnect from peers */
#define FIPS_NODE_STOP_IMMEDIATE 1u  /* reset streams and stop at once */
/* Stops a running node and joins its runtime thread. Afterwards every stream
 * descriptor the library gave out reads end of stream (writes fail with
 * EPIPE); the host still closes them. A node that is not running is left as
 * it is (0). Not from the library's own threads (the log callback). EINVAL. */
FIPS_NODE_API int fips_node_stop(fips_node *node, unsigned flags);
/* Stops the node gracefully if it runs, closes its listeners and the event
 * descriptor and frees everything. NULL is a no-op. */
FIPS_NODE_API void fips_node_destroy(fips_node *node);

/* ---- status ----------------------------------------------------------- */

typedef enum fips_node_state {
    FIPS_NODE_CREATED = 0,
    FIPS_NODE_STARTING = 1,
    /* While the node runs it moves between these two as its pieces come and
     * go (a transport binds, or loses its interface); each change is a
     * FIPS_EVENT_STATE. */
    FIPS_NODE_RUNNING = 2,    /* every configured piece is up */
    /* running without one or more configured pieces: a transport, or (ABI 5)
     * the Nostr rendezvous once it has failed (FIPS_RENDEZVOUS_FAILED) */
    FIPS_NODE_DEGRADED = 3,
    FIPS_NODE_STOPPING = 4,
    FIPS_NODE_STOPPED = 5,
    FIPS_NODE_FAILED = 6      /* start-up failed */
} fips_node_state;

/* The Nostr rendezvous (node.rendezvous.nostr) as the node sees it (ABI 5).
 *
 * Relays it requires. A relay is used only once its NIP-11 document (fetched
 * over http(s) from the relay's URL) shows it can serve the rendezvous:
 * supported_nips lists 1 and 40; when limitation.auth_required is set it
 * lists 42 too (the node answers AUTH with its own key); no
 * limitation.payment_required and no limitation.min_pow_difficulty; and,
 * when stated, limitation.max_filters at least 1 and
 * limitation.max_subscriptions at least the subscriptions the node keeps
 * open on it at once: 1 on a signal relay (dm_relays), 2 on an advert relay
 * (advert_relays: the advert subscription and a one-result refetch), 3 on a
 * relay that is both. A relay whose document cannot be fetched is re-tried
 * and not used meanwhile; one whose document refuses it is not used for the
 * node's run. A usable relay must also keep NIP-01 semantics: store the
 * addressable advert (kind 37195, the newest per author and d tag), deliver
 * the ephemeral traversal signal (kind 21059) without storing it, honour
 * NIP-40 expiration, and answer every EVENT with OK and every REQ with EOSE
 * or CLOSED. */
typedef enum fips_rendezvous_state {
    FIPS_RENDEZVOUS_NONE = 0,       /* the node has no Nostr rendezvous */
    /* No relay is live yet or now, and one may become so: its NIP-11
     * document is being fetched (or fetched again after a failure), it is
     * connecting or reconnecting, or a subscription awaits EOSE. Also the
     * state before the node starts and after it stops. */
    FIPS_RENDEZVOUS_CONNECTING = 1,
    /* Live: an advert relay and a signal relay (one relay may be both) are
     * connected, every subscription past EOSE. Runtime peers' adverts are
     * followed and their offers answered. */
    FIPS_RENDEZVOUS_UP = 2,
    /* Not for this run of the node: no configured relay is usable (every
     * NIP-11 document fetched refuses it), or the rendezvous could not
     * start or stopped on an error (see the log). The node is DEGRADED;
     * fips_node_peer_add fails with ENETDOWN. */
    FIPS_RENDEZVOUS_FAILED = 3
} fips_rendezvous_state;

typedef struct fips_node_status {
    fips_node_state state;
    /* The node's identity: known from create when the configuration names it
     * (a secret key or node.identity.nsec), otherwise once it runs; until
     * then `npub` is empty and `ipv6` zero. */
    char npub[FIPS_NPUB_MAX];
    uint8_t ipv6[16];          /* its fd00::/8 address */
    uint32_t peers;            /* authenticated direct links to peers */
    uint32_t sessions;         /* established end-to-end sessions */
    uint32_t streams;          /* stream descriptor pairs the stack holds open */
    /* The Nostr rendezvous (ABI 5; all 0 without one). Relays are the
     * configured advert and signal relay URLs, each counted once. */
    uint32_t rendezvous;       /* fips_rendezvous_state */
    uint32_t relays;           /* configured relays */
    uint32_t relays_usable;    /* ... whose NIP-11 document passed (see above) */
    uint32_t relays_live;      /* ... usable, connected, every subscription past EOSE */
    uint32_t advert_published; /* 1: a relay accepted (OK) the node's current advert */
    uint32_t reserved[11];
} fips_node_status;
/* EINVAL (NULL). */
FIPS_NODE_API int fips_node_status_get(fips_node *node, fips_node_status *out);

typedef struct fips_peer_status {
    bool configured;     /* listed under peers: in the configuration */
    bool link_up;        /* an authenticated direct link to it */
    bool link_usable;    /* ... heard from recently (fipsd's connectivity "connected" or "stale") */
    bool session_up;     /* an established end-to-end session (direct or routed) */
    /* Streams to it can flow now: an established session, or a usable direct
     * link (the session then forms on the first packet). */
    bool route_usable;
    uint16_t path_mtu;   /* the path MTU learned toward it; 0: none yet */
    uint8_t ipv6[16];    /* its fd00::/8 address (always filled) */
    uint32_t reserved[16];
} fips_peer_status;
/* The node's current view of `npub`; a peer it knows nothing about reports
 * all false. EINVAL (NULL, or not a valid npub). */
FIPS_NODE_API int fips_node_peer_status(fips_node *node, const char *npub, fips_peer_status *out);

/* ---- runtime peers (ABI 3) -------------------------------------------- */
/* For a host that learns its counterpart's npub only once the node runs and
 * must reach exactly that node over the Nostr rendezvous, without a restart
 * and without node.rendezvous.nostr.policy: open.
 *
 * An added peer is held as a peer listed in the configuration with
 * `via_nostr: true` is: the node follows the peer's advert on the advert
 * relays and dials it as advertised (NAT traversal for a "nat" endpoint),
 * and it answers the peer's traversal offers under every policy,
 * configured_only included. (Policy disabled dials no advert, so there only
 * the peer's own offers connect.) The answering is in effect when the call
 * returns; the dial follows the peer's advert. The resulting link is
 * reported as any other is (FIPS_EVENT_PEER_UP, ...); adding and removing
 * post no event of their own. The peer does not join the configuration
 * (fips_peer_status.configured stays false) and is forgotten with the node.
 * Either call may be made before fips_node_start(). */

/* Adds `npub` as a runtime peer. `flags`: 0 (reserved). Idempotent: adding
 * a peer already added succeeds and changes nothing. Errors: EINVAL (NULL,
 * not a valid npub, the node's own npub, flags not 0), ENOTSUP (the node has
 * no Nostr rendezvous: node.rendezvous.nostr.enabled is false), ENETDOWN
 * (the node is stopping, stopped or failed), ENOSPC (the runtime peers fill
 * node.rendezvous.nostr.advert_cache_max_entries less the configured peers),
 * EAGAIN (the rendezvous's command queue was full; nothing changed),
 * ENOMEM. ABI 5: ENETDOWN also once the rendezvous has failed
 * (FIPS_RENDEZVOUS_FAILED; nothing changed). */
FIPS_NODE_API int fips_node_peer_add(fips_node *node, const char *npub, unsigned flags);
/* Removes the runtime peer `npub`: the node stops answering its traversal
 * offers (in effect when the call returns) and stops following its advert.
 * A link already up stays up, as with upstream's runtime peer-list update
 * (which drops a removed peer's retries and offer admission, not its link),
 * and is not redialled once lost; a traversal already answered runs to its
 * end. A peer also listed in the configuration keeps the configuration's
 * treatment. Idempotent: removing a peer not added succeeds; so does any
 * removal once the node has stopped, or (ABI 5) once its rendezvous has
 * failed (it admits nothing). Errors: EINVAL
 * (NULL, not a valid npub), ENOTSUP (as for add), EAGAIN (the rendezvous's
 * command queue was full; nothing changed), ENOMEM. */
FIPS_NODE_API int fips_node_peer_remove(fips_node *node, const char *npub);

/* ---- connecting to an address (ABI 4) --------------------------------- */
/* For a host that knows where a peer is: dials `npub` at `addr` over
 * `transport`, as fipsd's control `connect` (fipsctl connect) does and as
 * upstream's control connect does. The connection is ephemeral: the peer
 * does not join the configuration or the runtime peers, and a link that
 * fails or is lost later is not redialled. Independent of the Nostr
 * rendezvous (fips_node_peer_add), which it neither needs nor changes.
 *
 * `transport`: the name of one of the node's transport instances, a type
 * ("udp", "tcp", ...: the first of that type), or its numeric id as a
 * string. `addr`: an address in that transport's form ("host:port" for UDP
 * and TCP). `flags`: 0 (reserved).
 *
 * The call returns once the node has decided, without waiting for the
 * handshake; the dial's end is reported as any other link's is
 * (FIPS_EVENT_PEER_UP, or FIPS_EVENT_HANDSHAKE_FAILED). Idempotent: a call
 * for a peer already being dialled or linked dials nothing more. `*outcome`
 * (when not NULL) says what was done: */
typedef enum fips_connect_outcome {
    FIPS_CONNECT_DIALING = 0,        /* a dial started, or one to the peer was already under way;
                                        for a held peer whose link is not live, a dial on the
                                        address beside that link (upstream refreshed: true) */
    FIPS_CONNECT_HELD = 1,           /* the node holds a session with the peer whose link is not
                                        live now, and dialled nothing: the address names no path
                                        (UDP "nat"), or a dial to the peer is already under way */
    FIPS_CONNECT_PEER_LIVE = 2,      /* the peer's link is live: not dialled */
    FIPS_CONNECT_PATH_CANDIDATE = 3  /* live, and with multipath (node.path) the address is new to
                                        the link: held as a path candidate, which the path layer probes */
} fips_connect_outcome;
/* Thread-safe; it waits for the node's dispatcher, so do not call it from the
 * log callback. Errors: EINVAL (NULL, not a valid npub, the node's own npub,
 * an empty transport or address, an address the transport does not take,
 * flags not 0), ENODEV (no transport of that name, type or id), EPERM (the
 * peer is barred after a redial loop; fipsctl acl unbar clears it),
 * ECONNREFUSED (refused by the node's admission: its peer ACL, or its peer or
 * handshake capacity, or the transport could not open the dial), ENETDOWN
 * (the node is not running), ECANCELED (the node stopped meanwhile), EAGAIN
 * (the node's command queue was full; nothing changed), ENOMEM. */
FIPS_NODE_API int fips_node_peer_connect(fips_node *node, const char *npub, const char *transport,
                                         const char *addr, unsigned flags, fips_connect_outcome *outcome);

/* ---- LAN discovery (ABI 6) ------------------------------------------- */
#define FIPS_LAN_SNAPSHOT_VERSION 1u
#define FIPS_LAN_MAX_NODES 64u
#define FIPS_LAN_MAX_ENDPOINTS 4u

typedef struct fips_lan_endpoint {
    uint8_t address[16]; /* network bytes, unused tail zero for IPv4 */
    uint32_t scope_id;  /* IPv6 interface scope (0 for IPv4) */
    uint16_t port;      /* host byte order, UDP */
    uint8_t address_len; /* 4 (IPv4) or 16 (IPv6) */
    uint8_t reserved;
} fips_lan_endpoint;

typedef struct fips_lan_node {
    char npub[FIPS_NPUB_MAX];
    uint32_t endpoint_count;
    uint32_t reserved;
    fips_lan_endpoint endpoints[FIPS_LAN_MAX_ENDPOINTS];
} fips_lan_node;

typedef struct fips_lan_snapshot {
    uint64_t generation; /* per handle, starts at 0; changes with the view */
    uint32_t version;    /* FIPS_LAN_SNAPSHOT_VERSION, written by the library */
    uint32_t node_count;
    fips_lan_node nodes[FIPS_LAN_MAX_NODES];
} fips_lan_snapshot;

/* Copy the latest published mDNS view into caller storage. It can be empty
 * and is bounded (excess nodes/endpoints omitted; order is unspecified).
 * Rows are untrusted hints, not authenticated peers or authorization. Check
 * on-link scope again before dialing and authenticate the exact node key.
 * The caller owns the copy; it stays valid across changes, stop and destroy.
 * Concurrent reads and stop are safe; do not race destroy or share a writable
 * out buffer. 0, EINVAL (NULL), ENOTSUP (LAN unavailable/inactive on a
 * running node), or ENETDOWN (not running); out is untouched on error. */
FIPS_NODE_API int fips_node_lan_snapshot(fips_node *node, fips_lan_snapshot *out);

/* ---- events ----------------------------------------------------------- */

typedef enum fips_event_kind {
    FIPS_EVENT_STARTED = 1,          /* the node runs; value 1 when degraded */
    FIPS_EVENT_STOPPED = 2,          /* the runtime ended; value 0, or EIO when start-up failed */
    FIPS_EVENT_PEER_UP = 3,          /* a direct link to the peer is up */
    FIPS_EVENT_PEER_DOWN = 4,        /* ... is gone */
    FIPS_EVENT_SESSION_UP = 5,       /* an end-to-end session with the peer is established */
    FIPS_EVENT_SESSION_DOWN = 6,     /* ... is gone */
    FIPS_EVENT_PATH_MTU = 7,         /* the path MTU toward the peer is value (0: released) */
    FIPS_EVENT_HANDSHAKE_FAILED = 8, /* a link handshake with the peer failed */
    /* Events were lost (value: how many) because the event queue, or the
     * library's own queue of the node's notices behind it, was full; re-read
     * the status of whatever the host tracks. Queued after the events that
     * did fit, before any later one. */
    FIPS_EVENT_OVERFLOW = 9,
    /* The running node's state changed between FIPS_NODE_RUNNING and
     * FIPS_NODE_DEGRADED; value: the new fips_node_state (ABI 2). */
    FIPS_EVENT_STATE = 10,
    /* The Nostr rendezvous's health changed: its state, or whether the
     * node's advert is published; value: the new fips_rendezvous_state, the
     * rest is in fips_node_status (ABI 5). A change to FAILED comes with
     * FIPS_EVENT_STATE (DEGRADED) when the node was RUNNING. */
    FIPS_EVENT_RENDEZVOUS = 11,
    /* The LAN view changed. Reread it on this event AND on OVERFLOW (ABI 6). */
    FIPS_EVENT_LAN_CHANGED = 12
} fips_event_kind;

typedef struct fips_event {
    fips_event_kind kind;
    uint32_t value;
    /* The peer, for peer events: its npub when the node knows the key behind
     * the address (it does for linked and session peers), else empty; the
     * fd00::/8 address is always filled. Zero for node events. */
    char npub[FIPS_NPUB_MAX];
    uint8_t ipv6[16];
    uint32_t reserved[8];
} fips_event;

/* A descriptor that is readable while events are queued, for poll, epoll,
 * kqueue or a GLib source (on Windows a SOCKET for WSAPoll or
 * WSAEventSelect). Owned by the node and valid until fips_node_destroy();
 * only wait on it (do not read, write or close it). Level-triggered: it stays
 * readable until fips_node_next_event() has taken the last queued event.
 * Valid from create, so a host can watch it before starting. Use one owner
 * to watch the descriptor and drain fips_node_next_event() until EAGAIN. */
FIPS_NODE_API int fips_node_event_fd(fips_node *node, fips_socket_t *out);
/* Takes the oldest queued event without blocking: 0, or EAGAIN when none is
 * queued. Events are hints in order of occurrence; the status functions
 * report the state. */
FIPS_NODE_API int fips_node_next_event(fips_node *node, fips_event *out);

/* ---- streams ---------------------------------------------------------- */
/* TCP over FIPS IPv6 (fd00::/8), byte-identical to a TUN-mode fipsd's, so
 * either end may be a TUN-mode peer. Every descriptor returned is an ordinary
 * connected SOCK_STREAM descriptor (one end of a local stream pair) owned by
 * the caller, not inherited by child processes, usable with read/write/send/
 * recv/poll and SSL_set_fd(). Notes:
 *   - A reset by the peer reads as end of stream (writes fail with EPIPE): a
 *     local pair cannot carry ECONNRESET.
 *   - The library never raises SIGPIPE; the host's own writes on Linux need
 *     MSG_NOSIGNAL or its own SIGPIPE disposition (SO_NOSIGPIPE is set where
 *     it exists).
 *   - On macOS do not block in recv() under SO_RCVTIMEO on these descriptors:
 *     the kernel can miss an end of stream signalled while the call goes to
 *     sleep and keep it asleep for the whole timeout (reproduced on macOS 27
 *     with a bare socketpair). Wait in poll()/kqueue, or block without a
 *     timeout.
 *   - Closing the descriptor closes the connection (FIN after the bytes
 *     written); a graceful fips_node_stop() delivers what was written first.
 *   - timeout_ms 0 waits without a bound of its own (TCP's SYN retries, or
 *     the node's stop, end it). */

/* Connects to `port` on the node `npub`. The node learns the peer's key for
 * the session; the peer need not be configured when the mesh can route to
 * it. Errors: EINVAL, ENETDOWN (the node is not running), ECONNREFUSED
 * (nothing listens there), ETIMEDOUT, EHOSTUNREACH, ECANCELED (the node
 * stopped meanwhile), EAGAIN (the node's command queue was full), ENOMEM. */
FIPS_NODE_API int fips_stream_connect(fips_node *node, const char *npub, uint16_t port,
                                      unsigned timeout_ms, fips_socket_t *out);
/* Listens on `port` (0: an ephemeral port) of the node's address. Errors:
 * EINVAL, ENETDOWN (not running), EADDRINUSE, ECANCELED, ENOMEM. */
FIPS_NODE_API int fips_stream_listen(fips_node *node, uint16_t port, fips_listener **out);
/* The port listened on; 0 for NULL. */
FIPS_NODE_API uint16_t fips_listener_port(const fips_listener *listener);
/* Readable while a connection waits to be accepted, and once the listener can
 * accept nothing more (the node stopped), so a waiting host wakes. Owned by
 * the listener; only wait on it. EINVAL. */
FIPS_NODE_API int fips_listener_fd(fips_listener *listener, fips_socket_t *out);
/* The next inbound connection, waiting up to timeout_ms (0: until one
 * arrives or the listener closes). Also reports the remote's npub (empty when
 * the node cannot name it) and fd00::/8 address when those pointers are not
 * NULL; the npub is the authenticated identity of the session the connection
 * arrived on. One accepting caller at a time. Errors: ETIMEDOUT, ECANCELED
 * (the listener was closed, or the node stopped), EBUSY (another caller is
 * accepting), EINVAL. */
FIPS_NODE_API int fips_stream_accept(fips_listener *listener, unsigned timeout_ms, fips_socket_t *out,
                                     char npub[FIPS_NPUB_MAX], uint8_t ipv6[16]);
/* Stops listening and frees the listener; connections not yet accepted are
 * closed. May be called while another thread waits in fips_stream_accept()
 * on it: that call returns ECANCELED, and close returns after it has. NULL is
 * a no-op. Listeners left open are closed by fips_node_destroy(). */
FIPS_NODE_API void fips_listener_close(fips_listener *listener);

#ifdef __cplusplus
}
#endif
#endif
