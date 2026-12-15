#ifndef FIPSD_USTACK_INTERNAL_H
#define FIPSD_USTACK_INTERNAL_H
/* Shared by stack.c (the stack fiber: every lwIP call) and stream.c (the
 * application-facing side: requests, stream pairs, pump fibers). stream.c
 * includes no lwIP header, so lwIP's renaming macros and byte-order helpers
 * stay away from socket code; lwIP types appear here only as opaque structs. */
#include "ustack/ustack.h"
#include "channel.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define USTACK_CHUNK 16384u          /* bytes per pump read toward TCP */
#define USTACK_CREDITS 8u            /* chunks in flight per connection toward TCP */
#define USTACK_DOWN_DEPTH 64u        /* segments queued toward a pump; more wait in order behind it */
#define USTACK_EVENT_DEPTH 1024u
#define USTACK_ACCEPT_DEPTH 64u

struct tcp_pcb;
struct netif;

typedef enum ustack_msg_kind {
    USTACK_MSG_CONNECT, USTACK_MSG_LISTEN, USTACK_MSG_UNLISTEN, USTACK_MSG_QUIESCE,
    USTACK_MSG_DATA,       /* pump up: application bytes */
    USTACK_MSG_SHUT,       /* pump up: the application's end of stream */
    USTACK_MSG_CONSUMED,   /* pump down: a chunk written into the descriptor */
    USTACK_MSG_PUMP_DONE   /* a pump exited (pump: 0 up, 1 down; failed) */
} ustack_msg_kind;

/* An application request, answered on `reply` by the stack fiber. */
typedef struct ustack_req {
    _Atomic int refs;               /* the requester and the stack fiber */
    _Atomic bool abandoned;         /* the requester stopped waiting */
    GoChannel *reply;               /* capacity 1; the value is the request */
    bool has_local;
    fips_ipv6_address local, remote;
    uint16_t port;
    fipsd_ustack_listener *listener; /* LISTEN result, UNLISTEN argument */
    int error;
    gof_socket_t fd;                /* CONNECT result; closed with the request unless taken */
    bool taken;
} ustack_req;

/* Every message to the stack fiber; DATA and CONSUMED carry bytes. */
typedef struct ustack_msg {
    ustack_msg_kind kind;
    struct ustack_conn *conn;
    ustack_req *req;
    struct ustack_msg *next;        /* the stack fiber's in-order lists */
    int pump;
    bool failed;
    size_t len, off;
    uint8_t bytes[];
} ustack_msg;

typedef struct ustack_conn {
    fipsd_ustack *st;
    gof_socket_t fd;                /* the stack end, read and written by the pumps */
    gof_socket_t app_fd;            /* the application end until it is handed over */
    gof_socket_t app_end;           /* a loopback TCP pair's application end, kept for the quiesce check's
                                     * queries only (ustack_stream_app_unacked): never read, written or
                                     * closed here. GOF_INVALID_SOCKET for a local pair */
    uint16_t pair_ports[2];         /* that pair's ports (network order): the application end's, the stack end's */
    GoChannel *credits, *down;
    ustack_msg *done[2];            /* each pump's exit message, preallocated */
    _Atomic uint64_t up_pending;    /* bytes pump up has taken off fd that the stack has not queued yet */
    /* stack fiber only */
    struct tcp_pcb *pcb;            /* NULL once released to lwIP, reset or aborted */
    ustack_msg *head, *tail;        /* application bytes lwIP has not taken yet */
    ustack_msg *ovf_head, *ovf_tail;/* bytes toward the application behind a full `down` */
    uint64_t received, consumed;    /* bytes toward the application: queued; written into fd */
    bool spawned[2], exited[2];
    bool shut_req, shut_done, remote_fin, failed;
    bool probe;                     /* the pair shows the application's close (ustack_stream_app_gone) */
    bool app_gone;                  /* the application closed its end in both directions */
    ustack_req *connecting;
    fips_ipv6_address remote;
    /* Loss recovery state belongs to the PCB, not the connection (ustack_rec,
     * stack.c): it stays while lwIP finishes a PCB released at close. */
    struct ustack_conn *prev, *next;
} ustack_conn;

/* What an accept queue carries. */
typedef struct ustack_accepted {
    gof_socket_t fd;
    fips_ipv6_address remote;
} ustack_accepted;

struct fipsd_ustack_listener {
    fipsd_ustack *st;
    struct tcp_pcb *pcb;            /* stack fiber */
    GoChannel *accepted;            /* ustack_accepted * */
    uint16_t port;
    fipsd_ustack_listener *prev, *next;
};

