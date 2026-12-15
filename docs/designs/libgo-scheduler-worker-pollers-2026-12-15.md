# libgo scheduler: per-worker pollers, wake accounting first

Design for wave 41, lane D-design, 2026-12-15. Epic `nostrc-u19cz`. Items: `u19cz.18` (two thread wakes per
readiness, P2), `u19cz.10` (a busy daemon's fibers collapse onto one worker, P3), `u19cz.21` (Darwin idle-wait
timer, deferred P4). New: `u19cz.24` (multiple pollers on one kqueue, filed by this lane).
Source of record: master `0d990723e`; every `file:line` below is on that commit. Design only: no production
code changed. Previous design: `docs/designs/libgo-scheduler-placement-2026-12-11.md` (wave 30, "W30" below),
none of whose stages was implemented.

## 1. Scope and what is new

W30 diagnosed the collapse and proposed a netpoll token with a backstop poller (u19cz.18), home workers with a
work-conserving wake rule (u19cz.10), and folding u19cz.21 into the token. This document:

1. re-checks W30's source facts and diagnosis against `0d990723e` (section 3). Waves 31–40 changed the scheduler
   presets, UDP send backpressure, the dispatcher's admission and host-output cases, and the embedding library;
   two of those changes alter W30's premises;
2. measures, on this Mac and on the Linux VM, the quantities each candidate depends on (section 4, probes P4–P7,
   plus an A/A gate);
3. compares five architectures, not only W30's (section 5);
4. recommends one, **worker-owned pollers** (section 6), and stages it so that each stage is one opt-in
   behaviour change, decidable on the hardware we have, with numeric go/no-go criteria (sections 7–8).

## 2. Summary

- **Re-verification.** W30's libgo facts hold; only the line numbers shifted (by about +10, from u3hqy). Its
  diagnosis also holds: collapse is an absorbing state, colocation acts as implicit flow control, and the receiver
  has ~1.7 ms of headroom at 500 Mbit/s. Three corrections:
  1. W30's "production runs up to four pollers" was **false at its base and is true now**. Before u3hqy
     (`2d1ae8056`, wave 31) `gof_set_npollers()` was a no-op, so fipsd always ran one poller. Today a 14-core
     Mac runs 3 pollers on one kqueue, and **kqueue wakes every waiter** (P7). Filed as `u19cz.24`.
  2. W30's "u19cz.20 is inert on macOS" no longer holds. UDP `send_batch` now exists on every platform (6onh5),
     so `after_batch` is set on macOS too.
  3. One native receive wake can deliver up to 256 notices, not 64.
- **Measurements.**
  - *Second hop.* It costs about half the receiver CPU of an idle readiness: macOS 7.0–8.7 → 3.8–5.3 µs; Linux VM
    6.9–18.1 → 2.6–7.0 µs (P4).
  - *Spin-then-park.* It loses at every rate tested. It removes the second wake only when events arrive faster
    than the spin budget, and then it costs 3–12× the CPU (P4).
  - *Darwin timed parks.* With two workers, every timed park costs base libgo one extra wake: 3.1 instead of 2.1
    context switches per readiness, and +40% receiver CPU (P6).
  - *Darwin timer lateness.* Timed condvar waits now run ~50% of the wait late. `EVFILT_TIMER` with
    `NOTE_CRITICAL` runs 12–27 µs late at p50 (P5). `NOTE_LEEWAY` had no measurable effect.
  - *A/A gate.* It passed on this Mac in a quiet window. Paired same-round CPU differences have a median of
    ±0.5%, but single pairs move up to 13% and arm medians up to 5% (section 8.2).
- **Recommendation.** Give each POSIX worker its own kqueue/epoll set. An idle worker blocks in its own set,
  readiness wakes the worker where the fiber parked, and a busy worker harvests its own set at a time-bounded
  interval. This removes the second wake (u19cz.18), the Darwin herd and the misrouting (u19cz.24) by
  construction. It needs no backstop thread and no global token. Its Darwin idle wait, an `EVFILT_USER` wake plus
  an `EVFILT_TIMER|NOTE_CRITICAL` deadline, is **stage 1** and fixes u19cz.21 on its own. Placement (u19cz.10)
  comes later, as an opt-in layer ("arm on home") whose tail claims need quieter hardware.
- **First stages for wave 41's implementation lanes:** stage 0 (u19cz.24: one poller by default, routing by
  affinity) and stage 1 (Darwin per-worker kqueue idle wait, `GOF_IDLE_WAIT=kqueue`). Both are decidable on this
  Mac with wake counts and paired CPU per datagram.

## 3. Re-verification of W30 on `0d990723e`

### 3.1 libgo scheduling facts (W30 section 3)

| W30 claim | Status | Evidence on `0d990723e` |
|---|---|---|
| A fiber-to-fiber wake enqueues on the waker's worker, whatever `w_affinity` says | **Holds** | `gof_sched_make_runnable` `sched.c:996-1031`; local push `sched.c:1012` |
| Poller wakes go to `w_affinity` if it is in the poller's partition, else to the partition's first worker; one targeted signal | **Holds** | `sched.c:1034-1071` (partition choice `:1051-1061`, signal `:1065-1067`); `wake_worker_locked` signals only an idle, unclaimed worker `sched.c:119-123` |
| Plain-thread wakes (crypto completions) go to `w_affinity` with a targeted signal | **Holds** | `sched.c:1014-1020`; workers are pthreads (`fipsd/src/node/worker_set.c:176`) completing via `go_channel_send` (`worker_set.c:80`) → `hook_make_runnable` (`libgo/fiber/sched/fiber_hooks_impl.c:29-31`) |
| Timer heap scan pushes due sleepers onto the scanning worker | **Holds** | `sleepers_wake_ready` `sched.c:489-514`, `rq_push` `:508`, called at loop top `:742` |
| `w_affinity` is overwritten with the running worker on every run | **Holds** | `sched.c:842` |
| Stealing is opt-in, refuses running victims, needs ≥3 queued and ≥4 live, takes the second fiber | **Holds** | default off `sched.c:569-570`; `rq_steal_one` `:316-355` (running refusal `:329-332`, second node `:340`); idle predicate mirrors it `:780-791` |
| One static epfd/kq, armed one-shot; all pollers wait on it | **Holds** | `netpoll_kqueue.c:10`, `:34-37`, wait `:52-73`; `netpoll_epoll.c:8`, `:39`, wait `:50-64`; poller threads `sched.c:614-617`, loop `:1105-1113` |
| fipsd runs `pollers = workers/4` in production | **Corrected: false at W30's base, true now** | At `1c28046a1`, `gof_sched_init` cleared `S` (`memset`, now `sched.c:534`) and then read the preset from `S.npollers`, so `gof_set_npollers()` never took effect (u3hqy commit `2d1ae8056` message). Presets now live outside `S` (`sched.c:105-106`, read at `:605-612`), so fipsd's `runtime.c:540-548` applies: 14 workers → 3 pollers on this host. Harness pins `FIPSD_WORKERS=2` (`fipsd/tests/perf_loopback.py:184`) → 1 poller. See 3.4 and P7. |
| Darwin idle wait uses a REALTIME abstime; `sleepers_add` always signals there | **Holds** | `cv_monotonic` only off-Apple `sched.c:550-554`; conversion `:816-827`; skip only when monotonic `:479-486` |
| Dispatcher quantum: ≤64 events, inline AEAD ≤8 queued, timers and poll hook, then `gof_yield()` | **Holds** | `context.c:144`, loop `:173-262`, burst `:236-245`, timers/poll `:248-251`, yield `:256`; `FIPSD_NODE_INLINE_BACKLOG 8u` `node/context.h:33`, used `context.c:67-76` |
| Transport events: 64-slot channel; UDP blocks when full; 2 MiB kernel buffer | **Holds** | capacity `context.c:400,407`; `fipsd_transport_emit_event` try-send then blocking select `transport/transport.c:22-31`; `recv_buf_size = 2097152` `transport/udp/udp.c:417-418`, `config/transport.c:8` |
| Dispatcher stops taking transport events when the pool lacks headroom (qxcu9) | **Holds, extended** | `transport_ready` `node/handlers/handlers.c:583-587` now also holds while host notices are pending (`host_notice_head`, bthow/fdv9b) |
| A full native sink counts as `native.drop_flow_queue_full` | **Holds (B2 still open)** | `node/handlers/native.c:46-49` (also `:41` on allocation failure); counter `node/metrics.c:115`. I-instr is splitting it this wave. |
| Receive fiber drains ≤64 per batch; flow queue 16; sockets 16 × 4096 | **Holds, refined** | `native/api.c` is unchanged since W30's base. `DELIVERY_BATCH 64u` `:763`; `wire_flow` `:413-439` (`FIPSD_NATIVE_ARRIVAL_ALLOWANCE 4096u` `native/api.h:25`); default `pending_per_flow` 16 `config/node.c:195`, at most 64 `config/validate.c:123`. **Refinement:** `rx_fiber` (`:1148-1184`) repeats full 64-batches until the sink is empty or 256 notices have gone (`:1164-1178`, since `c741991b6`, 2026-11-19), so one wake can deliver up to 256. |

### 3.2 Changes in waves 31–40 that touch scheduling

| Change | Where | Effect on this design |
|---|---|---|
| u3hqy: scheduler presets survive init | `sched.c:103-106,605-639`; `fipsd/src/runtime.c:521-549` | Production fipsd now runs `workers/4` pollers on one set (3.4, P7, `u19cz.24`). |
| 6onh5: a fiber's UDP send parks on a full socket buffer; worker sends defer to the dispatcher | `transport/udp/udp.c:128-131` (park), `:140-147` (`defer_rest`), non-Linux `send_batch` `:285-300`, ops `:413` | (1) The dispatcher can now park on UDP **write** readiness. That is a new netpoll wake source for it, and a new coupling: a wire stall stops the dispatcher, and so stops ingress that shares its worker. (2) `send_batch` exists on macOS, so `encrypted.c:177-179` sets `after_batch` there. A future u19cz.20 deferral would be **live on macOS**, against W30 4.4 and 6. W30's reading of the wave 26 macOS cells as an accidental A/A still holds for those (pre-6onh5) bases. |
| gptnw: originated traffic waits for every transport's send backlog | `context.c:163-170` | More admission gating on the dispatcher; no new fibers. |
| bthow/fdv9b: host-output back-pressure; the dispatcher has two more select cases | `context.c:185-199,213-217`; `handlers.c:575-587` | Host (IPv6/TUN) delivery now has explicit backpressure into transport admission. The native sink still has none (B1 still open). |
| akn6b: Windows crypto workers send UDP themselves | `619c0cd51` | Windows-only send path; IOCP pollers unchanged (`io/io_win32.c:194-196`). |
| 1uyih (wave 40): the dataplane batch clock was rejected | `fipsd/docs/perf.md` "Wave 40" | Names libgo's Darwin idle wait as the remaining clock cost: 4–5% of busy samples on each macOS daemon. |
| n64iq.7/.17, libfipsnode | `fipsd/src/embed/*` | Embedding hosts size the scheduler through the same presets; nothing datapath-specific. |

### 3.3 Does the W30 diagnosis still stand?

- **Collapse is an absorbing state (u19cz.10): yes.** The three facts it rests on are unchanged: the local push
  `sched.c:1012`, the affinity overwrite `:842`, and stealing that refuses running victims `:329`. No wave since
  added placement. I-instr's role traces this wave will confirm or refute the 1422/1431 sample.
- **Colocation is implicit flow control: yes, and stronger.** UDP → dispatcher still blocks
  (`transport.c:22-31`). Dispatcher → sink still drops (`native.c:46-49`). 6onh5 adds one more coupling: the
  dispatcher parks on its own UDP send buffer (`udp.c:128-131`). The rule "decoupling without explicit
  backpressure turns upstream waits into drops after AEAD" still applies. Any placement change must ship B1/B2.
- **~1.7 ms receiver headroom at 500 Mbit/s: yes.** `native/api.c`, `wire_flow` and the 16-entry default are
  unchanged, so W30's P1 figures (54/57 frames + 16 + 16) still apply. The `rx_fiber` refinement makes the margin
  worse, not better: one wake may write up to 256 notices for one flow, although the client drains concurrently.
- **Timer-lateness premise of u19cz.21: yes, with a larger figure.** W30's P3 measured ~25% under load average
  ~24. P5 today, under load ~5, gives ~50% for condvars and ~25% for a kevent timeout. Lateness is systematic, and
  its proportion depends on host state. Only `NOTE_CRITICAL` is consistently precise (4.2).

### 3.4 What W30's token now has to absorb

W30's rule O5 required exactly one waiter on the shared set. Since u3hqy, fipsd starts up to four detached
pollers on it (`sched.c:614-617`). A token rollout would first have to reduce them to one, which is `u19cz.24`'s
fix anyway. On Darwin, P7 shows the extra pollers are not idle bystanders: each readiness wakes all of them.

## 4. Measurements (probes, this lane)

Sources, commands and raw outputs are in Appendix A. macOS: M4 Max (10P+4E), macOS 27.0, AC power, under
`lockf /tmp/w41-mac-perf.lock caffeinate -ims`, with load average 4.7–14 and no I-instr build overlapping any
reported run (a 1 Hz sampler discarded and repeated overlapped blocks). Linux: the shared HVF VM, 10 vCPU,
Ubuntu 24.04, under `flock /tmp/w41-perf.lock`, load 0.0–0.6.

### 4.1 P4: what one readiness costs, by delivery shape (no libgo)

The receiver gets one datagram per period through one of these paths:

