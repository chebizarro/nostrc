/**
 * @file fiber.h
 * @brief Public API for the libgo fiber runtime (lightweight cooperative threads).
 *
 * The fiber scheduler provides cooperative multitasking with a work-stealing runtime,
 * lightweight synchronization primitives, and an integrated I/O netpoller. See
 * docs in `docs/fiber/` for architecture details and usage examples.
 */
#ifndef LIBGO_FIBER_LIBGO_FIBER_H
#define LIBGO_FIBER_LIBGO_FIBER_H

#include "libgo/fiber-export.h"
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#if defined(_WIN32) || defined(__MINGW32__)
#include <winsock2.h>
#include <ws2tcpip.h>
#include "libgo/net_compat.h" /* POSIX-shaped struct msghdr/iovec and CMSG_* */
#else
#include <sys/socket.h> /* for struct sockaddr, socklen_t */
#endif
#ifdef __cplusplus
extern "C" {
#endif

/** Socket handle accepted by the fiber I/O wrappers: a file descriptor on
 * POSIX, a Winsock SOCKET on Windows (never truncated to int). */
#if defined(_WIN32) || defined(__MINGW32__)
typedef SOCKET gof_socket_t;
#define GOF_INVALID_SOCKET INVALID_SOCKET
#else
typedef int gof_socket_t;
#define GOF_INVALID_SOCKET (-1)
#endif

/** Opaque handle to a fiber. */
typedef struct gof_fiber gof_fiber_t;

/** Function signature for a fiber entrypoint. */
typedef void (*gof_fn)(void *arg);

/**
 * @brief Initialize the fiber runtime and worker threads.
 * @param default_stack_bytes Default stack size (bytes) for fibers spawned with stack_bytes=0.
 */
GO_FIBER_API void        gof_init(size_t default_stack_bytes);

/**
 * @brief Spawn a new fiber.
 * @param fn Entry function to run on the new fiber.
 * @param arg User argument passed to the entry function.
 * @param stack_bytes Stack size in bytes; if 0, uses the default configured in gof_init.
 * @return Pointer to the newly created fiber handle, or NULL on failure.
 */
GO_FIBER_API gof_fiber_t*gof_spawn(gof_fn fn, void *arg, size_t stack_bytes);

/**
 * @brief Cooperatively yield the CPU to allow other fibers to run.
 */
GO_FIBER_API void        gof_yield(void);

/**
 * @brief Sleep the current fiber for at least the specified duration in milliseconds.
 * @param ms Milliseconds to sleep.
 */
GO_FIBER_API void        gof_sleep_ms(uint64_t ms);

/**
 * @brief Enter the scheduler loop. Typically called once on the main thread.
 * @note This blocks the calling thread until all fibers complete.
 *       For applications with their own event loop (e.g., GTK/GLib),
 *       use gof_start_background() instead. Do not run foreground and
 *       background schedulers concurrently.
 */
GO_FIBER_API void        gof_run(void);

/**
 * @brief Start the fiber scheduler on background threads and return immediately.
 *
 * Unlike gof_run() which takes over the calling thread, this spawns the
 * scheduler worker threads in the background, allowing the calling thread
 * to continue (e.g., to run a GTK main loop).
 *
 * The worker pool stays alive with zero live fibers until gof_request_stop().
 * Fibers may be submitted later from OS threads via gof_spawn()/go_fiber().
 * After stop, join before restarting; start returns -1 while joining.
 *
 * @param default_stack_bytes Default stack size for fibers (0 = use default 256KB).
 * @return 0 on success, -1 on error (e.g., already running).
 */
GO_FIBER_API int         gof_start_background(size_t default_stack_bytes);

/**
 * @brief Request the fiber scheduler to stop.
 *
 * Wakes idle workers and cancels pending fiber I/O waits with ECANCELED.
 * This is cooperative, not preemption: running fibers must return/yield and
 * callers must arrange cancellation of channel waits and other application work.
 * Stop submitting work before stopping the pool.
 * Does not wait for completion — use gof_join_background() to wait.
 * Safe to call from any thread (including GTK main thread).
 */
GO_FIBER_API void        gof_request_stop(void);

/**
 * @brief Wait for all background scheduler threads to finish.
 *
 * Blocks until all worker threads have exited. Call from an OS thread after
 * gof_request_stop(); zero live fibers alone does not end background mode.
 * A successful join permits another start or a foreground gof_run().
 *
 * @return 0 on success, -1 if not running in background mode.
 */
GO_FIBER_API int         gof_join_background(void);

/**
 * @brief Check whether the current thread is a fiber scheduler worker.
 * @return 1 if called from within a fiber or worker thread, 0 otherwise.
 */
GO_FIBER_API int         gof_in_fiber(void);

/**
 * @brief Get the current fiber handle, if running inside a fiber.
 * @return Current fiber handle, or NULL if not in a fiber.
 */
GO_FIBER_API gof_fiber_t*gof_current(void);

struct msghdr; /* <sys/socket.h> on POSIX; libgo/net_compat.h on Windows. */

/** Fiber-friendly I/O wrappers; call from a running fiber.
 * No deadline means indefinite parking until readiness, peer EOF/hangup, or
 * scheduler stop (returns -1, errno=ECANCELED), with no periodic retries.
 * Keep fd open while a wait is pending: raw close(fd) on the waiting descriptor
 * from another thread is not a cancellation operation. Peer close is observed.
 * Windows: fd is a SOCKET (read/write are WSARecv/WSASend; pipes and files are
 * not supported) and every call is an overlapped operation on libgo's I/O
 * completion port that parks the fiber until its completion is delivered.
 */
GO_FIBER_API ssize_t     gof_read(gof_socket_t fd, void *buf, size_t n);
GO_FIBER_API ssize_t     gof_write(gof_socket_t fd, const void *buf, size_t n);
GO_FIBER_API int         gof_connect(gof_socket_t fd, const struct sockaddr *sa, socklen_t slen, int timeout_ms);
/** Returns the accepted socket, or GOF_INVALID_SOCKET with errno set. */
GO_FIBER_API gof_socket_t gof_accept(gof_socket_t fd, struct sockaddr *sa, socklen_t *slen, int timeout_ms);

/**
 * @brief Message I/O that parks the calling fiber on EAGAIN/EWOULDBLOCK.
 * Sets O_NONBLOCK on fd (also affecting aliases of the same open file).
 * POSIX: after gof_io_reset_fd, the first call checks and sets O_NONBLOCK and
 * later calls skip that fcntl and pass MSG_DONTWAIT instead, until the next
 * reset_fd (required before closing/reusing the descriptor, see below).
 * timeout_ms < 0 waits indefinitely; 0 attempts once without waiting; > 0
 * bounds readiness retries with one monotonic deadline. Expiry returns -1
 * with errno=ETIMEDOUT; scheduler stop cancels a pending wait with ECANCELED.
 * Other errors and flags follow the underlying syscall.
 * Sends return after one successful syscall, including short or zero sends;
 * they never split a datagram or resend ancillary data. Receives preserve
 * source addresses, iovecs, control data and message flags as supplied by the OS.
 * Call from a running fiber, except that a zero timeout never parks, so a
 * plain OS thread may send with it (fipsd's crypto workers do): POSIX makes
 * one nonblocking syscall; Windows issues the overlapped send, cancels at
 * once an operation that pends and waits only for its completion packet,
 * which the poller threads always dequeue; an aborted send fails ETIMEDOUT.
 * On Windows the messages are translated to
 * WSAMSG (WSARecvMsg/WSASendMsg on datagram sockets, WSARecv/WSASend on
 * stream sockets, which carry no control data); a truncated datagram returns
 * its truncated length with MSG_TRUNC, as on POSIX. See libgo/fiber/README.md.
 */
GO_FIBER_API ssize_t     gof_recvfrom(gof_socket_t fd, void *buf, size_t n, int flags,
                                    struct sockaddr *sa, socklen_t *slen, int timeout_ms);
GO_FIBER_API ssize_t     gof_sendto(gof_socket_t fd, const void *buf, size_t n, int flags,
                                  const struct sockaddr *sa, socklen_t slen, int timeout_ms);
GO_FIBER_API ssize_t     gof_recvmsg(gof_socket_t fd, struct msghdr *msg, int flags, int timeout_ms);
GO_FIBER_API ssize_t     gof_sendmsg(gof_socket_t fd, const struct msghdr *msg, int flags, int timeout_ms);
#if defined(__linux__)
/** Linux batch datagram I/O (recvmmsg(2)/sendmmsg(2); not declared elsewhere).
 * The gof_recvmsg/gof_sendmsg contract above, per call: the fiber parks, until
 * readiness, the deadline or cancellation, only while the syscall would move
 * no message at all. Returns the number of messages moved (each message's
 * msg_len and, on receive, its name/control lengths and flags as the kernel
 * left them), or -1 with errno. A count below vlen is not an error: on
 * receive, fewer were queued; on send, message `count` failed and its error
 * is not reported, so resubmit from it to learn it. recvmmsg gets no kernel
 * timeout. timeout_ms == 0 never parks, so a plain OS thread may call either
 * with it, as it may gof_sendmsg. */
struct mmsghdr;
GO_FIBER_API int         gof_recvmmsg(gof_socket_t fd, struct mmsghdr *msgs, unsigned int vlen,
                                      int flags, int timeout_ms);
GO_FIBER_API int         gof_sendmmsg(gof_socket_t fd, struct mmsghdr *msgs, unsigned int vlen,
                                      int flags, int timeout_ms);
#endif

/** Owner-directed readiness-wait cancellation, independent of scheduler stop.
 * reset_fd prepares a newly owned descriptor (may fail with ENOMEM).
 * cancel_fd latches ECANCELED for pending and future waits on that descriptor,
 * including the race before a receive parks; it does not close/shutdown it.
 * Successful nonblocking syscalls may still finish: callers check their stop
 * state after return. The owner must join ALL users, then reset_fd before
 * closing/reusing the descriptor. Never reset while a cancelled user is live.
 * Both calls are thread/fiber-safe and never park. fd aliases are not tracked.
 * Windows: cancel_fd issues CancelIoEx for the pending operations; each user
 * still waits for its (aborted or completed) completion before returning, so
 * no buffer outlives its call, and a receive that completed first returns its
 * data. Sockets need no registration: every operation re-checks the socket's
 * completion-port association, so a recycled SOCKET value is handled too.
 */
GO_FIBER_API int         gof_io_reset_fd(gof_socket_t fd);
GO_FIBER_API int         gof_io_cancel_fd(gof_socket_t fd);

#if !defined(_WIN32)
/** Prepare an exclusively owned POSIX open file description for fiber I/O.
 * Sets O_NONBLOCK and resets readiness/cancellation state, like reset_fd.
 * For fd numbers below 4096, read/write and socket messages then omit F_GETFL
 * until the next reset_fd; larger descriptors remain correct but uncached.
 *
 * The owner controls ALL users and aliases of the open file description.
 * Before close/reuse, transfer, or any alias clearing O_NONBLOCK: cancel waits
 * as needed, join/quiesce all users, and reset_fd to revoke this registration.
 * Revoke EVERY registered alias before changing shared O_NONBLOCK flags.
 * Re-register only after regaining exclusive control. Never mutate flags or
 * close concurrently with I/O. Aliases and raw close are not intercepted;
 * violating this ownership contract can block a worker. A reset, including a
 * reset that fails, invalidates the cached generation before returning.
 * Registration fails for invalid fds, pending waits or allocation failure;
 * a concurrent reset cannot publish a stale verification/ownership verdict.
 * This opt-in does not change unregistered read/write's per-call checks or
 * message calls' MSG_DONTWAIT protection. Windows uses IOCP, not this API.
 */
GO_FIBER_API int         gof_io_register_owned_fd(gof_socket_t fd);

/** Writability waits for a writer whose own syscall cannot park (nostrc-e3ps5;
 * POSIX readiness backends only, not declared on Windows).
 *
 * gof_wait_writable parks the calling fiber until fd reports at least `lowat`
 * bytes of send space (0: any writability), a gof_io_wake_writers, the
 * deadline (timeout_ms > 0; < 0 waits indefinitely; 0 is EINVAL), owner
 * cancellation or scheduler stop. lowat > 0 needs a backend with a
 * per-registration low-water mark: kqueue (macOS) registers EVFILT_WRITE with
 * NOTE_LOWAT, which XNU evaluates on a connected AF_UNIX socket against the
 * peer's receive space, so a datagram writer refused with ENOBUFS can park
 * until its datagram fits; elsewhere lowat > 0 is ENOTSUP. Readiness is a
 * hint: retry the write. Returns 0, or -1 with errno ETIMEDOUT, ECANCELED,
 * ENOTSUP, EINVAL or ENOMEM.
 *
 * gof_io_wake_writers wakes every fiber parked for writability on fd as if
 * it had become writable; with none parked it latches one wake that the next
 * writability wait on fd consumes without parking, so a wake issued just
 * before the writer parks is not lost. Not a cancellation; gof_io_reset_fd
 * clears the latch. Thread/fiber-safe, never parks. Returns 0 or -1 (ENOMEM,
 * EINVAL). */
GO_FIBER_API int         gof_wait_writable(gof_socket_t fd, size_t lowat, int timeout_ms);
GO_FIBER_API int         gof_io_wake_writers(gof_socket_t fd);
#endif

/** errno-style code for the calling thread's last failed raw socket call
 * (socket, bind, setsockopt, ...): errno on POSIX, WSAGetLastError() mapped
 * to the same errno values the gof_* wrappers report on Windows. */
GO_FIBER_API int         gof_socket_errno(void);


/**
 * @brief Snapshot of fiber diagnostic information.
 */
typedef struct {
  uint64_t   id;
  const char*name;
  size_t     stack_size;
  size_t     stack_used; /* high-water mark of a painted stack (gof_stack_paint), else 0 */
  int        state;
  uint64_t   last_run_ns;
} gof_info;

/**
 * @brief List currently known fibers.
 * @param out Buffer to receive up to @p max entries. May be NULL to query count.
 * @param max Maximum number of entries that fit in @p out.
 * @return Number of entries written if @p out != NULL, otherwise total number of fibers.
 */
GO_FIBER_API size_t      gof_list(gof_info *out, size_t max);

/** Dump stack traces of all fibers to the given file descriptor (best-effort). */
GO_FIBER_API void        gof_dump_stacks(int fd);

/** Set a human-readable name for the current fiber (for diagnostics and tracing). */
GO_FIBER_API void        gof_set_name(const char *name);

/**
 * @brief Stack high-water accounting, for tests and diagnostics.
 *
 * While enabled, each fiber stack allocated is filled with a pattern, and
 * gof_list() reports in stack_used the deepest any frame on it has written
 * so far. Costs a full write of each new stack. stack_used stays 0 for stacks
 * allocated while disabled and where the fiber reserves its own stack
 * (Windows, CreateFiberEx).
 */
GO_FIBER_API void        gof_stack_paint(int enable);

/* Scheduler statistics */
/**
 * @brief Scheduler statistics (monotonic counters and current configuration).
 */
typedef struct {
  int        nworkers;
  int        enable_steal;
  int        affinity_enable;
  int        steal_min_live;
  int        steal_min_victim;
  uint64_t   live_fibers;
  uint64_t   steals_attempted;
  uint64_t   steals_success;
  uint64_t   inject_enqueues;
  uint64_t   inject_drains;
  /* Rebalancer */
  int        rebalance_enable;
  int        rebalance_threshold;
  int        rebalance_interval_ms;
  uint64_t   rebalances_attempted;
  uint64_t   rebalances_migrated;
} gof_sched_stats;

/** Retrieve current scheduler statistics (thread-safe snapshot). */
GO_FIBER_API void        gof_get_stats(gof_sched_stats *out);

/**
 * @brief Opt-in placement and wake statistics (nostrc-u19cz.23).
 *
 * Off by default; GOF_SCHED_STATS=1 at scheduler init, or
 * gof_sched_stats_set_enabled(), turns them on. While off, each context switch
 * and wake site pays one relaxed atomic load. While on, each fiber run costs
 * two monotonic clock reads and a few relaxed stores. Statistics never change
 * a scheduling decision.
 *
 * Fibers are aggregated by role: a short static label a fiber gives itself
 * with gof_set_role() (at most GOF_STATS_MAX_ROLES - 1 distinct labels; later
 * ones count as untagged). Index 0 is untagged.
 */
#define GOF_STATS_MAX_ROLES   16
#define GOF_STATS_MAX_WORKERS 64

/** Tag the current fiber with a role. `role` must outlive the process (a string
 * literal); NULL clears the tag. No-op outside a fiber. Cheap while off. */
GO_FIBER_API void gof_set_role(const char *role);
/** Turn statistics on or off at runtime; returns the previous setting. */
GO_FIBER_API int  gof_sched_stats_set_enabled(int enable);
GO_FIBER_API int  gof_sched_stats_enabled(void);
/** Start a new window: every counter below restarts from zero. */
GO_FIBER_API void gof_sched_stats_reset(void);

/** One role's fibers over the current window. */
typedef struct {
  const char *role;          /* label; "(untagged)" for index 0 */
  uint64_t    fibers;        /* fibers of this role that ran in the window */
  uint64_t    runs;          /* runs (switches into a fiber of this role) */
  uint64_t    migrations;    /* runs on a different worker than that fiber's previous run */
  uint64_t    run_ns;        /* time spent running */
  uint64_t    max_quantum_ns;/* longest single run */
  uint64_t    on_worker[GOF_STATS_MAX_WORKERS]; /* runs per worker */
  /* with_role[r]: runs that started on the worker where a fiber of role r
   * (r >= 1, r != this role) most recently started a run. with_role[r] / runs
   * is the share of this role's runs co-located with role r. */
  uint64_t    with_role[GOF_STATS_MAX_ROLES];
} gof_role_stats;

/** Wake counters over the current window, see the per-field notes in
 * libgo/fiber/README.md ("Placement and wake statistics"). */
typedef struct {
  uint64_t enq_local, enq_timer, enq_poller, enq_external, enq_inject;
  uint64_t requeue_yield, requeue_woken;
  uint64_t sig_poller, poller_target_busy, sig_external, sig_worker, sig_inject, sig_sleepers, sig_all;
  uint64_t sleepers_add, sleepers_redundant;
  uint64_t idle_timed, idle_untimed, timed_timeout, timed_signalled, timed_spurious;
  uint64_t untimed_signalled, untimed_spurious, wasted_wakes;
  uint64_t timed_late_ns, timed_late_max_ns;
  uint64_t poll_returns, poll_events;
  /* GOF_POLL=worker: busy harvests, those that found nothing, readiness events
   * taken from worker sets, and idle waits that ended on such readiness. */
  uint64_t harvests, harvest_empty, owned_events, idle_io;
} gof_wake_stats;

/** Fill up to `max` roles (index order, index 0 first); returns the number of
 * roles known. out may be NULL to query the count. */
GO_FIBER_API size_t gof_sched_role_stats(gof_role_stats *out, size_t max);
GO_FIBER_API void   gof_sched_wake_stats(gof_wake_stats *out);
/** The window as one JSON object, snprintf-style: writes at most cap bytes
 * including the NUL and returns the length the whole object needs. */
GO_FIBER_API size_t gof_sched_stats_json(char *buf, size_t cap);
/** Write gof_sched_stats_json() and a newline to fd (best effort). */
GO_FIBER_API void   gof_sched_stats_dump(int fd);

/* Runtime configuration for work-stealing */
/**
 * @brief Work-stealing runtime parameters.
 */
typedef struct {
  int enable_steal;    /* 0/1 */
  int steal_min_live;  /* >=0 */
  int steal_min_victim;/* >=2 */
} gof_steal_params;

/** Set and get work-stealing parameters at runtime. Environment values are used as defaults on init. */
GO_FIBER_API void gof_set_steal_params(const gof_steal_params *p);
GO_FIBER_API void gof_get_steal_params(gof_steal_params *out);

/* Runtime configuration for periodic rebalancing */
/**
 * @brief Periodic rebalancer parameters.
 */
typedef struct {
  int enable;          /* 0/1 */
  int threshold;       /* migrate when (max_len - min_len) >= threshold */
  int interval_ms;     /* how often to attempt rebalancing */
} gof_rebalance_params;

/** Set and get rebalancer parameters at runtime. Env values are used as defaults on init. */
GO_FIBER_API void gof_set_rebalance_params(const gof_rebalance_params *p);
GO_FIBER_API void gof_get_rebalance_params(gof_rebalance_params *out);

/** Toggle affinity routing (sticky connections) at runtime. */
GO_FIBER_API void gof_set_affinity_enabled(int enable);
GO_FIBER_API int  gof_get_affinity_enabled(void);

/**
 * @brief Runtime configuration of netpollers (must be set before scheduler init).
 * @return 0 on success, -1 if called after scheduler initialization or invalid n.
 */
GO_FIBER_API int  gof_set_npollers(int n);
/** Returns the configured number of pollers (>=1). */
GO_FIBER_API int  gof_get_npollers(void);
/**
 * @brief Number of scheduler workers, 1..64, set before scheduler init. It
 * takes precedence over GOF_NWORKERS, so an embedder can size the scheduler
 * without setenv(), which races every other thread's environment access.
 * @return 0 on success, -1 if called after scheduler initialization or invalid n.
 */
GO_FIBER_API int  gof_set_nworkers(int n);

/** Weak trace hooks (no-op by default); attributes best-effort across compilers.
 * on_block reports a committed I/O park on its worker; on_unblock reports an
 * I/O wait returning (including readiness claimed before a park committed).
 * Hooks may run concurrently; they must not yield or call fiber APIs.
 */
#if defined(__GNUC__) || defined(__clang__)
GO_FIBER_API void __attribute__((weak)) gof_trace_on_switch(uint64_t old_id, uint64_t new_id);
GO_FIBER_API void __attribute__((weak)) gof_trace_on_block(gof_socket_t fd, int ev);
GO_FIBER_API void __attribute__((weak)) gof_trace_on_unblock(gof_socket_t fd, int ev);
/* After waiter registration/arming, before the fiber announces its park. */
GO_FIBER_API void __attribute__((weak)) gof_trace_on_io_armed(gof_socket_t fd, int ev);
#else
GO_FIBER_API void gof_trace_on_switch(uint64_t old_id, uint64_t new_id);
GO_FIBER_API void gof_trace_on_block(gof_socket_t fd, int ev);
GO_FIBER_API void gof_trace_on_unblock(gof_socket_t fd, int ev);
GO_FIBER_API void gof_trace_on_io_armed(gof_socket_t fd, int ev);
#endif

#ifdef __cplusplus
}
#endif
#endif /* LIBGO_FIBER_LIBGO_FIBER_H */
