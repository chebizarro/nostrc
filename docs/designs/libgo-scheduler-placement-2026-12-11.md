# libgo scheduler ownership and fiber placement for fipsd

Design for FIPS performance Track D (lane D-design, wave 30), 2026-12-11. Epic `nostrc-u19cz`.
Open: `u19cz.18` (two wakes per readiness), `u19cz.10` (one busy worker). Deferred: `u19cz.12`,
`u19cz.20`, `u19cz.21`, `nostrc-ov6k4`. Plan: `docs/plans/fips-open-issues-2026-12-11.md`, Track D.
Evidence: `fipsd/docs/perf.md` (waves 26 and 27, plus the earlier u19cz.3/.14 and rpqvh sections).
Source of record: `origin/master` `1c28046a1`. This is a design document only; no production code changed.

## 1. Context and scope

Two waves of prototypes (26, 27) were rejected. Each showed a CPU or median gain, then a high-rate tail
regression that nobody could attribute. The plan pauses measurement until a design explains:

1. **Ownership:** which work may run on a worker that also polls, and how fairness holds while workers run
   noncooperative daemon work. It must also explain why the u19cz.18 worker-poll prototypes regressed so
   badly.
2. **Placement:** how a busy daemon spreads its dispatcher, receive and feeder fibers. It must also explain
   why Linux-only stealing gave a large median gain but regressed one high-rate round.
3. **The high-rate regressions:** burst shape into the receiver flow queue and handoff granularity,
   explained well enough to predict which designs avoid them.
4. **The deferred items:** where each one fits.
5. **Acceptance:** staged prototypes, each with a go/no-go criterion, on hardware quiet enough to decide.

Scope: libgo's POSIX scheduler (`libgo/fiber/sched/sched.c`, `io/io.c`, `io/netpoll_{epoll,kqueue}.c`), and
the fipsd fibers on the datapath: the dispatcher (`node/context.c`), UDP receive
(`transport/udp/connected.c`), the native receive fiber and flow feeders (`native/api.c`). The crypto
workers (`node/worker_set.c`) are plain pthreads, not fibers, so libgo placement does not move them; they
matter here only as external wakers of the dispatcher. Windows IOCP (`io/io_win32.c`) is out of scope and
keeps its dedicated poller.

## 2. Summary

**Diagnosis (section 4).**

- *Collapse is an absorbing state.* A wake from a fiber pushes the woken fiber onto the waker's worker.
  A fiber's remembered affinity is then overwritten with wherever it last ran, and poller and external
  wakes follow that affinity. So a producer/consumer chain converges on one worker and stays there.
  Stealing cannot undo it: it refuses running victims, and a busy daemon's worker is almost always running.
- *Colocation is implicit flow control.* On one worker the dispatcher and the native receive fiber
  alternate, so the consumer is never more than one dispatcher turn (≤64 notices) behind, and a stall stops
  the producer too. Excess then waits in the 2 MiB kernel UDP buffer, before any AEAD work. Every rejected
  change weakened this. Stealing and placement decouple the stages. Receive chains (`.12`) multiplied the
  user-space buffer between UDP and the dispatcher by up to 32. Deferred send flushes (`.20`) clumped the
  wire. After a stall, the backlog then lands on the smallest buffer in the path, after its AEAD work.
- *The smallest buffer is tiny.* Per flow the receiver holds a client socket of 54 (macOS) or 57 (Linux)
  1200-byte frames, measured in section 8, plus 16 queued plus up to 16 in the feeder's hands: about 86–89
  datagrams, or **1.65–1.7 ms of arrivals at 500 Mbit/s**. One full delivery batch (64) uses about ¾ of it.
  Any stall of the client or the receiver longer than ~1.7 ms at 500 Mbit/s therefore loses datagrams,
  and the shared VM and host stall that long often. That explains why even the base fails fixed-500 in 2/8
  to 6/8 pairs, and why the base median swings from 0.39% to 11.1% between waves.
- *Part of the wave 26 evidence was noise.* On macOS, the u19cz.12 and u19cz.20 prototypes (and the cap of
  2) leave the datapath unchanged: the receive chain is `#if defined(__linux__)`, and the send deferral
  needs the Linux-only UDP `send_batch` hook. Five macOS cells were therefore an accidental A/A test. With
  nothing changed, paced medians ranged from 659 to 1,412 Mbit/s and fixed-500 failures from 0/8 to 4/8
  (section 4.5). Single 4-round blocks on this host cannot settle a tail.

**Design (section 5).**

- **Ownership: a netpoll token, with the dedicated poller as a time-bounded backstop.** Only an *idle*
  worker may block in epoll/kqueue. It does so holding a single token, with a latched interrupt
  (eventfd/EVFILT_USER) and the earliest timer as its timeout. It runs the first fiber it readies itself:
  one wake per idle readiness instead of 2.005. Busy workers never poll. When the token has been unheld
  ("dormant") for longer than Δb, the retained poller thread takes it and behaves exactly as today.
  Readiness is therefore observed within a bounded time whatever fibers do. This mirrors Go's
  netpoll-in-findrunnable plus sysmon.
- **Placement: caller-declared home workers with a work-conserving wake rule.** fipsd tags long-lived
  fibers with a role, and roles map to home workers: dispatcher alone on worker 0; UDP receive, the native
  receive fiber and the feeders on the others. A wake stays on the waker's worker while that worker has
  nothing else queued, which keeps the moderate-rate pipeline on one thread and one wake. Otherwise it goes
  to the woken fiber's home, with a targeted wake only if that home is idle. Default stealing stays off.
- **Backpressure comes with placement.** Once stages run in parallel, the boundaries that colocation
  protected need explicit backpressure. Admit transport events only while the native sink has room for a
  full dispatcher turn, so overflow stays in the kernel UDP buffer instead of being dropped after AEAD.
  Count sink-full drops separately from flow-queue-full drops; today both increment
  `native.drop_flow_queue_full`.

**Acceptance (section 7).** First qualify the hardware with an A/A gate; the shared HVF VM fails it.
Then run six stages, one behaviour change per A/B, each with a numeric go/no-go criterion.

## 3. How libgo schedules today (source facts)

`sched.c` fuses Go's M and P: N worker threads, each with a FIFO run queue (`rq_push_to`), plus P dedicated
poller threads (`poller_main`, blocking in `gof_netpoll_wait(-1)`). Every wake goes through the q9lp0
claim (`fiber_wake_claim`). Only a `BLOCKED→RUNNABLE` claim enqueues. Where the fiber is enqueued depends
on who wakes it:

| Waker | Path | Destination | Notification |
|---|---|---|---|
| A fiber on worker W (channel send, select, close) | `gof_sched_make_runnable`, `sched.c:986` | **W's own queue** (`rq_push_to(W)`, line 1002), whatever `w_affinity` says | none (W is running) |
| Poller thread (I/O readiness) | `io.c:wake_queue` → `gof_sched_make_runnable_from_poller`, `sched.c:1024` | `w_affinity` if it is in this poller's partition, else the partition's first worker | `wake_worker_locked(target)`: one targeted signal if idle (y1y8n, u19cz.19) |
| Plain thread (crypto worker completion via `gof_hook_make_runnable`, blocking executor) | `gof_sched_make_runnable`, external branch | `w_affinity` worker (`GOF_AFFINITY` defaults on) | targeted signal |
| Timer heap | `sleepers_wake_ready`, `sched.c:484` | **the scanning worker's own queue** (`rq_push`) | none |
| Inject queue (spawn from outside) | `drain_inject_queue` | whichever worker drains first | `wake_one_locked` (rotating) |

`w_affinity` is overwritten with the running worker every time a fiber runs (`sched.c:832`). Stealing
(`GOF_WORKSTEAL`, default 0) runs only from an idle worker's loop. It refuses a victim whose `running`
flag is set (`sched.c:324`), needs at least `steal_min_victim` (3) queued, needs at least `steal_min_live`
(4) live fibers, and takes the *second* queued fiber. Nothing wakes a potential thief when a running
worker's queue grows: local pushes never signal. A thief steals only when some unrelated notification
(a timer, `sleepers_add`, a targeted wake) happens to wake it.

Other facts this design depends on:

- The netpoll backends use **one static epfd/kq** (`netpoll_epoll.c:8`, `netpoll_kqueue.c:10`), armed
  one-shot per wait. With `npollers > 1`, every poller thread waits on the same set. The "partition" in
  `make_runnable_from_poller` is therefore not an fd partition. Readiness lands on an arbitrary poller,
  and a fiber whose affinity is outside that poller's partition is sent to the partition's *first* worker.
  fipsd's production default is `workers = ncpu` and `pollers = workers/4` (`runtime.c:518-554`), so on a
  16-core host, poller-woken fibers bounce among workers 0–3. The perf harness pins `FIPSD_WORKERS=2`,
  which gives one poller, so it never exercises this.
- The idle wait is a per-worker condvar. On macOS it waits on a REALTIME abstime converted from a monotonic
  deadline (`sched.c:806-819`), so `sleepers_add` must always signal there (u19cz.21).
- The dispatcher's quantum is bounded but noncooperative: per wake, up to 64 events
  (`FIPSD_DISPATCH_BATCH`), inline AEAD for up to 8 queued events (`FIPSD_NODE_INLINE_BACKLOG`), timer
  service and the handlers' poll hook. Then it calls `gof_yield()` (`node/context.c:173-260`).
- Transport events: a 64-*event* channel (`queue_capacity`). UDP receive blocks on it when it is full
  (`fipsd_transport_emit_event` falls back to a `go_select` send), so overflow waits in the 2 MiB kernel
  receive buffer (`udp.c:333`). Since `c9658e724` (qxcu9, landed **after** the wave 26/27 bases), the
  dispatcher also stops taking transport events when the packet pool lacks headroom (`transport_ready`).
- Native delivery: the dispatcher `try_send`s each notice into the 256-entry sink. **A full sink is counted
  as `native.drop_flow_queue_full`** (`handlers/native.c:46-48`), the same counter as a full per-flow
  queue. The receive fiber drains up to 64 notices per batch, writes a flow's frames straight onto the
  client socket while the feeder holds nothing, and queues the rest. The flow queue holds `pending_per_flow`
  (16). Both socket halves are sized `16 × 4096` bytes (`native/api.c:414-420`).

## 4. Diagnosis

### 4.1 Collapse is an absorbing state (u19cz.10)

Take the receiver's chain: UDP receive → dispatcher (transport channel) → native receive fiber (sink) →
feeder (flow queue). Every link is a fiber-to-fiber wake, so the consumer lands on the producer's worker.
It then runs there, so its `w_affinity` becomes that worker, and the next *poller* wake of the UDP fiber,
or *crypto completion* wake of the dispatcher, also targets it. Once all four fibers share a worker,
nothing in the default scheduler ever moves them. That is the measured `1422/1431` samples on one worker
with the second idle (perf.md, rpqvh). The direct-write change (rpqvh) only stopped this collapse from
capping delivery.

Opting into stealing does not give placement. A steal moves one arbitrary fiber (the second queued) to the
thief. Its next wake by a fiber on the original worker pulls it back. Steals happen only when the thief is
woken incidentally and only between the victim's fibers. The result is *transient, random* migration at
the rate of incidental wakes, with an extra cross-thread wake and cold caches each time.

**Why Linux-only stealing gave a big median gain but regressed round 4** (perf.md, wave 27 second round):

- *Median gain.* Any separation of the dispatcher from the I/O fibers lets ingress, dispatch and delivery
  overlap. The base was in a degraded state in rounds 2–4 (paced medians 75, 43 and 84 Mbit/s), where
  serialization behind one stalled vCPU hurts most, so occasional parallelism shows up as a large median gain.
- *Round-4 regression.* The layout is nondeterministic and changes many times a second. Stealing also
  removes the implicit flow control in 4.2: a delivery fiber stolen onto a vCPU the host has descheduled
  lets the dispatcher keep filling the 256-entry sink, which drops into the same counter as the flow queue.
  On the sender, a decoupled flow reader keeps admitting while a stalled dispatcher does not drain, so
  native refusals rise. This matches the round-4 pattern: receiver drops of 26,655 and 40,412 *alongside*
  sender backpressure of 24,180 and 64,954.
- *CPU.* More runnable threads per daemon raises exposure to host preemption, and each migration costs a
  wake. The +6%/+7% CPU per datagram at 100 Mbit/s fits.

Confidence: the mechanism follows from the source. Which fibers moved in round 4 was **not** traced, and
the counter conflation means sink overflow cannot be told apart from per-flow overflow. Stage 1 adds both
measurements.

### 4.2 Colocation is implicit flow control

On one cooperative worker the dispatcher and its consumer alternate. Two properties follow:

1. A consumer is at most one producer turn behind: the sink never holds more than 64 notices, far below 256.
2. A stall of that worker (host preemption, a long quantum) stops the producer too. The UDP fiber cannot
   read, so the backlog waits in the kernel UDP buffer, of order 10³ datagrams. It is shed there, if at
   all, *before* any AEAD work.

Every boundary that crosses workers loses both properties unless it has explicit backpressure. Today
only UDP → dispatcher has it, because that send blocks. Dispatcher → sink drops. Delivery → flow queue
drops, which is upstream parity for a slow client. So **parallelism without explicit backpressure converts
stalls that used to wait upstream into drops after AEAD at the smallest buffer.** The same holds when a
stage is made faster or coarser: after a stall, the backlog then reaches the end of the pipeline as a
sharper burst.