- `spin:0`: a dedicated poller thread plus a worker condvar. This is libgo today.
- `spin:N`: the same, but the worker spins N µs before parking, and the poller signals only a parked worker.
- `user`: the same as `spin:0`, but the worker parks on its own kqueue/eventfd (`EVFILT_USER`).
- `one`: the worker blocks in kqueue/epoll itself.

Values are receiver CPU in µs per event (poller plus worker thread CPU), shown as forward / reverse order.

| Period | `spin:0` (today) | `spin:5` | `spin:20` | `spin:100` | `user` | `one` |
|---|---|---|---|---|---|---|
| macOS 1000 µs | 8.68 / 8.08 | 12.70 / 13.14 | 27.50 / 28.23 | 107.47 / 107.70 | 7.89 / 7.73 | **5.12 / 5.33** |
| macOS 96 µs (≈100 Mbit/s) | 7.71 / 7.19 | 12.26 / 12.29 | 27.93 / 26.86 | 98.75 / 98.65 | 7.39 / 7.10 | **4.00 / 3.86** |
| macOS 20 µs (≈500 Mbit/s) | 7.03 / 7.50 | 11.45 / 11.60 | 22.16 / 22.46 | 22.65 / 22.64 | 7.32 / 6.57 | **3.95 / 3.81** |
| Linux VM 1000 µs | 18.10 / 16.74 | — | 40.58 / 41.51 | — | 17.16 / 18.29 | **7.00 / 6.84** |
| Linux VM 96 µs | 11.87 / 12.12 | — | 32.06 / 32.71 | — | 12.39 / 15.05 | **3.95 / 3.86** |
| Linux VM 20 µs | 6.87 / 7.06 | — | 18.56 / 18.71 | — | 7.09 / 7.03 | **2.55 / 2.71** |

Second wakes per event for the spin variants:

- `spin:20`: 1.000 at 96 µs; 0.12 (macOS) and 0.27 (Linux) at 20 µs.
- `spin:100`: 0.013–0.019 at 96 µs; 0.000 at 20 µs.

Latency p50: `one` 4–8 µs against `spin:0` 7–12 µs on macOS; 6–22 µs against 17–45 µs on the VM.

Reading:

1. Removing the second hop saves 38–47% of the receiver CPU per readiness on macOS and 60–67% on the VM (means
   of the two orders), at every rate.
2. Notifying through `EVFILT_USER`/eventfd costs about the same as a condvar signal: macOS −12% to +4%; VM −5% to
   +24%, the latter one outlier at 96 µs, 15.05 µs. A poll-set wake source is not a CPU penalty at the median.
3. Spin-then-park pays its budget on every event that arrives later than the budget. It elides the wake only when
   events arrive faster than that, which is exactly when the target is usually running already and libgo skips
   the signal anyway (P6 `busy`). It never beats `spin:0` on CPU per event.

### 4.2 P5: Darwin timed-wait lateness (wake time minus deadline, µs, p50; forward / reverse order)

| Method | 200 µs | 1 ms | 5 ms |
|---|---|---|---|
| `abs`: condvar with REALTIME abstime (libgo today) | 108 / 104 | 506 / 506 | 2505 / 1884 |
| `rel`: `pthread_cond_timedwait_relative_np` (W26 candidate) | 113 / 104 | 506 / 506 | 2505 / 2155 |
| `kev`: kevent relative timeout (W30 token holder) | 54 / 54 | 255 / 256 | 1257 / 1258 |
| `tmr`: `EVFILT_TIMER NOTE_NSECONDS` | 116 / 121 | 520 / 520 | 1851 / 1380 |
| `lw0`/`lw50`: `+NOTE_LEEWAY`, `ext[1]` = 0 / 50 µs (kevent64) | 114–123 | 516–520 | 1401–1524 |
| **`crit`: `+NOTE_CRITICAL`** | **12 / 18** | **22 / 25** | **25 / 27** |

`crit` p99 was 32–38 µs at 200 µs and 1 ms, and 133–344 µs at 5 ms. One 5 ms sample reached a 3,996 µs maximum.
In a short smoke run, setting the thread to `QOS_CLASS_USER_INTERACTIVE` did not change any condvar or kevent
figure (`rel+ui` 263 µs at 1 ms). Consequences:

- The W26 "relative condvar plus skip" idea is wrong on Darwin twice over: the relative condvar is as late as the
  REALTIME one.
- `NOTE_LEEWAY` cannot rescue the W30 token holder, because it is apparently ignored.
- `NOTE_CRITICAL` meets W30's pre-gate (≤50 µs at 1 ms) by a factor of 2.

### 4.3 P6: context switches per readiness through base libgo (in-process, no root)

A reader fiber `gof_read`s from a socketpair, fed by a busy-spaced pthread writer every 1 ms (1,000 events).
Process context switches come from `task_events_info.csw` (macOS) or `/proc/self/task/*/status` (Linux).
Values are forward / reverse order.

| Workers | `idle` (untimed read) | `timed` (1 s read timeout: `park_until`, like `go_select_timeout`) | `busy` (a yielding fiber keeps the worker running) |
|---|---|---|---|
| 1 | 2.139 / 2.111 | 2.139 / 2.146 | 1.364 / 1.579 |
| 2 | 2.190 / 2.128 | **3.098 / 3.165** | 1.286 / 1.404 |

Receiver CPU per event with 2 workers is 8.2–9.3 µs untimed against 12.5–13.8 µs timed.

- This reproduces wave 27's Linux trace (2.005 wakes per idle readiness) on macOS without root.
- It **quantifies u19cz.21**: with two workers, `sleepers_add` (`sched.c:479-486`) signals the idle worker on
  every timed park on Darwin. That costs one more wake and about 4 µs per park. fipsd parks with a timeout on both
  the dispatcher (`context.c:211`, whenever a peer timer exists) and `rx_fiber` (`native/api.c:1159`, a 1 s
  expiry tick).
- The busy column confirms that when the target worker is running, today's path costs one wake.

### 4.4 P7: several waiters on one kqueue/epoll

K threads block on one set; there is one one-shot readiness per ms. Values are context switches per readiness
(forward / reverse order).

| K | macOS kqueue | Linux epoll |
|---|---|---|
| 1 | 1.166 / 1.120 | 1.002 / 1.008 |
| 2 | 2.974 / 2.889 | 1.014 / 1.010 |
| 3 | 4.151 / 4.170 | 1.018 / 1.015 |
| 4 | 5.335 / 5.125 | 1.022 / 1.024 |

kqueue wakes every waiter (each extra waiter adds 1.2–1.8 switches per readiness), whereas epoll wakes one. So on
a 14-core Mac, production fipsd (3 pollers since u3hqy) pays about four poller-side switches per readiness on top
of the worker wake. The harness never sees this, because it pins 2 workers and so 1 poller. Filed as `u19cz.24`.

## 5. Architectures

Each option is assessed on five points:

- what it fixes;
- the wave 26/27 failure modes: (F-starve) readiness starvation when every worker runs yielding fibers, and
  (F-decouple) loss when stages decouple without backpressure;
- its interaction with the wake claim (q9lp0) and targeted wakes (y1y8n), and TSan;
- Windows;
- cost.

### (a) W30: netpoll token + backstop poller; home workers + work-conserving wake

- **Mechanism.** One idle worker at a time holds a token and blocks in the shared set. It runs the first
  readied fiber itself. A retained poller thread takes the token after Δb (1–10 ms) without a holder. Homes
  route the remaining wakes.
- **Fixes.** u19cz.18 at idle, *when the readied fiber can run on the holder*. u19cz.21 through the holder's
  kevent timer. u19cz.10 through homes.
- **Weaknesses found now:**
  - O2 runs the first readied fiber on whichever worker holds the token, regardless of home or affinity. At
    moderate rates that is a transient, random layout per readiness: the same pathology W30 blames for the
    stealing round-4 regression. Honouring the home instead brings back two wakes.
  - Only one worker polls. With 14 workers and many fds, every readiness for a fiber that lives elsewhere still
    costs two wakes.
  - Its holder timeout is a kevent timeout, 25% late (P5), unless it uses `NOTE_CRITICAL`.
  - The backstop is a periodic timed wait, so on Darwin it is itself late by 25–50%.
  - It requires the extra pollers gone first (3.4).
- **F-starve:** solved by the backstop, bounded at about 11 ms. **F-decouple:** the homes need B1/B2.
- **q9lp0/y1y8n/TSan:** claims unchanged. Token transitions under `S.mu`; latched interrupt. Eight rules
  (O1–O8) and four new races.
- **Windows:** keeps the IOCP poller; homes still apply.
- **Cost:** high. About 700 lines in libgo plus about 150 in fipsd; a global state machine.

### (b) Worker-owned pollers (tokio/Go-style ownership; recommended)

- **Mechanism.**
  - Each POSIX worker owns a poll set (kqueue/epoll) holding a wake source: `EVFILT_USER` ident 0, or an
    eventfd. On Darwin it also holds a deadline timer (`EVFILT_TIMER|NOTE_CRITICAL|NOTE_NSECONDS`, one-shot).
  - A waiting fiber arms its (fd, direction) one-shot on the set of the worker it parks on. A later stage arms it
    on the fiber's home instead.
  - An idle worker blocks in its own set; its timeout is the earliest sleeper deadline. Its readiness callback
    runs between fibers, and `cur_worker()` makes the existing wake path enqueue locally (`sched.c:1012`): one
    wake per idle readiness, with no new routing code.
  - A busy worker harvests its own set nonblocking at the top of its loop, once at least `T_poll` (100 µs) has
    passed since its last harvest, and always before idling. It reuses the `gof_now_ns()` read that is already
    there (`sched.c:742`).
  - Notifying an idle worker writes its wake source, deduplicated by `wake_pending` as today. No dedicated poller
    threads exist on POSIX.
- **Fixes.**
  - u19cz.18: readiness wakes exactly the worker whose fiber is waiting.
  - u19cz.24: there is no shared set, so no herd and no partition misrouting.
  - u19cz.21: the precise Darwin timer, and the redundant-signal skip becomes valid there.
- **Placement is unchanged.** The fiber's affinity today is the worker it last ran on, which is the worker it
  parked on, so today's poller already enqueues it there (`sched.c:1053-1056`). u19cz.10 is a later layer: arm on
  the home's set.
- **F-starve:**
  - A worker whose fibers keep yielding harvests every `T_poll`.
  - A worker stuck in a noncooperative quantum delays only its own fibers' readiness. Those fibers would queue
    behind it today anyway (affinity routing), so this is no worse than today. It is bounded by the W30 F2
    contract (Q_max 2 ms).
  - W26's busy-loop prototype failed because a busy worker harvested *everyone's* readiness from the shared set
    and queued it behind its own quanta. Owned sets make that impossible.
- **F-decouple:** no stage boundary moves, so the kernel buffer keeps its role.
- **q9lp0:** the claims are unchanged; only *which* queue a `claim == 2` fiber enters (local) and *how* an idle
  worker is notified change.
- **y1y8n:** strictly stronger, because only the owner can observe its readiness.
- **TSan:** the readied fiber still crosses threads only through `rq_mu` queue operations (`sched.c:280-315`).
  kqueue/epoll/eventfd carry no data. The new syscalls on worker threads must read `errno` through the qdoh7
  `no_sanitize("thread")` accessor (`netpoll_epoll.c:16`).
- **New races to test:**
  - a push between the final idle check and blocking (the wake source latches);
  - an fd armed on worker A after a timeout, then re-armed on B (stale one-shots must be harmless and removed on
    close);
  - stop while workers block in their sets.
- **Windows:** unchanged. IOCP and its poller threads stay, `#if !defined(_WIN32)`. IOCP's own idiom (idle
  workers dequeue the port, wake-one LIFO) is a natural later analogue (e3).
- **Cost:** moderate. Stage 1 (idle wait) is about 250 lines; stage 2 (owned netpoll) about 550 lines plus an
  `fdwait` owner bitmask; no fipsd change.

### (c) Spin-then-park or wake elision, keeping the dedicated poller

- **Mechanism.** The worker spins briefly on a flag before parking; the poller signals only parked workers.
- **Fixes:** nothing at idle (P4: 1.000 wakes per event at 96 µs with a 20 µs spin). It elides wakes only at
  ≤20 µs inter-arrival, where today's path already avoids most second wakes because the target is running (P6
  `busy`).
- **Cost of the trial:** +4.5 to +100 µs CPU per event (P4). On HVF a spinning vCPU also takes host time from
  sibling VMs.
- **Failure modes:** CPU per datagram is a primary metric, so this fails it.
- **Verdict:** rejected by measurement. The residual elision "skip the signal if the target is running" already
  exists (`wake_worker_locked`, `sched.c:119-123`).

### (d) Restructure fipsd so that placement matters less

- **(d1) Dispatcher-owned UDP receive (run to completion).**
  - *Mechanism.* The dispatcher reads its UDP sockets nonblocking at the top of each turn, within its 64-event
    budget, and waits on fd readiness as one more select source. This mirrors upstream's `rx_loop`, which does
    recv and dispatch in one task.
  - *Removes:* the UDP fiber, the 64-slot transport channel and one allocation per datagram.
  - *Backpressure* becomes inherent: the dispatcher reads only what it can admit, so the backlog stays in the
    kernel. This is W30's B1, for the ingress side, for free.
  - *Does not change thread wakes:* readiness still has to reach the dispatcher's worker. It is complementary to
    (b), not a substitute.
  - *Conflicts with u19cz.10:* ingress can no longer move off the dispatcher's worker. Today they share a worker
    anyway, so nothing is lost now.
  - *Needs* a libgo "select on fd readiness" case.
  - *Windows:* overlapped receives would have to be issued by the dispatcher. That is a different shape from POSIX.
  - *Cost:* moderate to high.
