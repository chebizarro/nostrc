Metadesk release traversal (md-y6s4, md-u94m): PATCH-class internal correction folded into fipsd and libfipsnode 0.2.0 Unreleased. Embedded configured-only rendezvous can defer a fresh offer until the application names that exact runtime peer. Shared-public-IPv4 peers explicitly added at runtime can use advertised routed RFC1918 candidates when local candidate sharing is enabled. ABI 6, configuration schema/defaults and wire formats unchanged.

nostrc-1kq4v: Windows mDNS LAN discovery is MINOR-class functionality folded into the already-unreleased fipsd 0.2.0 (published 0.1.0) and libfipsnode 0.2.0 (unreleased). The existing C engine uses Winsock multicast and packet info plus IP Helper interface enumeration and change notifications. No ABI 6, SOVERSION, DNS-SD wire or opt-in default change; no release or tag.

nostrc-zeewl (wave42 win-heap): libgo stays 0.3.1 Unreleased; PATCH-class correction folds in, with no API, ABI or behaviour change on a correct pthreads. libgo creates its scheduler TLS keys (current worker, current poller) when the process, or the library holding libgo such as libfipsnode, loads, instead of in `gof_sched_init()` on whichever thread first starts the scheduler. winpthreads (MSYS2 14.0.0) can hand the same key to concurrent first `pthread_key_create()` calls in a process: libgo's worker key and nsync's per-thread waiter key both came out as key 0 when a fips_node_stop() thread's first nsync wait overlapped the scheduler's start, so the runtime thread took its nsync waiter for a scheduler worker and queued fibers into it (Windows `FipsNodeStartStopRaceTest` exit 0xc0000374, STATUS_HEAP_CORRUPTION). Creating the process's first keys at load also leaves every later library's first key uncontended. New `GoFiberTlsKeyRaceTest` races first keys against `gof_init()` in 40 fresh processes (10 of 40 failed before the fix on the Windows VM).

nostrc-ojbrq (wave42 B-bugs): no version bump; benchmark-only C11 build fix. The `coord_cache` benchmark explicitly converts mutable array pointers to read-only array pointers at the call sites. This makes the optional GCC `-Werror -Wpedantic` benchmark build conforming, without changing workload or shipped libfips-core artifacts.

nostrc-om0oq (wave42 B-bugs): PATCH-class internal fipsd correction folded into 0.2.0 Unreleased. Probe teardown and failed session opening no longer keep an unused rekey carry on the dispatcher stack; both use its existing discard slot and wipe it immediately. No API, ABI, wire or CLI change. `FipsdNodeStackBudgetTest` now drives probe-owned session teardown and asserts that its discard slot is wiped.

nostrc-hxa8e (wave42 B-bugs): PATCH-class fipsd and libfipsnode corrections folded into 0.2.0 and 0.1.0 Unreleased respectively (ABI 5 unchanged). Nostr traversal uses correlated dispatcher replies without parking the actor. Handoff queues IK and its cached-advert watch together; a stale CONNECT cannot bypass a later handoff or displace a newer advert's watch. No relay, wire, CLI or configuration change. `FipsdNostrTraversal_dispatcher_slow` holds the dispatcher while the actor answers a numbered punch and sends a fresh STUN transaction.

nostrc-jvrl9 (wave42 B-bugs): PATCH-class fipsd correction folded into 0.2.0 Unreleased. Live control `connect`, `unbar`, `path_show`/`path_pin`/`path_unpin`, and `probe_start` use the pinned upstream identity-error wording and each command's own error envelope. No API or ABI change. `FipsdControlRepliesTest` checks the exact text.

nostrc-891h5 (wave42 B-bugs): PATCH-class fipsd correction folded into 0.2.0 Unreleased; no API, ABI or wire change. Quiesce still checks for unsent loopback TCP data and FIN when the saved descriptor identifies the app endpoint. If that handle was closed, possibly leaving a duplicate open, it uses the stack-end and in-flight samples instead of treating the stale handle as evidence of pending data. Regression: `FipsdUstackStopDupCloseTest`.

nostrc-u19cz.25 (wave42 K-flip): no version bumps: documentation plus an opt-in macOS measurement script, `fipsd/tests/perf_energy.py` (not built, installed or registered in ctest). The Darwin default idle wait stays the condvar; `GOF_IDLE_WAIT=kqueue` stays opt-in. A second gated M4 block confirmed its CPU saving (fixed-100 -12.7% send, -23.3% receive, 8/8), but at fipsd's default worker count it raised idle interrupt wakeups by 21-35% and 1 Mbit/s wakeups by 31-36%, failing the energy rule. A near-deadline-only `NOTE_CRITICAL` hybrid was measured and also failed (+8-20%). Follow-up nostrc-u19cz.26 (idle timer herd). Details in fipsd/docs/perf.md, Wave 42.

nostrc-u19cz.18 (wave42 P-poll): libgo stays 0.3.1 Unreleased; MINOR-class additive, opt-in change folds in, with no ABI change to a released struct and the default behaviour unchanged. New environment variable `GOF_POLL` (Linux and Darwin; ignored on Windows): `worker` gives each scheduler worker its own poll set (Darwin: the stage 1 per-worker kqueue; Linux: an epoll set with an eventfd wake source and an `epoll_pwait2` idle wait). An fd is armed one-shot on the set of the worker its waiting fiber parks on; a busy worker polls its own set every 100 µs, an idle one blocks in it, and no netpoller threads start. Default (poller threads) unchanged. The unreleased `gof_wake_stats` gains trailing `harvests`, `harvest_empty`, `owned_events` and `idle_io` counters. New tests `GoFiberOwnedPoll{Idle,StarveW1,StarveW2,StarveW4,Independence,StaleArm,CloseReuse,Stop}Test`, and every `GoFiberIo*` test again with the variable set (`GoFiber<name>PollWorker`); `GoFiberIdleWait*`, `GoFiberSchedStatsTest` and `GoFiberPollerRouteTest` run in either mode. fipsd and the other components unchanged (the perf harness's wake bracket counts the new idle wakes); no release or tag. Measurements are in `fipsd/docs/perf.md` (Wave 42: scheduler stage 2).

nostrc-u19cz.21 (wave41 S-sched): libgo stays 0.3.1 Unreleased; MINOR-class additive, opt-in change folds in, with no API or ABI change and the default behaviour unchanged. New environment variable `GOF_IDLE_WAIT` (Darwin only; ignored elsewhere): `kqueue` makes each scheduler worker idle in its own kqueue, with a latched `EVFILT_USER` wake source and a one-shot `EVFILT_TIMER` `NOTE_CRITICAL` deadline, instead of a `CLOCK_REALTIME` condvar timed wait; the idle wait is then precise, so a timed park no longer signals an idle worker that is already due by its deadline. Default (`condvar`) unchanged. New tests `GoFiberIdleWait{Skip,Deadline,EarlierTimer,Stop,StopBg,Seam}Test`. fipsd and the other components unchanged; no release or tag. Measurements are in `fipsd/docs/perf.md` (Wave 41: scheduler stages 0 and 1).

nostrc-u19cz.24 (wave41 S-sched): libgo stays 0.3.1 Unreleased and fipsd stays 0.2.0 Unreleased; PATCH-class corrections fold in. No API, ABI, wire or configuration-schema change. libgo: a netpoller wake returns a fiber to the worker it last ran on whichever poller saw the readiness (partition routing moved I/O fibers among workers 0..npollers-1). fipsd: the runtime defaults to one netpoller (cfg.pollers, then `GOF_NPOLLERS`, then 1) instead of clamp(workers/4, 1, 4), the effective default before nostrc-u3hqy; extra pollers on the shared kqueue each woke on every readiness on macOS. `GoFiberPollerRouteTest` and `FipsdRuntimeWorkersPollers*Test` are test-only. libfipsnode and the other components unchanged; no release or tag.

nostrc-u19cz.23 (wave41 I-instr): libgo stays 0.3.1 Unreleased; MINOR-class additive API folds in, with no change to any scheduling decision. New opt-in placement and wake statistics: `gof_set_role`, `gof_sched_stats_set_enabled`/`_enabled`/`_reset`, `gof_sched_role_stats`, `gof_sched_wake_stats`, `gof_sched_stats_json` and `gof_sched_stats_dump`, with the structs `gof_role_stats` and `gof_wake_stats` and the environment variable `GOF_SCHED_STATS` (default off). Off, each instrumented site costs one relaxed load. Worker threads are now named `gof-w<N>` and netpollers `gof-poll<N>` on Linux and macOS. New test `GoFiberSchedStatsTest` and bench `gof_bench_wake_bracket`. fipsd stays 0.2.0 Unreleased; additive, with no wire, CLI or configuration change. A native datagram the dispatcher can't hand to a full client sink now counts in the new C-only counter `native.drop_sink_full` (it counted in `native.drop_flow_queue_full` before; that counter keeps only allocation failures and full flow queues). There is a new C-only control request `sched_stats` (`{"reset":true}` starts a new window after reading), answered only when the daemon runs with `GOF_SCHED_STATS=1`, and with statistics on, fipsd writes the statistics to stderr at shutdown. The daemon's long-lived fibers are tagged by role. New tests: `FipsdNativeSinkFullTest` (sink-full drops counted as `drop_flow_queue_full` before the fix) and `FipsdControlTest`'s `sched_stats` cases. Measurements are in `fipsd/docs/perf.md` (Wave 41).

Wave 40 P-perf (`nostrc-1uyih`): no version bumps, documentation only. A dispatcher-turn clock for batch-tolerant dataplane `hs_now()` sites was measured in 12 alternating locked 100 Mbit/s pairs per platform. It showed no CPU-per-datagram improvement on either macOS or Linux, and a worse Linux loss tail, so it was not retained. The numbers and per-site analysis are in `fipsd/docs/perf.md` (Wave 40).

nostrc-l0blp (wave40): fipsd stays 0.2.0 Unreleased; PATCH-class private correction folds in (an internal handlers field; nothing shipped sets it). No public API, ABI, wire, CLI or configuration change. fipsd_node_handlers_config gains an optional `published` channel: after each control snapshot it publishes, the dispatcher try-sends to it, which never blocks. It replaces the test-only fipsd_test_published global. The test helper nt_await_converged now wakes on each node's publications in every build, not only on its notices. In a build without FIPSD_TEST_HOOKS, a view change that came with no notice (a peer's tree announce, published on the next tick) used to leave the wait asleep until its deadline. New test: FipsdNodeConvergedWakeTest, unhooked. A notice-free publication lands after the helper has read its view; the wait ran to its 60 s deadline before the change and converges in milliseconds after. FipsdTcpDisconnectFarewellTest, wave 39's flake, no longer needs the hooked provider.

nostrc-jck95 (wave40): fipsd stays 0.2.0 Unreleased; PATCH-class private correction folds in. No API, ABI or wire change; one control reply changes. A control `disconnect` for an npub the node holds no peer for now answers upstream 6e44e88b api_disconnect's "peer not found: <npub>" and touches nothing. Before, it cancelled a dial in flight to that npub, dropped its reconnect and configured entry, and answered success. An npub upstream cannot read is refused in PeerIdentity::from_npub's words ("invalid npub '<npub>': <reason>"), not "invalid peer npub". The new src/control/npub.c matched upstream's text for 60,056 generated inputs. libfipsnode's fips_node_peer_remove and the shutdown drain do not use this path and are unchanged. FipsdControlRepliesTest covers the dialled peer, case folding and every refusal.

nostrc-ulogl (wave40): fipsd stays 0.2.0 Unreleased; PATCH-class private correction folds in. No API, ABI, wire, CLI or configuration change. The session send path and the session tick no longer hold a whole session_ext (~33 KB) on the dispatcher's 256 KB fiber stack to ask whether a destination has coordinates; a closed session's unread carry moves to dispatcher-owned storage, wiped at once. macOS TSan Debug frames: session_send 36,176 -> 288 bytes, hs_session_tick 36,352 -> 448. session.c is now under fipsd's -Wframe-larger-than=16384 guard, which rejects the old code. FipsdNodeStackBudgetTest gains the session send legs (held, opened, queued, tick, close; two nodes with established sends both ways). Dispatcher peak with them: ASan+UBSan Debug 61,920 -> 47,232 bytes, TSan Debug 52,344 -> 28,336.

nostrc-99vl0 (wave40): fipsd stays 0.2.0 Unreleased; PATCH-class private correction folds in. No API, ABI, wire, CLI or configuration change. The userspace TCP stack's round-trip estimator (RACK-TLP, lighter) no longer locks out once ACKs come later than the tail loss probe's 200 ms floor. A retransmission now withholds the sample only of an ACK that covers resent data (Karn by sequence), where before it cleared every send time, and a full timing ring keeps its oldest segments, the next to be acknowledged, where before it dropped them. Before, SRTT stayed frozen and each silence drew a needless probe (27 to 42 in one `FipsdUstackTest` scenario under CPU starvation, each D-SACKed, no RTO). New test: `FipsdUstackLateAckTest` (14 probes before, 1 after, bound 3). `FipsdUstackTest`'s bound is unchanged.

nostrc-7axc8 (wave40): fipsd stays 0.2.0 Unreleased; PATCH-class private correction folds in. No API, ABI, wire, CLI or configuration change. A graceful stop no longer resets a stream whose application has just half-closed: the userspace TCP stack's quiesce check now samples the stack end of the stream pair in one call that sees the end of stream as well as bytes (a non-blocking peek; on Windows FIONREAD and a zero-timeout select). On a loopback-TCP pair it first samples the application's end for bytes and a FIN the stack end has not acknowledged (Linux SIOCOUTQ, macOS TCP_CONNECTION_INFO, Windows SIO_TCP_INFO), so bytes still in that end's send buffer or in transit hold the quiesce too. New internal seam points `USTACK_SEAM_PUMP_EOF` and `USTACK_SEAM_QUIESCE_APP_SAMPLED`. New tests: `FipsdUstackStopHalfCloseTest`, `FipsdUstackStopHalfCloseLoopbackTcpTest` and `FipsdUstackStopUnsentLoopbackTcpTest`. Before the fix the check said "quiesced" in 4 runs of 4 for each, and with that assertion disabled the peer got a RST and no FIN. Follow-up: nostrc-891h5 (an application that duplicates and closes its pair end makes the stop wait out its bound).

Wave 40 `nostrc-q9vyo`: PATCH-class correction folds into unreleased fipsd 0.2.0 and libfipsnode 0.1.0 (ABI 5 unchanged). Each Nostr subscription handle takes only the event kind its REQ asks for: traversal signals from the traversal REQ, adverts from the advert REQs. A relay that sent a traversal offer on an advert REQ had it routed as a signal, and because the pool drains one REQ after another, that copy could overtake an earlier offer still queued on the traversal REQ. Offers on the traversal REQ are now admitted in the order the relay sent them. No public API, wire, CLI or configuration change. Regression: `FipsdNostrRuntimeTest` (an offer sent only on the advert REQ is not admitted; the advert sent after it on the same REQ is the ordering barrier). The intermittent `offer_in_gap` abort, which followed from the fixture's hostile INJECT, is gone.

Wave 40 `nostrc-ka1el`: PATCH-class correction folds into unreleased fipsd 0.2.0 and libfipsnode 0.1.0 (ABI 5 unchanged). A runtime-held peer's advert that arrives while an IK leg toward it is pending is no longer lost when that leg fails. Queuing its NAT CONNECT no longer marks the cached advert delivered: the traversal actor answers by event id (accepted once a traversal is under way, declined otherwise), and a decline for a pending leg leaves a one-shot dispatcher watch armed by the same ordered read. The first dispatcher pass after the leg ends with the peer unlinked asks the rendezvous actor to offer that advert again, only if it is still the author's cached one (same event id, unexpired, out of cooldown). No timer, polling, public API, wire, CLI or configuration change. The same watch is armed at a held traversal's own HANDOFF, so an accepted traversal whose IK fails is offered again from its cached advert; that IK failure counts in the traversal failure streak, whose cooldown bounds the retries. Regressions: `FipsdNostrTraversal_handoff` (a newer advert declined during the pending leg) and `FipsdNostrTraversal_handoff_failed` (the accepted traversal's own IK fails); after the IK failure neither has a newer advert or offer, and both link from the cached advert.

Wave 40 `nostrc-frbjo`: PATCH-class correction folds into unreleased fipsd 0.2.0 and libfipsnode 0.1.0 (ABI 5 unchanged). A live Nostr advert cannot start another NAT traversal while the node is running IK on a handed-off tuple. Before making a local CONNECT attempt, the traversal actor asks the node dispatcher whether a link or dial leg exists, ordered behind the handoff. An IK failure or link removal leaves the next attempt eligible; fresh inbound offers retain the same-key restart path. No public API, wire, CLI, or configuration change. Regression: `FipsdNostrTraversal_handoff` (signed local relay adverts, gated UDP IK, and successful retry after IK failure).

Wave 39 `nostrc-lv8g1`: PATCH-class fix folds into unreleased libnostr 2.5.3. The WebSocket owner closes retired sockets directly between service calls, so a pending upgrade cannot overwrite a queued asynchronous kill and leave an ownerless socket alive. No public API, ABI, or Nostr wire change.

Wave 39 `nostrc-eymbm`: no version bumps. Windows CTest registrations in NIP-05, NIP-11, NIP-46, and NIP-47 can locate the build-tree JSON DLL without changing the invoking shell PATH or installed artifacts.

Wave 39 W-build (`nostrc-2dx8n`): no version bumps. NIP-55L core, libblossom, libvault, and top-level test fixtures build on native Windows without changing shipped artifacts. Top-level Windows CTest registrations use the build-tree JSON DLL. The fork/waitpid TLS regression test remains POSIX-only; the NIP-55L service option does not disable its core test coverage.

nostrc-73694 (wave39): fipsd stays 0.2.0 Unreleased; PATCH-class private correction folds in. No API, ABI, wire, CLI or configuration change. The userspace TCP stack's fiber now feeds the packets already queued in its pipes into lwIP (up to 32 per pipe) before lwIP's timers run on each turn. Before, a turn whose wait had chosen another case could run a due RTO while the ACK that answered it sat unread in a pipe, for example after a stall of the stack's thread. The vendored lwIP is unchanged. New internal test seams `ustack_test_mute_in` and `ustack_test_watch_ticks`. New test: `FipsdUstackQueuedAckTest` (2 RTOs per run in 3 runs of 3 before the change, none after).

nostrc-ip5iq (wave39): fipsd stays 0.2.0 Unreleased; PATCH-class private correction folds in. No API, ABI, wire, CLI or configuration change. A graceful stop no longer quiesces while the userspace TCP stack's up pump holds bytes it has taken off the application's descriptor and not yet handed to the stack. That window let the stop report success while dropping the application's last bytes. The quiesce check now samples the descriptor's unread bytes before the pump's in-flight count, the reverse of the pump's count-then-take. New internal test seam `ustack_test_seam`. New tests: `FipsdUstackStopInflightTest` and `FipsdUstackStopInflightLoopbackTcpTest`. Before the fix the check said "quiesced" in 4 runs of 4, and with that assertion disabled the reader got 0 of 3000 bytes. Follow-up: nostrc-7axc8 (an end of stream in the same gap becomes a reset).

Wave 39 E-embed (`nostrc-w66or`, `nostrc-89qiv`, `nostrc-edu77`, `nostrc-iyyk8`): libfipsnode stays 0.1.0 Unreleased and moves to ABI 5 (`FIPS_NODE_ABI_VERSION`), an additive MINOR-class change. No exported symbol is added or removed (still 27). The changes are: a new enum `fips_rendezvous_state` (NONE, CONNECTING, UP, FAILED); new `fips_node_status` fields `rendezvous`, `relays`, `relays_usable`, `relays_live` and `advert_published`, taken from reserved space (`reserved[16]` becomes `reserved[11]`, so the size is unchanged); and the appended event `FIPS_EVENT_RENDEZVOUS = 11`. A running node whose Nostr rendezvous has FAILED reports DEGRADED; `fips_node_peer_add` then fails with ENETDOWN, and `fips_node_peer_remove` returns 0. fipsd stays 0.2.0 Unreleased; PATCH-class corrections fold in, with no wire, CLI or configuration change. A stop issued during a start now always stops and joins the runtime thread (w66or). A new traversal attempt for a peer key, either our own CONNECT or a fresh offer, now supersedes that key's handed-off session, so a peer restarted with the same key re-links in about 2 s instead of waiting out the 120 s answer window (89qiv). Upstream 6e44e88b ends the session at `punched`. The Nostr runtime's NIP-11 gate counts the one-result refetch against `max_subscriptions` (1 for a signal relay, 2 for an advert relay, 3 for both). A refetch CLOSED with `error:` is re-sent once after the advert REQ swap; one CLOSED with `rate-limited:` is re-sent once, at the relay's backoff deadline (iyyk8). Follow-up `nostrc-frbjo`.

nostrc-2fbim, nostrc-qi3vl (wave39): fipsd stays 0.2.0 Unreleased; PATCH-class link-lifecycle parity corrections fold in, with no wire, CLI, control, configuration or libfipsnode API change. A transport's DISCONNECTED for the endpoint a peer sends on now waits for the link opens submitted before it, so a Disconnect the peer sent before closing removes it as a Disconnect with the sender's reason, not as a lost carrier. It is ignored once the transport holds a newer connection at that endpoint, and the peer carries on over it, as upstream 6e44e88b's peers outlive their connections. The TCP transport no longer refuses a new outbound connection to an address whose deliberately closed connection is still draining its writer (upstream close_connection_async takes it out of the pool first), so a control `connect` right after a `disconnect` links. Tests: FipsdNodeCarrierClosedTest (a seam on the fixture's crypto results), FipsdTcpReconnectTest.

nostrc-3r1yt (wave39): fipsd stays 0.2.0 Unreleased; PATCH-class control parity correction folds in, libfipsnode API unchanged (it does not carry these replies). The control `connect` reply for a fresh dial is now upstream 6e44e88b api_connect's `{"address","npub","refreshed":false,"transport"}` (was `{"result":"connecting"}`), and `disconnect` replies api_disconnect's `{"disconnected":true,"npub"}` (was `{"result":"disconnected"}`) and its error `peer not found: <npub>` (was `peer not found`). fipsctl and fipstop print replies whole and read no `result` key. FipsdControlRepliesTest pins the serialized text.

nostrc-4pg4o (wave39): fipsd stays 0.2.0 Unreleased and libfips-core unreleased; PATCH-class private corrections fold in, with no wire, CLI, control or configuration change and libfipsnode API unchanged. The node dispatcher's 256 KB fiber stack held whole settle legs and metadata (the settle core's `run`, 78,720 bytes under macOS ASan+UBSan Debug), two ~8.5 KB rekey records per handshake plan (`dial_start` and `settle` ~38.7 KB each), and a 64 KB per-bit count in bloom's `mark_changed`/`refresh`. Settle steps now take and replace legs through the additive `fips_settle_leg_take_owned`/`fips_settle_leg_open_owned` and keep a msg1-free `meta_head`; a plan's setup record and link carry live in dispatcher-owned scratch on the settlement, valid inside one run; bloom keeps per-bit counts saturated at two in two bitmaps (identical output). The dial chain's measured peak fell from 228,896 to 47,232 bytes. libgo stays 0.3.1 Unreleased: MINOR-class additive `gof_stack_paint`, and `gof_info.stack_used` now reports a painted stack's high-water mark (layout unchanged). Guards: `-Wframe-larger-than=16384` on the dispatcher chain's fipsd and libfips-core sources, and FipsdNodeStackBudgetTest (half the stack).

Wave 38 `nostrc-a5g07`: PATCH-class receive-backpressure fix folds into unreleased libnostr 2.5.3, with no public API, ABI, or wire change. Managed WebSockets retain frames delivered in the current libwebsockets input batch after receive flow control takes effect, then drain them in order before resuming reads. The managed socket no longer closes on a local receive pause deadline; drain drives resumption. WebSocket keepalive and subscription-level overflow recovery policies are unchanged.

Wave 38 W-build (`nostrc-nwhh3`, `nostrc-3ey7y`, `nostrc-0odrl`): no version bumps. The libnostr test fixtures use portable environment setup and a libwebsockets-owned loopback port; the mock relay retains Wave 37's portable formatting. The fipsd/libfipsnode relay fixtures are registered only when libsoup 3 is available. No shipped build dependency, API, ABI, CLI, or wire change.

nostrc-fz3ea (wave38): libfipsnode stays 0.1.0 Unreleased and ABI 4 (`FIPS_NODE_ABI_VERSION`); no symbol, structure or value changes, only behaviour and doc comments. fipsd stays 0.2.0 Unreleased; PATCH-class parity correction folds in. A connect (control `connect`, `fips_node_peer_connect`) for a peer the node holds whose link is not live now dials the given address beside that link, as upstream 6e44e88b `api_connect` does through `try_active_peer_alternative_addresses`. Control answers upstream's `{npub, address, transport, refreshed: true}`; `fips_node_peer_connect` reports `FIPS_CONNECT_DIALING`. With nothing to dial (UDP `nat`, or a dial to the peer already under way) the control reply is `{npub, address, transport, refreshed: false}` (was `{"result":"connected"}`), and the embed outcome is still `FIPS_CONNECT_HELD`. A live peer is unchanged. A leg dialled beside the held link survives that link's loss, unless it shares the lost link's pair; a crossing leg ends with it as before. New test: `FipsdNodeConnectHeldTest` (POSIX and Windows).

nostrc-zx71h (wave38): fipsd stays 0.2.0 Unreleased; PATCH-class correction folds in. No API, ABI or configuration change. A notified link removal (operator disconnect, the drain's per-peer disconnect at stop, a redial-loop bar, shutdown) now seals its `Disconnect` farewell inline on the dispatcher, under the link's own counter, and hands it to the transport before anything closes the link's connection, as upstream 6e44e88b sends it before `admin_removal` closes the pair. Before, the seal went to a crypto worker and completed after the same dispatcher step had closed the connection, so a TCP or BLE peer never received it and saw only a lost carrier. The deliberate close drains it. The farewell still goes only on a connection the transport holds, so a transport that connects on a miss (BLE) never dials for it. The dataplane's asynchronous-farewell path (its stale exemption, post-close guard and lane-admission exemption) is gone. Wire-visible: the control `disconnect` now tells the peer `ConfigurationChange`, as upstream `api_disconnect` does (was `Shutdown`); the drain and shutdown keep `Shutdown`. The internal `LINK_DOWN` notice now carries the removal's close kind and reason. Tests: `FipsdTcpDisconnectFarewellTest` (new, POSIX) and `FipsdBleTwoNodes{Sdu,Fd}Test` step 5 check that the peer's removal is that `Disconnect` with the sender's reason (each failed before: LinkDead, TransportFailure). `FipsdNodeFarewellTest` now checks that the farewell is sent before the close, and is not sent once the connection is lost.

nostrc-bubmr (wave38): fipsd stays 0.2.0 Unreleased; PATCH-class private correction folds in. No API, ABI, wire, CLI or configuration change. The Nostr rendezvous's NIP-11 capability gate accepted a relay only when `limitation.max_filters` was absent or at least 2, but every REQ fipsd sends carries one filter (traversal 21059 `#p`, the advert REQ and its replacement 37195 `#d`, and the one-result refetch), so a relay advertising `max_filters: 1` was wrongly refused. It now needs at least 1; `max_subscriptions` stays the separate concurrency check. Upstream 6e44e88b has no such gate. The test relay fixture can advertise and enforce a `max_filters` cap (CLOSED on a REQ over it); `FipsdNostrRuntimeTest` runs both relays at `max_filters: 1` and checks every REQ path reaches them under the cap.

Wave 38 `nostrc-xxptg` is test-only (no version bump): FipsdUstackBackpressureTest prints its counts unbuffered, splitting any retransmission into RTOs, probes, RACK resends, SYNs, bare FINs and data, with connect times. Not reproduced in 623 Windows runs (310 base, 313 wave 38). The remaining candidate is filed as nostrc-73694.

nostrc-zfm86 (wave38): fipsd stays 0.2.0 Unreleased; PATCH-class private correction folds in. No API, ABI, wire, CLI or configuration change. A userspace TCP connect no longer gives up after about 6.75 s. lwIP resends a SYN at its 1 s initial RTO without backing off and stops after 6 resends. A kernel backs off as RFC 6298 5.5 says (Linux: about 127 s), so a mesh path that took a few seconds to come up (link or session handshake messages lost under loss) failed the embedded node's connect with ETIMEDOUT, and the spike peer aborted. The stack now doubles a SYN's RTO after each resend: the same 6 resends, at 1, 3, 7, 15, 31 and 63 s, giving up at about 63.5 s; a connect's own timeout still bounds it. On the SYN-ACK the RTO goes back to lwIP's estimate. The vendored lwIP is unchanged. At 35% loss on Linux, base aborted 4 runs in 6 at connect; with the change 8 of 8 connected, in 3.8 to 16.9 s. New test: `FipsdUstackSynBackoffTest` (SYNs lost for 10 s; connected at 15.0 s with gaps of 0.76, 2.03, 4.08 and 8.17 s; without the change ETIMEDOUT at 6.36 s).

nostrc-w4ktp (wave38): fipsd stays 0.2.0 Unreleased; PATCH-class private correction folds in. No API, ABI, wire, CLI or configuration change. The userspace TCP stack resends a lost retransmission and a lost tail without waiting for lwIP's RTO (0.5 to 1 s, then a go-back-N resend). It uses RACK-TLP (RFC 8985) in a lighter form, built on the stack's own SACK recovery. The stack keeps a per-connection round trip estimate in microseconds (per-segment samples; SRTT and RTTVAR as in RFC 6298). RACK marks the hole's retransmission lost once data sent after it is SACKed. A tail loss probe goes after max(2 SRTT, SRTT + 4 RTTVAR, 200 ms) without an ACK, or at least 1.5 SRTT + 300 ms with one segment out. The vendored lwIP is unchanged. Its private transmit hook now reports every data segment, new or resent (`fipsd_lwip_tcp_xmit_hook`), and the port gains `fipsd_lwip_now_us`. The internal `fipsd_ustack_counters` gains `tlps` and `lost_retransmits`, and the spike peer prints them. Mixed interop at 1% loss on Linux: no RTO in 40 runs (base: 47 in 50) and close tails of at most 0.25 s (base: up to 1.5 s). New test: `FipsdUstackRackTlpTest` (a lost retransmission, a lost last segment and a lost last two, each recovered in 0.001 to 0.31 s; RTOs of 0.75 to 1.01 s without the change).

nostrc-46i2p (wave38): fipsd stays 0.2.0 Unreleased; PATCH-class private correction folds in. No API, ABI, wire, CLI or configuration change. The userspace TCP stack no longer lets lwIP's deferred FIN (`TF_CLOSEPEND`, left when lwIP cannot allocate the FIN's segment) land on a retransmission waiting in an otherwise empty unsent queue. That would put the FIN inside the stream, so a peer holding the data above it would read a truncated stream with a clean end. The stack holds such a FIN itself and queues it once the unsent tail is the stream's end. The vendored lwIP is unchanged. The internal `fipsd_ustack_counters` gains `fins_held`. New test: `FipsdUstackPendingFinTest` (failed 5 runs in 5 without the hold: B read end of stream after 6 of 12 segments).

nostrc-zgxad (wave37): libfipsnode stays 0.1.0 Unreleased; MINOR-class additive API folds into the unreleased version. ABI version 3 → 4 (`FIPS_NODE_ABI_VERSION`): new `fips_node_peer_connect(node, npub, transport, addr, flags, &outcome)`, so 27 exported `fips_*` calls (was 26; `FIPSNODE_EXPORTS` and its link-time export check). It is the embedding's form of upstream 6e44e88b `Node::api_connect` and of the control `connect` command, and runs through the same handler: an ephemeral dial (not persisted, no auto-reconnect, not a configured peer) to the given transport and address. The new `fips_connect_outcome` reports `FIPS_CONNECT_DIALING`, `_HELD` (a dial or handshake already exists), `_PEER_LIVE` (already linked; idempotent) or `_PATH_CANDIDATE` (linked, and the address was offered to the multipath machine as 7kojg's control `connect` does). Errors: `EINVAL` (arguments, own npub, flags), `ENODEV` (transport not configured), `EPERM` (peer barred), `ECONNREFUSED` (admission refused), `ENETDOWN` (node not running), `ECANCELED`, `EAGAIN`, `ENOMEM`. A link it makes arrives as `FIPS_EVENT_PEER_UP`, like any other. No existing function, structure or value changes, and no pkg-config change. fipsd stays 0.2.0 Unreleased: the control `connect` logic moves into internal `hs_connect`, shared by the new internal `fipsd_node_handlers_peer_connect` (a claimed handler ticket, waited on until the handler resolves it or the runtime stops). Control output is unchanged byte for byte. No wire, CLI or configuration change. Upstream's alternate-address dial for a held peer without a live link (`refreshed: true`) is still unported (nostrc-fz3ea). New tests: `FipsNode{Shared,Static}ConnectTest` (two processes over UDP; dial, PEER_UP, idempotent repeat, stream echo), plus the error contract in `FipsNode{Shared,Static}ApiTest`.

nostrc-da3zw (wave37): fipsd stays 0.2.0 Unreleased; PATCH-class private correction folds in. No API, ABI, wire, CLI or configuration change. A change to the Nostr rendezvous's held peer set (`fips_node_peer_add`/`_remove`, TRACK/UNTRACK) no longer stops the relay pool and re-REQs everything. The old stop dropped the subscriptions on the client without a CLOSE, so for the length of the gap a 21059 traversal offer still sent by the relay on the old subscription id was thrown away. The runtime now uses libnostr pool subscription handles (nostrc-9vzd3), one per relay and role, scoped as upstream's `push_subscribe`: the traversal REQ (`dm_relays`) is never touched, and only the advert REQ (`advert_relays`) is replaced make-before-break. The new REQ carries `since` = now − advert TTL, and the old one is CLOSEd at the new one's EOSE on that relay. A burst of TRACK/UNTRACKs is coalesced into one replacement. A NIP-11 `max_subscriptions` too small for two advert REQs swaps break-before-make. A CLOSED on the replacement makes room by dropping the old REQ only for a cap, a rate limit or AUTH (`nostr_simple_pool_classify_closed` BACKOFF or AWAIT_AUTH), and the pool reissues it; any other reason keeps the working REQ. Adverts are deduplicated by `event.id` before signature checks. A relay retry closes only that relay's handles, and a NIP-11 re-probe joins the running pool without stopping it. The relay fixture gains `fixture_arm_on_req` (deliver an event as the next REQ arrives) and `fixture_refuse_req` (answer the next REQ with CLOSED). FipsdNostrRuntimeTest gains an offer sent during peer add, remove and a burst (it failed before the fix), and refused replacements (restricted keeps the REQ; a cap recovers).

Wave 37 `nostrc-3ey7y` is test-only (no version bump). `nostrc-dhu8j` makes the unsupported Windows Nym opt-in fail during configure rather than during compilation; this PATCH-class build correction folds into unreleased fipsd 0.2.0, with no libfipsnode ABI change.

Wave 37 `nostrc-k2vq7`: Windows gains Nostr relay rendezvous and UDP traversal. This MINOR-class platform addition folds into unreleased fipsd 0.2.0 and libfipsnode 0.1.0; no ABI, wire, or control-schema change.

nostrc-n9rbl (wave37): fipsd keeps its unreleased version; no API, ABI, wire or control-schema change. A BLE link pooled for a device (inbound, the node's dial, or a probe) now resolves that device's pending probe at once, as upstream's retry tick (`drop_connected`) does when it runs while the link is up. Left to the tick, a failed probe outlived a link closed before one ran, and the prober re-probed the peer as soon as the node's deliberate close took the link from the pool, while the peer still held it: the peer declined the probe as a duplicate node and, once the old link's close landed, neither channel was left.

nostrc-n8pt0 (wave37): fipsd keeps its unreleased version; no API, ABI, wire or control-schema change. A BLE send that finds no link at the address now fails after starting a background dial there, as upstream 6e44e88b `BleTransport::send_lane` calls `connect_async` on a miss (an in-flight dial or the dial backoff still holds it off), so a later send (a msg1 resend or data) finds the channel. This is upstream's split: the node's own redial on a failed msg1 resend (nostrc-ingdr) is upstream's `nowait_on` for transports whose send reports `NotConnected` (TCP, Tor, Nym), and is inert for BLE, whose send leaves the address connecting. The node seals a link's `Disconnect` farewell as its removal begins and closes the connection in the same step, so the farewell reaches the transport after the close (upstream sends it before). It is now sent only on a connection the transport still holds, so BLE never redials an address the node has just closed. Test-only follow-up: FipsdBleTwoNodes step 6 holds both radios' dials from each carrier loss until both nodes have seen it, since a frame in flight at the loss now dials the address (Linux ASan under load: Fd 14/1,000 failed at the unlinked check before, base 0/500). A BLE dial in flight that a node close abandoned is now joined when the address is asked for again (connect or send), as upstream connect_async joins `connecting`, which its close leaves alone; a second dial raced the first to a duplicate-node decline and left its handshake leg to the 30 s deadline.

nostrc-gvvki (wave37): fipsd stays 0.2.0 Unreleased and libfipsnode stays 0.1.0 Unreleased (ABI unchanged); no API, wire or control-schema change. A connection the userspace TCP stack releases to lwIP at close with data still queued (an orphan, or one detached after the peer's FIN) now keeps wave 36's loss recovery: RFC 6675 duplicate-ACK counting, D-SACK undo, adaptive threshold and SACK-gated NewReno partial ACKs. The recovery state moved from the connection to a per-PCB lwIP ext arg (`LWIP_TCP_PCB_NUM_EXT_ARGS` 1 → 2) that lwIP frees with the PCB. Before, a loss in such a tail waited for the RTO against a Linux peer. `fipsd_ustack_counters` gains `rtos` (internal struct, not in libfipsnode's ABI). Vendored lwIP unchanged.

nostrc-5ectc (wave36): libfipsnode stays 0.1.0 Unreleased; MINOR-class additive API folds into the unreleased version. ABI version 2 → 3 (`FIPS_NODE_ABI_VERSION`): new `fips_node_peer_add(node, npub, flags)` and `fips_node_peer_remove(node, npub)`, so 26 exported `fips_*` calls (was 24; `FIPSNODE_EXPORTS` and its link-time export check). A runtime peer is held as a configured `via_nostr: true` peer is: its advert is tracked and dialled as given, and its traversal offers are answered under `configured_only` too. This follows upstream 6e44e88b's offer peer set, which `Node::update_peers` changes at run time. Answering starts or stops when the call returns. Removal keeps an existing link, as `update_peers` does. No existing function, structure or value changes, and no pkg-config change. fipsd stays 0.2.0 Unreleased; the PATCH-class private change folds in. The Nostr rendezvous runtime gains a lock-guarded runtime-peer admission set beside the published configuration in `traversal_allowed`, internal `fipsd_nostr_runtime_add_peer`/`_remove_peer`, an `UNTRACK` actor command, TRACK making room in a full advert cache, and the internal `fipsd_assembly_rendezvous` accessor. No wire, CLI, control-output or configuration change. On Windows, where the relay rendezvous is still unported, the calls return `ENOTSUP`. New tests: `FipsNode{Shared,Static}RendezvousTest` (POSIX, local relay fixture), plus runtime-peer contract checks in `FipsNode{Shared,Static}ApiTest`.

nostrc-lwzr1 (wave36): build-only; no version, API, ABI or wire change. GCC suppresses pedantic diagnostics only for the generated NIP-55L D-Bus binding; handwritten code retains its warning policy.

nostrc-69pyw (wave36): build-only; no version, API, ABI or wire change. Root ASan/UBSan options instrument and link first-party targets in every build type, not only Debug. Redundant per-target sanitizer flags are removed; Debug retains its effective instrumentation and optimization.

nostrc-ywdqs (wave36): fipsd stays 0.2.0 Unreleased and libfipsnode stays 0.1.0 Unreleased (ABI unchanged); no API, wire or control-schema change. The embedded node's userspace TCP now tolerates reordering. lwIP offers SACK (`LWIP_TCP_SACK_OUT` 1) and its hooks add D-SACK. Against a SACK peer the ustack recovers loss as RFC 6675 does, undoes a needless fast recovery on D-SACK (RFC 3708) and raises that connection's duplicate-ACK threshold (up to 32), with extended limited transmit (RFC 4653) and NewReno partial ACKs resent only when SACK shows a hole. SACK had been off because a Linux receiver compresses its duplicate ACKs or carries them on data, which lwIP's Reno ignored, so every loss waited for the RTO. `fipsd_ustack_counters` gains `dsacks`, `reorder_undos` and `partial_held` (internal struct, not in libfipsnode's ABI). Peers without SACK, and orphaned connections, keep lwIP's Reno. Vendored lwIP unchanged.

nostrc-ingdr (wave36): fipsd keeps its unreleased version; no API, ABI, wire or control-schema change. A handshake leg whose msg1 resend finds no connection at the address it dialled now starts a background connect there, as upstream's `send_nowait` (`may_dial`) and BLE `send_lane` do, so a BLE or TCP channel that dies after msg1 went out is redialled at the next resend instead of the leg failing every resend until its handshake timeout. That was the BLE SDU fixture's rare step-5 failure: a probe pending from the fixture's refused discovery reached the peer while it still held the old verified link and was declined, and the node-directed redial's leg rode that dead channel. FipsdBleTwoNodesSduTest adds the deterministic case.

nostrc-o6g67 (wave36): test-only; no version, API, ABI or wire change. FipsdTcpTest's lane-stall fixture now parks the writer deterministically, as nostrc-65sa6 did for the stream-lane fixture: it never reads before the park, keeps enough frames sent ahead to fill the send buffer, pins the far end's receive buffer, and counts the frames taken before the park from the writer's own count. Under 14 CPU hogs on macOS ASan the old fixture passed 40/40 with default socket buffers and 0/40 with 256 KiB buffers (the writer never parked within the 15 s watchdog); the new one passed 40/40 with each.

nostrc-6onh5 (wave36): fipsd keeps its unreleased version; no API, ABI, wire or control-schema change. A UDP send that finds the socket's send buffer full no longer drops the datagram. As upstream's `AsyncUdpSocket::send_to` waits for writability, a fiber's send now parks until the socket takes the datagram (libgo readiness or the pended overlapped send; no sleep or poll); libgo reports such a zero-timeout send as ETIMEDOUT, Winsock as WSAEWOULDBLOCK, and both count as backpressure. A dataplane worker never parks on the socket: UDP's `send_batch`, now built on every platform (so macOS and Windows workers batch UDP as Linux does), hands the frame the socket cannot take and every later frame of the batch back as `FIPSD_TRANSPORT_SEND_DEFERRED`, and the worker holds them on the send gate for the dispatcher to send in order. ENOBUFS and other errors still fail the frame and count as send errors. Closing a connected UDP socket now cancels a send parked on it. New host-only diagnostics `send_parked` and `send_deferred` (not in control output). FipsdUdpBackpressureTest covers the send seam on every platform; FipsdUdpSndbufPrivilegedTest (Linux, root) fills a real SO_SNDBUF in a private network namespace by holding its loopback skbs with `sch_plug`.

Wave 35 `nostrc-n11dl`: test-only, no version change. The simulated BLE node-directed redial settles past late handshake legs; the first carrier-loss redial always uses B and still requires both nodes to clear all legs before redialling.

Wave 35 `nostrc-7kojg`: fipsd 0.1.1 → 0.2.0 (unreleased). Control `connect` to a live peer now uses the upstream reply (`npub`, `address`, `transport`, `refreshed`, `detail`) in place of `result: connected`. With multipath enabled the address is offered as a Request candidate. No mesh wire or libfipsnode ABI change.

nostrc-65sa6 (wave35): test-only; no version, API, ABI or wire change. The Tor/Nym stream-lane fixture (`fipsd/tests/stream_lanes.h`) no longer reads frames off the held proxy socket before the writer parks, so its backpressure is certain instead of a race (it had needed 110 to 28594 frames on macOS and could pass FipsdTorTest's 15 s watchdog under load). FipsdTorTest's watchdog names the awaited signal and prints the lane case's live socket state.

nostrc-85vxz (wave35): build-only; no version, API, ABI or wire change. `-DGO_ENABLE_TSAN=ON` now instruments and links the whole workspace in every build type, not only Debug: a Release or RelWithDebInfo TSan build had instrumented only the vendored nsync and failed to link `libnostr-json` against it. libjson's per-library sanitizer copy is gone; Debug TSan, ASan/UBSan and non-sanitizer builds generate identical build graphs.

nostrc-9q3af (wave35): fipsd stays 0.1.1 Unreleased and libfipsnode stays 0.1.0 Unreleased (ABI unchanged); no API, ABI, wire or control-schema change. The mixed TUN/embedded run's retransmits at 25 ms netem delay were not fipsd's: traces of every UDP send and receive in both nodes had each frame sent in FMP counter order and none lost, while the netns loopback's per-CPU delivery behind netem handed the receiver up to a dozen frames out of order. `mixed_tun_interop.sh` now steers that loopback's receive processing to one CPU (`REORDER=1` keeps the reordering as a stress) and gains `STATS_DIR`/`PCAP` drop and reorder accounting. Local drops counted but absent from upstream's `show_metrics` (send failures, dataplane backpressure and stale completions; inbound undecodable, unauthenticated and replayed frames) are now logged at the first and each doubling.

Wave 34 `nostrc-mmbvh`: the network monitor now honours the existing `node.netmon.poll_interval_secs` (default 5 s) alongside native notifications on all platforms. Values that overflow the ticker's unsigned millisecond input are rejected rather than wrapping. This PATCH-class correction folds into unreleased fipsd 0.1.1 and libfipsnode 0.1.0; no ABI or wire change.

Wave 34 `nostrc-jqi14`: PATCH-class correction folds into unreleased fipsd 0.1.1 and libfipsnode 0.1.0. TCP, Tor, and Nym report the current pool state for a dial address, so a queued event for a previous connection cannot end its replacement dial. No public API, ABI, or wire change.

nostrc-hllw3 (wave34): fipsd stays 0.1.1 Unreleased and libfipsnode stays 0.1.0 Unreleased (ABI unchanged); PATCH-class correction folds into both. As upstream 6e44e88b `reap_leg`/`hold_lost_dial`, a dial leg reaped at its handshake deadline while its peer is held with a live link (the losing leg of a crossing) now leaves its address with the peer's path machine when multipath is enabled: a connect-request candidate for an addressed dial, an mDNS-feed report for an mDNS-advert dial, nothing for a neighbour's key claim. Legs now carry their dial origin (`fipsd_dial_origin`, internal `fipsd_node_handlers_connect_from`). A dial that fails while its peer is held no longer publishes `FIPSD_NOTICE_HANDSHAKE_FAILED` (so `FIPS_EVENT_HANDSHAKE_FAILED` is no longer posted for a linked peer); upstream emits nothing for it either. No wire change.

nostrc-0fqh4 (wave34): fipsd stays 0.1.1 Unreleased and libfipsnode stays 0.1.0 Unreleased (ABI unchanged); PATCH-class correction to the embedded node's userspace TCP folds into both. Two window-limited lwIP ends tripped spurious fast retransmits with no loss (about 1,000 per 4 MiB echoed both ways): the bare-ACK numbering hook put ACKs up to 3 bytes below the receiver's RCV.NXT (window-scale rounding; now Linux's `tcp_acceptable_seq` slop), and lwIP read the ACK field of such out-of-window bare ACKs as duplicate ACKs and answered every bare ACK at its window's right edge. Unacceptable bare ACKs (RFC 9293 3.10.7.4) are now dropped unread, answered at most every 500 ms per connection; the right edge is acceptable, as in BSD and Linux, by a one-token change to the vendored lwIP 2.2.1 (`tcp_in.c`, marked `fipsd (nostrc-0fqh4)`, recorded in `fipsd/lwip/FipsdLwip.cmake` and the embedded-IPv6 design doc). The internal `fipsd_ustack_counters` gains `oow_acks`. No FIPS wire, public API or ABI change.

Wave 33 `nostrc-bthow` / `nostrc-fdv9b`: PATCH-class corrections to IPv6 host delivery and asynchronous send ownership fold into the unreleased fipsd 0.1.1 and libfipsnode 0.1.0 versions; no public API, ABI, or wire change. `nostrc-rqzo4` documents an intentional existing MTU policy; no version change.

nostrc-dyelh (wave33): fipsd stays 0.1.1 Unreleased and libfipsnode stays 0.1.0 Unreleased (ABI unchanged); PATCH-class BLE correction folds into both unreleased versions. A node dial leg waiting for its transport took the next `CONNECTED`/`DISCONNECTED` for its address as the dial's outcome, so a `DISCONNECTED` queued by a link the address had before, read after the leg joined a dial still in flight, ended the leg (`HANDSHAKE_FAILED`, no msg1) while the dial went on to connect. As upstream's `poll_pending_connects`, which asks `connection_state` rather than reading events, those events now only wake the leg. It reads the address's state through a new optional transport op, `connection_state` (`fipsd_transport_connection`: none, connecting, connected, failed). BLE implements it as upstream `connection_state_sync` (a pooled link, a dial in flight, the dial backoff). A leg waits while the dial is in flight, starts when a link holds the address, and fails otherwise. Transports without the op keep the previous behaviour. The simulated radio gains `fipsd_ble_radio_set_hold` (dials wait and are made on release), and `FipsdBleTwoNodes{Sdu,Fd}Test` gain a deterministic regression (`stale_disconnect`).

nostrc-n64iq.17 (wave32): libfipsnode stays 0.1.0 Unreleased; ABI version 1 → 2 (`FIPS_NODE_ABI_VERSION`), additive: new `FIPS_EVENT_STATE` (value: the new `fips_node_state`), and `FIPS_NODE_RUNNING`/`FIPS_NODE_DEGRADED` now follow the running node (they were latched at start). No function, structure or existing value changes; hosts built against ABI 1 keep working and may see an event kind they do not know. fipsd stays 0.1.1 Unreleased: PATCH-class private changes fold in (polled transport watchers, UDP and TCP, make their first bind during start as event-driven ones do, so a node whose transports bind starts READY instead of DEGRADED; the lifecycle signals each status publication on a private channel). No wire-format, CLI, control-output or configuration change.

nostrc-u3hqy: libgo stays 0.3.1 Unreleased and fipsd stays 0.1.1 Unreleased; PATCH-class correction folds into both unreleased versions. `gof_sched_init` cleared the scheduler state before reading the `gof_set_nworkers`/`gof_set_npollers` presets, so neither ever applied (`gof_set_npollers` since its introduction; `gof_set_nworkers` since nostrc-n64iq.7, which left every fipsd runtime on `GOF_NWORKERS` or one worker). The presets now live outside that state. No API/ABI change; `GoFiberSchedPresetsTest` and the `FipsdRuntimeWorkers*` scenarios are test-only. libfipsnode and the other components unchanged; no release or tag.

nostrc-n64iq.7/.8 (wave31): new component libfipsnode 0.1.0 Unreleased, first declaration: the embedded FIPS node library (`fipsd/include/fips/node.h`, `fipsd/src/embed/`), built from fipsd's sources and installed as `libfipsnode` shared (SOVERSION 0, exactly the 24 `fips_*` calls exported) and static (`libfipsnode.a`, one partially linked object on ELF/Mach-O), with `libfipsnode.pc`/`libfipsnode-static.pc`; ABI version 1 (`FIPS_NODE_ABI_VERSION`). It compiles a private, hidden copy of libnostr-json's backend (`libjson/src/json.c`) on ELF and Mach-O, so it depends on no in-tree shared library there. libgo stays 0.3.1 Unreleased: MINOR-class additive `gof_set_nworkers` (pre-init worker count, ahead of `GOF_NWORKERS`) folds into the unreleased version; existing calls unchanged. fipsd stays 0.1.1 Unreleased: PATCH-class private changes fold into the unreleased patch (the runtime sizes the scheduler with `gof_set_nworkers` instead of `setenv`, plus the private `ignore_worker_env` option; `fipsd_config_parse_layers`; the assembly's `notices` option; the IPv6 shim's control-only passthrough and `passthrough_drops` counter; `fipsd_ustack_accept_until`). No daemon wire-format, CLI, control-output or configuration change. libfips-core, libfipsnative, libnostr, libnostr-json, fipsctl and fipstop unchanged; no release or tag.

nostrc-dsdu3.17 (Buzz W16): Groundhog 0.13.1 → 0.14.0 (Unreleased). MINOR: Buzz Workspaces add relay membership, channels, DMs, forum and workflow views, and optional read-state sync. Upgraded encrypted stores use schema v16 and cannot be opened by 0.13.x. Version sources and package metadata are aligned; Latest release and Release tag are unchanged. No bump for libnostr, BUD-02, nostr-gobject or nostr-gtk: the Buzz changes do not alter their shipped interfaces.

nostrc-dsdu3.13 (Buzz W12): Groundhog community administration is MINOR-class functionality included in Groundhog 0.14.0 (Unreleased). Built for Buzz `88e740075fea7a088ade2eb8abd8ee4f1444e2a4`. Invite links are bearer secrets shown once and not stored; Workspace icon uploads use the existing unencrypted Workspace media path. No changes to the shipped libnostr, BUD-02, nostr-gobject or nostr-gtk interfaces or versions.

nostrc-e7ajy: libnostr stays 2.5.3 Unreleased; no numeric bump. PATCH-class correction: with libwebsockets 4.3+ the shared client context uses a private lws log context instead of lws's process-global one, whose unlocked refcount (LWS_MAX_SMP 1) another lws context on another thread in the same process (an embedded server, or the in-process test relays) could race until lwsl_refcount_cx() aborted; libnostr no longer rewrites the host's global lws log level on every connection (pre-4.3 lws sets it once). No API/ABI change. nostrc-yaxfo (Groundhog, test-only, no bump): the standalone call packaging project skips test-groundhog-call-settings, which needs the main tree's private test bus.

nostrc-b207v (security review 2026-11-29, batch 4): signet stays 0.10.0 Unreleased; PATCH-class security corrections fold into the existing unreleased minor. Corrections: (SG-01) a TCP session's signing authority is bound to the identity pubkey it proved at authentication — the custody callback now verifies the currently stored key still matches it, so management key rotation cannot silently re-key an old session (mismatch returns net.signet.Error.Unauthenticated "Identity key rotated; re-authenticate"); (SG-02) NIP-46 senders without an active binding charge a separate hard-capped replay budget (max/8, floor 1024, per-scope 64) instead of the bound-client cache, so junk envelopes cannot deny service to bound clients; (SG-03) the TCP D-Bus transport caps admitted connections (64) and closes peers that never authenticate within 30 s, before object registration; (SG-04) challenge issuance rejects at the per-agent/global capacity instead of evicting live proofs — the bootstrap HTTP endpoint already mapped that to 429 "challenge capacity reached", which is now exercised (behavior change: repeated issuance past capacity is refused, outstanding proofs always survive); (SG-05) the bootstrap handoff wipes its owned plaintext pairing copy with sodium_memzero after wrapping, including on wrap failure; (SG-06) replay configuration values are range-validated at load (negative INI integers no longer wrap into huge unsigned limits; the replay-cache constructor independently rejects skew > UINT32_MAX/2); (SG-07) abandoned CTAP-HID reassembly fragments expire after 5 s instead of occupying channel slots indefinitely. No public layout/ABI change, no numeric bump, no published release or tag. Tests asserting the old challenge-eviction contract were updated to the rejection contract (their no-eviction security assertions are retained and now exercised).

nostrc-m1z51 (security review 2026-11-29, batch 3): nostr-gobject stays 3.1.0 Unreleased; PATCH-class security corrections fold into the existing unreleased minor. Corrections: (GOBJ-01) pool relay state-changed callbacks are bound to the pool with a weak reference instead of a raw pointer — a relay removed from the caller-mutable store no longer runs its callback on a finalized pool; (GOBJ-02) the deprecated `nostr_relay_publish_async` takes an owned serialize/deserialize snapshot of the event synchronously (callers may release their event immediately) and checks cancellation before publishing; (GOBJ-03) `gnostr_relay_publish` pins the core relay under core_lock with an independent ref and registers with the worker runtime, so dispose/shutdown cannot hand it a stale or cleared pointer — it now fails with G_IO_ERROR_CLOSED when the runtime or relay is closed; (GOBJ-04) bip39/nip49/nip46-client state setters duplicate the argument before freeing the old value (the argument may alias the current getter result — was a use-after-free read); (GOBJ-05) key material in NIP-49 encrypt/decrypt/decrypt_to_keys, NIP-19 nsec decode/finalize uses non-elidable secure_wipe including error paths (was removable memsets and missing paths); (GOBJ-06) pairing-URI and NIP-19 decode GErrors no longer echo the input value (could carry pairing secrets or nsec material); (GOBJ-07) the NIP-11 max-message-length check compares in size_t and fails closed when event serialization fails (was an int-narrowing compare that skipped the check on serialization failure). Behavior notes for release notes: pool relay-state callbacks stop at pool finalization; the deprecated publish_async returns NOSTR_ERROR_INVALID_EVENT for events that cannot round-trip a signed serialization; publish errors when the relay runtime is closed; the listed GError texts changed. No public layout/ABI change, no numeric bump, no published release or tag. Tracked separately: nostrc-y3myb (latent third_party/nostrdb writer-thread double-free exposed, not authored, by the batch-1 heap layout; test-only skip-validation path).

nostrc-c8rjw: libnostr stays 2.5.3 Unreleased and signet stays 0.10.0 (next prerelease); no numeric bump. libnostr PATCH-class reconnect correction: an event dated ahead of the local clock no longer becomes a reconnect REQ's `since`, the refire overlaps its cursor by 60 s with event-id dedup, a read deadline closes the connection, and the pool drops cancelled, drained REQs; the MINOR-class additive limit getters `nostr_limit_ws_ping_seconds()` / `nostr_limit_ws_hangup_seconds()` (`NOSTR_WS_PING_SECONDS` / `NOSTR_WS_HANGUP_SECONDS`, defaults unchanged at 25/55) fold into the unreleased minor. signet PATCH-class: local-clock recovery window on every reconnect REQ, retired superseded REQs, CLOSED retry with backoff instead of health-tick re-REQs. No wire, storage or released-tag change; other components unchanged.

nostrc-tjlmf (security review 2026-11-29, batch 2): nip19 stays 0.2.0 Unreleased, nip44 stays 0.1.1 Unreleased, nip17 stays 0.1.1 Unreleased, nip46 stays 0.2.2 Unreleased, libnostr stays 2.5.0 Unreleased; PATCH-class security corrections fold into the existing unreleased versions. Corrections: (LN-05) bech32 decode/encode and bit conversions bound attacker-controlled input length (NOSTR_B32_MAX_INPUT_LEN=4096), validate 5-bit symbol ranges on encode, and check every allocation and size computation (was: NULL derefs on OOM while parsing attacker text); (LN-06) the lazy bech32 reverse table (published before initialization, first-call data race) is replaced by an immutable lookup; (LN-07) NIP-19 TLV decoders (nevent/naddr/nrelay/nprofile) apply strict framing (dangling byte or truncated value rejects the whole entity), require their spec-mandated fields, reject NUL in string values, and parse kind with unsigned shifts plus a range check; (LN-10) nsec import/export, NIP-46 client secret replacement, and NIP-17 seal/gift unwrap wipe secret-bearing temporaries with non-elidable secure_wipe on success and failure (nip17 plaintext DM buffers too); (LN-08) NIP-49 decrypt gates scrypt cost with a 1 GiB workspace budget (log_n <= 20) before touching the password; (LN-09) NIP-44 decrypt rejects oversized payloads at entry (wire max 65,603 bytes / base64 max 87,472 chars) before decode/canonicalization; (LN-13) libnostr `nostr_tags_get_all`/`nostr_tags_filter_out` return deep-copied collections instead of aliasing source tag pointers (freeing both no longer double-frees); dead uncompiled relay_optimized.c removed (its assume_valid path skipped network signature verification). Behavior notes for release notes: malformed bech32/TLV entities previously accepted (missing required fields, trailing bytes, NUL-bearing strings, kind > INT_MAX, >4096-char input) are now rejected; oversized ncryptsec/nip44 payloads are now refused. No public layout/ABI change, no numeric bump, no published release or tag. New regression cases in nips/nip19/tests/test_nip19_tlv.c and libnostr/tests/test_parsing_audit.c.

nostrc-c8vr2 (security review 2026-11-29, LN-01/02/03/04/12): libnostr stays 2.5.0 Unreleased; PATCH-class receive-path security corrections plus one MINOR-class additive limit getter fold into the existing unreleased minor. Corrections: (LN-01) the per-claimed-pubkey invalid-signature ban is removed from the network EVENT receive path — it attributed validation failures to an unverified author field, enabling local author-suppression; the removed helpers were private (relay-private.h), and the exported `nostr_limit_invalidsig_*` getters remain for ABI compatibility but no longer gate the receive path; metric `event_ban_drop` is gone and `event_invalidsig_record` is renamed `event_validation_rejected`. (LN-02) the compact JSON string parser rejects decoded U+0000, which is unrepresentable in its C-string result and desynchronized canonical serialization. (LN-03) the WebSocket client ingress rejects complete messages containing a raw embedded NUL and closes with LWS_CLOSE_STATUS_INVALID_PAYLOAD instead of parsing a truncated prefix. (LN-04/LN-12) `nostr_tag_to_json`/`nostr_tags_to_json` are rewritten with indexed writes, checked growth arithmetic and NULL propagation (was: quadratic strcat building reachable pre-authentication during canonical id recomputation, plus realloc-into-sole-pointer and strlen-on-NULL on allocation failure), and the event compact parser now detects silent tag-append allocation failures instead of producing incomplete events. Additive: `nostr_limit_max_tag_elements()` with `NOSTR_MAX_TAG_ELEMENTS` default 1024 (env-configurable); tags exceeding the element limit are rejected with `NOSTR_JSON_ERR_TAG_LIMIT`. Behavior changes for release notes: events containing \\u0000 in strings are rejected; relay messages containing raw NUL bytes close the connection; the invalid-signature ban no longer suppresses any author. No public struct layout or ABI change, no numeric bump, no published release or tag. New regression cases land in libnostr/tests/test_parsing_audit.c. Other components unchanged.

nostrc-9vzd3 (metadesk md-b970): libnostr stays 2.5.0 Unreleased; MINOR-class additive pool APIs fold into the existing unreleased minor: `NostrPoolSubscription`, `nostr_simple_pool_subscription_open`, `nostr_pool_subscription_close/free`, `NostrPoolRelaySnapshot`, `nostr_simple_pool_snapshot_relays/free`, and `nostr_relay_publish_and_wait_with_context`. Each handle owns its filters, callback lifetime, bounded event-ID dedup and CLOSED/AUTH recovery independently; relay snapshots own their URLs and copied state. Cancellation returns ECANCELED, cannot recall an admitted EVENT and does not let late OK change the cancelled outcome; duplicate pending same-ID waiters are rejected. PATCH-class fixes preserve recovery-window since through parked AUTH reissues and serialize disconnect completion with waiter retirement. Existing exported layouts and APIs retained, no numeric bump or published tag. nostr-gobject stays 3.1.0 Unreleased with no API/artifact change: callers already have access to its core pool; no new GTask/GIR ownership contract. New test targets/cases register ownership through CMake `nostrc_describe_test`.

nostrc-s46kr: no component version bump. Performance-baseline measurements, pin-bump preflight/tests and documentation only; no shipped artifact, API, ABI, wire, CLI or configuration change. Immutable C performance reference, workload and tolerance retained.

nostrc-u19cz.7 (wave26): libgo stays 0.3.0 Unreleased; MINOR-class additive POSIX `gof_io_register_owned_fd` folds into the existing unreleased minor wave. The owner controls all users and aliases, revokes with `gof_io_reset_fd` after quiescing users and before close/reuse or flag mutation, and may then omit per-call read/write nonblocking checks for that registration generation. No public layout or ABI break; Windows IOCP is unchanged. fipsd stays 0.1.1 (unreleased patch after 0.1.0): private TCP/TUN adoption and teardown wiring is PATCH-class, without wire, CLI, configuration or public API changes. No numeric version, published tag or release-column changes.

nostrc-7i6w: libnostr stays 2.4.0 Unreleased; MINOR-class additive API folds into the unreleased version: the per-connection NIP-42 session (`NostrRelayAuthState`, `NostrRelayFrameInfo`, `NostrRelayAuthStatus`, `NostrRelayAuthPolicy`, `NostrRelayAuthRequest` and its accessors/completion, `nostr_relay_set_auth_signer_full`, `nostr_relay_auth_start`, `nostr_relay_send_auth`, `nostr_relay_set_auth_result_callback_full`, `nostr_relay_get_auth_status`, `nostr_relay_get_connection_generation`, `nostr_relay_get_callback_frame`, `nostr_relay_auth_state_name`) and SimplePool CLOSED recovery (`NostrPoolRecovery`, `NostrPoolCallbackInfo`, `nostr_simple_pool_get_callback_info`, `nostr_simple_pool_classify_closed`, `nostr_simple_pool_recovery_name`); `nostr_relay_auth`/`nostr_relay_auth_wait` deprecated (kept, now session-correlated). Behavior changes called out for release notes: the pool no longer re-REQs CLOSED subscriptions on a 200 ms cadence (auth-required: once per later AUTH OK on the connection; rate-limited:/error: on a 1 s..60 s default ladder; other reasons only on a new connection), `nostr_simple_pool_set_closed_backoff(pool, 0, ...)` now restores that default ladder instead of immediate re-REQ, a new `subscribe()` supersedes held CLOSED REQs, `nostr_relay_publish()` of a kind-22242 event goes through `nostr_relay_send_auth()` (verified, not write-confirmed), and `nostr_event_copy()` no longer duplicates each tag's key (PATCH-class correction). No public struct layout change (private relay/subscription/registry fields only). nostr-gobject stays 3.1.0 Unreleased: additive `GNostrRelay::auth-result` signal (enum value appended before `GNOSTR_RELAY_SIGNALS_COUNT`), `gnostr_relay_get_authenticated()` becomes TRUE only on the relay's OK true (was: on send), the NIP-11 auth_required publish path consults the core session and returns AUTH_REQUIRED without queueing EVENT until AUTH is ACCEPTED (including while SIGNING/SENT; caller retries from auth-result), `gnostr_relay_set_auth_handler`/`gnostr_pool_set_auth_handler` deprecated (kept). Groundhog stays 0.13.0 Unreleased: its GNostrRelay scope/publish transports send AUTH through `nostr_relay_send_auth()`; internal only, no user-visible change. No wire-format change beyond what NIP-42 specifies; no release or tag.

nostrc-rttd4: fipsd remains 0.1.0 Unreleased; PATCH-class shutdown correction holds the crypto results channel open while an accepted inline producer runs and queues its completion, and refuses inline work after input closure. Private worker-set lifecycle only; no public ABI, wire, CLI or configuration change; no numeric bump, release or tag. nostrc-qj39u and nostrc-7aq0a are test-only timer-fixture and exact Bloom readiness corrections, with no version bump. Other components unchanged.

nostrc-wjtm: libgo remains 0.3.0 Unreleased; PATCH-class correction initializes the background-context vtable so cancellation checks and channel sends work. Background contexts use their owning base destructor exactly once through the vtable; the nostrc-jw23 no-vtable cleanup remains for plain base contexts. No API/ABI change or numeric bump; folded into the unreleased component. libnostr: no bump (only its background-context teardown test expectation changes).

nostrc-bmsti: libgo stays 0.3.0 Unreleased; PATCH-class performance change folds into the initial unreleased component. On POSIX, `gof_recvfrom`/`gof_sendto`/`gof_recvmsg`/`gof_sendmsg` on a descriptor below 4096 registered with `gof_io_reset_fd` check and set `O_NONBLOCK` once per registration (lock-free per-fd generation word, bumped by every `reset_fd`) and then pass `MSG_DONTWAIT` instead of an `fcntl(F_GETFL)` per call; descriptors never reset keep the per-call check, and a stale entry cannot block because of `MSG_DONTWAIT`. No API/ABI change; `fiber.h` and `fiber/README.md` document it. Windows (`io_win32.c`) and `gof_read`/`gof_write`/`gof_connect`/`gof_accept` unchanged. fipsd stays 0.1.0 Unreleased (unchanged source).
nostrc-02p6s: libfips-core stays 0.1.0 Unreleased; PATCH-class performance change folds into the initial unreleased component. `fips_rekey_outputs_clear` (`src/proto/rekey/mod.c`) wipes `items[0, count)` and `count` instead of the whole 57,992-byte list (a corrupt `count` above 48 still wipes everything); the result is byte-identical to the old full wipe because only `items[0, count)` is ever written (writer audit: Noise audit addendum R-1). `machine.h` documents the host rule (act on `items[0, count)` in place, never write past `count`); no API/ABI, struct layout, wire-format or behaviour change. The whole-struct test and the fake-node zero assertion are test-only. fipsd stays 0.1.0 Unreleased (unchanged source; it gains the cheaper clear by linking).
nostrc-rpqvh: fipsd stays 0.1.0 Unreleased; PATCH-class performance correction of the native API's inbound delivery folds into the initial unreleased daemon. The node's native receive fiber delivers up to 64 datagrams as a batch and writes a flow's datagrams straight onto the client's descriptor while its feeder holds nothing (one `sendmsg` per batch on a stream flow), queueing only what the client cannot take yet for the feeder, which writes up to 16 queued frames per write and parks on writability; a per-flow mutex and the feeder's backlog keep order and stream framing, debug `inject` and `arrive` included. Under load C-to-C receiver `native.drop_flow_queue_full` falls from tens of thousands per 4 s probe at 500-700 Mbit/s to hundreds (macOS; `fipsd/docs/perf.md` "Native delivery"). Every counter and its meaning, outcome and reply text, the socket buffer budget, `pending_per_flow`, the macOS datagram park/shed and `FIPSD_NATIVE_DGRAM_PARK`, stream framing, `SCM_RIGHTS`, registry limits, wire format, CLI, configuration and control output are unchanged; a flow may hold up to 16 datagrams in its feeder's hands beyond the queue (upstream: one). The private `fipsd_native_frame_send_fiber` is removed and `fipsd_native_iov_advance`/`fipsd_native_link_route` are added (internal). `perf_loopback.py` gains `--pairs` and per-probe `native_counters` (report-only, default output otherwise unchanged); tests only otherwise. libgo, libfipsnative, libfips-core, fipsctl, fipstop and fips-gateway unchanged; no numeric bump, release or tag.
nostrc-u19cz.2: libfips-core stays 0.1.0 Unreleased and fipsd stays 0.1.0 Unreleased; internal performance change folds into the initial unreleased components. The Noise AEAD primitive (`src/noise/aead_primitive.c`, private) gains a configure-time backend, `-DFIPS_AEAD_BACKEND=openssl|sodium` (default `openssl`): IETF ChaCha20-Poly1305 for payloads of 256 bytes or more runs on OpenSSL EVP (≥ 3.0, a private library context with the built-in default provider, one `EVP_CIPHER_CTX` per thread in a pthread key, scrubbed after every op), shorter payloads and the whole `sodium` build on libsodium. Output bytes, RFC 8439 framing, AAD handling, failure zeroing, error statuses and the Noise counter/Fork semantics are unchanged (`FipsDiffNoise` 83/83); 1400-byte seal/open is about 2.1× faster on an Apple M4, 64-byte at parity. libfips-core now links Threads with the OpenSSL backend (`Libs.private` gains the thread flags) and requires OpenSSL ≥ 3.0, already a dependency; libsodium stays required. No public API/ABI, wire-format, CLI, control-output or configuration change. `FipsCoreAeadResidueTest` and the `test_aead.c` reference/thread cases are test-only. libgo, libfipsnative, fipsctl, fipstop and fips-gateway unchanged; no numeric bump, release or tag.
nostrc-u19cz.3: fipsd stays 0.1.0 Unreleased; PATCH-class performance changes fold into the initial unreleased daemon. Packet crypto workers are dedicated OS threads (pthreads, winpthreads on Windows) instead of scheduler fibers that shared the dispatcher's thread. They block on bounded per-worker queues that are signalled only on an empty-to-non-empty transition, and their completions keep the existing results channel. Jobs carry a per-flow shard, so a flow completes in order. The dispatcher runs a job itself when no other input waits for it, the flow's worker is idle and a results slot is free for its completion, which avoids two thread wakes per job at moderate load. A packet slab is wiped once, over the bytes its tenant wrote. fipsd no longer re-wipes empty rekey output lists (58 KB each) or executes machine steps that produced no output. No wire-format, CLI, control-output, configuration or public API/ABI change. On POSIX the worker that sealed a data-lane UDP link frame to a numeric endpoint also sends it, under a per-peer-slot gate that the dispatcher bumps before a pair change, an epoch leaving the link's set, or a slot change; while any earlier data-lane frame of the slot is left to the dispatcher, later ones follow it there, so per-peer wire order equals submit order; counter reservation and every statistic stay on the dispatcher. TCP, Tor, Nym, Ethernet, BLE, loopback, Windows, farewells and path messages keep the completion-time send. An arrival's FMP open job also opens the session frame it carries, with its snapshot's keys; acceptance, the stale-epoch check and both replay marks stay on the dispatcher, and a failed pre-open takes the ordinary open. The `fipsd_worker_set`/node-context additions (`shard`, `after`, `fipsd_worker_set_run_inline`, `fipsd_node_dispatch_backlog`) and the transport op `send_concurrent` are private seams. libfips-core, libgo, libfipsnative, fipsctl, fipstop and fips-gateway are unchanged; tests are test-only; no numeric bump, release or tag.
nostrc-w3tfz: fipsd stays 0.1.0 Unreleased; PATCH-class performance change folds into the initial unreleased daemon. The dispatcher no longer rescans every leg, peer-record, configured-peer and session slot on each wake and after each batch: the handlers keep a per-subsystem deadline cache (legs with restart holds and configured retries, sessions, paths) that hot paths fold into (session steps and seals, path Bundle steps and accounting) and structural changes invalidate, rescanned exactly when a poll pass fires, on every tick and at the first wait 4 ms or more after an event; Debug builds audit it against an exact scan on every wait. Every timer still fires at its machine `next_wake`; a missed fold in a future change is late by at most one tick in Release, never lost. No libfips-core machine semantics, wire-format, CLI, control-output, configuration or public API/ABI change; libfips-core, libgo, libfipsnative, fipsctl, fipstop and fips-gateway unchanged; no numeric bump, release or tag.
nostrc-u19cz.4: libgo stays 0.3.0 Unreleased and fipsd stays 0.1.0 Unreleased; MINOR-class additive libgo API and PATCH-class fipsd performance changes fold into both initial unreleased components. libgo gains two Linux-only public calls in `libgo/fiber.h`, `gof_recvmmsg` and `gof_sendmmsg` (`recvmmsg(2)`/`sendmmsg(2)` with `gof_recvmsg`'s readiness contract per call; not declared on macOS or Windows); existing calls and every backend are unchanged. On Linux, fipsd's UDP receive fiber takes up to 32 datagrams per `recvmmsg`, each with its own source address and pktinfo/ECN/`SO_RXQ_OVFL` control, into transport events handed to the node without the per-packet copy (datagrams longer than the MTU are still accepted, up to the previous 64 KiB). A crypto worker sends a run of sealed data-lane UDP frames in one `sendmmsg`, with UDP GSO (`UDP_SEGMENT`) for runs of equal-size datagrams, under the same per-peer send gate (generation and held barrier, per-peer wire order, per-frame results and dispatcher-side accounting). GSO is probed per socket and dropped for a socket on the kernel's first refusal; the new environment switch `FIPSD_UDP_GSO=0` turns it off. macOS and Windows keep the per-datagram receive and send. No wire-format, CLI, control-output, configuration-file or public ABI change. The transport op `send_batch`, the job step `after_batch` and `fipsd_transport_emit_event` are private seams. Tests are test-only. libfips-core, libfipsnative, fipsctl, fipstop and fips-gateway are unchanged; no numeric bump, release or tag.
nostrc-u19cz.14: fipsd stays 0.1.0 Unreleased and libgo stays 0.3.0 Unreleased; PATCH-class performance changes fold into both initial unreleased components. fipsd's dispatcher runs a crypto job inline while at most eight events are queued for it (completions, transport events, peer commands, the command mailbox) instead of only when all are empty; shard order, the results-slot reservation, the per-peer send gate and the dispatcher-side replay marks and counters are unchanged (`FIPSD_NODE_INLINE_BACKLOG` and `fipsd_node_dispatch_backlog` are private seams). libgo's `sleepers_add` no longer wakes an idle scheduler worker for a new timed sleeper when every idle worker is already due to wake by that deadline on a monotonic condvar (Linux); a worker in an untimed or later wait still gets the signal, and the REALTIME fallback (macOS) always signals. On the Linux VM at a paced 100 Mbit/s the C sender's CPU per delivered datagram falls from 95-100 us to 59-63 us and the C receiver's from 66-68 us to 52-56 us (`fipsd/docs/perf.md` "Inline crypto at moderate rates"). No API/ABI, wire-format, CLI, control-output or configuration change; tests are test-only. libfips-core, libfipsnative, fipsctl, fipstop and fips-gateway are unchanged; no numeric bump, release or tag.
nostrc-x345n: fipsd stays 0.1.0 Unreleased and libfips-core stays 0.1.0 Unreleased; additive and internal performance changes fold into the initial unreleased components. libfips-core gains `fips_coord_cache_changes`, a C-only change feed with no upstream counterpart (per-slot `fips_coord_slot.changed` stamps and per-32-slot block stamps; `FIPS_COORD_CACHE_INDEX_WORDS` grows by two words per 32 slots; no existing call's results change). fipsd's dataplane snapshot publishes the coordinate cache as an immutable keyed-hash index of reference-counted parts rebuilt only where entries changed. A cached-coordinate lookup on the forwarding path is O(1) instead of a scan of every entry (31 us -> 0.13 us per packet at 50k), and a publish after a one-entry change costs microseconds instead of re-copying the cache (17 ms -> 3.3 us at 50k). Forwarding now applies upstream's expiry (`CoordCache::get`, live through `expires_at`); the old copy dropped an entry during its `expires_at` millisecond. No wire-format, CLI, control-output, configuration or public fipsd API change.
nostrc-z3kcb: fipsd stays 0.1.0 Unreleased; no numeric bump: test-only, plus two internal seams with no behaviour change. `FipsdBleTwoNodes{Sdu,Fd}Test` now drive two real nodes through the nostrc-o14sw verified-link challenger path over the simulated radio (the settled link is the tie-break loser; the peer reconnects at the same device address while the node still holds the old link as verified): the newcomer is held unannounced beside it under its own `#<id>` address, promoted only once the node's Noise authenticates the same identity (`peer_link`), the old link is then dropped and the XK session and its data survive with one link-level re-handshake; a same-address claimant of another identity, named or claiming the verified peer's key and authenticating as itself, is dropped and the verified link and session are untouched. The scenarios found no defect in the challenger path (`pool.c` unchanged; mutating the verdict or the identity check fails them). The BLE transport's internal one-slot `changed` wake (`transport/ble/internal.h`, read by tests only) now also fires when a challenger is pooled, the only edge a watcher of an unannounced link has, and the simulated radio gains `fipsd_ble_radio_orphan_links` (a half-open loss on one side, called by tests only). No wire-format, CLI, control-output, configuration or public ABI change; libfips-core, libgo, libfipsnative, fipsctl, fipstop, fips-gateway and fips-ble-agent unchanged; no release or tag.
nostrc-w3057: fips-ble-agent stays 0.1.0 Unreleased and fipsd stays 0.1.0 Unreleased; PATCH-class hardening folds into the initial unreleased fips-ble-agent: `fba_agent_create` (`src/ble-agent/session.c`) now keeps its own copy of `socket_path` (freed by `fba_agent_destroy`) instead of borrowing the caller's string, which its run thread kept dialling after `fba_agent_stop` returned. The shipped agent binary passes a process-lifetime string, so it was never exposed; the agent test harness freed the node that owned the path before joining the agent threads and an ASan run hit a use-after-free in `connect_to` (`session.c:493`). No wire-format, CLI, configuration or public ABI change (`session.h` is internal to the agent). The harness now joins its agent threads before freeing the nodes, and `FipsdBleAgentTest` gains a case that frees the caller's path before the agent's first dial (test-only). libfips-core, libgo, libfipsnative, fipsctl and fipstop unchanged; no numeric bump, release or tag.
nostrc-gfvud: fipsd stays 0.1.0 Unreleased and libfips-core stays 0.1.0 Unreleased; internal performance changes fold into the initial unreleased components. libfips-core's coordinate cache keeps an expiry index (`FIPS_COORD_CACHE_INDEX_WORDS` grows by one word per slot, `fips_coord_slot.expiry_pos`), so `fips_coord_cache_purge_expired` costs what it removes (same entries removed, same resulting state), and keeps the residents' `created_at` sum and a residency bitmap, so `fips_coord_cache_stats` is O(1 + expired) and iteration skips free slots; `fips_coord_cache_scan` drops its caller mark scratch (`FIPS_COORD_CACHE_MARK_WORDS` removed; fipsd is the only caller) and stops with its visitor. Results of every call are unchanged. fipsd's dataplane snapshot shares its cache section (ref-counted) and skips hashing it while the generation is unchanged and no entry has newly expired; the forwarding tables it publishes are unchanged. libfips-core's stats history keeps peers in stable slots with an address-order index (`fips_peer_stats.by_addr`, `fips_peer_rank`, additive `fips_stats_history_peer_at`), so an arriving peer no longer shifts the retained ones; `fips_stats_history_init`, sync semantics, queries and every Series are unchanged, and fipsd's control `stats` history rows keep address order through the accessor. No wire-format, CLI, control-output or configuration change; libfipsnative, fipsctl, fipstop, fips-gateway and libgo unchanged; no numeric bump, release or tag.
nostrc-e3ps5 (perf harness): no bump, test-only. `fipsd_perf_native` (`fipsd/tests/perf_native.c`, built only with `FIPS_ENABLE_BENCH`) wrote and read its throughput phase with raw `send`/`recv` on libfipsnative's descriptor, which on macOS and FreeBSD is a length-framed stream since nostrc-6ljk8: fipsd read the payload as frame headers, ended the flow (`EPROTO`) and the tool's next write failed with `EPIPE`, so `FipsdPerfLoopbackTest` failed on macOS (Linux, `SOCK_SEQPACKET`, was unaffected). The phase now uses `fips_native_send`/`fips_native_recv` on non-blocking streams, as the header requires; no shipped artifact changes (libfipsnative, fipsd and the rest unchanged); no numeric bump, release or tag.
nostrc-e3ps5: fipsd stays 0.1.0 Unreleased and libgo stays 0.3.0 Unreleased; MINOR-class additive functionality folds into both initial unreleased components. libgo gains two POSIX-only public calls in `libgo/fiber.h` (`gof_wait_writable(fd, lowat, timeout_ms)`, a writability wait with an optional low-water mark that the kqueue backend registers as `EVFILT_WRITE` `NOTE_LOWAT` and epoll refuses with `ENOTSUP`, and `gof_io_wake_writers(fd)`, a latched writer wake); existing calls, the epoll and IOCP backends and Windows (`io_win32.c`, declarations not exposed) are unchanged. fipsd on macOS no longer drops at a full client on an unframed datagram flow (upstream's Rust client included): the feeder parks on that low-water wait sized to the datagram, with a queue-overflow fallback to the counted `drop_client_buffer_full` and a new documented environment switch `FIPSD_NATIVE_DGRAM_PARK=0` restoring the old drop; a Darwin/FreeBSD datagram flow whose client close was taken by the feeder's write is now released (PATCH-class correction). FreeBSD, Linux, every reply byte, wire format, CLI and control output are unchanged. `FipsdNativeDgramParkTest`, the `FipsdNativeDgramKqueueTest` probe and the test seam events are test-only. libfipsnative, libfips-core, fipsctl, fipstop and fips-gateway unchanged; no numeric bump, release or tag.
nostrc-3vl7v: fipsd stays 0.1.0 Unreleased; PATCH-class corrections fold into the initial unreleased daemon: the node's control send lane now carries only path messages (as upstream) and the link handshakes (IK/restart/rekey msg1/msg2); MMP reports, tree announcements and heartbeats return to the data lane, because sealed under a new link epoch and sent past queued old-epoch data they would start the peer's 10 s drain while that data still waits (`UPSTREAM.md`, transport send lanes). Tor and Nym gain the optional private `send_lane` vtable entry, forwarding to their inner TCP owner's lanes as upstream's proxied pool does. No public API/ABI, wire-format, CLI, control-output or configuration change; `show_transports` is unchanged. The `tcp_interop.py` rekey-saturated scenario with its two ctests, the SOCKS5 fixture's `S5_HOLD`, `tests/stream_lanes.h` and the Tor/Nym lane cases are test-only; the BLE lane evaluation is documentation only. libfips-core, libgo, libfipsnative, fipsctl, fipstop and fips-gateway unchanged; no numeric bump, release or tag.
nostrc-buse6: fipsd stays 0.1.0 Unreleased; PATCH-class TUN teardown correction folds into the initial unreleased daemon: stopping a device (`src/tun/lifecycle.c`) now treats an object that is already gone (`EADDRNOTAVAIL`, `ENODEV`) as removed, logged at debug, and still returns any other route/link/address error. Linux flushes a link's IPv6 addresses when the link goes down (`keep_addr_on_down=0`), so the address removal that followed always answered `EADDRNOTAVAIL`, which failed `fipsd_tun_stop`, the privileged TUN smoke and logged a teardown warning on every Linux shutdown. No public API/ABI, wire, CLI or configuration change. The privileged smoke now also asserts that neither the interface nor its address remains, and the fake-platform tests cover each stage (test-only). No numeric bump, release or tag.
nostrc-an18c: libgo stays 0.3.0 Unreleased and fipsd stays 0.1.0 Unreleased; PATCH-class correction folds into the initial unreleased components: POSIX `gof_connect` (`libgo/fiber/io/io.c`) no longer reports a socket that is still connecting as connected when the poller wakes its waiter spuriously (an event harvested for a previous owner of the same fd number is delivered after the fd is reused). After `SO_ERROR == 0` it now requires `getpeername` to succeed and otherwise waits again, as Go's netpoll does, so the first send after a connect no longer fails with `ENOTCONN` on macOS; this reaches every fiber TCP/SOCKS5/Tor control-port dial in fipsd. No public API/ABI, wire, CLI or configuration change; the Windows `io_win32.c` completion path is unchanged. The FipsdTorTest late-socket case also waits for the monitor's first failed attempt (the advert latch event) before creating the socket (test-only). No numeric bump, release or tag.
nostrc-igg4w: fipsd stays 0.1.0 Unreleased and libfips-core stays 0.1.0 Unreleased; additive control-snapshot performance and test follow-ups fold into the initial unreleased components. libfips-core gains `fips_coord_cache_generation`, `fips_cache_stats.next_expiry_ms`, `fips_peer_stats.born` and `fips_stats_history_sync` (C-only host diagnostics, no upstream counterpart, no behaviour change to any existing call); fipsd's `publish_snapshot` shares the coordinate-cache section while the generation is unchanged and syncs, rather than copies, a stats-history view the replay log cannot reach (three pooled views). The `FipsdProfilingTest` Release/profiling expectation of the Debug-only `debug_assert_peer_maps_coherent` row, the `fipsd_snapshot_bench` benchmark (opt-in `FIPSD_SNAPSHOT_BENCH_TEST`) and `FipsdStatsViewTest` in the Windows subset are test-only. No wire-format, CLI, control-output or configuration change; libfipsnative, fipsctl, fipstop, fips-gateway and libgo unchanged; no numeric bump, release or tag.
nostrc-61t79: fipsd stays 0.1.0 Unreleased; PATCH-class performance correction folds into the initial unreleased daemon: each dataplane snapshot publish walks only the coordinate cache's resident entries (`fips_coord_cache_scan` over its heap index) instead of sweeping all ~51k slots (~140 MB) twice, which held a fiber worker for 70-360 ms per publish (seconds under TSan and parallel load) and starved the node's other fibers (UDP bind/receive, traversal, shutdown). Expired residents are now left out of the published copy, which forwarding already ignored. No wire-format, CLI, control-output, configuration or public ABI change; the traversal test's STUN transaction accounting and the snapshot check in `test_coord_warm.c` are test-only. libfips-core, libgo, libfipsnative, fipsctl and fipstop unchanged; no numeric bump, release or tag.
nostrc-085xw: fipsd stays 0.1.0 Unreleased; PATCH-class TCP correction folds into the initial unreleased daemon: each TCP connection gains upstream's second, control send lane (8 frames beside the 64-frame data queue, drained first by the writer fiber, refusing rather than waiting when full) so a saturated data queue no longer refuses or delays link maintenance; the node puts IK/restart/rekey msg1/msg2, MMP reports, tree announcements, heartbeats and path messages on it (upstream lanes only path messages; recorded in `UPSTREAM.md`). Private seams only: the optional `send_lane` vtable entry with `fipsd_transport_send_lane` (every other transport, UDP, Ethernet, BLE, Tor, Nym and loopback, unchanged through its plain `send`) and three appended host diagnostics (`control_dropped`, `data_dropped`, `control_sent`); `show_transports` keeps upstream's field set. No wire-format, CLI, control-output or configuration change. `FipsdTcpTest`'s lane case and `FipsdTcpRekeySaturatedTest` are test-only. libfips-core, libgo, libfipsnative, fipsctl, fipstop and fips-gateway unchanged; no numeric bump, release or tag.
nostrc-6ljk8: fipsd stays 0.1.0 Unreleased; MINOR-class additive native-API functionality folds into the initial unreleased daemon: `connect`/`listen` accept an optional C-only `"framing"` param (`"stream"`, or `"datagram"`/null/absent for the default; any other value is `EINVAL`, serde's `unknown variant` wording), answered on macOS and FreeBSD with an `AF_UNIX SOCK_STREAM` flow carrying a 4-byte big-endian length before each datagram (a length above 65535 ends the flow), whose feeder parks on writability instead of dropping at a full client buffer, so `native.drop_client_buffer_full` stays zero for such flows; flows accepted through a framing listener are framed, the listener socket and arrival message are unchanged; a stream flow needs no 250 ms close retry and debug `inject` on it joins the flow's queue. On Linux the field is accepted and answered with the usual `SOCK_SEQPACKET` pair; Linux behaviour, every reply byte, upstream-client datagram flows (still dropped and counted on macOS/FreeBSD) and control output are unchanged. libfipsnative stays 0.1.0 Unreleased with no bump: exported symbols, the public header's types and SOVERSION are unchanged (ABI unchanged); on macOS and FreeBSD it now sends `"framing":"stream"`, reads the flow kind off the descriptor (`SO_TYPE`; upstream's daemon ignores the field and its datagram pair is used as before) and speaks the framing behind `fips_native_send`/`fips_native_recv`, serialized per direction; the header documents that a framed descriptor is moved only through those calls. Tests and docs (`fipsd/README.md`, `libfips-core/UPSTREAM.md` I-6) only otherwise. libgo, libfips-core, fipsctl, fipstop and fips-gateway unchanged; no numeric bump, release or tag.
nostrc-o14sw: fipsd stays 0.1.0 Unreleased; PATCH-class BLE hardening folds into the initial unreleased daemon: a newcomer that wins the tie-break against a verified link at its own device address no longer replaces it at once but waits as a bounded challenger (2 per address, counted in `max_connections`, under its own unannounced address) and replaces the link only once the node authenticates it as the same node through the existing `peer_link` op; a different identity, a failure, the node tick's existing `close_unproven` deadline or the verified link ending drops it. A private, deliberate divergence from upstream recorded in `libfips-core/UPSTREAM.md` and the fipsd README BLE section; no new timer, public header, ABI, wire-format, CLI, control-output or configuration change, and the `show_transports` BLE stats stay upstream's 19 fields. libfips-core, libfipsnative, fipsctl, fipstop, fips-gateway and libgo unchanged; test additions are test-only; no numeric bump, release or tag.
nostrc-nlekg, nostrc-tukt2, nostrc-tbcl6: fipsd stays 0.1.0 Unreleased; PATCH-class Nostr rendezvous corrections fold into the initial unreleased daemon: an advert `OK false` is classified by its NIP-01 prefix (`rate-limited:`/`error:`/`auth-required:` or no OK retried at that relay on its existing backoff ladder; `invalid:`/`blocked:`/`pow:`/`duplicate:` and other verdicts logged once, not retried until the endpoint set changes), a TCP/Tor listener unbind rebuilds and republishes the advert as bind does (the TCP bound pulse moves into the transport watcher, after state publication), a failed NIP-11 fetch is re-probed on the relay's backoff ladder and the relay joins without a restart (a fetched incompatible document still refuses it), and an advert from a peer with an active link is cached but not dialled (no STUN/offer/punch), as upstream. Private seams only (`fipsd_watcher_binding_updates`, the `dial_candidate` result now meaning delivered); no wire-format, CLI, control-output or configuration change. Tests, the libsoup fixture and the `tor_interop.py`/`advert_interop.py` deadline-bounded waits are test-only. libnostr, libgo, libfips-core and libfipsnative unchanged; no numeric bump, release or tag.
nostrc-jchpe: fipsd stays 0.1.0 Unreleased; additive control output folds into the initial unreleased daemon: `probe_start` now carries `budget_ms`, the probe's total daemon-side budget as upstream's does, and fipsctl sizes its client ceiling from it instead of assuming 30 s (a longer lookup ladder or tick no longer cuts a probe's output short). libfips-core stays 0.1.0 Unreleased with no shipped change: the sub-millisecond RTT classification keeps upstream's behaviour (a -1 ms truncation is still `bad_timestamp_echo`), now recorded as `UPSTREAM.md` finding I-5 and pinned by tests. The e2e harness change is test-only. No wire-format, CLI or configuration change; fipsctl, fipstop, libgo and fips-gateway unchanged; no numeric bump, release or tag.
nostrc-0vfbn: libnostr stays 2.4.0 Unreleased: PATCH-class SimplePool configuration synchronization (duplicate policy/filter publication, middleware snapshots, auto-unsubscribe and brown-list enablement) folds into the existing unreleased version. No API, ABI, relay protocol, default behavior, published release or tag change; concurrent pool regression tests are test-only. Other components unchanged.
nostrc-8rtmi: fipsd stays 0.1.0 Unreleased; PATCH-class handshake correction folds into the initial unreleased daemon: a link removed by its loss (LinkDead: liveness timers, transport disconnect, path loss) or by Disconnect (operator, the peer's authenticated Disconnect, peer-machine teardown) now also ends the pending handshake leg to that peer identity, the other half of a crossing, so a redial starts at once instead of being swallowed until the leg's handshake timeout (on BLE, where both directions share one device address, that leg rode the channel the link lost). Replacements (restart, crossing swap) and Admin removals keep it, and the IK tie-break is still settled only by the leg's own msg2, as upstream. The simulated BLE radio gains a test-only write filter (`fipsd_ble_radio_set_filter`). No wire-format, CLI, control-output, configuration or public ABI change; tests are test-only. libfips-core, libfipsnative, fipsctl, fipstop, fips-gateway and libgo unchanged; no numeric bump, release or tag.
nostrc-xpt5n: libgo, libfips-core, fipsd, fipsctl, fipstop and fips-gateway retain their declared unreleased versions; PATCH-class GCC 13/glibc strict-build corrections fold into those releases. Matching fixed-array definitions, explicit C11 array qualification, unambiguous control flow, bounded path/diagnostic buffers and checked entropy initialisation preserve public API/ABI, wire, CLI and configuration contracts. The LongAdder allocator now honours the existing public type alignment (with the matching Windows aligned free), fixing GCC UBSan-detected misaligned access without changing its layout; test-only fixes carry no bump. No numeric version bump, release or tag.

nostrc-iq1n9.6.3 (with nostrc-znhk6, nostrc-do87t): fipsd, fipsctl and fipstop stay 0.1.0 Unreleased; MINOR-class additive Windows functionality folds into the initial unreleased components. fipsd: the control socket on Windows is upstream's TCP listener on 127.0.0.1 (`node.control.socket_path` is the port, default `21210`, an unparsable one falls back to 21210 with a warning; exclusive bind, loopback peers only, no ACL, as upstream), replacing `control/service_unsupported.c` (removed); the Windows service (`--service`, `--install-service`, `--uninstall-service`, Windows-only flags as upstream's; service `fipsd`, upstream names it `fips`; SCM start/stop pending checkpoints and wait hints, STOP and SHUTDOWN controls, file log `C:\ProgramData\fips\fips.log`, config `-c`/`FIPS_CONFIG`/`C:\ProgramData\fips\fips.yaml`); the Windows ZIP and service scripts (`packaging/windows/`, not part of the CMake install payload); and `FIPSD_ENABLE_BLE` defaulting OFF on Windows (ON there is now a configure error; upstream has no Windows BLE backend). fipsctl and fipstop now build on Windows and reach the daemon over TCP 127.0.0.1 (default 21210, the adapter port +2 and fipstop's gateway 21211 as upstream; keys and hosts under `C:\ProgramData\fips`). POSIX behaviour, wire formats, control output and documented configuration are unchanged; the POSIX CLI still rejects the service flags. Private seams only: `fipsd_control_resolve_port`, `fipsctl_parse_port`, the `fipsd_daemon_hooks`/`fipsd_service_status` sequencing in `src/service.{h,c}`. `scripts/check-gui-test-gdk-frame.py`, `check-linux-ci-packages.py` and `tests/fipstop_golden.py` read and write UTF-8 explicitly (tooling only). New tests (`FipsdServiceStatusTest` on every host; `FipsdControlTcpTest`, `FipsdControlTcpCapacityTest` and the opt-in `FipsdWindowsServiceSmokeTest` on Windows) and the `windows` job of `fips-ci.yml` are test/CI-only. libgo, libfips-core, libfipsnative and fips-gateway unchanged; no numeric bump, release or tag.
nostrc-gfi8h.6.2: fipsd stays 0.1.0 Unreleased; the BlueZ BLE backend (`src/transport/ble/bluez.{c,h}` and the pure `bluez_wire.c`) folds into the initial unreleased daemon. It runs a GDBus control plane on its own GLib thread over a private system-bus connection (adapter, LEAdvertisement1, discovery, GATT `read_psm`) and kernel L2CAP CoC sockets on fibers, with every channel an fd stream. It is built by the new `FIPSD_ENABLE_BLE_BLUEZ` CMake option, default ON on Linux when gio-2.0 >= 2.56 is found (a new Linux build dependency, already installed by fips-ci and the Linux CI image; no BlueZ headers). It makes the existing `transports.ble.*` keys work on Linux; macOS and Windows builds are unchanged. Additive private contract value: a backend's `connect` may return `-EISCONN` (backend.h), which the core treats like `-ECANCELED`. Wire behaviour is upstream's (FIPS UUID advert with 0x9C90 PSM service data, the GATT PSM characteristic, L2CAP CoC SEQPACKET) and interoperates with the pinned Rust daemon; there is no wire-format, CLI or control-output change. `FipsdBleBluezTest` and the opt-in `FipsdBleBluezSmokeTest` are test-only. libfips-core, libfipsnative, fipsctl, fipstop and libgo unchanged; no version bump, release or tag.
nostrc-iq1n9.6.2: fipsd stays 0.1.0 Unreleased; MINOR-class additive Windows functionality folds into the initial unreleased daemon: the TUN device on Wintun 0.14 (`src/tun/tun_windows.c`, wintun.dll loaded at run time from the executable's directory or System32, adapter named `tun.name` with tunnel type `FIPS`, a receive thread handing packets to the shim through a bounded GoChannel and a loopback doorbell socket), its IP Helper rows (`src/tun/winnet_win32.c`: the node's /128, NlMtu, the fd00::/8 on-link route, DAD and router discovery off) and the IPv6 shim, now built on Windows; `tun_unsupported.c` and `shim_unsupported.c` are removed. Private seams only: `fipsd_tun_ops.wintun`, the optional `fipsd_tun_platform.frame_read/frame_write`, `FIPSD_TUN_WINDOWS` and the pure `src/tun/winnet.{h,c}`. On Windows `tun.name` now names the adapter (documented; upstream names it `FIPS`); no POSIX behaviour, wire format, CLI, control output or configuration schema change. The UDP `SIO_UDP_CONNRESET`/`SIO_UDP_NETRESET` behaviour is unchanged (now tested). New Windows tests (`FipsdTunWinnetTest` on every host, `FipsdTunWindowsTest`, `FipsdUdpConnResetTest`, the IPv6 suites, the opt-in privileged smokes and `FipsdWindowsTwoNodeSmokeTest`) are test-only. libgo, libfips-core, libfipsnative, fipsctl, fipstop and fips-gateway unchanged; no numeric bump, release or tag.

nostrc-juwxt: libgo stays 0.3.0 Unreleased; PATCH-class corrections release the unused string key on hash-map replacement and select the vendored nsync Clang compiler/TLS header for AppleClang. Channel slot/ticket protocol and memory orderings are unchanged: test-only fixed-work completion, exact per-ID accounting, close-with-buffered-tail and SIZE_MAX ticket-wrap coverage replace wall-clock cancellation/throughput assertions; tests release their contexts and returned errors. No public API/ABI change, numeric bump, release or tag.
nostrc-gfi8h.6.3: fipsd stays 0.1.0 Unreleased; the macOS BLE backend folds into the initial unreleased daemon: the agent socket protocol (`src/transport/ble/agent_proto.*`, upstream io_macos/agent_proto.rs version 2, byte-compatible) and fipsd's backend over it (`agent_client.*`, listening on `/var/run/fips/ble-agent.sock` with the control socket's group `fips`/0770 policy, `FIPSD_BLE_AGENT_SOCKET` overriding the path), selected as the platform backend in `ble.c` behind the new default-ON-on-Apple `FIPSD_ENABLE_BLE_COREBLUETOOTH` CMake option, and the macOS package's LaunchAgent (`packaging/macos/com.fips.ble-agent.plist`) and install/uninstall script additions. New component **fips-ble-agent 0.1.0 Unreleased** (`declare_component_version(fips-ble-agent 0 1 0)` in `fipsd/CMakeLists.txt`, mirrored into its embedded Info.plist): the per-user CoreBluetooth agent (`fipsd/src/ble-agent/`; CLI `--socket`, `--daemon-uid`, `--log-file`, `--verbose`, `--probe`, `--version`), first declared here, no published release or tag. The backend.h contract is unchanged (its CoreBluetooth mapping column now documents the agent); no FIPS wire-format, control-output or configuration-key change. `FipsdBleAgent*` tests are test-only. libfips-core, libgo, libfipsnative, fipsctl and fipstop unchanged; no numeric bump, release or tag.
nostrc-543qk: test-only, no version bump: fipsd, fipstop, fipsctl and libgo stay at their unreleased versions (fipsd/fipstop/fipsctl 0.1.0, libgo 0.3.0) with no shipped artifact changed. The BLE suite closes the dialler streams it owns and settles its link and discovery scenarios deterministically (`test_ble.c`); the fipstop PTY e2e reads the terminal until fipstop exits (`fipstop_e2e.py`); the shared interop harness stops each child's process group with SIGKILL after its grace and a bounded reap, and exits with `fipsd_test_tmpdir_run` through a lifeline pipe, so a CTest timeout leaves no process holding its pipes (`udp_interop.py`, `test_tmpdir_run.c`). No wire, CLI, control-output or configuration change; no release or tag.
nostrc-ajhft: fipsd and fips-gateway stay 0.1.0 Unreleased; PATCH-class migration-safe errno capture after fiber parks folds into the initial release. Shared private accessor and static regression checker only; no public API/ABI, wire, CLI, configuration, numeric bump, release or tag. libgo, libfips-core and libfipsnative unchanged.
nostrc-gfi8h.5: fipsd stays 0.1.0 Unreleased; additive Ethernet raw-socket/BPF owners, event-driven rebind, bounded neighbour discovery, detected medium, upstream control counters and privileged tests fold into the initial daemon. Existing configuration and pinned Ethernet wire formats are implemented; libfips-core/libgo unchanged, no numeric bump or published release/tag change.

nostrc-gfi8h.6.1: fipsd stays 0.1.0 Unreleased; the BLE L2CAP transport core (`src/transport/ble/`: the backend contract `backend.h`, the transport, pool/arbitration/retry book/address memory, PSM-over-advert and GATT, the stream reader, stats) and its simulated radio, built by the new default-ON `FIPSD_ENABLE_BLE` CMake option, fold into the initial unreleased daemon, with the BLE `show_transports` stats schema (upstream `BleStatsSnapshot`, its counters appended to the shared stats block) and the existing upstream `transports.ble.*` keys read for the first time (a configured instance is ignored with a warning until a platform backend lands, gfi8h.6.2/6.3; refused at start-up with `-DFIPSD_ENABLE_BLE=OFF`). Additive private node seams: the optional `peer_link`/`close_unproven` transport ops, DISCOVERED key hints dialled on auto-connect transports; PATCH-class correction: a crossing swap or restart no longer closes the transport connection its replacing link shares. No wire-format, CLI or public ABI change; tests are test-only. libfips-core, libfipsnative, fipsctl, fipstop and libgo unchanged; no version bump, release or tag.
nostrc-iq1n9.6.1: libgo stays 0.3.0 Unreleased; MINOR-class additive Windows support folds into it: `go_fiber` builds and runs on Windows (Fibers API context backend `context_win32.c`, a real I/O completion port in `netpoll_iocp.c`, overlapped WSARecv/WSASend/WSARecvFrom/WSASendTo/WSARecvMsg/WSASendMsg/ConnectEx/AcceptEx in `io_win32.c` with CancelIoEx deadlines and owner/stop cancellation), the public `gof_socket_t`/`GOF_INVALID_SOCKET` (`int`/-1 on POSIX, `SOCKET`/`INVALID_SOCKET` on Windows) in the gof_* socket I/O signatures and trace hooks, the additive `gof_socket_errno()`, and the Windows-only `libgo/net_compat.h` (POSIX-shaped `struct msghdr`/`struct iovec` and `CMSG_*` over WSACMSGHDR). POSIX API/ABI unchanged (`gof_socket_t` is `int` there and `gof_accept` still returns the descriptor); `context.h` gains no-op `gof_ctx_destroy`/`thread_enter`/`thread_leave` hooks; the kqueue file's fallback stubs no longer build on Linux/Windows. New `GoFiberIoLoopbackTest{,W4}` and LLP64-safe test casts are test-only. fipsd stays 0.1.0 Unreleased: the daemon builds on Windows (UDP transport with exclusive bind, no connected per-peer sockets and SIO_UDP_CONNRESET off as upstream; node, handlers, dataplane, configuration, ACLs, netmon/presence/medium over IP Helper; console control events as SIGINT/SIGTERM; config and ACL defaults under `C:\ProgramData\fips` as upstream), and `*_unsupported.c` stand-ins for TUN/IPv6 shim, DNS, the control socket, the native API, TCP/Tor, Nostr rendezvous and mDNS that fail start-up when configured (control and DNS, default on, warn) on Windows only. POSIX behaviour, wire formats, CLI, control output and documented configuration unchanged; `fipsd_tun_transport_mtu` moves to `src/tun/mtu.c` (internal). libfips-core unchanged (test-only: the CT probe links winpthreads on Windows); libfipsnative, fipsctl, fipstop and fips-gateway unchanged and not built on Windows. No numeric bump, release or tag.
nostrc-4dvmb: libnostr stays 2.4.0 Unreleased; PATCH-class corrections fold into it: a NIP-42 AUTH event no longer leaks the empty tag list `nostr_event_new` allocated, the dead `NOSTR_DEBUG_EOSE` cache global is removed (Clang 23 `-Wunused-but-set-global`), and the build finds `secp256k1.h` itself instead of through another dependency's include prefix. fipsd stays 0.1.0 Unreleased: `show_native_flows` reads the native counters live beside its live flows and listeners (control-output consistency correction), the native flow/listener views no longer pass a NULL base to qsort, and the TUN frame errno accessors follow libgo's uninstrumented-TLS convention; MINOR-class additive control output folds in too: `native.drop_client_buffer_full` (show_metrics, show_native_flows) counts datagrams dropped at a full client buffer where flows are SOCK_DGRAM (macOS, FreeBSD), which upstream and earlier fipsd dropped uncounted. fips-gateway stays 0.1.0 Unreleased: the startup probe and upstream DNS waits end only after their full deadline. libgo stays 0.3.0 Unreleased: PATCH-class correction makes `gof_in_fiber`/`gof_current` (and the poller index) report "not on a fiber" before `gof_sched_init` has created the scheduler's TLS keys, instead of reading another library's key 0, and the blocking executor publishes completion and wakes its submitting fiber under the work item's mutex, which the fiber retakes before returning, so a fiber can no longer finish (and be freed) while an executor thread is still waking it. Build/CI only: sanitizer builds link only the compiler's own runtime (no explicit tsan/asan/ubsan libraries), TSan builds instrument the vendored nsync (its POSIX semaphore on Linux), and the hosted FIPS workflow builds the targets its jobs run; its bench lane gates goodput and micro medians against the same-runner reference and reports loopback latency and CPU per datagram (test-only `perf_compare.py --hosted`). No public API/ABI, wire, CLI or configuration change beyond that counter; libfips-core, libfipsnative, fipsctl and fipstop unchanged; no numeric bump, release or tag.
nostrc-f586b: fipsd and fips-gateway remain 0.1.0 Unreleased; PATCH-class packaging/build correction ships the existing gateway in Debian/RPM subpackages and the upstream-style single Arch package, and enables Linux hosted CI builds/tests via libnftables. No new CLI, configuration, wire contract, numeric bump, published release or tag; libfipsnative and other components unchanged.
nostrc-xqwgo: libnostr stays 2.4.0 Unreleased; PATCH-class thread-safety correction synchronizes all six relay/connection histogram caches, histogram-handle retry reads and counter configuration initialization. Private helper, concurrent metrics tests and synchronized teardown-test lease observations; no public API/ABI, wire, numeric version or release/tag change. nostr-gobject has no matching cache pattern and is unchanged.
nostrc-iq1n9.4: fipsd stays 0.1.0 Unreleased; the default-OFF FIPSD_ENABLE_PROFILING tick/pipeline recorder, bounded private capture writer, off-dispatcher profile_tick_on/off/status control handlers and C-only publish_snapshot diagnostic stage fold into the initial daemon. fipsctl stays 0.1.0 Unreleased: its existing FIPSCTL_PROFILING-gated commands now reach real captures, with upstream-compatible JSON data and TSV reports. No wire-packet or normal-build behavior change; libfips-core, libfipsnative and libgo unchanged; no numeric bump, release or tag.
nostrc-9nxwk.5: fipsd stays 0.1.0 Unreleased; mDNS / DNS-SD LAN rendezvous (`src/mdns/{records,advert,browser,responder,lan,socket,mdns}`: a self-contained RFC 6762/6763 responder and browser on fiber multicast sockets with no new runtime dependency, upstream's advert checks, LAN candidate bounds and link-local rules, and the `mdns` runtime subsystem dialling through the existing handler path), the `node.rendezvous.lan.*` keys it reads (already in the schema, default off as upstream) and the additive private `fipsd_udp_watch_bound` bind observer fold into the initial unreleased daemon. Wire behaviour is upstream's `_fips._udp.local.` advert (interoperates with the Rust daemon's mdns-sd); no FIPS wire-format, control-output or CLI change. `FipsdMdns*` tests are test-only. libfips-core, libfipsnative, fipsctl and libgo unchanged; no version bump, release or tag.
nostrc-tpgwq: fipsd stays 0.1.0 Unreleased; MINOR-class additive multipath behaviour folds into the initial unreleased daemon: the mDNS subsystem hands an already-linked peer's advert to a new dispatcher path candidate intake (upstream `Feed::Mdns`: a Discovery candidate on the advert's UDP lane, listed per peer and feed, 16 pairs) so the multipath Bundle gains the LAN path, and it watches the node's network monitor instead of running its own (one netmon, one 1 s backstop read per daemon; same announce/withdraw reactions). Private seams only: `fipsd_node_handlers_path_intake`, `fipsd_netmon_watch_*`, `fipsd_netmon_instances`, `fipsd_node_netmon`, `fipsd_lan_mdns_lane`; `fipsd_mdns_service_set_netmon` is removed (inject through the node's `netmon_source`). No wire-format, CLI, control-output or configuration change. `FipsdMdnsMultipathTest` and the extended `FipsdMdns*` tests are test-only. libfips-core, libfipsnative, fipsctl, fipstop and libgo unchanged; no numeric bump, release or tag.
nostrc-r4aeo: fipsd stays 0.1.0 Unreleased; the node's own kind-37195 advert now carries TCP and Tor onion endpoints like upstream (registry-built endpoint set honouring each transport's existing `advertise_on_nostr`, UDP `public`/`external_addr`, TCP `external_addr` and Tor `advertised_port`; upstream public-usability filtering; `signalRelays`/`stunServers` only beside `udp:nat`), the onion published once the control monitor sees `HS_DESC UPLOADED` (or a current descriptor) and the replaceable advert republished only when its content changes. This implements existing upstream keys and wire encoding in the initial unreleased daemon; no new configuration key, CLI or control-output change. Tests and `advert_interop.py` are test-only. libfips-core, libfipsnative and libgo unchanged; no version bump, release or tag.

nostrc-hqv5t: fipsd stays 0.1.0 Unreleased; PATCH-class socket group lookup correction (bounded NSS retry/buffer growth, effective-gid fallback with WARN) folds into the initial unreleased daemon. Private injectable resolver seam and tests only; no wire, configuration or public ABI change. libfips-core, libfipsnative and libgo unchanged; no published release or tag.

nostrc-gmctr: fipsd stays 0.1.0 Unreleased; PATCH-class native flow lookup correction excludes released flows before feeder reclamation, folding into the initial unreleased daemon. Private test barrier only; libfipsnative, wire/configuration formats and published releases/tags unchanged; no numeric bump.
nostrc-gfi8h.4: fipsd stays 0.1.0 Unreleased; the SOCKS5 client (`src/transport/socks5`), the Tor transport (`src/transport/tor`: socks5/control_port/directory modes, the onion listener, the event-driven control-port monitor) and the Nym transport (`src/transport/nym`, built only with the new default-OFF `FIPSD_ENABLE_NYM` CMake option) fold into the initial unreleased daemon, with the host-only dialer hook in `tcp/conn.c`, the `tor`/`nym` stats schemas and the `show_transports` Tor fields. The `transports.tor.*`/`transports.nym.*` keys are upstream's (adds the missing `transports.tor.socks5_addr`; `transports.tor.control_addr` becomes optional as upstream's `Option`, defaulted in control_port mode). No wire-format change; tests and `tor_interop.py` are test-only. libfips-core and libgo unchanged; no version bump, release or tag.
nostrc-iq1n9.3: new component **fips-gateway 0.1.0 Unreleased** (`declare_component_version(fips-gateway 0 1 0)` in `fipsd/CMakeLists.txt`): the Linux-only `fips-gateway` executable (`fipsd/src/gateway/*`, the portable `fipsd_gateway_core` plus `main.c` and the libnftables backend `nat_nft.c`), the port of upstream `src/gateway/*` and `src/bin/fips-gateway.rs` with its `gateway.*` keys (already in the schema), `/run/fips/gateway.sock` control commands (`show_gateway`, `show_mappings`), the `inet fips_gateway` nftables table and the `fips-gateway.service` template; first declared here, no published release or tag. fipsd stays 0.1.0 Unreleased: the gateway's tests join `fipsd_tests` and the shared package arguments switch the gateway off (`-DFIPSD_BUILD_GATEWAY=OFF`) until the packages carry it, so the daemon packages are unchanged. No wire-format, daemon control-output or daemon configuration change; libfips-core and libgo unchanged.
nostrc-9nxwk.3: fipsd stays 0.1.0 Unreleased; the `.fips` DNS responder (`src/dns/{msg,hosts,resolver,service}`: the message screen and reply builder, the hosts file map with mtime reload, the resolver with its mesh-interface filter and reply paths, and the `dns` runtime subsystem that primes the identity cache), the `dns.*` keys it reads (already in the schema), the `packaging/common/fips-dns-setup`/`fips-dns-teardown` scripts (upstream's, verbatim) and the `FipsdDns*` tests fold into the initial unreleased daemon. No wire-format, control-output or documented-configuration change beyond implementing upstream's existing keys; libfips-core and libgo unchanged; no version bump, release or tag.
nostrc-iq1n9.5: fipsd stays 0.1.0 Unreleased; the packaging payload (install rules for the example config, conffiles, generated systemd units, tmpfiles/sysusers fragments, optional fipsctl/DNS helpers) and the `FIPSD_GIT_REV` cache variable fold into the initial unreleased daemon as PATCH-class build/packaging additions; no wire, CLI, control-protocol or documented-configuration change. libfipsnative stays 0.1.0 Unreleased (packaged as libfipsnative0/-dev, SONAME unchanged). libfips-core and libgo unchanged; no published release or tag.
nostrc-iq1n9.1: fipsd stays 0.1.0 Unreleased; the C `fipsctl` control client (`fipsd/src/fipsctl/*`, `fipsctl_lib` + the installed `fipsctl` executable, plain POSIX + jansson + libfips-core, no libgo) is a new component **fipsctl 0.1.0 Unreleased** (`declare_component_version(fipsctl 0 1 0)` in `fipsd/CMakeLists.txt`), first declared here with full command parity to upstream `docs/reference/cli-fipsctl.md`; its unit, end-to-end and C<->Rust interop tests are test-only. One PATCH-class control-command correction folds into fipsd 0.1.0 Unreleased: `path_unpin` no longer demands a `transport` parameter (it carries only `npub`, per control-socket.md), `path_pin` reads the documented `address` key and resolves the numeric transport id `path show` prints when sent as a string. No wire-format or configuration change; libfips-core and libgo unchanged; no published release or tag.
nostrc-9nxwk.2: fipsd stays 0.1.0 Unreleased; the IPv6 shim (header compression, ICMPv6 with token-bucket limits, ingress fragmentation, TCP MSS clamp, extension-header walk, bounded host queue, listening/nft classifier) and its private `src/ipv6/` seams, the additive TUN accessors and `host_drops` status value, and the change-only `FIPSD_NOTICE_PATH_MTU` notice fold into the initial unreleased daemon. No wire-format, configuration or control-protocol change; libfips-core and libgo unchanged; no published release or tag.
nostrc-f66sr.3: fipsd stays 0.1.0 Unreleased; the netns/veth chaos harness (`Testing/fips-chaos`, the nightly `chaos-netns` CI job) is test-only. Two PATCH-class corrections fold into the initial unreleased daemon: the diagnostic probe hands its lookup-initiation outcome (bloom miss/suppressed/deduplicated/fanout) to the probe core, so a non-direct target no longer times out as `no_response`; and fipsd compiles as strict C11 on glibc (`_POSIX_C_SOURCE=200809L` on the fipsd targets, `_DEFAULT_SOURCE` in `sockbuf.c`, which the Linux CI jobs need to build at all). Private handler helper `hs_lookup_initiate_outcome`; no wire, control-output, CLI or documented-configuration change, no version bump or tag. libfips-core unchanged.
nostrc-9nxwk.4: fipsd stays 0.1.0 Unreleased; the native datagram API subsystem (`src/native/*`, the SOCK_SEQPACKET line-protocol server, flow registry and SCM_RIGHTS hand-off), the `node.native_api.*` keys it reads (already in the schema), the `show_native_flows` projection and the additive private handler seams (`fipsd_node_handlers_set_native_sink`, `fipsd_node_handlers_metrics`, the DATAGRAM notice's `pubkey`) fold into the initial unreleased daemon. New component **libfipsnative 0.1.0 Unreleased** (`fipsd/include/fips-native-client.h`, `libfipsnative.pc`, SONAME `libfipsnative.so.0`): a plain-POSIX C client for the API, first declared here; no release or tag. libfips-core and libgo unchanged.
nostrc-f66sr.1: fipsd stays 0.1.0 Unreleased; the C<->Rust UDP interoperability gate (`udp_interop.py`, `FipsdInteropUdpTest`/`FipsdInteropUdpV6Test`, the `interop-udp` CI job) is test-only, and two PATCH-class control-output corrections fold into the initial unreleased daemon: a probe report states the host's teardown refusal (`session_left_intact`, `left_intact_reason`) instead of a teardown that did not happen, and `show_sessions.state` uses upstream's vocabulary (`established` while draining, `initiating`/`awaiting_msg3` before). No wire, public API, version bump or tag change; libfips-core unchanged.
nostrc-8hvs6.3: fipsd stays 0.1.0 Unreleased; STUN, UDP punching, private traversal machine/worker and source-aware classifier seams fold into the initial daemon. Existing configuration keys and upstream wire formats are implemented without a numeric bump. libnostr stays 2.4.0 Unreleased: PATCH-class thread-safe relay debug initialization, exposed by concurrent traversal tests, folds into the existing unreleased version. libfips-core/libgo versions unchanged; no published release or tag change.

nostrc-8hvs6.2: fipsd stays 0.1.0 Unreleased; relay-backed rendezvous, private driver/failure/gate/router surfaces and tests fold into the initial daemon. libnostr stays 2.4.0 Unreleased: MINOR-class opt-in CLOSED backoff API preserves public struct layouts and default behavior; PATCH-class AUTH OK/ownership and closing-state fixes fold into the same unreleased version. libgo stays 0.3.0 Unreleased: interruptible Ticker stop is a PATCH-class correction without layout/API change. No release/tag changes.

# Component Version Manifest

nostrc-f66sr.13.1: libfipsnative stays **0.1.0 Unreleased** (PATCH-class
client compatibility). A strict Rust native listener's explicit rejection
of the BSD-only framing parameter allows one retry without it; fipsd's
lossless framed flow is unchanged. No exported API/ABI, daemon, mesh wire,
numeric version, release or tag change.

nostrc-f66sr.13.3: fipsd stays **0.1.1 Unreleased** (PATCH-class
session lifetime, lookup retry defaults, MTU diagnostics and Nostr offer
admission corrections); fipsctl stays **0.1.0 Unreleased** (diagnostic result
rendering); libfips-core folds an additive probe cleanup reason (at the end of
the existing enum, no layout or encoding change) into the unreleased **0.2.0**
from nostrc-qtpj9.14. No published
version or tag changes.

nostrc-f66sr.13: libfips-core stays **0.1.0 Unreleased**; the eligible IK
responder-pending replacement, RTT quantization and cached bond address fold
into the unreleased core (additive abandonment value and machine layout
change). No mesh wire change. fipsd stays **0.1.1 Unreleased**: its harness,
Rust build and perf reference refresh are test-only; libgo and libfipsnative
are unchanged. No release or tag. See libfips-core/UPSTREAM.md.

nostrc-f66sr.11 / nostrc-u19cz.5/.6: libfips-core stays **0.1.0 Unreleased**;
fipsd stays at its already-declared **0.1.1 Unreleased** (latest release 0.1.0).
Rekey cap/config/arrival/redial and path-timeout metadata APIs fold into the
initial unreleased MINOR-class core port (including the path-expire signature
extension; no binary ABI compatibility claim); refused-read cap is security/PATCH-class,
selective scratch wiping is PATCH-class performance, and the host comment is
internal-only. Existing FMP/peer APIs remain until settlement-host adoption.
Exporter pin/fixtures, durable pinned Rust interop discovery and interop CI are test-only. No published version/tag or
libgo/libfipsnative change. See libfips-core/UPSTREAM.md for triage and limits.

nostrc-vxvqx (metadesk md-uzf): fipsd 0.1.0 -> 0.1.1, PATCH-class packaging correction after the published `fipsd-v0.1.0`. The shipped example configuration (`packaging/common/fips.yaml`, installed as `fips.yaml.example` and seeded to `/etc/fips/fips.yaml`; `packaging/windows/fips.yaml`, copied by `install-service.ps1`) showed a commented peer with peer-level `address`/`transport`, which the daemon rejects; it now shows `addresses: [{transport, addr}]` (`src/config/peer.c`). Comment-only change to the shipped file; the parser, schema, CLI, wire format and control output are unchanged. `PKGBUILD`, `fipsd.spec` and `debian/changelog` follow the declared version; no release or tag (Latest release stays 0.1.0). `FipsdConfigExample_{common,windows}` are test-only. libfipsnative, fipsctl, fipstop, fips-gateway, fips-ble-agent, libfips-core and libgo unchanged.
nostrc-wah4a (metadesk md-ebm): nip5f stays Unversioned (no authoritative version); PATCH-class client correction. `sock_client.c` decodes every response with the JSON parser (id echo, `error` null, typed `result`) and returns string results unescaped, so plaintexts containing quotes (every NIP-17 seal), backslashes, controls or `\uXXXX` round-trip; peer/pubkey request parameters are JSON-escaped. Public header, function signatures and wire protocol are unchanged; `sign_event`/`list_public_keys` results are returned as compact re-serialized JSON and must be an object/array. The loopback test case is test-only.

nostrc-tyukg: fipsd stays 0.1.0 Unreleased; PATCH-class counter-parity correction folds into the initial unreleased daemon. A late or duplicate link-rekey msg2 (the rekey machine's `LateReply`/`UnknownAttempt`/`UnknownIndex`) and a late copy of a completed dial's msg2 now count as handshake `unknown_connection`, and an unauthenticated link-rekey or first-dial msg2, an identity mismatch and a failed promotion as handshake `bad_state`, as upstream's `msg2_body`/`msg2_to_link` count them; each logs at debug under upstream's text. No wire-format, CLI, configuration, control-schema or public ABI change (both fields already existed in `show_metrics`; no state changes on any of these paths). The rekey-saturated interop harness holds C to the same explained-increment rule as Rust (`FipsdNodeRekeyMsg2Test` is new, test-only); libfips-core, libgo, libfipsnative, fipsctl, fipstop and fips-gateway unchanged; no numeric bump, release or tag.

nostrc-9nxwk.1: fipsd stays 0.1.0 Unreleased; additive private TUN device/platform/syscall seams, ready-gated host lifecycle and control status fields fold into the initial unreleased daemon. libfips-core and libgo unchanged; no numeric bump, published release or tag. IPv6 shim delivery remains 9nxwk.2.
nostrc-gfi8h.2: fipsd stays **0.1.0 Unreleased**; UDP sockets, authenticated
connected-peer drains, classifier registration and additive transport counters
fold into the initial daemon. libgo stays **0.3.0 Unreleased**: compatible
owner-directed fd cancellation/reset, an I/O-armed trace hook and a live-scheduler
initialization fast path fold into its unreleased runtime. libfips-core and wire formats are unchanged; no published
release/tag change.

nostrc-gfi8h.1: fipsd stays 0.1.0 Unreleased; shared transport instances, FMP framing, binder/presence, medium, socket buffers and loopback migration fold into the initial unreleased daemon. Append-only private transport metadata and control interface medium; no new wire envelope, core/libgo version or published release/tag change.

nostrc-pxwaj: PATCH-class dataplane performance and ownership corrections fold into fipsd 0.1.0 Unreleased; dispatcher batching/back-pressure, coalesced counter snapshots, synchronous control-command barriers and responder return-route promotion after XK proof preserve wire and CLI contracts. Private handler/dispatcher seams and regression coverage only; libfips-core, libfipsnative and libgo unchanged. No numeric bump, published release or tag.

nostrc-f66sr.10: PATCH-class memory-hygiene correction folded into fipsd 0.1.0 Unreleased (pending/held/queued user plaintext, the HCMD_SEND payload and delivery notices are wiped at the end of each owner's tenure; borrowed dataplane packet slabs keep their recycle wipe). Additive private helper `fipsd_node_notice_free` on the internal handlers header; no wire, CLI, output or documented-configuration change, no version bump or tag. libfips-core and libgo unchanged: no bump.
nostrc-f66sr.9: PATCH-class control-command lifecycle correction folded into fipsd 0.1.0 Unreleased (a control command's waiting timeout is an execution deadline: a command the dispatcher has not started by then is dropped unexecuted and counted; replies are owned by a shared refcounted ticket and freed exactly once). Internal dispatcher/provider change behind the unchanged control protocol; no public API, wire, CLI or output change, no version bump or tag. libgo untouched: no bump.
nostrc-f66sr.7: PATCH-class restart-replay correction folded into fipsd 0.1.0 Unreleased (inbound restart candidates are held and the live link is evicted only after key confirmation). No public API, wire or FMP core decision change, no version bump or tag; libfips-core unchanged (documentation-only upstream finding note).
nostrc-f66sr.8: PATCH-class ACL admission-order security correction folded into fipsd 0.1.0 Unreleased. No public API/wire change, version bump or tag; libfips-core unchanged.

nostrc-9keoz.12: fipsd remains 0.1.0 Unreleased; dispatcher-owned attached-link endpoint migration, dataplane reseeding and dependent-session MTU tightening fold into the initial unreleased daemon. libfips-core unchanged. No published release/tag change.
nostrc-9keoz.8: fipsd stays 0.1.0 Unreleased; file-backed admission ACLs, immutable reload snapshots, counter registry, stats-history collection and existing control projections fold into the initial unreleased daemon. libfips-core and libgo versions unchanged. No published release/tag change.

nostrc-9keoz.10: fipsd remains 0.1.0 Unreleased; interface-bound transport presence feeds the multipath Bundle, with additive internal netmon/transport metadata and loopback coverage folded into the initial unreleased daemon. libfips-core unchanged. No published release/tag change.
nostrc-9keoz.11: no bump for fipsd 0.1.0 Unreleased; test-only short temporary paths, socket length checks and cleanup. No shipped artifact, API, ABI or wire-format change.

nostrc-9keoz.6: fipsd remains 0.1.0 Unreleased; additive node protocol handlers, loopback transport, single-fiber dispatcher merge and live control provider fold into the initial unreleased daemon. libfips-core unchanged. No published release/tag change.

nostrc-9keoz.3: fipsd remains 0.1.0 Unreleased; additive Unix control socket, provider projections and command protocol fold into the initial unreleased daemon. libgo remains 0.3.0 Unreleased; PATCH-class correction makes the pthread_once stack-size argument caller-local for concurrent spawns. No published release/tag change.

This file is the repository-wide ledger for independently releasable components
covered by the versioning initiative. **Declared version** is the version in the
build metadata; it is not evidence that a release exists. **Latest release** is
updated only after the matching component-prefixed Git tag has been published.

nostrc-dahcn / nostrc-3lzr1: libgo remains 0.3.0 Unreleased; PATCH-class
fixes for lost I/O readiness, indefinite idle parking, stop cancellation and
background worker keep-alive fold into the unreleased version. No numeric bump,
new public API, or published release/tag change.

nostrc-9965o / nostrc-3ulf2: libgo remains 0.3.0 Unreleased; PATCH-class
TSan fiber lifecycle annotations and link-order-independent internal channel
hook registration fold into the unreleased version. No numeric bump, installed
public API change, or published release/tag change.

Visibility phase B1 (`nostrc-er4fz.10`): libmarmot 0.13.0 → 0.14.0 and
libhanami 0.4.0 → 0.5.0 are MINOR bumps. Hidden-by-default shared objects
remove unannotated implementation symbols from their dynamic ABI; public
header declarations remain exported. This is an ABI break for 0.x consumers
that linked undocumented symbols, and requires rebuilding those consumers.
No release tag is published by this change; all other components have no
B1-owned shipped artifact change and no B1 bump.

nostrc-f12v2.9: no bump for libfips-core 0.1.0 Unreleased; settlement fuzz tagged-union construction and crash replay are test-only. GCC misleading-indentation fixes preserve production behavior and public API/ABI. No published version or release-tag change.

nostrc-f12v2.7 (D2 subset): no bump for libfips-core 0.1.0 Unreleased; additive caller-owned settlement params/links/legs/gates/table/join APIs fold into the initial unreleased port. tools/fips-vectors stays 0.1.0 (test-only settlement oracle family); no published release/tag change. The independent history/judge, parity vocabulary/schedules/trace machinery and scoped mutation guards are test-only (FIPS_TEST_HOOKS), with no default-library artifact change. Alternative candidate policies and wider world/explorer infrastructure remain nostrc-f12v2.8.

nostrc-f12v2.6: no bump for libfips-core 0.1.0 Unreleased; additive path codecs, bounded PathSet, policy/liveness and runtime-gated Bundle action-list APIs fold into the initial unreleased version; no published release/tag change.

nostrc-f12v2.5: no bump for libfips-core; additive diagnostic probe stage/action-list and snapshot APIs fold into initial 0.1.0 Unreleased; no published release/tag change.
nostrc-f12v2.3: no bump for libfips-core 0.1.0 Unreleased; test-only pinned upstream legacy-model capture patch/script, compatibility vectors and C differential replay; no shipped behaviour or public artifact change, no published release/tag change.

nostrc-f12v2.2: no bump for libfips-core 0.1.0 Unreleased; additive real IK/XK profiles, ordered wire executor and bounded session-table APIs fold into the initial unreleased port; no published release/tag change.
nostrc-f12v2.1: no bump for libfips-core 0.1.0 Unreleased; additive shared rekey machine, parameter/profile hooks and ownership APIs fold into the initial unreleased version; production profiles/session binding and legacy compatibility remain separate tasks; no published release/tag change.

nostrc-pwo3h.8: no bump for libfips-core 0.1.0 Unreleased; PATCH-class corrections folded into unreleased 0.1.0 (worker cipher clones carry no issuable counter); Noise negative tests, constant-time probe and audit report are test/documentation-only; no published release/tag change.

nostrc-pwo3h.7: no bump for libfips-core; additive CipherState, ReplayWindow and NoiseSession APIs fold into initial 0.1.0 Unreleased; no published release/tag change.

nostrc-pwo3h.4/.5/.6: no bump for libfips-core; additive IK/XK handshake and read-on-Fork APIs fold into initial 0.1.0 Unreleased; no published release/tag change.

nostrc-pwo3h.2: no bump for libfips-core; additive Noise ECDH API folds into initial 0.1.0 Unreleased; no published release/tag change.
nostrc-82g9n.8: no bump for libfips-core; additive FSP session codecs, stateless action-list and bounded link-quorum APIs fold into initial 0.1.0 Unreleased; no published release/tag change.
nostrc-82g9n.7: no bump for libfips-core; additive FMP wire codecs, bounded lifecycle/action-list and silent-session APIs fold into initial 0.1.0 Unreleased; no published release/tag change.
nostrc-pwo3h.3: no bump for libfips-core; additive Noise SymmetricState API (HKDF chaining key, handshake hash, encrypt/decrypt-and-hash, split, copy/destroy) folds into initial 0.1.0 Unreleased; no published release/tag change.
nostrc-82g9n.6: no bump for libfips-core; additive link message catalog, session datagram header codec and framing/path-MTU admit-math APIs fold into initial 0.1.0 Unreleased; no published release/tag change.
nostrc-82g9n.2: no bump for libfips-core; additive STP declarations, wire codecs, bounded state machine and host action list fold into initial 0.1.0 Unreleased; no published release/tag change.

nostrc-u50yr.2: no bump for libfips-core; additive identity, NIP-19 and authentication APIs fold into initial 0.1.0 Unreleased; no published release/tag change.

nostrc-u50yr.1: no bump for libfips-core; first additive public proto Error and Reader/Writer APIs fold into initial pre-release 0.1.0 Unreleased; no published release/tag change.
nostrc-u50yr.6: no bump for libfips-core; additive transport value types and bounded POD address APIs fold into initial 0.1.0 Unreleased; no published release/tag change.

nostrc-s50dj.3: no bump for libfips-core; differential harness, fixtures validation and documentation are test-only, with no shipped API/ABI or artifact change.

nostrc-s50dj.2: no bump for libfips-core/fipsd; tools/fips-vectors and oracle fixtures are test-only, with no shipped artifact or public contract change.
nostrc-82g9n.9: no bump for libfips-core 0.1.0 Unreleased; proto fuzz corpora, property tests and differential sweep guards are test-only, with no shipped artifact/API/ABI change.
nostrc-9keoz.1: no bump for fipsd 0.1.0 Unreleased; the process skeleton (CLI, logging, fiber runtime, signals, privilege helpers) folds into the initial pre-release 0.1.0; no published release/tag change.

Release columns below record published component tags, not planned releases.
Declared versions may be newer than the latest published tag.

Social-list release integration (`nostrc-9lwl7.11`): Groundhog 0.12.1 → 0.13.0
(MINOR: lists, drafts, reports, emoji and badges; SQLCipher schema v14 is not
readable by older binaries—restore a pre-upgrade backup to roll back),
nostr-gobject 3.0.1 → 3.1.0 (additive list APIs and compatible mute facade;
SONAME remains 3), libnostr 2.3.0 → 2.4.0 (additive public kind constants),
and gnostr 0.2.0 → 0.2.1 (PATCH: facade privacy/logging correction).
NIP-30/51/58 additions retain their Unversioned convention; new NIP-37/56
are also Unversioned. Test/checker/documentation changes have no separate
component bump. No release tag is published by this integration, so Latest
release and Release tag remain unchanged.

Signet security integration (`nostrc-d1g76`, `nostrc-nmefa`, `nostrc-6dx4o`,
`nostrc-mnr6a`, `nostrc-k2d0c`, `nostrc-qe8yy`): MINOR-class incompatible
pre-1.0 bootstrap possession-proof and CTAP-HID authorization/configuration/API
changes, together with PATCH-class challenge, admission, secret-wiping and
backup read-back fixes, fold into unreleased **signet 0.10.0**. No additional
bump is needed before that version is released; incompatible upgrade requirements
are recorded in `signet/RELEASE_NOTES.md`. Signet's latest release remains
0.8.0-rc.1 and its published tag remains `signet-v0.8.0-rc.1`.
The versioned NIP-46 client/provider core (`nostrc-mnr6a`) retains unreleased
**nip46 0.2.0**: PATCH-class message/parameter wiping changes no public API,
ABI or wire format and folds into that unreleased version. No authoritative
version source, declared version or published release/tag changes.

NIP-46 relay-array memory safety (`nostrc-33n89`): PATCH-class fixes fold into
unreleased nip46 0.2.0 and Groundhog 0.13.0 without a second version bump.
Parsed relay arrays now carry a trailing NULL, and pairing validation uses the
explicit count. No wire format, ABI, relay-limit policy or published release/tag
changes; other components are unchanged.

Relay worker shutdown (`nostrc-0cfsg.36.33`): cancellation/drain fixes and additive
shutdown/cancellable APIs fold into unreleased libnostr 2.4.0 and nostr-gobject
3.1.0. Groundhog's private-relay disposal and post-main-loop drain fold into
unreleased 0.13.0 (latest published base is 0.12.1). NIP-11's bounded cancellable
fetch belongs to the unreleased libnostr/NIP wave; it has no independent declared
release. No version or release/tag columns change; gnostr and Grotto callers are
unchanged. No public ABI or wire-format removal.

Pairing readiness (`nostrc-otxhq`, `nostrc-bpx13`): PATCH-class corrections fold
into unreleased libnostr 2.4.0 (preserve service-loop wakeups for queued dials)
and Groundhog 0.13.0 (expose pairing QR/URI only after relay EOSE). No ABI or
wire-format changes; nip46 0.2.0 and nostr-gobject 3.1.0 are unchanged. Test-only
regressions need no separate bump. No release/tag columns change.

Windows NIP-51 linking (`nostrc-mp0p3`): the PATCH-class static annotation
correction folds into unreleased nostr-gobject 3.1.0. NIP-51 remains Unversioned;
other components and all version/release/tag values are unchanged.

Desktop qualification (swarmstr-0wtru / bmcaj / baael): PATCH-class fixes
fold into the unreleased nip46 0.3.0 (terminal response-subscription CLOSED),
nip17 0.1.1 (strict decryption rejects rumors that do not name the unwrapping
key), and libnostr 2.7.0 (Windows target link closure). The optional nip42
target has no separate declared version. No release/tag changed.

| Component | Path | Declared version | Latest release | Release tag | Authoritative version source(s) |
| --- | --- | --- | --- | --- | --- |
| nostr-facade | `libnostr-facade/` | 1.1.0 | Unreleased | — | `libnostr-facade/CMakeLists.txt`; `include/nostr/facade.h` (additive ABI generation 2: remote plaintext verification and invite persistence; SOVERSION unchanged) |
| libnostr | `libnostr/` | 2.7.0 | Unreleased | — | `libnostr/CMakeLists.txt`; nostrc-09y76, nostrc-x7fpk, nostrc-4kfpm: MINOR, opt-in dial admission, reconnect/idle policy and scoped recovery filters; no default, layout or wire change; nostrc-0cfsg.36.24: no bump, PATCH-class fold into 2.6.0: the libjson backend replaces (frees) the default empty tags when deserializing tags; no API/ABI change |
| libjson (libnostr-json) | `libjson/` | 2.0.2 | Unreleased | — | `libjson/CMakeLists.txt` (`declare_component_version`) |
| libgo | `libgo/` | 0.3.1 | Unreleased | — | `libgo/CMakeLists.txt` |
| libfips-core | `libfips-core/` | 0.2.0 | Unreleased | — | `libfips-core/CMakeLists.txt` (`declare_component_version`); nostrc-qtpj9.14: MINOR (0.x breaking): remove superseded FMP pending-leg APIs; no published tag change |
| fipsd | `fipsd/` | 0.2.0 | 0.1.0 | `fipsd-v0.1.0` | `fipsd/CMakeLists.txt` (`declare_component_version`); nostrc-s50dj.6: no bump, private OS host adapters fold into initial pre-release 0.1.0 with unchanged skeleton CLI/output; no published release/tag change |
| libfipsnative | `fipsd/src/native/client.c`, `fipsd/include/fips-native-client.h` | 0.1.0 | Unreleased | — | `fipsd/CMakeLists.txt` (`declare_component_version(fipsnative 0 1 0)`, SOVERSION 0), `fipsd/libfipsnative.pc.in`; nostrc-9nxwk.4: first declaration of the C client library for the native datagram API, pre-release 0.1.0; no published release/tag |
| libfipsnode | `fipsd/src/embed/`, `fipsd/include/fips/node.h` | 0.2.0 | Unreleased | — | `fipsd/cmake/FipsNode.cmake` (`declare_component_version(fipsnode 0 2 0)`, SOVERSION 0), `FIPS_NODE_ABI_VERSION` in `fipsd/include/fips/node.h`, `fipsd/libfipsnode.pc.in`, `fipsd/libfipsnode-static.pc.in`; nostrc-iqjku: MINOR, additive ABI 6 LAN snapshot and report-only browser; ABI 5 layouts and SOVERSION unchanged; no published release/tag |
| fipsctl | `fipsd/src/fipsctl/` | 0.1.0 | Unreleased | — | `fipsd/CMakeLists.txt` (`declare_component_version(fipsctl 0 1 0)`); nostrc-iq1n9.1: first declaration of the C control client, pre-release 0.1.0, CLI/output contract from upstream `docs/reference/cli-fipsctl.md`; no published release/tag |
| fips-gateway | `fipsd/src/gateway/` | 0.1.0 | Unreleased | — | `fipsd/CMakeLists.txt` (`declare_component_version(fips-gateway 0 1 0)`); nostrc-iq1n9.3: first declaration of the Linux-only LAN gateway, pre-release 0.1.0, CLI/control/nftables contract from upstream `docs/reference/cli-fips-gateway.md` and `docs/design/fips-gateway.md`; shipped as Debian/RPM fips-gateway and in Arch fipsd; no published release/tag |
| fipstop | `fipsd/src/fipstop/` | 0.1.0 | Unreleased | — | `fipsd/CMakeLists.txt` (`declare_component_version(fipstop 0 1 0)`); nostrc-iq1n9.2: first C ncurses dashboard, new independently versioned component; no published release/tag; existing fipsd/fipsctl versions unchanged. |
| fips-ble-agent | `fipsd/src/ble-agent/` | 0.1.0 | Unreleased | — | `fipsd/CMakeLists.txt` (`declare_component_version(fips-ble-agent 0 1 0)`), mirrored into `fipsd/src/ble-agent/Info.plist.in` (`CFBundleShortVersionString`/`CFBundleVersion`, configured from it); nostrc-gfi8h.6.3: first declaration of the per-user macOS CoreBluetooth agent (LaunchAgent `com.fips.ble-agent`), pre-release 0.1.0, agent socket protocol version 2 from upstream `io_macos/agent_proto.rs`; shipped in the fipsd macOS package; no published release/tag |
| nostr-gobject | `nostr-gobject/` | 3.1.1 | Unreleased | — | `nostr-gobject/CMakeLists.txt`, `nostr-gobject/meson.build`; nostrc-0cfsg.36.24: no bump, PATCH-class fold into unreleased 3.1.1: pool/simple-pool/query-batcher free moved filter shells and borrowed query filters, and release per-query background contexts; no API/ABI change |
| nostr-gtk | `nostr-gtk/` | 2.0.2 | Unreleased | — | `nostr-gtk/CMakeLists.txt`, `nostr-gtk/meson.build`; nostrc-0cfsg.32's PATCH-class correction was folded into the earlier unreleased 1.2.0 wave, before the nostrc-er4fz.10 phase C 2.0.0 ABI change; nostrc-0cfsg.36.24: no bump, PATCH-class correction folded into unreleased 2.0.2: `gn_media_decode` refuses PNG data that never reaches IEND (avoids GTK 4.14 loader leaking its pixel buffer); no API/ABI change |
| libmarmot | `libmarmot/` | 0.14.1 | Unreleased | — | `libmarmot/CMakeLists.txt`, `libmarmot/meson.build` |
| marmot-gobject | `marmot-gobject/` | 1.5.2 | Unreleased | — | `marmot-gobject/CMakeLists.txt`, `marmot-gobject/meson.build` |
| gnostr | `apps/gnostr/` | 0.2.1 | 0.1.0-preview | `gnostr-v0.1.0-preview` | `apps/gnostr/CMakeLists.txt`; nostrc-0cfsg.28/.32: PATCH-class shipped UI/build corrections folded into intended final base 0.1.0, not artifact-free changes; actual published tag `gnostr-v0.1.0-preview` points to `e8d875745`, whose source also declares 0.1.0; no final 0.1.0 tag exists, so retain the existing unreleased wave and release columns |
| groundhog | `gnome/groundhog/` | 0.14.0 | 0.14.0-alpha2 (pre-release, 2026-12-18) | `groundhog-v0.14.0-alpha2` | `gnome/groundhog/CMakeLists.txt`; duplicate package values: `flake.nix` (desktopVersion), `packaging/archlinux/groundhog/PKGBUILD` (_version), `packaging/rpm/groundhog.spec` (upstream_version, Version), `packaging/debian-desktop/changelog`, `gnome/groundhog/data/org.nostr.Groundhog.metainfo.xml` (newest release); nostrc-5aaq1: no bump: lands in unreleased 0.13.0; nostrc-33n89: no bump: lands in unreleased 0.13.0 |
| nostr-settings | `gnome/nostr-settings/` | 0.1.1 | Unreleased | — | `gnome/nostr-settings/CMakeLists.txt` (`NOSTR_SETTINGS_VERSION`), `gnome/nostr-settings/meson.build` (`project` version); W6 adds the previously missing manifest row, not a release; nostrc-u6v55.30 folds local CLI version/help and standalone Debian packaging corrections into unreleased 0.1.0 (no release/tag change); Debian 0.4.0-2 retains legacy bundle upgrade ordering |
| nostr-share | `gnome/nostr-share/` | 0.1.0 | Unreleased | — | `gnome/nostr-share/CMakeLists.txt` (`NOSTR_SHARE_VERSION`) |
| nostr-homed | `gnome/nostr-homed/` | 0.9.0 | Unreleased | — | `gnome/nostr-homed/CMakeLists.txt`, `gnome/nostr-homed/meson.build`, `gnome/nostr-homed/nostr-homed.pc.in`; nostrc-h10m.10: MINOR 0.7.1 → 0.8.0 for opt-in require-encrypted policy, additive at_rest status and provisioning/PAM/panel warnings. libporthome was unchanged for h10m.10; detection and UI are homed-owned. h10m.12 version decisions follow below. nostrc-0cfsg.36.24: no bump, PATCH-class fold into unreleased 0.9.0: the syncd pusher replaces (frees) the default empty event tags; no API/ABI/wire change. |
| grotto-panels | `gnome/grotto-panels/` | 0.1.2 | Unreleased | — | `gnome/grotto-panels/CMakeLists.txt` (`project` + `declare_component_version`), `gnome/grotto-panels/meson.build` (`project`); generated public `grotto-panels-version.h`, SONAME `libgrotto-panels-0.so.0`, pkg-config `grotto-panels-0`; duplicate package values: `gnome/grotto-panels/packaging/debian/changelog`, `gnome/grotto-panels/packaging/rpm/grotto-panels.spec`, `gnome/grotto-panels/packaging/archlinux/PKGBUILD` (pkgver); nostrc-u6v55.37 folds the additive display-name/icon resolver API into unreleased 0.1.0 (no version bump); nostrc-vthyc: no bump for test-only approval of presentation/model and sized-deallocation imports, retaining the closed secret/IPC boundary; nostrc-52nr1: PATCH-class explicit identity-selection correction for permission review and app-link pairing on newer GTK, folded into unreleased 0.1.0 with no public API/ABI change |
| grotto-control-client | `gnome/grotto-panels/` (separate transport DSO) | 0.1.0 | Unreleased | — | `gnome/grotto-panels/CMakeLists.txt` (`GROTTO_CONTROL_CLIENT_VERSION`), `gnome/grotto-panels/meson.build` (`control_client_version`); public `grotto-panels-control1-service.h`, SONAME `libgrotto-control-client-0.so.0`, pkg-config `grotto-control-client-0`. Initial installed extraction (nostrc-q6tu3 / md-crk7); Existing Grotto and Settings APIs/wire behavior unchanged, no bump for internal shared linkage; panels 0.1.2 is a PATCH packaging/relocatable-pkg-config correction (no widget API change). Runtime/SDK payloads remain in the existing panels packages. |
| Grotto | `apps/grotto/` | 0.1.3 | 0.1.1-alpha1 (pre-release, 2026-11-07) | `grotto-v0.1.1-alpha1` | `apps/grotto/CMakeLists.txt` (`project` VERSION 0.1.3 + `GROTTO_PRERELEASE` → `GROTTO_VERSION_FULL`), `apps/grotto/meson.build` (`project` full version); About, CLI and daemon consume the full build version; duplicate package values: `apps/grotto/data/org.nostr.Grotto.metainfo.xml`, `apps/grotto/packaging/debian/changelog` (0.1.3~alpha1), `apps/grotto/packaging/rpm/grotto.spec` (upstream_version, Version, Release), `apps/grotto/packaging/archlinux/PKGBUILD` (_version), `flake.nix` (Grotto version), `apps/grotto/packaging/macos/create-dmg.sh`, `apps/grotto/packaging/windows/grotto.nsi`, `apps/grotto/packaging/windows/build-msys2.sh`, `snap/grotto/snapcraft.yaml`, `snap/grotto-daemon/snapcraft.yaml`; macOS Info.plist and this declaration use numeric base 0.1.3; nostrc-q61lq: no bump for test-only sizing-oracle coordinate correction (outer allocation versus content width); product layout/minimum unchanged in unreleased 0.1.2-alpha1; nostrc-lhmuu: no bump for test-only event-driven dismissal of earlier approval toasts and fresh mapped stale-notice assertions, folded into unreleased 0.1.2-alpha1; product focus, notification queue and approval behavior unchanged; nostrc-52nr1: PATCH-class Ubuntu 26.04 approval-dialog initial-focus correction folded into existing unreleased 0.1.2-alpha1 (no additional bump; no default approval action); nostrc-upfhz: PATCH 0.1.1 → 0.1.2 (full development version 0.1.2-alpha1) for the stale generated display catalogue; released/tag columns remain unchanged. grotto-panels stays in its unreleased 0.1.0 wave; Debian manuals are generated from `GROTTO_VERSION_FULL` using `apps/grotto/packaging/debian/grotto{,-daemon}.1.in`. nostrc-u6v55.74: owner-selected full prerelease **0.1.1-alpha1**, tagged `grotto-v0.1.1-alpha1` on 2026-11-07 (first Grotto pre-release); PATCH-class version/packaging corrections folded into this unreleased wave; grotto-panels stays 0.1.0 (no shipped change). nostrc-83in5: no bump — PATCH-class removal of ~25k lines no entry point reached (multisig, HSM/PKCS#11/TPM, Ledger/Trezor, social recovery, NIP-26 delegation, client sessions and helpers) plus the inert `GROTTO_WITH_PKCS11`/`GROTTO_WITH_HW_WALLET` configure options; no reachable behavior, D-Bus, CLI, storage or wire change, folded into unreleased 0.1.3. nostrc-65izh: no bump — removal of unused internal APIs and stubs; no reachable D-Bus, CLI, storage or wire contract change. nostrc-0cfsg.36.24 / nostrc-hmrgk: no bump, PATCH-class StoreKey no-session-bus GError leak fix folded into unreleased 0.1.3; remaining changes test-only. |
| nostr-signer-webext-host | `apps/grotto/native-host/` | 0.2.0 | Unreleased | — | `apps/grotto/native-host/CMakeLists.txt` (`NMH_VERSION`), `apps/grotto/native-host/main_native_host.c` (standalone fallback) |
| Nostr Shell extension | `gnome/nostr-shell-extension/` | 0.5.0 | Unreleased | — | `gnome/nostr-shell-extension/metadata.json` (`version-name`) |
| NIP-46 client/provider | `nips/nip46/` | 0.3.1 | Unreleased | — | `nips/nip46/CMakeLists.txt` (`declare_component_version(nip46 ...)`; owns core and optional GLib client/bunker layer); nostrc-33n89: no bump: lands in unreleased 0.2.0 |
| nip19 (NIP-19 codec) | `nips/nip19/` | 0.2.0 | Unreleased | — | `nips/nip19/CMakeLists.txt` (`declare_component_version`; SONAME `libnip19.so.0`) |
| libhanami | `libhanami/` | 0.8.1 | Unreleased | — | `libhanami/CMakeLists.txt` (`HANAMI_VERSION_*`) |
| libporthome | `libporthome/` | 0.7.1 | Unreleased | — | `libporthome/CMakeLists.txt` (`declare_component_version`); SV-A7 (nostrc-v04jd.5): PATCH for specific fail-closed `PORTHOME_ERR_EPOCH` from the PCS v1 manifest decoder for v2 nodes/nonzero chunk epochs; no wire change. libvault, libhanami and nostr-homed: no bump (unchanged callers/artifacts). |
| porthome-sys | `bindings/rust/porthome-sys/` | 0.1.0 | Unreleased | — | `bindings/rust/porthome-sys/Cargo.toml` (`package.version`) |
| vault-sys | `bindings/rust/vault-sys/` | 0.1.0 | Unreleased | — | `bindings/rust/vault-sys/Cargo.toml` (`package.version`) |
| libvault-marmot | `libvault-marmot/` | 0.1.1 | Unreleased | — | `libvault-marmot/CMakeLists.txt` (`declare_component_version`) |

| vaultctl | `tools/vaultctl/` | 0.3.1 | Unreleased | — | `tools/vaultctl/CMakeLists.txt` (`declare_component_version`), `tools/vaultctl/main.c` (`--version`) |
| libvault | `libvault/` | 0.7.0 | Unreleased | — | `libvault/CMakeLists.txt` (`declare_component_version`) |
| libblossom | `libblossom/` | 0.3.2 | Unreleased | — | `libblossom/CMakeLists.txt` (`declare_component_version`) |
| nip04 | `nips/nip04/` | 0.1.1 | Unreleased | — | `nips/nip04/CMakeLists.txt` (`declare_component_version`; initial installed packaging contract) |
| nip11 | `nips/nip11/` | 0.1.1 | Unreleased | — | `nips/nip11/CMakeLists.txt` (`declare_component_version`; initial installed packaging contract) |
| nip17 | `nips/nip17/` | 0.1.1 | Unreleased | — | `nips/nip17/CMakeLists.txt` (`declare_component_version`; initial installed packaging contract) |
| nip44 | `nips/nip44/` | 0.1.1 | Unreleased | — | `nips/nip44/CMakeLists.txt` (`declare_component_version`; initial installed packaging contract) |
| nip51 | `nips/nip51/` | 0.1.1 | Unreleased | — | `nips/nip51/CMakeLists.txt` (`declare_component_version`; initial installed packaging contract) |
| nip78 | `nips/nip78/` | 0.1.2 | Unreleased | — | `nips/nip78/CMakeLists.txt` (`project` VERSION mirrored into `declare_component_version`; shared NIP packaging helper) |
| nip98 | `nips/nip98/` | 0.1.1 | Unreleased | — | `nips/nip98/CMakeLists.txt` (`declare_component_version`; initial installed packaging contract) |
| nip59 (NIP-59 gift-wrap core) | `nips/nip59/` | 0.3.0 | Unreleased | — | `nips/nip59/CMakeLists.txt` (`project(nip59 VERSION ...)`, mirrored into `declare_component_version`; installed static archive and .pc, existing OBJECT target retained) |
| bud02 (Blossom authorization codec) | `nips/bud02/` | 0.1.1 | Unreleased | — | `nips/bud02/CMakeLists.txt` (`declare_component_version`) |
| nip34 (NIP-34 git events) | `nips/nip34/` | 0.2.0 | Unreleased | — | `nips/nip34/CMakeLists.txt` (`declare_component_version`; SONAME `libnip34.so.0`) |
| nip-communikeys | `nips/nip-communikeys/` | 3.0.0 | Unreleased | — | `nips/nip-communikeys/CMakeLists.txt` (`NIP_COMMUNIKEYS_VERSION`) |
| nip55l (Linux signer) | `nips/nip55l/` | 0.8.0 | Unreleased | — | `nips/nip55l/include/nostr/nip55l/signer_ops.h` (`NOSTR_NIP55L_VERSION_*`); nostrc-0cfsg.36.24: no bump, PATCH-class correction folded into unreleased 0.8.0: `nostr_nip55l_nip44_{encrypt,decrypt}` validate the peer key before resolving the secret (previously an invalid peer leaked the unwiped key buffer); invalid peer plus missing key now reports INVALID_KEY first, as the `_b64` variants already did; no API/ABI change |
| nostr-seal | `gnome/nostr-seal/` | 0.1.3 (format nsealed v1) | Unreleased | — | `gnome/nostr-seal/src/main.c` (`NOSTR_SEAL_VERSION`), `gnome/nostr-seal/include/nostr-seal.h` (`NSEAL_FORMAT_VERSION`) |
| signet | `signet/` | 0.10.0 | 0.10.0-rc.6 | `signet-v0.10.0-rc.6` | `signet/meson.build`, `signet/src/signetd_main.c` (`SIGNET_VERSION`), `signet/src/signetctl_main.c` (`SIGNETCTL_VERSION`), `signet/CMakeLists.txt` (`project VERSION`); nostrc-xnptz: PATCH-class provisioning identity-preservation fix folded into unreleased 0.9.0, with no additional bump or release/tag change; nostrc-h70zw: PATCH-class legacy-envelope backup restore and Linux Meson security-gate parity (ported from Stew) fold into unreleased 0.9.0; nostrc-wwujv: MINOR-class configurable memory-locking policy (off/best-effort/required, ported from Stew) folds into unreleased 0.9.0 |


### NIP-AC protocol primitives (nostrc-mqrgk.2)

- **libnostr stays 2.5.3, Unreleased.** MINOR-class additive public constants
  for ephemeral gift wrap 21059 and call signalling kinds 25050–25055 fold
  into the existing unreleased minor (originally 2.4.0 → 2.5.0 on the feature
  branch, before master's own 2.5.x line); no ABI break.
- **nip59 0.2.1 → 0.3.0: MINOR.** Add kind-selecting wrap, unwrap and
  validation APIs, including binary-key variants. Kind 21059 encrypts the
  signed inner event directly with a current outer timestamp; all existing
  kind-1059 signatures, timestamp randomization and validation remain unchanged.
- **Groundhog stays 0.13.1, Unreleased.** NIP-AC voice/video calling
  (nostrc-mqrgk.3–.8) folds into the existing unreleased version.
- Other components, including nip17, are unchanged. No release/tag is
  published; release columns remain unchanged.

### FIPS component skeletons (nostrc-s50dj.1)

- **nostrc-82g9n.5: libfips-core stays 0.1.0, Unreleased.** Additive lookup
  wire codecs, identity proofs, bounded retry/dedup/limiter state and sans-IO
  actions fold into the initial unreleased API; no published version, release
  tag or other component changes.

- **nostrc-82g9n.3: libfips-core stays 0.1.0, Unreleased.** Additive
  bounded bloom reachability filters, deterministic estimate, announcement
  codecs and sans-IO action/refusal state fold into the initial unreleased
  API; no published version, release tag or other component changes.

- **nostrc-u50yr.3: libfips-core stays 0.1.0, Unreleased.** Additive sans-IO
  utils and deterministic math APIs fold into the initial unreleased version;
  no published version, release tag or other component changes.

- **nostrc-u50yr.4: libfips-core stays 0.1.0, Unreleased.** Additive
  sans-IO rate-limit/stats-history APIs and static math-link requirement fold
  into the initial pre-release; no published version or release tag changes.
- **nostrc-u50yr.5: libfips-core stays 0.1.0, Unreleased.** Additive sans-IO
  coordinate-cache APIs (`fips/cache/coord_cache.h`) and the opt-in
  `FIPS_ENABLE_BENCH` benchmark target fold into the initial pre-release; no
  published version or release tag changes.

- **nostrc-pwo3h.1: libfips-core stays 0.1.0, Unreleased.** Additive Noise
  ChaCha20-Poly1305 AEAD API and opt-in benchmark fold into the initial
  pre-release; no published version or release tag changes.
- **nostrc-82g9n.1: libfips-core stays 0.1.0, Unreleased.** Additive coordinate
  types, routing helpers, Debug formatting and wire codecs fold into the initial
  unreleased API; no published version or release-tag change.

- **libfips-core: initial 0.1.0, Unreleased.** New independently versioned C11
  sans-IO library component with a public version API, static/shared CMake
  build contract, installed headers and pkg-config metadata. No protocol
  implementation or stable ABI is claimed yet.
- **fipsd: initial 0.1.0, Unreleased.** New independently versioned host
  executable component with fiber-runtime startup/shutdown and version output
  only; operational daemon behavior is not implemented yet.
- **libgo, libjson and libnostr: no bump.** Their artifacts and public
  contracts are unchanged; the top-level build only adds optional consumers.
  No release tags are created and existing release columns remain unchanged.

### libnostr callback API and client TLS hardening (nostrc-a7p6i, nostrc-86xt, nostrc-mk7v1.3)

- **libnostr 2.1.2 → 2.2.0: MINOR.** Add the backward-compatible, ABI-preserving
  simplepool subscription callback API used for EOSE-based management admission.
  This supersedes the unreleased 2.1.3 PATCH assessment: the same wave also activates
  the existing client SSL context hardening on the libwebsockets client callback
  path, a shipped security correction. MINOR is the highest applicable change;
  no wire format changes.
- `libnostr/CMakeLists.txt` is the authoritative version source; its generated
  version metadata and the Declared version above agree. Latest release and
  Release tag remain unchanged because no tag is published here.
- Signet retains the coordinated unreleased **0.8.0 MINOR** version below; this
  integration version assessment does not add another Signet bump.

### Canonical unsigned rumor identity correction

- **nip59 0.2.0 → 0.2.1: PATCH.** Correct wire serialization to always include a
  canonical inner id. Valid unsigned in-memory templates still need no stored id
  and are not mutated; supplied ids must match. Received signed payloads still
  require a valid signature. Wire unwrap refuses missing/mismatched ids and
  signature-bearing malformed rumors. No valid caller
  contract or layout changes; the authoritative CMake version and Declared version
  agree. No release/tag is published.
- **nip17: no numeric bump.** This OBJECT component is unversioned and has no
  authoritative numeric source. Rumor templates retain their existing mutable,
  id-optional ownership; seal serialization now declares the canonical wire id,
  and unwrap requires that declared identity.
- **signet 0.9.0 / libnostr 2.3.0 retained.** Their existing unreleased MINOR
  assessments remain the highest applicable change in this integration wave;
  Signet's real-wire test now independently checks the C reply's canonical id.

### Signet Meson security parity (nostrc-h70zw)

- **signet stays 0.9.0, Unreleased (PATCH-class, nostrc-h70zw).** Match CMake stack protection,
  aliasing, fortification and Linux ELF linker hardening in Meson; keep PIC/PIE
  enabled by default. CI runs both build systems with the same passkey,
  SQLCipher, test-hook and build-type profiles and verifies daemon ELF properties.
  No new public functionality. The CI/test/pin changes alone need no bump;
  other components and published release columns are unchanged.

### Signet legacy-envelope backup restore (nostrc-h70zw)

- **signet stays 0.9.0, Unreleased (PATCH-class, nostrc-h70zw).** Authenticate a later current custody or
  credential envelope when older rows cannot authenticate under the supplied
  master. Existing envelope bytes and formats are preserved, not migrated;
  wrong masters and nonempty stores with no authenticatable envelope still fail.
  No new API or configuration. All four authoritative version sources agree;
  published release columns are unchanged. Other components: no bump.

### libnostr subscription ordered-state initialization (nostrc-0rn31)

- **PATCH-class correction, folded into unreleased libnostr 2.3.0.** Initialize
  all private ordered-delivery state before the constructor starts its lifecycle
  watcher, including for ordinary subscriptions. No new public API/ABI or wire
  change; the existing unreleased MINOR wave remains the highest applicable bump.
  The authoritative CMake source and Declared version remain 2.3.0; release
  columns are unchanged.
- **Signet, libhanami and Groundhog: no bump.** These downstream consumers have
  no owned shipped-artifact change; they receive the corrected libnostr dependency.
  Allocator-poison regressions and fixture lifetime/leak repairs do not ship.

### libnostr producer-ordered admission boundary

- **libnostr 2.2.0 → 2.3.0: MINOR.** Add the ABI-preserving callback live-boundary
  accessor. SimplePool consumes producer-position EVENT/EOSE/CLOSED fences,
  including boundaries published during a bounded drain; reconnect retires old
  callback generations. Public channels and payload ownership remain unchanged.
  The CMake version source and Declared version agree; no release/tag is claimed.

### Signet configurable process memory locking (nostrc-wwujv)

- **signet stays 0.9.0, Unreleased (MINOR-class, nostrc-wwujv); the feature folds into the unreleased version.** New startup-only
  `SIGNET_MLOCK_MODE=off|best-effort|required` configuration. Best-effort
  remains the default, but finite/unknown memlock budgets now use current-page
  locking only rather than risking later allocation failures with `MCL_FUTURE`.
  Required mode fails before secrets load unless the soft memlock limit is
  unlimited and current+future locking succeeds. Invalid values refuse startup.
  **Deployment incompatibility:** production Compose now defaults to required;
  deployments that previously continued after locking failure will refuse startup.
- CMake, Meson and both CLI macros agree; published release/tag columns remain
  unchanged. The module and syscall test seam are private, not an installed API.
  No other independently releasable component changes.

### Signet independent backend admission

- **signet 0.8.0 → 0.9.0: MINOR.** Additive private backend admission wire,
  durable non-expiring storage and explicit authority/operator configuration.
  CMake, Meson and both CLI version macros agree; published release/tag columns
  remain unchanged. Existing credential grants and NIP-46 writer APIs are unchanged.
  libnostr's additive boundary API and nip59's wire correction are assessed
  separately above. Other components are build prerequisites only and receive
  no version bump.

### Signet first-deployment interfaces (nostrc-mk7v1.6)

- **signet 0.7.0 → 0.8.0: MINOR.** Additive protected file-key and bootstrap
  TLS/proxy configuration interfaces, plus incompatible behavior in a 0.x
  component: explicit invalid config is refused; required encrypted mode cannot
  fall back to ephemeral storage; bootstrap binds loopback and rejects untrusted
  or ambiguous forwarding headers; inline BYO CLI keys are rejected; local
  verification failures return nonzero. D2 adoption marks only after successful
  write-back and warns on env shadowing. Builds without libmicrohttpd must set
  `health_port = 0` or fail startup. These are the coordinated release contract,
  not proof of deployment acceptance. No DB schema/key-derivation format change.
- All authoritative sources carry the base **0.8.0** in one commit. The planned
  tag is `signet-v0.8.0-rc.1`; Latest release and Release tag stay unchanged until
  publication. Docs/examples alone require no further bump. Other components
  are unchanged by W5; W2's libnostr changes need their own assessment.
- **signet 0.8.0: FOLD (nostrc-bcbt9).** Per owner, the deployment tooling/test
  prerequisite correction remains in the same untagged first-release wave;
  no additional version bump. All four authoritative sources and the declared
  version remain at 0.8.0 for the planned `signet-v0.8.0-rc.1` tag. Other
  components are unchanged.

### W7b profile discovery and editor (nostrc-u6v55.23.10)

- **Grotto 0.1.1: FOLD**, per owner into the unreleased wave. MINOR-class
  functionality: configurable/optional discovery-only bootstrap data (never a
  publish fallback), NIP-65 outbox handoff, live NIP-05 identification, and
  pixel-only avatar/banner crop upload. Preferences and profile UI are public.
  Review fixes remove bootstrap signing/AUTH capability and correct final upload
  consent. Host/controller-only, request-ID-scoped provenance decorates the same
  review without entering nip55l or signed JSON. A unicast Control1
  `ProfileRequestSubmitted` notification correlates the unchanged signing method;
  absent/late correlation remains display-only and never gates Save.
- **grotto-panels 0.1.0: FOLD**, per owner into the unreleased wave. MINOR-class
  functionality: preview, bot, discard/republish and disclosed discovery/outbox
  metadata. The unreleased `GrottoProfileInfo` layout and action enum expand;
  hosts must rebuild against the matching library. The public result now also
  reports skipped AUTH-required discovery relays and the actual bootstrap-only
  lookup set separately from all discovery contacts. Republish is guarded/disabled
  while a draft is dirty. No secrets/transport enter it.
- **nip55l, libnostr-publish, nostr-gobject, libblossom, bud02: NO BUMP**;
  reused unchanged. The signing method, reason limits, approver check and
  MANAGEMENT gate remain unchanged; no manager-role or signer authority expansion.
- Tests/documentation only otherwise. No release/tag columns change.

### W6 Nostr Settings manager hosting (nostrc-u6v55.23.6)

| Component | Impact | Version decision |
| --- | --- | --- |
| **Grotto** | MINOR-class Control1 manager role, public identity snapshot, caller capabilities and navigation-only host activation; review corrections keep pending contents approver-only and cosmetic labels secondary, never verified review/notification names | Fold into unreleased **0.1.1** at the owner's direction; CMake/Meson and packaging values unchanged. |
| **grotto-panels** | PATCH-class honest unknown backup/usage presentation and consistent host-owned window chrome on shared panels/subpages; no public ABI/schema change | Fold into unreleased **0.1.0**; authoritative sources remain aligned. |
| **nostr-settings** | MINOR-class sidebar host, shared panels, manager service and runtime dependency; new Meson build mirrors CMake. PATCH-class read-error correction preserves unavailable state instead of false empty inventory | Fold into unreleased **0.1.0**. This component had no manifest row; add it with both authoritative version sources. |
| **nip55l** | Installed-manager executable attestation plus MINOR-class tightening of pending-content signal recipients: ApprovalRequested now unicasts to the freshly authenticated approval-UI owner; non-owner listeners must use authorized snapshot reads. Signal arguments and public function ABI are unchanged. | Fold into the existing unreleased **0.8.0** wave; no new version/tag. |
| Other components | Existing consumers/prerequisites only | No bump; no owned artifact changes. |

No release/tag columns change; no tag is published. These are folded artifact
changes, not claims that the changed components are artifact-free. The W6 review
corrections remain in the same unreleased wave: Grotto 0.1.1 and Settings 0.1.0;
nip55l's signal-confidentiality correction is also folded into 0.8.0.
grotto-panels 0.1.0 has no additional shipped source change in that correction
(adapter regression tests do not change the panels runtime).

### Profile image autoload (nostrc-u6v55.33)

Grotto's default-on `load-profile-images` preference, automatic avatar/banner
fetches, bounded HTTPS image redirects and consent-sheet removal fold into
unreleased **Grotto 0.1.1**. The panels button removal folds into unreleased
**grotto-panels 0.1.0**; the unused public action value is retained for ABI.
No further bump or release-tag change. Tests and documentation need no bump.

### W7 public identity profiles (nostrc-u6v55.23.9)

| Component | W7 impact | Version decision and reason |
| --- | --- | --- |
| Grotto | MINOR-class public profile UI, MANAGEMENT signing, relay publication and image upload; review corrections add exact JSON/destination consent and an explicit destination array to the still-unreleased `SignProfileEvent` method (old two-argument callers must update) | Fold into unreleased **0.1.1**, at the owner's direction. |
| grotto-panels library | MINOR-class profile UI and additive typed host hooks; explicit image-load action and Tor status added to the unreleased typed contract (hosts must rebuild for the changed struct layout), plus cancellable editing | Fold into unreleased **0.1.0**, at the owner's direction. |
| nip55l | MINOR-class additive MANAGEMENT review metadata, plus PATCH-class consent corrections in `signer_approval_service.c`: saved/first-party ALLOW becomes ASK for `profile-management` MANAGEMENT requests (including scoped relay authentication); DENY and evaluator failures still win. All MANAGEMENT requests are non-rememberable, reusable decision modes are refused, and management explanations are signer-sourced. No public function signature or ABI change; the existing MANAGEMENT summary vardict now also carries the exact public unsigned event JSON for consent. | **Fold into the existing untagged 0.8.0**, not a new 0.8.1. W7 initially assigned a PATCH increment because shipped consent behavior changes; that increment is reverted under the owner's unreleased-wave rule. `git fetch origin --tags`, local `git tag --list '*nip55*'`, and remote `git ls-remote --tags origin '*nip55*'` found no nip55l release tags, including 0.7.0 or 0.8.0. There is no published nip55l release boundary requiring a new version for this correction. This is a folded artifact change, not a claim that nip55l is unchanged. |
| libnostr-publish, nostr-gobject, libblossom, bud02 | Existing signer vtable, relay transport/policy, Blossom client and authorization codec reused; no source, public API, ABI or wire contract change | **No bump.** |
| Test selection and build wiring | Internal integration and verification only | No other component version changes. |

The nip55l version macros and declared-version row remain aligned at 0.8.0.
No published release/tag columns change and no release tag is created.

### G18 approve an app once: declared permission sets (nostrc-u6v55.29)

| Component | G18 impact | Version decision and reason |
| --- | --- | --- |
| nip55l daemon/library | MINOR-class additive D-Bus method `RequestPermissions(aa{sv}, a{sv}) → a{sv}` (one review for an app's declared set; covered calls never prompt; calls listed in a pending declaration wait for it; `declared_set`/`declared_permissions`/`granted_on_pairing` metadata), additive persisted row fields `source=declared` and any-relay AUTH `relay=*` (file version stays 3; older readers ignore the keys), NIP-46 `connect` perms granted on explicit pairing consent, new public C functions in `signer_permissions.h` and a new `SignerGateOp`. All existing methods, signatures, rows and tests preserved. | **Fold into the existing untagged 0.8.0** with a release-note call-out: `RequestPermissions` and the declared-set grant semantics (including any-relay AUTH for declared sets and connect-perms grants) are new in 0.8.0; no nip55l release tag exists (`git tag --list '*nip55*'` empty), so no separate increment. |
| Groundhog app | MINOR-class behaviour: on each Grotto-backend binding the account controller declares its full operation set (`gh_signer_declared_permissions()`, `gh_signer_declare_permissions_async`), and the NIP-55L adapter holds ordinary operations until the declaration is answered; older signers answer `UnknownMethod` and per-request consent continues. New public functions in `gh-signer.h`. | **Fold into the unreleased 0.12.1** (no `groundhog-v0.12.1*` tag); no further increment. |
| Grotto review dialog | MINOR-class UX: the W1 review dialog is restructured (compact default view, one Details expander, declared-set review, "extend the set" default, pairing copy when perms are granted); generated `.ui` regenerated from the Blueprint with the pinned compiler; kind registry names used for custom kinds. No Control1 change. | **Fold into the unreleased 0.1.1**; no further increment. |
| Docs/tests | `docs/dbus-interface.md`, `docs/proposals/55L.md` (now describes 0.8.0), investigation Recommendations §13, nip55l unit/contract tests, Grotto dialog tests, Groundhog identity test | No bump. |

### Single-file NIP-94 / kind-15 export (nostrc-v04jd.2, SV-A2)

- **libvault 0.6.0 → 0.7.0 (MINOR):** adds `vault_file_export_nip94`,
  `vault_nip94_tags_free`, the `vault_nip94_tags` struct and the
  `VAULT_NIP94_*` constants to `<vault/vault.h>`, on top of SV-A3's unreleased
  0.6.0 (NIP-4E carrier option). Backward-compatible additive public API;
  existing functions, the vault format, grants and rings are unchanged. No
  release tag is published.
- **Other components: no bump.** libblossom and libporthome are consumed through
  their existing public APIs (`blossom_client_put`, `vault_chunk_read`'s
  porthome primitives); vaultctl, libvault-marmot and the Rust bindings do not
  yet expose the new call. Release columns are unchanged.

### SimplePool boundary drain correction (nostrc-chqxa)

- **libnostr 2.1.1 → 2.1.2 (PATCH):** preserve buffered EVENTs across
  EOSE/CLOSED and the per-subscription fairness budget; deliver middleware before
  boundary observers and pruning. Preserve already-received and buffered events
  during worker shutdown and selected boundaries in one-shot queries. No public
  API, ABI or wire-format change.
- **Other components: no bump.** Consumers are tested but unchanged; libhanami
  remains untouched. Release columns are unchanged; no tag is published.

### Relay query completion and handshake correction (nostrc-jgl8o)

- **libhanami 0.7.0 → 0.7.1 (PATCH):** awaited transport loss completes that
  relay as unanswered, without waiting for the query deadline. Preserve event,
  refusal, NETWORK and NOT_FOUND precedence; unresolved deadlines remain TIMEOUT.
- **libnostr 2.1.0 → 2.1.1 (PATCH):** HTTP response establishment is not WebSocket
  handshake success. Reconnect reports success and re-fires REQs only after the
  upgrade succeeds; failed upgrades retain backoff. Handshake waits retain a
  connection lease through concurrent retirement. Synthetic publication losses
  use the existing `ERR_WEBSOCKET_CLOSED` code rather than an untyped refusal, so
  Hanami's NETWORK verdict cannot change with a later reconnect. No signature or
  ABI changes; these are PATCH-class corrections in the same unreleased versions.
- **Other components: no bump.** No other shipped artifacts change.

### GRASP NIP-11 capability preflight (nostrc-h77v7)

- **libhanami 0.7.1 → 0.8.0 (MINOR):** additive owned server metadata and fetch
  result API, plus incompatible 0.x fail-closed GRASP capability preflight
  (including NULL-repository fetch). Consumers rebuild for the enlarged push
  result and free returned metadata. CMake/pkg-config now declare nip11/curl.
- **nip11 remains unversioned:** append parsed GRASP extension fields to its
  public relay document; consumers rebuild. No independent numeric source exists.
- **No bump:** libnostr, libjson, libblossom, libporthome and libvault; their
  shipped APIs/behavior are unchanged. Release/tag columns remain unchanged.

### Plain -Werror builds for libblossom and libhanami (nostrc-t7kio)

- **libblossom 0.3.2 (no further bump):** folds into the unreleased 0.3.2
  PATCH as another build correction. `json_escape_string` formats `\uXXXX`
  with a bounded `snprintf`, not `sprintf`; output is unchanged. No header,
  ABI or wire change.
- **libhanami: no bump.** This change is test-only: `test_hanami_clone.c`
  formats through a checked helper. The GRASP initial-HEAD `sprintf` was
  already bounded on master (b97cf12fc).
- **No bump:** all other components.

### Clone relay coverage: per-relay CLOSED, NIP-65 outbox (nostrc-sp8zk, nostrc-nd9yl)

- **libhanami 0.7.0 (no further bump):** folds into the unreleased 0.7.0
  MINOR. These 0.x behaviour changes are called out in
  `libhanami/CHANGELOG.md`:
  - a multi-relay query completes on the other relays' EOSE when one relay
    CLOSEs. A refusal with no event is an error, not
    `HANAMI_ERR_NOT_FOUND`;
  - a `restricted:` query CLOSED maps to `HANAMI_ERR_AUTH`;
  - an unreachable relay counts as unanswered. With no event returned, the
    query fails with `HANAMI_ERR_NETWORK` unless a CLOSED classification
    applies (nostrc-837ap);
  - `hanami_clone` adds up to 4 of the owner's NIP-65 kind-10002 write
    relays to its kind-10063/30618 reads and to the recorded
    `hanami.relays`.
  - No API, ABI or wire-format change.
- **No bump:** libnostr and all other components are consumed only.
  Test-only fixture changes do not alter a shipped artifact.

### Cold clone via published manifest chain (nostrc-v2zyh)

- **libhanami 0.7.0 (no further bump):** folds into the unreleased 0.7.0 MINOR
  from nostrc-3rxpv/fsuei, per the owner's decision.
  - New public `hanami_fetch()` and `hanami_push_to_blossom_ex()`.
  - Push side: objects, then segment (checkpoint after 16 links), then
    tagged 30618 via the relay-accepted publish. Success requires the
    segment upload and relay OK true. Transport push, `hanami_repo_open`'s
    refdb and `hanami_publish_state` all preserve the tag. Push publishes
    HEAD and drops `refs/remotes/*`.
  - New wire format: Blossom manifest segments plus the
    `["hanami-manifest", <sha256>]` extension tag on kind-30618.
  - New storage: `hanami_meta` (`schema_version` 1, manifest head/depth)
    and `manifest_rows` tables, and the `.git/hanami/index.sqlite` cache.
  - 0.x behaviour breaks, called out in `libhanami/CHANGELOG.md`:
    - `hanami_clone` returns a durable plain repository with no attached
      backends, and checkout failure is fatal;
    - plaintext reads fail on a Git OID mismatch;
    - `hanami_index_get_by_blossom` refuses ambiguous hashes.
  - Sealed wire format is unchanged.
  - Backend lifetime correction (nostrc-7fhvv): the public ODB and refdb
    share ownership of their index, Blossom client and Nostr context until
    the last backend is freed. This backward-compatible bugfix is folded
    into unreleased 0.7.0; no public API, ABI or format change.
  - Zero-length buffer correction (nostrc-moymr): skip ODB copies for empty
    objects and sorting for empty manifests. This backward-compatible bugfix
    is also folded into unreleased 0.7.0, without API, ABI or format changes.
- **No bump:** libblossom, libnostr, nip34 and all other components are
  consumed only. No tag is published; release columns remain unchanged.

### hanami_clone Blossom server discovery (nostrc-g2g37)

- **libhanami 0.5.1 → 0.6.0 (MINOR):** `hanami_clone` stops treating NIP-34
  `clone` URLs as Blossom APIs. Blossom servers come from the configured
  endpoint or the owner's BUD-03 kind-10063 list, classified by libblossom's
  capability probe. Missing or non-Blossom servers now fail visibly
  (`HANAMI_ERR_CONFIG` / `HANAMI_ERR_BLOSSOM`). Announcements that relied on
  `clone` as a Blossom endpoint break: a behavioural incompatibility for a 0.x
  component, called out in `libhanami/CHANGELOG.md`. Signatures, ABI and
  storage formats are unchanged. Clone now also honours configured relays and
  writes the existing `hanami.endpoint` key into the clone's config.
- **No bump:** libblossom, libnostr, nip34 and all other components: their
  APIs and artifacts are only consumed here, not changed. No tag is published;
  release columns remain unchanged.

### GRASP fetch verification and macOS formatting (nostrc-0hh85, nostrc-bze2y)

- **libhanami 0.7.0 (no further bump):** fetch now requires a signed,
  EOSE-complete owner/authorized-maintainer kind-30618 state matching every
  Smart HTTP advertised ref before updating remote-tracking tips. This is a
  breaking 0.x public behaviour correction, folded into the unreleased 0.7.0
  MINOR and called out in `libhanami/CHANGELOG.md`. The additive
  `hanami_grasp_fetch_with_signer` API permits bounded NIP-42 retry after AUTH
  `OK true`. The bounded `snprintf` replacement is a PATCH-class macOS build
  correction in the same version. No storage or wire format change; source,
  declared version and release columns remain unchanged.
- **No bump:** libnostr, nip34, libblossom and all other components are only
  consumed; their shipped artifacts do not change here.

### GRASP ordering and relay acceptance (nostrc-fsuei, nostrc-3rxpv)

- **libhanami 0.5.1 → 0.6.0 → 0.7.0 (MINOR per bead):** first restore
  GRASP root-relay authorization before Smart HTTP, with corrective publication
  and additive result-bearing API; then require public-refdb acceptance with
  cache rollback and signer-backed NIP-42 retry. These are 0.x public behavior
  changes, not cache-only internal fixes. CMake authority and declared version
  agree; release notes describe the incompatibility for formerly silent failures.
- **libnostr 2.0.0 → 2.1.0 (MINOR):** additive current-connection NIP-42
  challenge accessor, including challenges received before callback installation;
  correct kind-22242 AUTH framing shares the existing event-ID OK waiter. The
  already merged pool sync-add fix is reused unchanged, not duplicated.
- Other components: **no bump**; no shipped source/API changes. Test inventory
  and docs are not independently versioned. No release tag is published here.

### Synchronous relay dial coordination (nostrc-1h2ze)

- **libnostr 2.0.0 (no further bump):** `nostr_simple_pool_ensure_relay()`
  waits for a dial the pool's redial worker already claimed instead of
  returning while it is in flight, which callers such as libhanami reported
  as an unreachable relay. This PATCH-class fix folds into the unreleased
  2.0.0; `nostr_simple_pool_ensure_relay_async()` still never waits. No public
  API, ABI or wire-format change. Other components, including libhanami: no
  source change, no bump.

### Opt-in local fscrypt home locking (nostrc-h10m.12)

- **nostr-homed 0.8.0 → 0.9.0 (MINOR):** new default-OFF CMake fscrypt
  feature and authd configuration, whole-home v2 staging policy, authenticated
  unlock, event-driven logind/user-manager locking, and explicit offline
  journaled migration/re-key. Adds `fscrypt` status (runtime snapshot outside
  the locked home), CLI/panel display and root-only derivation metadata.
  Identity home options gain pre-copy initialization/verification hooks and a
  replacement-evidence API: rebuild 0.x struct consumers. Authority schema 4
  and existing protocol version remain unchanged; the fscrypt sidecar has its
  own new schema. CMake/Meson versions agree; pkg-config derives the version.
  Meson intentionally remains a portable-core checkpoint: its default-disabled
  fscrypt option refuses enablement and names the supported CMake option.
  libsystemd and its reviewed closure are authd-only and permitted by the
  dependency fence **only** with the fscrypt build option; PAM is unchanged.
- **libporthome 0.6.0 → 0.7.0 (MINOR):** additive public
  `porthome_fscrypt_master_derive()` API and independent local HKDF salt with
  vectors. No PCS v1/v2 wire or existing derivation changes.
- **No bump:** libnostr, NIP-46, libhanami, libblossom, libvault, porthome-sys,
  vaultctl and the separate Nostr Shell extension: production sources and
  public contracts are unchanged. Shared NIP-46 test-fixture changes are
  test-only. No tag is published; release columns remain unchanged.

### First-login portable-home provisioning (nostrc-h10m.9 / nostrc-h10m.11)

- **nostr-homed 0.7.0 → 0.7.1 (PATCH, pgx4u):** the shipped syncd
  personal-home pointer publisher now answers NIP-42 AUTH and retries once
  after `auth-required:`; `restricted:` remains a visible refusal. No public
  API or wire-format change. Other components: no bump.
- **nostr-homed 0.6.0 → 0.6.1 (PATCH, h10m.11):** isolate the unprivileged
  fetch workspace, import account-owned contents into the protected installer
  stage, and expose only `/home` through the broker's home sandbox.
- **nostr-homed 0.6.1 → 0.7.0 (MINOR, h10m.9):** explicit opt-in deferred-home
  lifecycle and identity APIs; authority schema 4 migrates schema 3 in place.
  Compatibility change for the experimental broker: portable PROVISION/WAIT
  require the verified authentication connection; caller-supplied account/tx
  IDs alone no longer authorize a job. Missing/unavailable portable homes refuse
  the PAM session instead of returning successful limited mode. Enrollment and
  ordinary local-home behavior remain unchanged unless explicitly opted in.
  Materializer options gain an optional plaintext-copy progress callback.
  Rebuild consumers of this 0.x options struct; projection schema is unchanged.
- **No bump** for libporthome, libhanami, libblossom or other components: their
  shipped source/API is unchanged. Release columns remain unpublished.

### Portable-home progress, quota and conflict-resolution UX (nostrc-h10m.6)

- **nostr-homed stays 0.6.0 (no further bump):** these are additive changes on
  top of the unreleased 0.6.0 MINOR wave (nostrc-h10m.5), following the
  nostrc-hl30i.10 precedent of folding into an untagged MINOR. New public
  surfaces: `nostr-home-status conflicts [--json]` and `conflicts resolve`
  (documented exit statuses), additive `syncd.home_conflicts`,
  `syncd.resolutions`, `syncd.conflicts_active_count` and per-row
  `id/choices/mine/expect/current_present/state/overflow` status fields, additive
  `provisioner.home_bytes`/`home_quota_bytes`, the syncd request inbox
  (`$XDG_STATE_HOME/nostr-homed/requests/`) and the private personal-home
  journal `home-conflicts.json`; pam_nostr shows provisioning progress as
  PAM_TEXT_INFO and clamps each WAIT_HOME poll to the remaining budget; the
  nostr-home-status@nostrc extension (installed by nostr-homed) gains
  progress, usage and conflict UI and installs `model.js`. Status schema stays
  1; existing keys keep their meaning (`vault_conflicts` rows keep their field
  names; encrypted `source_path` and resolution journals are no longer
  copied into status). The broker no longer writes provisioner status before
  the home is installed (PATCH-class fix to first-login provisioning, same
  wave). h10m.5's `gc` namespace is untouched.
- **No bump:** libvault, libporthome, libblossom, bud02, vaultctl and the Nostr
  Shell extension are unchanged (resolution reuses libvault's existing
  `vault_fold_checkpoint`/`vault_head_cover` via syncd's engine). No release
  tags or release-column updates.

### Conservative portable-home blob GC (nostrc-h10m.5)

- **nostr-homed 0.5.1 -> 0.6.0 (MINOR):** additive experimental syncd
  `--gc [--dry-run]`, weekly retention-class scheduling, `gc` status namespace,
  candidate history in pin rings, and private per-server deletion receipts.
  Incomplete/changed relay or manifest walks refuse deletion; repeated generation
  pins now union references and malformed retention evidence is preserved, not
  reset. Dry runs do not alter persistent state or issue uploads/deletes.
  CMake/Meson agree; the pkg-config template derives `PROJECT_VERSION`.
- **No bump:** libporthome, libvault, libblossom and bud02 retain their existing
  APIs/ABI and wire formats; syncd uses their existing codecs and BUD-02 client.
  vaultctl and the Nostr Shell extension are unchanged. Shared test helpers are
  consumed without shipping changes to those components. No release tags or
  release-column updates.

### Lazy Archive overlay (nostrc-h10m.8)

- **nostr-homed 0.6.0 unchanged:** the new experimental FUSE subtree projection,
  mount-verified start path and lazy snapshot metadata are folded into the
  unreleased 0.6.0 wave established by nostrc-h10m.5; no additional version bump
  or release tag. **libporthome 0.5.2 → 0.6.0 (MINOR):** its public entry struct
  and canonical codec gain an optional on-wire lazy directory marker in
  schemas v1/v2. Old manifests decode as eager. This changes the 0.x ABI;
  older strict decoders cannot consume marked manifests, so consumers must
  upgrade together. Other components have no owned shipped change.

### Personal-home live pull (nostrc-klwqq)

- **nostr-homed 0.6.0 unchanged:** the experimental syncd's live personal-home
  subscription, reconcile, conflict journal and FUSE snapshot publication join
  the same unreleased 0.6.0 MINOR wave. The snapshot gains an optional pointer
  event-ID cursor for same-timestamp ordering; older snapshots remain readable.
  The experimental subscription helper signature changes before release; no
  published ABI is broken. No tag or release-column update.
- **No bump:** libnostr, libporthome, libblossom, libvault and bud02 have no
  source or public-contract change; syncd consumes their existing APIs.

### Windows portability for libblossom (nostrc-zk7to)

- **libblossom 0.3.1 → 0.3.2 (PATCH):** shipped build/bug correction. Use
  Winsock headers on Windows and link `ws2_32` (also in `blossom.pc`
  `Libs.private` there); draw probe randomness from OpenSSL `RAND_bytes`
  instead of `/dev/urandom`. No header/ABI, wire or storage change.
- Grotto Preview stays 0.1.1 (no bump): its sources and package files are
  unchanged and its 0.1.1 Windows installer was never produced before this
  fix. Other components have no bump. No tags or release-column changes.
- nostrc-l9n8m: the Windows bundlers resolve imports from build-tree DLLs (so
  the installer ships `libnostr-json.dll`) and `bundle-deps.sh` fails on any
  unresolved import. PATCH-class packaging correction folded into the
  unreleased Grotto 0.1.1, whose Windows installer has not shipped; no bump.

### Executable-owned archive consumers (nostrc-zq9m6, nostrc-c2y45, nostrc-nozpl)

- **nostr-gobject 3.0.0 → 3.0.1 (PATCH):** shipped build/packaging corrections.
  Export the exact build-tree executable link closure for external consumers and
  the GIR scanner; preserve the one-core ELF model. Static scanner wrappers and
  their non-loadable installed metadata are now consistently build-tree-only.
  No header/ABI or wire/storage change. CMake and Meson versions agree.
- nostrc-hd8a4: with `BUILD_SHARED_LIBS=ON` the build-tree contract also
  records the run path of each shared library it lists (libblossom, libvault,
  NIP codecs), so contract-linked executables such as the GIR probes start.
  PATCH-class build correction folded into the unreleased 3.0.1; no further bump.
- **Grotto Preview 0.1.0 → 0.1.1 (PATCH):** fix the alternate Meson frontend's
  Groundhog linkage using that contract; add focused executable/consumer tests.
  Update the manifest's authoritative and duplicate package versions together.
- Other components have **no bump**: their shipped artifacts and APIs are
  unchanged. Test drivers and documentation have no independent component bump.
  Release columns remain unchanged; no tag or release is published here.

### NIP visibility boundaries (nostrc-er4fz.10 phase B2)

Hidden-by-default compilation removes incidental implementation exports without
changing declared C signatures. Generated package-owned export headers are now
required alongside the public headers. Core and optional GLib DLLs own separate
macros. Static and OBJECT APIs retain default ELF visibility for executable-owned
archive resolution; an OBJECT target is not a separate DLL exporter. bud02 was
already conformant and remains 0.1.1 (no bump).

The versioned NIPs below take an incompatible MINOR (pre-1.0) or MAJOR (stable)
bump. Other NIP targets have no authoritative numeric version and are not listed
as independently versioned components above: record the breaking export-boundary
change, but do not invent a numeric base or a release tag. Their installed CMake
export headers are still part of the owning package's build contract.

| NIP package | Declared version | Decision / authoritative source |
| --- | --- | --- |
| `nip-cas0010` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip-cas0010/CMakeLists.txt` |
| `nip-communikeys` | 3.0.0 | MAJOR 2.0.0 -> 3.0.0; `NIP_COMMUNIKEYS_VERSION`; `nips/nip-communikeys/CMakeLists.txt` |
| `nip-concord` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip-concord/CMakeLists.txt` |
| `nip01` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip01/CMakeLists.txt` |
| `nip02` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip02/CMakeLists.txt` |
| `nip04` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip04/CMakeLists.txt` |
| `nip05` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip05/CMakeLists.txt` |
| `nip06` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip06/CMakeLists.txt` |
| `nip10` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip10/CMakeLists.txt` |
| `nip11` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip11/CMakeLists.txt` |
| `nip13` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip13/CMakeLists.txt` |
| `nip14` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip14/CMakeLists.txt` |
| `nip17` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip17/CMakeLists.txt` |
| `nip18` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip18/CMakeLists.txt` |
| `nip19` | 0.2.0 | MINOR 0.1.0 -> 0.2.0; `declare_component_version`; `nips/nip19/CMakeLists.txt` |
| `nip21` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip21/CMakeLists.txt` |
| `nip22` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip22/CMakeLists.txt` |
| `nip23` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip23/CMakeLists.txt` |
| `nip24` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip24/CMakeLists.txt` |
| `nip25` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip25/CMakeLists.txt` |
| `nip27` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip27/CMakeLists.txt` |
| `nip28` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip28/CMakeLists.txt` |
| `nip29` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip29/CMakeLists.txt` |
| `nip30` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip30/CMakeLists.txt` |
| `nip31` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip31/CMakeLists.txt` |
| `nip34` | 0.2.0 | MINOR 0.1.0 -> 0.2.0; `declare_component_version`; `nips/nip34/CMakeLists.txt` |
| `nip37` | Unversioned | New signer-independent draft/checkpoint codecs; no standalone numeric version; `nips/nip37/CMakeLists.txt` |
| `nip39` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip39/CMakeLists.txt` |
| `nip40` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip40/CMakeLists.txt` |
| `nip42` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip42/CMakeLists.txt` |
| `nip44` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip44/CMakeLists.txt` |
| `nip45` | Unversioned | No bump: inline-only public API; empty library translation unit has no exports; `nips/nip45/CMakeLists.txt` |
| `nip46` | 0.2.0 | MINOR 0.1.0 -> 0.2.0; `declare_component_version` (core + GLib); `nips/nip46/CMakeLists.txt` |
| `nip47` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip47/CMakeLists.txt` |
| `nip49` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip49/CMakeLists.txt` |
| `nip50` | Unversioned | No bump: inline-only public API; empty library translation unit has no exports; `nips/nip50/CMakeLists.txt` |
| `nip51` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip51/CMakeLists.txt` |
| `nip78` | 0.1.1 | PATCH 0.1.0 -> 0.1.1: shared NIP packaging helper, private Jansson dependency and installed version/export flags; `nips/nip78/CMakeLists.txt` (`project` + `declare_component_version`), `cmake/nip.pc.in` |
| `nip52` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip52/CMakeLists.txt` |
| `nip53` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip53/CMakeLists.txt` |
| `nip54` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip54/CMakeLists.txt` |
| `nip55l` | 0.8.0 | MINOR 0.7.0 -> 0.8.0; `include/nostr/nip55l/signer_ops.h` (core + GLib + private service closure); `nips/nip55l/CMakeLists.txt` |
| `nip57` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip57/CMakeLists.txt` |
| `nip56` | Unversioned | New signer-independent report codec; no standalone numeric version; `nips/nip56/CMakeLists.txt` |
| `nip58` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip58/CMakeLists.txt` |
| `nip59` | 0.2.0 | MINOR 0.1.0 -> 0.2.0; `project` + generated component version; `nips/nip59/CMakeLists.txt` |
| `nip5f` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip5f/CMakeLists.txt` |
| `nip60` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip60/CMakeLists.txt` |
| `nip61` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip61/CMakeLists.txt` |
| `nip65` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; PATCH-level surrounding-whitespace normalization fix and internal-whitespace rejection (nostrc-ne170); `nips/nip65/CMakeLists.txt` |
| `nip70` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip70/CMakeLists.txt` |
| `nip73` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip73/CMakeLists.txt` |
| `nip75` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip75/CMakeLists.txt` |
| `nip77` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; PATCH-level GLib option/dependency build correction for the existing wrapper API (nostrc-csvv2), no new public API; `nips/nip77/CMakeLists.txt` |
| `nip86` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip86/CMakeLists.txt` |
| `nip92` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip92/CMakeLists.txt` |
| `nip94` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip94/CMakeLists.txt` |
| `nip98` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip98/CMakeLists.txt` |
| `nip99` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nip99/CMakeLists.txt` |
| `nipb0` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/nipb0/CMakeLists.txt` |
| `schema` | Unversioned | No numeric bump: no authoritative version; incompatible hidden export boundary; `nips/schema/CMakeLists.txt` |

NIP-55L keeps its gate/evaluator/caller APIs private: daemon and Grotto consumers
link the static implementation closure instead of importing those symbols from
the GLib DSO. The GLib DSO exposes the generated D-Bus bindings with its own
export macro and installed generated header. This does not change consent,
principal derivation, persistence or wire behavior. Grotto, Signet and
nostr-gobject receive build/dependency wiring only: no independent bump. No
release columns or tags are changed. NIP-47/49 GLib implementations include
  their own annotated public headers; NIP-5F's TCP example/test compile their
  stateless private framing helper rather than importing it. Relayd's NIP-11
  include follows its existing capability guard (no protocol behavior change).
  These remain in the same B2 boundary/version decisions; relayd has no
  authoritative numeric component version. The gnostr chess plugin receives
  NIP-46 compile usage requirements without embedding a second host-owned core;
  gnostr has no independent bump for this dependency wiring.

## Recorded version decisions

- nostrc-n08qx: the PATCH-class correction allowing REQ to relays advertising
  NIP-11 `auth_required` folds into unreleased nostr-gobject 3.1.0; no API/ABI
  change or additional bump. Groundhog consumes the correction in its existing
  unreleased 0.13.0 wave, without a version or tester-label change. The old
  0.12.1-alpha9 AppStream entry is superseded by the current 0.13.0 entry;
  no release-column or tag changes.

- nostrc-er4fz.10 phase D1 (B2 consumer regression): nostr-seal PATCH
  0.1.2 -> 0.1.3. Phase B2 made `nips/nip49/include/nostr/nip49/nip49.h`
  include a generated `nostr/nip49/export.h`, but nostr-seal compiles its own
  static copy of the NIP-49 sources (`nostr_seal_nips`) without that header,
  so it no longer built. The archive now generates its own export header with
  the same macro (build correction; no CLI, API or nsealed v1 format change).
  nostr-wallet-agent's `nwa-nip47` copy of NIP-47 gets the same correction;
  it declares `NWA_VERSION` 0.1.0 but is not a listed component, so no
  numeric bump. No tags or release-column changes.

- nostrc-er4fz.10 phase D1: nostr-homed PATCH 0.5.0 -> 0.5.1. `pam_nostr.so`
  and `libnss_nostr.so.2` are compiled hidden-by-default and link with an exact
  export list (`nostrc_module_visibility`): the PAM module exports only
  `pam_sm_authenticate`, `pam_sm_setcred`, `pam_sm_acct_mgmt`,
  `pam_sm_open_session` and `pam_sm_close_session` (48 -> 5 ELF exports); the
  NSS module exports only the five `_nss_nostr_*` entry points declared in
  `include/nss_nostr.h` (33 -> 5). The removed exports were auth-client,
  identity-reader, QR and secure-memory internals from archives linked into
  dlopen()ed modules, never a link contract; the loader ABI is unchanged
  (packaging/build correction). The unversioned p11-kit module
  `libgnostr-pkcs11.so` likewise exports only `C_GetFunctionList` (its
  internal `gnostr_p11_get_function_list` is hidden); it has no authoritative
  version, so no numeric bump. gnome/seahorse has no plugin: its unversioned,
  uninstalled-header `gnostr-secret` archive is compiled hidden-by-default with
  a generated (not installed) `GNOSTR_SECRET_API` header; every external symbol
  was already declared API, so its object symbols are unchanged (no bump).
  libnostr-publish (0.1.0, not a listed component) was already hidden-by-default
  with `NOSTR_PUBLISH_API`; its 66 ELF exports equal its annotated declarations
  and are unchanged (no change, no bump). Consumers (nip55l, Groundhog, gnostr,
  nostr-dav/share/seal/settings/wallet-agent) are rebuilt, not modified. No
  tags or release-column changes.

- nostrc-er4fz.10 phase D2: gnostr stays 0.2.0 (no bump). Its libpeas
  modules now export only the `peas_register_types` loader entry; their
  previous extra ELF definitions were not a declared consumer API. The
  GNostr-host plugin-load check exists only in test-enabled builds. Grotto
  stays 0.1.0 and nostr-signer-webext-host stays 0.2.0 (no bumps): their
  affected targets are private static archives linked into installed
  executables, not separately installed shared libraries. Groundhog stays
  0.12.0 (no bump): its affected libraries are likewise private static
  archives, with no promised executable dynamic-symbol ABI. The optional
  `nostr_testing` install is a static test-support archive, not an
  independently versioned component; hidden object symbols remain linkable
  by its test consumers. No release tags or release columns change.

- nostrc-hd8a4/nostrc-oralk: nostr-gtk stays 2.0.0. The GNostrGtk-1.0
  GIR generation fix and the Meson build's complete link closure are
  PATCH-class build corrections folded into the unreleased 2.0.0.
- nostrc-a67o0/nostrc-hd8a4: nostr-gtk stays 2.0.0 (no further bump). Removing
  the Gnostr-coupled widgets from `libnostr-gtk-1.0` is an incompatible change
  folded into the unreleased 2.0.0 MAJOR below: the types `NostrGtkNoteCardRow`,
  `NostrGtkThreadView`, `NostrGtkProfilePane`, `GnostrNoteEmbed` (with
  `NostrGtkMediaTextureLoader`, `NostrGtkMediaResourceClass`,
  `NostrGtkContentSubstType`, the media/link-preview callback types,
  `ThreadNode`, `ThreadGraph`, `NoteCardBindingContext`), their functions,
  `nostr_gtk_media_image_cache_size()` and the four headers leave the library,
  its umbrella header and the GNostrGtk GIR. gnostr was their only consumer.
  gnostr stays 0.2.0 (no bump): the same widgets are now its internal
  `gnostr-widgets` archive with unchanged behavior and resource paths, and no
  gnostr public surface changes. No tags or release-column changes.

- nostrc-er4fz.10 phase C: nostr-gtk MAJOR 1.2.0 -> 2.0.0 (SONAME 2 for
  `libnostr-gtk-1.0` and `libnostr-gtk-portable-1.0`). Both DSOs are compiled
  hidden-by-default with `NOSTR_GTK_API` / `NOSTR_GTK_PORTABLE_API` and
  installed generated export headers; installed functions and GTypes stay
  exported, while private-header helpers and template-internal types leave the
  ELF export table. `nostr_gtk_media_image_cache_size()`, already exported for
  telemetry compatibility, is now declared in `nostr-note-card-row.h`. When
  nostr-gobject is static on ELF, the shared portable DSO takes it, the
  NIP-19/34 codecs and libnostr from the executable, as Groundhog builds and
  libnostr-json already do, instead of embedding hidden second copies (GType
  registry, libnostr state); it can no longer be dlopen()ed by a process that
  does not supply them. gnostr stays 0.2.0 (no
  bump): it uses the declared binding-context and cache-size functions instead
  of a private header and local externs, with no behavior change; the Groundhog
  RPM file list follows portable SONAME 2. No tags or release-column changes.

- nostrc-er4fz.10 phase C: marmot-gobject PATCH 1.5.0 -> 1.5.1 (SONAME
  stays 1). It is compiled hidden-by-default with `MARMOT_GOBJECT_API` and an
  installed generated `marmot-gobject-export.h`, but every symbol it exported
  is declared API, so its ELF export set is unchanged: no ABI break. The
  Marmot-1.0 GIR now finds the libmarmot headers and scans a loadable wrapper in
  static builds, and its Meson build compiles against its own public headers
  (nostrc-6s6bt): packaging/build corrections.

- nostrc-goodv: marmot-gobject's Meson recipe consumes the CMake build tree's
  exact libmarmot link closure and adds the test's libnostr/libgo include paths.
  This PATCH-class build correction is folded into unreleased 1.5.1; no further
  bump. libmarmot's build-tree-only link export does not alter its installed
  artifact or public contract, so unreleased 0.14.0 receives no further bump.

- nostrc-hbysr: nostr-gobject's Meson build binds the renamed CMake core
  artifacts (`libnostr.a`, `libnostr-json`, `libnostrgo.a`) and its archive
  closure by explicit path in the selected tree (`-Dcmake_build_dir`), failing
  visibly instead of resolving pre-rename names or system libraries. On Linux a
  shared build follows the CMake executable-owned core policy. Build correction
  folded into the unreleased nostr-gobject 3.0.0 above; no further bump.

- nostrc-dwwq5: nostr-gobject's Meson recipe now requires the CMake NIP-11
  archive and compiles the declared relay NIP-11 API, matching its CMake build.
  This PATCH-class build correction is folded into unreleased 3.0.0; no further
  version bump or release-column change.

- nostrc-er4fz.10 phase C: nostr-gobject MAJOR 2.5.0 -> 3.0.0 (SONAME 3).
  The library is compiled hidden-by-default. Declared functions, GTypes,
  enum/flags type functions, error quarks and the generated signer proxy are
  exported through `NOSTR_GOBJECT_API` from the installed generated
  `nostr-gobject-export.h`; test seams stay limited to GNOSTR_TESTING builds.
  Internal helpers and embedded NIP/nostrdb/LMDB/flatcc archive symbols leave
  the ELF export table: an ABI break with unchanged declared signatures. No
  consumer bump: gnostr's isolated tests and Grotto's Meson build add the
  generated header path, with no shipped behavior change; the Groundhog and
  Grotto RPM file lists follow SONAME 3. No tags or release-column changes.

- nostrc-er4fz.10 phase B2 infrastructure: no independent component bump
  for the CMake visibility helper or NIP generators. OBJECT libraries use
  archive-style annotations owned by their final consumer, including default
  visibility of public ELF definitions. New NIP headers and generated CMake
  use a package-owned export macro. Package ABI decisions are recorded below.

- nostrc-ctisj: Groundhog stays 0.12.0 (no bump). The multi-send and MLS-files
  test executables compile the Blossom adapter directly and must declare its
  bud02 dependency. Test-only usage requirements; no shipped artifact, public
  contract or application behavior changes. No tags or release-column changes.

- nostrc-v04jd.3 (SV-A3): libvault MINOR 0.5.1 -> 0.6.0 for additive,
  default-off NIP-4E recipient resolution and local encryption-key receive
  configuration on the NIP-59 carrier. Kind-30804 grant bodies and default
  identity delivery are unchanged; kind-1059's standard p tag records the
  selected encryption key. Existing nip44/nip59 cores and nostr-homed consumers
  have no independent surface changes: no bumps. No published release/tag change.

- nostrc-hlw04: PATCH build/link correction for bud02 0.1.0 -> 0.1.1,
  libblossom 0.3.0 -> 0.3.1, libporthome 0.5.1 -> 0.5.2, libvault
  0.5.0 -> 0.5.1 and libvault-marmot 0.1.0 -> 0.1.1. Their existing public
  APIs must remain default-visible in static archives when an executable
  supplies definitions to a shared consumer (NOSTRC_ARCHIVES_FROM_EXECUTABLE).
  Reuse the common export-header generator without changing their shared
  archive-link policy or exported API. No new functionality or removed ABI.
  libgo/libnostr/libjson retain the phase-A versions: helper refactoring does
  not alter their artifacts. Downstream applications and GObject libraries
  receive a dependency build correction, with no independent surface change
  and no bump. No release tags or release-column changes.

- nostrc-83pab: relayd separates async storage reservations from publisher ACK
  deadlines, sends NOTICE/close (not false OK) on unknown outcomes, reconciles
  late commits once and attaches bounded resubmission waiters. Adds documented
  `storage_max_pending_events` / `storage_max_pending_bytes` configuration:
  MINOR-class additive configuration plus a shipped protocol bug correction.
  relayd remains unversioned (`apps/relayd/CMakeLists.txt` has no authoritative
  numeric version), so no numeric bump is invented. libnostr, libgo, libjson and
  vendored nostrdb APIs/artifacts are unchanged: no component bumps.

- nostrc-wktgk: libnostr PATCH 1.1.3 -> 1.1.4 for shipped vendored
  nostrdb/LMDB undefined-behavior corrections. Empty-value copies, unaligned
  index/crypto loads, serialized-content and packed-note parsing, and full-width
  varint shifts are corrected without API, ABI, storage-format or wire-format
  changes. Follow-on vendor fixes and the missing-patch configure diagnostic
  remain in this same 1.1.4 PATCH wave; native-test length fixes, CI prerequisite
  declarations and structural regressions need no separate bump.
  `components/nostrdb` and relayd
  also carry the corrected vendor code, but are unversioned internal adapter
  and application targets with no independent numeric version source. libgo,
  libjson and the other independently versioned components have no direct
  changes (no bump); downstream consumers receive this dependency correction
  when rebuilt. No release tags or release-column changes.
- md-o74 + md-ts4 (metadesk beads): libgo MINOR 0.2.0 -> 0.3.0, one wave for two
  backward-compatible public additions. md-o74 adds the refcounted snapshot-swap
  primitive (`swap.h`: `go_swap_create`, `go_swap_load`, `go_swap_store`,
  `go_swap_free`, exported from `go.h`). md-ts4 adds timeout-aware datagram and
  message I/O to the fiber runtime (`gof_recvfrom`, `gof_sendto`, `gof_recvmsg`,
  `gof_sendmsg`); the separate static `go_fiber` target has no independently
  declared component version and ships under the libgo version. No ABI break,
  no other component changes, no release-column change.

- nostrc-er4fz.10 phase A: libnostr MAJOR 1.1.4 -> 2.0.0 and libjson
  MAJOR 1.0.1 -> 2.0.0; libgo MINOR 0.1.3 -> 0.2.0 (pre-1.0 breaking
  change). Hidden-by-default compilation and explicit library-owned exports
  remove accidentally visible implementation symbols, including embedded
  archive exports on ELF. This is an ABI break even though declared public
  function signatures are unchanged. Public static-archive symbols retain
  default visibility for the supported ELF executable-to-DSO binding route.
  libjson remains an always-shared provider; its helper declarations in the
  legacy core json.h and nostr-event-extra.h use libjson's DLL export/import
  macro, not libnostr's.
  libgo retains the weak metrics and fiber interposition hooks required by
  its runtime consumers. Private libnostr test hooks are not shipped exports.
  The new CMake helper is internal infrastructure, with no independent version.
  bud02, libblossom, libporthome, libvault and libvault-marmot remain unchanged
  (no bump): retain their existing generated-header/static-export behavior
  rather than changing it as part of this helper introduction. gnostr and
  nostr-gobject have no bump: internal build/scanner header-search paths
  consume generated core headers, and the storage adapter uses declared cache
  APIs instead of ad-hoc externs; their shipped APIs and behavior are unchanged.
  Signet remains 0.7.0 (no bump): its private-hook test links one static core
  and the real JSON/NIP codec sources without a second core DSO; its Meson
  header paths track generated core headers. Grotto's Meson header paths do
  the same (no application API or behavior change). Debian runtime names and RPM file lists follow ABI major 2;
  libnostr-json2 replaces/breaks libnostr-json1 because of their common legacy
  compatibility symlink. Development package lists include generated headers.
  Groundhog/Grotto bundle file lists follow libjson's new SONAME; no independent
  application API or behavior changes, so no application version bump. Other
  consumers are rebuilt, not modified. No tags or release columns are changed.

- nostrc-clqf4: nostr-homed remains 0.5.0 (no bump). Gate the NIP-46
  wrap-key test on its auth-runtime prerequisite; test registration only,
  with no shipped artifact or public contract change. No release tags.

- nostrc-9okpj: no bump for vaultctl (0.3.1), libblossom (0.3.0),
  libporthome (0.5.1), libvault (0.5.0), libvault-marmot (0.1.0) or bud02
  (0.1.0). Correct build-option defaults to enable shared-vault targets only
  when their prerequisites are enabled; explicit requests retain configure-time
  dependency errors. Build-default fix only; no shipped artifact, API, CLI,
  storage or wire-format changes. No release tags.

- nostrc-er4fz.8: nostr-homed remains 0.5.0 (no bump). Remove the internal,
  non-installed nh_porthome_blossom adapter and use libblossom's existing pool
  API directly. Preserve the local-harness insecure opt-in at constructor call
  sites; no installed API, CLI, configuration, storage or wire behavior changes.
  libblossom has no shipped changes (no bump). No release tags.

- nostrc-cu5e7: libjson PATCH 1.0.0 -> 1.0.1 fixes the optional GLib
  probe/link contract: NOSTR_WITH_GLIB=OFF no longer inherits GLib/GObject
  from libnostr-json. Sources and public C API are unchanged; GLib-enabled
  consumers retain the existing link path. Other components have no shipped
  changes in this fix. No release tags.

- nostrc-njhir: vaultctl PATCH 0.3.0 -> 0.3.1 removes transfer-full event-ID
  leaks in state insertion/deduplication, AUTH/publish/exact-ID recovery and
  share/fold output by using the existing caller-buffer canonical-ID API.
  Query filters use new/free for final disposal rather than clear/reinitialize.
  Canonical IDs, wire/state formats and CLI output structure are unchanged.
  All 15 getter call sites in vaultctl were checked; libvault has none and
  has no shipped changes (no bump). Existing real CLI fixture coverage gains
  repeated-fold replay assertions; no release tags or other component bumps.

- nostrc-5xg38: libporthome PATCH 0.5.0 -> 0.5.1 includes the current
  partially decoded manifest entry in error cleanup. All strict CBOR/schema
  rejection rules and wire/API contracts remain unchanged. Existing homed
  manifest tests add v1/v2 truncation cleanup coverage; nostr-homed has test-only
  changes (no bump). No release tags or other component bumps.

- nostrc-1bp5s: gnostr MINOR 0.1.1 -> 0.2.0 replaces the retired MLS media
  format with encrypted-media-v2. This is an incompatible pre-1.0 wire-format
  correction: legacy imeta tags are rejected, not silently decrypted; v2 tags
  carry both hashes, hex nonce, media type and filename, with source epoch from
  the carrying message. The plugin-internal download/parser boundary now takes
  the complete reference. UI and GnBlossomClient transport remain unchanged.
  libmarmot, marmot-gobject and nostr-gobject are unchanged (no bump); tests are
  not shipped components (no bump). No release tags or release-column changes.

- nostrc-er4fz.9: gnostr PATCH 0.1.0 -> 0.1.1 replaces duplicated Blossom
  HTTP/auth with GnBlossomClient and nips/bud02, retaining app signer/UI and
  fallback policy. nostr-gobject MINOR 2.4.0 -> 2.5.0 adds bounded public list
  and externally signed delete GTask APIs. libblossom MINOR 0.2.1 -> 0.3.0
  adds verified externally signed deletion; existing APIs remain compatible.
  BUD-02 and libmarmot are unchanged consumers (no bump); selection/tests are
  not shipped components (no bump). No release tags or release-column changes.

- nostrc-k1zq6: libblossom PATCH 0.2.0 -> 0.2.1 fixes ownership of canonical
  event IDs returned by the signer validation path, including authenticated GET
  and PUT. No public API or wire change. The existing transport CTest gains an
  isolated authenticated GET child with Linux LSan enabled. The two-npub harness
  removes the diagnostic leak-check bypass; nostr-homed remains 0.5.0 (test-only
  change). No release tags or other component bumps.

- nostrc-hl30i.10 runtime assembly: nostr-homed's unreleased 0.5.0 MINOR
  also covers the actual vault reconciler, encrypted local session/generation
  journal, retention-budget configuration, conflict status extension and
  generation-bound FUSE byte reader. The existing namespace snapshot format
  is unchanged. Private-service FUSE lazy loading is explicitly unsupported;
  no signing custody or authd/PAM/NSS dependency is added. Meson remains
  metadata-only for syncd/FUSE. Empty-path/conflict sorting corrections needed
  by empty-vault assembly are included in libvault's same unreleased 0.5.0
  checkpoint functionality; no new API/wire
  change or extra bump. No other independently shipped component changes;
  tests/selection, CI and lab harness edits have no independent version bump.
  Authoritative CMake/Meson/manifest versions remain aligned; no release tags.

- nostrc-hl30i.10 source configuration: nostr-homed's existing unreleased
  0.5.0 MINOR decision also covers the strict vaults[] configuration and
  additive legacy-pusher source-exclusion callback. The 0.x push-config struct
  grows, so binary consumers must rebuild. Both capture and full saved-state
  manifest reconstruction honor it. No additional component bump;
  libvault/libporthome APIs and formats are unchanged in this step. This does
  not claim completed network reconciliation or two-account acceptance.

- nostrc-hl30i.10 filesystem assembly: nostr-homed MINOR 0.4.0 -> 0.5.0
  adds the opt-in CMake vault assembly boundary and SDK-backed filesystem helpers.
  CMake/Meson version metadata agree; Meson still does not build syncd/FUSE.
  libvault's new addressed chunk reader is covered by SV-10's existing 0.5.0
  MINOR decision. Other components have no additional shipped changes here.
  This is preparatory filesystem work, not a claim of completed daemon wiring
  or two-account service acceptance. No release tags.

- nostrc-hl30i.10 checkpoint fold: libvault MINOR 0.4.0 -> 0.5.0 adds the
  explicitly owner-anchored current-head fold and transitive parent coverage.
  Strict signed-history fold stays unchanged; no new wire event or trust source.
  vaultctl MINOR 0.2.0 -> 0.3.0 consumes checkpoint discovery and inherits coverage
  in administrative successors. libporthome stays 0.5.0; no codec/ABI change here.
  Other components have no owned shipped changes. No release tags.

- nostrc-hl30i.10 (SV-10 prerequisite): libporthome MINOR 0.4.0 -> 0.5.0
  completes the unreleased dir_node v2 encoding in place with required safe
  plaintext basenames inside sealed entries and true plaintext lengths in each
  chunk descriptor. Strict decode rejects the incomplete earlier v2 maps; PCS
  v1/flat-manifest decoding remains unchanged. Public entry/chunk layouts change.
  libvault MINOR 0.3.0 -> 0.4.0 removes the redundant tree name/length callbacks
  and reseal-item length; rekey/check/reseal read authenticated manifest fields.
  This is an intentional 0.x source/ABI and unreleased-v2 format change approved
  by the maintainer; there are no published v2 clients/data to preserve.
  vaultctl MINOR 0.1.0 -> 0.2.0 consumes the completed format and removes basename
  and chunk-length sidecars from import/revoke/checking. Private state embedding
  the old incomplete dir_nodes is not compatible. No bumps for libblossom,
  libnostr/nips, libhanami, libvault-marmot or Rust bindings (no owned shipped
  artifact changes), nor nostr-gobject (fixture-only changes). No release tags.

- nostrc-er4fz.7 (R6): porthome-sys and vault-sys start at 0.1.0 for new,
  experimental raw Rust APIs generated from installed C headers by bindgen.
  The vault-cli consumer is a non-published example (Cargo package 0.1.0), not
  an independently released CLI. No bump to libporthome, libvault or their C
  dependencies: their shipped sources, headers and build contracts are unchanged.
  CI/selection changes are internal and do not require a component bump.

- nostrc-hl30i.7 (SV-7): libvault-marmot initial 0.1.0 adds the optional
  Layer-5 `nostrc::vault-marmot` adapter, exporter-seed helper, kind-445 grant
  carrier and lookup-result-based preference helper. libmarmot MINOR 0.12.0 ->
  0.13.0 adds only the public, current-epoch RFC 9420 MLS-Exporter API required
  by this adapter; existing APIs and wire/storage behavior are unchanged.
  CMake and Meson agree. libvault remains 0.2.0, libporthome remains 0.4.0,
  and all other components need no bump: no owned shipped changes to them.
  Aggregate CMake/boundary/selection registration is build/test wiring for the
  new component, not a release or a change to libvault's dependency closure.

- nostrc-hl30i.5 (SV-5/R5): new Layer-7 vaultctl starts at 0.1.0 with
  share/grant/revoke/fold/fsck, private explicit state, ACK-aware pool/NIP-42
  relay I/O and addressed libblossom transfers. libvault MINOR 0.2.0 -> 0.3.0
  adds `<vault/tree.h>` for verified manifest enumeration/fetch, recursive
  rekey, member addition, budgeted reseal and exact-epoch reachable checking.
  Existing `vault.h` and NIP-59 carrier APIs remain unchanged. libporthome
  stays 0.4.0, libblossom 0.2.0 and libnostr/nips unchanged: consumers only,
  no changed shipped artifacts in those components. Selection changes are
  test-only, with no separate version bump. No release tag is published.

- nostrc-hl30i.4 (SV-4): libvault MINOR 0.1.0 -> 0.2.0 adds the NIP-59
  grant carrier through a separate `<vault/nip59.h>`; existing `vault.h`,
  structs and callbacks are unchanged. The installed private link closure now
  includes nip59. nip59 starts at 0.1.0 for its new installed static archive,
  version header and .pc contract; the existing OBJECT target and C APIs are
  unchanged. Its archive reuses the same objects (no copied implementation);
  unwrap temporary plaintext is now wiped on success and rejection paths.
  libporthome remains 0.4.0 and all other component versions remain unchanged.

- nostrc-hl30i.6 (SV-6): nostr-gobject MINOR 2.3.0 -> 2.4.0 adds the
  GnVault GTask adapter for grant sharing/acceptance, fold, revoke proposals
  and budgeted re-seal execution, with libvault as a required public dependency.
  Native libvault inputs stay caller-owned; boxed secret-bearing results and
  GLib fold/progress results add no policy. No libvault, libporthome, application,
  storage or wire-format change; other components retain their versions.

- nostrc-hl30i.8 (SV-8/R7): libhanami 0.3.1 -> 0.4.0 MINOR for sealed
  ODB/private ref-state, ring-aware clone, writer-branch import, and explicit
  irreversible privacy lift. The extra `hanami_repo_open` ring argument is
  source/ABI incompatible for this 0.x component;
  existing source callers must pass NULL for raw mode and rebuild. Runtime
  version now consumes the same CMake authority as the installed artifact.
  libporthome remains 0.4.0 (no bump: existing public primitives consumed,
  no changes); libvault retains upstream 0.2.0 (no SV-8 changes). No release
  tag is published.

- nostrc-hl30i.3 (SV-3/R5): new Layer-5 libvault starts at 0.1.0 with
  owned rings/epoch changes, atomic revoke proposals, budgeted lazy/eager
  re-seal tasks, authenticated snapshot/fold, grant rumor and self-list codecs,
  VSP classification and the carrier callback interface. No GLib/libmarmot,
  NIP-59 transport or vaultctl. libporthome MINOR 0.3.0 -> 0.4.0 adds the
  optional root head key_override required by §6.4. This extends the 0.x head
  struct ABI (recompile consumers) and wire schema; older head bodies still
  decode. Seal/open require the override to equal the NEW selected node key,
  never exposing it via an old-key head. Aggregate package-dispatch/selection
  integration has no independently versioned component; libblossom 0.2.0,
  libhanami 0.3.1 and all other component APIs/artifacts remain unchanged.

- nostrc-hl30i.2 (SV-2): libporthome MINOR 0.2.1 -> 0.3.0 for additive
  shared-vault dir_node canonical-CBOR and NIP-44 head/body/event codec APIs.
  Legacy flat manifest schemas 1/2 and v1 pointer paths are unchanged; the
  shared-vault dir_node uses a distinct API and PCS v2 sealing. Existing
  dependencies suffice; libhanami 0.3.1, libblossom 0.2.0 and all other
  components retain their versions. No fold, grants or writer policy added.

- nostrc-kehos: libporthome PATCH 0.2.0 -> 0.2.1 for bounded hex64 input
  validation before paired-nibble access, fixing out-of-bounds reads on short
  strings. Valid decoding and the public API/wire formats are unchanged.
  Regression tests are test-only; no other component changes or version bumps.

- nostrc-hl30i.1 (SV-1): libporthome MINOR 0.1.0 -> 0.2.0 for additive
  PCS v2 cryptree/epoch sealing, head/name keys, bucket padding and pure
  content-defined chunking APIs. PCS v1 APIs and bytes remain compatible;
  explicit v1/v2 decoders reject the other wire version. NIP-44 exposes its
  existing bucket-length function through a public header; it has no declared
  component version. No new dependency or other component version change.

- nostrc-er4fz.4 (R3): new libporthome starts at 0.1.0. Portable crypto,
  canonical CBOR, manifest/name and wrapkey APIs move to `<porthome/*.h>`
  and `porthome_*` symbols; `porthome/compat-nh.h` provides one-release
  source compatibility, not binary aliases. PCS v1 and manifest v1/v2
  bytes are unchanged; PCS v2 sealing/chunking remains SV-1 work.
  nostr-homed takes MINOR 0.3.0 -> 0.4.0 for the 0.x build/API extraction:
  consumers must link `nostrc::porthome`; its filesystem/service assembly
  stays in homed. libhanami takes MINOR 0.2.0 -> 0.3.0 for the additive
  storage-agnostic index view and the changed entry ABI (`chunk_key_id`).
  SQLite persistence and Git hash helpers stay in hanami per the owner's
  R3 clarification; legacy SQLite rows migrate with key id zero.
  nostr-seal takes PATCH 0.1.0 -> 0.1.1 for linking the promoted package
  instead of compiling the removed sibling source; nsealed v1 is unchanged.
  NIP-44's core archive is now installed for static consumers of its public
  KDF header (packaging correction); nip44 has no declared component version,
  so none is invented. libblossom keeps unreleased 0.1.0: its package-config
  dispatcher is shared with libporthome to prevent colliding installed configs
  (packaging correction folded into the initial release); its C API is unchanged.
  bud02 has no change or bump. libjson's delayed core-link registration preserves
  its existing static/shared policy and shipped ABI: no version change.
  Selection/test-only changes need no version. Release columns do not change.

- nostrc-er4fz.6 (R4 nostr-share): no additional bump to unreleased 0.1.0.
  The internal upload implementation consumes GnBlossomClient; the synchronous
  CLI/dialog engine, MIME/URL fallback, throwaway-first private upload and
  explicit account fallback policy remain unchanged. Removing ns-blossom and
  changing the build dependency is PATCH-class, folded into the existing
  unreleased base. The Git path still uses libhanami. No storage/wire change.

- nostrc-er4fz.6 (R4 Groundhog): no additional bump to unreleased 0.12.0.
  The internal media transport now uses GnBlossomClient; signing consent,
  keyed/ephemeral auth, media addressing and UI errors stay app-owned.
  Network mode, desktop proxy/Tor routing, local-network revocation and caller
  cancellation are preserved. Build dependency migration is PATCH-class,
  folded into this unreleased base; no new user-facing feature or wire format.
  Review follow-up: BUD-02 constructs and validates auth; the server tag now
  contains the normalized server URL rather than a bare host (protocol bug fix).
  Exact signer-response binding and public-only server/consent policy remain
  app-owned. This PATCH-class correction is folded into the same unreleased
  Groundhog base. nips/bud02 stays 0.1.0 (no bump): its existing public API
  already supports the needed expiration and server tag; no library change.

- nostrc-er4fz.6 (R4 library API): nostr-gobject MINOR 2.3.0 adds
  GnBlossomClient's GTask upload/download API and annotated GIR surface.
  libblossom MINOR 0.2.0 adds explicit route/cancellation policy, verified
  pre-signed raw uploads and bounded/hash-verified URL downloads. The extended
  options struct is a 0.x ABI change: rebuild callers. Default transport stays
  direct; proxy callers must supply an authoritative route. Private TLS mode
  requires OpenSSL-backed curl and fails closed on unsupported backends.
  No release columns or tags change.

- nostrc-er4fz.3 (R2): new libblossom starts at 0.1.0. libhanami's
  MINOR-class 0.x ABI/build extraction folds into its still-unreleased 0.2.0
  from R1 (no second increment). The old Blossom client/shim/capability
  headers and hanami_* aliases are removed outright; callers use
  <blossom/*.h> and blossom_* directly. Exported Blossom symbols now
  belong to libblossom. Rebuild consumers and
  link `nostrc::blossom` / `blossom.pc`. nostr-homed takes MINOR 0.3.0,
  superseding its unreleased 0.2.2 patch: the obsolete `nostr_blossom.h`
  file API and kind-27235 upload path are removed; the porthome adapter uses
  neutral Blossom types without a transitive libgit2 include. BUD-02 only,
  probe-selected shimming (retired shim environment override), HTTPS/SSRF
  and bounded/hash-verified bodies now apply to every migrated consumer.
  nostr-share: no additional bump for the mechanical direct-libblossom
  source/build migration; its Git path still uses libhanami. R4 owns the
  later GnBlossomClient migration. No release tags or latest-release
  columns change.

- nostrc-2age4: bud02's pkg-config dependency name is corrected from
  libnostr to the installed nostr.pc name. Packaging correction folded
  into the still-unreleased initial 0.1.0; no public codec change or
  additional version increment.

- nostrc-er4fz.2 (R1): libhanami 0.1.0 -> 0.2.0 (MINOR for a breaking
  0.x public API/build change). BUD-02 auth moves to `nips/bud02`, with
  `<nostr/bud02/auth.h>`, `nostr_bud02_*` symbols and `NOSTR_BUD02_*`
  constants replacing the removed `<hanami/hanami-bud02-auth.h>` and
  `hanami_bud02_*`/`HANAMI_BUD02_*` API. Consumers must include/link bud02;
  hanami's CMake and pkg-config dependencies propagate it. No compatibility
  shim is retained. bud02 starts at 0.1.0; codec behavior and wire format
  are unchanged. nostr-homed needs no bump: no shipped source/API change
  (its integration publisher uses the hanami client, not the auth codec).
  Test moves require no separate version. No release tags are published.

- nostrc-er4fz.1 (package boundaries R0): NIP-44 adds public HKDF/HMAC
  wrappers and an installed `<nostr/nip44/kdf.h>` while retaining existing
  symbols. This is additive public functionality (MINOR-class), but nip44
  has no independently declared version in this manifest or its CMake project;
  no version source is invented here. nostr-homed only switches private calls
  to that header, with unchanged API and wire/storage formats: no bump from
  unreleased 0.2.2. Boundary tooling, CI and tests need no component bump.

- nostrc-vqu69: relayd retains NIP-01 subscriptions after EOSE and fans out
  newly committed matching events, with per-subscriber AUTH/VSP-01 enforcement
  and bounded service-thread send buffering. PATCH-class shipped protocol bug
  correction; relayd remains unversioned, with no authoritative numeric source
  to bump. nostr-homed changes only its SV-10 integration harness (live owner
  fold instead of explicit catch-up): no shipped artifact change, no bump.

- nostrc-hrfis: relayd fails closed on NIP-42 challenge RNG failure using
  OpenSSL RAND_bytes. PATCH-class security correction; relayd is unversioned
  (no authoritative component version source), so no numeric bump is invented.

- nostrc-hl30i.9 (SV-9): relayd adds opt-in VSP-01 service allowlist configuration,
  protected-kind REQ/COUNT/EVENT authorization and NIP-11 vault/auth markers,
  plus NIP-42 validation and correlated OK replies. This is MINOR-class additive
  daemon configuration/wire functionality, but relayd remains unversioned
  (`apps/relayd/CMakeLists.txt` declares no VERSION or authoritative component
  version source), so no numeric bump is possible or invented. Its NIP-11
  `version` identity field is operator metadata, not component versioning.
  lab-blossom packaging is likewise unversioned; the reference upstream image
  moves from the unavailable v1.0.0 tag to digest-pinned 6.4.1 with matching
  schema; the permissive porthome demo remains the default, with private ingress
  in an explicit VSP-01 Compose override. Both modes retain the 8 MiB upload cap.
  The opt-in correction changes no versioned artifact. Tests/docs require no
  independent bump. No versioned library API/ABI or release columns change.

- nostrc-0cfsg.36.31: the account UI no longer passes an announcement to
  GTK's fallback test accessibility context (used when no AT-SPI bus is
  reachable), whose missing announce() made `groundhog --smoke` crash.
  PATCH-class Groundhog bug fix folded into unreleased 0.12.0; no further
  bump, public API, storage, configuration or wire-format change. Test
  diagnostics require no bump; other components and release columns unchanged.

- nostrc-0cfsg.36.30: the NIP-46 credential store obtains libsecret's shared
  default Secret Service on the thread that starts each operation, before its
  worker thread, so libsecret 0.21.4 no longer reports "Global default
  SecretService instance out of sync with the watch for its DBus name" when no
  Secret Service runs. PATCH-class Groundhog bug fix folded into unreleased
  0.12.0; no further bump. The changed backend table is private
  (`gh-nip46-credentials-private.h`); no installed API, storage, configuration
  or wire-format change, and the default proxy/session stays shared with
  GhStoreKey. Tests require no separate bump; other components and release
  columns unchanged.

- nostrc-2omeg: make approval expiry/worker-queue regression ordering
  deterministic with a private, test-build-only permission wall clock. No bump:
  test instrumentation and test-only changes; production authorization still
  uses real time, with unchanged expiry boundaries, APIs and storage/wire formats.
  nip55l remains unreleased 0.7.0; all version sources and release columns unchanged.

- nostrc-7qnod: release message-menu keyboard focus on dismissal so GTK 4.14
  cannot retain an unrealized popover for a delayed tooltip after row teardown.
  PATCH-class Groundhog bug fix folded into unreleased 0.12.0; no further bump,
  new feature, public API, storage, configuration, or wire-format change.
  Regression tests require no separate bump; other components and release
  columns unchanged.

- nostrc-0wggt: Groundhog attachment drag-and-drop routing and feedback fix
  (one target across the conversation and entry), including the macOS Finder
  follow-up: defer the GTK value read until drop so it runs in the native drop
  handler's main context, and keep attachment loading on the application
  context; add diagnostic logging and a non-installed drop probe.
  PATCH-class fix folded into
  the unreleased 0.12.0 feature wave (0.12.0-alpha7 is the feature freeze);
  no further bump. No installed API, storage, configuration, or wire-format
  change. Other components: no bump. Release columns unchanged.

Decisions for components affected by another component's change (AGENTS.md,
"Updating versions", step 5).

| Change | Component | Declared | Decision |
| --- | --- | --- | --- |
| nostrc-vdv6f: compile the publish-disabled fallback with strict warnings; test unavailable API/CLI behavior. | nostr-seal | 0.1.2 | PATCH 0.1.1 -> 0.1.2: backward-compatible optional-build correction; publishing remains unavailable with a clear error. No API or nsealed v1 format change. Test-only changes need no separate bump; release columns unchanged. |
| nostrc-vdv6f: repair the enabled publish consumer left behind by nostrc-er4fz.6 (R4). | nostr-seal; nostr-gobject; bud02 | 0.1.2; 2.3.0; 0.1.0 | PATCH-class nostr-seal build/runtime correction folded into the same unreleased 0.1.2: consume existing GnBlossomClient transport and BUD-02 auth APIs. Account signing, HTTPS-only production policy, URL fallback and nsealed v1 remain unchanged. Only private static-core test seams are added; no installed API change. nostr-gobject and bud02 are unchanged consumers' dependencies and need no bump; release columns unchanged. |
| nostrc-0cfsg.34: the existing Marmot version-header configure output gains a direct fresh-generation witness; exact Groundhog bundle/default-consumer ownership. | libmarmot; other components | unchanged | No bump: the existing configure producer, version/configuration values, generated header bytes and target/link sets are unchanged. The witness is engine-only metadata; exact resource/header consumer ownership is selection metadata, not an additional shipped build repair. The separately recorded Groundhog GResource dependency correction remains PATCH-class. |
| nostrc-0cfsg.34: source-bound witnesses for nine existing root-generated headers; exact MDK-vector/async-storage/MLS input ownership. | libnostr; GNostr; Grotto; nostr-gtk | 1.1.3; 0.1.0; 0.1.0; 1.2.0 | GNostr's unconditional constant COPYONLY producer is a PATCH-class incremental build correction, folded into the intended unreleased final 0.1.0 (only 0.1.0-preview is tagged). It restores a fresh witness on reconfigure and replaces stale generated configuration; equal bytes retain their mtime. Other witness/template extractions preserve generated bytes for identical version/Git/configuration/XML inputs and target/link sets, with no additional bump for libnostr/Grotto/nostr-gtk. The private nostrdb adapter consumes its caller's one configured output; the existing two-argument helper path remains byte/compile compatible. No vendor/gitlink, authoritative version-source or release-column change. Selection metadata/tests alone are internal. The separate Groundhog resource-dependency correction below remains PATCH-class. |
| nostrc-0cfsg.34: declare actual Groundhog resource dependencies and source-bound configure outputs; preserve generated autostart header bytes. | Groundhog | 0.12.0 | PATCH-class build-correctness repair folded into existing unreleased 0.12.0; no extra bump, public API/configuration/protocol change, or release-column update. Selection-only ownership/provenance tests require no bump. |
| Visible pre-release label (GROUNDHOG_PRERELEASE): About and --version show 0.12.0-alpha8; packaging-version test and release-tag guard. Groundhog 0.12.0 alpha 8 packaging bump. | Groundhog | 0.12.0 | No semantic bump: the pre-release label is part of the unreleased 0.12.0 series (alpha 8 tag groundhog-v0.12.0-alpha8); project() VERSION stays 0.12.0. Other components unchanged. |
| G15 macOS contract regressions (nostrc-m92my): browser host carries each origin through ForApp; Groundhog uses a named claim and detects ForApp before effects; ephemeral room-flow and read-isolation regressions. | nostr-signer-webext-host; Groundhog; Grotto (Preview) | 0.2.0; 0.12.0; 0.1.0 | PATCH-class caller/approval compatibility fixes folded into existing unreleased versions; no further increment. Native host requires origin-taking signer methods rather than borrowing anonymous host-wide authority. Groundhog retains older-signer compatibility through pre-call introspection, without retrying effects. No new API/storage format, release tag or authoritative version-source change. nip55l's additive named-context crypto whitelist and capability annotation are MINOR-class, folded into unreleased 0.7.0 (original G15 removal call-out still applies); no version-source change. Tests/docs alone require no bump; nostr-seal unchanged by this follow-up. |
| G15 independent-review follow-up: literal flow/default precedence, saved-preset failure outcome, covered-request-only routine trust, shared flow deadline display and RPM decryption prose. | nip55l; Grotto (Preview); nostr-seal | 0.7.0; 0.1.0; 0.1.0 | Backward-compatible contract/UX/packaging corrections folded into the same unreleased versions. The additive Control1 partial-outcome error and snapshot capability remain in the unreleased Grotto 0.1.0 surface; no second increment. Original MINOR-class nip55l removal call-out below remains applicable. Review/tests/docs elsewhere: no bump; authoritative sources and release columns unchanged. |
| G15 permission model correction (nostrc-u6v55.17): remove conversation-key D-Bus and C exports; migrate dormant grants before honouring reusable consent; version routine presets and Control1 decisions. | nip55l | 0.7.0 | **MINOR-class breaking 0.x change folded into the existing untagged 0.7.0.** No nip55l release tags exist in this checkout; 0.3.0–0.7.0 were never published. Release-note call-out: NIP44DeriveConversationKey (and any ForApp variant), the C conversation-key export and nip44_conversation_key permission are removed; use nip44_encrypt/nip44_decrypt. Saved dormant allows require explicit policy review; existing Full retains its previous ceiling until explicitly upgraded. Sources and release columns remain unchanged. |
| G15 review vocabulary, until-revoked default, scoped AUTH, effectiveness and pending retirement; nostr-seal uses only the existing binary-safe NIP44Decrypt stanza lane. | Grotto (Preview); nostr-seal | 0.1.0; 0.1.0 | Fold into the unreleased previews. No second version increment; nsealed v1 bytes and decryption compatibility are unchanged. Test/documentation-only changes elsewhere: no bump. |
| G14 HIG terminology (nostrc-u6v55.16): Preferences navigation/menu/desktop copy, Ctrl+, accelerator, header capitalisation, regenerated UI/catalogues/screenshots, and documented `--preferences` with hidden `--settings` compatibility alias. | Grotto (Preview) | 0.1.0 | Additive CLI spelling is MINOR-class; text/packaging corrections are PATCH-class. Fold into initial unreleased 0.1.0 per owner direction; no further bump. Existing CLI alias, internal identifiers, GSettings keys, D-Bus names, layout and signing policy retained. Version sources and release columns unchanged. Tests/docs alone need no bump; Shell indicator copy unchanged (no configuration label), extension and other components unchanged (no bump). |
| Windows bunker link repair (nostrc-howpz): exclude the unused daemon-only bunker/gate from both GUI build systems, require actual gate/socket targets for the daemon and its installed services, and refresh the icon cache only after installation. | Grotto (Preview) | 0.1.0 | PATCH-class build/packaging correction folded into initial unreleased 0.1.0 per owner direction; version sources and release columns unchanged. No policy stubs or protocol/runtime changes. nip55l and other components unchanged (no bump). The GUI has no bunker host today; transport-independent gate lifecycle, approval instance ownership, caller-trust separation and Windows in-process integration are explicitly deferred to feature nostrc-2ig3s, not claimed implemented. |
| Allow local network (nostrc-ft99r): default-off live Network preference for public-only web content and Blossom requests. | Groundhog | 0.12.0 | MINOR-class additive configuration capability folded into the unreleased 0.12.0 feature wave; no further bump. Defaults, relay policy, Tor and NIP-05 unchanged. Tests/docs require no separate bump; other components and release columns unchanged. |
| nostrc-fbn01: correct synchronous NDB ingest success semantics and wait for exact-ID commit visibility. | nostr-gobject; gnostr | 2.2.2; 0.1.0 | PATCH-class backward-compatible bug fix folded into unreleased nostr-gobject 2.2.2; no additional bump or signature change. gnostr changes are regression tests only, no bump. Release columns unchanged. |
| G13 independent-review remediation (nostrc-u6v55.13, F1–F3): invalidate displayed counts while refreshing, coalesce newer signals, lossless owner-scoped uint64 revision watermarks, GUI-only non-starting Quit approval UI menu action. | Nostr Shell extension | 0.5.0 | PATCH-class status accuracy/ordering corrections and completion of the planned Quit menu functionality folded into unreleased 0.5.0; no further bump. The G13 wave retains its single MINOR bump from 0.4.0 per owner correction and AGENTS.md's one-bump-per-component-per-change policy. Metadata and manifest agree; release columns unchanged. Existing Grotto quit action reused without GUI/daemon changes (Grotto remains unreleased 0.1.0, no new bump); review artifact/tests/docs require no separate bump; all other components unchanged. |
| G13 Shell signer indicator (nostrc-u6v55.13): coarse Control1 status, pending badge, GUI-only review/resume actions, pause kill switch, Shell-name suppression and shared symbolic glyph; optional Debian recommendation. | Nostr Shell extension; Grotto (Preview) | 0.5.0; 0.1.0 | MINOR bump of extension 0.4.0 → 0.5.0 for additive user functionality and declared Shell 49/50 compatibility (live 46/50 matrix remains G12 acceptance). Grotto packaging correction is PATCH-class, folded into initial unreleased 0.1.0 per owner direction; no daemon/API/source version change. Tests/docs require no separate bump; all other components unchanged. Release columns unchanged. |
| G11 independent security review remediation (nostrc-u6v55.12): pause/revoke invalidate memory consent before durable work; first-arrival windows, per-operation/kind limits and bounded reuse tombstones; honest shared-budget/UID-only-bus documentation. | Grotto (Preview), nip55l, Groundhog | 0.1.0, 0.7.0, 0.12.0 | PATCH-class pre-release security/UX fixes folded into unreleased Grotto 0.1.0 and nip55l 0.7.0. Groundhog production code unchanged in remediation (integration-only coverage: no further bump; prior PATCH fold into unreleased 0.12.0 stands). Internal evaluator signature only; no installed API, wire signature or persisted schema change. Review artifact/docs/tests alone: no bump. Authoritative sources, release columns and tags unchanged. |
| MLS left-group regressions (nostrc-vsrnf, nostrc-jitfg, nostrc-49tse): gate reaction controls on membership, resume sealed polls/votes, and stop ended-group pending chat. | Groundhog | 0.12.0 | PATCH-class bug fixes folded into the existing 0.12.0 prerelease feature-freeze wave. No new feature, installed API, storage or wire-format change; no additional version-source bump. Release columns unchanged. Tests alone require no bump; other components unchanged. |
| G11 room-send context and legacy/context-service feature detection (nostrc-u6v55.12, nostrc-mweu). | Groundhog | 0.12.0 | PATCH-class approval-UX bug fix folded into the unreleased 0.12.0 wave per owner decision; existing alpha tags remain unchanged. No additional source bump or release-tag change. |
| G11 explicit unchecked encryption/seal choices and visible-selection-only batch decisions. | Grotto (Preview) | 0.1.0 | PATCH-class internal review UX folded into unreleased 0.1.0. No additional source bump, public GUI ABI or release-tag change. |
| G12 native packaging/metadata correction (nostrc-u6v55.14): single GUI+daemon deb, canonical RPM/Arch/Nix assets and floors (including removal of the dangling TCP overlay export), experimental sandbox gates, real-template screenshots, consistent Preview/About/daemon build version. | Grotto (Preview) | 0.1.0 | PATCH-class packaging/build/copy correction folded into initial unreleased 0.1.0, per owner instruction; no additional bump or tag. About/daemon consume GROTTO_VERSION (Meson project version for GUI) instead of duplicate literals. Native Nix daemon alias replaces the nonfunctional 0.0.0 outputs; no supported TCP-only artifact promised. Latest release/Release tag unchanged. |
| G12 native release build blocker (nostrc-u6v55.14.2): equivalent GLib comparison of the already-validated review decision avoids GCC 13 Fortify string-compare diagnostics under the distro's hardened Release build. | nip55l | 0.7.0 | PATCH-class build correction folded into unreleased, untagged 0.7.0; no further bump. Two comparisons only; no permission/validation semantics, public API/ABI, wire or storage change. Original warning/hardening flags retained, no suppression. |
| G12 sanitizer fixture/runtime seams (nostrc-u6v55.14.3/.4): correct controller GVariant ownership and private D-Bus fixture teardown, keep GTK test accessibility contexts active, instrument private unmodified GLib/nsync only for TSan. | Grotto / nip55l / other components | unchanged | No bump: test fixtures and CI-only instrumentation, no shipped runtime/API/ABI/wire/storage change. Required local LSan selections now pass with leak detection and six source-proven third-party function exceptions, restricted to two GUI tests; upstream nostrc-ydtdf/ojtu3 remain open. Application/fixture leak counterfactuals still fail. Core TSan remains open/advisory under the explicit owner decision, not a met promotion gate. No library runtime/source patch; no bump for CI/tests/docs. |
| G12 CI, named baseline-quarantine evidence, release/migration/acceptance documentation and shared recipe dependency completion for the Grotto output. | Other components | unchanged | No bump for NIP-46, nostr-gobject, Groundhog, native host or Shell extension: no runtime/API/ABI/wire/storage changes. nip55l's separate build correction is assessed above. Shared desktop recipes add Grotto camera dependencies only; no new Groundhog artifact version or release tag. CI/tests/docs are internal. All manual desktop evidence remains NOT RUN; Preview removal is a separate owner decision. |
| G11 owner-approved bounded in-memory flow consent, flow_size context, and approver-only ApproveFlowRequest; ordinary grants still cannot bypass required-confirmation kinds. | nip55l | 0.7.0 | MINOR-class additive D-Bus capability folded into unreleased 0.7.0. Existing signatures and flow-less policy preserved; no persisted schema change or release-tag change. |
| G09 independent custody review remediation (nostrc-u6v55.10, F1–F7): typed/pending-safe removal, backup success gating, persistent exact-identity management warnings, wipe-owned GUI/variant/derivation/worker allocations, locked mnemonic read refusal, authoritative default reconciliation and retired CreateProfile generation. | Grotto (Preview), nip55l, libnostr, nostr-gobject | 0.1.0, 0.7.0, 1.1.3, 2.2.2 | MINOR-class additive Control1 RemoveIdentity plus deliberate pre-release security incompatibilities: legacy ClearKey always requires the new typed method; CreateProfile retains its wire signature only for typed NotSupported, with generation/storage deleted. Fold Grotto/nip55l into unreleased 0.1.0/0.7.0 per owner direction. PATCH-class secret erasure fixes fold into untagged/unreleased libnostr 1.1.3 and nostr-gobject 2.2.2; no ABI/signature/derivation-output change there. Local/origin exact release-tag checks remain empty; all authoritative version sources and release columns unchanged. Internal GUI/buffer headers have no installed API promise. Review artifact/tests/docs alone: no bump; other components unchanged. Dashboard obligations remain G10, not the G09 identity-model acceptance slice. Immutable third-party transport/rendering buffers are explicitly bounded rather than claimed erasable. |
| G09 import security (nostrc-u6v55.10): BIP-39 validation no longer prints a rejected token, which can be a private key pasted in the seed-word field; no-secret-in-stderr regression test. | libnostr | 1.1.3 | PATCH-class security fix folded into unreleased 1.1.3; no ABI/API or version-source change. |
| G09 identity/onboarding/backup (nostrc-u6v55.10): retained cancellable assistant contexts, durable-store truth, no unused creation password, real one-time MANAGEMENT self-test, daemon-only inventory and authenticated seed/NIP-49/raw backup, canonical-identity custody and additive mnemonic role; explicit SecretService lifetime in custody and the shared identity-store helper (schema/duplicate pruning unchanged); rotation keeps both keys and never rewrites clients/defaults/permissions. | Grotto (Preview), nip55l | 0.1.0, 0.7.0 | MINOR-class additive Control1/C APIs, capability flags and optional custody/metadata fields plus PATCH-class lifecycle/storage fixes fold into the initial unreleased Grotto 0.1.0 and unreleased nip55l 0.7.0, per owner direction. Local/origin Grotto release and nip55l 0.7.0 tag checks are empty; no further bump, authoritative versions and release columns unchanged. Legacy signer signatures remain; canonical new-key storage prevents duplicate local labels from replacing identities. The new mnemonic role is not enumerated as an identity; existing identities are not migrated or given invented seed words. GUI headers remain internal. Tests/docs require no separate bump; the libnostr security fix is assessed separately above. The shared helper has no independent manifest component or new API/schema; no other tracked component public surface changes (no further bump). |
| G08 independent-review remediation (nostrc-u6v55.9, H1/H2/M1–M5): pause-only action and confirmation-gated resume with daemon lock guard; daemon-owned logind lock/LockedHint observation; synchronous startup hold, explicit-denial-only portal mapping, service-mode portal login and durable removal marker; onboarding/identity activation reuse, consent-gated distinct native login from the installed template, change-only status, independent Shell watch, honest experimental-bundle policy and Preview metadata. | Grotto (Preview) | 0.1.0 | PATCH-class security/lifecycle corrections plus MINOR-class additive resume action, coarse Control1 status fields and durable configuration key folded into initial unreleased 0.1.0 per owner direction. Authoritative CMake/Meson versions and release columns unchanged. Internal daemon observer has no installed C API; nip55l and Gnostr runtime sources are unchanged (no bump), as are all other components. Review artifact and test-only coverage require no separate bump. |
| G08 background/desktop lifecycle (nostrc-u6v55.9): disclosed default background policy, cancellable Background portal v1/v2 registration and generic status, native/portal-exclusive login, settings migration v1, URI/desktop actions, windowless service, Shell-aware symbolic notifier, close/quit and opt-in screen-lock pause. | Grotto (Preview) | 0.1.0 | MINOR-class additive CLI/configuration/desktop functionality and PATCH-class lifecycle/packaging corrections folded into initial unreleased 0.1.0 per owner direction; authoritative CMake/Meson versions and release columns unchanged. Internal background/positive-lock/page/notifier helpers are not installed API; Gnostr's shared notifier defaults and behavior are unchanged (no bump). Tests, symbolic-icon asset and documentation are part of the same unreleased wave. G06 pairing remains its explicitly named integration seam, not a claim of completed pairing. All other components unchanged (no bump). |
| G06 independent-review remediation (nostrc-u6v55.7, F1–F10): scoped replies/acks, explicit enable-first pairing, durable pending-ack admission, canonical signable identity resolution, secret wiping, fail-closed relay-diff failure, offer retirement/usability invalidation and typed camera failure cleanup. | Grotto (Preview) | 0.1.0 | PATCH-class security/UX/lifecycle fixes and additive `clients.ini` v1 `pairing-pending-ack` status folded into unreleased 0.1.0 per owner direction. Old v1 records default the new optional field to false; pending records are not paired. Tests/review copy/docs require no bump. Sources and release columns unchanged. |
| G10 independent-review remediation (nostrc-u6v55.11, F1–F6): restore visible focus after stock-GTK transitions, visible Conflict refresh/retry retaining unsaved edits, exact-identity legacy-review resolution, gettext/plurals and Spanish accessibility fixtures, complete orphan UI/catalogue subtraction. | Grotto (Preview) | 0.1.0 | PATCH-class UX/accessibility/i18n/build corrections folded into initial unreleased 0.1.0 per owner direction. No public API, method signature, persisted schema, custody or permission-policy change; all authoritative versions and release columns unchanged. Review artifact and regressions alone require no bump. G11 batch/stepper and G13 extension unchanged; nip55l and all other components unchanged (no bump). |
| G10 Home / Activity / Connect / Settings (nostrc-u6v55.11): daemon-backed dashboard and client permission management, required-confirmation/retention Settings wiring, dormant production UI subtraction, GTK 4.14 / Adwaita 1.5 API ceiling and pinned Blueprint drift checks. | Grotto (Preview) | 0.1.0 | MINOR-class management functionality and pre-release navigation changes, plus PATCH-class inert-control/build corrections, folded into initial unreleased 0.1.0 per owner direction. Internal model/page APIs are not installed. Additive Control1 status fields do not change existing method signatures; no key, permission or pairing storage migration. Test/build-tool/docs changes alone need no bump. nip55l, NIP-46, nostr-gobject and all other components unchanged (no bump); authoritative versions and release columns unchanged. |
| G06 review: request replies carry their delivery relay, signer-initiated acknowledgements require explicit approved destinations, and optional publication completion distinguishes relay OK from enqueue. | NIP-46 client/provider | 0.1.0 | Additive completion API plus PATCH security fixes folded into unreleased 0.1.0. The unshipped G06 `connect_response` signature now requires scoped destinations and completion metadata; legacy pre-G06 client/server API signatures and behaviour retained. No release tag or source-version change. |
| G06 review F5: wipe the temporary secret-bearing bunker URI before freeing the core allocation. | nostr-gobject | 2.2.2 | PATCH-class security fix folded into the existing unreleased 2.2.2 wave per owner direction. No wrapper API/ABI change or further bump. nip55l and all other components unchanged by this remediation (no bump). |
| G06 pairing, camera scanning and live configuration (nostrc-u6v55.7): daemon-issued single-use offers, explicit account binding, client-URI review/secret response, per-client relay persistence, `bunker.ini` v1 and restart-free relay diffs; native Linux camera dependencies and appsink decoding. | Grotto (Preview) | 0.1.0 | MINOR-class new shipped UI/control/storage functionality and PATCH-class camera/packaging/security corrections folded into initial unreleased 0.1.0 per owner direction. Exact-version local/origin tag checks empty; source versions and release columns unchanged. Test-only work requires no bump. |
| G06 opt-in live relay diffs, delivery-relay metadata and queued signer-initiated connect response; legacy server/client entry points retained. | NIP-46 client/provider | 0.1.0 | MINOR-class additive C APIs folded into unreleased 0.1.0. No existing API or instance layout change; no source-version/release-column change. |
| G06 pairing review relay metadata and private gate handle snapshot helper. | nip55l | 0.7.0 | MINOR-class additive approval-summary field folded into unreleased 0.7.0; the private gate context has no installed ABI promise. Existing signing grants and method signatures unchanged. |
| G06 uses the existing request-aware wrapper and core-session accessor; no wrapper source/API change. | nostr-gobject | 2.2.2 | No additional bump. Retain the existing unreleased 2.2.2 wave; CMake/Meson and release columns unchanged. Other components unchanged (no bump). |
| G07 independent-review remediation (nostrc-u6v55.8, F1–F5): reachable pending group on the existing default page, notification-service availability updates, permitted notification names only, deadline cleanup independent of failed decisions/snapshots, terminal stale actions, and live navigation with frozen batch selections. | Grotto (Preview) | 0.1.0 | PATCH-class security/lifecycle/UX-contract fixes folded into initial unreleased 0.1.0 per owner direction; version sources and release columns unchanged. Application constructor and page-hosting helpers are internal, not installed API. Independent review artifact and tests are no-bump work. nip55l producer is unchanged by this remediation (no bump); conditional AUTH-path policy is tracked separately in nostrc-z6ps9, not claimed fixed. All other components unchanged. |
| G07 approval controller and compact review (nostrc-u6v55.8): notification-first, owner-scoped pending model/reconciliation, fixed daemon identity, scoped Remember, Not now, explicit flow selection and separate Control1 trust changes; GUI sessions and import/retry approval fallback removed. Required previews fail closed when daemon metadata is incomplete. | Grotto (Preview) | 0.1.0 | MINOR-class new shipped UI capability plus PATCH-class lifecycle/security fixes folded into initial unreleased 0.1.0 per plan §8 and owner direction. Local/origin `grotto-v*` tag checks are empty; no further bump and release columns unchanged. Controller/dialog headers are internal, not installed public API. nip55l's supporting additive summary contract is recorded separately below; all other components unchanged (no bump). Complete readable AUTH/deletion/repost/reaction/private-message reviews are exercised with a real daemon. |
| G07 sanitized approval summaries (nostrc-u6v55.8.1): additive `event_summary` public content, exact AUTH relay, deletion count, repost/reaction target/type/value, encrypted-message recipient and structured tag counts; unknown/private payloads redacted. | nip55l | 0.7.0 | MINOR-class backward-compatible wire functionality folded into unreleased 0.7.0 per owner direction. Existing signatures and fields remain; no further bump, authoritative version and release columns unchanged. Producer contract and real-daemon Grotto integration tests cover readable previews and redaction. |
| G05 independent-review remediation (nostrc-u6v55.6, R1–R4): exact pinned-scope re-evaluation before cached success delivery, rejected-envelope-independent bounded RPC recovery, multiplicity/signature/cancellation assertions and final transport-secret non-elidable wipe. | Grotto (Preview), NIP-46 client/provider, libnostr | 0.1.0, 0.1.0, 1.1.3 | PATCH-class security fixes fold into unreleased Grotto/NIP-46 0.1.0; MINOR-class additive opt-in bounded recovery setters fold into the existing unreleased libnostr 1.1.3 wave. Default legacy cursor behavior and exposed struct layouts unchanged. Local/origin exact-version tag checks empty; source versions/release columns unchanged. nostr-gobject 2.2.2 and nip55l 0.7.0 have no new source changes (no bump); their inherited fixes remain in the same unreleased wave. Other components and review/test-only artifacts: no bump. No G06 pairing or G07 GUI change. |
| Groundhog sanitizer gate repair (nostrc-ktmht): the groundhog-sanitizers set check (workflow and `scripts/linux-gate.sh`) requires no listed test missing instead of exact equality, since ctest also selects the isolation fixture setups; the leak it had hidden since 6715a07cd is fixed: `gh-dm-inbox.c` frees the duplicated wrap-id key when a deferred job is stolen into the account carry. | groundhog | 0.12.0 | No further bump: PATCH-class leak fix folded into unreleased 0.12.0 (only `-alpha` prerelease tags exist); CI/gate scripts are not shipped (no bump). Other components unchanged. |
| G05 request-aware async NIP-46 (nostrc-u6v55.6): opt-in immutable authenticated requests, deferred once-only responses, explicit transport-key pair/stop and relay lifecycle; all built-in account/ACL paths bypassed only when installed. | NIP-46 client/provider | 0.1.0 | MINOR-class additive C API folded into unreleased 0.1.0. Legacy server/client APIs and homed consumers retain their existing path. PATCH-class middleware envelope ownership/leak correction is included in the same unreleased wave. Local/origin `nip46-v0.1.0*` tag checks empty; source version and release columns unchanged. |
| G05 owner-context request/relay-state signals, transport-key setter and explicit stop, with legacy signals retained. | nostr-gobject | 2.2.2 | MINOR-class additive wrapper API folded into unreleased 2.2.2; no public instance layout change. Local/origin `nostr-gobject-v2.2.2*` tag checks empty; CMake/Meson remain equal and release columns unchanged. |
| G05 transport-role custody and shared-gate headless/reconnect/configured-relay hooks. | nip55l | 0.7.0 | MINOR-class additive transport credential C API/schema folded into unreleased 0.7.0. Identity schema/cache/enumeration unchanged; private gate context extensions have no public ABI promise. Existing local/socket policy preserved. Local/origin `nip55l-v0.7.0*` tag checks empty; release columns unchanged. |
| G05 real shared-gate bunker, pinned account vs endpoint identity, persistent replay metadata v1, response cache, runtime status/reset and headless CLI/drop-in; global kinds/GUI sessions no longer authorise remotely. | Grotto (Preview) | 0.1.0 | MINOR-class new storage/control/CLI surface and deliberate security tightening folded into initial unreleased 0.1.0. G00 proved the previous daemon nonfunctional; existing paired deployments must preserve the transport credential, and explicit reset requires re-pairing. Local/origin `grotto-v0.1.0*` tag checks empty; no version source or release-column change. Pairing/token/camera/live configuration flows remain G06, GUI controller remains G07. |
| G05 subscription EOSE/CLOSED observer and opt-in duplicate delivery needed for honest bunker readiness and cached RPC replay. | libnostr | 1.1.3 | MINOR-class additive API folded into unreleased 1.1.3. Observer registry and private subscription flag preserve exposed struct layouts; default cursor dedup remains unchanged. A pool's existing `unique=false` setting now reaches the subscription layer so its consumer can own replay handling. PATCH-class removal of unused/leaked background contexts and middleware ownership documentation are included in the same wave; no libgo change. Local/origin `libnostr-v1.1.3*` tag checks empty; version source/release columns unchanged. Tests/docs only for other components: no bump. |
| G04 Control1 management + daemon client/activity truth (nostrc-u6v55.5): additive authenticated management XML, asymmetric pause/coarse status, epoch-bound permission Conflict, clients.ini v1, metadata-only bounded activity, live trust store and custody-owned export. | Grotto (Preview), nip55l | 0.1.0, 0.7.0 | MINOR-class new daemon/storage surface folded into initial unreleased Grotto 0.1.0 as directed in plan §8. nip55l adds the minimal `nostr_nip55l_export_identity` C API and NOT_SUPPORTED error (MINOR-class), newly installs four implementation headers (`signer_caller.h`, `signer_gate.h`, `signer_approval_service.h`, `signer_permissions.h`) under `libexec/grotto/private/nip55l` for Grotto only (not in PUBLIC include directories, no API/ABI promise; installed-footprint change, no further bump), plus private revision/outcome hooks and GCC layout-only build corrections; fold into its untagged/unreleased 0.7.0 wave. Local and origin tag checks found no `grotto-v*` or `nip55l-v*` release tag at landing; no further bump, release columns unchanged. NIP-46, nostr-gobject and other components: no bump (no code/API changes). Owner confirmed coarse status exception and deferred rotation/mnemonic custody to G09; G05/G06 bunker methods return honest typed unavailable errors with capabilities false. |
| G03 independent-review remediation (nostrc-u6v55.4, F1–F6/F10): scope-specific queued invalidation and fresh automatic re-admission, one-time authoritative migration preserving non-event expiry/wildcards, corrupt-record isolation, shortcut exclusions and shared-directory protection. | nip55l, Grotto (Preview) | 0.7.0, 0.1.0 | PATCH-class security/correctness repairs plus internal freshness helper folded into the same untagged/unreleased versions; no further bump. Local/origin `nip55l-v0.7.0*` tag checks remain empty. nostr-seal changes are test-only fixture/linkage updates (no bump); other components unchanged (no bump). Release columns unchanged. |
| G03 scoped permissions + migration (nostrc-u6v55.4): exact-kind remembering, v2 record format, fail-closed/idempotent legacy sanitisation, live trust-tier evaluator and revision-checked worker admission; legacy signatures retained with tightened event semantics. | nip55l | 0.7.0 | MINOR-class additive permission capability and deliberate security tightening folded into unreleased/untagged 0.7.0 per plan §8. Local and origin tag checks found no `nip55l-v0.7.0*` tag; no further bump. The new reader uses additional versioned v2 storage; unsafe broad allows are removed before evaluation. Release columns unchanged. Grotto (Preview) inherits the PATCH-class signer security correction into unreleased 0.1.0, no further bump; no Grotto source changes. Other components unchanged: no bump. |
| G02 shared authorisation foundation (nostrc-u6v55.3): GTK-free service, cancellable gate, NIP-46 caller/new ops, exact-argument joins, opaque IDs, pause generation, additive `CallWithContext` and `GetApprovalInfo` metadata; preserved existing D-Bus signatures and headless defaults. | nip55l | 0.7.0 | MINOR-class additive capability folded into unreleased 0.7.0 under plan §8; no further bump. No `nip55l-v0.7.0` tag exists at implementation time. No custody/storage migration or release-column change. Scoped permission policy/migration remains G03. |
| G02 independent-review remediation (nostrc-u6v55.3, F1/F3): mutex-protected cache copy/publication/eviction and immediate queued-work invalidation on remembered denial; deterministic concurrency tests, UID-only bus limitation and NIP-46 constructor precondition documented. | nip55l, Grotto (Preview) | 0.7.0, 0.1.0 | PATCH-class security corrections folded into the same untagged/unreleased 0.7.0 and initial 0.1.0; no further bump, no API/signature/storage change. Other components unchanged (no bump); release columns unchanged. |
| G02 gnostr legacy error-map contract fixture follows the extracted adapter + approval sources; no consumer runtime change. | gnostr | 0.1.0 | No bump: test-only source-path/registration adjustment; existing message assertions retained. |
| G02 service extraction consumed by Grotto's existing signer export, no Grotto source/API/packaging changes. | Grotto (Preview) | 0.1.0 | PATCH-class inherited authorisation correction folded into initial unreleased 0.1.0; no further bump. NIP-46 and nostr-gobject unchanged: no bump. |
| G00(a), Grotto signer UX baseline (nostrc-u6v55.1; OC-9) | Grotto (Preview) | 0.1.0 | Establish independent Preview 0.x ownership for GUI + daemon. Retain existing Meson/About/daemon/Debian/RPM 0.1.0; correct CMake and standalone Windows/macOS packaging defaults from 1.0.0 to 0.1.0. PATCH-class packaging correction folded into the initial unreleased 0.1.0; no additional bump, public API or format change. This supersedes historical "no version of its own" decisions; future changes are assessed independently of nip55l. No tag or release-column change. |
| G00(a), NIP-46 version ownership (nostrc-u6v55.1) | NIP-46 client/provider | 0.1.0 | Establish the initial authoritative declaration in `nips/nip46/CMakeLists.txt` using `declare_component_version(nip46 0 1 0)`. One component owns the core and optional GLib client/bunker layer; consumers (Grotto, nostr-gobject, nostr-homed) retain independent versions. Initial metadata-only declaration, not an API/ABI or wire/storage change; no further bump or tag. Future additive request-aware APIs are MINOR-class and may fold into 0.1.0 only while it remains unreleased. |
| G01, honest bunker startup (nostrc-u6v55.2) | Grotto (Preview) | 0.1.0 | PATCH-class bug fix folded into the initial unreleased 0.1.0: listener failure returns FALSE/ERROR, never RUNNING; the daemon keeps the local signer available. No public API, wire or storage change; no additional bump or release-column change. nip55l, NIP-46 and nostr-gobject are unchanged (no bump). |
| G00(b), source-path validation (nostrc-u6v55.1) | nip55l, nostr-gobject, groundhog | 0.7.0, 2.2.2, 0.12.0 | No bump: plan-only path corrections; no shipped code or contract change in these components. G00(c) bunker smoke is concurrent and assessed separately. |
| Signet least-privilege credential delivery (nostrc-v13e0, nostrc-pvj7b, nostrc-edjyc): `credential/inspect`, `credential/list` (scoped to an `agent_id`) and `credential/deliver` are authorized for a non-provisioner requester holding the owner's exact `credential.deliver` grant, checked before the replay mark; every other management method stays provisioner-only. `credential/deliver` results add `version` and accept optional `expected_version` (mismatch: error `version_mismatch`, no lease, nothing decrypted). ContextVM replies echo the request's JSON-RPC id (string or integer), including pre-request refusals, which also gain `error.data` (`not_provisioner`, `unknown_method`). Deny > grant tightened: a deny-listed delivery requester, or a `deny_clients`/`deny_methods` entry, refuses an exact grant. Management chain audit of credential methods records `auth` (`provisioner`/`delivery_grant`). Review hardening: management replay is bounded by the request's authenticated `created_at` (`nostr_nip17_decrypt_dm_ex`, additive in the unversioned nip17 library) and charged per sender with refuse-not-evict quotas (`request_time_skew`, `replay_quota_exceeded`); non-provisioner senders are rate-limited (`rate_limited`); grant-path deliver answers `no_capability` for another owner's or a missing credential; `expected_version` is rejected outside deliver; the grant must be one exact, lossless policy shape and `set-policy` rejects unreadable client/method/kind entries; unreadable policy-file entries are kept as never-matching placeholders so their lists fail closed in NIP-46 evaluation too; non-provisioner senders are rate-limited before any refusal and refusal audit is budgeted (aggregate `mgmt_refusals_suppressed` rows); management replay uses one cache per sender class with ids kept 2 * skew, no per-sender quota for provisioners. | signet | 0.7.0 | MINOR from 0.6.1: additive optional wire capability and a new authorization path; existing provisioner flows, CLI, config and storage unchanged. The review hardening is folded into the same unreleased 0.7.0. Incompatibilities (0.x MINOR): a management request whose authenticated `created_at` is more than `[replay] skew_seconds` (default 120) from Signet's clock is refused, and `set-policy` rejects client/method entries it previously dropped silently. |
| Signet cache-only NIP-46 pairing (nostrc-xjznk): without a persistent store, provision/adopt keep the SHA-256 of the pending one-time `connect_secret` in memory and `connect` consumes it and binds the client in one critical section, so a cache-only signer can pair at all (it refused every `connect`); a bound client reconnects with no secret or its own spent secret, as in persistent mode. Bindings are pinned to the in-memory identity (revoke, evict, rotate-key, restore, re-adopt invalidate and drop them) and do not survive a restart; `agent/reissue-connect` now works cache-only, so a rotated or restored agent can pair again; the dead per-server RAM session table is removed. | signet | 0.6.1 | PATCH from 0.6.0: backward-compatible bug fix; persistent mode, installed headers, CLI, config, storage and wire formats unchanged (the new key-store functions are in the non-installed `signet/src/key_store_private.h`). |
| nip55l selector safety (nostrc-z6tix): in-process identity resolution treats 64-hex as a public-key selector, rejects nsec, and verifies that a key returned for an npub/hex selector actually derives to that npub, even when stored attributes disagree; tests and fuzzers provision explicit keys through the environment instead of passing them as selectors. D-Bus contract unchanged. | nip55l | 0.7.0 | Folded into unreleased 0.7.0: security correction to the public C API before release; no further bump. |
| nip55l identity store (nostrc-sic82, nostrc-sjyl3, nostrc-poc10, nostrc-6d4v9, nostrc-yj210): `ListIdentities` also lists the environment key (`NOSTR_SIGNER_SECKEY_HEX`/`NOSTR_SIGNER_NSEC`), which hex/npub selectors already resolved to, and fails with `Error.Internal` when the key store cannot be read (was an empty array); the Secret Service session is opened before secrets are loaded, so a plain-only provider no longer crashes the daemon in libsecret 0.21.8; identity selectors and `GetPublicKey` fail with `Error.Internal` instead of `Error.NoKeyConfigured` when the key store cannot be read (nostrc-f6l29); unknown or ambiguous key ids/labels no longer select another key, and resolved calls are pinned to their npub; approval rechecks distinguish store errors from identity changes | nip55l, grotto | 0.7.0, — | Folded into the unreleased nip55l 0.7.0 (55L.md 0.7.0 row updated): security and error-contract corrections before release, no new method or signature and no further bump. Grotto exports the same service code; no version of its own. |
| Markdown port (nostrc-8xfib.2): one Pango emitter for portable Markdown, gn-markdown-pango.h (full/summary modes, heading/glyph/table flags, visible-character cap, host link hook, plain-text and first-image queries); gnostr markdown_pango and the Groundhog formatter body removed. | nostr-gtk | 1.2.0 | MINOR from 1.1.1: additive public API; options struct carries reserved padding for growth. |
| Standard NIP-46 and identity-based single-writer fence (nostrc-y3vc3): remove the epoch param from `sign_event`, `nip44_encrypt`/`nip44_decrypt` and `nip44_encrypt_b64`/`nip44_decrypt_b64` (restored to their pre-epoch shapes); remove NIP-46 `writer_renew`, management `agent/writer-renew`, `ttl_seconds`/`expires_at`, `signetctl writer-acquire --ttl`, the wall-clock rollback check, and Bahia-specific `sign_bahia_sbom_dsse` with its custody API. A fenced identity signs only for its assigned owner client; writer client keys are single-use. No schema migration. | signet | 0.6.0 | MINOR from 0.5.0: breaking removal of wire methods/params, a CLI flag and installed custody/store API (`0.x` rule); incompatibility called out in `signet/docs/WRITER_EPOCH_CUTOVER.md`. Never-fenced identities unchanged. |
| Provisioner-authenticated `signetctl writer-acquire` and disposable loopback Signet/Bahia interop harness. | signet | 0.5.0 | MINOR from 0.4.0: additive CLI command; fixture is test-only. |
| Bahia SBOM DSSE review follow-up: validate the optional Go `time.Time` RFC3339Nano timestamp and prove duplicate keys in subject objects, including escaped-equivalent names, are rejected. | signet | 0.4.0 | No further bump: correctness hardening folded into unreleased 0.4.0 capability. |
| Bahia SBOM DSSE review hardening: reject duplicate JSON members recursively and require exact `allow_methods` opt-in rather than inherited wildcard/default allow. | signet | 0.4.0 | No further bump: security correction folded into unreleased 0.4.0 capability; no new public surface. |
| Bahia SBOM DSSE custody signing: optional NIP-46 `sign_bahia_sbom_dsse` method and installed typed custody API; Signet validates Bahia SBOM statement JSON and computes fixed-type DSSE PAE and SHA-256 before BIP-340 signing, with no caller digest. | signet | 0.4.0 | MINOR from 0.3.0 for additive public custody and wire capability; no change to never-fenced identities. |
| NIP-46 decoded-NUL request/response hardening (nostrc-4j37h.1): reject Jansson strings that cannot be represented without truncation as C strings. | NIP-46 client/provider | Unversioned | No bump possible until this component has an authoritative version source (see component table); security correctness fix, no API signature change. |
| Same: reject literal NUL bytes in decrypted NIP-46 request spans before C-string parsing. | signet | 0.3.0 | No further bump: security correction folded into the unreleased 0.3.0 fenced NIP-44 capability. |
| Fenced NIP-44 custody (nostrc-4j37h.1): NIP-46 owner/epoch-bearing encrypt/decrypt and binary-safe methods without exporting the service nsec. | signet | 0.3.0 | MINOR from 0.2.0 for the additive installed custody API and optional NIP-46 wire capability. Legacy no-epoch calls remain for never-fenced identities; fenced NIP-04 and D-Bus/NIP-5L remain denied. |
| Same-pubkey writer-epoch fencing (nostrc-4j37h): new authenticated management and NIP-46 methods, durable lease schema, and fenced signing semantics. | signet | 0.2.0 | MINOR from 0.1.1 for the additive public custody API and wire/storage contract; as a 0.x component, the incompatibility for newly fenced identities is called out in `signet/docs/WRITER_EPOCH_CUTOVER.md`. |
| B2 public repost and quote authoring (nostrc-2yqk3): encrypted local public-note cache, explicit discovery, exact public-post review and relay publishing. | groundhog | 0.12.0 | No further bump: additive UI and internal store schema migration are folded into unreleased alpha 6; no installed Groundhog API changed. |
| B2 Groundhog content UX (nostrc-gofet.7): safe cached Markdown, offline reference cards, consent-gated OG artwork/viewer, avatar menu and copy/share actions. | groundhog | 0.12.0 | No further bump: folded into unreleased alpha 6. |
| OG link-preview port (nostrc-8xfib.3): `GnOgMetadata` boxed type, shared libxml2 `<head>` parser `gn_og_metadata_parse_html()`, `GnOgPreviewProvider` interface, and `GnOgPreviewCard` provider/auto-load/compact-layout/parent-cancellable/media-badge/unbind API plus `activate` signal; `nostr_gtk_note_card_row_set_link_preview_setup()`. gnostr's `og-preview-widget` and strstr parser and Groundhog's private parser are deleted. The portable library now links libxml-2.0 (`Requires.private`). | nostr-gtk | 1.2.0 | MINOR from 1.1.1: additive public API; existing card signals, setters and default (stacked, no auto-load) unchanged. |
| Same: gnostr renders link previews through the shared card via its media-service provider (auto-load still follows `load-remote-media`). | gnostr | 0.1.0 | No further bump: internal to the unreleased 0.1.0. |
| Same: Groundhog parses previews with the shared parser under its link policy; consent flow unchanged. | groundhog | 0.12.0 | No further bump: internal, folded into unreleased alpha 6. |
| Gnostr media port (nostrc-8xfib.4): Gnostr image viewer and video player moved into the portable library as GnMediaViewer (superset of the alpha-6 API: present, source, decode limits, loading/error/blocked states, paintable-for-generation, can-save, save/copy, save-requested and link-copied signals) and new GnVideoPlayer; new GnMediaSource interface and bounded gn_media_decode API. | nostr-gtk | 1.2.0 | MINOR from 1.1.1: additive public API in nostr-gtk-portable-1.0; no symbol removed (the alpha-6 GnMediaViewer calls keep their signatures and contracts). |
| Same: GnostrMediaSource adapter; gnostr-image-viewer and gnostr-video-player removed (app-internal, never exported). | gnostr | 0.1.0 | No further bump: internal to the unreleased 0.1.0. |
| NIP-34 issue reporting port (nostrc-8xfib.5): shared GTK-free issue model (`gn-nip34-issue.h`), injected publisher/uploader/resolver interfaces (`gn-nip34-issue-iface.h`), the `GnNip34IssueView` form and `gn_nip34_issue_fields_add_label()`; the portable library now links libnip34. gnostr's bug-report dialog and Groundhog's `GhIssueDraft` are removed in favour of it. | nostr-gtk | 1.2.0 | MINOR from 1.1.1: additive public API; `GnNip34IssueFieldsSnapshot` moved to `gn-nip34-issue.h` (still included by `gn-nip34-issue-fields.h`, layout unchanged). |
| B2 descriptor correction (nostrc-gofet.7): parsed NIP-18 repost and quote targets now carry a canonical NIP-21 URI and a kind-6 target is known to be kind 1. | nostr-gtk | 1.1.1 | PATCH: backward-compatible descriptor completion for offline cards and sharing. |
| B1 portable core (nostrc-gofet.6): installed app-independent library and new Markdown, NIP-21/18, OG, viewer and issue-field APIs | nostr-gtk | 1.1.0 | MINOR from 1.0.1: additive public API and package target; legacy `nostr_gtk` symbols remain available. |
| Same: Gnostr compatibility adapters and fixtures | gnostr | 0.1.0 | No further bump: changes are internal to the already-declared, unreleased 0.1.0; public APIs and wire/storage formats are unchanged. |
| Concurrency audit fixes (nostrc-q9lp0, nostrc-3pcgj, nostrc-9bygk, nostrc-val0v): libgo fiber scheduler claim-based park protocol (lost-wakeup/double-run), select fiber_handle lock discipline, ticker/scheduler spawn checks; libnostr connection priv graveyard + double-close fix, simplepool worker lifecycle claim, synchronized log rate limiter/JSON backend/env caches/jitter seed; libjson reentrant strtok_r. | libgo, libnostr, libjson | 0.1.3, 1.1.3, untracked | No further bump: backward-compatible concurrency bug fixes folded into the unreleased 0.1.3/1.1.3 (both already PATCH bumps; per the wave-folding precedent). No API or ABI change — the `_Atomic` spellings keep identical struct layouts and symbol sizes, and public headers expose plain types to pre-C++23 C++ consumers via guards. libjson has no declared component version. |
| Concurrency audit follow-ups (nostrc-e08s7, nostrc-e9ou3, nostrc-bme1g): fiber scheduler broadcasts idle workers when the last fiber finishes (multi-worker shutdown hang; multi-worker test variants added), mpmc_wait_busy computes its fiber-park deadline in the monotonic domain, gof_chan_close and io on_ready wake waiters while holding their registry mutex. | libgo | 0.1.3 | No further bump: backward-compatible concurrency bug fixes folded into the unreleased 0.1.3; no API or ABI change. |
| W31 R4 Grotto UX pass (nostrc-wic1): the active identity after a daemon restart, signing preview | nip55l, grotto | 0.7.0, — | Folded into the unreleased nip55l 0.7.0: the keyring lookups that read a secret now load it (SECRET_SEARCH_LOAD_SECRETS; a restarted daemon answered NoKeyConfigured for every stored key), and an empty selector falls back to Grotto's chosen identity, then to the only stored one (never a guess between several). The ApprovalRequested preview for SignEvent names the kind and parses the event (was a hand scan cut at 96 bytes); display text only, same signal. |
| W31 key mutations for the signer's own UI (owner report: import failed on the installed package) | nip55l, grotto | 0.7.0, — | Folded into the unreleased 0.7.0 bump: StoreKey, ClearKey and CreateProfile are allowed to the trusted approval UI (identified as for ApproveRequest, attested callers only); NOSTR_SIGNER_ALLOW_KEY_MUTATIONS=1 remains the escape hatch for any caller. |
| W31 approval UI on demand (nostrc-sh5h) | nip55l, grotto | 0.7.0, — | nip55l minor bump: additive D-Bus method `ListPendingRequests` and new behaviour (a request needing approval starts the approval UI over the bus instead of failing at once; it fails as before only if the UI cannot be started). Grotto subscribes at startup and holds while prompting; no version of its own. |
| W30 packaging groundwork and recipes (nostrc-xxv6) | groundhog, grotto | 0.12.0, — | No further bump: store data, copy ("Grotto"), icon sizes, private libnostr-json install, and new recipes (debian-desktop, Flatpak GNOME 51, Arch, RPM, Nix, groundhog-release workflow) folded into unreleased 0.12.0; first alpha tag `groundhog-v0.12.0-alpha1`. |
| W29 main-window polish and local metadata-search contract (nostrc-lol6) | groundhog | 0.12.0 | No further bump: UI bug fixes and internal, uninstalled shell helper changes folded into unreleased 0.12.0; no public API, wire or storage change. |
| W29 Web Content consent-gated link previews, linked images and profile pictures; HIG published-relay input layout (nostrc-8pfk) | groundhog | 0.12.0 | No further bump: new opt-in UI functionality is part of the already-declared, unreleased 0.12.0 MINOR. No public API or wire/storage-format change. |
| W29 About dialog and issue filing (nostrc-lz9e) | groundhog | 0.12.0 | No further bump: fold compatible NIP-21 activation and consent-gated public NIP-34 reports into unreleased 0.12.0 per wave policy. Copy and internal tests accompany the shipped feature. Reuses libnip34 without changing it; no libnip34 or gnostr bump. |
| W28 About dialog release-review link and no-email regression guard | groundhog | 0.12.0 | No further bump: qualified About copy and a GUI test folded into unreleased 0.12.0; no API or format change. |
| W28 release-review interoperability and Blossom consent-copy corrections | groundhog | 0.12.0 | No further bump: user-facing wording and matching UI assertions are folded into the unreleased 0.12.0 MINOR; no API, wire or storage-format change. |
| W28 About dialog owner credit and Nostr identity (Biz, copyable npub link) | groundhog | 0.12.0 | No further bump: shipped UI metadata change is folded into the unreleased 0.12.0 MINOR; no new API or incompatible format. |
| W28 owner decision (nostrc-7gx7): encrypted groups available by default, preview guard retired, picker lifetime/input/cap hardened, Marmot interoperability and privacy disclosures in UI and metainfo | groundhog | 0.12.0 | No further bump: the already-declared, unreleased 0.12.0 is the required MINOR bump since 0.11.x. It first added the encrypted-group media library and now includes the public encrypted-group capability. No 0.13.0 before the first 0.12.0 release. |
| WebSocket NIP-01 interop (nostrc-hja5): libnostr binds its local lws callback with `local_protocol_name` but offers no `Sec-WebSocket-Protocol`; a first-party relay publishes successfully from Groundhog. | libnostr | 1.1.3 | PATCH from 1.1.2: compatible wire-protocol bug fix; no API or ABI change. |
| Same: relayd accepts the legacy `wss` offer as an alias for Nostr, while continuing to accept a missing offer. | relayd | untracked | No bump: relayd has no declared component version; compatible handshake fix. libwebsockets cannot omit negotiation for an arbitrary unknown offer, so general unknown-token tolerance is tracked as nostrc-2oxs. |
| W28 review fix (nostrc-hja5): nostrdb storage waits for an event to be committed and query-visible before relayd sends `OK true`; the relayd regression REQs immediately after OK. | relayd, nostrdb storage | untracked | No bump: neither has a declared component version; compatible NIP-01 correctness fix with no API or ABI change. |
| W28 re-review fix (nostrc-hja5): relayd enqueues nostrdb writes without blocking its WebSocket loop, wakes on the post-commit notification, and sends ordered OKs only after visibility checks; an LWS timer bounds unconfirmed writes. | relayd, nostrdb storage | untracked | No bump: neither component has a declared version; compatible relay availability and throughput correction. The relay-server async hook is in-tree only and not an installed libnostr API. |
| Same: Groundhog gets a real nostrc-relayd publisher CTest; production Groundhog code is unchanged. | groundhog | 0.12.0 | No bump: test-only, no shipped artifact change. |
| Same: the shared mock relay routes no-subprotocol upgrades to its Nostr callback, with HTTP/NIP-11 forwarded. | test harness | untracked | No bump: test fixture only; no shipped component change. |
| W28 emulation perf selection repair (nostrc-i3wq) | Gate scripts | Unversioned | No bump: gate/self-test-only; honor explicit test exclusions while preserving mandatory native/CI perf checks. |
| W28 timing-flake review fixes (nostrc-rnql, nostrc-i3wq, nostrc-d9r6) | nostr-gtk, groundhog | 1.0.1, 0.12.0 | No bump: test-only in-process relative CPU budget, default/CI perf registration, gate self-tests and timeout cleanup coverage; shipped artifacts and public surfaces unchanged. |
| W28 timing-flake test and gate repairs (nostrc-rnql, nostrc-i3wq) | nostr-gtk | 1.0.1 | No bump: test-only heartbeat CPU measurement and a separate serial perf registration; library artifact, API and ABI unchanged. |
| same (nostrc-d9r6) | groundhog | 0.12.0 | No bump: test-only, condition-based e2e inbox wait; application artifact unchanged. |
| same (nostrc-12m0) | libmarmot | 0.12.0 | No bump: test-only parser-bound and linear move-count assertions; the new counter is compiled only with MARMOT_TEST_HOOKS, and the shipped library artifact is unchanged. |
| same (nostrc-i3wq) | libgo | 0.1.3 | No bump: test-only sender join before completion assertion; library artifact unchanged. |
| same (nostrc-h5zs; perf-labeled serial gate) | relayd, gate scripts | Unversioned | No component bump possible: relayd has no authoritative version source. The shipped daemon now schedules D-Bus loop quit on its owning context, fixing a startup/stop race; its test waits on waitpid with a deadline. Gate scripts run perf-labeled tests serially. |
| libmarmot 0.3.6 -> 0.4.0 (MINOR: breaking LeafNodeTBS wire change, nostrc-2io4; plus nostrc-lz4f, -va60, -5q55, -8u1k) | libmarmot | 0.4.0 | MINOR bump (0.x breaking wire change; migration notes in `libmarmot/README.md`). |
| same | marmot-gobject | 1.1.0 | No bump: no source, API or ABI change. It links libmarmot statically, so its next (first) 1.1.0 release embeds 0.4.0 and must carry libmarmot's wire-compatibility note. |
| same | gnostr | 0.1.0 | No bump: 0.1.0 is not yet released (only `gnostr-v0.1.0-preview`), so the statically linked libmarmot 0.4.0 and the mls-groups `group-error` signal/toast ship in 0.1.0. Its release notes must say that 0.1.0 cannot follow path Commits from the 0.1.0-preview (libmarmot 0.1.0). |
| same | groundhog | 0.9.0 | MINOR in the same wave for G09 Tor and G20b relay groups; the libmarmot change itself only needs a rebuild. Groundhog links libmarmot statically, but its Marmot app integration is not live (nostrc-qp24.13) and `GhStoreMarmot` stores opaque state, so only a rebuild is needed. |
| libnostr 1.0.8 -> 1.0.9 (PATCH: `nostr_envelope_serialize_compact()` REQ/COUNT frames keep their closing `]`; `event_envelope_marshal_json()` escapes the subscription id; nostrc-ptwq) | libnostr | 1.0.9 | PATCH: bug fix, no API or ABI change. |
| same | groundhog | 0.9.0 | No bump for this change: the libsoup transport now builds its REQ with the library serializer instead of by hand, which puts the same bytes on the wire. |
| groundhog 0.9.0 -> 0.9.1 (PATCH: a build without G09 fails closed on network-mode tor or an unknown mode, and never dials .onion; nostrc-6v0i) | groundhog | 0.9.1 | PATCH: privacy bug fix (charter P5). The new `tor-unavailable` status input, banner and Preferences note are app-internal, not a public surface. |
| libmarmot 0.4.0 -> 0.4.1 (PATCH: Welcome GroupSecrets.path_secret sent and applied, nostrc-il4i) | libmarmot | 0.4.1 | PATCH bump: RFC 9420 conformance fix, no API/ABI or state-format change. Wire-compatible both ways: 0.4.0 joiners ignore the new `path_secret` (and keep the old inability to follow some Commits); 0.4.1 joiners accept 0.4.0 Welcomes without it. |
| same | marmot-gobject | 1.1.0 | No bump: no source, API or ABI change; rebuild picks up the fix. |
| same | gnostr, groundhog | 0.1.0, 0.9.1 | No bump: rebuild only (static link, no API change). |
| libgo 0.1.1 -> 0.1.2, libnostr 1.0.9 -> 1.0.10 (PATCH: MPMC channel slots no longer lose an element claimed but not yet filled, capacity-1 rings get two slots; libnostr re-arms a WebSocket write that raced the pending flag; nostrc-75rv) | libgo, libnostr | 0.1.2, 1.0.10 | PATCH: data-loss bug fixes, no API/ABI change. libnostr takes 1.0.10 because nostrc-ptwq already claimed 1.0.9. |
| groundhog 0.9.1 -> 0.10.0 (MINOR: NIP-17 multi-recipient send, nostrc-qp24.78; encrypted attachments core with receive, cache binding and purge, G21 nostrc-qp24.39; absorbs 0.9.1) | groundhog | 0.10.0 | MINOR: new user-visible capability (group DMs). 0.9.1 was never pushed on its own. |
| libmarmot 0.4.1 -> 0.5.0 (MINOR: `marmot_update_group_metadata` gains `out_commit_json`; kind:445 Commits NIP-44-encrypted and ingested by `marmot_process_message`, nostrc-9ata) | libmarmot | 0.5.0 | MINOR bump: 0.x breaking API change (new required parameter) plus a new capability and a wire change of Commit events; migration notes in `libmarmot/README.md`. |
| same | marmot-gobject | 1.2.0 | MINOR bump: new `marmot_gobject_client_update_group_metadata_async/_finish` and `MarmotGobjectClient::group-updated` signal (backward compatible). |
| same | gnostr | 0.1.0 | No bump: 0.1.0 is unreleased. The mls-groups plugin gains an admin-only group rename that publishes its Commit to the group relays, and refreshes views from the client's `group-updated` (the router's post-Commit lookup used the nostr_group_id as an MLS group id and never found the group). |
| same | groundhog | 0.10.0 | No bump beyond 0.10.0 (unreleased). GhStoreMarmot snapshots now also cover the `mls_group_parent` label; test callers follow the new signature. |
| libmarmot 0.5.0 review fixes (W17 review B1, B2, N2, N3, N5; still unreleased 0.5.0) | libmarmot | 0.5.0 | No further bump: folded into the unreleased 0.5.0 MINOR. Adds `marmot_clear_pending_commit()`; producers now leave a pending Commit that `marmot_merge_pending_commit()` applies after a relay OK; every kind:445 (`marmot_create_message()` too) is signed by a fresh ephemeral key; multi-member add/remove/create are one Commit (nostrc-wc6v); new `mls_kv` label `mls_group_pending`. Migration notes in `libmarmot/README.md`. |
| same | marmot-gobject | 1.2.0 | No further bump: folded into unreleased 1.2.0 (adds `merge_pending_commit_async/_finish`, `clear_pending_commit_async/_finish`; `update_group_metadata` no longer emits ::group-updated before the merge). |
| same | gnostr | 0.1.0 | No bump (unreleased): add-member and rename Commits are merged only after a group relay's OK and cleared otherwise, with the outcome shown in the view. |
| same | groundhog | 0.10.0 | No bump (unreleased): GhStoreMarmot snapshots also cover `mls_group_pending`; tests merge their Commits. |
| libmarmot 0.5.0 re-review fixes (W17b R1, R2; still unreleased 0.5.0) | libmarmot | 0.5.0 | No further bump: folded into unreleased 0.5.0. Pending record v2 bound to its parent state and carrying the signed event and Welcomes; merge on our own relay echo; idempotent merge; new `marmot_get_pending_commit()`, `marmot_get_unsent_welcomes()`, `marmot_mark_welcomes_sent()`, `MarmotUnsentWelcome`; new `mls_kv` label `mls_group_welcomes`. |
| same | marmot-gobject | 1.2.0 | No further bump (unreleased 1.2.0): adds `get_pending_commit`, `get_unsent_welcomes`, `mark_welcomes_sent`. |
| same | gnostr | 0.1.0 | No bump (unreleased): pending Commits resolved by a plugin-level resolver (publish until a relay OK, clear only when every relay refused, keep and retry when uncertain, resolve leftovers and unsent Welcomes at startup). |
| same | groundhog | 0.10.0 | No bump (unreleased): GhStoreMarmot snapshots also cover `mls_group_welcomes`. |
| libmarmot 0.5.0 addendum fixes (W17b C1, C2, N1; still unreleased 0.5.0) | libmarmot | 0.5.0 | No further bump: folded into unreleased 0.5.0. Documented that a `Marmot` is not thread-safe; Welcome outbox append-only with stable ids (`MarmotUnsentWelcome.id`), `marmot_mark_welcomes_sent()` now takes the ids to remove (outbox record v2); a duplicate Welcome for a group already joined is refused (`MARMOT_ERR_WELCOME_ALREADY_ACCEPTED`). |
| same | marmot-gobject | 1.2.0 | No further bump (unreleased 1.2.0): every libmarmot call serialized per client; new `marmot_gobject_client_lock/unlock`; `get_unsent_welcomes` returns ids and `mark_welcomes_sent` takes them. |
| same | gnostr | 0.1.0 | No bump (unreleased): direct libmarmot calls hold the client lock; each Welcome is marked sent after its own send; resolver coalesces per group, backs off exponentially with jitter, stops on deactivation, and flushes the outbox on every group update. |
| W17b addendum 2 (D1 and low items; still unreleased) | marmot-gobject | 1.2.0 | No further bump: client signals are posted as idle sources to the context captured at construction instead of `g_main_context_invoke()` from workers holding the lock (no API change; documented on `marmot_gobject_client_new()`). |
| same | libmarmot | 0.5.0 | No further bump: an uncomputable Welcome id fails the outbox operation (`MARMOT_ERR_MEMORY`) instead of using an all-zero id. |
| same | gnostr | 0.1.0 | No bump (unreleased): failed Welcome sends are retried on their own backoff timer, cancelled on deactivation. |
| libnostr 1.0.10 -> 1.0.11 (PATCH: the shared libwebsockets client context keeps no TLS session cache and asks for no TLS 1.2 tickets, so no connection offers or resumes another's session, nostrc-0d0d; frames still queued in a released connection's recv_channel are freed, nostrc-lpvj) | libnostr | 1.0.11 | PATCH: privacy and leak fixes, no API/ABI change (the new `nostr_connection_recv_channel_free()` is in the private `connection-private.h`). Every reconnect now makes a full TLS handshake. |
| same | nostr-gobject, gnostr, groundhog | 2.0.2, 0.1.0, 0.10.0 | No bump: no source or API change (Groundhog's gh-net-tls.h only gains a comment); a rebuild or relink picks the fix up, as it does for signet. |
| groundhog 0.10.0 -> 0.10.1 (PATCH: attachment downloads refuse non-public addresses including embedded-IPv4 IPv6 forms and names resolving to private addresses, nostrc-qi5e; picks up libnostr 1.0.11 TLS no-resumption) | groundhog | 0.10.1 | PATCH: privacy fixes, no new feature. |
| groundhog 0.10.1 -> 0.11.0 (MINOR: attachment UI G22 nostrc-qp24.40; pins, mark read/unread, header menu, backfill notifications, timer rows, arrival-order read marker with store schema v4, multi-send follow-ups; W18 polish) | groundhog | 0.11.0 | MINOR: new user-visible features and a store schema migration. |
| Linux pre-push gate fixes (nostrc-y9xg): libgo's no-op metrics stubs become weak, so GNU ld no longer reports duplicate definitions when gnostr and gnostr-live-log link both libnostrgo.a and libnostr.a | libgo | 0.1.2 | No bump: 0.1.2 is unreleased, and the change is link-time only (no API/ABI change); the fix ships in 0.1.2. |
| same (gnostr's Linux link now succeeds; its image-viewer test links libm; the mls-groups plugin casts its storage to the interface type, identical code) | gnostr | 0.1.0 | No bump (unreleased): build corrections with no behaviour change. |
| libmarmot 0.5.0 -> 0.6.0 (MINOR: `marmot_process_message()` verifies the kind:445 id and signature before decrypting; new `marmot_process_rumor_message()` for gift-wrapped rumors; nostrc-6r6s) | libmarmot | 0.6.0 | MINOR bump: new API, and a 0.x behaviour break (unsigned or mis-signed events are now `MARMOT_ERR_SIGNATURE` / `MARMOT_ERR_EVENT`, not processed). Migration notes in `libmarmot/README.md`. |
| same | marmot-gobject | 1.3.0 | MINOR bump: new `marmot_gobject_client_process_rumor_message_async/_finish` (backward compatible); `process_message_async` now gets the verifying libmarmot path. |
| same | gnostr | 0.1.0 | No bump (unreleased): the mls-groups gift-wrap route sends kind:445 rumors to the rumor path; the relay route is unchanged (nostrdb already verified). |
| same | groundhog | 0.11.0 | No bump: the application does not call libmarmot yet (qp24.13); only GhStoreMarmot tests do, with signed events. |
| libmarmot 0.6.0 -> 0.7.0 (MINOR: optional `MarmotStorage` `begin`/`commit`/`rollback` hooks, every writing operation one transaction; late application messages read with the retained parent; nostrc-qp24.7) | libmarmot | 0.7.0 | MINOR bump: additive storage-interface capability (the struct grew at its end, so custom backends must be rebuilt) plus new behaviour (late messages of the previous epoch are delivered; a received message whose ratchet step cannot be stored fails closed). Built-in backends unchanged. Migration notes in `libmarmot/README.md`. |
| same | marmot-gobject | 1.3.0 | No bump: no source, API or ABI change; a rebuild picks up the new libmarmot behaviour. |
| same | gnostr | 0.1.0 | No bump (unreleased): rebuild only. Its SQLite-backed store has no transaction hooks yet (nostrc-wf71). |
| same | groundhog | 0.11.0 | No bump: GhStoreMarmot's transaction hooks and the new GTK-free Commit lifecycle (`gh-mls-commits`) are not linked into the application until nostrc-qp24.13. `gh_store_begin_named()` and the `mls:*` cut points (test builds only) add no behaviour to the executable. |
| libmarmot 0.7.0 -> 0.8.0 (MINOR, security: the MLS sender ratchets and a bounded skipped-key cache are stored with the group state, serial format 3; consumed secrets are no longer stored; formats 1 and 2 migrate on load; nostrc-ai04) | libmarmot | 0.8.0 | MINOR bump: 0.x incompatible storage-format change (0.7.0 cannot read format 3) and a security fix (per-epoch AES-GCM key reuse, no in-epoch forward secrecy, replays accepted). No public API change. Security advisory and migration notes in `libmarmot/README.md`. |
| same | marmot-gobject | 1.3.0 | No bump: no source, API or ABI change (audit: every send and receive goes through `marmot_create_message()`/`marmot_process_message()` under the client lock). A new test covers distinct generations and refused replays through the client; a rebuild picks up the fix. |
| same | gnostr | 0.1.0 | No bump (unreleased): rebuild only. Audit: the mls-groups plugin sends through the client and holds the client lock for its direct libmarmot calls; MIP-04 media uses random nonces, not a reloaded counter. |
| same | groundhog | 0.11.0 | No bump: test-only change (a GhStoreMarmot crash case cutting `marmot_create_message()` at every write and commit). GhStoreMarmot stores the state opaquely; the format migrates inside libmarmot. |
| libmarmot 0.8.0 -> 0.9.0 (MINOR, security: application messages carry an RFC 9420 s6.3.1 signed PrivateMessageContent and s6.3.2 SenderDataAAD; the inner event's pubkey must be the MLS sender leaf's identity; duplicates by inner event id; nostrc-we6g. Also the 0.8.0 advisory corrected, review B1) | libmarmot | 0.9.0 | MINOR bump: 0.x incompatible wire change of application messages (0.9.0 and <= 0.8.0 cannot read each other's) and a security fix (members could impersonate each other). No public API change. Advisory and compatibility notes in `libmarmot/README.md`. |
| same | marmot-gobject | 1.3.0 | No bump: no source, API or ABI change. It links libmarmot statically: its next release embeds 0.9.0 and must carry the wire note (upgrade whole groups together). `send_message_async` now fails with `MARMOT_ERR_AUTHOR_MISMATCH` for an inner event authored by another key, and `process_message_async` for a forged author. |
| same | gnostr | 0.1.0 | No bump (unreleased): rebuild only. The mls-groups plugin already sets the inner pubkey to the account its KeyPackages and groups use. |
| same | groundhog | 0.11.0 | No bump: documentation in `gh-store-marmot.h`/`gh-mls-commits.h` (review N1: publish only after the outer transaction commits); the application does not send libmarmot messages yet (qp24.13). |
| libmarmot 0.9.0 -> 0.10.0 (MINOR, security: every member leaf carries marmot.member.account-identity-proof.v2 in a LeafNode app_data_dictionary, and receivers require it on each Commit's added or re-filled leaves and on every Welcome-tree leaf except their own and the Welcome sender's; account-proof enrollment API; Welcome rumors carry the sender's pubkey; `MarmotConfig.allow_unproven_members` legacy opt-in; nostrc-7vyi) | libmarmot | 0.10.0 | MINOR bump: 0.x wire change (KeyPackage leaves carry the proof, `mls_extensions` adds 0x0006; 0.10.0 refuses unproven KeyPackages, Adds and Welcome-tree leaves from MDK 0.8 and libmarmot <= 0.9.0 unless in legacy mode), new public API (`marmot_account_proof_template()`, `marmot_set_account_proof()`, `marmot_has_account_proof()`), ABI change (`MarmotConfig` grows) and a security fix (an admin could add a leaf claiming another account and post as it). State format unchanged. Advisory and compatibility notes in `libmarmot/README.md`. |
| same | marmot-gobject | 1.4.0 | MINOR bump: new `marmot_gobject_client_get_account_proof_template()`, `_set_account_proof()` and `_has_account_proof()` (backward compatible). `create_key_package_unsigned_async` now fails with `MARMOT_ERR_KEY_PACKAGE_IDENTITY` until the client is enrolled. |
| same | gnostr | 0.1.0 | No bump (unreleased): the mls-groups KeyPackage manager enrolls the account proof (one kind:450 signing request through the signer, never published) before its first KeyPackage. Welcome rumors from libmarmot now carry the pubkey that Gnostr's NIP-59 unwrap requires. |
| same | groundhog | 0.11.0 | No bump: rebuild only, no source change. Groundhog's tests create groups without an account proof and admit members only through the creator, whose leaf the Welcome's sender rule accepts. |
| libmarmot 0.10.0: the retained parent retires once no competing Commit can win (nostrc-yuj2, security; still unreleased 0.10.0) | libmarmot | 0.10.0 | No further bump: folded into the unreleased 0.10.0 MINOR. The `mls_group_parent` record keeps version 1 and gains a trailer (tier, pending leaves); records without it load, and 0.9.0 cannot read records with it (a state-format change, covered by the MINOR). No public API change. Policy and exposure notes in `libmarmot/README.md`. |
| same | marmot-gobject, gnostr, groundhog | 1.4.0, 0.1.0, 0.11.0 | No bump: rebuild only, no source change. GhStoreMarmot stores the record opaquely; Groundhog's tests read only its unchanged version and epoch prefix. |
| libmarmot 0.10.0 review fixes (W20 B1: the inviter refuses an Add whose Welcome its joiners must reject; `marmot_create_group()` needs an enrollment outside legacy mode; new `marmot_group_account_proof_template()` and `marmot_self_update()` prove an existing leaf, nostrc-rgb5, nostrc-yd0q; still unreleased 0.10.0) | libmarmot | 0.10.0 | No further bump: folded into the unreleased 0.10.0 MINOR (new API, behaviour change for unenrolled creators and for groups with unproven leaves). Notes in `libmarmot/README.md`. |
| same | marmot-gobject | 1.4.0 | No further bump: no source change (its tests enroll the creator). |
| same | gnostr | 0.1.0 | No bump (unreleased): `GnMarmotService` enrolls once through the signer, shared by the KeyPackage manager, DM creation, the create-group dialog and invites, which wait for it and say so. |
| same | groundhog | 0.11.0 | No bump: test-only change (the store tests' actors enroll their account proof, as the reviewer suggested). |
| libmarmot 0.10.0 review fix W20 N1 (`marmot_process_welcome_from()`: the Welcome's sender is the caller-verified NIP-59 seal author; still unreleased 0.10.0) | libmarmot, marmot-gobject | 0.10.0, 1.4.0 | No further bump: additive API folded into the unreleased MINORs (marmot-gobject adds `process_welcome_from_async`). Gnostr (unreleased 0.1.0) passes the seal author from its unwrap. |
| libnostr 1.0.11 -> 1.1.0 (MINOR: new `nostr_relay_set_state_callback_full()`, `nostr_relay_set_auth_callback_full()`, `nostr_relay_set_ok_callback_full()` and the `NostrRelayDestroyNotify` / `NostrRelayOkResponseCallback` typedefs; registered callbacks are refcounted slots, so a callback's user data outlives any call already in progress when it is replaced or removed; the OK setter now takes the relay mutex; nostrc-flp7) | libnostr | 1.1.0 | MINOR: backward-compatible new public API. The existing setters keep their signatures and semantics (the relay never owns their user data); the private `NostrRelayPrivate` callback fields changed, which is not ABI. |
| same (nostrc-flp7: GNostrRelay finalize no longer frees its core-callback data before detaching the callbacks; the relay registry holds weak references; finalize no longer reads the core relay's connection unlocked; GNostrRelay and GNostrPool auth handlers, event sink and cache query user data are refcounted so a worker or relay still using them keeps them alive) | nostr-gobject | 2.0.3 | PATCH: use-after-free fixes, no API change. Requires libnostr >= 1.1.0. User data given to `gnostr_pool_set_auth_handler()`, `_set_event_sink()`, `_set_cache_query()` and `gnostr_relay_set_auth_handler()` may now be destroyed later (once the last relay or running query lets go) and on that thread; every in-tree caller passes NULL. |
| same | gnostr, groundhog, signet | 0.1.0, 0.11.0, unversioned | No bump: no source change; a rebuild picks up the fix. The same detach-then-free pattern in signet's relay pool, nostr-dispatcher's nd-fetch and nip46's client_start is left to follow-up beads (they can move to the `_full` setters). |
| nostr-gobject 2.0.3 -> 2.1.0 (MINOR: `GNostrSubscription:lossless`, `gnostr_subscription_set_lossless()` / `_get_lossless()`; lossless is the default and never drops an event, the nostrc-75o3 200-event drop-oldest queue becomes the opt-in bounded mode; GNostrPool's `gnostr_pool_subscribe()` and `gnostr_pool_subscribe_multi()` select bounded; nostrc-dha5) | nostr-gobject | 2.1.0 | MINOR: new public API. Behaviour change for direct `gnostr_subscription_new()` users (no more drops; a burst waits in memory); pool subscriptions behave as before. 2.0.3 (nostrc-flp7) was never released, so both ship in 2.1.0. |
| same | groundhog | 0.11.1 | PATCH: GhRelayScope selects lossless explicitly; backfills over 200 events (DM inbox, NIP-29 history, MLS kind 445) no longer lose events. |
| same | gnostr | 0.1.0 | No bump (unreleased) and no behaviour change: it subscribes through GNostrPool, which keeps the bounded queue. |
| libnostr 1.1.0 service-thread fix (nostrc-flp7, hosted run 36647380306: SEGV in `__lws_sul_insert` <- `lws_service`): a dial that connects but is hung up on before the upgrade gets only CLOSED_CLIENT_HTTP and WSI_DESTROY from lws 4.3; both now clear the connection's wsi and fail its handshake, so the owner's close no longer calls `lws_wsi_close()` on a freed wsi; no `ci.pwsi`; the close handler no longer arms a timer with `lws_set_timer_usecs(wsi, 0)` | libnostr | 1.1.0 | No further bump: folded into the unreleased 1.1.0 (a PATCH-level fix, no API change). Such a dial now fails at once instead of after the handshake timeout. |
| libmarmot 0.10.0: additive `marmot_get_group_members()` for Groundhog's MLS service (nostrc-qp24.13 part 1) | libmarmot | 0.10.0 | No further bump: additive API folded into unreleased 0.10.0. Groundhog 0.11.1 ships GhMlsService behind GH_FEATURE_ENCRYPTED_GROUPS=0 (no user-visible change). |
| signet 0.1.0 -> 0.1.1 (PATCH: the relay pool's publish-ack and NIP-42 AUTH OK callbacks, and its per-relay AUTH callback data, move to libnostr 1.1.0's `nostr_relay_set_{ok,auth}_callback_full()`: the relay frees their data after any call still running returns, instead of signet freeing it right after removing the callback, a use-after-free and double free on a duplicate or concurrent OK; nostrc-tw7f) | signet | 0.1.1 | PATCH: use-after-free fix, no API, CLI or config change. Requires libnostr >= 1.1.0. First manifest entry for signet, whose meson and source versions already said 0.1.0. |
| same (nd-fetch's handshake wait: the relay holds its own reference to the wait channel) | nostr-dispatcher | unversioned | No bump possible: nostr-dispatcher has no version source. |
| same (`nostr_nip46_client_start()`: each relay holds its own reference to the connect channel) | NIP-46 client/provider | Unversioned | No bump possible: unversioned (see the component table). |
| same (the negentropy client's AUTH callback context is refcounted and its handshake channel referenced by the relay; W20 review L1) | gnostr | 0.1.0 | No bump (unreleased): the fix ships in 0.1.0. |
| libmarmot 0.10.0: additive `marmot_key_package_event_has_account_proof()` (whether a KeyPackage can be invited outside legacy mode, before any Commit) for Groundhog's encrypted-group UI (nostrc-9xf5, qp24.13 part 2) | libmarmot | 0.10.0 | No further bump: additive API folded into unreleased 0.10.0. |
| same | groundhog | 0.11.1 | No bump: the encrypted-group UI (New Group's encrypted page, invitations, Group Info, the composer, the conversation surfaces) ships behind GH_FEATURE_ENCRYPTED_GROUPS=0, so no user-visible change until the flag is flipped. The flip conditions (as recorded in `gh-features.h`, nostrc-8kb2): nostrc-dha5, -5rfp, -cpwf, -kzun, -iihf, -xrya, -oya4, -8kb2, and nostrc-qp24.13's acceptance (two-device and third-party interop, charter §7.9: nostrc-77pa, nostrc-7gx7). |
| nostr-gobject 2.1.0 -> 2.2.0 (MINOR: lossless GNostrSubscription gets a hard backlog ceiling, 100,000 events or 64 MiB of queued JSON by default; `GNostrSubscription:max-backlog-events`, `:max-backlog-bytes`, `gnostr_subscription_set_backlog_limit()` / `_get_backlog_limit()`, `gnostr_subscription_get_overflowed()`, `GNOSTR_SUBSCRIPTION_OVERFLOW_PREFIX` / `_REASON` / `_DEFAULT_MAX_BACKLOG_*`; reaching it stops reading, sends CLOSE and emits an in-order "closed" with the overflow reason instead of growing without bound; nostrc-5rfp) | nostr-gobject | 2.2.0 | MINOR: new public API. Behaviour change only for a lossless subscription whose main loop falls more than the ceiling behind (it used to grow until OOM). Bounded mode and GNostrPool subscriptions are unchanged. |
| same | groundhog | 0.11.1 | No further bump: folded into the unreleased PATCH 0.11.1. GhRelayScope reports an overflow CLOSED like any other and re-issues that REQ once per connection (`gh_relay_closed_is_overflow()`, internal). |
| same | gnostr | 0.1.0 | No bump: it subscribes through GNostrPool (bounded mode), which the ceiling does not affect. |
| Groundhog backfill paging (nostrc-cpwf): opt-in per-relay paging in GhRelayScope (REQ limit, then one-shot `until` pages on a fresh connection while the live REQ stays open, EOSE held back until paging ends and flagged `incomplete` otherwise); GhMlsService and GhNip29Service page their group backfills and move no cursor on an incomplete EOSE; GhMlsService applies a relay's backfill oldest first; the DM inbox's short-page rule no longer mistakes a relay cap below its REQ limit (strfry 500 vs 1000) for a complete answer | groundhog | 0.11.1 | No further bump: bug fixes folded into the unreleased PATCH 0.11.1; the new scope API is internal to the application. Encrypted groups stay behind GH_FEATURE_ENCRYPTED_GROUPS=0. |
| Groundhog MLS >200-event backlog (nostrc-kzun): GhMlsService's held-event fixpoint ends a pass with the second of a Commit applied during it, so a new-epoch message ordered before its Commit inside that second is read before the epoch's later messages move the sender ratchet past libmarmot's 32 skipped keys; new catch-up-over-200 test; junk-does-not-evict sends its 300 events in one burst | groundhog | 0.11.1 | No further bump: a bug fix folded into the unreleased PATCH 0.11.1 (encrypted groups stay behind GH_FEATURE_ENCRYPTED_GROUPS=0). |
| Groundhog w21-mls-prereqs review fixes (B1-B4): an incomplete NIP-29 backfill holds the room cursor for the whole REQ; a relay's cap is judged from its own answers (no false "incomplete" for 20+ events in the window's oldest second); MLS applies the backfill of all group relays as one oldest-first set; the MLS backfill store is bounded (answered-incomplete, `GhMlsGroup:history-incomplete`), and a page that ignores its limit fails | groundhog | 0.11.1 | No further bump: bug fixes folded into the unreleased PATCH 0.11.1; the new scope, service and group API is internal to the application, and encrypted groups stay behind GH_FEATURE_ENCRYPTED_GROUPS=0. |
| libmarmot 0.10.0: a member an admin removes learns it (nostrc-xrya): `marmot_process_message()` recognises an authenticated admin Commit that removes our own leaf (framing, signature, membership tag, inline Remove; our winning pending Commit still wins), turns the group inactive, drops our pending Commit and returns `MARMOT_RESULT_COMMIT`; additive `marmot_get_group_removal()` (who, from which epoch; cleared by a later Welcome); a non-admin's forged removal now fails with `MARMOT_ERR_COMMIT_FROM_NON_ADMIN` | libmarmot | 0.10.0 | No further bump: additive API and a bug fix folded into unreleased 0.10.0. |
| same | marmot-gobject, gnostr | 1.4.0, 0.1.0 | No bump: rebuild only, no source change. A removed member's client now gets the removal as a processed Commit (the group inactive) instead of an MLS processing error. |
| same (Groundhog: GhMlsGroup:end LEFT/REMOVED and :removed-by; an ended group is not read, refuses sends, holds nothing, and its composer and Group Info say "You were removed from this group by …" or "You left this group") | groundhog | 0.11.1 | No bump: encrypted groups are behind GH_FEATURE_ENCRYPTED_GROUPS=0; no user-visible change. |
| Groundhog: the encrypted-group view no longer says "Unable to decrypt N messages yet" (nostrc-oya4): a held kind 445 may be a Commit or junk, sealed until its epoch opens, so the count was not a count of messages; new GhMlsGroup:decrypt-pending drives a count-free "Waiting for an earlier change to this group. Some messages may not show until it arrives." (not for an event in the join's own second from a stored answer, where the joiner's own Add Commit lands; not for junk dropped before, whose ids are remembered, bounded); `gh_mls_group_get_join_time()` for diagnostics | groundhog | 0.11.1 | No bump: behind GH_FEATURE_ENCRYPTED_GROUPS=0; internal API. |
| Groundhog: live traffic of a group relay whose older page stalled no longer restarts its quiet period (nostrc-iihf, w21-mls-prereqs closing review M1): `GhRelayUpdate.stored` marks events of a stored answer (the live REQ's before its own EOSE, or a page's), and GhMlsService refreshes a relay's backfill timer only for those; a busy group is read within the quiet period instead of after the relay goes quiet | groundhog | 0.11.1 | No bump: behind GH_FEATURE_ENCRYPTED_GROUPS=0; the scope field is internal. |
| Groundhog encrypted-groups flip conditions and a test of the real multi-engine composer routing (nostrc-8kb2, W21 review M3/M4): `gh-features.h` names every blocker, including qp24.13 acceptance (charter §7.9); groundhog-composer /delegates drives `gh-send-ui.c` with two sending engines beside the NIP-17 outbox | groundhog | 0.11.1 | No bump: test and comment only. GH_FEATURE_ENCRYPTED_GROUPS stays 0 (W22: third-party interop and two-device acceptance are not met, nostrc-7gx7). |
| libmarmot 0.10.0: a removal of our leaf is judged by the Commit ordering, not by arrival (W22 review B1): the removal record (version 2) keeps its ordering key and whether it is final; while another admin could still win that epoch the inactive group judges its Commits, and a winner re-activates it; deferred Commits replay winner first; a final removal deletes the removed epoch's MLS state, retained parent and exporter secrets (N1); `marmot_get_group_removal()` gains `out_final` | libmarmot | 0.10.0 | No further bump: folded into unreleased 0.10.0 (the function itself is new in 0.10.0). |
| same (Groundhog: a removal that may still lose keeps the group listening and a winner re-activates and re-reads it; a damaged removal record shows "This group has ended", not "You left" (N3); the state-13 row says "Some messages in this group can't be read yet." and a held event keeps it up 15 minutes at most (N4); an ended group holds nothing, not even mid-pass (N5); the unreachable membership backstop is gone (N6); a use-after-free in the New Group page's identity row (C1)) | groundhog | 0.11.1 | No bump: behind GH_FEATURE_ENCRYPTED_GROUPS=0. |
| libmarmot 0.10.0: a contested removal becomes final once the group moved on without us (W22 review B2): `MARMOT_REMOVAL_FINAL_AFTER` (5) distinct kind:445 events none of our exporter secrets opens make it final and delete the removed epoch's keys; removal record version 3 keeps their ids | libmarmot | 0.10.0 | No further bump: folded into unreleased 0.10.0. |
| libnostr 1.1.0 -> 1.1.1 (PATCH: a write the relay could not queue, because it was closing, no longer leaks its answer channel: `write_error()` owns the writer's reference and closes and unrefs it as `write_operations()` does, and the out-of-memory branch no longer drops that reference before `write_error()` sends; an answer Error the caller no longer waits for (channel already closed) is freed by `write_error()` and `write_operations()`; writes still queued when the relay is freed are answered with an Error and freed instead of being dropped with the queue; nostrc-xbso; `nostr_subscription_close()` and `nostr_subscription_fire()` free a write Error they receive when the caller passed no `err`, nostrc-vpha R1) | libnostr | 1.1.1 | PATCH: leak and refcount fixes, no API/ABI change (the queue drain ships in the same unreleased 1.1.1). Lets `gnome/groundhog/tests/lsan.supp` drop `^nostr_relay_write$` and `^write_error$`. |
| libmarmot 0.10.0 -> 0.11.0 (MINOR: Marmot wire conformance found by the first live MDK 0.8 test, W23 nostrc-7gx7/nostrc-77pa: kind:445 content is MIP-03 ChaCha20-Poly1305 under MLS-Exporter("marmot","group-event",32), no longer NIP-44 with the raw exporter secret; marmot_group_data is MIP-01 v2 with QUIC-varint vectors (0.10.0 layout still read, never written; later-version fields kept in the new `extra`/`extra_len`); joining needs exactly one marmot_group_data; groups carry MIP-01 required_capabilities [0xF2EE] (added by the next metadata Commit to old groups); Commits sent as PrivateMessages (MDK) are processed; an Add's Welcome carries the group relays; a finally refused Welcome leaves the pending list; application content is zero-padded to NIP-44 buckets) | libmarmot | 0.11.0 | MINOR bump: 0.x breaking wire change (0.11.0 and <= 0.10.0 cannot read each other's kind:445; 0.10.0 cannot read 0.11.0's group data) and a public struct growing at its end (`MarmotGroupDataExtension`). No function signature or state-format change. Compatibility notes in `libmarmot/README.md`. |
| same | marmot-gobject, gnostr | 1.4.0, 0.1.0 | No bump: no source change; both link libmarmot statically and are unreleased, so their next releases embed 0.11.0 and must carry its wire note (upgrade whole groups together). Neither touches `MarmotGroupDataExtension`. |
| same (Groundhog: the service refuses an invitee whose KeyPackage lacks the account proof before creating anything, so a refused New Group no longer leaves a group of one behind; `GH_MLS_TEST_HOOKS`-only `gh_mls_service_test_allow_unproven_members()`; opt-in `BUILD_MDK_INTEROP` test and `MDK_INTEROP_DRIVER`; on-demand/nightly `marmot-mdk-interop` workflow) | groundhog | 0.11.1 | No bump: encrypted groups stay behind GH_FEATURE_ENCRYPTED_GROUPS=0 (not flipped: nostrc-prrl and the charter acceptance remain); the hook and the CMake option are test-only. |
| libnostr 1.1.1 -> 1.1.2 (PATCH: a reconnect releases the connection it replaces, channels and all; `relay_attempt_reconnect()` only closed it, and its recv/send channels leaked once the service thread freed the connection struct, nostrc-xfjg, the `nostr_connection_new` channels of nostrc-vpha in groundhog-relay-wire; every release (close, free, a failed dial, a reconnect) goes through one path that detaches, closes and drains both channels, so frames queued and never written are freed too (nostrc-jw23's `nostr_connection_write_message` root); the writer holds a lease on the connection it writes to, and a reconnect waits for it before releasing; a reconnect that finishes its dial after the relay was closed or freed releases the new connection instead of installing it) | libnostr | 1.1.2 | PATCH: leak fixes, no API/ABI change (`nostr_connection_release()` and `nostr_connection_unreleased_count()` are in the private `connection-private.h`; the lease fields are in the private `NostrRelayPrivate`). |
| same (nostrc-xbso: `nostr_subscription_cleanup_abandon()` drops a reference instead of setting a flag the worker checked once, so a handle abandoned after its cleanup finished is freed (it leaked with its done channel); `nostr_subscription_free_async()` cleanups still running at exit are waited for, 5 s at most; a write the relay cannot queue is answered inline, not on a detached thread; `nostr_subscription_fire()`, `_close()` and `nostr_relay_publish()` free an answer Error the writer sends after they stopped waiting (R2: an answer channel's last unref frees no items); `nostr_relay_close()` answers the writes still queued (R3); a subscription frees the CLOSED reason and COUNT result nobody received) | libnostr | 1.1.2 | No further bump: folded into unreleased 1.1.2 (PATCH-level fixes, no API/ABI change; `nostr_relay_write_answer_release()` is in the private `relay-private.h`). |
| groundhog 0.11.1 -> 0.11.2 (PATCH: the gnostr transport's relay write frees an answer Error that arrives after its 5 s confirmation timeout, nostrc-xbso R2) | groundhog | 0.11.2 | PATCH: leak fix, no feature or format change. |
| TSan CI: remove libgo channel-capacity exclusions and add the narrow pinned-GLib file-monitor exception (nostrc-wls0w) | Grotto, nip55l, libgo | 0.1.0, 0.7.0, 0.1.3 | No bump: test/CI-only changes. No app or nip55l source changes; no runtime-wide suppressions. |
| TSan remediation (nostrc-u6v55.14.4): use acquire/release handoffs instead of nested nsync mutex annotations; instrumented nsync retains its own lock/CV annotations | libgo | 0.1.3 | No further bump: sanitizer-only annotation correction; no normal-build behavior or public API/ABI change. |
| Profile guard concurrent home lookup (nostrc-p64qw) and subscription connection-presence check during reconnect (nostrc-coh0m) | libnostr | 1.1.3 | PATCH-level synchronization fixes, folded into unreleased 1.1.3; no public API/ABI change. Windows home lookup unchanged. |
| libgo channel capacity (nostrc-ecz3): the single-lock ring holds its full logical capacity, including capacity 1, with separate physical ring sizing and occupancy checks; capacity/FIFO regressions run in both implementations | libgo | 0.1.3 | PATCH-level correction of the existing capacity contract, no API/ABI change or new functionality: folded into unreleased 0.1.3, no further bump. |
| libgo 0.1.2 -> 0.1.3 (PATCH: `go_context_background()` contexts are freed by their last `go_context_unref()` or by `go_context_free()`; they have no vtable, so neither did anything and every background context leaked with its done channel, nostrc-jw23) | libgo | 0.1.3 | PATCH: leak fix, no API/ABI change. A caller that frees a background context while a context derived from it is still in use now reads freed memory; in-tree callers free the parent last. |
| same (nostrc-jw23: a subscription releases its own context when destroyed, and frees filters handed over with `nostr_subscription_set_filters()`, as that function documents ("takes full ownership"), including the filters it already borrows; set filters were never freed) | libnostr | 1.1.2 | No further bump: folded into unreleased 1.1.2 (PATCH-level fix of documented behavior, no API/ABI change; no in-tree caller of `nostr_subscription_set_filters()` freed the filters itself). |
| nostr-gobject 2.2.1 -> 2.2.2 (PATCH: the Groundhog opt-in CMake build uses one shared GObject type library across Groundhog and nostr-gtk portable, avoiding duplicate runtime registrations; normal builds retain their previous static/shared choice). | nostr-gobject | 2.2.2 | Unreleased packaging correction. |
| nostr-gobject 2.2.0 -> 2.2.1 (PATCH: `GNostrSubscription` no longer leaks a background context per subscription and hands its filters to the core subscription on finalize instead of dropping them, nostrc-jw23) | nostr-gobject | 2.2.1 | PATCH: leak fixes, no API change. Needs libnostr >= 1.1.2 to free the filters (older: they leak as before). |
| same (nostrc-vpha: two `nostr_relay_connect()` calls racing on one relay both passed the unlocked "already connected?" check and both stored their connection, so the first leaked with its recv/send channels (the `nostr_connection_new` channels in groundhog-relay-wire) and a second pair of workers started; the connection is now published under the relay mutex, a dial that lost the race releases its own, a dial landing while the loop reconnects leaves the connection to that loop, and a reconnect adopts a connection a dial installed meanwhile; W23 review: a connection that was never stored in `relay->connection` (a lost, failed or adopted-over dial, or one finishing as the relay closes) is released without waiting for writer leases, which count leases on the connection the relay holds, so the adopt path could deadlock against a writer blocked on the adopted connection (B1) and a losing dial waited on the winner's writer (N1); `nostr_relay_close()` on a relay that is not connected answers the writes still queued (N6); `nostr_relay_write()`'s header says `@msg` is copied (transfer none, as implemented) and how a caller lets go of the answer channel) | libnostr | 1.1.2 | No further bump: folded into unreleased 1.1.2 (PATCH-level fixes and a documentation correction, no API/ABI change; the dial and reconnect hooks are in the private `relay-private.h`). |
| same (W23 review N3: `gnostr_subscription_new()` and `gnostr_pool_subscribe()` annotate `@filters` (transfer full), taken on success and kept by the caller on failure, as implemented; they said (transfer none), so a binding would free filters the core subscription now frees) | nostr-gobject | 2.2.1 | No further bump: folded into unreleased 2.2.1 (annotation correction to match behavior, no API/ABI change). |
| same (W23 review N2: gnostr's negentropy client no longer leaks a strdup'd copy of each NEG frame (`nostr_relay_write()` copies its message) and frees an answer Error already in the channel when the relay is closing) | gnostr | 0.1.0 | No bump: 0.1.0 is unreleased (only `gnostr-v0.1.0-preview`); the leak fix ships in 0.1.0. |
| groundhog 0.11.2 (nostrc-vpha: the account store's open worker frees the OpenSSL thread state SQLCipher leaves on it (`gh_store_thread_release_crypto()`, i.e. `OPENSSL_thread_stop()`) before it reports the store open; a GTask pool thread that ended after exit had run `OPENSSL_cleanup()` leaked it; the store library links OpenSSL::Crypto) | groundhog | 0.11.2 | No further bump: folded into unreleased 0.11.2 (PATCH-level leak fix, no feature or format change). |
| relayd ingress: `relay_ingress_finish()` commits a replay reservation on the clock it was reserved with (`reservation_now_ms`) instead of reading CLOCK_MONOTONIC (nostrc-3y8q: `relayd_ingress_security` injects mono = 1000000 and missed the duplicate when the Linux VM had been up under ~100 s; grelay on macOS reserved on GLib's monotonic clock, which excludes sleep, and committed on CLOCK_MONOTONIC, stretching its replay TTL by total sleep time) | relayd, grelay | untracked | No bump: neither has a project VERSION (packagers pass `NOSTR_SESSION_RELAYD_VERSION`); no API change; the TTL now starts at reservation, shorter by the storage time (milliseconds). |
| MDK 0.11 interop matrix (nostrc-a5u5): a separate MDK v0.11.0 driver and image (`tests/interop/mdk/driver-0.11`, adopted profile, contract 2 with profile negotiation and failure classes, redacted vectors), an MDK v0.9.0 expected-incompatible KeyPackage probe (`tests/interop/mdk/driver-0.9-probe`), opt-in `BUILD_MDK011_INTEROP` CTests `groundhog-mdk011-interop-*` (an MDK<->MDK control that must pass; adopted cases as XFAIL, reported Skipped), `mdk_driver_start_env()` in the test header `mdk-peer.h`, and the nightly `marmot-mdk011-interop` workflow | groundhog | 0.11.2 | No bump: test-only (a test, test headers, an opt-in CMake option, out-of-tree drivers and CI); no library, app or wire change. The MDK 0.8 driver and image are unchanged. |
| same (review fixes: the 0.11 driver and the 0.9 probe take marmot-app's feature registry and component set verbatim, checked against the pinned MDK source by `cargo test` in the image builds; White Noise's KeyPackage `client` tag; key-bearing GroupContext components redacted; a `-p` path matching no case fails; digest-pinned base images; per-run vectors) | groundhog | 0.11.2 | No bump: test-only, as above. |
| libmarmot 0.11.0 -> 0.12.0 (MINOR: MIP-04 encrypted-media-v2 and group image components 0x8002/0x8007, nostrc-u7cb) | libmarmot | 0.12.0 | MINOR bump: new public header `marmot-media.h` (`marmot_media_encrypt/decrypt`, imeta build/parse, `MarmotMediaReference`, the 0x8002 Blossom image and 0x8007 avatar URL codecs, `marmot_group_image_encrypt/decrypt`, avatar precedence), new error codes -152..-155 and `MarmotMessageResult.app_msg.epoch` (struct layout change: rebuild callers). Behaviour change: `marmot_encrypt_media()` (the pre-0.12 HMAC `marmot-media-key` format no other client reads) now returns `MARMOT_ERR_MEDIA_LEGACY_FORMAT` and is deprecated; `marmot_decrypt_media()` stays read-only. Vectors from MDK v0.11.0 in `tests/vectors/media/`. |
| same | marmot-gobject | 1.5.0 | MINOR bump, kept after review (nostrc-u7cb review L1). AGENTS.md "Component Versioning Policy" would make this MAJOR for a >= 1.0.0 component: `marmot_gobject_client_encrypt_media_async()` (documented as encrypting) now always completes with `MARMOT_ERR_MEDIA_LEGACY_FORMAT` through the statically linked libmarmot 0.12, and the installed headers expose libmarmot's `MarmotMessageResult` layout (`marmot-gobject-enums.h` includes `marmot-types.h`; `marmot_gobject_client_get_marmot()`). It stays MINOR because marmot-gobject has never been released (Latest release: Unreleased): no published 1.x ABI exists to break, and this manifest's precedent folds unreleased changes into the next declared version (rows for 1.2.0 and 1.4.0 above). The function is deprecated in its documentation, and its decrypt keeps reading stored legacy media (now requiring the plaintext hash). Before the first release, either 1.x is published with this behaviour as its baseline or the next incompatible change goes to 2.0.0. A v2 wrapper is nostrc-i7d1. |
| same | groundhog | 0.12.0 | MINOR bump: new `groundhog-mls-media` library (`gh-mls-media.h`: seal, Blossom upload/fetch through GhNetHttp, open, epoch check, imeta, native files only) for encrypted group attachments; not yet called by the app (the UI is a follow-up bead). Embeds libmarmot 0.12. No metainfo release entry: nothing user-visible changes. |
| libmarmot 0.12.0 review follow-ups (nostrc-u7cb: SONAME, 0x8007 three-way decode, `marmot_media_check_epoch()`, legacy reader requires the hash) | libmarmot | 0.12.0 | No further bump (unreleased 0.12.0). SONAME decision (review L2): while 0.x the shared library's SOVERSION is 0.MINOR (`libmarmot.so.0.12`, `libmarmot.0.12.dylib`) in both `CMakeLists.txt` and `meson.build`, MAJOR from 1.0. A 0.x MINOR may break the ABI (AGENTS.md: MINOR for a breaking 0.x change), and 0.12 does: `MarmotMessageResult` grew `app_msg.epoch`, so a 0.11-built caller's stack struct is 8 bytes short of what `marmot_process_message()` writes. With SOVERSION 0 a 0.12 library would have loaded under 0.11 binaries. |
| same | groundhog, marmot-gobject | 0.12.0, 1.5.0 | No further bump (unreleased): Groundhog's `gh-mls-media` review fixes (metadata flag, size before read, GVfs FUSE refused, wiped plaintext, reconciling epoch check) and the rebuild against the 0.12 SONAME. |
| same | gnostr | 0.1.0 | No bump (0.1.0 unreleased), and no user-visible change: the mls-groups plugin's media path (`gn-mls-media-manager.c`) calls `marmot_encrypt_media()`, which now refuses, but nothing reaches it -- the composer's attach button is created hidden, nothing enables it or handles `media-attach-requested`, and the media manager's upload/download have no callers (review N4). Porting it to v2 is nostrc-i7d1. |
| libmarmot 0.11.0 -> 0.12.0 (MINOR: W23 MDK review hardening and its W24 review follow-ups. nostrc-c7ho: `marmot_group_data_extension_deserialize()` reads MIP-01 only, the libmarmot 0.10.0 layout only from GroupData we stored (a Commit that leaves it byte-identical included), an Add to such a group re-encodes it as MIP-01 in the same Commit (new internal `mls_group_add_members_with_extensions()`), and MIP-01 v1 is read in both MDK encodings; nostrc-w285: `marmot_accept_welcome()` refuses for good only on a definitive not-found of its raw data (`MARMOT_ERR_STORAGE_NOT_FOUND`, was `MARMOT_ERR_STORAGE`) or of its KeyPackage, keeps the Welcome pending on any other storage error and when the failed state cannot be saved, and the sqlite and nostrdb backends report failed reads as errors, never as absent (documented in `MarmotStorage`); nostrc-2lrz: a group's kind:445 events are dated in order within a bounded lead (30 s for messages, 60 s at most), the new error `MARMOT_ERR_EVENT_RATE` refuses a Commit that cannot be, the Welcome rumor carries the Add Commit's created_at, and the floor is kept per nostr_group_id under the new `mls_kv` label `group_event_created_at`; nostrc-dkiq: in-tree tests of Commits sent as PrivateMessages) | libmarmot | 0.12.0 | MINOR: 0.x public behaviour change (a public decoder's accepted input narrowed, an error code changed) and a new error code; no wire, ABI or state-format change. Other W24 libmarmot bumps are reconciled by the integrator. |
| same | marmot-gobject, gnostr | 1.4.0, 0.1.0 | No bump: no source change; both link libmarmot statically and are unreleased. marmot-gobject passes libmarmot's error codes through: `marmot_accept_welcome_by_wrapper_id()` now returns `MARMOT_ERR_STORAGE_NOT_FOUND` for a Welcome whose raw data is gone (and storage errors otherwise), and a group change may return `MARMOT_ERR_EVENT_RATE` (retry in a second). |
| same (Groundhog: `GhStoreMarmot` classifies the new label `group_event_created_at`, keyed by nostr_group_id and never captured or restored by a group snapshot; the store test checks a rolled-back Commit leaves it raised. Tests only: the wire relay can refuse events dated too far ahead (`max_future_seconds`), and groundhog-mls-service publishes a burst of messages and a Commit through it. Re-review N5: GhMlsService stages a group change again after 1 s, up to 5 times, when libmarmot refuses its Commit with `MARMOT_ERR_EVENT_RATE`, then reports `GH_MLS_SERVICE_ERROR_BUSY`) | groundhog | 0.12.0 | Folded into the unreleased 0.12.0 (W24 media-v2 MINOR landed first; this slice alone would be PATCH 0.11.3): stores a new libmarmot label and retries a transient libmarmot refusal; no feature or format change. |
| libmarmot 0.12.0 (standalone proposals and SelfRemove, W24 nostrc-2um6: standalone Proposals of either wire format are authenticated in their epoch and kept for the Commit that references them (`MARMOT_RESULT_PROPOSAL` with the new `result.proposal`); SelfRemove 0x000a parsed, produced (`marmot_self_remove()`, `marmot_can_self_remove()`, `marmot_is_leaving()`), committed by reference (`marmot_commit_pending_proposals()`, `marmot_get_pending_proposals()`) and recognised when it removes us (`marmot_get_group_left()`); a SelfRemove-only Commit is any member's, an admin's SelfRemove is refused (admin policy hook for legacy 0xF2EE and adopted 0x8003); leaves advertise SelfRemove, adopted KeyPackages `[0x0008, 0x000a]`, new groups require it per MDK's LCD rule; new errors `MARMOT_ERR_LEAVING`, `MARMOT_ERR_ADMIN_CANNOT_LEAVE`) | libmarmot | 0.12.0 | Folded into the unreleased 0.12.0 (its MINOR bump landed with media v2; this slice alone is MINOR too): new public API and capability, a public struct growing at its end (`MarmotMessageResult.proposal`), new `mls_kv` labels (`mls_group_proposals`, `mls_group_leaving`) and record extensions (removal flags, pending-Commit trailer) that 0.11.0 cannot read, and a wire capability 0.11.0 lacks (it refuses standalone proposals and cannot join groups that require SelfRemove). The `MarmotMessageResult` growth is covered by the 0.12 SONAME (above). Error codes -67..-69 do not overlap 0.12.0's `MARMOT_ERR_EVENT_RATE` (-36) or the media codes. Compatibility notes in `libmarmot/README.md`. |
| same | marmot-gobject, gnostr | 1.5.0, 0.1.0 | No further bump: no source change; both link libmarmot statically and are unreleased, so their next releases embed 0.12.0. Neither reads `MarmotMessageResult.proposal` (a proposal result was ignored before and still is). |
| same (Groundhog: Leave sends a SelfRemove where the group supports it and the account is not an admin, else leaves on this device only with copy that says so (`gh_mls_service_leave_kind()`, `GH_MLS_GROUP_END_LEFT_DEVICE`, `gh_mls_leave_copy()`); "leaving" group state; others' leaves auto-committed after 1-4 s jitter; "member-left" signal and "<name> left the group" toasts; GhStoreMarmot classifies the two new labels as group state; MDK 0.8 harness cases `mdk-member-leaves`, `groundhog-leaves` and driver `leave_group`) | groundhog | 0.12.0 | Folded into the unreleased 0.12.0 (no further bump): encrypted groups stay behind `GH_FEATURE_ENCRYPTED_GROUPS` at 0, so no shipped build shows or runs this; the store change only widens the unused snapshot scope. |
| libmarmot 0.12.0 review fixes (W24 slice B review: H1 `MARMOT_ERR_PROPOSAL_UNKNOWN` for a Commit citing a missing proposal; M1 SelfRemove only where required_capabilities list it, else a PrivateMessage Remove request (`MarmotLeaveKind`, `marmot_can_self_remove()` gains `out_kind`); M2 typed, per-sender proposal slots (`mls_group_proposal_slot`); L1 groups made alone require nothing; L2 departing leaves excluded from the SelfRemove support check; L3 `marmot_cancel_leave()`; L4 `MarmotMessageResult.commit.departed_*`; still unreleased 0.12.0) | libmarmot, groundhog | 0.12.0, 0.12.0 | No further bump: folded into the unreleased libmarmot 0.12.0 and groundhog 0.12.0. Groundhog: held Commits wait for their proposal; leave kinds ADMINS, "leave-failed"; departures from Commit results; jitter grows with the group (behind `GH_FEATURE_ENCRYPTED_GROUPS=0`). |
| libmarmot 0.12.0 re-review fix (R1: `MarmotMessageResult.commit.committer_pubkey_hex`, so an application can bound its Remove requests when an admin's Commit keeps it; still unreleased 0.12.0) | libmarmot, groundhog | 0.12.0, 0.12.0 | No further bump: folded into the unreleased libmarmot 0.12.0 and groundhog 0.12.0. Groundhog makes a Remove request at most twice (GH_MLS_SERVICE_LEAVE_REQUESTS), then "not processed" and sending again; cancels a leave only on definitive errors (N4) (behind `GH_FEATURE_ENCRYPTED_GROUPS=0`). |
| same (rebase of W24 slice B onto slice C, nostrc-2um6 with nostrc-2lrz: SelfRemove proposals and `marmot_commit_pending_proposals()` Commits are dated through the group's created_at floor, the latter refused with `MARMOT_ERR_EVENT_RATE` like every Commit; Groundhog's departure Commit is staged again after that refusal without the admin check other group changes need, so a non-admin still commits a member's SelfRemove; test hooks `gh_mls_service_test_refuse_rate()`, `gh_mls_service_test_departure_failures()`; libmarmot test `test_departure_events_follow_the_floor`; MDK 0.8 harness case `groundhog-member-commits-leave`) | libmarmot, groundhog | 0.12.0, 0.12.0 | No further bump: folded into the unreleased 0.12.0 of each; no API, wire or state-format change beyond those rows (the hooks are `GH_MLS_TEST_HOOKS`-only). |
| libmarmot 0.12.0 (adopted-profile group admission and creation, W24 slice E, nostrc-qp24.5.1 / qp24.5.1.1. New `marmot_create_group_for_profile()` (account-proof via `MarmotAccountSignFunc`), `marmot_get_group_profile()` and `MarmotGroupProfile` (`marmot-group-profile.h`); Welcome join, persist/load and clone of adopted (MDK 0.11) groups with fail-closed GroupContext, capability, component and proof validation; serial format 4 for adopted states only; adopted KeyPackage `app_components` tag lists private-use ids only) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0 (MINOR for 0.x: new public API and an optional wire capability, the same release as slices G, C and B). Behaviour changes, all fail-closed: an adopted Welcome is opened by `marmot_process_welcome()` and joined when valid, else refused there with a specific error (`MARMOT_ERR_UNSUPPORTED`, `_EXTENSION_FORMAT`, `_VALIDATION`, `_KEY_PACKAGE_IDENTITY`, `_ADMIN_ONLY`, `_AUTHOR_MISMATCH`, `_KEY_NOT_FOUND`) instead of `MARMOT_ERR_MLS` on accept, and never listed as an invitation; a kind:444 rumor without `encoding` tag is read as base64 when it decodes to an MLSMessage Welcome; Commits in adopted groups are refused (`MARMOT_ERR_UNSUPPORTED`). Legacy groups: unchanged, still serial format 3. 0.11.0 cannot load an adopted (format 4) state. Adopted KeyPackage producer stays OFF by default. |
| same | marmot-gobject | 1.5.0 | No further bump (unreleased 1.5.0): no source, API or ABI change; it does not wrap the new calls. A rebuild picks up the libmarmot behaviour (adopted Welcomes joined or refused with a specific error). |
| same | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): no source change; it handles Welcome errors generically and publishes only legacy KeyPackages (producer OFF), so MDK 0.11 peers cannot invite it yet. Rebuild only. |
| same | gnostr | 0.1.0 | No bump (unreleased): rebuild only. |
| libmarmot 0.12.0 review fixes and integration with slices G, C and B (W24 slice E review H1, L1-L5, N1-N5: every adopted Commit is refused, our own removal included, and a group without GroupData has no admin; a malformed `0x0006` is adopted and refused, never legacy; a transient storage error at arrival leaves an adopted Welcome pending; serial format 4's profile byte is a private constant; LeafNode/ParentNode vector lengths are checked before allocating; relay URL hosts are refused wherever MDK's `url::Url` refuses them; a signed adopted rumor is refused. Integration: slice B's leave and proposal paths -- `marmot_self_remove()`, `marmot_can_self_remove()`, inbound standalone proposals, `marmot_commit_pending_proposals()` -- return `MARMOT_ERR_UNSUPPORTED` for adopted groups; every Commit producer, `mls_group_commit_by_ref()` included, installs through `group_install_checked()`; the adopted create dates its Welcomes and founding Commit through slice C's created_at floor; `welcome_open()` uses slice C's `refuse_welcome()` and `MARMOT_ERR_STORAGE_NOT_FOUND` split) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0. Legacy groups unchanged except fail-closed: a legacy state with no GroupData (pre-0.11.0 joins only) has no admin, so its privileged Commits are refused and a Remove request there is not committable. |
| same | groundhog | 0.12.0 | No further bump (unreleased): no source change. Leave in an adopted group is offered on this device only (`marmot_can_self_remove()` returns `MARMOT_ERR_UNSUPPORTED`, i.e. `GH_MLS_LEAVE_DEVICE_UNSUPPORTED`). Test expectation only: `groundhog-mdk011-interop-adopted-welcome` now expects libmarmot's arrival-time refusal "matching KeyPackage private key not found" instead of "welcome content decode failed" (nostrc-5yb3). |
| libmarmot 0.12.0, unreleased (member policy keyed by the group's wire profile, nostrc-6ukh/nostrc-prrl: `MarmotConfig.allow_unproven_members` now defaults to true and admits other members' leaves without the account proof only in LEGACY-profile groups (slice E's profile: pinned `MlsGroup.profile` LEGACY and no app_data_dictionary in the GroupContext; a group without GroupData is legacy, with no admin), in Welcome trees, our own Adds and inbound PublicMessage/PrivateMessage Commits; any other profile fails closed (no sender exemption; no Commit judged by the legacy rules, and none may change the profile: W24 review L3; one refusal in `marmot_commit_authorize()`, merged with slice E's); an Add-filled slot is privileged and a new identity claim, only the committer's UpdatePath renews a leaf (W24 review B1, security: a non-admin could take over a proof-less member's slot); a departure (slice B's SelfRemove-only Commit, any member's to commit, or a Remove a member sent for itself) only blanks its slot and is never a takeover: an Add that refills it is privileged and a new claim; the internal `mls_group_replace_members()` installs through `group_install_checked()`; a proof that does not verify is refused everywhere; new `allow_unproven_self` (default false) is the only way to make our own leaves without a proof; `MarmotGroupProfile` in `marmot/marmot-group-profile.h` (shared with slice E); new `marmot/marmot-members.h`: `MarmotMemberIdentity`/`marmot_get_group_member_identities()` (PROVEN/UNPROVEN/INVALID), `marmot_set_allow_unproven_members()`, `marmot_key_package_event_matches_member()` (kind 30443 or 443 evidence); `MarmotMessageResult.commit.committer_leaf` (next to slice B's `committer_pubkey_hex`); `MarmotMemberIdentity.welcome_signer` (the device the Welcome's sender vouched for, recorded at join); a refused competitor is stale only if it loses the ordering (L1); a Commit that removes its own committer is refused (RFC 9420 §12.2, W24 re-review A2: slice B's departure check, pinned by a test)) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0 MINOR (media-v2, the W23 hardening, SelfRemove and adopted admission above landed first); alone this would be MINOR: 0.x behaviour change of a documented default (members without the proof admitted in legacy groups; set `allow_unproven_members = false` for the 0.11.0 refusal), new public API and header, ABI change (`MarmotConfig` and `MarmotMessageResult.commit` grow). Callers that set `allow_unproven_members = true` to make their own unproven KeyPackages or groups must set `allow_unproven_self` instead. No wire or state-format change. Notes in `libmarmot/README.md`. |
| same | marmot-gobject, gnostr | 1.5.0, 0.1.0 | No bump (both unreleased): marmot-gobject's client now asks libmarmot for `allow_unproven_members = false` explicitly, which keeps its (and Gnostr's) behaviour (proofs required) across the new default; no API, ABI or behaviour change. Gnostr has no UI to mark unverified members yet (follow-up bead). |
| same (Groundhog: MDK-compatible membership by default, nostrc-6ukh, fixes nostrc-prrl: members without the account proof are admitted in legacy groups; each device is confirmed only from evidence in hand (the KeyPackage the account added it with, KeyPackages already fetched, the device's own key renewal, W24 review M1), with no network traffic by itself; a per-member Verify in Group Info looks kinds 30443/443 up on the discovery relays and the person's NIP-65 write relays only, never a group relay, even one that is also a discovery or write relay (if nothing else is left it says so and asks nothing), never kind 10051, never again by itself (W24 review H1, re-review A1); verdict and who added it kept in the encrypted store (`meta`, no schema change) and forgotten with the device or group (N3); Group Info marks the rest "Identity not verified" with "Added by …"; preference `only-join-verified-mls-groups` (default off; "every member's app proves their account") brings the refusal back; an admin's Commit refused for good is shown as such (`change-refused`, its cause recorded), never as a wait, kept across restarts with the read cursor behind it (L2, L4); the `gh_mls_service_test_allow_unproven_members()` test hook is gone (the MDK 0.11 interop test sets the preference instead)) | groundhog | 0.12.0 | No further bump: folded into the unreleased 0.12.0 MINOR (media-v2 landed first); alone this would be MINOR: new user-visible behaviour and a new GSettings key, still behind `GH_FEATURE_ENCRYPTED_GROUPS=0` (not flipped). |
| libmarmot 0.12.0, unreleased (White Noise groups admitted, group components read, W24 slice I, nostrc-qp24.5.2 and the read side of nostrc-m6tp: adopted admission accepts SelfRemove (`0x000a`) requirements, the agent text stream `0x8006` (decoded and validated exactly as MDK v0.11.0; libmarmot is a `receive` member only: a group requiring `send` or `fanout` is refused as unsupported, and when the component requires `receive` every member leaf must advertise its role capability `0xF2D1`) and encrypted media v2 `0x800b` (strict decoder; endpoint URLs judged three ways, as `0x8007`); the known components `0x8002`, `0x8005`, `0x8007` and `0x800b` are validated wherever present, required or not, as MDK does (`0x8005` required stays unsupported); adopted leaves and KeyPackages (producer still build-gated OFF) advertise extensions `0x0006 0xF2D1`, proposals `0x0008 0x000a` and components `0x8001 0x8003 0x8004 0x8006 0x8009 0x800b 0x800c`, what an MDK 0.11 marmot-app creator requires; groups libmarmot creates still require only `0x8001 0x8003 0x8004 0x8009 0x800c`; new header `marmot/marmot-group-components.h`: `MarmotAgentTextStreamPolicy` and `MarmotGroupMediaPolicy` codecs, `marmot_get_group_components()` (profile, Blossom image, URL avatar and its precedence, media policy, agent policy, read from the stored GroupContext)) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0 MINOR; alone this would be MINOR (new public API and header, a wider wire capability). Behaviour: broader, White Noise Welcomes are joined instead of refused `MARMOT_ERR_UNSUPPORTED`; stricter, an adopted GroupContext with malformed `0x8002`/`0x8005`/`0x8007`/`0x800b` state is refused even when no member is required to support the component (MDK does the same). No change to existing structs, no state-format change (adopted states stay serial format 4). Commits in adopted groups are still refused (slice H). |
| same | marmot-gobject, gnostr | 1.5.0, 0.1.0 | No bump: no source change; both link libmarmot statically and are unreleased. Rebuild only. |
| same (Groundhog tests only: MDK 0.11 harness case `groundhog-mdk011-interop-white-noise-welcome` -- a libmarmot adopted KeyPackage made in Groundhog's store passes MDK 0.11's KeyPackage parser and marmot-app's invite precheck, a White Noise-shaped group (`create_group` `white_noise`) is joined, kind 9 flows both ways, and the first MDK Commit is an XFAIL until slice H; driver-0.11 runs marmot-app's precheck before every `create_group`) | groundhog | 0.12.0 | No bump: test and harness only, no Groundhog source change; Groundhog still publishes only legacy KeyPackages (the adopted producer stays OFF). |
| libmarmot 0.12.0 review fixes, unreleased (W24 slice I review: M1 internal `mls_adopted_component_state_valid()`, the one component-state validator for admission and the AppDataUpdate path; L2 an avatar or media endpoint URL with an IP literal no WHATWG parser accepts is invalid state, not unverified; L4 GroupContext bytes zeroized on free; N3 decoder allocation failures reported as `MARMOT_ERR_MEMORY`; docs L1/N1/N2/N4) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0. L2 narrows accepted `0x8007`/`0x800b` state to what MDK v0.11.0 accepts (fail-closed, no API or format change); the rest is internal. |
| libmarmot 0.12.0, unreleased (KeyPackage transport lifecycle, W24b slice J, nostrc-0bdg: new `marmot_key_package_confirm_published()`, `marmot_key_package_sweep_expired()`, `marmot_key_package_has_private_key()`; the private material of older KeyPackages of the account's `d` slot is deleted only when a relay accepted a newer one (ACK-tied), a consumed non-last-resort KeyPackage's at the successful join, every one's at its Lifetime's not_after; a failed Welcome changes nothing; per-account record under the new `mls_kv` label `kp_life`, seeded from the store for older installs; the ADOPTED producer accepts the enrolled account proof (signer-only callers); a replacement kind:30443 is dated strictly after the slot's previous one; adopted kind:30443 `mls_ciphersuite` must be a singleton) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0 MINOR (new public API, behaviour change: until a caller confirms a publication, older private init keys are kept, as before, and they are now deleted on confirmation). No ABI or wire change; the MDK 0.8 producer emits the same events. Callers that never confirm keep older private material as before, bounded to the account's 32 newest KeyPackages (the oldest unconfirmed one goes first). |
| same | marmot-gobject, gnostr | 1.5.0, 0.1.0 | No bump (both unreleased): rebuild only. Their KeyPackage managers do not confirm publications yet: they keep older private material as before, bounded to the 32 newest (follow-up bead). |
| same (Groundhog KeyPackage transport, nostrc-0bdg: KeyPackages published to the account's kind-10002 write-capable relays only (no longer to its 10050 inbox relays); an invitation looks the 10002 up on the discovery relays and the KeyPackage up on the invitee's write-capable relays only, never on the group's relays; the first relay OK confirms the replacement in libmarmot; expired KeyPackages swept; a rotation asked for while a publish is in flight is no longer lost; a join's replacement waits while other received invitations are pending (store cursor `mls/key-package-joined`); adopted producer compile-gated behind libmarmot's MARMOT_ENABLE_ADOPTED_KEY_PACKAGE_PRODUCER) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): behaviour and privacy fixes in the MLS service, which the executable wires only with GH_FEATURE_ENCRYPTED_GROUPS; no store schema change (`kp_life` is an account-scoped `mls_kv` label, kept out of group snapshots). |
| libmarmot 0.12.0, unreleased (W24b slice J review fixes, nostrc-0bdg: new `marmot_key_package_next_expiry()`; new optional `MarmotStorage.delete_key_package_info` hook appended at the end of the struct, implemented by the memory, SQLite and nostrdb backends, so a retired KeyPackage's info row goes with its private material; the SQLite backend sets `PRAGMA secure_delete=ON`; an adopted kind:30443 whose `mls_extensions`/`mls_proposals` are not exactly the leaf's capabilities is refused, as MDK 0.11 refuses it) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0 MINOR. The struct grew at its end (custom storage backends must be rebuilt, as for the 0.7.0 transaction hooks); no wire or state-format change. |
| same | marmot-gobject, gnostr | 1.5.0, 0.1.0 | No bump (both unreleased): rebuild only; their SQLite store now erases deleted rows. |
| same (Groundhog: every KeyPackage replacement -- lifetime, rotate, join -- held while an invitation is pending, capped at 7 days and before the current one's not_after, store cursor `mls/key-package-held` replacing `mls/key-package-joined`; the expiry sweep runs at start and on its own timer; onboarding offers, with consent, a first kind-10002 relay list when discovery found none; Preferences > Network > Encrypted Groups shows the KeyPackage state with [Set Up]; GhStoreMarmot implements `delete_key_package_info`) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): new user-visible onboarding choice and Preferences row; the MLS parts run only with GH_FEATURE_ENCRYPTED_GROUPS, and the relay-list offer only then. No store schema change. |
| libmarmot 0.12.0, unreleased (W24b slice J re-review nits, nostrc-0bdg: GREASE extension ids are left out of the `mls_extensions` match, as MDK does; the SQLite backend checkpoints and truncates its WAL after deleting a private key) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0; no API, ABI, wire or state-format change. |
| same (Groundhog re-review R1-R3: the kind-10002 offer needs every discovery relay to answer, and every publish target is checked for an existing list before anything is signed (new `GhRelayListSetup`); the first run is offered it on the onboarding result page; a list without write relays can have the chosen relays added, every other tag kept; Preferences shows the held and no-write-relay states; GhMlsService gains the `key-package-held` property) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0); no store schema change. |
| same (Groundhog final review: the publish targets are asked again for an existing kind-10002 after the signer answers, right before publishing; adding write relays to an existing list is an opt-in switch, off by default) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0); no store schema change. |
| libmarmot 0.12.0, unreleased (Commits in adopted-profile groups, W24b slice H, nostrc-qp24.5.1.3; fixes nostrc-u9kv. An adopted group's Commits are judged by its components against the candidate parent instead of being refused: admin-policy 0x8003 (a non-admin commits only a self-update or a SelfRemove-only Commit; every by-reference proposal but SelfRemove is an admin's of its source epoch; an admin cannot SelfRemove), every added leaf's 0x8009 proof verifies, only the committer's UpdatePath renews a leaf; draft-10 AppDataUpdate 0x0008 applied by value and by reference as MDK's pinned OpenMLS applies it (full replacement or removal, one operation per component, the dictionary extension re-appended last), every changed component validated as MDK validates it (slice I's `mls_adopted_component_state_valid()`, the validator admission uses; a disband `MARMOT_ERR_UNSUPPORTED`), MDK's lifecycle transition rules, the epoch entered checked by `mls_group_profile_check_entered()`; GroupContextExtensions, Update and PSK proposals refused in adopted groups. Removal of our own leaf, the retained-parent convergence and the created_at floor work for adopted groups. Our producers: Add (adopted KeyPackages), Remove (with the 0x8003 update a removed admin needs), metadata as 0x8001/0x8003/0x8004 AppDataUpdates, self-update, SelfRemove leave and commit. Routing: `MarmotMessageResult.commit.routing_changed`/`previous_nostr_group_id`, new `marmot_get_group_routing()`, old addresses still route (new `mls_kv` labels `nostr_group_id_alias`, `nostr_group_id_history`), the created_at floor carries over. nostrc-u9kv: a Commit the group would refuse draws no created_at. Also a pre-existing MLS bug fixed: the secret tree has the canonical (truncated) tree's width (RFC 9420 §7.7, §9), so messages after the rightmost member left decrypt with OpenMLS/MDK) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0 MINOR (alone MINOR for 0.x: new capability and public API, `MarmotMessageResult.commit` grows at its end, covered by the 0.12 SONAME). Wire: adopted groups now evolve; legacy groups unchanged except the secret-tree width fix, which changes the leaf secrets of epochs whose live tree has a blank right edge: libmarmot 0.12.0 matches RFC 9420 and MDK, earlier libmarmot does not, and the two cannot read each other in every such epoch until the right edge refills (libmarmot never truncates its live tree). libmarmot 0.11.0 was never released (the only shipped libmarmot, 0.1.0 in gnostr-v0.1.0-preview, was already wire-incompatible), so no deployed member or Groundhog user is affected. Persisted states of the old width still load. Notes in `libmarmot/README.md`. |
| same | marmot-gobject, gnostr | 1.5.0, 0.1.0 | No further bump: no source change; both link libmarmot statically and are unreleased. They create and join legacy groups only. |
| same (Groundhog: test hook `gh_mls_service_test_create_adopted_group_async()` (GH_MLS_TEST_HOOKS only) creates an adopted group with given adopted KeyPackage events; MDK 0.11 harness case `groundhog-mdk011-interop-adopted-commits` -- Groundhog and an engine-default MDK 0.11 peer exchange messages and Commits both ways -- and driver-0.11 `peer_new` option `config: engine-default`) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): no user-visible change; Groundhog offers no adopted groups yet (adopted KeyPackage producer OFF). |
| libmarmot 0.12.0 slice H review fixes, unreleased (W24b slice H review, CHANGES-REQUIRED, nostrc-jnnr; rebased on slice I: M1 MDK v0.11.0's lifecycle transition rules (`validate_group_lifecycle_transition`: 0x800c cannot be un-required, no redundant or by-reference lifecycle update, the enablement inline and alone) refuse what MDK refuses; MC the AppDataUpdate path uses slice I's `mls_adopted_component_state_valid()`, so valid 0x8006/0x800b updates are followed; L1 a Commit removing our own leaf is judged whole (its public result through the resulting-epoch check and the full authorization, legacy groups too) before it ends the group for us, new internal `mls_group_commit_public_result_by_ref()`; L2 new `MARMOT_ERR_COMMIT_REFUSED` (-53) for an adopted group's authenticated admin's Commit of the current epoch refused for good; L3 a removal of a component with no state is a no-op and up to 65536 AppDataUpdates (one per id) are applied, as MDK and its OpenMLS do; N5 an address a group returns to leaves its routing history) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0 MINOR (a new error code is additive). Behaviour: stricter where MDK is (lifecycle), looser where MDK is (absent removals, more than 16 updates), and an adopted admin's refused Commit reports `MARMOT_ERR_COMMIT_REFUSED` instead of its specific error (`marmot_commit_judge()` keeps that for tests). |
| same | marmot-gobject, gnostr | 1.5.0, 0.1.0 | No bump: no source change (gnostr's error mapping falls back to its generic message for the new code); unreleased. |
| same (Groundhog: an adopted group's admin's Commit refused for good is "change-refused" with the new cause `GH_MLS_REFUSAL_UNFOLLOWABLE` (its copy, kept across restarts as stored cause 2), not a silent wait; MDK 0.11 harness case `white-noise-welcome` passes for real -- Groundhog follows a White Noise group's Commit and MDK follows Groundhog's) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): Groundhog offers no adopted groups yet; the stored refusal record gains cause 2, which older builds ignore. |
| libmarmot 0.12.0 slice H re-review fixes, unreleased (W24b slice H re-review, APPROVE-WITH-NITS, nostrc-jnnr: R1 a Commit removing our leaf is judged with absent account proofs allowed, invalid ones refused, so a proofs-required member of a legacy group still learns its removal; R2 the proposal application sort is a stable linear pass and a Commit of more than `MLS_COMMIT_MAX_PROPOSALS` (65536 + 1024) proposals is refused while parsed -- a member's Commit of 40,000 AppDataUpdates then 4,000 Adds took 1.8 s before authorization (61 times the same proposals in application order), now 0.03 s, the same as in order; R3 tests of an unauthenticated admin Commit and of a by-reference enablement; R5 the removed member checks the UpdatePath's parent-hash chain) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0. Stricter only for Commits no client sends (over the proposal bound, a bad parent hash). |
| same (Groundhog: re-review R4 -- the change-refused copy for a broken proof or an unfollowable change says messages are unreadable only if other members accepted it; once every other member is read at the group's epoch after the refused Commit, the refusal and its cursor hold are released) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0). |
| W25 test reliability, tests and the pre-push gate only (nostrc-7c1v: the macOS stage reruns a failed test once through `scripts/linux-gate-smoke.sh`; flake fixes nostrc-glzv `nip55l_dbus_contract`, nostrc-dha3 `test_connection_tls_no_resumption`, nostrc-79mi `test_nostr_gobject_subscription_eose_order`, nostrc-8kb5 `relayd_session_relay_storage`) | nip55l, libnostr, nostr-gobject | 0.5.1, 1.1.2, 2.2.1 | No bump: test harnesses and developer scripts only; no shipped source, API, ABI or behaviour change. relayd (`apps/relayd/`, tests only) declares no component version. |
| groundhog 0.12.0, unreleased (nostrc-juhs: the account's own Commit that libmarmot merges on its relay echo, before the relay's OK, is attributed to the account, so the devices it adds keep "added by" instead of losing it for good; libmarmot reports no committer for that echo, as documented. Tests: the wire relay can hold its OKs back (`hold_oks`, `wire_relay_release_oks()`); groundhog-mls-service `/groundhog/mls-service/own-commit-echo-before-ok`) | groundhog | 0.12.0 | No further bump: folded into the unreleased 0.12.0 (alone PATCH: a bug fix, no API, wire or state-format change; one more pending-Commit read, which loads the group's MLS state, per group event while a Commit of ours is out (`group->round` or `pending_commit`), none otherwise; encrypted groups stay behind `GH_FEATURE_ENCRYPTED_GROUPS=0`). libmarmot unchanged. |
| libmarmot 0.12.0, unreleased (W25 slice K, nostrc-lf62: one KeyPackage `d` slot per profile -- the MDK 0.8 slot keeps its `kp_slot` label, the adopted one is `kp_slot_adopted` -- so publishing both formats no longer has one replace the other on relays; `marmot_key_package_confirm_published()` retires only the confirmed profile's older KeyPackages and the bounded record keeps each profile's newest confirmed one (a `kp_life` flag bit; older entries read as MDK 0.8); new `marmot_key_package_next_expiry_for_profile()`; the adopted producer now on by default, its CMake option renamed `MARMOT_ADOPTED_KEY_PACKAGE_PRODUCER` (the old `MARMOT_ENABLE_...`, default OFF, is ignored so stale caches cannot keep it off) / meson `adopted_key_package_producer` default true) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0 MINOR (new API, build default and lifecycle behaviour; no ABI or group-state change; `kp_life` stays compatible). |
| same | marmot-gobject, gnostr | 1.5.0, 0.1.0 | No bump: no source change. Neither calls the adopted producer (gnostr still publishes MDK 0.8 KeyPackages only; its non-chat inner kinds, nostrc-ruwy, block that), so the ON default changes nothing they publish. |
| same (Groundhog, nostrc-lf62, nostrc-8u53, nostrc-lse9: GH_MLS_ADOPTED_KEY_PACKAGES follows libmarmot's gate, now ON; the service publishes an adopted and an MDK 0.8 KeyPackage, each with its own publish, ACK, cursor (`mls/key-package` key `adopted` beside the MDK 0.8 one's `""`) and hold, the adopted made first so the MDK 0.8 one stays the newest; a join rotates the joined group's format; New Group makes an adopted group when every invitee has an adopted KeyPackage and an MDK 0.8 one otherwise, says so, and offers the choice when invitees share no format (`GH_MLS_SERVICE_ERROR_MIXED_PROFILE`); an Add needs the group's format (`GH_MLS_SERVICE_ERROR_PROFILE_MISMATCH`, refused in Group Info first); new `gh_mls_group_get_adopted()`, `gh_mls_service_get_key_package_id_for_format()`, `GhMlsServiceConfig.legacy_key_packages_only`; invitee states READY_ADOPTED_ONLY and READY_LEGACY; the test hook `gh_mls_service_test_create_adopted_group_async()` is gone) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): MLS service and UI behaviour, wired into the executable only with GH_FEATURE_ENCRYPTED_GROUPS, which stays 0; no store schema change (cursors are rows of the existing table). |
| same (MDK 0.11 harness: driver-0.11 `fetch_key_package` chooses per `d` slot as marmot-app does and takes `discover` (the author's kind 10002 write relays); `groundhog-invites-mdk`, `mdk-invites-groundhog` (+ `-gui`, the real invitations dialog), `adopted-welcome` pass) | tests only | — | No bump: test driver and harness only. |
| libmarmot 0.12.0 slice K review fixes, unreleased (W25 slice K review, CHANGES-REQUIRED: new `marmot_key_package_slot()`, `marmot_key_package_retire_profile()`, `marmot_key_package_last_used_profile()` (N1; account-scoped `mls_kv` label `kp_used`); `active` per profile (N3); the old CMake option name reported once and unset (N2)) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0 MINOR (additive API; no ABI or group-state change). |
| same (Groundhog: review M1 -- an adopted replacement leaves the MDK 0.8 one due, persisted, until it goes out; M2 -- `gh_mls_service_create_group_in_format_async()` and `GH_MLS_SERVICE_ERROR_FORMAT_CHANGED`, New Group creates the format it showed or nothing and checks again; L1 -- setting `mls-legacy-key-packages` (b, true; Preferences "Let people using older Marmot apps invite me"; privacy charter amendment 2026-10-01): off withdraws the MDK 0.8 KeyPackage (NIP-09) and retires its keys after a relay's OK; L2 -- the MDK 0.8 KeyPackage's proof judged in the READY state; N1 -- a join rotates the format libmarmot recorded as spent) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): new schema key (additive) and service API, behaviour behind GH_FEATURE_ENCRYPTED_GROUPS (still 0); no store schema change. |
| libmarmot 0.12.0 slice K re-review fix, unreleased (W25 slice K re-review M4: new `marmot_key_package_reserve_created_at()`, a `created_at` from the account's KeyPackage clock in the existing `kp_life` record) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0 MINOR (additive API; no record format, ABI or group-state change). |
| same (Groundhog: M4 -- the withdrawal's NIP-09 request is dated from that clock, so never before the newest MDK 0.8 KeyPackage, and carries an `e` tag per MDK 0.8 KeyPackage event id published this run beside the `a` address; L3 -- only a definitive not-found of the slot counts as never published, any other storage error keeps the keys and retries; N4 -- the Preferences switch is shown only when the adopted producer is built (new `GH_PREFERENCES_FEATURE_ADOPTED_KEY_PACKAGES`, `GROUNDHOG_HAVE_ADOPTED_KEY_PACKAGES`); N5 -- the charter amendment says the deletion request itself is public and lasting. Tests only: the wire relay can honour NIP-09) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): no schema, store or API change beyond an additive Preferences feature bit; behaviour behind GH_FEATURE_ENCRYPTED_GROUPS (still 0). |
| libmarmot 0.12.0, unreleased (W25 slice M: nostrc-scki -- a Welcome whose nostr_group_id is another held group's current address or routing alias is refused for good with `MARMOT_ERR_PROTOCOL_GROUP_MISMATCH` before any of its state is stored, on accept, and already on arrival for an adopted Welcome (its address is signed); nostrc-8ndz -- new `marmot_get_self_remove_requirement()` and `marmot_require_self_remove()`, an admin's GroupContextExtensions Commit adding SelfRemove (0x000a) to a legacy group's required_capabilities once every leaf advertises it, as MDK 0.11's `upgrade_group_capabilities()`; adopted groups refused with `MARMOT_ERR_UNSUPPORTED`) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0 MINOR (two additive functions, no struct change). Behaviour: stricter on Welcomes only where accepting would misroute another group's traffic. Wire: the new Commit is an ordinary MIP-01 GroupContextExtensions Commit, which libmarmot and MDK 0.8 already follow (MDK 0.8 harness case `groundhog-requires-self-remove`). |
| same | marmot-gobject, gnostr | 1.5.0, 0.1.0 | No bump (both unreleased): no source change; rebuild only. |
| same (Groundhog, W25 slice M: nostrc-ms4d -- an adopted group follows its signed 0x8004 routing: it reads and publishes at the current address and relays (Commits too, no longer to the relay table), and keeps reading each address a routing change left, at the relays it had then, until the group is two epochs past it or 7 days later (`GH_MLS_SERVICE_ROUTING_RETAIN_S`), across restarts (new store `meta` record `mls-routing:`, written in the Commit's transaction); each relay is asked only for the addresses it carried (one relay scope per address set), so a dropped relay never learns the new address; `gh_mls_group_dup_read_relays()`; Verify excludes those relays too. nostrc-scki -- `GH_MLS_SERVICE_ERROR_ADDRESS_TAKEN` and its copy. nostrc-8ndz -- an admin of a legacy group with another member commits the SelfRemove requirement on its own once every member supports it, so non-admins can leave without an admin; test hook `gh_mls_service_test_set_self_remove_upgrade()`; MDK 0.11 harness case `routing-rotation` with driver-0.11 command `update_routing` and CMake cache variable `MDK011_INTEROP_IMAGE`) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): the MLS parts run only with GH_FEATURE_ENCRYPTED_GROUPS; additive public API and error code; one new `meta` key kind, no schema change. The automatic SelfRemove Commit is new background behaviour in legacy groups Groundhog administers. |
| libmarmot 0.12.0, unreleased (W25 slice M review fixes: nostrc-zbmb -- every Add's KeyPackage leaf must support what the group requires (RFC 9420 12.1.1, 7.2): our Adds refuse one with the new `MARMOT_ERR_KEY_PACKAGE_CAPABILITIES` (-54) before anything is staged, an inbound Commit adding one is refused; nostrc-8ndz -- the Add bringing a legacy group created alone its second member also requires SelfRemove in the same Commit when every leaf supports it (MDK's creation rule), new `MarmotConfig.keep_first_add_permissive` (appended) to keep it permissive; test-only globals `mls_test_allow_unsupported_adds`, `mls_test_leaf_without_self_remove` in the internal MLS headers) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0 MINOR (additive error code; `MarmotConfig` grew at its end, rebuild callers, as for `allow_unproven_self`). Behaviour: stricter on Adds exactly where OpenMLS/MDK are (a split before); groups created alone now require SelfRemove from their first Add when everyone supports it. |
| same | marmot-gobject, gnostr | 1.5.0, 0.1.0 | No bump (both unreleased): no source change; their Adds now refuse an incompatible KeyPackage and, for a group created alone, the first Add requires SelfRemove when everyone supports it. Rebuild only. |
| same (Groundhog, W25 slice M review fixes: SelfRemove required at the first Add; a one-time background upgrade only for groups this device created that lack it (store record `mls/o/`), once caught up, after 10 min to 6 h, 30 min apart across groups; the admin's own changes queue behind an automatic Commit instead of failing BUSY; `GH_MLS_SERVICE_ERROR_INVITEE_UNSUPPORTED` and copy; the read cursor follows the current relays, an earlier address's relay is dropped after 3 failures in a row; invite lookups avoid every read relay; copy and error-mapping nits; test hooks `gh_mls_service_test_set_permissive_groups()`, `gh_mls_service_test_set_upgrade_window()` replace `gh_mls_service_test_set_self_remove_upgrade()`) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): the MLS parts run only with GH_FEATURE_ENCRYPTED_GROUPS; one new cursor-table key kind, no schema change. |
| libmarmot 0.12.0, unreleased (W25 slice M re-review R3: the test-only switches `mls_test_allow_unsupported_adds` and `mls_test_leaf_without_self_remove` exist only with `MARMOT_TEST_HOOKS`, a new CMake option defaulting to `BUILD_TESTING` (meson: the `tests` option); a build without tests compiles them out) | libmarmot | 0.12.0 | No further bump: build-only, no API, ABI, wire or state change; the switches were never public API. |
| same (Groundhog, W25 slice M re-review R1, R2: a group without the "created here" record counts as joined -- no inference from the tree -- so the background SelfRemove upgrade runs only in groups this device recorded as created; tests: a joined group, even as admin, is never upgraded; a record-less one neither) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0). |
| libmarmot 0.12.0, unreleased (group image write side, W25 slice L, nostrc-m6tp: new `marmot_update_group_blossom_image()` and `marmot_update_group_avatar_url()` in `marmot-group-components.h`, admin-only full-replacement AppDataUpdates of 0x8002/0x8007 through slice H's adopted Commit path (`mls_group_commit_adopted()`, `group_install_checked()`, the receivers' precheck), the state validated with `mls_adopted_component_state_valid()` first; clearing writes the canonical empty state, never a Remove (MDK's empty `AppGroupImageInput`); one libmarmot transaction each; a legacy group is `MARMOT_ERR_UNSUPPORTED` (libmarmot writes no MIP-01 image fields). Adopted leaves still do not advertise 0x8002/0x8007 (KeyPackage shape unchanged; follow-up bead) | libmarmot | 0.12.0 | No further bump (unreleased 0.12.0 MINOR already covers new public API). No ABI change to existing symbols. |
| same | marmot-gobject, gnostr | 1.5.0, 0.1.0 | No bump (both unreleased): no source change; they do not wrap the new calls. Rebuild only. |
| same (Groundhog, W25 slice L, nostrc-q3a6 and nostrc-m6tp: encrypted group attachments and the group picture. Store schema v5 (`messages.mls_epoch`, the authenticated source epoch; `message_media`, MLS attachment cache identities bound to their messages and purged with them; `group_images`); `gh_store_mls_media_file_id()`, `gh_store_media_put_id()/get_id()`, `gh_store_group_image_*()`; `GhStoreMessage`/`GhStoreOutgoing` grew trailing fields. `GhMessage` attachment descriptors (`gh-mls-imeta.c`, libmarmot's strict v2 parser). `gh_mls_service_send_with_imeta()` (epoch checked in the send transaction, `GH_MLS_SERVICE_ERROR_EPOCH_CHANGED`), `gh_mls_service_get_components()`, `_set_image_async()`, `_clear_avatar_url_async()`, `_get_adopted()`. New `groundhog-mls-files` (`GhMlsAttachments`: downloads only on request, cache, own locators then the group's verified 0x800b servers, reseal on an epoch change, neutral sent names, the picture fetched on request and set by admins with a keyed Blossom upload). `gh_blossom_client_upload_keyed_async()`. The window: MLS conversations get the attach button and sheet through the attachment UI's group delegate (`gh-mls-attachment-ui.c`), one card per file with the rejected-reference note, sanitized Save As names, GVfs FUSE paths refused for every offered file; Group Info shows the picture (URL avatars never loaded; legacy groups say they can't have one) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0 MINOR already covers new features; the store migration v4 -> v5 is forward-only like v4). Behind `GH_FEATURE_ENCRYPTED_GROUPS` (still 0) for users. |
| same (tests only, W25 slice L: MDK 0.11 harness case `groundhog-mdk011-interop-white-noise-media` -- MIP-04 encrypted-media-v2 both ways between MDK 0.11 and Groundhog through a local Blossom fixture; driver-0.11 commands `send_media`/`open_media` with marmot-app's media KDF, AAD and imeta writer under parity tests, `sync` results carry inner tags; `test_attachment_ui` covers the group delegate and the GVfs refusal) | groundhog | 0.12.0 | No bump: test and harness only; the driver is not a shipped artifact. |
| libmarmot 0.12.0, unreleased (W25 slice L review fixes: new `marmot_update_group_media_policy()` (marmot-group-components.h), an admin's full-replacement AppDataUpdate of the 0x800b encrypted-media policy through the same transactional producer path as the picture; the producer's state check documented as defence in depth (review N3)) | libmarmot | 0.12.0 | No further bump (unreleased 0.12.0 MINOR covers new API). |
| same (Groundhog, W25 slice L review fixes: M1 a group picture's keyed upload goes only to group media servers whose host is public, connected public-only (`GhNetHttpRequest.public_only`, `gh_blossom_client_dup_public_servers()`), after a confirmation naming every server and what it learns; L2 honest legacy copy; L3 every server Download or Show Picture may ask is named; L4 Save As takes its extension from the bytes or declared type and never keeps a launcher or executable one; L5 Remove Picture confirmed; L1 adopted-group picture tests (test hook `gh_mls_service_test_set_media_policy_async()`); N1 the attach button follows the shown group and the composer's send rule; N2 more bidi/separator characters sanitized; N4 accessible label and announcement; N9 strdup for libmarmot-freed fields) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0). |
| same (Groundhog, W25 slice L re-review nits, nostrc-6tt9: R1 Save As keeps no dot of the sender's stem without an extension of its own (`holiday.desktop.bin` is `holiday_desktop`) and never a leading one; R2 the attach button's group follower is the attachment UI's own, connected for the window (`GhAttachmentUiGroups.watch`, new optional member; gh-mls-attachment-ui.c no longer connects a non-GObject); R3 the keyed-upload DNS-rebinding test; R4 `gh_mls_attachments_set_picture_async()` takes the hosts the admin confirmed and uploads only when they are still the group's, else `GH_MLS_SERVICE_ERROR_SERVERS_CHANGED` and Group Info asks again. Ported onto slice K: tests make adopted groups through `gh_mls_service_create_group_async()`, legacy ones with `world_legacy_only`) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): API changes are to unreleased W25 functions and an appended enum value; behaviour behind GH_FEATURE_ENCRYPTED_GROUPS (still 0); no schema change. |
| libmarmot 0.12.0 adopted convergence, unreleased (W25 slice N, nostrc-w1m0: the states and Commits of the last five epochs retained in the `mls_group_parent` record, with a new trailer; Commits off the canonical branch retained as bounded candidates; every input resolves the branches as MDK 0.11 does -- depth with the bounded witness boost, quorum, witness score, privileged, committer, digest -- by linear advance, multi-Commit extension or reorg; witnesses incl. candidate states' messages; losing-branch messages `MARMOT_MSG_STATE_EPOCH_INVALIDATED`; a superseded pending Commit retained, unconfirmed; nostrc-yuj2's early reduction of the parent removed. New: `MarmotMessageResult.convergence` (the struct grows at its end), `MARMOT_ERR_RESOURCE_REFUSED` (-55); the memory backend's `save_message` updates by id) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0 (MINOR for 0.x: new API, and behaviour/storage changes called out in the README changelog -- a losing Commit is retained, the tip epoch may go down, the parent record's new trailer is unreadable to 0.10.0/0.11.0, five epochs of full state are kept: the adopted forward-secrecy tradeoff). |
| same (Groundhog: a libmarmot result reporting a branch change refreshes the group as a Commit does; MDK 0.11 matrix case `concurrent-commits`) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): no API, settings or store-format change. |
| same | marmot-gobject | 1.5.0 | No further bump (unreleased 1.5.0): no source change; it rebuilds against libmarmot 0.12 (SONAME 0.12) and does not expose the new result fields yet. |
| same, review fixes (W25 slice N review 2026-09-30: H1 the candidate bounds apply to losing Commits only, after selection, evicting the least likely -- a Commit that becomes canonical, a linear advance included, is never refused for capacity, and `MARMOT_ERR_RESOURCE_REFUSED` (-55) is the arriving Commit evicted, retryable; H2 new `MARMOT_ERR_COMMIT_RETAINED` (-56) for a Commit retained as a losing candidate, so callers retry held events; M1 a candidate branch's held message is answered from a per-instance cache of the rebuilt states, or from its sender data alone when its leaf witnesses already; M2 new optional `MarmotStorage.messages_in_epochs` (memory and SQLite backends; appended at the end), a reorg reads only the superseded epochs; L1 a Commit's parent is the retained state its MLS authentication succeeds against; the retained-parent trailer marker is now 0xC2 -- witnesses carry their leaf, branch secrets their sender-data secret -- the unreleased 0xC1 is not read) | libmarmot | 0.12.0 | No further bump: folded into the unreleased 0.12.0 (MINOR for 0.x already: a new error code and an appended optional storage op are new API; the losing-Commit result changes from -64 to -56, called out in the README changelog). |
| same (Groundhog, nostrc-xrza: a Commit retained as a losing candidate retries the held events, coalesced to one pass per 250 ms for relay deliveries; a Commit refused for capacity is held, never junk, and keeps the cursor behind it once dropped; messages a branch change withdrew are marked "This message was withdrawn when the group resolved a conflict" -- in the model, the message row and every list text, stored in `seen` namespace 6 (no schema change) and restored -- and the shown group says what the change undid (signal `conflict-resolved`); the account's own messages are stored in libmarmot's store too (`marmot_save_created_message()`) so their withdrawal is reported; `messages_in_epochs` for its libmarmot store) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): new UI text and a new `seen` namespace value, no settings or schema change. |
| same | marmot-gobject | 1.5.0 | No further bump (unreleased 1.5.0): documentation only (the new error codes it passes through). |
| same, re-review fixes (W25 slice N re-review, APPROVE-WITH-NITS: N3 the rebuilt candidate states are cached by the tip, retained states and candidates they came from, not the record's bytes, so a late message keeps them, and dropped when the tip or the candidate set changes; `MarmotStorage.save_message` documents that libmarmot reads back only id, group, epoch and state, so a storage may keep less) | libmarmot | 0.12.0 | No further bump (unreleased 0.12.0): no API or storage-format change. |
| same (Groundhog: N1 a held event ages out only once the group's epoch is `GH_MLS_SERVICE_JUNK_AFTER_EPOCHS` (6, past Marmot's max_rewind_commits) beyond the one it was held at, not after three Commits, and one that aged out is held again, silently, if fetched again -- `GH_MLS_SERVICE_JUNK_AFTER_COMMITS` is gone; N2 GhStoreMarmot keeps no plaintext in libmarmot's message rows -- ids, group, epoch, state, times, kind, and the inner event's id in place of the content; no tags, kind 445 or author -- and store schema 6 scrubs rows stored before and indexes messages by (group, epoch)) | groundhog | 0.12.0 | No further bump (unreleased 0.12.0); store schema 5 -> 6 (a forward migration: a store opened by this build cannot be opened by an older one). |
| gnostr-signer crash fixes found in the White Noise device smoke (nostrc-n98j): secure-memory allocator mismatches (Keychain get_secret, accounts_store, backup/export/recovery sheets, onboarding import, multisig), accounts_store_list entries double-freed by callers, approval/confirm dialogs reporting two decisions, the AdwDialog ::closed chain-up crashing on libadwaita 1.5, account listing reading secrets (now secret_store_has_secret(), no Keychain prompt) | gnostr-signer | untracked (meson 0.1.0, unreleased) | No bump: not a manifest component and unreleased; bug fixes only, no API change. Reviews: docs/reviews/signer-n98j-review*-2026-10-01.md. |
| W26 slice E relay and signer UX (nostrc-mi1z, -a4po, -q74l, -0srb): inline relay editing for 10050/10002 with consent and never-clobber check, signer Cancel and vanish detection, key-package state in Preferences, group rename from header. Review fixes: F1 `GhAccountRelays` inbox event id/created_at accessors used for the 10050 edit base instead of NULL/0; F4 NIP-01 same-timestamp tie-breaking in `other_list()`. | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): new Preferences UI, no public API, storage or wire-format change. |
| Groundhog presents White Noise 2-member Marmot (MLS) groups as ordinary DMs (W26 slice A, nostrc-fmbt, nostrc-y4wm): `GhConversation.is_direct` property and `mls_peers` for MDK 0.11 DM shape (`!name && members == 2`); protocol signifier badges (Marmot / NIP-17) on conversation rows and the info dialog; `GhPrivacyContext` extended with `is_direct`; `GhContactTitles` auto-titles MLS DMs from the peer display name; `GhContactDirectory` and `gh_mls_contacts_dup()` include MLS DM peers as accepted contacts; `GhMlsInvite.is_dm` detects DM shape in Welcomes, invitation dialog shows person name and "Marmot private message" for DM invites; `default-dm-protocol` GSettings key (marmot/nip17, default marmot) with Preferences UI; New Message dialog routes to Marmot DM creation with automatic NIP-17 fallback when `create_marmot_dm` callback is wired | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): new GObject properties, a GSettings key and Preferences row, UI text, and DM routing logic; all behind GH_FEATURE_ENCRYPTED_GROUPS (still 0); no store schema change. |
| NIP-25 reactions across all three conversation backends (W26 slice B, nostrc-191r): NIP-17 kind-7 reaction and kind-5 deletion rumor builders and outbox pipeline; NIP-29 template and service for relay-group reactions; MLS inner-event reaction/deletion with fire-and-forget publish; GhReactionBar and GhReactionPicker UI widgets in GhMessageRow (right-click, long-press, "+" button); MDK 0.11 driver `send_reaction` and `send_deletion` commands; tests: NIP-17 rumor builder (3), NIP-29 template reaction, MDK 0.11 interop `white-noise-reactions` | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): new UI and send paths for reactions; store schema 6 → 7 (forward migration: `reactions` table; a store opened by this build cannot be opened by an older one). The MDK 0.11 driver gains two commands (test harness only, not a versioned component). |
| GTK 4.24.1 macOS Quartz frame-clock warning crashes GUI tests via SIGTRAP (nostrc-ykxf): shared `gh_test_tolerate_gdk_frame_warning()` helper in `gh-test-gdk-frame.h` uses `g_log_set_writer_func` to forgive exactly `gdk_frame_timings_presented() called on skipped frame` while keeping all other warnings fatal; applied to 14 Groundhog and 3 nostr-gtk widget tests; dedicated tolerance test via `g_test_trap_subprocess` | groundhog | 0.12.0 | No bump (unreleased 0.12.0): test harness only, no source, API or ABI change. |
| Groundhog About dialog (app.about in the primary menu: AdwAboutDialog with the app icon, version, MIT licence, project links; no network) and the new app icon (owner's 1254 px artwork rendered to hicolor 512/256 PNGs in the resource bundle and installed; the placeholder SVG removed; the window default icon set) | groundhog | 0.12.0 | No further bump: folded into the unreleased 0.12.0. |
| W27 slice E UI follow-ups (nostrc-zjkv, -9juh, -tmib, -pszz, -fwq7): NIP-29 reply rendering, Adwaita icon bundling, poll vote withdrawal, SelfRemove leave nits, privacy test broadening and R1–R5 corrections | groundhog | 0.12.0 | No further bump: all shipped changes are folded into unreleased 0.12.0. The `libmarmot/src/commits.c` edit is comment-only (no libmarmot bump). |
| W27 macOS Keychain gatefix (nostrc-2qwl): canceled or disallowed Keychain interaction maps to LOCKED rather than generic FAILED; errSecNotAvailable remains UNAVAILABLE. KC-4/KC-6 tests explicitly select libsecret on isolated buses, and an injected-status test guards the mapping. | groundhog | 0.12.0 | PATCH-class bug fix, folded into unreleased 0.12.0; no additional bump or public API/storage-format change. |
| W27 slice B second-device acceptance (nostrc-lrac): `--instance NAME` / `GROUNDHOG_INSTANCE` env for running multiple Groundhog instances on one machine with separate XDG dirs, keyfile GSettings, encrypted store and distinct GApplication id (`org.nostr.Groundhog.NAME`); `setup_instance()` runs before any GLib function that caches XDG dirs; `app_id_for_instance()` suffixes the app id; activate uses `g_application_get_application_id()` for the icon name; new `test-groundhog-two-instance` CTest launches two concurrent instances in --smoke mode | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): new CLI/env option for development and acceptance testing; no store schema change, no public API. Privacy charter §1.4 amended. |
| W27 slice B bus-hang fix (nostrc-v59q): a bounded child performs GLib's complete session-bus connect/AUTH before GTK starts; only a connection timeout enters `G_APPLICATION_NON_UNIQUE` fallback with a signer/notification notice; the bus-probe test covers a healthy daemon and an AUTH stall | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): backward-compatible startup bug fix, no API or schema change. |
| W27 slice B review fixes (nostrc-lrac, -sjl1): GApplication parses `--instance`; invalid names fail closed and named profiles force isolated keyfile GSettings even under dconf overrides; named profiles reject background autostart rather than writing undiscoverable/wrong-profile entries; a testing-only D-Bus TestControl drives two real Groundhog processes through onboarding, MLS membership, two-way messages, rename, remove/re-add, leave, restart and history on both devices, backed by the real store-key path and a private test Secret Service | groundhog | 0.12.0 | No further bump: the MINOR impact of the new CLI/profile capability is already folded into unreleased 0.12.0; review changes are compatible fixes and test-only control code, no storage-format change. |
| W27 slice B integration nit: registered `--smoke` composes with either `--instance NAME` or `--instance=NAME`; `--version` also composes with a named profile, with a real-binary CLI regression test | groundhog | 0.12.0 | No further bump: backward-compatible CLI bug fix folded into unreleased 0.12.0; no new storage format or component API. |
| W27 slice D, nostrc-l2ln: adopted leaves and KeyPackages advertise optional group image (0x8002) and URL avatar (0x8007) support, matching the existing image producers and MDK 0.11 admission checks | libmarmot | 0.12.0 | No further bump: capability additions are folded into unreleased 0.12.0 MINOR; no released ABI or storage change. |
| W27 slice D, nostrc-c0yo/46k7/cyxb/bmvz and review nostrc-rsbu: New Group checks invitees against the same relay scope as Create; adopted groups receive the creator's configured 0x800b media servers and admins can update them; legacy KeyPackages accompany adopted publications and are repaired on relay or signer failure; old keys are retained only for the bounded invitation hold; Group Info's media callback is safe after close; New Group's file-server copy reflects the actual format | groundhog | 0.12.0 | No further bump: folded into unreleased 0.12.0 MINOR. The MLS feature remains gated off; added internal cursor keys for repair/deferred retirement, no store schema or public wire-format change. Test fixture and UI accessor changes are not separately versioned. |
| Voice messages (W27 slice A, nostrc-o1kl): GStreamer Ogg/Opus recording and playback, AAC-LC/MP4 receive from White Noise, decoded-PCM waveform after explicit download (MDK 0.11 imeta has no duration/waveform), voice bubble and accessible composer controls, already-unlinked private recording fds, startup sweep of legacy cache recordings and immediate post-copy wipe; no MPRIS, auto-download or transcription. Linux CI/gate install and verify runtime codec plugins; the MDK 0.11 voice case uses playable AAC/MP4 and Ogg/Opus vectors. | groundhog | 0.12.0 | No further bump (unreleased 0.12.0): fixes and interop completeness are folded into the same new optional feature. Alone this would be MINOR (user-visible voice recording/playback); GStreamer remains an additive dependency and the feature is disabled when unavailable. No wire-format change beyond existing MIP-04/NIP-17 audio attachments; no speculative imeta fields. |
| W27 NIP-17 DM reaction receive fix and review follow-up (nostrc-7ash): incoming reaction room keys include the rumor author and sorted recipients; only reactions targeting a message in that room are projected; same-second toggles use distinct NIP-01 event IDs; open and restored timelines bind new reaction summaries, shared with NIP-29 and Marmot rooms. | groundhog | 0.12.0 | PATCH-class bug fix folded into unreleased 0.12.0; no additional bump or public API/storage-format change. |
| W28 reaction ordering (nostrc-r41l): durable bounded room-scoped pending reactions reconcile when a target arrives for NIP-17, NIP-29 or Marmot; author/room-scoped NIP-09 tombstones suppress deletion-first stale chips. Store schema 7 → 8 adds pending_reactions and reaction_tombstones with a forward upgrade. | groundhog | 0.12.0 | PATCH-class bug fix folded into unreleased 0.12.0; no additional bump. The forward encrypted-store migration prevents older builds from opening a v8 store. No other component changed. |
| W28 reaction-ordering review follow-up (nostrc-r41l): pending reactions and deletion notices use separate per-author/per-room and per-room quotas instead of account-global eviction; a committed v7 fixture verifies the v8 upgrade and idempotent reopen. | groundhog | 0.12.0 | PATCH-class hardening and test correction folded into unreleased 0.12.0; no additional bump or new schema step. No other component changed. |
| W28 reaction-ordering re-review follow-up (nostrc-r41l): only known-room deferred entries are retained, a 4096-row per-table account admission ceiling rejects new entries without evicting under-quota known rooms, existing deletion notices still refresh at capacity, and v8's local arrival sequence makes same-second quota eviction oldest-first. | groundhog | 0.12.0 | PATCH-class hardening folded into unreleased 0.12.0; no additional bump. The v8 schema is amended before its first release; no v9 migration is required. No other component changed. |
| W28 reaction-ordering round-3 follow-up (nostrc-r41l): each deferred table now limits an author to 256 rows across all known rooms before enforcing its 4096-row ceiling; the heaviest authors' oldest arrivals are reclaimed instead of refusing a new reaction or deletion notice from an under-quota author. Supersedes the earlier reject-at-cap policy. | groundhog | 0.12.0 | PATCH-class starvation fix folded into unreleased 0.12.0; no additional version bump or schema change. No other component changed. |
| W27 slice G Blossom upload (nostrc-bz4g, nostrc-1u9k): BUD-02 encrypted upload sends the ciphertext hash header and BUD-11 Base64url auth; Send File uses its live server choice and explains that image-only servers may reject encrypted bytes. Strict local fixture and GUI regressions; MDK 0.11 request-header/tag parity confirmed (except signer policy), with no plaintext-MIME spoofing for primal's body-sniffing 415. Review follow-up offers explicit MDK encrypted-media server choices on first use and makes the fixture refuse opaque bytes by body signature even with a spoofed MIME header. | groundhog | 0.12.0 | PATCH-class compatibility, first-use UX and test-fidelity fixes folded into unreleased 0.12.0; no additional bump or public API/storage-format change. |
| W27 first-use Blossom send and policy review (nostrc-5nln): the Send File sheet pins its explicit server choice for the pending NIP-17 upload or a Marmot group without 0x800b policy, including an MLS epoch retry, rather than re-reading a settings or client list that can lag or change after selection. A group's verified media-policy endpoints are shown read-only and are authoritative; if they change while the sheet is open or during an epoch retry, no newly introduced endpoint is contacted until the user reviews the refreshed sheet and sends again. GUI first-use and two-fixture policy tests check the destination and the zero-PUT policy-change pause. | groundhog | 0.12.0 | PATCH-class bug fix folded into unreleased 0.12.0; no additional bump, storage-format or wire-format change. The changed interfaces are Groundhog-internal. |

| W27 KeyPackage write-relay migration (nostrc-qaqh): rebuild the signed kind-30443 envelopes from the existing stored KeyPackages in their stable slots, track the last reconciled 10002 write set, and send NIP-09 deletions to removed relays only after both formats are ACKed on every new relay. | libmarmot | 0.12.0 | No further bump: additive `marmot_republish_key_package_unsigned()` API and same-key transport fix are folded into unreleased 0.12.0 MINOR; no MLS key or storage-format migration. |
| same | groundhog | 0.12.0 | No further bump: PATCH-class invite-discovery fix folded into unreleased 0.12.0; an internal encrypted-store key records the reconciled write set, with no schema change. Existing 10002 never-clobber rules are unchanged. |
| W27 KeyPackage relay-migration review follow-up (nostrc-qaqh, nostrc-3e6g): persist attempted relay coverage across rapid edits and restart, withdraw on a signed empty write set, and correct the revert regression's baseline precondition. | groundhog | 0.12.0 | No further bump: PATCH-class correctness/privacy fix folded into unreleased 0.12.0; an additional encrypted-store key tracks possible relay copies, with no public storage format or API change. |
| W27 KeyPackage reconciliation starvation fix (nostrc-rk2u): ignore 10050 and unchanged 10002 write sets when coalescing relay moves, with a one-second maximum wait for genuine write-set churn. | groundhog | 0.12.0 | No further bump: PATCH-class availability fix folded into unreleased 0.12.0; no public API or storage-format change. |

| W28 GUI lifetime fixes (nostrc-hn8y): menu child notifications no longer capture freed window attachment data; clipboard paste completions weakly reference and cancel with their composer; MLS pages reject completions after dispose. The prior picker weak-ref change was reverted after its targeted teardown test also passed against the old implementation; shared seeded completion stress now covers the invitee lookup, menu, clipboard, attachment and Group Info callbacks. | groundhog | 0.12.0 | PATCH-class bug fixes, folded into unreleased 0.12.0; no additional bump, public API, storage or wire-format change. |
| W28 GTK 4.24 frame-clock test fixes (nostrc-fezs, -y2ku, -i0c0): About and gnostr real-bind-latency plus other uncovered GUI binaries use the narrow skipped-frame tolerance; a configure/CI/pre-push check guards all GUI test sources. | groundhog, gnostr, nostr-gtk, gnostr-signer | 0.12.0, 0.1.0, untracked, untracked | No bump: test-only changes. Groundhog 0.12.0 and gnostr 0.1.0 remain unreleased; the other components have no manifest version row. |
| W29 slice C, nostrc-30gt/p9y4: libnostr `nostr_escape_string()` escapes only U+0000–U+001F (locale-independent; emoji no longer corrupt events) — covered by the unreleased libnostr 1.1.3 PATCH, no further bump; Groundhog hides Create Poll where polls cannot be made, folded into unreleased 0.12.0 | libnostr, groundhog | 1.1.3, 0.12.0 | No further bump |
| W31 (nostrc-8otj): the signer app gnostr-signer is renamed **Grotto** — application id `org.nostr.Grotto`, binaries `grotto` and `grotto-daemon`, source `apps/grotto`, GSettings schema/path, resource prefix, desktop/metainfo/service/icon ids, packaging, snap and workflow names. Unchanged: the D-Bus protocol `org.nostr.Signer` and the stored-key storage identifiers. Per-user config/data/cache directories move from the old name once at startup | grotto (was gnostr-signer) | unreleased | Rename before first public release: hard cut, no compatibility names |
| nostrc-2hmd keychain guard: build options `NIP55L_SECRET_BACKEND` (auto/libsecret/keychain) and `GROUNDHOG_STORE_KEY_DEFAULT_BACKEND` (auto/secret-service) for smoke/test builds that must not write to a developer's login Keychain; defaults unchanged; read-only keychain-configuration guard in pre-push and in the Keychain tests | nip55l, groundhog | 0.6.0, 0.12.0 | No bump: build-time options with unchanged defaults, test and tooling only |
| nostrc-5aaq1: close private signer connections on their owning main context and retain them through close completion and closed delivery; drain GIO listener and test-bus teardown without EBADF suppression | groundhog | 0.13.0 | no bump: lands in unreleased 0.13.0 |
| nostrc-mazyq: calls keep the explicitly named `openh264dec` H.264 receive decoder (never rank-selected `avdec_h264`); missing OpenH264/H.264 RTP plugins now disable only H.264, so Opus/VP8 calls still work and an H.264-only peer gets `H.264 unavailable`. Tests assert the decoder and decode 300 H.264 frames per peer under LSan. | groundhog | 0.13.0 | No bump: PATCH-class correction folded into unreleased 0.13.0; no public API, storage or wire-format change. The gst-libav investigation is docs-only. |
| nostrc-csn2w: deinitialize GStreamer after voice suites finish, with a default-pool TLS teardown regression check; preserve AAC decoding through libav and its transitive libsrt dependency | groundhog | 0.13.0 | no bump: test-only lifecycle correction; unreleased 0.13.0 unchanged |
| nostrc-ia01m: inline audio attachments reuse the in-memory voice player instead of GTK's unsupported GStreamer input-stream path; missing audio support is shown without aborting | groundhog | 0.13.0 | PATCH-class shipped bug fix folded into unreleased 0.13.0; no additional bump, public API, storage or wire-format change. |
| nostrc-gyf23: downloaded videos report unavailable playback instead of invoking GTK's GStreamer backend with an unsupported memory stream; Save As and other media backends are unchanged | groundhog | 0.13.0 | PATCH-class crash correction folded into unreleased 0.13.0; no additional bump or plaintext-on-disk workaround. |
| nostrc-dsdu3.9: Groundhog Workspace attachments use the admitted relay only, with explicit plaintext disclosure, hash-bound kind 24242 transfers and the W7 effective `imeta` projection. Wire contract checked against Buzz `88e740075fea7a088ade2eb8abd8ee4f1444e2a4`. | groundhog | 0.14.0 | MINOR functionality, included in the unreleased W16 Buzz version bump; no new migration. No change to libnostr, BUD-02, nostr-gobject or nostr-gtk interfaces. |
| nostrc-8jvnf: remove the unused Groundhog DM publisher and verify publishing through the outbox. | groundhog | 0.13.1 | No bump: non-installed API and test changes; no public behavior, storage, or wire-format change. |
| nostrc-mqrgk (PR #60 CI): builds without call support show the plain “Not available in this version yet” credential status instead of wrapping it in “Credential storage unavailable”; call sources resolve headers through target include directories (package-boundary guard) | groundhog | 0.13.1 | No bump: PATCH-class wording and build corrections fold into unreleased 0.13.1; no public API, storage or wire-format change. |
| nostrc-o7o3m: relay and HTTP URLs without a path request "/"; libsoup 3.4 (Ubuntu 24.04) sent an empty request target, so recipients' message relays and issue relays answered 400 and nothing addressed to other people was sent | groundhog | 0.13.1 | No numeric bump: PATCH-class network fix folded into unreleased 0.13.1; no API, storage or wire-format change. |
| nostrc-98a7w: Debian/Ubuntu, Fedora and Nix packages build with calls (GStreamer WebRTC and libnice build and runtime dependencies); every packaging recipe sets GROUNDHOG_REQUIRE_CALLS so a build without calls fails configure instead of shipping silently | groundhog | 0.13.1 | No numeric bump: packaging and build-option change folded into unreleased 0.13.1; pre-release label alpha1 -> alpha2 for the rebuilt packages. |
| nostrc-mqrgk (PR #60 CI): regenerated NIP-82 kind display catalogue for the NIP-AC call kinds 25050–25055 | Grotto | 0.1.3 | No bump: generated display data folds into unreleased 0.1.3 (full 0.1.3-alpha1); no release/tag change. |
| same | grotto-panels | 0.1.2 | No bump: generated display data folds into unreleased 0.1.2; no ABI or release/tag change. |
| MMP metrics, report codecs, delivery and path MTU (nostrc-f12v2.4) | libfips-core | 0.1.0 | No bump: additive MMP APIs fold into initial **0.1.0 Unreleased**; no published version or release-tag change. |
| FIPS sanitizer/fuzz CI (nostrc-s50dj.4) | libfips-core | 0.1.0 | No bump: CI/test-only fuzz scaffold and sanitizer coverage; no shipped API, ABI or behavior change. |
| same | fipsd | 0.1.0 | No bump: CI/test-only sanitizer lanes; no shipped artifact change. |
| Routing decisions/error signals (nostrc-82g9n.4) | libfips-core | 0.1.0 | No bump: additive routing APIs fold into the initial 0.1.0 Unreleased port; no published version or tag change. |

| YAML configuration host (nostrc-9keoz.2) | fipsd | 0.1.0 | No bump: the new schema, CLI loading and conservative SIGHUP logging reload fold into initial **0.1.0 Unreleased**; no published release or tag change. libfips-core/libgo APIs and versions are unchanged. |

| First upstream pin-bump rehearsal (nostrc-f66sr.6): scratch exporter/capture orchestration, runbook and upstream findings | libfips-core | 0.1.0 | No bump: test/tooling/documentation only; identical fixtures, unchanged pin and no shipped artifact, API, ABI or wire change. fipsd is untouched. |

## Maintenance

Follow the versioning policy and update procedure in `AGENTS.md`. In
particular:

- Change a component's declared version here in the same commit as all of its
  authoritative build sources.
- Keep **Latest release** and **Release tag** unchanged for unreleased work.
- When publishing a release, use the tag
  `<component>-v<MAJOR>.<MINOR>.<PATCH>[-<PRERELEASE>]` (for example,
  `libnostr-v1.2.3` or `gnostr-v0.1.0-preview`) and then record that exact
  release version and tag here. Prereleases retain the base declared version
  in their authoritative build sources.
- Before publishing, inspect existing tags with
  `git tag --list '<component>-v*' --sort=-version:refname` and verify every
  listed source agrees with **Declared version**.
- A component marked **Unversioned** must gain an authoritative SemVer source
  before its first release.

## Automation status

Manifest maintenance is currently manual: component versions are fragmented
between build systems, and two components have no explicit version source. The
planned `scripts/tag_release.py` automation must treat this manifest as the
release ledger, reject mismatches between the manifest and authoritative
sources, and update the release columns when it creates a tag.

nostrc-9keoz.4: no bump for fipsd 0.1.0 Unreleased; peer owners, lifecycle/retry,
bounded admission/identities/table and dispatcher snapshots fold into the initial
unreleased host. No published release/tag change; libfips-core APIs unchanged.

nostrc-9keoz.5: no bump for fipsd 0.1.0 Unreleased; node lifecycle/supervisor,
bounded crypto worker fibers, interface monitor and internal transport registration
fold into the initial pre-release host. No published release/tag change and no
libfips-core public API or version change. The bootstrap host remains alive
but reports a Failed/not-ready node without registered Tier B2 transports.

nostrc-9keoz.5: libgo remains 0.3.0 Unreleased; PATCH-class errno
TLS reacquisition plus relaxed scalar access for shared OS-worker errno cells
fixes the native netmon TSan regression
without an installed API change and folds into the existing unreleased version.

nostrc-9keoz.9: fipsd stays 0.1.0 Unreleased; internal STP delivery-ack wiring
and regression tests fold into the initial unreleased version; no public API,
wire format, release or tag change.

| Snapshot dataplane/explicit-counter workers (nostrc-9keoz.7) | fipsd | 0.1.0 | No bump: internal packet worker pools and immutable routing/epoch publication fold into **0.1.0 Unreleased**; no published release/tag change. |
| Authenticated worker completion, prompt executor seam and replay audit hook (nostrc-9keoz.7) | libfips-core | 0.1.0 | No bump: additive host interfaces fold into initial **0.1.0 Unreleased**; synchronous default executor and wire formats unchanged; no published release/tag change. |

nostrc-f66sr.5: libfips-core and fipsd remain **0.1.0 Unreleased**. PATCH-class
security corrections (routing u16 length refusal; bounded control clients/JSON
nesting, YAML expansion/diagnostics and safe bounded log files) and explicit
PIE linker checks fold into the unreleased version. Parser fuzzers, regressions,
CI routing and the adversarial report are test/documentation-only. No published
release/tag or valid wire format changes.

nostrc-8hvs6.1: fipsd remains **0.1.0 Unreleased**; additive pure Nostr
rendezvous event builders/parsers and bounded replay-id helpers fold into the
initial daemon. tools/fips-vectors stays **0.1.0** (test-only oracle family,
no shipped artifact). libnostr stays **2.4.0 Unreleased**: two additive kind
constants fold into that unreleased MINOR; 10050 already exists. libfips-core,
NIP libraries and wire versions are unchanged; no published release/tag change.

nostrc-gfi8h.8: fipsd remains **0.1.0 Unreleased**; internal detected-medium
path preference and dispatcher notifications fold into the initial unreleased
artifact. No public wire/API or core semantics change; libfips-core is unchanged.
nostrc-gfi8h.3: fipsd remains **0.1.0 Unreleased**. TCP transport, configuration
registration, connection ownership and control counters fold into the initial
daemon; no published release/tag, shared-library version or FMP wire change.

nostrc-f66sr.2: fipsd stays 0.1.0 Unreleased. Multi-node UDP convergence/interoperability/opt-in soak coverage reuses the nostrc-f66sr.3 lookup-outcome API and bool wrapper, and routes its setup hint entrypoint through shared bounded coordinate intake. Additional transit and authenticated session-statement intake folds into the initial unreleased daemon (PATCH-class internal corrections). No public API, wire, CLI, configuration, release tag or numeric version change; libfips-core and libgo unchanged.

nostrc-gfi8h.7: fipsd remains **0.1.0 Unreleased**. Transport statistics/output parity corrections (common upstream u64 UDP/TCP schema, loopback accounting, OS carrier facts, exact per-type counters and interface omission rules in show_transports) fold into the initial unreleased daemon. No numeric bump, published release/tag, wire-format or configuration change; libfips-core/libgo unchanged.

nostrc-qzygn: fipsd stays **0.1.0 Unreleased**. PATCH-class native flow lifecycle and registry-view corrections: late accepted-flow pins honor listener release; native flow/listener rows and registry-transition counters are read together at query time. No numeric version, published release/tag, wire format or configuration change.

## Quick-fix integration version pass

One SemVer pass over `f55f97f00..qw/integration`, including combined-verification fixes.
Published **Latest release** and **Release tag** columns are unchanged.

| Component | Previous | Declared | Decision |
| --- | --- | --- | --- |
| libnostr | 2.4.0 | 2.5.0 | MINOR: New NIP-82 kind constants and deprecated compatibility alias (nostrc-k4p14.1); other core fixes fold into this bump. |
| signet | 0.9.0 | 0.10.0 | MINOR: Incompatible pre-1.0 production hardening: TLS relay URLs, protected files and fail-closed unavailable passkeys; see signet/RELEASE_NOTES.md. |
| libmarmot | 0.14.0 | 0.14.1 | PATCH: MLS/storage/secret-lifetime and pkg-config corrections; no new public API. |
| marmot-gobject | 1.5.1 | 1.5.2 | PATCH: Release destroyed queued signal data (nostrc-jly7). |
| nostr-gobject | 3.1.0 | 3.1.1 | PATCH: Relay main-context, weak pool lifetime and metadata ownership corrections. |
| groundhog | 0.13.0 | 0.13.1 | PATCH: Combined shipped relay/group/account/UI corrections, including integration translation extraction; no new public surface. |
| Grotto | 0.1.2 | 0.1.3 | PATCH: Package upgrade/branding corrections and regenerated NIP-82 display data; full development version 0.1.3-alpha1. |
| grotto-panels | 0.1.0 | 0.1.1 | PATCH: Regenerated shipped NIP-82 display catalogue required by integration verification; source bundle follows Groundhog 0.13.1. |
| nostr-gtk | 2.0.0 | 2.0.1 | PATCH: Generate Meson Blueprint output in the build tree (nostrc-ql5j0). |
| nostr-settings | 0.1.0 | 0.1.1 | PATCH: Correct shipped descriptions of cleaned media formats (nostrc-0c69). |

No bump: libgo 0.3.0, libjson 2.0.0, the FIPS component family and nostr-homed 0.9.0 (test/fixture or test-registration changes only), plus mock/test/selection/push-hook tooling. The shell extension itself is unchanged. Other manifest components have no owning shipped-source change. Relayd and NIP-29/NIP-49/NIP-5F receive PATCH-class corrections but have no authoritative numeric component version; no version or tag is invented. Integration-only fixture corrections require no separate bump.

## Bug-fix integration version pass

Assessed `75634e1de..bug/integration`, including its combined-verification
corrections. The declared versions below are not released: the published origin
tags still stop at the releases already recorded above, and there is no
`libmarmot-v0.14.1` tag (nor any libmarmot release tag). Per the integration brief,
fold these changes into the existing unreleased declarations, rather than adding
another increment to the previous integration pass. The table records the local
lane decisions before merging origin/master. Where origin/master already chose a
higher declaration, the main table retains it without adding another bump.
Latest release and Release tag values are untouched.

| Component | Local lane declaration | Highest impact folded into the unreleased version |
| --- | --- | --- |
| libmarmot | 0.14.1 | MINOR, including pre-1.0 incompatibilities: appended `MarmotGroup.group_data_version`, new pending-Commit result/free APIs, the per-result `commit_roster` snapshot, `MARMOT_ERR_WELCOME_LEGACY_TREE` (-77), and `MarmotMessageOrder`/`marmot_inspect_message_order`; required persistence of `mls_send_hwm` outside snapshots; nostrdb group records v2 and SQLite's added column; Welcome rejects legacy unbound leaves (nostrc-x215, nostrc-8gbp, nostrc-l3n7, nostrc-ow0c, nostrc-3hzu). Consumers must rebuild and custom storage implementations must honor the new contract; see libmarmot/README.md. CMake and Meson remain 0.14.1. |
| groundhog | 0.13.1 | MINOR: legacy MIP-01 image reading and schema v15, plus shipped relay, MLS, network, notification and UI corrections (including nostrc-x215, nostrc-ow0c, nostrc-er14x, nostrc-ctks). Existing CMake and package/metadata authorities remain aligned at 0.13.1. |
| nip55l | 0.8.0 | MINOR: additive `nip55l_nip5f_serve_unidentified_full()` closure callback API, with lifetime-safe TCP capacity accounting (nostrc-fdg3); authoritative signer_ops.h macros stay 0.8.0. |
| libnostr | 2.5.0 | PATCH: connection/subscription/refire/OK ownership, replaceable-record queries and installed static dependency closure (nostrc-b4g8, nostrc-gf4j, nostrc-3914, nostrc-kvjq, nostrc-btzb, nostrc-jmfq). |
| libgo | 0.3.0 | PATCH: context reference ownership and blocking MPMC wakeups (nostrc-4zyo, nostrc-v624). |
| nostr-gobject | 3.1.1 | PATCH: queued delivery, EOSE/CLOSED fencing and explicit-close ordering (nostrc-jjqw, nostrc-5595, nostrc-ue8f). CMake and Meson agree. |
| signet | 0.10.0 | PATCH: replay rejection before crypto and re-fired/replaced REQ ownership (nostrc-qwwwr, nostrc-4np3z). CMake, Meson and both CLI version constants agree. |
| fipsd | 0.1.1 | PATCH: Bloom send settlement uses the completed transport outcome (nostrc-61e1w). Its integration verification correction observes existing snapshot-publication pulses, without changing production code, convergence predicates or deadlines. |
| Grotto | 0.1.3 (full 0.1.3-alpha1) | PATCH: TCP connection lifetime, retained backup navigation, pending retention input and Debian runtime SDK dependency (nostrc-fdg3, nostrc-cc6ja, nostrc-hmrgk, nostrc-u6v55.28). Integration's desktop-identity fixture alignment (nostrc-cg9ke) is test-only. All CMake/Meson/package authorities remain aligned. |
| gnostr | 0.2.1 | PATCH: exclude non-chat MLS inner events (nostrc-ruwy); repaired test link closures (nostrc-taue) are test-only. |
| nostr-homed | 0.9.0 | PATCH: the authority allocator excludes files-owned UIDs (nostrc-fuun). CMake and Meson agree; pkg-config is generated from the declared version. |
| grotto-panels | 0.1.1 | No bump: only test fixture executable identities, test environment and boundary checks changed (nostrc-cg9ke, nostrc-vthyc). |
| marmot-gobject, nostr-gtk | 1.5.2, 2.0.1 | No bump: no owning shipped-source changes in this range. |
| libfips-core | 0.1.0 | No bump: fuzz fake-include correction only (nostrc-wvxnd). |
| NIP-29 | Unversioned | ABI-incompatible public `nostr_group_t` growth for equal-time snapshot IDs (nostrc-odyg): consumers must rebuild. There is no authoritative numeric version in nips/nip29/CMakeLists.txt, so no version or release tag is invented. |
| NIP-44, NIP-57 | Unversioned on local base | PATCH-class installed pkg-config closure and early refusal of an unsupported nostrdb-disabled provider configuration (nostrc-s6tf, nostrc-s9nk). The merged NIP-44 .pc uses its independently declared SDK version below; NIP-57 stays unversioned. |
| Test/CI/selection/packaging verification tooling | — | No bump: no independently shipped component change; prerequisite and compatibility builds do not create a version change in unchanged consumers. |

## Installed NIP dependency closure (nostrc-56nz5 / metadesk md-fdi4)

- nip04, nip11, nip17, nip44, nip51 and nip98: first declared version 0.1.0;
  no source API or wire changes. nip17/nip51 retain OBJECT targets and ship archives.
- nip46: PATCH 0.2.0 -> 0.2.1 for corrected header layout and installed libraries,
  pkg-config and component discovery; core and GLib share the version.
- libnostr: PATCH 2.5.0 -> 2.5.1 for the installed static dependency closure.
- libjson: PATCH 2.0.0 -> 2.0.1 for the pkg-config private core dependency.
- VersionHelpers: no standalone component version; publish declarations to the
  caller as well as the cache so repeat configuration cannot erase versions.
  nip19 remains 0.2.0: no source/API/ABI change, only restored declared metadata.
- libgo: PATCH 0.3.0 -> 0.3.1 for absolute GNUInstallDirs metadata.
- nip59: no bump; unchanged artifacts and public contracts.
- Shared libraries use VERSION=SemVer and SOVERSION=major via apply_versioning,
  like libnostr; static/OBJECT libraries have no SONAME. No release tags changed.

nostrc-j4jlx (metadesk md-055m): nip78 starts at 0.1.0 Unreleased (new installed library/pkg-config/public unsigned build and owned parse APIs). nip17 remains unversioned: additive unsigned kind-10050 builder; signed API retained as wrapper, no authoritative numeric version to bump. libnostr and GNostr unchanged; no release or tag.

N1/N2 integration: the unsigned nip17 builder is included in nip17's initial
unreleased 0.1.0 installed contract above; the N2 note describes its original
unversioned master base. No additional nip17 version bump or release tag.

NIP-78 packaging integration (nostrc-56nz5): PATCH 0.1.0 -> 0.1.1 for the
common install/.pc convention, private Jansson dependency, static export flags
and installed version header. API, wire behavior and SOVERSION 0 unchanged.
Other component versions and release tags unchanged by this integration.

### Mixed static SDK / shared system dependency correction (nostrc-56nz5)

PATCH: libnostr 2.5.1 -> 2.5.2, libnostr-json 2.0.1 -> 2.0.2,
nip04/nip11/nip17/nip44/nip51/nip98 0.1.0 -> 0.1.1,
nip46 (core + GLib) 0.2.1 -> 0.2.2, nip78 0.1.1 -> 0.1.2.
Their installed pkg-config contract now recurses only through nostrc packages;
external libraries use ordinary shared link flags instead of requiring their
fully static implementation closure. No runtime API/ABI/wire changes; SONAMEs
unchanged. libgo remains 0.3.1 (unchanged metadata). No release tags changed.

The test-only test_relay_eose tool installs under the configured bindir instead
of overwriting its build output (nostrc-kqzht). No independently versioned
component/API change; BUILD_TESTING=OFF packages still omit the tool.

External pkg-config fixture portability (nostrc-56nz5): no version bump. Test-only
correction replaces implementation-specific static/sysroot output assertions
with a compiled/runnable SDK-archives + shared-external-library consumer. Shipped
metadata, headers, libraries and ABI policy are unchanged.

Merge reconciliation: retain origin/master's installed SDK versions, panels
0.1.2 and Control1 client 0.1.0; fold the local bug-lane changes into those
unreleased versions. Grotto remains 0.1.3-alpha1 and its Debian runtime
requires the exact revision of the panels SDK used for the build (minimum
SDK version 0.1.2). No extra version bumps or release tags.