### 4.3 Headroom and handoff granularity at the receiver

Measured headroom per native flow (section 8, probe P1). Sockets are sized as in `wire_flow()`:

| | Client socket (whole 1200-byte frames) | + flow queue | + feeder batch | Total H | Time at 500 Mbit/s (52,083 pps) | At 100 Mbit/s |
|---|---:|---:|---:|---:|---:|---:|
| macOS (framed SOCK_STREAM) | 54 | 16 | 16 | ≈86 | ≈1.65 ms | ≈8.3 ms |
| Linux (SOCK_SEQPACKET) | 57 | 16 | 16 | ≈89 | ≈1.71 ms | ≈8.5 ms |

The handoff granularity G at each boundary is the most datagrams one handoff can move:

| Boundary | G | Downstream headroom | Overflow behaviour | Safe? |
|---|---:|---:|---|---|
| UDP receive → dispatcher | 1 per channel op (32 per `recvmmsg`) | 64 events, then the kernel buffer | producer blocks | yes |
| Dispatcher → sink | ≤64 per turn | 256 | drop, counted as flow-queue-full | only while the consumer alternates with the producer |
| Receive fiber → client and flow queue | ≤64 (`DELIVERY_BATCH`) | ≈86–89 | drop (upstream parity) | G/H ≈ 0.72–0.74: no margin |
| Sender dispatcher → wire | 1 inline; ≈4–32 from workers (Linux GSO) | receiver's UDP buffer | kernel drop | yes, but it shapes the receiver's bursts |

**Rule (predictive):** at a dropping boundary, keep G and the expected post-stall backlog well below H. A
change that raises the probability of full 64-datagram deliveries for one flow raises flow-queue drops at
500 Mbit/s, whatever it saves in syscalls. So does a change that raises the drain rate after a stall, or
that moves backlog from the kernel buffer into user-space queues behind the AEAD.

### 4.4 Each wave 26/27 result, explained

| Change (wave) | Observed | Mechanism under this model | Confidence |
|---|---|---|---|
| u19cz.12 receive chains + event pool (26, `47a8d4df8`) | Receive-only Linux fixed-500 failures 5/8 vs 2/8, worst 13.26%; macOS 4/8 vs 0/8 | **Linux:** each transport-channel slot carried a chain of up to 32 datagrams (`connected.c`, `pending_transport` in `context.c`). The 64-slot channel became up to ~2,048 datagrams of user-space buffering, moving backlog out of the kernel buffer and releasing it in full 64-event turns. **macOS:** every `connected.c` hunk is inside `#if defined(__linux__)`; macOS emits single events, which the dispatcher handles as one-event chains. The datapath is unchanged, so the macOS result is noise (4.5). | Linux mechanism confirmed in the source; macOS: noise |
| u19cz.20 deferred inline send flush (26, `d98a489a5`, `58f257fc7`) | Send-only Linux 6/8 failures, worst 20.4%; macOS paced median 659 vs 1025 | **Linux:** up to 32 inline-sealed frames are held until the end of the dispatcher turn, then leave as one `sendmmsg`/GSO burst, so the receiver sees larger arrival bursts. Held jobs also count against the results reservation (`claimed = s->inline_count`), so fewer jobs run inline at high rate. **macOS:** deferral requires `after_batch`, which is set only when the transport has `send_batch` (`encrypted.c:172`), and UDP's `send_batch` is Linux-only (`udp.c:327-329`). Nothing is deferred, so the macOS result is noise (4.5). | Linux: high; macOS: noise |
| u19cz.20 cap of 2 (26, `59be06957`) | Linux paced +6.3%; macOS paced −17.3%, one more >1% pair | Linux: smaller bursts with half the syscall saving, within noise. macOS: inert, as above, so the −17.3% that rejected the cap was noise. | High (from source) |
| u19cz.18 idle-only worker poll (26) | Starved I/O when every worker had runnable yielding fibers | No independent observer of readiness. | Certain (deterministic test failure) |
| u19cz.18 busy-loop poll every 64 turns (26) | Fixed-100: 41.5–49.5 Mbit/s, 50.6–58.4% loss | (a) Confounded with the Darwin relative-timer stage, which regressed alone, and disabling worker polling in that build also regressed. (b) A busy worker's poll readied fibers onto **its own** queue (the worker wake path), queueing every I/O fiber behind the dispatcher's quanta while the other worker idled. (c) "64 turns" is not a time bound: 64 dispatcher quanta can be many ms. | (a) recorded; (b, c) inferred from the described prototype and the current wake paths (the patch was discarded) |
| u19cz.21 Darwin relative wait + skip (26) | Fixed-100 93.13 Mbit/s, 6.63% loss; relative without skip: 0.726% loss | The skip assumes an idle worker wakes by itself at its recorded deadline. On Darwin a timed condvar wait returns about 25% of the wait late at the median (section 8, P3), relative or absolute alike, so a skipped signal turns into an overslept dispatcher park. | High for the mechanism (P3); the daemon effect is inferred |
| `GOF_WORKSTEAL=1` (27) | macOS worst 61.5→74.2%; Linux worst 10.2→1.0% | Transient random layout (4.1) on a noisy host. | Medium |
| Linux default stealing (27, second round) | Median loss 11.1→0.31%, search 79.7→568.8 Mbit/s; round 4 regressed | See 4.1. | Medium |
| Driver burst shape 1/2/26 (27) | Linux median receiver drops 17,522 / 6,641 / 12,630; not monotonic | Loss is dominated by stalls longer than ~1.7 ms, not by the offered shape: the sender daemon's turns re-shape the bursts anyway. Not monotonic is what a stall-dominated metric looks like. | Medium |

### 4.5 An accidental A/A test: the macOS noise floor

Because the u19cz.12 and u19cz.20 changes are inert on macOS (4.4), all six wave 26 macOS cells below ran
the same datapath; the binaries differ only by code layout and a no-op flush call. Same protocol, 8 fixed-500
pairs and 4 searches per cell (perf.md, wave 26 UDP isolation):

| macOS cell (datapath identical to base) | Fixed-500 pairs ≥1% loss | Worst fixed loss | Paced median Mbit/s | The four selected paced rates |
|---|---:|---:|---:|---|
| Base (factorial) | 0/8 | 0.697% | 1025.00 | 1475, 1000, 937.5, 1050 |
| "Receive only" | 4/8 | 7.463% | 818.75 | 1475, 368.75, 900, 737.5 |
| "Send only" | 0/8 | 0.747% | 659.37 | 925, 606.25, 712.5, 368.75 |
| "Both" | 2/8 | 1.823% | 856.25 | 737.5, 975, 368.75, 1212.5 |
| Base (cap comparison) | 0/8 | 0.506% | 1412.50 | 1475, 1087.5, 1350, 1500 |
| "Cap of 2" | 1/8 | 1.371% | 1168.75 | 975, 1500, 1162.5, 1175 |