- **(d2) Sharded dispatchers (per peer or link).** The dispatcher's state is single-threaded by design: peer
  table, sessions, routing, timers. Upstream also runs one `rx_loop`, so parity argues against this. The cost is
  very high, with a broad correctness risk. Rejected for this epic.
- **(d3) Batching at stage boundaries (u19cz.12, u19cz.20).** W26/W27 showed that coarser handoffs move backlog
  into user space and sharpen bursts. This is admissible only when datagram-bounded (W30 B3), and only after
  wakes are fixed, when its CPU gain becomes visible. It does not address placement.

### (e) Other credible options

- **(e1) Go-style M/P split.** Any thread holding an idle P may poll and run. This is the complete answer to "the
  thread that sees readiness runs the fiber", but it re-plumbs worker TLS (`S.worker_key`), per-thread TSan
  contexts (`W->tsan_fiber`) and Windows thread fibers. The cost is very high, and (b) delivers the same wake count
  for fibers that stay put.
- **(e2) io_uring per worker (Linux).** It has the same ownership model as (b), with completions instead of
  readiness. It could later become a backend of (b). Its kernel-version spread and the absence of a macOS
  counterpart keep it out of scope.
- **(e3) Windows: idle workers dequeue the IOCP themselves** (`GetQueuedCompletionStatusEx`, with
  `PostQueuedCompletionStatus` to notify). This is wake-one by the kernel, and the Windows analogue of (b). File
  it once (b) is accepted on POSIX.
- **(e4) Fewer timed parks in fipsd.** `rx_fiber`'s 1 s timeout exists only for `expire()` (`native/api.c:1182`).
  A separate 1 Hz expiry timer would stop it paying the Darwin extra wake per receive wake (P6). This is cheap
  and partial, and stage 1 makes it unnecessary.

### 5.1 Comparison

| | (a) token + homes | **(b) owned pollers** | (c) spin | (d1) run to completion |
|---|---|---|---|---|
| Wakes per idle readiness | 1 if it runs on the holder, else 2 | **1** | 2 (1 only at very high rates) | 2 |
| Darwin herd / misrouting (u19cz.24) | needs pollers = 1 first | **gone by construction** | unchanged | unchanged |
| u19cz.21 | holder timer only; condvar waiters unchanged | **every idle wait precise** | no | no |
| Readiness bound when every worker is busy | Δb + 10 ms (backstop) | `T_poll` + quantum of the owner | today's | today's |
| Placement side effects | random first fiber per readiness | **none** (parking worker = affinity) | none | ingress pinned to dispatcher |
| New threads or timers | backstop thread with timed waits | none (pollers removed on POSIX) | none | none |
| Measured on available hardware | partly | **wake counts and CPU, both OSes** | rejected | CPU only |
| Cost | high | moderate | low | moderate to high |

## 6. Recommendation

**Adopt (b): worker-owned pollers on POSIX, in three libgo stages and one optional fipsd layer.**

Why (b) and not (a):

- (b) makes the thread that observes a readiness the one that runs its fiber, for every fiber and every worker
  count. Wake count and placement agree by construction.
- It needs no backstop, so no new timed wakes, and no global token.
- It absorbs u19cz.21 and u19cz.24.
- Its first stage (the Darwin idle wait) is independently useful, small, and measurable on this Mac now.

(a)'s first-fiber-local rule contradicts the placement it ships with. Its backstop is the kind of timer P5 shows
Darwin runs late.

Order and scope:

- u19cz.10 (placement) is deliberately last, and opt-in. With (b) in place it reduces to choosing *which* worker's
  set a fiber arms on (its home), plus W30's work-conserving rule for fiber-to-fiber wakes and B1/B2. Its benefit
  (throughput and high-rate tails) is exactly the claim this hardware cannot settle.
- (d1) is a separate fipsd option to evaluate after stage 2, on CPU per datagram.

### 6.1 Rules for stages 1–2

- **R1. Idle wait in the owned set.**
  1. Under `S.mu`, the existing final idle check (`sched.c:763-806`) runs unchanged. The worker then records
     `in_poll = 1`, `idle_until` = deadline (`UINT64_MAX` when untimed), and drops `S.mu`.
  2. It blocks in its own set, with the deadline as a one-shot `EVFILT_TIMER NOTE_CRITICAL` (Darwin) or an
     `epoll_pwait2` ns timeout (Linux; otherwise ms rounded up).
  3. On return, under `S.mu`, it clears `in_poll`, `idle_until` and `wake_pending`, then re-checks.
  4. In stage 1 the set holds only the wake source and the timer. Stage 2 adds fds.
- **R2. Notification.** `wake_worker_locked` triggers the wake source when `in_poll`, and signals the condvar
  otherwise. `wake_pending` deduplicates both. `wake_all_locked` (stop, last fiber) reaches every set. The wake
  source latches, so a trigger between dropping `S.mu` and blocking is not lost.
- **R3. Timer notification.**
  - With precise waits (Linux monotonic condvar, Darwin `NOTE_CRITICAL`), `sleepers_add` skips the signal when
    every idle worker's `idle_until` is ≤ the new deadline. That is the existing skip, extended to Darwin by
    setting the precision flag that `cv_monotonic` plays today.
  - Otherwise it notifies **each** idle worker whose `idle_until` is later than the new deadline. This is W30's
    O6, and it fixes the `wake_one_locked` hole W30 found.
- **R4. Arming (stage 2).** A wait arms (fd, direction) one-shot on `cur_worker()`'s set. `fdwait` records, per
  direction, the owner it armed on and a 64-bit mask of every set ever armed. If another waiter of the same
  direction already has it armed elsewhere, the existing owner is kept: `ready_locked` wakes all waiters of that
  direction (`io.c:316-333`), and remote ones are enqueued through `gof_sched_make_runnable` from the owner's
  thread. `gof_netpoll_close` deletes from every set in the mask.
- **R5. Busy harvest (stage 2).** At loop top, if `now - last_harvest ≥ T_poll` (100 µs), the worker polls its
  set with zero timeout; readied fibers go to its own queue. It always harvests before the idle check.
  `T_poll` is a time bound, not a turn count, unlike the W26 prototype.
- **R6. No dedicated pollers on POSIX** in this mode (`GOF_POLL=worker`); `poller_main` is not started. Windows is
  unchanged. `gof_sched_make_runnable_from_poller` is unused on POSIX in this mode.
- **R7. Lock order** stays `io_mu → S.mu`. The ready callback runs on the worker thread between fibers, with
  `io_mu` held as today (`io.c:335-339`) and `S.mu` not held.

## 7. Acceptance on the hardware we have

### 7.1 Metrics, from most to least robust