/* A retransmission the full pipe refused, waiting for its wake (stack.c). */
typedef struct ustack_rexmit { struct ustack_rexmit *next; size_t len; uint8_t bytes[]; } ustack_rexmit;
#define USTACK_REXMIT_HELD 64u
/* A packet ustack_test_hold_out holds back (stack.c). */
typedef struct ustack_held { struct ustack_held *next; unsigned after; uint32_t since; size_t len; uint8_t bytes[]; } ustack_held;
typedef struct ustack_if {
    fipsd_ustack *st;
    fipsd_ipv6_pipe *pipe;
    struct netif *netif;            /* allocated by stack.c */
    uint8_t addr[16];
    uint8_t *scratch;               /* the pipe's MTU: a chained pbuf made contiguous */
    uint16_t mtu;
    bool up;
    bool blocked;                   /* the pipe refused a segment: wait on its writable wake */
    ustack_rexmit *rexmit_head, *rexmit_tail; /* oldest first, at most USTACK_REXMIT_HELD */
    size_t rexmits;
    ustack_held *held;              /* ustack_test_hold_out, in the order held */
} ustack_if;

#define USTACK_COUNTERS(X) X(frames_in) X(frames_out) X(out_full) X(out_closed) X(out_errors) X(in_errors) \
    X(connects) X(connected) X(connect_failed) X(accepted) X(accept_dropped) X(resets) X(aborts) X(streams) X(quiesced) \
    X(quiesce_expired) X(retransmits) X(partial_acks) X(rto_reorders) X(oow_acks) X(dsacks) X(reorder_undos) \
    X(partial_held) X(rtos) X(fins_held) X(tlps) X(lost_retransmits)

struct fipsd_ustack {
    fipsd_subsystem sub;
    fipsd_runtime *rt;
    GoChannel *events;              /* ustack_msg * toward the stack fiber */
    GoChannel *stop;                /* closed once by the drain or the stop */
    _Atomic bool stopping;
    GoChannel *done;                /* closed once the stack fiber has torn down */
    _Atomic bool running;           /* the stack fiber takes messages */
    bool started;
    unsigned quiesce_ms;
    uint64_t loss_due;              /* the next tail loss probe or RACK timer (fipsd_lwip_now_us; 0: none) */
    size_t npipes;
    ustack_if pipes[FIPSD_USTACK_MAX_PIPES];
    /* stack fiber only */
    ustack_conn *conns;
    fipsd_ustack_listener *listeners;
    ustack_req *quiesce;
    uint32_t ticks;                 /* lwIP's slow timer count at the last orphan check */
    uint32_t ticks_seen;            /* lwIP's slow timer count last posted to ustack_test_watch_ticks */
    unsigned resume_turn;           /* rotates which PCB resumes first after a full pipe */
    uint64_t rexmit_base;           /* fipsd_lwip_retransmits at start (lwIP's count is per process) */
    uint64_t oow_base;              /* fipsd_lwip_oow_acks at start, likewise */
    uint64_t dsack_base;            /* fipsd_lwip_dsacks at start, likewise */
#define USTACK_COUNTER_FIELD(name) _Atomic uint64_t name;
    USTACK_COUNTERS(USTACK_COUNTER_FIELD)
#undef USTACK_COUNTER_FIELD
};
#define USTACK_COUNT(st, f) atomic_fetch_add_explicit(&(st)->f, 1, memory_order_relaxed)

/* ---- stream.c, for the stack fiber ---- */
/* A local connected stream pair: *stack_end for the pumps (registered for
 * fiber I/O), *app_end for the application (blocking); neither raises
 * SIGPIPE nor is inherited by child processes (stream.c). *probe: whether
 * ustack_stream_app_gone can see the application's close on this pair.
 * tcp_ports: a loopback TCP pair's two ports, application end first
 * (network order); zeros for a local pair. */
int ustack_stream_pair(gof_socket_t *stack_end, gof_socket_t *app_end, bool *probe, uint16_t tcp_ports[2]);
/* After the stack end read end of stream: true once the application has
 * closed its end (or shut down its reading side), false while it can still
 * read (it only shut down its writing side). Never parks. Meaningful only on
 * a pair whose *probe was true; false otherwise. */
bool ustack_stream_app_gone(gof_socket_t fd);
/* Test seam: the loopback TCP pair every platform falls back to, always. */
void ustack_stream_force_loopback(bool on);
/* Test seam (stack.c): while `freed` is set, each freed connection posts a
 * token on it (try_send, never blocks). NULL stops it. */
void ustack_test_watch_frees(GoChannel *freed);
/* Test seam (stack.c): while set, a packet lwIP hands a pipe for which
 * drop(user, packet, len, retransmission) is true is counted as sent and
 * discarded, as a lossy path would; retransmission is lwIP's own mark
 * (fipsd_lwip_out_rexmit). drop may rewrite the packet in place (a header
 * field, its checksum adjusted) before it goes. Set before the stack starts;
 * NULL stops it. */