With nothing changed, the paced median ranges over 2.1× (659 to 1,412 Mbit/s), single searches over 4×
(368.75 to 1,500), and fixed-500 failures from 0/8 to 4/8. In the factorial the host and VM matrices also
ran at the same time. Any acceptance criterion tighter than this spread is meaningless on this host
without the quiet-window and A/A discipline of section 7.1, including the "≥ +10% paced" go criteria below.

**Prediction (sections 5 and 7):** a design avoids these regressions if it (i) never enlarges user-space
buffering behind the AEAD, measured in *datagrams*, (ii) adds explicit backpressure wherever it decouples
stages that colocation used to couple, (iii) keeps per-flow delivery bursts below H/2 in steady state, and
(iv) is evaluated on hardware where the A/A noise in fixed-500 loss is below the effect being measured.

## 5. Design

### 5.1 Ownership: the netpoll token and the backstop poller (u19cz.18)

**State, under `S.mu`:** `poll_owner ∈ {NONE, BACKSTOP, WORKER(i)}`; per worker `in_netpoll` (besides
`idle_until`/`wake_pending`); `dormant_since` (monotonic ns, set when a worker gives the token up);
`poll_gen` (atomic, bumped on every netpoll return). One interrupt source registered once in the shared
epfd/kq: an eventfd on Linux, EVFILT_USER on Darwin. Both latch, so a notification sent before the
holder blocks is not lost.

**Rules.**

- **O1 Only idle workers poll.** A worker whose final idle check (the existing predicate under `S.mu`)
  finds no work takes the token if `poll_owner == NONE`. It sets `in_netpoll`, drops `S.mu`, and blocks in
  `netpoll_wait` with timeout = earliest sleeper deadline: `epoll_pwait2` (ns) where available, otherwise
  milliseconds rounded **up**; kevent's relative timespec on Darwin. If another thread owns the token, the
  worker waits on its condvar exactly as today. Busy workers never call `netpoll_wait`, even nonblocking.
  That removes the wave 26 turn-based poll.
- **O2 The waker runs the first readied fiber.** On return the holder keeps the token while its ready
  callback runs (with no `S.mu` or `rq_mu` held, as today). The callback enqueues only `claim == 2`
  fibers, the first on the holder's own queue with no notification. Then, under `S.mu`, the holder sets
  `poll_owner = NONE` and `dormant_since = now`, re-checks the idle and exit predicates, and runs that
  fiber next: one wake per idle readiness. Any further readied fibers follow the
  placement rule in 5.2, going to their home or to the work-conserving local queue. They are never all
  piled onto the holder.