| ID | Metric | How | A/A resolution measured here | Settles |
|---|---|---|---|---|
| M1 | **Wakes per readiness** | libgo wake statistics (I-instr's opt-in `gof_wake_stats`, `GOF_SCHED_STATS=1`: `sig_poller`, `sig_sleepers`, `wasted_wakes`, `poll_returns`) in deterministic tests; plus P6's context switches per readiness | P6: 2.08–2.28 across 8 runs, paired \|Δ\| ≤ 0.045 | u19cz.18, u19cz.21, u19cz.24 mechanism |
| M2 | **Deterministic scheduler tests** | ctest, count-based (no tight timing): starvation, lost-wake, stop, timer-skip, re-arm/close | pass/fail | correctness of every stage |
| M3 | **Synthetic microbenchmarks** linked against the candidate libgo | P4/P6 shape: CPU per readiness, latency p50 | P4 at 96 µs: paired Δ −0.14..+0.02 µs on ~7.4 (≤2%); at 1000 µs −0.83..+0.09 µs on ~8.6 (≤10%) | magnitude of the saving per readiness |
| M4 | **CPU per delivered datagram, fixed-100, alternating locked pairs** | `perf_loopback.py --pairs c-c --runs 1 --paced-rate 100 --paced-seconds 8 --latency-samples 300`, fresh pair per run, odd rounds A→B and even rounds B→A, **paired same-round differences** | macOS: paired median −0.5% (send) and +0.5% (receive); single pairs −2.28..+3.72 µs on ~30 µs; arm medians up to +5.2% apart | daemon-level CPU effect ≥ 2% |
| M5 | Fixed-500 loss, paced ceilings, latency tails | the same harness | macOS today: 0/6 pairs ≥1% loss per arm; worst 0.754% vs 0.216% | **only on quiet hardware** (7.3) |

**Decision rules for M4:**

- Use at least 8 alternating pairs per arm.
- A CPU change counts only if the paired median moves by at least 2%, **and** at least 7 of 8 paired differences
  have the same sign (sign test, p ≈ 0.035).
- Arm medians are never compared directly: the A/A shows a 5.2% spurious receive difference between identical
  binaries.
- Each block starts with a fresh A/A of at least 4 pairs, and fails the block if the A/A paired median exceeds ±1%.

### 7.2 A/A gate run on this Mac (2026-12-15, 08:13–08:18 PST)

Base `fipsd` from a Release build of `0d990723e` (`/opt/homebrew/opt/llvm/bin/clang`, `-DFIPS_ENABLE_BENCH=ON
-DGO_WARNINGS_AS_ERRORS=ON` plus the plan's base flags), against a byte-identical copy (`cmp` clean). Six rounds:
odd rounds A then B, even rounds B then A. Per arm per round: one fixed-100 pair (8 s) and one fixed-500 pair
(4 s), 300 latency samples each. Load average 5–14 (the VMs were up). The first attempt was aborted because lane
I-instr started a `-j8` build during round 2; its results are discarded, and the rerun used the overlap sampler
(Appendix A.5).

| Round | A send / recv µs/dgram | B send / recv | B−A send / recv | Loss % @100 A / B | Loss % @500 A / B | Receiver flow-queue drops @500 A / B |
|---:|---|---|---|---|---|---|
| 1 | 28.92 / 28.44 | 29.64 / 32.16 | +0.72 / +3.72 | 0.000 / 0.000 | 0.101 / 0.209 | 0 / 0 |
| 2 | 33.72 / 33.24 | 31.44 / 33.12 | −2.28 / −0.12 | 0.000 / 0.000 | 0.006 / 0.216 | 0 / 47 |
| 3 | 34.80 / 33.12 | 34.89 / 33.45 | +0.09 / +0.33 | 0.000 / 0.260 | 0.084 / 0.180 | 4 / 0 |
| 4 | 30.48 / 31.08 | 29.88 / 31.08 | −0.60 / 0.00 | 0.000 / 0.000 | 0.004 / 0.016 | 0 / 0 |
| 5 | 29.28 / 29.04 | 28.92 / 28.92 | −0.36 / −0.12 | 0.000 / 0.000 | 0.754 / 0.000 | 0 / 0 |
| 6 | 29.28 / 28.92 | 29.76 / 29.40 | +0.48 / +0.48 | 0.000 / 0.000 | 0.032 / 0.037 | 0 / 0 |

Summary:

- Fixed-100 medians: send 29.88 vs 29.82, receive 30.06 vs 31.62 (arm A vs arm B).
- Paired B−A median: send −0.13 µs (−0.5%), receive +0.16 µs (+0.5%).
- Fixed-500: 0/6 pairs at ≥1% loss in either arm; median 0.058% vs 0.109%; worst 0.754% vs 0.216%.
- This window passes W30's fixed-500 A/A criteria (≤1/8 failing pairs, medians within 0.2 pp). Paced searches
  were not run.

Synthetic A/A, run in the same lock hold (copies `wake-A`/`wake-B` and `wakecount-A`/`wakecount-B`, alternating):

| Round | `spin:0` 1000 µs A / B (µs/ev) | `spin:0` 96 µs A / B | P6 2 workers idle, csw/ev A / B |
|---:|---|---|---|
| 1 | 9.23 / 8.40 | 7.45 / 7.32 | 2.174 / 2.201 |
| 2 | 8.61 / 8.11 | 7.15 / 7.14 | 2.108 / 2.125 |
| 3 | 7.99 / 8.08 | 7.38 / 7.40 | 2.100 / 2.076 |
| 4 | 9.51 / 9.60 | 7.74 / 7.60 | 2.278 / 2.233 |

For comparison, wave 40 measured on this host under load 11–22 (perf.md, Wave 40): paired send deltas of −12.7 to
+18.8 µs, and a 10.9% worst fixed-100 loss. **The gate is a property of the window, not of the machine:** re-run
it at the start of every block.

### 7.3 Which claims need quieter hardware, and how they stay opt-in

| Claim | Decidable here? | Until quieter hardware |
|---|---|---|
| Wakes per readiness fall (stages 1, 2), the herd disappears (stage 0) | **Yes**: M1/M2 on macOS and the VM | — |
| CPU per datagram falls ≥2–5% at 100 Mbit/s | **Yes on macOS** in a gated window (M4). **Indicative on the VM**: wave 40's VM fixed-100 medians agreed within 1.5% across matrices, but run a VM A/A first | — |
| No high-rate loss regression (fixed-500, paced) for stages 1–2 | **macOS only, in a gated window**; never on the VM | Stages 1–2 move no buffer, stage boundary or placement, so W30's predictive rule (4.5 there) expects them tail-neutral. Flip the default per OS only after a macOS block passes; keep the environment switch (`GOF_IDLE_WAIT=condvar`, `GOF_POLL=thread`) for one release. |
| Linux high-rate tails for any stage | **No** | Record as unverified. Stages 1–2 may default on Linux on M1–M4 alone, because they are tail-neutral by construction. Placement must not. |
| Placement (u19cz.10) improves throughput or tails without loss | **No** | `FIPSD_PLACEMENT=1`, `gof_set_home` callers opt-in only. Default off until two quiet-window blocks on macOS **and** a Linux run on hardware without HVF vCPU exits. Provisioning that needs the user's approval. |

### 7.4 Timing discipline (lesson from this lane)

Builds outside the perf lock can overlap another lane's timing; that happened here. Two options:

- take the lock for builds as well (this lane's builds did); or
- run a 1 Hz build-activity sampler inside the timed script and discard overlapping blocks. This is what
  `aa.sh` and `probes.sh` do (Appendix A.5).

Wave 42 should adopt one of them in the shared plan.

## 8. Staged plan

Every stage is one behaviour change, opt-in by environment variable until accepted, built on the previous
accepted stage. Every stage keeps the standing gates:

- libgo TSan 51/51, plus `GoFiber(TsanMigrationTest|SchedWakeTest|ChanExtTestW8|IoIdleMultiPollerTestW4)`
  `--repeat until-fail:10` on macOS and Linux, run **with the stage's variable on**;
- FIPS `^Fips` under macOS ASan/UBSan Debug and TSan;
- Linux GCC Release `-Werror`, 0 warnings;
- Windows build, 0 warnings;
- the static checkers;
- no raised timeouts.

Count-based tests read I-instr's `gof_wake_stats` (wave 41 `wave41/instr`, bead u19cz.23). If that API lands
under different names, map the fields.

| Stage | Change (opt-in) | New tests | Go | No-go |
|---|---|---|---|---|
| **0. u19cz.24** | (i) libgo: a poller wake routes by `w_affinity` whatever the poller index, removing the partition-first fallback (`sched.c:1051-1061`). (ii) fipsd: default `pollers = 1` (`runtime.c:540-548`); `cfg.pollers` explicit still honoured. Behaviour change without a variable, because it restores the effective pre-wave-31 default that every earlier measurement used. | `GoFiberPollerRouteTest`: `GOF_NPOLLERS=3`, `GOF_NWORKERS=4`, a reader fiber that last ran on worker 3; 200 readinesses ⇒ every run on worker 3 (role stats `on_worker`). `FipsdRuntimeWorkersTest` extension: default pollers 1. | Before and after, P6 with `GOF_NPOLLERS=3 GOF_NWORKERS=4` on macOS: base predicted at ≈5 csw per readiness from P7 (not measured in this lane; measure it as the before figure). With stage 0, fipsd with `FIPSD_WORKERS` unset reports 1 poller (`runtime.c:640`), and P6 at 1 poller stays at 2.1 ± 0.15. Route test 200/200 on worker 3. | Route test fails, or any standing gate. |
| **1. Darwin owned idle wait (u19cz.21)**, `GOF_IDLE_WAIT=kqueue` (Darwin; ignored elsewhere) | R1–R3 with a set containing only the wake source and the timer. The precision flag enables the `sleepers_add` skip on Darwin. Removes the REALTIME conversion (`sched.c:816-827`). | (1) `GoFiberIdleWaitSkipTest`: 2 workers, 1,000 timed parks whose deadlines are later than the idle worker's ⇒ `sig_sleepers` ≤ 10 and `wasted_wakes` ≤ 10. (2) `GoFiberIdleWaitDeadlineTest`: untimed idle worker; a new 2 ms sleeper must fire (e08s7 shape) ⇒ fired, `timed_late_ns` p50 ≤ 200 µs (loose for CI; P5 says ~25 µs). (3) Earlier deadline while worker 1 is in a timed wait and worker 0 idle untimed ⇒ both notified (R3/O6). (4) Stop with every worker in kevent ⇒ `gof_sched_run` returns (last-fiber `wake_all`). (5) Push between idle check and block (seam) ⇒ no lost wake. | macOS: P6 `timed` with 2 workers ≤ 2.25 csw/readiness (from 3.10–3.17). In-process timer lateness p50 ≤ 50 µs at 1 ms. M4 fixed-100, ≥8 pairs: paired median CPU ≤ −3% on **both** endpoints with ≥7/8 same sign (expected from P6 and wave 40: one wake plus the `gettimeofday` path per park). Fixed-500 in the same block: ≥1%-loss pairs ≤ base + 1 of 8. | Any test fails; csw not reduced; paired CPU median > −1% on either endpoint; or a fixed-500 regression beyond the block's own A/A spread. |
| **2. Owned netpoll (u19cz.18, supersedes 0-i)**, `GOF_POLL=worker` (POSIX) | R4–R7: fds in per-worker sets, busy harvest every `T_poll` = 100 µs, no poller threads. Linux idle wait uses `epoll_pwait2` in the same set. | (1) `GoFiberOwnedPollIdleTest`: 1,000 spaced readinesses ⇒ `sig_poller` = 0, P6 csw per readiness ≤ 1.2. (2) **W26 starvation case:** W = 1, 2, 4 workers each running a yielding fiber, plus one I/O reader ⇒ all 200 readinesses observed, max latency ≤ 5 ms. (3) Independence: worker 0 runs a 50 ms non-yielding spin while a reader parked on worker 1 gets 20 readinesses ⇒ each observed within 5 ms. (4) Stale arm: a reader times out on worker 0, then waits on worker 1; the fd fires ⇒ one run, no double enqueue (claim stats). (5) Close and reuse: close the fd, reopen the same number, wait ⇒ no stale readiness. (6) Stop while every worker blocks in its set. (7) All `GoFiberIo*` suites with the variable on. | P6 idle ≤ 1.2 csw per readiness on macOS and the Linux VM (from 2.1/2.0); wake-bracket probe (perf.md wave 27) ≤ 1.1 thread wakes per readiness. M3: P4-equivalent receiver CPU per readiness ≤ 60% of stage 1's. M4 macOS fixed-100: paired median ≤ −5% vs stage 1 on both endpoints (≥7/8). Linux VM fixed-100 (indicative, after a VM A/A of ≥4 pairs within ±1.5%): ≤ −5%. Busy-harvest overhead: harvests with 0 events ≤ 10k/s per busy worker. | Starvation or independence test fails or exceeds its bound; csw > 1.3; paired CPU median > −2%; any macOS fixed-500 regression beyond the block A/A. |
| **3. Placement (u19cz.10)**, `FIPSD_PLACEMENT=1` | `gof_set_home`/`gof_spawn_home` (W30 5.2); R4 arms on the home's set; W30's work-conserving fiber-to-fiber rule (variant 2a); fipsd roles; B1 sink-aware admission; B2 (I-instr's split counter). | W30's stage-2 tests, plus: a homed UDP reader that parked while running on worker 0 is readied on its home's set (`sig_poller` 0, `on_worker[home]`). | W30 stage 2 go criteria, on **quiet hardware only** (7.3), plus M1: still ≤ 1.2 csw per idle readiness. | W30 stage 2 no-go. |
| **4. (d1) Dispatcher-owned UDP receive**, `FIPSD_RX_INLINE=1` (POSIX) | libgo fd-readiness select case; the dispatcher drains UDP within its budget. | Transport-ownership and stop tests; a bounded-admission test: with the dispatcher stalled, the backlog stays in the kernel (the socket's `SO_NREAD`/`FIONREAD` grows, no user-space queue). | M4 receiver ≤ −5% vs stage 2; tails as stage 2. | As stage 2. |

**Wave 41's implementation lanes should take stages 0 and 1 first.** Both are small, both are decidable now on
this Mac with M1–M4, and stage 1's per-worker kqueue, wake source and timer are the substrate stage 2 extends.
Stage 2 is the next wave's main item. Stage 3 waits for its hardware.

## 9. The deferred items

| Item | Where it fits now |
|---|---|
| u19cz.21 | Stage 1. P5 replaces W30's leeway pre-gate: `NOTE_CRITICAL` measured 22–25 µs at 1 ms; `NOTE_LEEWAY` showed no effect. |
| u19cz.24 (new) | Stage 0 now; superseded on POSIX by stage 2. |
| u19cz.12 | Unchanged from W30: datagram-bounded only, after stage 2. (d1) may make it moot for UDP. |
| u19cz.20 | **Changed premise:** now live on macOS as well (3.2), so it needs a macOS gate too. After stage 2, flush at k ≤ 4 or before park. |
| nostrc-ov6k4 | Unchanged: Linux only, after the wake stages, on quieter hardware. |

## 10. Risks and open questions

- **The busy-harvest interval `T_poll`.** 100 µs bounds the added readiness latency for a busy worker's own fds.
  Stage 2 test (2) pins it, and stage 2's statistics show the harvest rate. If its syscall cost shows up in M4, a
  run-queue-length trigger can replace the pure time bound.
- **A noncooperative quantum on the owner.** Readiness waits for the owner's next scheduling point. This is no
  worse than today (affinity routing), but no longer hidden. W30's F2 (`max_quantum_ns` ≤ 2 ms from I-instr's role
  statistics) becomes a contract that stage 2 reports per role.
- **One fd, two sets.** Under R4, a fiber that times out on worker A and re-waits on B leaves a stale one-shot on
  A. It is harmless (empty waiter queues), but it costs a wake. If tests show it often, delete on timeout.
- **Darwin `NOTE_CRITICAL` power cost.** It opts out of timer coalescing. It applies only to idle workers with a
  pending deadline, the same deadlines that run today, now on time. Its battery impact is not measured.
- **The VM as a CPU instrument.** P4 on the VM is stable at the median, but wave 26/27 VM tails are not. Use the
  VM for M1–M3 and an indicative M4 only.
- **I-instr's counters** are this design's test oracle; their final names may differ from the fields quoted here.

## Appendix A. Probes: sources, commands, cleanup

Scratch: `/Users/bizarro/Documents/Projects/nostrc-wt/w41-design-scratch` (macOS) and `~/w41-design` (VM). Both
were deleted afterwards, along with the Release build tree `../w41-design-build`. The libgo-linked probe used that
tree's `libgo/libgo_fiber.a` and `libgo/libnostrgo.a`, built from `0d990723e`.

Build (macOS):

```sh
B=/Users/bizarro/Documents/Projects/nostrc-wt/w41-design-build
S=/Users/bizarro/Documents/Projects/nostrc-wt/w41-design
lockf /tmp/w41-mac-perf.lock cmake -S "$S" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=/opt/homebrew/opt/llvm/bin/clang -DFIPS_ENABLE_BENCH=ON -DGO_WARNINGS_AS_ERRORS=ON \
  -DBUILD_FIPS=ON -DBUILD_APPS=OFF -DBUILD_RELAYD=OFF -DBUILD_LIBHANAMI=OFF -DBUILD_LIBMARMOT=OFF \
  -DBUILD_MARMOT_GOBJECT=OFF -DBUILD_NOSTR_GOBJECT=OFF -DBUILD_NOSTR_GTK=OFF -DSIGNET_ENABLE=OFF \
  -DWITH_NOSTRDB=OFF -DLIBNOSTR_WITH_NOSTRDB=OFF
lockf /tmp/w41-mac-perf.lock ninja -C "$B" -j8 fipsd fipsd_perf_native libgo/libgo_fiber.a libgo/libnostrgo.a
cc -O2 -Wall -Wextra -o wake wake.c -lpthread
cc -O2 -Wall -Wextra -o timer timer.c
cc -O2 -Wall -Wextra -o herd herd.c -lpthread
cc -std=c11 -O2 -Wall -Wextra -I"$S/libgo/fiber/include" -I"$B/libgo/include" wakecount.c \
  "$B/libgo/libgo_fiber.a" "$B/libgo/libnostrgo.a" /opt/homebrew/lib/libnsync.dylib -lpthread -o wakecount
cp "$B/fipsd/fipsd" fipsd-A && cp fipsd-A fipsd-B && cmp fipsd-A fipsd-B
cp "$B/fipsd/tests/fipsd_perf_native" driver
for p in wake wakecount; do cp $p $p-A; cp $p $p-B; done
```

Runs (macOS): `lockf /tmp/w41-mac-perf.lock caffeinate -ims ./aa.sh` (A/A gate and synthetic A/A), then
`lockf /tmp/w41-mac-perf.lock caffeinate -ims ./probes.sh` (P4–P7), then `python3 aa_summary.py aa`.

Linux VM (P4, P7):

```sh
COPYFILE_DISABLE=1 tar --no-xattrs -cf - wake.c herd.c | ssh bizarro@192.168.64.3 \
  'mkdir -p ~/w41-design && cd ~/w41-design && tar -xmf - && rm -f ._* &&
   flock /tmp/w41-build.lock sh -c "cc -O2 -Wall -Wextra -o wake wake.c -lpthread && cc -O2 -Wall -Wextra -o herd herd.c -lpthread" &&
   flock /tmp/w41-perf.lock sh -c "for p in 1000 96 20; do for m in spin:0 spin:20 user one; do ./wake \$m \$p; done;
     for m in one user spin:20 spin:0; do ./wake \$m \$p; done; done;
     for k in 1 2 3 4; do ./herd \$k 1000 1000; done; for k in 4 3 2 1; do ./herd \$k 1000 1000; done"'
ssh bizarro@192.168.64.3 'rm -rf -- "$HOME/w41-design"'
```

The `QOS_CLASS_USER_INTERACTIVE` smoke run in 4.2: `for m in rel abs kev crit; do ./timer $m 1000 100 ui; done`.


### A.1 P4 `wake.c` (macOS and Linux)

```c
/* P4: cost of delivering one socket readiness to a worker thread.
 * Modes: one        worker blocks in kqueue/epoll itself (token-holder path)
 *        user       as spin:0, but the worker parks on its own kqueue/epoll
 *                   (EVFILT_USER / eventfd) instead of a condvar: the
 *                   per-worker-poller and kqueue-idle-wait notification path.
 *        spin:<us>  dedicated poller thread + worker condvar (libgo today when
 *                   us=0); the worker first spins <us> on an atomic flag and the
 *                   poller signals only a worker that has actually parked
 *                   (wake elision). spin:0 == today's two-hop path.
 * Writer: one 8-byte timestamped datagram every <period_us>, busy-spaced.
 * Reports per event: receiver CPU (poller+worker, CLOCK_THREAD_CPUTIME_ID),
 * condvar signals (second wakes), worker parks, and send->handled latency. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/event.h>
#else
#include <sys/epoll.h>
#include <sys/eventfd.h>
#endif

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }
static uint64_t thread_cpu_ns(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }

static int mode_user, wfd;
#ifndef __APPLE__
static int efd = -1;
#endif
static int fds[2], pfd, nevents, period_us, spin_us, mode_one;
static uint64_t *lat; static atomic_int handled;
static atomic_int ready, parked; static int pending;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static atomic_int stop; static uint64_t cpu_poller, cpu_worker; static long signals, parks;

static void arm(void) {
#ifdef __APPLE__
  struct kevent k; EV_SET(&k, fds[0], EVFILT_READ, EV_ADD | EV_ENABLE | EV_ONESHOT, 0, 0, NULL);
  if (kevent(pfd, &k, 1, NULL, 0, NULL) != 0) { perror("kevent arm"); exit(1); }
#else
  struct epoll_event e = {.events = EPOLLIN | EPOLLET | EPOLLONESHOT, .data.fd = fds[0]};
  if (epoll_ctl(pfd, EPOLL_CTL_MOD, fds[0], &e) != 0 && epoll_ctl(pfd, EPOLL_CTL_ADD, fds[0], &e) != 0) { perror("epoll arm"); exit(1); }
#endif
}
static int wait_ready(int timeout_ms) {
#ifdef __APPLE__
  struct kevent k; struct timespec ts = {timeout_ms / 1000, (timeout_ms % 1000) * 1000000L};
  return kevent(pfd, NULL, 0, &k, 1, timeout_ms < 0 ? NULL : &ts);
#else
  struct epoll_event e; return epoll_wait(pfd, &e, 1, timeout_ms);
#endif
}
static void user_setup(void) {
#ifdef __APPLE__
  wfd = kqueue(); struct kevent k; EV_SET(&k, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL); kevent(wfd, &k, 1, NULL, 0, NULL);
#else
  wfd = epoll_create1(0); efd = eventfd(0, EFD_NONBLOCK); struct epoll_event e = {.events = EPOLLIN, .data.fd = efd}; epoll_ctl(wfd, EPOLL_CTL_ADD, efd, &e);
#endif
}
static void user_trigger(void) {
#ifdef __APPLE__
  struct kevent k; EV_SET(&k, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL); kevent(wfd, &k, 1, NULL, 0, NULL);
#else
  uint64_t one = 1; (void)!write(efd, &one, sizeof one);
#endif
}
static void user_wait(void) {
#ifdef __APPLE__
  struct kevent k; kevent(wfd, NULL, 0, &k, 1, NULL);
#else
  struct epoll_event e; if (epoll_wait(wfd, &e, 1, -1) == 1) { uint64_t v; (void)!read(efd, &v, sizeof v); }
#endif
}
static void drain(void) {
  uint64_t ts;
  for (;;) {
    ssize_t r = recv(fds[0], &ts, sizeof ts, 0);
    if (r != (ssize_t)sizeof ts) break;
    int i = atomic_fetch_add(&handled, 1);
    if (i < nevents) lat[i] = now_ns() - ts;
  }
}
static void *poller(void *a) {
  (void)a; uint64_t c0 = thread_cpu_ns();
  while (!atomic_load(&stop)) {
    if (wait_ready(100) <= 0) continue;
    atomic_store(&ready, 1);
    if (atomic_load(&parked)) {
      pthread_mutex_lock(&mu);
      if (atomic_load(&parked) && !pending) { pending = 1; ++signals; if (mode_user) user_trigger(); else pthread_cond_signal(&cv); }
      pthread_mutex_unlock(&mu);
    }
  }
  cpu_poller = thread_cpu_ns() - c0; return NULL;
}
static void *worker(void *a) {
  (void)a; uint64_t c0 = thread_cpu_ns();
  arm();
  while (atomic_load(&handled) < nevents) {
    if (mode_one) {
      if (wait_ready(100) <= 0) continue;
      ++parks; /* every blocking kevent/epoll entry that returned an event */
    } else {
      uint64_t until = now_ns() + (uint64_t)spin_us * 1000;
      while (!atomic_load_explicit(&ready, memory_order_acquire) && spin_us && now_ns() < until) {
#if defined(__aarch64__)
        __asm__ volatile("yield");
#endif
      }
      if (!atomic_load(&ready)) {
        pthread_mutex_lock(&mu);
        atomic_store(&parked, 1);
        while (!atomic_load(&ready)) {
          ++parks;
          if (mode_user) { pthread_mutex_unlock(&mu); user_wait(); pthread_mutex_lock(&mu); }
          else pthread_cond_wait(&cv, &mu);
          pending = 0;
        }
        atomic_store(&parked, 0);
        pthread_mutex_unlock(&mu);
      }
      atomic_store(&ready, 0);
    }
    drain();
    arm();
  }
  cpu_worker = thread_cpu_ns() - c0; return NULL;
}
static int cmp(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
int main(int argc, char **argv) {
  if (argc < 3) { fprintf(stderr, "usage: wake one|spin:<us> <period_us> [events]\n"); return 2; }
  mode_one = !strcmp(argv[1], "one"); mode_user = !strcmp(argv[1], "user");
  if (mode_user) user_setup();
  if (!mode_one && !mode_user && sscanf(argv[1], "spin:%d", &spin_us) != 1) return 2;
  period_us = atoi(argv[2]);
  nevents = argc > 3 ? atoi(argv[3]) : (int)(1000000 / period_us);
  if (nevents < 1000) nevents = 1000;
  if (nevents > 50000) nevents = 50000;
  lat = calloc((size_t)nevents, sizeof *lat);
  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, fds)) { perror("socketpair"); return 1; }
  fcntl(fds[0], F_SETFL, O_NONBLOCK);
#ifdef __APPLE__
  pfd = kqueue();
#else
  pfd = epoll_create1(0);
#endif
  pthread_t p = 0, w;
  if (!mode_one) pthread_create(&p, NULL, poller, NULL);
  pthread_create(&w, NULL, worker, NULL);
  usleep(20000);
  uint64_t t0 = now_ns();
  for (int i = 0; i < nevents; ++i) {
    uint64_t target = t0 + (uint64_t)i * period_us * 1000;
    while (now_ns() < target) { }
    uint64_t ts = now_ns();
    while (send(fds[1], &ts, sizeof ts, 0) != (ssize_t)sizeof ts) { if (errno != ENOBUFS && errno != EAGAIN) { perror("send"); return 1; } }
  }
  pthread_join(w, NULL);
  atomic_store(&stop, 1);
  if (p) pthread_join(p, NULL);
  qsort(lat, (size_t)nevents, sizeof *lat, cmp);
  double n = nevents;
  printf("%-8s period=%4dus n=%5d cpu/ev=%7.2fus (poller %6.2f worker %6.2f) signals/ev=%.3f parks/ev=%.3f lat p50=%7.1fus p99=%8.1fus\n",
         argv[1], period_us, nevents, (cpu_poller + cpu_worker) / n / 1e3, cpu_poller / n / 1e3, cpu_worker / n / 1e3,
         signals / n, parks / n, lat[nevents / 2] / 1e3, lat[(size_t)(nevents * 0.99)] / 1e3);
  return 0;
}
```

### A.2 P5 `timer.c` (macOS)

```c
/* P5 (macOS): lateness of an unsignalled timed wait, wake time minus intended
 * deadline (CLOCK_MONOTONIC). Methods:
 *   rel      pthread_cond_timedwait_relative_np
 *   abs      libgo today: monotonic remaining -> CLOCK_REALTIME abstime
 *   kev      kevent() relative timeout on an empty kqueue (wave 30 P3)
 *   tmr      EVFILT_TIMER NOTE_NSECONDS one-shot, default leeway
 *   crit     EVFILT_TIMER NOTE_NSECONDS|NOTE_CRITICAL
 *   lw0      EVFILT_TIMER NOTE_NSECONDS|NOTE_LEEWAY, ext[1]=0 (kevent64)
 *   lw50     EVFILT_TIMER NOTE_NSECONDS|NOTE_LEEWAY, ext[1]=50us
 * Usage: timer <method> <wait_us> [count] [ui]   (ui: QOS_CLASS_USER_INTERACTIVE) */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <time.h>
#include <pthread/qos.h>
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }
static int cmp(const void *a, const void *b) { int64_t x = *(const int64_t *)a, y = *(const int64_t *)b; return x < y ? -1 : x > y; }
int main(int argc, char **argv) {
  if (argc < 3) return 2;
  const char *m = argv[1]; int64_t w = atoll(argv[2]) * 1000; int n = argc > 3 ? atoi(argv[3]) : 500;
  int qos = argc > 4 && !strcmp(argv[4], "ui");
  if (qos && pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0)) { perror("qos"); return 1; }
  int64_t *late = calloc((size_t)n, sizeof *late);
  pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
  int kq = kqueue();
  for (int i = 0; i < n; ++i) {
    uint64_t t0 = now_ns(), dl = t0 + (uint64_t)w;
    if (!strcmp(m, "rel") || !strcmp(m, "abs")) {
      pthread_mutex_lock(&mu);
      struct timespec ts;
      if (!strcmp(m, "rel")) { ts.tv_sec = w / 1000000000; ts.tv_nsec = w % 1000000000; pthread_cond_timedwait_relative_np(&cv, &mu, &ts); }
      else { struct timespec r; clock_gettime(CLOCK_REALTIME, &r); uint64_t a = (uint64_t)r.tv_sec * 1000000000ull + r.tv_nsec + (uint64_t)w;
             ts.tv_sec = a / 1000000000ull; ts.tv_nsec = a % 1000000000ull; pthread_cond_timedwait(&cv, &mu, &ts); }
      pthread_mutex_unlock(&mu);
    } else if (!strcmp(m, "kev")) {
      struct kevent k; struct timespec ts = {w / 1000000000, w % 1000000000};
      kevent(kq, NULL, 0, &k, 1, &ts);
    } else {
      struct kevent64_s k = {0}, out;
      uint32_t ff = NOTE_NSECONDS; uint64_t leeway = 0;
      if (!strcmp(m, "crit")) ff |= NOTE_CRITICAL;
      else if (!strcmp(m, "lw0")) ff |= NOTE_LEEWAY;
      else if (!strcmp(m, "lw50")) { ff |= NOTE_LEEWAY; leeway = 50000; }
      else if (strcmp(m, "tmr")) return 2;
      EV_SET64(&k, 1, EVFILT_TIMER, EV_ADD | EV_ONESHOT, ff, w, 0, 0, leeway);
      if (kevent64(kq, &k, 1, &out, 1, 0, NULL) != 1) { perror("kevent64"); return 1; }
    }
    late[i] = (int64_t)(now_ns() - dl);
  }
  qsort(late, (size_t)n, sizeof *late, cmp);
  printf("%-5s%s wait=%5lldus n=%d late p50=%6.1fus p99=%7.1fus max=%7.1fus\n", m, qos ? "+ui" : "   ", (long long)(w / 1000), n,
         late[n / 2] / 1e3, late[(size_t)(n * 0.99)] / 1e3, late[n - 1] / 1e3);
  return 0;
}
```

### A.3 P6 `wakecount.c` (links base libgo)

```c
/* P6: context switches per readiness through base libgo (no tracing, no root).
 * One reader fiber gof_read()s 1-byte datagrams from a socketpair; a plain
 * pthread writer sends one every <period_us>, busy-spaced (it never blocks, so
 * it adds ~no context switches). Optional "busy": a second fiber gof_yield()s
 * in a loop until the reader finishes (saturated worker; wave 26 starvation
 * shape). Counts process context switches over the event window: macOS
 * task_events_info.csw, Linux sum of /proc/self/task/<tid>/status ctxt
 * switches. Also process CPU minus the writer's thread CPU, per event.
 * "timed": the reader waits with a 1 s timeout (gof_recvfrom), i.e. through
 * gof_sched_park_until -> sleepers_add, like go_select_timeout in fipsd.
 * Usage: wakecount <workers> <period_us> <events> [busy|timed] */
#define _GNU_SOURCE
#include <libgo/fiber.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#else
#include <dirent.h>
#endif
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }
static long csw(void) {
#ifdef __APPLE__
  task_events_info_data_t e; mach_msg_type_number_t c = TASK_EVENTS_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&e, &c) != KERN_SUCCESS) return -1;
  return e.csw;
#else
  long total = 0; DIR *d = opendir("/proc/self/task"); struct dirent *de; char path[300], line[256];
  while ((de = readdir(d))) {
    if (de->d_name[0] == '.') continue;
    snprintf(path, sizeof path, "/proc/self/task/%s/status", de->d_name);
    FILE *f = fopen(path, "r"); if (!f) continue;
    while (fgets(line, sizeof line, f)) { long v; if (sscanf(line, "voluntary_ctxt_switches: %ld", &v) == 1 || sscanf(line, "nonvoluntary_ctxt_switches: %ld", &v) == 1) total += v; }
    fclose(f);
  }
  closedir(d); return total;
#endif
}
static uint64_t proc_cpu_ns(void) { struct rusage r; getrusage(RUSAGE_SELF, &r);
  return (uint64_t)(r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1000000000ull + (uint64_t)(r.ru_utime.tv_usec + r.ru_stime.tv_usec) * 1000ull; }
static uint64_t thread_cpu_ns(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }
static int fds[2], nevents, period_us; static atomic_int done, go_flag;
static long c0, c1; static uint64_t p0, p1, wcpu;
static int timed;
static void reader(void *a) { (void)a; char b;
  for (int i = 0; i < nevents; ++i)
    if ((timed ? gof_recvfrom(fds[0], &b, 1, 0, NULL, NULL, 1000) : gof_read(fds[0], &b, 1)) != 1) { perror("read"); exit(1); }
  atomic_store(&done, 1); }
static void busy(void *a) { (void)a; while (!atomic_load(&done)) gof_yield(); }
static void *writer(void *a) { (void)a; uint64_t t_0 = thread_cpu_ns();
  while (!atomic_load(&go_flag)) { }
  usleep(50000);
  c0 = csw(); p0 = proc_cpu_ns(); uint64_t w0 = thread_cpu_ns(); uint64_t t0 = now_ns();
  for (int i = 0; i < nevents; ++i) { uint64_t tg = t0 + (uint64_t)i * period_us * 1000; while (now_ns() < tg) { } char b = 1; send(fds[1], &b, 1, 0); }
  while (!atomic_load(&done)) { }
  c1 = csw(); p1 = proc_cpu_ns(); wcpu = thread_cpu_ns() - w0; (void)t_0; return NULL; }
static void starter(void *a) { (void)a; atomic_store(&go_flag, 1); }
int main(int argc, char **argv) {
  if (argc < 4) return 2;
  int workers = atoi(argv[1]); period_us = atoi(argv[2]); nevents = atoi(argv[3]);
  int with_busy = argc > 4 && !strcmp(argv[4], "busy"); timed = argc > 4 && !strcmp(argv[4], "timed");
  gof_set_nworkers(workers); gof_set_npollers(1);
  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, fds)) return 1;
  gof_init(0);
  pthread_t w; pthread_create(&w, NULL, writer, NULL);
  gof_spawn(reader, NULL, 0);
  if (with_busy) gof_spawn(busy, NULL, 0);
  gof_spawn(starter, NULL, 0);
  gof_run();
  pthread_join(w, NULL);
  double n = nevents;
  printf("workers=%d period=%5dus n=%d %-5s csw/ev=%.3f rx_cpu/ev=%.2fus\n", workers, period_us, nevents, with_busy ? "busy" : timed ? "timed" : "idle",
         (c1 - c0) / n, ((double)(p1 - p0) - (double)wcpu) / n / 1e3);
  return 0;
}
```

### A.4 P7 `herd.c` (macOS and Linux)

```c
/* P7: K threads block in kevent/epoll_wait on ONE kqueue/epfd (libgo's shared
 * set with npollers=K); one one-shot readiness per <period_us>. Counts process
 * context switches per readiness (the writer busy-spaces, so ~0 of its own):
 * ~2 means one waiter woke (and re-blocked), ~2K means all K did.
 * Usage: herd <K> <period_us> <events> */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <sys/event.h>
#else
#include <dirent.h>
#include <sys/epoll.h>
#endif
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }
static long csw(void) {
#ifdef __APPLE__
  task_events_info_data_t e; mach_msg_type_number_t c = TASK_EVENTS_INFO_COUNT;
  task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&e, &c); return e.csw;
#else
  long total = 0; DIR *d = opendir("/proc/self/task"); struct dirent *de; char path[300], line[256];
  while ((de = readdir(d))) { if (de->d_name[0] == '.') continue;
    snprintf(path, sizeof path, "/proc/self/task/%s/status", de->d_name); FILE *f = fopen(path, "r"); if (!f) continue;
    while (fgets(line, sizeof line, f)) { long v; if (sscanf(line, "voluntary_ctxt_switches: %ld", &v) == 1 || sscanf(line, "nonvoluntary_ctxt_switches: %ld", &v) == 1) total += v; }
    fclose(f); }
  closedir(d); return total;
#endif
}
static int fds[2], pfd; static atomic_int got, stop; static atomic_long empty;
static void arm(void) {
#ifdef __APPLE__
  struct kevent k; EV_SET(&k, fds[0], EVFILT_READ, EV_ADD | EV_ENABLE | EV_ONESHOT, 0, 0, NULL); kevent(pfd, &k, 1, NULL, 0, NULL);
#else
  struct epoll_event e = {.events = EPOLLIN | EPOLLET | EPOLLONESHOT, .data.fd = fds[0]};
  if (epoll_ctl(pfd, EPOLL_CTL_MOD, fds[0], &e)) epoll_ctl(pfd, EPOLL_CTL_ADD, fds[0], &e);
#endif
}
static void *waiter(void *a) { (void)a; char b[8];
  while (!atomic_load(&stop)) {
#ifdef __APPLE__
    struct kevent k; struct timespec ts = {0, 200000000}; int n = kevent(pfd, NULL, 0, &k, 1, &ts);
#else
    struct epoll_event k; int n = epoll_wait(pfd, &k, 1, 200);
#endif
    if (n == 1) { while (recv(fds[0], b, sizeof b, 0) > 0) atomic_fetch_add(&got, 1); arm(); }
    else if (!atomic_load(&stop)) atomic_fetch_add(&empty, 1);
  }
  return NULL; }
int main(int argc, char **argv) {
  if (argc < 4) return 2;
  int k = atoi(argv[1]), period = atoi(argv[2]), n = atoi(argv[3]);
  socketpair(AF_UNIX, SOCK_DGRAM, 0, fds); fcntl(fds[0], F_SETFL, O_NONBLOCK);
#ifdef __APPLE__
  pfd = kqueue();
#else
  pfd = epoll_create1(0);
#endif
  arm();
  pthread_t t[16]; for (int i = 0; i < k; ++i) pthread_create(&t[i], NULL, waiter, NULL);
  usleep(50000);
  long c0 = csw(); uint64_t t0 = now_ns();
  for (int i = 0; i < n; ++i) { while (now_ns() < t0 + (uint64_t)i * period * 1000) { } char b = 1; send(fds[1], &b, 1, 0); }
  while (atomic_load(&got) < n) { }
  long c1 = csw();
  atomic_store(&stop, 1); for (int i = 0; i < k; ++i) pthread_join(t[i], NULL);
  printf("waiters=%d period=%dus n=%d csw/readiness=%.3f empty-returns=%ld\n", k, period, n, (c1 - c0) / (double)n, atomic_load(&empty));
  return 0;
}
```

### A.5 A/A gate driver `aa.sh` (with the build-overlap sampler)

```sh
#!/bin/sh
# A/A noise gate: base fipsd vs a byte-identical copy, alternating rounds
# (odd A,B; even B,A); then synthetic-probe A/A on identical copies.
# Run under: lockf /tmp/w41-mac-perf.lock caffeinate -ims ./aa.sh
# A 1 Hz sampler records other-lane build activity (lane I-instr builds outside
# the lock); a round that overlaps any is discarded and repeated.
D=/Users/bizarro/Documents/Projects/nostrc-wt/w41-design-scratch
H=/Users/bizarro/Documents/Projects/nostrc-wt/w41-design/fipsd/tests/perf_loopback.py
cd "$D" || exit 1
mkdir -p aa; : > busy.ts
building() { pgrep -fl "w41-instr" | grep -Eq "clang|cc1|ninja|cmake --build|cmake -S"; }
( while [ -e "$D/aa.sh" ]; do building && date +%s >> "$D/busy.ts"; sleep 1; done ) &
SAMPLER=$!
trap 'kill $SAMPLER 2>/dev/null' EXIT
wait_quiet() { while building; do sleep 5; done; sleep 5; }
dirty_since() { awk -v s="$1" '$1 >= s {f=1} END {exit !f}' busy.ts; }
note() { echo "# $(date +%T) load: $(sysctl -n vm.loadavg)"; }
run() { # arm rate seconds tag
  python3 "$H" --fipsd "$D/fipsd-$1" --rust "$D/fipsd-$1" --native-tool "$D/driver" --pairs c-c --runs 1 \
    --paced-rate "$2" --paced-seconds "$3" --latency-samples 300 --work-dir "$D/work" --output "$D/aa/$4.json" > "$D/aa/$4.log" 2>&1
  echo "$4 rc=$?"
}
r=1
while [ $r -le 6 ]; do
  wait_quiet; note; start=$(date +%s)
  if [ $((r % 2)) -eq 1 ]; then order="A B"; else order="B A"; fi
  for arm in $order; do run $arm 100 8 "r$r-$arm-100"; run $arm 500 4 "r$r-$arm-500"; done
  if dirty_since "$start"; then echo "# round $r overlapped an I-instr build: discarded, repeating"; rm -f aa/r$r-*; continue; fi
  r=$((r + 1))
done
r=1
while [ $r -le 4 ]; do
  wait_quiet; start=$(date +%s)
  if [ $((r % 2)) -eq 1 ]; then order="A B"; else order="B A"; fi
  out=""
  for arm in $order; do
    out="$out
micro r$r $arm $(./wake-$arm spin:0 1000 2000)
micro r$r $arm $(./wake-$arm spin:0 96 10000)
micro r$r $arm $(./wakecount-$arm 2 1000 1000)"
  done
  if dirty_since "$start"; then echo "# micro round $r overlapped a build: repeating"; continue; fi
  echo "$out"; r=$((r + 1))
done
note
```

### A.6 Probe matrix `probes.sh`

```sh
#!/bin/sh
# P4-P7 matrix, each cell in forward then reverse order.
# Run under: lockf /tmp/w41-mac-perf.lock caffeinate -ims ./probes.sh
D=/Users/bizarro/Documents/Projects/nostrc-wt/w41-design-scratch
cd "$D" || exit 1
: > busy2.ts
building() { pgrep -fl "w41-instr" | grep -Eq "clang|cc1|ninja|cmake --build|cmake -S"; }
( while [ -e "$D/probes.sh" ]; do building && date +%s >> "$D/busy2.ts"; sleep 1; done ) &
SAMPLER=$!
trap 'kill $SAMPLER 2>/dev/null' EXIT
wait_quiet() { while building; do sleep 5; done; sleep 3; }
block() { # name, then commands as args; retried if it overlapped a build
  name=$1; shift
  while :; do
    wait_quiet; start=$(date +%s); out=$("$@" 2>&1)
    if awk -v s="$start" '$1 >= s {f=1} END {exit !f}' busy2.ts; then echo "# $name overlapped a build: repeating"; continue; fi
    echo "## $name  $(date +%T) load $(sysctl -n vm.loadavg)"; echo "$out"; break
  done
}
p4() { for p in 1000 96 20; do
  for m in spin:0 spin:5 spin:20 spin:100 user one; do ./wake $m $p; done
  for m in one user spin:100 spin:20 spin:5 spin:0; do ./wake $m $p; done; done; }
p5() { for w in 200 1000 5000; do
  for m in abs rel kev tmr crit lw0 lw50; do ./timer $m $w 500; done
  for m in lw50 lw0 crit tmr kev rel abs; do ./timer $m $w 500; done; done; }
p6() { for k in 1 2; do for v in idle timed busy; do ./wakecount $k 1000 1000 $v; done; for v in busy timed idle; do ./wakecount $k 1000 1000 $v; done; done; }
p7() { for k in 1 2 3 4; do ./herd $k 1000 1000; done; for k in 4 3 2 1; do ./herd $k 1000 1000; done; }
block P4 p4
block P5 p5
block P6 p6
block P7 p7
```

### A.7 A/A summary `aa_summary.py`

```python
"""Summarise the A/A gate: per round and arm, fixed-100 CPU per delivered
datagram (sender/receiver) and loss; fixed-500 loss and receiver drops."""
import json, statistics as st, sys, glob, os
d = sys.argv[1] if len(sys.argv) > 1 else 'aa'
rows = {}
for f in sorted(glob.glob(f'{d}/r*-*.json')):
    r, arm, rate = os.path.basename(f)[:-5].split('-')
    run = json.load(open(f))['runs'][0][0]
    cpu = [c['us_per_delivered_datagram'] for c in run['cpu']]
    drops = run.get('native_counters', [{}, {}])[1].get('native.drop_flow_queue_full', 0)
    rows[(int(r[1:]), arm, int(rate))] = dict(send=cpu[0], recv=cpu[1], loss=run['loss_fraction'] * 100,
                                             p99=run['loaded_one_way']['p99_us'], drops=drops,
                                             thr=run['throughput_mbps'])
rounds = sorted({k[0] for k in rows})
print('round | A send/recv µs | B send/recv µs | B−A send/recv | A/B loss% @100 | A/B loss% @500 | A/B rx drops @500')
dS, dR = [], []
for r in rounds:
    a, b = rows[(r, 'A', 100)], rows[(r, 'B', 100)]
    a5, b5 = rows[(r, 'A', 500)], rows[(r, 'B', 500)]
    dS.append(b['send'] - a['send']); dR.append(b['recv'] - a['recv'])
    print(f"{r} | {a['send']:.2f} / {a['recv']:.2f} | {b['send']:.2f} / {b['recv']:.2f} | {dS[-1]:+.2f} / {dR[-1]:+.2f} | "
          f"{a['loss']:.3f} / {b['loss']:.3f} | {a5['loss']:.3f} / {b5['loss']:.3f} | {a5['drops']} / {b5['drops']}")
for arm in 'AB':
    s = [rows[(r, arm, 100)]['send'] for r in rounds]; v = [rows[(r, arm, 100)]['recv'] for r in rounds]
    l5 = [rows[(r, arm, 500)]['loss'] for r in rounds]
    print(f"arm {arm}: fixed-100 median send/recv {st.median(s):.2f} / {st.median(v):.2f} (min-max send {min(s):.2f}-{max(s):.2f}, recv {min(v):.2f}-{max(v):.2f}); "
          f"fixed-500 median/worst loss {st.median(l5):.3f}% / {max(l5):.3f}%, pairs >=1%: {sum(x >= 1 for x in l5)}/{len(l5)}")
ms = st.median([rows[(r,'A',100)]['send'] for r in rounds]); mr = st.median([rows[(r,'A',100)]['recv'] for r in rounds])
print(f"paired B−A send: median {st.median(dS):+.2f} µs ({100*st.median(dS)/ms:+.1f}%), range {min(dS):+.2f}..{max(dS):+.2f}")
print(f"paired B−A recv: median {st.median(dR):+.2f} µs ({100*st.median(dR)/mr:+.1f}%), range {min(dR):+.2f}..{max(dR):+.2f}")
print(f"median arm difference send {100*(st.median([rows[(r,'B',100)]['send'] for r in rounds])/ms-1):+.1f}%, recv {100*(st.median([rows[(r,'B',100)]['recv'] for r in rounds])/mr-1):+.1f}%")
```

### A.8 Raw outputs

P4–P7 macOS (`probes.sh`, 08:20–08:21 PST; the first P4 attempt overlapped an I-instr build and was repeated automatically):

```text
## P4  08:20:07 load { 4.67 7.50 7.91 }
spin:0   period=1000us n= 1000 cpu/ev=   8.68us (poller   4.33 worker   4.35) signals/ev=0.999 parks/ev=0.999 lat p50=   12.0us p99=    32.0us
spin:5   period=1000us n= 1000 cpu/ev=  12.70us (poller   4.15 worker   8.55) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    29.0us
spin:20  period=1000us n= 1000 cpu/ev=  27.50us (poller   4.04 worker  23.46) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    17.0us
spin:100 period=1000us n= 1000 cpu/ev= 107.47us (poller   4.08 worker 103.39) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    20.0us
user     period=1000us n= 1000 cpu/ev=   7.89us (poller   4.03 worker   3.87) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    19.0us
one      period=1000us n= 1000 cpu/ev=   5.12us (poller   0.00 worker   5.12) signals/ev=0.000 parks/ev=1.000 lat p50=    8.0us p99=    13.0us
one      period=1000us n= 1000 cpu/ev=   5.33us (poller   0.00 worker   5.33) signals/ev=0.000 parks/ev=1.000 lat p50=    8.0us p99=    23.0us
user     period=1000us n= 1000 cpu/ev=   7.73us (poller   3.95 worker   3.78) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    27.0us
spin:100 period=1000us n= 1000 cpu/ev= 107.70us (poller   4.14 worker 103.56) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    21.0us
spin:20  period=1000us n= 1000 cpu/ev=  28.23us (poller   4.30 worker  23.92) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    21.0us
spin:5   period=1000us n= 1000 cpu/ev=  13.14us (poller   4.38 worker   8.76) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    33.0us
spin:0   period=1000us n= 1000 cpu/ev=   8.08us (poller   4.07 worker   4.01) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    22.0us
spin:0   period=  96us n=10416 cpu/ev=   7.71us (poller   3.89 worker   3.83) signals/ev=1.000 parks/ev=1.000 lat p50=   10.0us p99=    19.0us
spin:5   period=  96us n=10416 cpu/ev=  12.26us (poller   3.91 worker   8.35) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    19.0us
spin:20  period=  96us n=10416 cpu/ev=  27.93us (poller   4.33 worker  23.60) signals/ev=1.000 parks/ev=1.000 lat p50=   10.0us p99=    22.0us
spin:100 period=  96us n=10416 cpu/ev=  98.75us (poller   2.87 worker  95.88) signals/ev=0.013 parks/ev=0.013 lat p50=    7.0us p99=    14.0us
user     period=  96us n=10416 cpu/ev=   7.39us (poller   3.75 worker   3.64) signals/ev=1.000 parks/ev=1.000 lat p50=    9.0us p99=    20.0us
one      period=  96us n=10416 cpu/ev=   4.00us (poller   0.00 worker   4.00) signals/ev=0.000 parks/ev=1.000 lat p50=    5.0us p99=    16.0us
one      period=  96us n=10416 cpu/ev=   3.86us (poller   0.00 worker   3.86) signals/ev=0.000 parks/ev=1.000 lat p50=    4.0us p99=    13.0us
user     period=  96us n=10416 cpu/ev=   7.10us (poller   3.59 worker   3.50) signals/ev=1.000 parks/ev=1.000 lat p50=    7.0us p99=    19.0us
spin:100 period=  96us n=10416 cpu/ev=  98.65us (poller   2.82 worker  95.83) signals/ev=0.019 parks/ev=0.019 lat p50=    6.0us p99=    18.0us
spin:20  period=  96us n=10416 cpu/ev=  26.86us (poller   3.68 worker  23.18) signals/ev=1.000 parks/ev=1.000 lat p50=    9.0us p99=    19.0us
spin:5   period=  96us n=10416 cpu/ev=  12.29us (poller   3.96 worker   8.34) signals/ev=1.000 parks/ev=1.000 lat p50=    9.0us p99=    24.0us
spin:0   period=  96us n=10416 cpu/ev=   7.19us (poller   3.59 worker   3.59) signals/ev=1.000 parks/ev=1.000 lat p50=    7.0us p99=    21.0us
spin:0   period=  20us n=50000 cpu/ev=   7.03us (poller   3.61 worker   3.42) signals/ev=0.988 parks/ev=0.988 lat p50=    8.0us p99=    22.0us
spin:5   period=  20us n=50000 cpu/ev=  11.45us (poller   3.55 worker   7.90) signals/ev=0.993 parks/ev=0.993 lat p50=    7.0us p99=    17.0us
spin:20  period=  20us n=50000 cpu/ev=  22.16us (poller   2.61 worker  19.55) signals/ev=0.125 parks/ev=0.125 lat p50=    5.0us p99=    18.0us
spin:100 period=  20us n=50000 cpu/ev=  22.65us (poller   2.67 worker  19.98) signals/ev=0.000 parks/ev=0.000 lat p50=    6.0us p99=    11.0us
user     period=  20us n=50000 cpu/ev=   7.32us (poller   3.84 worker   3.48) signals/ev=0.990 parks/ev=0.990 lat p50=    9.0us p99=    20.0us
one      period=  20us n=50000 cpu/ev=   3.95us (poller   0.00 worker   3.95) signals/ev=0.000 parks/ev=0.993 lat p50=    6.0us p99=    16.0us
one      period=  20us n=50000 cpu/ev=   3.81us (poller   0.00 worker   3.81) signals/ev=0.000 parks/ev=0.999 lat p50=    7.0us p99=    10.0us
user     period=  20us n=50000 cpu/ev=   6.57us (poller   3.31 worker   3.26) signals/ev=0.998 parks/ev=0.998 lat p50=    9.0us p99=    15.0us
spin:100 period=  20us n=50000 cpu/ev=  22.64us (poller   2.65 worker  19.99) signals/ev=0.000 parks/ev=0.000 lat p50=    6.0us p99=    12.0us
spin:20  period=  20us n=50000 cpu/ev=  22.46us (poller   2.83 worker  19.63) signals/ev=0.122 parks/ev=0.122 lat p50=    7.0us p99=    16.0us
spin:5   period=  20us n=50000 cpu/ev=  11.60us (poller   3.68 worker   7.92) signals/ev=0.976 parks/ev=0.976 lat p50=    9.0us p99=    40.0us
spin:0   period=  20us n=50000 cpu/ev=   7.50us (poller   3.90 worker   3.60) signals/ev=0.989 parks/ev=0.989 lat p50=   10.0us p99=    21.0us
## P5  08:21:06 load { 6.14 7.37 7.83 }
abs      wait=  200us n=500 late p50= 108.0us p99=  157.0us max= 2122.0us
rel      wait=  200us n=500 late p50= 113.0us p99=  482.0us max= 1017.0us
kev      wait=  200us n=500 late p50=  54.0us p99=  150.0us max=  325.0us
tmr      wait=  200us n=500 late p50= 116.0us p99=  183.0us max=  903.0us
crit     wait=  200us n=500 late p50=  12.0us p99=   34.0us max=  309.0us
lw0      wait=  200us n=500 late p50= 114.0us p99=  219.0us max=  297.0us
lw50     wait=  200us n=500 late p50= 115.0us p99=  204.0us max=  268.0us
lw50     wait=  200us n=500 late p50= 123.0us p99=  168.0us max=  371.0us
lw0      wait=  200us n=500 late p50= 122.0us p99=  130.0us max=  144.0us
crit     wait=  200us n=500 late p50=  18.0us p99=   32.0us max=   43.0us
tmr      wait=  200us n=500 late p50= 121.0us p99=  138.0us max=  280.0us
kev      wait=  200us n=500 late p50=  54.0us p99=   59.0us max=   66.0us
rel      wait=  200us n=500 late p50= 104.0us p99=  113.0us max=  184.0us
abs      wait=  200us n=500 late p50= 104.0us p99=  115.0us max=  129.0us
abs      wait= 1000us n=500 late p50= 506.0us p99=  523.0us max=  528.0us
rel      wait= 1000us n=500 late p50= 506.0us p99=  517.0us max=  605.0us
kev      wait= 1000us n=500 late p50= 255.0us p99=  266.0us max=  300.0us
tmr      wait= 1000us n=500 late p50= 520.0us p99=  537.0us max=  542.0us
crit     wait= 1000us n=500 late p50=  22.0us p99=   36.0us max=   43.0us
lw0      wait= 1000us n=500 late p50= 520.0us p99=  536.0us max=  545.0us
lw50     wait= 1000us n=500 late p50= 519.0us p99=  539.0us max=  553.0us
lw50     wait= 1000us n=500 late p50= 520.0us p99=  539.0us max=  561.0us
lw0      wait= 1000us n=500 late p50= 516.0us p99=  538.0us max=  558.0us
crit     wait= 1000us n=500 late p50=  25.0us p99=   38.0us max=   57.0us
tmr      wait= 1000us n=500 late p50= 520.0us p99=  536.0us max=  542.0us
kev      wait= 1000us n=500 late p50= 256.0us p99=  267.0us max=  272.0us
rel      wait= 1000us n=500 late p50= 506.0us p99=  519.0us max=  535.0us
abs      wait= 1000us n=500 late p50= 506.0us p99=  524.0us max=  531.0us
abs      wait= 5000us n=500 late p50=2505.0us p99= 2520.0us max= 2569.0us
rel      wait= 5000us n=500 late p50=2505.0us p99= 2521.0us max= 2533.0us
kev      wait= 5000us n=500 late p50=1257.0us p99= 1267.0us max= 1279.0us
tmr      wait= 5000us n=500 late p50=1851.0us p99= 2588.0us max= 2808.0us
crit     wait= 5000us n=500 late p50=  25.0us p99=  344.0us max= 3996.0us
lw0      wait= 5000us n=500 late p50=1505.0us p99= 2563.0us max= 3921.0us
lw50     wait= 5000us n=500 late p50=1414.0us p99= 2544.0us max= 3849.0us
lw50     wait= 5000us n=500 late p50=1524.0us p99= 2592.0us max= 3188.0us
lw0      wait= 5000us n=500 late p50=1401.0us p99= 2544.0us max= 4031.0us
crit     wait= 5000us n=500 late p50=  27.0us p99=  133.0us max= 1232.0us
tmr      wait= 5000us n=500 late p50=1380.0us p99= 2545.0us max= 2651.0us
kev      wait= 5000us n=500 late p50=1258.0us p99= 1305.0us max= 1485.0us
rel      wait= 5000us n=500 late p50=2155.0us p99= 2548.0us max= 4190.0us
abs      wait= 5000us n=500 late p50=1884.0us p99= 2632.0us max= 4454.0us
## P6  08:21:22 load { 5.46 7.16 7.75 }
workers=1 period= 1000us n=1000 idle  csw/ev=2.139 rx_cpu/ev=9.11us
workers=1 period= 1000us n=1000 timed csw/ev=2.139 rx_cpu/ev=9.66us
workers=1 period= 1000us n=1000 busy  csw/ev=1.364 rx_cpu/ev=1004.59us
workers=1 period= 1000us n=1000 busy  csw/ev=1.579 rx_cpu/ev=1002.07us
workers=1 period= 1000us n=1000 timed csw/ev=2.146 rx_cpu/ev=9.12us
workers=1 period= 1000us n=1000 idle  csw/ev=2.111 rx_cpu/ev=8.65us
workers=2 period= 1000us n=1000 idle  csw/ev=2.190 rx_cpu/ev=9.32us
workers=2 period= 1000us n=1000 timed csw/ev=3.098 rx_cpu/ev=12.45us
workers=2 period= 1000us n=1000 busy  csw/ev=1.286 rx_cpu/ev=1003.57us
workers=2 period= 1000us n=1000 busy  csw/ev=1.404 rx_cpu/ev=1002.28us
workers=2 period= 1000us n=1000 timed csw/ev=3.165 rx_cpu/ev=13.84us
workers=2 period= 1000us n=1000 idle  csw/ev=2.128 rx_cpu/ev=8.20us
## P7  08:21:35 load { 4.95 6.96 7.66 }
waiters=1 period=1000us n=1000 csw/readiness=1.166 empty-returns=0
waiters=2 period=1000us n=1000 csw/readiness=2.974 empty-returns=0
waiters=3 period=1000us n=1000 csw/readiness=4.151 empty-returns=0
waiters=4 period=1000us n=1000 csw/readiness=5.335 empty-returns=0
waiters=4 period=1000us n=1000 csw/readiness=5.125 empty-returns=0
waiters=3 period=1000us n=1000 csw/readiness=4.170 empty-returns=0
waiters=2 period=1000us n=1000 csw/readiness=2.889 empty-returns=0
waiters=1 period=1000us n=1000 csw/readiness=1.120 empty-returns=0
```

A/A gate log (`aa.sh`, rerun 08:13:58–08:18:30 PST):

```text
# 08:13:58 load: { 14.46 12.21 9.06 }
r1-A-100 rc=0
r1-A-500 rc=0
r1-B-100 rc=0
r1-B-500 rc=0
# 08:14:35 load: { 9.95 11.29 8.86 }
r2-B-100 rc=0
r2-B-500 rc=0
r2-A-100 rc=0
r2-A-500 rc=0
# 08:15:12 load: { 9.98 11.17 8.92 }
r3-A-100 rc=0
r3-A-500 rc=0
r3-B-100 rc=0
r3-B-500 rc=0
# 08:15:48 load: { 9.89 11.04 8.96 }
r4-B-100 rc=0
r4-B-500 rc=0
r4-A-100 rc=0
r4-A-500 rc=0
# 08:16:25 load: { 7.27 10.22 8.75 }
r5-A-100 rc=0
r5-A-500 rc=0
r5-B-100 rc=0
r5-B-500 rc=0
# 08:17:02 load: { 6.94 9.79 8.65 }
r6-B-100 rc=0
r6-B-500 rc=0
r6-A-100 rc=0
r6-A-500 rc=0

micro r1 A spin:0   period=1000us n= 2000 cpu/ev=   9.23us (poller   4.59 worker   4.64) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    29.0us
micro r1 A spin:0   period=  96us n=10000 cpu/ev=   7.45us (poller   3.70 worker   3.75) signals/ev=1.000 parks/ev=1.000 lat p50=   10.0us p99=    16.0us
micro r1 A workers=2 period= 1000us n=1000 idle csw/ev=2.174 rx_cpu/ev=6.98us
micro r1 B spin:0   period=1000us n= 2000 cpu/ev=   8.40us (poller   4.22 worker   4.18) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    30.0us
micro r1 B spin:0   period=  96us n=10000 cpu/ev=   7.32us (poller   3.65 worker   3.66) signals/ev=1.000 parks/ev=1.000 lat p50=   10.0us p99=    16.0us
micro r1 B workers=2 period= 1000us n=1000 idle csw/ev=2.201 rx_cpu/ev=8.00us

micro r2 B spin:0   period=1000us n= 2000 cpu/ev=   8.11us (poller   4.08 worker   4.02) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    25.0us
micro r2 B spin:0   period=  96us n=10000 cpu/ev=   7.14us (poller   3.56 worker   3.59) signals/ev=1.000 parks/ev=1.000 lat p50=   10.0us p99=    16.0us
micro r2 B workers=2 period= 1000us n=1000 idle csw/ev=2.125 rx_cpu/ev=8.26us
micro r2 A spin:0   period=1000us n= 2000 cpu/ev=   8.61us (poller   4.27 worker   4.34) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    27.0us
micro r2 A spin:0   period=  96us n=10000 cpu/ev=   7.15us (poller   3.58 worker   3.57) signals/ev=1.000 parks/ev=1.000 lat p50=   10.0us p99=    15.0us
micro r2 A workers=2 period= 1000us n=1000 idle csw/ev=2.108 rx_cpu/ev=7.88us

micro r3 A spin:0   period=1000us n= 2000 cpu/ev=   7.99us (poller   4.05 worker   3.95) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    23.0us
micro r3 A spin:0   period=  96us n=10000 cpu/ev=   7.38us (poller   3.72 worker   3.66) signals/ev=1.000 parks/ev=1.000 lat p50=    9.0us p99=    17.0us
micro r3 A workers=2 period= 1000us n=1000 idle csw/ev=2.100 rx_cpu/ev=7.79us
micro r3 B spin:0   period=1000us n= 2000 cpu/ev=   8.08us (poller   4.06 worker   4.02) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    22.0us
micro r3 B spin:0   period=  96us n=10000 cpu/ev=   7.40us (poller   3.68 worker   3.72) signals/ev=1.000 parks/ev=1.000 lat p50=   10.0us p99=    16.0us
micro r3 B workers=2 period= 1000us n=1000 idle csw/ev=2.076 rx_cpu/ev=8.46us

micro r4 B spin:0   period=1000us n= 2000 cpu/ev=   9.60us (poller   4.61 worker   4.99) signals/ev=1.000 parks/ev=1.000 lat p50=   13.0us p99=    29.0us
micro r4 B spin:0   period=  96us n=10000 cpu/ev=   7.60us (poller   3.77 worker   3.83) signals/ev=1.000 parks/ev=1.000 lat p50=   10.0us p99=    20.0us
micro r4 B workers=2 period= 1000us n=1000 idle csw/ev=2.233 rx_cpu/ev=8.91us
micro r4 A spin:0   period=1000us n= 2000 cpu/ev=   9.51us (poller   4.57 worker   4.94) signals/ev=1.000 parks/ev=1.000 lat p50=   13.0us p99=    28.0us
micro r4 A spin:0   period=  96us n=10000 cpu/ev=   7.74us (poller   3.89 worker   3.85) signals/ev=1.000 parks/ev=1.000 lat p50=   11.0us p99=    21.0us
micro r4 A workers=2 period= 1000us n=1000 idle csw/ev=2.278 rx_cpu/ev=8.59us
# 08:18:30 load: { 5.32 8.57 8.30 }
```

A/A summary (`python3 aa_summary.py aa`):

```text
round | A send/recv µs | B send/recv µs | B−A send/recv | A/B loss% @100 | A/B loss% @500 | A/B rx drops @500
1 | 28.92 / 28.44 | 29.64 / 32.16 | +0.72 / +3.72 | 0.000 / 0.000 | 0.101 / 0.209 | 0 / 0
2 | 33.72 / 33.24 | 31.44 / 33.12 | -2.28 / -0.12 | 0.000 / 0.000 | 0.006 / 0.216 | 0 / 47
3 | 34.80 / 33.12 | 34.89 / 33.45 | +0.09 / +0.33 | 0.000 / 0.260 | 0.084 / 0.180 | 4 / 0
4 | 30.48 / 31.08 | 29.88 / 31.08 | -0.60 / +0.00 | 0.000 / 0.000 | 0.004 / 0.016 | 0 / 0
5 | 29.28 / 29.04 | 28.92 / 28.92 | -0.36 / -0.12 | 0.000 / 0.000 | 0.754 / 0.000 | 0 / 0
6 | 29.28 / 28.92 | 29.76 / 29.40 | +0.48 / +0.48 | 0.000 / 0.000 | 0.032 / 0.037 | 0 / 0
arm A: fixed-100 median send/recv 29.88 / 30.06 (min-max send 28.92-34.80, recv 28.44-33.24); fixed-500 median/worst loss 0.058% / 0.754%, pairs >=1%: 0/6
arm B: fixed-100 median send/recv 29.82 / 31.62 (min-max send 28.92-34.89, recv 28.92-33.45); fixed-500 median/worst loss 0.109% / 0.216%, pairs >=1%: 0/6
paired B−A send: median -0.13 µs (-0.5%), range -2.28..+0.72
paired B−A recv: median +0.16 µs (+0.5%), range -0.12..+3.72
median arm difference send -0.2%, recv +5.2%
```

Linux VM, P4 and P7 (08:22:11–08:22:47 VM clock, load 0.00 → 0.57). For P7, `empty-returns` counts the idle
waiters' 200 ms poll timeouts, not spurious readiness:

```text
spin:0   period=1000us n= 1000 cpu/ev=  18.10us (poller   9.39 worker   8.71) signals/ev=1.000 parks/ev=1.000 lat p50=   44.7us p99=    96.9us
spin:20  period=1000us n= 1000 cpu/ev=  40.58us (poller  10.73 worker  29.84) signals/ev=1.000 parks/ev=1.000 lat p50=   48.5us p99=   123.3us
user     period=1000us n= 1000 cpu/ev=  17.16us (poller   8.75 worker   8.41) signals/ev=1.000 parks/ev=1.000 lat p50=   43.4us p99=    74.2us
one      period=1000us n= 1000 cpu/ev=   7.00us (poller   0.00 worker   7.00) signals/ev=0.000 parks/ev=1.000 lat p50=   21.1us p99=    42.0us
one      period=1000us n= 1000 cpu/ev=   6.84us (poller   0.00 worker   6.84) signals/ev=0.000 parks/ev=0.998 lat p50=   21.5us p99=    38.9us
user     period=1000us n= 1000 cpu/ev=  18.29us (poller   9.53 worker   8.76) signals/ev=1.000 parks/ev=1.000 lat p50=   44.3us p99=   109.0us
spin:20  period=1000us n= 1000 cpu/ev=  41.51us (poller  10.35 worker  31.16) signals/ev=1.000 parks/ev=1.000 lat p50=   38.1us p99=    91.5us
spin:0   period=1000us n= 1000 cpu/ev=  16.74us (poller   8.47 worker   8.27) signals/ev=1.000 parks/ev=1.000 lat p50=   42.4us p99=    62.3us
spin:0   period=  96us n=10416 cpu/ev=  11.87us (poller   7.19 worker   4.68) signals/ev=0.998 parks/ev=0.998 lat p50=   24.2us p99=    66.9us
spin:20  period=  96us n=10416 cpu/ev=  32.06us (poller   7.21 worker  24.85) signals/ev=0.996 parks/ev=0.996 lat p50=   24.1us p99=    74.9us
user     period=  96us n=10416 cpu/ev=  12.39us (poller   7.47 worker   4.93) signals/ev=0.996 parks/ev=0.996 lat p50=   25.9us p99=    74.8us
one      period=  96us n=10416 cpu/ev=   3.95us (poller   0.00 worker   3.95) signals/ev=0.000 parks/ev=0.986 lat p50=    7.5us p99=   146.1us
one      period=  96us n=10416 cpu/ev=   3.86us (poller   0.00 worker   3.86) signals/ev=0.000 parks/ev=1.000 lat p50=    8.5us p99=    38.1us
user     period=  96us n=10416 cpu/ev=  15.05us (poller   9.03 worker   6.02) signals/ev=0.991 parks/ev=0.991 lat p50=   34.8us p99=    92.4us
spin:20  period=  96us n=10416 cpu/ev=  32.71us (poller   7.47 worker  25.23) signals/ev=0.997 parks/ev=0.997 lat p50=   25.4us p99=    74.4us
spin:0   period=  96us n=10416 cpu/ev=  12.12us (poller   7.16 worker   4.96) signals/ev=0.998 parks/ev=0.998 lat p50=   24.2us p99=    73.4us
spin:0   period=  20us n=50000 cpu/ev=   6.87us (poller   3.97 worker   2.89) signals/ev=0.577 parks/ev=0.577 lat p50=   17.6us p99=    67.0us
spin:20  period=  20us n=50000 cpu/ev=  18.56us (poller   2.94 worker  15.62) signals/ev=0.265 parks/ev=0.265 lat p50=    8.6us p99=    93.5us
user     period=  20us n=50000 cpu/ev=   7.09us (poller   4.06 worker   3.03) signals/ev=0.605 parks/ev=0.605 lat p50=   17.4us p99=    59.3us
one      period=  20us n=50000 cpu/ev=   2.55us (poller   0.00 worker   2.55) signals/ev=0.000 parks/ev=0.983 lat p50=    6.2us p99=    21.4us
one      period=  20us n=50000 cpu/ev=   2.71us (poller   0.00 worker   2.71) signals/ev=0.000 parks/ev=0.975 lat p50=    6.7us p99=    26.0us
user     period=  20us n=50000 cpu/ev=   7.03us (poller   4.06 worker   2.96) signals/ev=0.629 parks/ev=0.629 lat p50=   16.9us p99=    77.7us
spin:20  period=  20us n=50000 cpu/ev=  18.71us (poller   3.00 worker  15.71) signals/ev=0.274 parks/ev=0.274 lat p50=    8.8us p99=    52.3us
spin:0   period=  20us n=50000 cpu/ev=   7.06us (poller   4.11 worker   2.96) signals/ev=0.635 parks/ev=0.635 lat p50=   16.9us p99=    53.1us
waiters=1 period=1000us n=1000 csw/readiness=1.002 empty-returns=0
waiters=2 period=1000us n=1000 csw/readiness=1.014 empty-returns=5
waiters=3 period=1000us n=1000 csw/readiness=1.018 empty-returns=10
waiters=4 period=1000us n=1000 csw/readiness=1.022 empty-returns=15
waiters=4 period=1000us n=1000 csw/readiness=1.024 empty-returns=15
waiters=3 period=1000us n=1000 csw/readiness=1.015 empty-returns=10
waiters=2 period=1000us n=1000 csw/readiness=1.010 empty-returns=5
waiters=1 period=1000us n=1000 csw/readiness=1.008 empty-returns=0
```

macOS QoS smoke run (100 waits per cell, not locked; informative only):

```text
rel  +ui wait= 1000us n=100 late p50= 263.0us p99=  496.0us max=  496.0us
abs  +ui wait= 1000us n=100 late p50= 264.0us p99=  420.0us max=  420.0us
kev  +ui wait= 1000us n=100 late p50= 140.0us p99=  313.0us max=  313.0us
crit +ui wait= 1000us n=100 late p50=  30.0us p99=  118.0us max=  118.0us
```

Probe P1–P3 (W30) are not repeated here; P5 supersedes P3 for the Darwin timer question.