void ustack_test_drop_out(bool (*drop)(void *user, uint8_t *packet, size_t len, bool retransmission), void *user);
/* Test seam (stack.c), a path that reorders: while set, a packet lwIP hands
 * a pipe for which hold(user, packet, len, retransmission) returns n > 0 is
 * counted as sent and held back until n later packets have gone into that
 * pipe, then goes behind them (packets due at once go in the order held).
 * One held USTACK_HOLD_MAX_MS goes on a later turn of the stack fiber
 * instead, so a flight that ends before n more cannot stall;
 * ustack_test_hold_expired counts those. Asked after the drop seam. Set
 * before the stack starts; NULL stops it (held packets still go). */
#define USTACK_HOLD_MAX_MS 200u
void ustack_test_hold_out(unsigned (*hold)(void *user, const uint8_t *packet, size_t len, bool retransmission), void *user);
uint64_t ustack_test_hold_expired(void);
/* Test seam (stack.c): the next n FINs the stack asks lwIP for stay pending
 * (TF_CLOSEPEND), as when lwIP cannot allocate the FIN's segment; the stack
 * then holds them until they can go at the stream's end (nostrc-46i2p).
 * ustack_test_fins_to_fail: how many of the n are still to come. */
void ustack_test_fail_fins(unsigned n);
unsigned ustack_test_fins_to_fail(void);
/* Test seams (nostrc-73694). While `pipe` is set, the stack fiber's wait
 * leaves out that pipe's inbound channel, as if every turn chose another case
 * first; packets still queue in it. While `ticks` is set, each of lwIP's slow
 * timer ticks posts a token on it (try_send, never blocks). NULL stops each. */
void ustack_test_mute_in(fipsd_ipv6_pipe *pipe);
void ustack_test_watch_ticks(GoChannel *ticks);
/* Test seam (nostrc-ip5iq): while set, seam(user, point, c, busy) runs at
 * each point below, on the fiber that reaches it, and may park that fiber
 * (a channel wait) to hold the point open. NULL stops it. */
typedef enum ustack_seam_point {
    USTACK_SEAM_PUMP_PEEKED,      /* pump up peeked bytes on fd: not yet counted in up_pending, not yet taken */
    USTACK_SEAM_PUMP_TAKEN,       /* pump up counted and took them; USTACK_MSG_DATA not yet posted */
    USTACK_SEAM_QUIESCE_SAMPLED,  /* the quiesce check sampled c's fd, before up_pending */
    USTACK_SEAM_QUIESCE_VERDICT,  /* the quiesce check's verdict on c: busy holds the quiesce */
    /* nostrc-7axc8 */
    USTACK_SEAM_PUMP_EOF,         /* pump up peeked the application's end of stream; USTACK_MSG_SHUT not yet posted */
    USTACK_SEAM_QUIESCE_APP_SAMPLED /* a loopback TCP pair: the check sampled the application's end, before fd */
} ustack_seam_point;
typedef void (*ustack_seam_fn)(void *user, ustack_seam_point point, const struct ustack_conn *c, bool busy);
void ustack_test_seam(ustack_seam_fn seam, void *user);
void ustack_seam(ustack_seam_point point, const struct ustack_conn *c, bool busy);   /* runs the seam if set */
/* Unregister (after every user is joined) and close the stack end. */
void ustack_stream_close_stack_end(gof_socket_t fd);
void ustack_stream_close(gof_socket_t fd);
/* Ends the stack end's sending side (both directions on Windows) and
 * cancels every pump wait on it, present and future: the application reads
 * what is buffered and then end of stream, and its writes fail once the pumps
 * have exited and the stack end is closed (stream.c). */
void ustack_stream_hang_up(gof_socket_t fd);
/* Bytes the application wrote into the pair that the stack end has not read. */
size_t ustack_stream_unread(gof_socket_t fd);
/* What the stack end holds that pump up has not taken, in one sample (one
 * syscall on its receive buffer where the platform has a non-blocking peek):
 * bytes, the application's end of stream (or an error pump up will report),
 * or nothing. Never parks. */
typedef enum ustack_fd_state { USTACK_FD_EMPTY, USTACK_FD_DATA, USTACK_FD_END } ustack_fd_state;
ustack_fd_state ustack_stream_pending(gof_socket_t fd);
/* A loopback TCP pair: 1 while the application's end `app` has bytes or its
 * FIN that the stack end has not acknowledged (queued in its send buffer or
 * on the way); 0 when it has none; -1 when `app` is no longer the pair's
 * other end (the application closed it: its FIN or reset is still to show on
 * the stack end, unless it already does). Queries only. Never parks. */
int ustack_stream_app_unacked(gof_socket_t app, const uint16_t ports[2]);
/* Spawns pump `which` (0 up, 1 down) on the runtime. 0 or -1. */
int ustack_pump_spawn(ustack_conn *c, int which);
/* Answers a request and drops the stack fiber's reference. */
void ustack_req_reply(ustack_req *r, int error, gof_socket_t fd);
#endif