- **O3 Notifications to a holder use the interrupt.** `wake_worker_locked(w)` writes the interrupt source
  when `w->in_netpoll`, and signals the condvar otherwise. `wake_pending` still deduplicates both, so the
  y1y8n and u19cz.19 guarantees ("every push to an idle worker's queue is followed by exactly one
  notification of that worker") are unchanged. Stop and last-fiber `wake_all_locked` reach the holder
  through the interrupt.
- **O4 Readiness is always observed within a bounded time.** The existing poller thread becomes the
  *backstop*. While it does not own the token it waits on its own condvar, timed with an adaptive interval:
  Δb = 1 ms, doubling to 10 ms while every check finds the token held in netpoll; Go's sysmon forces a
  netpoll after 10 ms. If it finds `poll_owner == NONE` for at least Δb, it takes the token and blocks in
  `netpoll_wait(-1)`. From then on it behaves exactly as today's poller: readied fibers go to their
  home or affinity, and an idle target gets one targeted wake. When it has just woken an idle worker
  (the readiness had nowhere running to go), it sets `poll_owner = NONE` and returns to backstop waiting,
  and that worker takes the token at its next idle. When every worker is busy it keeps the token. That is
  today's saturated behaviour, already one wake per readiness because the target is running. After a quiet
  period of 50 ms with the token idle in netpoll it switches to an untimed wait. The next worker to leave
  netpoll signals it once (flag `backstop_untimed`).
- **O5 The holder never sleeps in a condvar while holding the token**, and nobody else blocks in netpoll
  while a worker holds it. At most one thread ever waits on the shared epfd/kq, so one-shot readiness
  cannot be split between two waiters. This requires **exactly one backstop thread**. Today
  `GOF_NPOLLERS`/fipsd's `workers/4` can start up to four detached pollers, each blocking on the shared
  set; with the token, every blocking `netpoll_wait` entry must hold it, and the extra pollers go away.
- **O6 Timers notify every wait they invalidate.** Today `sleepers_add` calls `wake_one_locked()` when the
  new deadline is not redundant. That can pick a worker that then takes runnable work, while another
  idle worker, or the token holder in netpoll, sleeps past the new deadline (Oracle review; the hole
  exists today and the token must not inherit it). Under `S.mu`, notify **each** idle wait whose
  recorded `idle_until` is later than the new deadline, interrupting the holder through O3. When the
  backstop holds the token, idle workers keep today's timed condvar waits, so timers never depend on
  the backstop.
- **O7 Handoff back from the backstop.** When workers go idle while the backstop holds the token, they
  wait on condvars and the backstop keeps the token until its next readiness. That readiness is still
  delivered, today's way (two wakes, the second targeted). The backstop then releases the token to the
  worker it woke. Nothing is lost; the cost is one two-wake event per busy-to-idle transition. Stage 3
  measures whether an explicit handoff (an idle worker interrupting the backstop) pays for its wake.
- **O8 Stop.** `wake_all_locked` reaches a holder through O3, and the exit predicates are re-checked after
  every netpoll return. The backstop is detached today. If stop must join it, it needs its own interrupt
  (the same latched source, checked against a stop flag).

**Which work may run on a worker that polls?** Any fiber. The worker polls only while it has nothing to
run, and gives the token up (dormant) the moment it runs something. Poll latency therefore never depends on
how long a fiber runs: it is bounded by Δb plus the backstop's current interval, at most about 11 ms, and
in practice by the next worker to go idle. The wave 26 prototype got this backwards: its busy worker owned
polling and checked every 64 turns.

**Fairness with noncooperative daemon work.**

- **F1** Placement (5.2) keeps the dispatcher, the only datapath fiber with long quanta, off the worker
  that hosts ingress and delivery under load. I/O fibers do not wait behind its 64-event turns.
- **F2** It becomes a contract that every fipsd fiber yields within Q_max = 2 ms. The dispatcher's
  64-event turn is the template. Stage 1 measures each named fiber's maximum quantum, so a violation shows
  up in data rather than as tail loss.
- **F3** A worker stuck in a noncooperative quantum can delay only the fibers homed on it. That is true
  today as well. It can no longer hide readiness from idle workers, because the backstop takes over after
  Δb. Optional later step: the backstop routes a readied fiber to an idle worker when the fiber's home
  has been running one quantum longer than Q_max.

**Expected cost and saving.** The saving is one cross-thread wake per idle readiness at moderate rates
(today 2.005 per readiness; target ≤ 1.1). The cost is at most one backstop wake per Δb..10 ms while the
daemon is active, plus one signal per quiet-to-active transition. At 100 Mbit/s that is about 10k saved
wakes/s against at most 1k extra. Probe P2 (section 8) bounds the saving per readiness at ≈6.7 µs of CPU
on macOS and 13–80 µs on the noisy VM, because the VM pays a host exit per cross-vCPU wake.

**Wake protocol, locks and TSan.** The q9lp0 claim is unchanged: the token changes only *which queue* a
`claim == 2` fiber enters and *how* an idle worker is notified. Lock order stays `io_mu → S.mu`, because
the ready callback runs with neither `S.mu` nor any `rq_mu` held, after `netpoll_wait` returns. The
callback runs in the worker's scheduler context (its borrowed TSan fiber), as on today's poller thread, and
data passes through queues under `rq_mu`. Token transitions are under `S.mu`. TSan does not model eventfd,
but the interrupt carries no data, only "re-check the predicate under `S.mu`", so it needs no
annotation. The new races to cover with tests are: a push between dropping `S.mu` and blocking (the latch
covers it); the interrupt arriving together with readiness (must be idempotent); stop while a worker holds
the token; and the backstop taking over while a worker is just returning (CAS under `S.mu`).

### 5.2 Placement: home workers with a work-conserving wake rule (u19cz.10)

**Rejected:** default stealing, which gives transient random layouts (4.1). Targeted stealing
alone has the same problem: the thief must be awake and the victim not running. Hard pinning loses work
conservation, so the moderate-rate pipeline would pay a wake per stage. Spinning workers raise CPU per
datagram, a primary metric, and are costly on HVF. A full Go-style M/P split is the right end state but a
larger refactor than the token needs.

**libgo API (new, opt-in; nothing changes for fibers without a home):**

```c
#define GOF_HOME_NONE (-1)
GO_FIBER_API int          gof_worker_count(void);                 /* after init */
GO_FIBER_API int          gof_set_home(int worker);               /* current fiber; GOF_HOME_NONE clears */
GO_FIBER_API gof_fiber_t *gof_spawn_home(gof_fn fn, void *arg, size_t stack_bytes, int home);
```

`home` is a new `gof_fiber` field, separate from `w_affinity`, which keeps its last-ran meaning for fibers
without a home. Out-of-range values clamp to `home % nworkers`, so callers don't need to know the count.

**The wake rule, applied wherever a claim returns 2:**

| Waker | Woken fiber has no home | Woken fiber has home H |
|---|---|---|
| Fiber on worker W | W's queue (today) | if H == W, or W has nothing else queued: **W's queue** (work-conserving: it runs as soon as the waker parks or yields, with no wake). Otherwise **H's queue**, with one targeted wake if H is idle |
| Token holder's ready callback | first fiber local (O2); the rest as for a fiber on W | first fiber local; the rest as for a fiber on W |
| Backstop poller / plain thread (crypto completion) | `w_affinity` (today) | **H's queue**, targeted wake if idle |
| Timer heap scan on W | W's queue (today) | as for a fiber on W |
| Woken-during-park requeue (`requeue_woken`) | W (today) | W (rare path; unchanged) |

At moderate rates (queues empty) the chain stays on whichever worker is current: one wake per datagram
end to end. **Cost of the local shortcut:** a fiber kept local behind a waker that keeps running (the
dispatcher mid-turn) waits up to that waker's quantum, at most one 64-event turn, bounded by F2. That is
today's behaviour, but it gives up an idle home that could run the fiber immediately. Stage 2 therefore
measures two variants: **2a** (local when `rq_len == 0`, as above) and **2b** (prefer the woken fiber's
home whenever that home is idle and differs from W, otherwise local). 2a should win on CPU at 100 Mbit/s
and 2b on high-rate tails. The go criteria pick between them. Under load, queues are non-empty, so fibers spread to their homes and the layout becomes
deterministic. Wakes are spent only when another worker is idle *and* the current one has more work than
it can start, as in tokio's rule of notifying a peer only for surplus work. Stealing stays opt-in. When
enabled, thieves skip fibers that have a home, and the idle predicate's steal clause (`sched.c:773-781`)
must apply the same eligibility rule. Otherwise an idle worker sees a long-enough victim queue of homed
fibers, cannot steal any of them, and spins: the y1y8n failure mode.

**fipsd layout (caller decisions, `fipsd/src/runtime.c` plus spawn sites).** Add
`fipsd_runtime_spawn_role(rt, role, fn, arg)` with roles `DISPATCH`, `INGRESS` (UDP/TCP/Ethernet
receive), `DELIVERY` (native receive fiber, flow feeders, flow readers) and `OTHER` (control, Nostr,
mDNS and the rest: no home). With N workers:

| Role | N = 1 | N = 2 | N ≥ 3 |
|---|---|---|---|
| DISPATCH | 0 | 0 | 0 (one per node in multi-node test processes, round-robin from 0) |
| INGRESS | 0 | 1 | 1 |
| DELIVERY (native receive fiber) | 0 | 1 | 1 |
| DELIVERY (feeder/reader of flow f) | 0 | 1 | 2 + (f mod (N − 2)) |

Rationale: the dispatcher is the serial bottleneck on both endpoints (receiver 1210/1730, sender
1302/1690 samples; perf.md u19cz.3). Ingress and delivery are light: the native receive fiber plus
feeder take ~11% of a thread (rpqvh). The crypto threads are separate pthreads and are not affected.

### 5.3 Backpressure obligations that come with placement

Placement deliberately decouples stages, so it must restore what colocation gave for free (4.2):

- **B1 Sink-aware transport admission.** Extend `transport_ready` (`handlers.c:512`) so the dispatcher
  admits transport events only while `sink depth ≤ 256 − FIPSD_DISPATCH_BATCH`. If the native receive
  fiber falls behind, the UDP fiber then blocks on its channel and the backlog waits in the kernel buffer,
  before AEAD, as it does today with colocation. Head-of-line effect: every native flow waits on the one
  shared receive fiber anyway, so gating on it adds no cross-flow unfairness. A slow *client* still drops
  in its own flow queue (upstream parity; per-flow isolation is unchanged).
- **B2 Separate counters.** `native.drop_sink_full` versus `native.drop_flow_queue_full`. This is needed
  to diagnose any placement result and costs nothing.
- **B3 Handoff units are counted in datagrams.** Any batch handoff (u19cz.12) must bound the transport
  channel in datagrams (64), not in chains.
- **B4 No new drop point after AEAD** without an explicit justification and counter.

### 5.4 Platform notes

- **Linux:** eventfd interrupt; `epoll_pwait2` for ns timeouts (glibc ≥ 2.35, kernel ≥ 5.11), otherwise
  milliseconds rounded up.
- **Darwin:** EVFILT_USER with NOTE_TRIGGER. The kevent timeout is relative (P3 measures its lateness).
- **Windows:** IOCP keeps the dedicated poller. Homes still apply, because they are queue routing only.
- **`npollers > 1`:** superseded. With the token there is one backstop and at most one waiter, which
  removes the fictitious partition routing described in section 3. Fixing that routing is a separate small
  bug even if this design is not adopted. Production defaults (`workers = ncpu`) differ from the harness
  (`FIPSD_WORKERS=2`), so stage 6 below checks the default too.

## 6. Deferred items: where each fits

| Item | Fit | Condition to revisit | Stage |
|---|---|---|---|
| **u19cz.12** batch receive handoff + event pool | Fits only as a *datagram-bounded* handoff (B3). Chains may reduce channel operations, but the channel's total must stay ≤ 64 datagrams and B1 must be in place. The event pool is independent of burst shape and can come first; the measured gain was small (receiver CPU flat, perf.md 2716). | After stage 3 (placement + B1), Linux only | 5a |
| **u19cz.20** inline burst sends | Linux only, where `sendmmsg`/GSO saves syscalls. On macOS it is inert by construction (no `send_batch`), so it needs no macOS gate beyond "no change". Flush by time and size: before the dispatcher parks or yields, or after k ≤ 4 frames (the worker batch size observed at 100 Mbit/s), never deferred across a turn. A deferred frame must not count against the inline results reservation. | After stage 4 (wakes reduced, so the CPU gain is visible) | 5b |
| **u19cz.21** Darwin relative condvar | Subsumed by the token. The holder waits in kevent with a relative timeout, so wall-clock steps cannot affect it, and the condvar REALTIME path is left only for non-holders, which need no deadline when a holder exists. The `sleepers_add` skip becomes "interrupt the holder only if the new deadline is earlier than its kevent timeout". Keep the conservative signal for condvar waiters on Darwin, because timed condvar waits run about 25% late (P3), and give the holder a leeway-controlled kevent timer, because a plain kevent timeout runs about 12.5% late. | With stage 4 on macOS | 4 |
| **nostrc-ov6k4** fused outbound seal | Orthogonal to libgo, because the crypto workers are pthreads. On Linux the sender is bound by the dispatcher and wakes, not the link worker, so fusion (one job and one completion fewer per datagram) may help once wakes stop dominating. On macOS the link worker is the single-flow bottleneck, so fusion costs about a fifth of throughput; exclude macOS. | After stage 4, Linux only, on qualified hardware | 6b |

## 7. Acceptance and experiment plan

### 7.1 Hardware: what is quiet enough

All local machines share one physical host: an Apple M4 Max, 14 cores (10 performance + 4 efficiency),
load average 18–24 during this lane.

| Machine | Verdict | Why |
|---|---|---|
| Linux VM (HVF, 10 vCPU, 3 GB) | **Not for tail or throughput acceptance.** Use it for functional, TSan and wake-count checks only. | Every cross-vCPU wake is a host exit. 10 vCPUs compete with host builds for 10 performance cores and can land on efficiency cores. HVF has no vCPU pinning. In P2 the *same* synthetic workload's p50 latency moved from 23 µs to 415 µs within minutes, and one two-hop run reached a p50 of 98 ms. Base fixed-500 medians moved from 0.39% (wave 26) to 11.1% (wave 27). |
| macOS host | **Acceptable only inside an exclusive quiet window**, and only if it passes the A/A gate. | No other lane builds or times; Linux and Windows VMs suspended; AC power; `caffeinate -i`. Efficiency-core placement and timer coalescing cannot be pinned away, hence the gate. |
| Bare-metal Linux (cloud metal arm64 or x86, or a spare box) | **Required for Linux high-rate acceptance.** | `isolcpus`/cpuset: each daemon plus its driver on disjoint physical cores, performance governor, SMT off, IRQs steered off the measured cores. The orchestrator must provision it; until then, Linux stages are decided on CPU per datagram and wake counts only, never on tails. |

**A/A gate (run before every stage block; base against a copy of base).** Same protocol as 7.2. The
hardware is quiet enough when, over 4 rounds:

- Fixed-500 pairs at ≥1% loss: ≤ 1/8 per arm.
- Arms' median fixed-500 loss within 0.2 percentage points.
- Arms' paced search medians within ±10%, and max/min of each arm's 4 selected rates ≤ 1.5.
- Fixed-100 median CPU per datagram within ±3%.

Wave 26 and 27 base cells would fail this gate (for example, Linux searches of 43 to 787 Mbit/s). So does
the accidental macOS A/A in 4.5 (paced medians 659 to 1,412 with an unchanged datapath). That is the
point: on that hardware no candidate could have passed or failed meaningfully.

### 7.2 Protocol (unchanged, with additions)

Use the existing protocol from perf.md, wave 27 second round. Fresh daemon pairs; C-C IPv4 UDP; 1200-byte
payloads; `FIPSD_WORKERS=2`; Release builds with the same flags; base and candidate built from the same
tree; the base binary copied before any edit. Four rounds alternate base/candidate, then candidate/base.
Per arm per round: one fixed-100 pair (8 s, 300 latency samples), two fixed-500 pairs (4 s, 300 samples)
and one paced search (3 s probes, 100 samples, strict loss < 1%, resolution .02). Fixed-500 and the search
swap order in even rounds. Report every pair; exclude nothing. Hold the perf lock for the whole matrix
(`lockf /tmp/<wave>-mac-perf.lock caffeinate -i …`; `flock /tmp/<wave>-perf.lock …` on Linux). Build
outside the lock.

Additions:

1. **Re-baseline on current master.** `c9658e724` (qxcu9 packet-pool gate) postdates every wave 26/27
   base, so no earlier number is a valid control.
2. **Replication.** A stage passes only if it passes the go criteria in **two** independent 4-round
   blocks, in different quiet windows. It fails if either block meets a no-go criterion.
3. **Stall exposure per pair** (harness addition, test-only): the client driver's maximum inter-read gap
   and, on Linux, `/proc/<pid>/task/*/schedstat` run-delay deltas at the traffic markers. A loss in a pair
   whose client gap exceeded H/λ (≈1.7 ms at 500 Mbit/s) is reported as *client-stall-exposed*. It still
   counts, but it is tallied separately so environment and daemon can be told apart.
4. **A secondary fixed-300 point** (below capacity on every machine), reported alongside fixed-500.
5. **Placement traces** (stage 1 instrumentation) in separate untimed runs, never inside the timed matrix.

### 7.3 Staged prototypes, in order, with go/no-go

Each stage is one behaviour change, opt-in by environment variable until accepted, and builds on the
previous accepted stage as its base. Every stage also keeps the existing correctness gates: libgo TSan
51/51 plus the focused repeat `GoFiber(TsanMigrationTest|SchedWakeTest|ChanExtTestW8|IoIdleMultiPollerTestW4)`
`--repeat until-fail:10` (40/40) on both OSes; FIPS ASan/UBSan and TSan `^Fips` on macOS; Linux GCC
`-Werror`; the static checkers. No raised timeouts.

| Stage | Change | Go | No-go |
|---|---|---|---|
| **0. Hardware + diagnostic D0** (no code) | A/A gate on the chosen hardware. D0: base with `node.native_api.pending_per_flow=64` (config only: H ≈ 4× larger) against 16. | The A/A gate passes. D0 is informative either way: if receiver flow-queue drops fall ≥ 5× and the fixed-500 failure count halves, the headroom/stall mechanism (4.3) is confirmed. | The A/A gate fails: stop and do not run candidates on this hardware. If D0 changes nothing, the receiver-headroom model is wrong; revise section 4 before stage 3. |
| **1. Instrumentation** (libgo stats + fipsd counter B2) | Per named fiber: runs per worker, migrations, maximum quantum. Per wake kind: poller→idle, worker→idle targeted, `sleepers_add`. Split `drop_sink_full`. No behaviour change. | A/A-equivalent against base under the gate's tolerances; fixed-100 CPU ≤ +1%. Traces of base confirm the collapse (DISPATCH, INGRESS and DELIVERY share one worker ≥ 90% of samples under load). | Any tolerance exceeded: make it compile-time only. |
| **2. Homes + wake rule (variants 2a, 2b) + B1** (libgo API + fipsd roles), `FIPSD_PLACEMENT=1` or `=2` | Section 5.2 + B1/B3. Each variant gets its own A/B against base; keep the one that passes, preferring 2a if both pass. | Both OSes: fixed-500 pairs at ≥1% ≤ base; worst fixed-500 loss ≤ base + 1 pp; paced median ≥ base − 3% on both and ≥ +10% on at least one; fixed-100 CPU per datagram ≤ base + 3% on both endpoints; traces show DISPATCH on worker 0 ≥ 90% of its runs under fixed-500; `drop_sink_full` = 0 at fixed-500. | Any go criterion missed in either replication block. If tails regress while `drop_sink_full` > 0, B1 is wrong; if CPU rises > 3% at 100 Mbit/s, the work-conserving rule is failing to keep the moderate-rate chain local. |
| **3. Netpoll token + backstop** (libgo, epoll and kqueue), `GOF_POLL_TOKEN=1` on top of stage 2 | Section 5.1. New tests: readiness observed within Δb + interval when every worker runs (a) yielding fibers (the wave 26 starvation case) and (b) a non-yielding spin; push in the drop-to-block window; an earlier timer added while one worker holds the token and another waits on its condvar (O6); stop while holding the token. | The wake-bracket probe (perf.md wave 27, Linux) gives ≤ 1.1 thread wakes per idle readiness (from 2.005). Fixed-100 CPU per datagram ≤ −8% on the Linux sender (poller `try_to_wake_up` was 23% of samples) and ≤ 0% on macOS. High-rate criteria as in stage 2, against stage 2 as base. | Any starvation test fails or exceeds its bound; wake ratio > 1.3; any high-rate criterion missed. |
| **4. Darwin timers under the token** (u19cz.21) | The holder waits with a leeway-controlled EVFILT_TIMER; holder-only skip in `sleepers_add`. | Pre-gate: P3 extended to that timer gives p50 lateness ≤ 50 µs at a 1 ms wait, on a quiet host. Then macOS fixed-100 CPU per datagram ≤ −3% against stage 3, with no tail criterion missed. | The pre-gate fails (keep the conservative signal and stop), or any loss above stage 3's at fixed-100. |
| **5a. u19cz.12, datagram-bounded** (Linux) | Chains capped so the channel holds ≤ 64 datagrams; event pool. | Receiver CPU per datagram ≤ −3% at 100 and 300 Mbit/s; tail criteria as stage 2; `drop_sink_full` = 0. | Tail criteria missed. |
| **5b. u19cz.20, bounded** (Linux) | Flush at k ≤ 4 or before park/yield; Linux only. | Sender CPU per datagram ≤ −3% at 100 Mbit/s for C-C and C-Rust; tail criteria. | Tail criteria missed, or macOS behaviour changes at all. |
| **6a. Production worker count** | Repeat the stage 3 acceptance once with `FIPSD_WORKERS` unset (workers = ncpu). | No criterion worse than at `FIPSD_WORKERS=2`. | Regression: placement for N ≥ 3 needs revisiting before any default flip. |
| **6b. ov6k4 fused outbound** (Linux, bare metal only) | One outbound job per datagram. | Sender CPU per datagram ≤ −5% and paced median ≥ base on bare-metal Linux. | Otherwise stays deferred. |

Default flips (homes and the token on by default) happen only after stages 2–3 pass in both replication
blocks on both OSes, and on bare-metal Linux for the Linux tails.

## 8. Grounding probes (wave 30, this lane)

Small, read-only scratch programs, not linked against libgo. Scratch directory
`/Users/bizarro/Documents/Projects/nostrc-wt/w30-design/.scratch-d` on macOS and `~/w30-design` on the VM.
Both were deleted afterwards. Built with `cc -O2 -Wall` (plus `-lpthread`). macOS timings ran under
`lockf /tmp/w30-mac-perf.lock`, VM timings under `flock /tmp/w30-perf.lock`. Sources were copied to the VM
with `COPYFILE_DISABLE=1 tar --no-xattrs`.

**P1 — native flow headroom** (`headroom.c`). An AF_UNIX pair sized like `wire_flow()` (SO_SNDBUF on
the daemon half and SO_RCVBUF on the client half, both 16 × 4096). Writes nonblocking 1200-byte datagrams
(stream: 1204-byte frames) until it blocks. Command: `./headroom`.

| Platform | Type | Whole frames | Effective buffer sizes |
|---|---|---:|---|
| macOS 27 (M4 Max) | SOCK_STREAM (framed) | 54 | 65,536 / 65,536 |
| macOS | SOCK_DGRAM | 53 | 65,536 / 65,536 |
| Linux 7.0 VM | SOCK_SEQPACKET | 57 | 131,072 / 131,072 (kernel doubles; skb truesize accounting) |
| Linux | SOCK_STREAM | 57 | 131,072 / 131,072 |

**P2 — one-hop vs two-hop readiness** (`hop.c`). Writer thread: one 8-byte timestamped datagram every
500 µs, 2,000 events, so the receiver is idle between events. `two`: a poller thread blocks in one-shot
epoll/kqueue and signals the worker's condvar (libgo today); the worker reads and re-arms. `one`: the
worker blocks in epoll/kqueue itself (the token design's idle path). Reported: receiver-side thread CPU
per event (`CLOCK_THREAD_CPUTIME_ID`, poller + worker) and send→handled latency. Alternating pairs:
`for r in 1 2 3; do <lock> sh -c './hop one; ./hop two'; <lock> sh -c './hop two; ./hop one'; done`.

| Platform | One-hop CPU µs/event (6 runs) | Two-hop CPU µs/event (6 runs) | One-hop p50 latency µs | Two-hop p50 latency µs |
|---|---|---|---|---|
| Linux VM | 9.59, 17.21, 7.84, 19.84, 24.30, 20.26 (median 18.5) | 40.00, 65.94, 22.45, 91.24, 103.17, 91.49 (median 78.6) | 22.8–415.3 | 44.7–97,866 |
| macOS host | 4.06 (one pair only) | 10.73 (one pair only) | 5.0 | 10.0 |

On macOS only the first alternating pair ran. The remaining five sat behind other lanes' holds on the
shared perf lock until the background job's time limit stopped them, and they were not re-run.

The second hop costs 2.9–4.6× the idle-path receiver CPU on the VM, in every pair. The latency columns are
mostly a picture of VM noise: the same binary's p50 moved by more than 10× within the series. This is the
upper bound on the per-readiness saving, not a daemon measurement. The daemon's acceptance is stage 3.

**P3 — Darwin timed-wait lateness** (`oversleep.c`, macOS only). 1,000 unsignalled timed waits per cell,
measuring wake time minus intended deadline (monotonic). `abs` is libgo's REALTIME conversion
(`pthread_cond_timedwait`); `rel` is `pthread_cond_timedwait_relative_np`; `kev` is a kevent wait with a
relative timeout on an empty kqueue. Command:
`for w in 200 1000 5000; do for m in abs rel kev; do ./oversleep $m $w; done; for m in kev rel abs; do ./oversleep $m $w; done; done`.

Lateness in µs (p50 / p99 / max), both orders shown:

| Wait | `abs` (libgo today) | `rel` (u19cz.21 candidate) | `kev` (token holder) |
|---|---|---|---|
| 200 µs | 81 / 4065 / 7149; 59 / 287 / 1374 | 60 / 670 / 2500; 59 / 767 / 1837 | 34 / 966 / 2632; 35 / 2502 / 37023 |
| 1 ms | 261 / 3657 / 7112; 261 / 907 / 1645 | 261 / 2997 / 16879; 262 / 701 / 1995 | 136 / 1378 / 3425; 136 / 1347 / 4252 |
| 5 ms | 1260 / 3916 / 15712; 1258 / 1308 / 1617 | 1258 / 1435 / 2582; 1258 / 1337 / 8649 | 634 / 711 / 1064; 633 / 651 / 741 |

The median lateness is **systematic timer leeway, not noise**: about 25% of the requested wait for both
condvar forms (`abs` and `rel` are identical at p50), and about 12.5% for a kevent timeout. Two
consequences follow. A relative condvar fixes wall-clock steps but not lateness, so the u19cz.21
"skip the signal, the idle worker wakes by itself at its deadline" assumption is false on Darwin by about a
quarter of every wait: the skipped-signal stage's 6.63% loss is the expected result. And the token
holder's kevent timeout is not precise either, so stage 4 must use a leeway-controlled timer
(EVFILT_TIMER with NOTE_LEEWAY or NOTE_CRITICAL, to be measured with this probe) before any skip is
allowed. The host was heavily loaded (load average about 24), which inflates the p99 and max columns,
not the p50 pattern.

## 9. Bead map

| Bead | Sections | Go/no-go |
|---|---|---|
| `u19cz.18` | 4.4 (worker-poll rows), 5.1, 7.3 stage 3 | ≤ 1.1 wakes per idle readiness (from 2.005); Linux sender CPU at 100 Mbit/s ≤ −8%; starvation and stop tests; high-rate criteria against stage 2 |
| `u19cz.10` | 4.1, 4.2, 5.2, 5.3, 7.3 stages 1–2 | Stage 2: tails ≤ base, paced ≥ +10% on one OS and ≥ −3% on both, CPU at 100 ≤ +3%, dispatcher home ≥ 90%, `drop_sink_full` = 0 |
| `u19cz.12` | 4.3, 4.4, 5.3 (B3), 6, 7.3 stage 5a | Datagram-bounded channel; receiver CPU ≤ −3%; tails; after stage 3 |
| `u19cz.20` | 4.4, 6, 7.3 stage 5b | Linux only, flush k ≤ 4 or at park; sender CPU ≤ −3%; tails |
| `u19cz.21` | 4.4, 6, 7.3 stage 4, 8 (P3) | Subsumed by the token. Pre-gate: a leeway-controlled kevent timer runs ≤ 50 µs late at p50 for a 1 ms wait (condvars run ~25% late). Then macOS CPU ≤ −3% against stage 3, with no fixed-100 loss increase |
| `nostrc-ov6k4` | 6, 7.3 stage 6b | Bare-metal Linux only: sender CPU ≤ −5%, paced ≥ base |

## 10. Risks and open questions

- **The headroom model is the load-bearing hypothesis.** D0 (stage 0) tests it cheaply. If raising
  `pending_per_flow` does not move fixed-500 drops, sections 4.3–4.4 need revising before stage 2.
- **Work-conserving placement might stay local too often.** If the "W has nothing else queued" condition
  rarely holds under load, dispatcher and delivery stay together and stage 2 shows no gain. Stage 1 traces
  answer this before any tuning.
- **Backstop intervals.** The values (Δb = 1 ms, ceiling 10 ms, quiet period 50 ms) are starting points
  taken from Go's sysmon. Stage 3 tests (a) and (b) pin the bound. The values are not tuned on the VM.
- **Sender-side refusals.** The model explains the receiver well. On the sender it predicts that decoupled
  readers admit into the dispatcher's mailbox during dispatcher stalls; client-socket refusals and mailbox
  refusals are not yet separated in the harness output.
- **The macOS halves** of the u19cz.12 and u19cz.20 rejections were noise (4.5): those changes were never
  measured on macOS at all. Their Linux halves stand, with the mechanisms in 4.4.
- **Multi-poller partitions** (section 3) are a latent placement defect at production worker counts,
  independent of this design.
