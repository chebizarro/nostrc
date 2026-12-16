# FIPS open issues: triage and plan (2026-12-11)

State after wave 27: master `aa5658921` runs the upstream pin
`6e44e88b7f89cceea36f8c02e9b4d1baa1882801`, the settle core, and fipsd's node
on settlement (qtpj9.1–.9). f66sr.13.2 (MMP send bounds) landed as
`383cec765`.

**Merge gate:** local runs only: macOS ASan/UBSan and TSan `^Fips`, Linux
VM GCC `-Werror` plus `^Fips`, the fuzz build, and the checkers. Hosted CI is
for release preparation only (bd memory, 2026-12-11).

## Triage applied today

| Action | Beads | Why |
|---|---|---|
| Closed | `dck04` | Settle mutation sweep sharded (04b2aecaa, aa5658921); hosted macOS TSan passed |
| Closed | `qenyj` | MSYS2 keyring issue cleared upstream; Windows job green since |
| Closed | `k0l6w` | 212d4d80f on master; Groundhog sanitizer configures use `BUILD_FIPS=OFF` |
| Closed | `gfi8h.6`, `gfi8h` | BLE BlueZ and CoreBluetooth landed; transport epic's done criteria met |
| Closed | `f66sr.13` | Pin bump landed; residual parity continues in `f66sr.13.3` |
| Closed | `v4p5x` | One unreproduced hosted cancellation; hosted CI isn't a gate |
| P3 → P2 | `qtpj9.11`, `qtpj9.13` | Real bugs: a restart can delete a live control socket; unbounded traversal work during drain |
| P3 → P4 | `f66sr.12` | Upstream-only example gate, still present at 6e44e88b |
| Deferred | `u19cz.12`, `u19cz.20`, `u19cz.21`, `ov6k4` | Two waves of rejected prototypes; need a design first (Track D) |
| Labelled `fips-flake` | `ah6d0`, `d5348`, `qxcu9`, `e67bo` | Intermittent test failures, grouped for Track B |
| New dependency | `f66sr.13.3` → `qtpj9.12` | Parity qualification after the last host guard moves into the core |

Outside FIPS, despite keyword matches: `0cfsg.36.28` is the CI-selection
programme, and `qp24.57` is the Signet/Groundhog outbox.

## Remaining FIPS work (29 beads: 22 open tasks/bugs, 4 deferred, 3 epics), by track

### Track A: settlement close-out (security first)
| Bead | P | What | Owner area |
|---|---|---|---|
| `qtpj9.12` | P2 | Transactional H1 retired-epoch and expiry-cooldown memory in the settle core (a C-local extension like `STAGE_REPLACE`); then remove fipsd's host guard (`restart_remember`/`restart_seen`, `FIPSD_RESTART_HISTORY`) | libfips-core settle + fipsd handlers |
| `qtpj9.13` | P2 | NAT traversal for open-discovery authors goes through the overlay budget and drain gate | fipsd nostr driver + handlers peering |
| `qtpj9.10` | P3 | Stricter upstream advert ingest rule (host names, onion v3, zones) | fipsd nostr advert |
| `qtpj9.11` | P2 | Control socket ownership survives inode reuse | fipsd control |
| `qtpj9.14` | P3 | Retire FMP deciders orphaned by settlement, with test_fmp.c moved or reduced | libfips-core fmp |
| `f66sr.13.3` | P3 | Qualify residual wave 27 parity (probe session ownership, lookup timing, MTU warnings, Nostr receive/admission) | fipsd + core; after `qtpj9.12` |
| `f12v2.8` | P2, release-gate:fips | Port or qualify the remaining 135 upstream settle tests (64 joint, 56 world, 11 legacy, …) | libfips-core settle tests |

Exit: close the `qtpj9` and `f12v2` epics (`f66sr` is already closed).

### Track B: test reliability
Local runs are the merge gate now, so flaky FIPS tests block work directly.
| Bead | P | What |
|---|---|---|
| `3ski6` | P2 | Authenticated TCP flood can lose post-rekey application progress after simultaneous FSP opens. Possibly a real bug: capture both session machines, and separate session crossing from dataplane loss |
| `e67bo` | P3 | TCP interop rekey-under-saturation flake (same family as `3ski6`) |
| `qxcu9` | P2 | `FipsdNativeBurstTest` datagram accounting. First make the assertion report which counter diverged |
| `ah6d0` | P2 | `FipsdTcpTest` 15 s receive abort under ASan. Pre-existing; also seen on master run 47558071125 |
| `d5348` | P2 | `FipsdBleTwoNodesSduTest` `await_set` timeout under Linux ASan |

Approach: diagnostics first (assertions name the diverging counter or
state); then a local stress repro with `ctest --repeat until-fail:N` under
`-j` load on macOS and the VM; then fix the root cause. Never raise
timeouts or weaken assertions to hide a failure.

### Track C: embeddable FIPS for metadesk
| Bead | P | What |
|---|---|---|
| `28k61` | P2 | Spike: drive `fipsd_ipv6_shim` without a TUN, feeding an in-process TCP stack, so the fd00::/8 wire protocol is unchanged |
| `n64iq` | P2 | Installed library (static and shared, pkg-config, public header): create/start/stop/status/destroy, built from the same sources as fipsd. Depends on `28k61` |

### Track D: performance (paused campaign)
Open: `u19cz.18` (P2, two thread wakes per readiness, measured at 2.005 per
event), `u19cz.10` (P3, fiber placement; Linux-only stealing had a large
median gain but regressed one high-rate round), `1uyih` (P3, per-packet clock
reads). Deferred: `u19cz.12`, `.20`, `.21`, `ov6k4`.

No more measurement waves until there's a written design for libgo
scheduler ownership and fiber placement: which work may run on a worker that
polls, how fairness is kept, and how a busy daemon spreads dispatcher, receive
and feeder fibers. The design must explain the high-rate regressions in
wave 26/27 (burst shape into the receiver flow queue, handoff granularity).
Then prototype against the existing acceptance protocol, ideally on quieter
hardware than the shared VM.

### Track E: platform, CI and packaging long tail
| Bead | P | What |
|---|---|---|
| `akn6b` | P3 | Windows worker-side UDP send (plain-thread-safe overlapped send) |
| `x1u8j` | P3 | Exercise `FIPS_AEAD_BACKEND=sodium` and the OpenSSL backend on Windows ARM64, as a local gate leg (hosted matrix optional) |
| `iq1n9` / `iq1n9.7` | P3/P4 | FreeBSD and pfSense packaging (last open tools/parity task) |
| `f66sr.12` | P4 | Upstream native-echo macOS gate; record or report it, never patch daemon behaviour |

## Waves

Constraints: the Linux VM has 3 GB of RAM and is shared, so at most 3–4
agents building at once (`flock` build lock, `-j2`). Each agent gets its own
worktree under `nostrc-wt/` and a fresh session per round (long steered Codex
runs got cancelled in wave 27). Settle/core work goes to Claude Opus; host
work can go to Codex.

**Wave 28 (four lanes, parallel)**
1. **A-core:** `qtpj9.12`, then remove the host guard (settle core + handshake handlers). Owns libfips-core settle.
2. **A-nostr:** `qtpj9.13` + `qtpj9.10` (nostr driver/advert, handlers peering). Requires a Nostr protocol review.
3. **B-rekey:** `3ski6` + `e67bo` (TCP/rekey under saturation). Diagnostics, repro, fix.
4. **C-spike:** `28k61`. Design agent; findings doc plus a two-node prototype. No production edits.

**Wave 29**
1. **A-small:** `qtpj9.11` + `qtpj9.14` (control socket, FMP decider removal).
2. **A-parity:** `f66sr.13.3` (after wave 28 lane 1).
3. **B-accounting:** `qxcu9`, `ah6d0`, `d5348`.
4. **C-lib:** `n64iq` (after `28k61`), coordinated with metadesk's consumer.

**Wave 30**
1. **A-harness:** `f12v2.8` (may start in wave 29 if VM capacity allows; tests only, no settle API edits without lane A-core).
2. **D-design:** the libgo scheduler/placement design doc (no code).
3. **E filler:** `x1u8j`, `akn6b`, `iq1n9.7` as capacity allows.
4. **Close epics:** `qtpj9`, `f12v2`. Before the fipsd release, run hosted `fips-ci` once as the release check.

## Gates per lane (local)
- macOS: ASan/UBSan plus the fuzz build and TSan, configured with the
  `libfips-core/UPSTREAM.md` shared settings; `ctest -L fips-diff`;
  `ctest -R '^Fips'` under `lockf /tmp/w*-mac-perf.lock`. Run the soak when
  node behaviour changes.
- Linux VM: GCC Release `-Werror` plus `^Fips` (`flock` build and perf locks,
  `-j2`).
- Windows VM: build plus the FIPS subset for any change touching transports,
  the platform layer or link closure.
- `check-unsequenced-args.py`, `check-errno-after-park.py`, the settle
  checkers, and `git diff --check`; the static-check suite if workflows or the
  selection inventory change.
- Nostr-touching lanes run the `nostr-protocol-smells` review before merge.

## Progress

**Wave 28 (merged at d1405c9eb):**
- **Closed:** `qtpj9.12` (H1 memory in the settle core, host guard removed), `qtpj9.13`, `qtpj9.10`, `e67bo` (old Rust pin bug, fixed upstream in 1b4dcd6 and included in 6e44e88b), and `28k61` (spike: lwIP over the IPv6 shim; design doc `docs/designs/fips-embedded-ipv6-spike-2026-12-11.md`).
- **`3ski6`:** not reproduced in about 1,000 runs. Stays open at P3 with a deterministic lane-admission regression test (`FipsdTcpLaneAdmitTest`).
- **New:** `n64iq.1`–`.12` (embedded library breakdown); `ckolp` (author-only advert feedback correlation); `9l5bo` (`FipsTopE2eTest` flake).
- **Integrated gates:** macOS ASan 247/247 and TSan 246/246, `fips-diff` 11/11, soak passed; Linux GCC `-Werror` 248/248 with 0 warnings.

**Wave 29 (merged at 888667a66):**
- **Closed:** `qtpj9.11` (control socket inode pinned with a private hard link), `qtpj9.14` (orphaned FMP deciders removed; libfips-core goes to 0.2.0 Unreleased), and `f66sr.13.3` (four upstream divergences ported; the rest recorded as matching in UPSTREAM.md or filed as 18 P3 beads).
- **Flakes closed:**
  - `qxcu9`: a production bug. The dispatcher now stops taking inbound frames when the packet pool runs low. 31/4800 failures before, 0/4800 after.
  - `ah6d0`: the TCP test now waits for events instead of assuming a stall. 9/1400 before, 0/1400 after.
  - `9l5bo`: the fipstop test now reads the PTY to end-of-file after exit. 5/60 before, 0/60 after.
- **`d5348`:** not reproduced in 260 runs; diagnostics landed and the bead stays open.
- **Embedded library:** `n64iq.1` (IPv6 shim packet pipe), `n64iq.2` (vendored lwIP 2.2.1 with prefixed symbols) and `n64iq.6` (node assembly extracted from main.c) are closed.
- **New:** `j2hi6` (P2: the TCP accept loop stops for good on a non-EINTR error), `tio2o` (P3: Tor/Nym lane tests make the same stall assumption), plus the 18 parity P3s.
- **Integrated gates:** macOS ASan 250/250 and TSan 249/249, `fips-diff` 11/11, soak passed; Linux GCC `-Werror` 251/251 with 0 warnings; Windows ARM64 build and subset 142/142.

**Wave 30 (landed linearly at ada929c6f):**
- **Closed:** `f12v2.8` and the `f12v2` epic (settle world, joint, legacy, mutation and structure replay against a new Rust-captured fixture `libfips-core/tests/vectors/settle-world/settle-world.jsonl.gz`, 5.5 MB; SETTLE.md now 333 ported, 25 covered-by, 64 not ported), `j2hi6` (the TCP accept loop retries with backoff and reports), `x1u8j` (local AEAD backend recipe documented; sodium 49/49 on macOS and Linux, Windows OpenSSL AEAD 2/2), and `tio2o` (Tor/Nym lane tests wait for events; after the change, 420/420 Tor and 420/420 Nym under 14 CPU hogs).
- **Embedded library:** `n64iq.3` (ustack subsystem: `fipsd/src/ustack/ustack.h`), `n64iq.4` (portable stream fds, no SIGPIPE) and `n64iq.5` (stop ordering with close-race tests) are closed.
- **Found at integration and fixed before merge:**
  - `n64iq.5` follow-up (35af80bc5): on Linux the ustack hang-up did `shutdown(SHUT_RDWR)`. After `SHUT_RD` Linux sends no window update, so a writer stuck at a zero window waited out `tcp_fin_timeout` (about 60 s) instead of seeing a reset. The hang-up now shuts down only the write side on POSIX. `FipsdUstackLoopbackTcpTest` failed about 3 in 5 runs before.
  - `gptnw` (P1, ada929c6f): two nodes over the loopback transport could deadlock, each dispatcher parked on the other's full `transport_events`. Loopback sends now go through a bounded per-endpoint backlog with its own delivery fiber. A new optional `send_ready` transport op keeps qxcu9's lossless back-pressure. Regression test `FipsdLoopbackCrossBurstTest`: 10/10 deadlocks before, passes after. Other transports never park on a peer's mailbox, so they are unchanged.
- **Design:** `docs/designs/libgo-scheduler-placement-2026-12-11.md` (home-worker placement with backpressure, an idle-worker netpoll token, and staged experiments 0–6 with go/no-go criteria). The experiments need quiet hardware (bare-metal Linux; the HVF VM is too noisy); notes are on each `u19cz` bead.
- **New:** `n64iq.13` (P2: the Windows stream pair writes a socket file under %TEMP%), `n64iq.14` (P2 bug: PCBs released in FIN_WAIT_2 can leak), `n64iq.15` (P3: the design doc still points at deleted spike files).
- **Integrated gates (after the fixes):** macOS ASan 269/269 and TSan 268/268, `fips-diff` 18/18, ustack/loopback/NativeBurst set ×10 clean under both, soak passed; Linux GCC `-Werror` 270/270 with 0 warnings, `fips-diff` 18/18, ustack/loopback ×20 clean; Windows ARM64 build and subset 160/160.

**Wave 31 (merged at 110f71da7):**
- **Embedded library:**
  - `n64iq.7` and `n64iq.8` are closed. libfipsnode ships as a shared library (soversion 0) and a static archive, with `libfipsnode.pc` and `libfipsnode-static.pc`. The public header is `fipsd/include/fips/node.h`, ABI 1. The shared library exports exactly 24 `fips_*` symbols. The API has a pollable event fd and returns the remote npub on accept.
  - `n64iq.12`–`.15` are closed:
    - `.14`: closed connections whose peer never FINs no longer leak.
    - `.13`: the Windows stream pair writes no file unless the host supplies a directory.
    - `.15`: the design doc paths are updated.
    - `.12`: measured; the lwIP options stay. The 16-stream collapse comes from the shim dropping packets when the node mailbox is full; filed as `c65a5` and `rm89s`.
  - Remaining: `n64iq.9`–`.11` and `.16`.
- **Parity P3s closed (18):**
  - Nostr discovery: `0hgjo`, `7p3kq`, `ckolp`, `d78re`, `md08m`, `o8s2v`. The protocol review found nothing.
  - Node: `fwwvh`, `dzg08`, `eoh6r`, `i4em0`, `tvvyu`, `o3q6v`, `6d21r`.
  - Edge: `5xicx` (Tor SAFECOOKIE), `z5fxs`, `5vu81`, `ai6eh`, `qhl4n`.
  - Also closed: `qdoh7` and `akn6b`. `3231q` stays open: the dispatcher must hold the IPv6 FIFO head until the link send completes.
- **Breaking config change (`z5fxs`):** a config file that sets `node.identity.nsec` is now refused at load. The error names the migration: put the key alone in `<config dir>/fips.key` with mode 0600, set `node.identity.persistent: true`, and delete the nsec line. In-memory YAML from embedding hosts (libfipsnode) may still carry `nsec`.
- **Found at integration and fixed before merge:**
  - `5vu81` test race (1ca90f49b): the simulated BLE radio controls now return only after they have been applied. Before, 6 of 120 runs aborted on Linux.
  - `u3hqy` (2d1ae8056): `gof_sched_init` cleared the scheduler state before reading the worker and poller presets. With libfipsnode's switch from `setenv` to `gof_set_nworkers`, fipsd would have run on 1 worker. Now covered by regression tests.
- **New:**
  - P2: `n64iq.16` (Windows static archive symbol hiding).
  - P3: `r3nqp` (a Windows `FipsdUstackTest` stall that predates this wave), `c65a5` and `rm89s` (shim back-pressure instead of drops), `o2xea` (lwIP loss recovery), `gztaj` (gateway rules-ready wait and proxy NDP), `b6ww1` (spike script still uses `nsec`), `u60ic` (`FipsdBleTwoNodesSduTest` sometimes waits about 30 s), `fnimg` (full-tree `-Werror` breakages outside FIPS).
  - P4: `4cqex`.
- **Integrated gates:**
  - macOS: ASan 286/286 and TSan 285/285, `fips-diff` 18/18, the ustack/loopback/FipsNode/BLE/runtime set ×10 under both, soak passed.
  - Linux: GCC `-Werror` 287/287 with 0 warnings, `fips-diff` 18/18, ×20 repeat set clean.
  - Windows ARM64: build plus subset 166/166.

**Wave 32 (merged at da8b2c230):**
- **Embedded library:** `n64iq.9`, `.10`, `.11`, `.16` and `.17` are closed. The `n64iq` epic stays open for `n64iq.18`, the Windows leg of the example and out-of-tree tests.
  - `.9`: the example program `fipsd/examples/fipsnode/` and an out-of-tree two-process pkg-config test, for both shared and static linking. libfipsnode now installs as its own `fipsnode` component. The static `.pc` now uses `-L<libdir>/fipsnode-static -lfipsnode` (GNU ld dropped the archive when it was named by path).
  - `.10`: the in-tree two-node test already existed. Added an opt-in privileged netns interop test, `FipsNodeNetnsInteropTest`, that runs a TUN-mode fipsd against the embedded library.
  - `.11`: the pair test runs on Windows against both the DLL and the static archive.
  - `.16`: the Windows static archive renames every non-API global, and its `.pc` lists the system libraries. Covered by `FipsNodeStaticHostTest`.
  - `.17`: node state follows the transports and arrives as `FIPS_EVENT_STATE` events; UDP and TCP bind during start. libfipsnode is now ABI 2.
- **`r3nqp`:** Windows AF_UNIX can lose end-of-stream for a receive posted during shutdown; a standalone Win32 program reproduces it. Windows ustack stream pairs are now always loopback TCP, and `socket_dir` is removed.
- **Shim and lwIP:**
  - `c65a5` and `rm89s`: the shim waits when the node mailbox is full instead of dropping. `fipsd_ipv6_pipe_send` returning EAGAIN now means "hold the packet and resend when writable". Many-stream throughput went from 58 to 790 Mbit/s on macOS and from 52 to 390 on Linux; retransmits fell from about 270 to 16.
  - `o2xea`: NewReno partial ACKs, immediate ACKs for gap-filling segments, a 1 s initial RTO, and three fixes for disagreements with a Linux peer. 1% loss on the TUN path passes 30/30.
  - `3231q`: datagrams to an established session wait in order behind a route lookup; ICMPv6 Packet Too Big and No Route answers quote the original packet.
  - Design note in `docs/designs/`.
- **Small fixes:**
  - `gztaj`: the gateway waits for NAT and NDP rules before answering DNS, and runs proxy NDP changes concurrently.
  - `b6ww1`: the spike script uses `fips.key` files.
  - `fnimg`: full-tree `-Werror` builds pass.
  - `4cqex`: the libgo Darwin offset symbols are gone.
- **`u60ic` stays open:** the BLE test's `settled()` also waits for the losing crossing IK leg, which can live about 30 s. The cause is identified but not yet fixed.
- **Found at integration:** a lane-local conflict in `fipsnode.cmake` was resolved by merging C-win into C-embed. `FipsdUstackLossRecoveryTest` had two races in its own test seam, about 1 run in 60 on Linux; both are fixed in the test only, with no stack changes.
- **New:** `n64iq.18`, `cz1sk` (Windows embedded nodes wake on a 1 s network timer), `tb7iq` (`-Wformat` in `tests/test_channel_incremental.c` on Windows), `nkmdx` (predictable lwIP ISN), `sluuo`, `s1dy6`, `ncqu2`, `bthow` (the notices channel drops delivered host datagrams), `fdv9b`, `rqzo4`, `oj8zv`.
- **Integrated gates:**
  - macOS: ASan 295/295 and TSan 294/294, `fips-diff` 18/18, the ustack/IPv6/loopback/FipsNode/BLE/runtime/process set ×10 under both, soak passed.
  - Linux: GCC `-Werror` 290/290 with 0 warnings, `fips-diff` 18/18, the same set ×20 clean after the test fix, privileged netns interop passed.
  - Windows ARM64: build plus subset 171/171, ustack/FipsNode ×30 clean.

**Wave 33 (merged at 1b6bd8b4d):**
- **Host IPv6 path:**
  - `bthow`: IPv6 notices that reach the host wait when the channel is full instead of being dropped.
  - `fdv9b`: the dispatcher keeps the head of the IPv6 queue until the datagram is sealed and sent. If the final send fails, the ICMP answer quotes the original packet.
  - `rqzo4`: Packet Too Big at release is documented as intended C behaviour.
- **Embedded library:** `n64iq.18` is done, so the `n64iq` epic is closed. The example and the out-of-tree two-process test now run on Windows. The out-of-tree test checks that no `--allow-multiple-definition` is needed.
- **Windows:**
  - `cz1sk`: netmon wakes on `NotifyIpInterfaceChange` and `NotifyUnicastIpAddressChange`; a new elevated test, `FipsdNodeNetmonChangeTest`, covers it.
  - `oj8zv`: the IPv6 shim tests are registered on Windows.
  - `tb7iq`: the `-Wformat` warning is fixed.
- **Userspace TCP stack:**
  - `nkmdx`: initial sequence numbers follow RFC 6528, a keyed SipHash of the 4-tuple plus a 4 µs clock, with a new key for each stack.
  - `sluuo`: the stack resends a TIME_WAIT ACK that the pipe refused, and a SYN no longer counts as a retransmission.
  - `ncqu2`: windows are 64×MSS. One stream is 31–35% faster, and mixed TUN at 50 ms round trip is 44–86% faster. Memory per connection goes from about 204 to 280 KiB.
  - `s1dy6`: the perf tool pairs each stream with its own listener, warms up first, and samples after the stack goes quiet.
  - `4zmkn`: lwIP's ephemeral port could wrap to 0, failing 1 in 16,384 processes. Fixed.
- **Flaky tests:**
  - `u60ic`: the BLE two-node test forms its pair over one channel. Its 30 s waits went from 60/150 runs to 0/1,500.
  - `dyelh` (a node bug): a dial leg now checks its address's state through a new optional transport op, `connection_state`, instead of trusting a stale DISCONNECTED. BLE implements the op. Failures went from 7/750 to 0/750.
  - `d5348` and `3ski6` stay open. Neither reproduced in about 2,000 runs. `d5348` now prints its peers and legs when it times out.
- **Found at integration:** `VERSION_MANIFEST.md` conflicted; both entries were kept. The opt-in soak needs `-DFIPSD_ENABLE_INTEROP_SOAK=ON` in a fresh build.
- **New beads:** `0fqh4` (spurious fast-retransmit cascade), `t94a7`, `jqi14`, `hllw3` and `mmbvh`. Wave 34 is taking all five.
- **Integrated gates:**
  - macOS: ASan and TSan 295/295, `fips-diff` 18/18. The ustack/IPv6/loopback/FipsNode/BLE/runtime/process/lwIP set passed ×10 under both (45/45). Soak passed (653 s).
  - Linux: GCC `-Werror` 291/291 with 0 warnings. The set passed ×20 (43/43). Privileged netns interop passed.
  - Windows ARM64: 0 warnings. The subset passed 180/180, and ustack/FipsNode/IPv6 ×30 passed 31/31.

**Wave 34 (merged at 7bb191d25):**
- **Dial legs:**
  - `hllw3`: a dial leg reaped at its deadline while its peer still has a live link is now kept, ported from upstream `hold_lost_dial`. An addressed dial becomes a Request path candidate, an mDNS advert goes back to the mDNS feed, and a neighbour claim keeps nothing. Legs now record where their dial came from. `HANDSHAKE_FAILED` is no longer sent for a peer that is still linked, as upstream; hosts see this change. New test: `FipsdUdpLostDialTest`.
  - `t94a7`: upstream has the same late leg, so this is a test change. BLE two-node steps 1 and 7 count as settled once only "late" legs remain, meaning legs whose first msg1 went out after the node had linked that peer. Slow ~31 s runs went from 19/600 to 0 (SDU) and from 1/240 to 0 (FD).
- **Transports:**
  - `jqi14`: TCP, Tor and Nym implement `connection_state`, so a stale DISCONNECTED can't end a new dial. Covered by a deterministic TCP regression test.
  - `mmbvh`: the netmon fallback timer runs at `node.netmon.poll_interval_secs` (default 5 s) on every platform, alongside the native change notifications.
- **Userspace TCP stack, `0fqh4`:** bare ACKs were numbered 1–3 bytes below `RCV.NXT`, because the peer's window edge is rounded to the window scale. lwIP took them as duplicate ACKs and replied, which set off false fast retransmits and NewReno partial-ACK resends. Three fixes:
  - The output hook numbers ACKs from the actual send sequence when the edge is off by less than one window-scale unit, as Linux `tcp_acceptable_seq` does.
  - The input hook drops bare ACKs outside the window and answers them at most every 500 ms, counted in a new `oow_acks`.
  - A one-token lwIP change in `tcp_in.c` (`rcv_wnd - 1` → `rcv_wnd`), marked and documented.
  The zero-loss scenario went from up to 288 retransmissions to 0 on every platform. Loss recovery and throughput are unchanged.
- **Found at integration:** `VERSION_MANIFEST.md` conflicted at each merge; every entry was kept.
- **New beads:** `65sa6` (Tor watchdog flake, predates jqi14), `7kojg`, `n11dl`, `9q3af` (P2, mixed 50 ms segment loss inside fipsd) and `85vxz`. Wave 35 is taking them.
- **Integrated gates:**
  - macOS: ASan and TSan 296/296, `fips-diff` 18/18, the repeat set ×10 under both (57/57), soak passed (658 s).
  - Linux: GCC `-Werror` 292/292 with 0 warnings, the set ×20 (55/55), privileged netns interop passed.
  - Windows ARM64: 0 warnings, 180/180, ustack/FipsNode/IPv6/TCP/netmon ×30 (33/33).

**Wave 35 (merged at 4a1c31ead):**
- **Mixed-mode loss, `9q3af`:** nothing was lost inside fipsd. Frames left and arrived in order. The cause was netem delay on the test namespace's loopback: the kernel spread one flow across several CPUs' receive queues, so it arrived reordered. Both TCP ends run Reno without SACK, so the reordering looked like loss.
  - `mixed_tun_interop.sh` now steers the loopback's receive work to CPU 0, as a real card's RSS would, and checks that the setting took. `REORDER=1` keeps the old behaviour as a stress mode. `STATS_DIR`/`PCAP` and `mixed_stats.py` report late and missing frames per link and holes per flow.
  - At 25 ms, kernel retransmits went from a median of 118 to 1 (the SYN), and median run time went from 4.29/7.49 s to 3.27/5.00 s (kernel/embedded).
  - Six fipsd drop counters that were counted but never reported (`send_failed`, `backpressure`, `stale`, `frames_dropped`, `decrypt_failed`, `replay`) are now logged at the first drop and at every doubling.
- **Paths:**
  - `7kojg`: a control `connect` naming an address of a live peer now gets upstream's `connect_candidate` reply, and with multipath on, the address is held as a Request path candidate. fipsd is now 0.2.0, unreleased, because the control reply changed; no ABI or wire change.
  - `n11dl`: BLE step 5 settles past late legs. Step 6 no longer assumes step 5 left no legs. Slow step-5 waits went from 3/600 to 0.
- **Tor and the build:**
  - `65sa6`: the stream-lane fixture now makes the writer park deterministically, by never reading the far end first. It was a test bug; under load the pass rate went from 17/40 to 40/40. The watchdog now names the signal it was waiting for.
  - `85vxz`: `-DGO_ENABLE_TSAN=ON` now instruments the whole workspace in every build type. Before, non-Debug TSan builds instrumented only nsync.
- **Found at integration:** ASan/UBSan have the same problem without a Debug build type, filed as `69pyw` (P2); the gates use Debug, so they are unaffected. `VERSION_MANIFEST.md` conflicted at each merge; every entry was kept. The soak now runs separately, to stay under the 2-hour background limit.
- **New beads:** `69pyw`, `6onh5` (UDP EAGAIN drops where upstream retries), `ywdqs` (Reno without SACK can't absorb reordering), `ingdr`, `lwzr1` and `o6g67`.
- **Integrated gates:**
  - macOS: ASan and TSan 297/297, `fips-diff` 18/18, the repeat set ×10 under both (66/66), soak passed (660 s).
  - Linux: GCC `-Werror` 293/293 with 0 warnings, the set ×20 (64/64), privileged netns interop passed.
  - Windows ARM64: 0 warnings, 180/180, ustack/FipsNode/IPv6/TCP/netmon/stats ×30 (35/35).

**Wave 36 (merged at 26507056f):**
- **Embedded library, `5ectc` (P1):** new `fips_node_peer_add` and `fips_node_peer_remove`. A host can name a rendezvous peer on a running node and have its traversal offers admitted under `configured_only`, without a restart. This covers metadesk's runtime counterpart.
  - `traversal_allowed()` checks a lock-guarded set of runtime-added peers before the config. TRACK and UNTRACK are queued in call order.
  - Removing a peer keeps an existing link and doesn't redial it, matching upstream `update_peers`.
  - libfipsnode is now ABI 3 (additive), exporting 26 symbols.
  - New test: three processes, `FipsNode{Shared,Static}RendezvousTest`, on the local relay fixture. On Windows the calls return `ENOTSUP` until rendezvous is ported (`k2vq7`).
  - The Nostr protocol review raised `da3zw` (P2): an add or remove reopens the main subscription with a gap, so an offer sent in that window waits for the sender's retry.
- **Build:**
  - `69pyw`: `cmake/NostrcSanitizers.cmake` applies ASan, UBSan and TSan before every first-party target in every build type. The per-library Debug-only copies are gone, so Release ASan builds now instrument code.
  - `lwzr1`: generated `signer_dbus.c` builds without `-Wpedantic`, so a full Linux GCC `-Werror` build has 0 warnings.
- **Userspace TCP stack, `ywdqs`:** SACK is on (`LWIP_TCP_SACK_OUT 1`). The hooks add D-SACK. Against a SACK peer, the stack recovers as RFC 6675 describes: it counts duplicate ACKs that carry data or move the window. It also undoes a needless recovery (RFC 3708), raising that connection's threshold up to 32, and sends new data below the threshold (RFC 4653).
  - With `REORDER=1` at 25 ms, kernel/lwIP retransmissions went from 121/205 to 2/14 and transfer time from 7.45 s to 3.74 s. 1% loss is neutral, and the kernel's timeouts there went from 3.5 to 0.
  - ncqu2's SACK slowdown was lwIP's Reno not counting Linux's compressed or data-carrying duplicate ACKs.
  - New test: `FipsdUstackReorderTest`.
- **Transports:**
  - `6onh5`: UDP waits for the socket to become writable on EAGAIN, ENOBUFS or WSAEWOULDBLOCK. A zero-timeout try holds the frame and the rest of its batch in order. `send_failed` now counts only real failures, and macOS and Windows batch sends too. New test: `test_udp_backpressure.c`, which on Linux fills `SO_SNDBUF` in the kernel with `sch_plug`.
  - `o6g67`: `test_tcp.c`'s lane writer parks deterministically. With 256 KiB buffers it went from 0/40 to 40/40.
  - `ingdr`: a product race. A msg1 resend over a dead channel now starts a background connect, as upstream's `may_dial` does. New test: `carrier_lost_under_msg1`.
- **Found at integration:** wave36/embed's rendezvous test called `apply_sanitizers`, which wave36/build had removed. Fixed at 26507056f. The macOS TSan ×10 repeat hit the 2-hour background limit after 688 passes and 0 failures, and the 5 tests it hadn't reached then passed ×10 separately.
- **New beads:** `da3zw` (P2), `zgxad`, `k2vq7`, `gvvki` (orphan recovery), `3ey7y` and `dhu8j` (Windows, pre-existing), `n9rbl` and `n8pt0`.
- **Integrated gates:**
  - macOS: ASan and TSan 302/302, `fips-diff` 18/18, the repeat set ×10 (ASan 77/77, TSan complete as above), soak passed (658 s).
  - Linux: GCC `-Werror` 297/297 with 0 warnings, the set ×20 (74/74), privileged netns interop passed.
  - Windows ARM64: 0 warnings, 182/182, ustack/FipsNode/IPv6/TCP/UDP/netmon/stats ×30 (40/40).

**Wave 37 (merged at 00e107839):**
- **Nostr rendezvous and the embedded library:**
  - `da3zw` (P2): when the peer set changes, the advert REQ is replaced make-before-break. Each relay and role gets its own libnostr pool subscription handle, as upstream's `push_subscribe` does. The traversal REQ is never touched, and the old advert REQ is CLOSEd at the replacement's EOSE. The replacement uses `since` = now − TTL, adverts are deduplicated by `event.id`, and a burst of adds/removes becomes one replacement. If NIP-11 `max_subscriptions` leaves no room, the old REQ closes first. If the relay CLOSEs the replacement, the old REQ is given up only for a cap, rate-limit or AUTH reason. Relay retries and NIP-11 re-probes no longer `pool_stop`. New `FipsdNostrRuntimeTest` cases cover an offer sent in mid-change and a refused replacement.
  - `zgxad`: `fips_node_peer_connect(node, npub, transport, addr, flags, &outcome)`, ported from upstream `api_connect`: a one-shot dial that isn't persisted and never reconnects. It shares `hs_connect` with the control `connect`. libfipsnode is now ABI 4 (27 exports). New test: `FipsNode{Shared,Static}ConnectTest`.
- **Windows:**
  - `k2vq7`: Nostr relay rendezvous and UDP traversal now run on Windows. The rendezvous, Nostr runtime and traversal tests pass there, against both the DLL and the static archive. libsoup-3.0 is now a required test dependency on Windows; on the shared VM it was provisioned in a private prefix (`0odrl`).
  - `dhu8j`: turning on Nym on Windows is rejected at configure time, because the SOCKS5 stream owner isn't ported.
  - `3ey7y`: the mock relay formats frames portably. It stays open for `nwhh3`: POSIX-only `libnostr` tests still break a full Windows build.
- **Userspace TCP stack, `gvvki`:** SACK recovery state now lives in a per-PCB ext-arg slot that lwIP frees in `tcp_free`, so orphaned and detached PCBs keep RFC 6675 recovery, D-SACK undo and NewReno partial ACKs. There is a new `rtos` counter. At 1% loss with reordering, the worst close tail went from 2.60 s to 1.42 s. New test: `FipsdUstackOrphanLossTest`.
- **BLE:**
  - `n8pt0`: a send that finds no link starts a background dial, as upstream's `send_lane` does. The Disconnect farewell is only sent while the link is still held, and a redial joins an abandoned dial already in flight. New tests: `FipsdNodeFarewellTest` and a send-miss case in `FipsdBleTest`.
  - `n9rbl`: pooling a link resolves that device's pending probe.
- **Long-standing flakes closed:**
  - `d5348`: reproduced at the CI commit 8fb9a5fcb in 5/150 runs. The cause was the crossing-probe replace killing both links; `u60ic` (wave 33) removed it. The final tree passed 3,000/3,000 loaded runs.
  - `3ski6`: 2,800 stress runs with 0 failures. The likely fixes are 6d3fd6bad and the qxcu9 headroom gating.
- **Found at integration:**
  - Three conflicts: the relay fixture (resolved with both lanes' hooks), the `test_fipsnode.c` header comment, and `windows.cmake`. In `windows.cmake` the farewell test is registered before the directory-wide DLL PATH block.
  - `node.h` and the fipsnode README drop the Windows `ENOTSUP` exception.
  - The macOS TSan ×10 again hit the 2-hour background limit, after 695 passes and 0 failures. The 16 tests it hadn't reached passed ×10 separately. From now on the TSan repeat set is split.
- **New beads:** `bubmr` (NIP-11 `max_filters >= 1`), `fz3ea` (connect to a held but unlinked peer), `zx71h` (farewell after a notified removal), `nwhh3`, `0odrl`, `46i2p`, `xxptg`, `w4ktp` (RACK-TLP style tail loss) and `zfm86`.
- **Integrated gates:**
  - macOS: ASan and TSan 306/306, `fips-diff` 18/18, the repeat set ×10 (ASan 89/89; TSan complete as above), soak passed (659 s).
  - Linux: GCC `-Werror` 301/301 with 0 warnings, the set ×20 (86/86), privileged netns interop passed.
  - Windows ARM64: 0 warnings, 194/194, ustack/FipsNode/IPv6/TCP/UDP/netmon/stats/Nostr/farewell ×30 (53/53).

**Wave 38 (merged at 573990f28):**
- **Node and Nostr rendezvous:**
  - `bubmr`: the NIP-11 gate accepts `max_filters` of 1, since every REQ carries one filter.
  - `zx71h`: a link's Disconnect farewell is sealed and sent before the node closes the connection, so TCP and BLE peers now receive it after a notified removal. `FipsdNodeFarewellTest` relinks B->A over TCP.
  - `fz3ea`: connecting to a held peer that has gone quiet dials the new address beside the existing link, as upstream's `refreshed: true` does.
- **Userspace TCP stack:**
  - `46i2p`: a FIN that lwIP could not queue (`TF_CLOSEPEND`) is held until the stream's last segment can carry it, instead of being appended to a retransmission moved back to unsent.
  - `w4ktp`: a lighter RACK-TLP. A lost retransmission or a lost tail is resent before the RTO. At 1% loss, mixed runs went from 47 RTOs in 50 runs to 0 in 40.
  - `zfm86`: SYNs back off as a kernel does, for about 63 s in total, instead of lwIP's 6.75 s budget without backoff. **Behaviour change:** an embedded connect to an unreachable peer now takes about 63 s to fail.
  - `xxptg` (still open): `FipsdUstackBackpressureTest` now reports which kind of retransmission happened (SYN, bare FIN or data) and the TLP and RTO counters. It didn't reproduce in 300+ Windows runs. The remaining candidate is filed as `73694`.
- **Windows:**
  - `nwhh3` and `3ey7y`: libnostr and the `Testing/` mock relay build on Windows ARM64 with 0 warnings, and their fixtures pass. The remaining non-FIPS all-target failures are split out as `2dx8n`.
  - `0odrl`: libsoup is optional again. Without it, Windows configures and names the eight relay tests it skips. With a private libsoup 3.8.1, all eight pass.
  - `a5g07`: the managed WebSocket keeps lws's in-flight receive frames during a receive pause and resumes reading on drain. lws 4.5.8 keeps parsing after `lws_rx_flow_control`. This is a PATCH-level fix in the unreleased libnostr 2.5.3, with no API or ABI change.
- **Found at integration:**
  - `FipsdNodePathPresenceTest` and `FipsdNodeAclAdmissionTest` failed every time under macOS ASan Debug, with a fiber stack overflow in `fips_settle_leg_open`. The failures bisected to the node lane.
  - Cause: fz3ea's split of `dial_leg` let the compiler inline `dial_open`, which needs about 19 KB of stack, into it.
  - Fix (33b3e750f): `dial_open` and a new `link_down` helper are `noinline`.
  - Master's dial/settle chain already used about 243 KB of the 256 KB fiber stack, so this is filed as `4pg4o` (P2).
- **New beads:** `4pg4o` (P2), `73694`, `iyyk8`, `qi3vl`, `3r1yt`, `2fbim` and `2dx8n`.
- **Integrated gates:**
  - macOS: ASan and TSan 311/311 with 0 warnings, `fips-diff` 18/18, the repeat set ×10 (ASan 94/94; TSan, split into two halves, 44/44 and 50/50), soak passed (655 s).
  - Linux: GCC `-Werror` 306/306 with 0 warnings, the set ×20 (91/91), privileged netns interop passed.
  - Windows ARM64: 0 warnings with a private libsoup 3.8.1, 198/198, ustack/FipsNode/IPv6/TCP/UDP/netmon/stats/Nostr/farewell/connect ×30 (57/57).

**Wave 39 (merged at cbaf46034):**
- **Embedded library (libfipsnode) and Nostr rendezvous:**
  - `w66or` (P1): a `fips_node_stop()` that races `fips_node_start()` always drains, shuts down and joins the runtime. `fips_node_start` records the thread under `node->mu` before `start_done` is published. New test: `FipsNodeStartStopRaceTest` (seam-driven), plus a 40-round start/stop mode for the shared and static tests.
  - `89qiv` (P1): a node restarted with the same key re-links over the rendezvous in about 2.3 s instead of after B's 120 s answer window.
    - Cause: our traversal kept a handed-off session ESTABLISHED until the attempt deadline, where upstream ends it at `punched`, so A dropped both its own CONNECT and B's fresh offer.
    - A new attempt for a key now supersedes that key's handed-off session.
    - Both rendezvous tests gain a same-key restart phase.
  - `edu77` (P2): the host can see rendezvous health. **libfipsnode is now ABI 5**, additively:
    - new enum `fips_rendezvous_state` (NONE, CONNECTING, UP, FAILED);
    - new `fips_node_status` fields `rendezvous`, `relays`, `relays_usable`, `relays_live` and `advert_published`, carved from the reserved space, so the struct size is unchanged;
    - new event `FIPS_EVENT_RENDEZVOUS = 11`.
    - A RUNNING node whose rendezvous FAILED reports DEGRADED, and `fips_node_peer_add` then returns ENETDOWN. The exports are unchanged (27).
    - Health is driven by events: UP means every REQ on a live advert relay and a live signal relay is past EOSE, and `advert_published` is set only on an OK true.
  - `iyyk8`: the NIP-11 gate counts the refetch's extra subscription. The refetch makes room through the da3zw swap or skips that relay. An `error:` CLOSED is re-sent once there's room; a `rate-limited:` CLOSED waits for the relay's backoff.
- **Userspace TCP stack:**
  - `ip5iq` (P1): a graceful stop no longer reports quiesced while the up pump holds bytes it has just read. The check now samples the socket before the in-flight count, the reverse of the pump's order. New tests: `FipsdUstackStopInflight{,LoopbackTcp}Test`, seam-driven; before the fix the reader got 0 of 3000 bytes.
  - `73694`: packets already queued in the pipes are fed into lwIP before its timers run, so an ACK that has arrived can't lose to an RTO or TLP. New test: `FipsdUstackQueuedAckTest` (before the fix, 2 RTOs per run).
  - `xxptg`: closed on the mechanism (73694). 402 loaded Windows runs per build showed 0 failures either way.
- **Node:**
  - `4pg4o` (P2): settlement plans, rekey records and Bloom's per-bit counts are off the dispatcher stack. The peak dispatcher stack under macOS ASan Debug went from 228,896 to 47,232 bytes of 262,144.
    - Guards: `-Wframe-larger-than=16384` on the dial/settle sources, and `FipsdNodeStackBudgetTest`, which fails above half the stack. `session.c` is excluded from the frame limit and tracked as `ulogl`.
    - libgo gains `gof_stack_paint` for the measurement.
  - `2fbim`: a connection-closed event waits for the frames read before it, so a Disconnect followed by EOF is recorded as a Disconnect with the sender's reason. New test: `FipsdNodeCarrierClosedTest`.
  - `qi3vl`: a close for a replaced connection is ignored, and TCP accepts a new connection while a closed one drains, matching upstream. An operator `connect` right after a `disconnect` links. New test: `FipsdTcpReconnectTest`.
  - `3r1yt`: the control `connect` (fresh dial) and `disconnect` replies are byte-exact with upstream `api_connect`/`api_disconnect`. New test: `FipsdControlRepliesTest`. A disconnect of a peer that is only being dialled still differs from upstream; that's `jck95`.
- **Windows build:**
  - `2dx8n`: the non-FIPS test sources (nip55l core, libblossom, libvault, top-level tests) build on native Windows ARM64. The full all-target build has 0 warnings and its CTest passes from a plain MSYS2 PATH (454 passed, 6 capability skips, 0 failed).
  - `eymbm`: the NIP-05/11/46/47 tests find the build-tree JSON DLL.
  - `lv8g1`: libnostr closes a retired WebSocket synchronously between service calls. On Windows, lws can advance a writable upgrade and replace the timeout an async kill depends on, leaving a detached connection open. `test_relay_teardown_leaks` went from 21/30 to 30/30.
- **Found at integration:**
  - Only the usual `VERSION_MANIFEST.md` conflicts. The node lane's paragraphs no longer claim ABI 4 (cbaf46034).
  - The first integrated gate run was invalidated because the Mac went into clamshell sleep mid-run. Its TSan "timeouts" were tests that had already finished but couldn't exit while suspended. Mac gates were rerun one at a time under `caffeinate`.
- **New beads:** `frbjo`, `7axc8`, `99vl0`, `ulogl`, `l0blp` and `jck95`.
- **Integrated gates:**
  - macOS: ASan 321/321 and TSan 321/321 (0 warnings in our code; nsync's deprecations only), `fips-diff` 18/18, the repeat set ×10 (ASan 108/108; TSan halves 47/47 and 61/61, with 0 TSan reports), soak passed (662 s).
  - Linux: GCC `-Werror` 316/316 with 0 warnings, the set ×20 (98/98), privileged netns interop passed.
  - Windows ARM64: 0 warnings with a private libsoup 3.8.2, 206/206, ustack/FipsNode/IPv6/TCP/UDP/netmon/stats/Nostr/farewell/connect ×30 (63/63).

**Wave 40 (merged at 7f84d428a):**
- **Userspace TCP stack:**
  - `7axc8`: a graceful stop that races an application half-close now sends the FIN instead of a RST.
    - The quiesce check sampled `FIONREAD`, which can't see the end of stream. It now takes one sample that does: a non-blocking peek on POSIX, or `FIONREAD` plus a zero-timeout `select` on Windows.
    - On a loopback-TCP pair it first samples what the application end hasn't had acknowledged yet (`SIOCOUTQ`, `TCP_CONNECTION_INFO`, `SIO_TCP_INFO`), with the same ordering argument as ip5iq.
    - New tests: `FipsdUstackStopHalfClose{,LoopbackTcp}Test` and `FipsdUstackStopUnsentLoopbackTcpTest`.
  - `99vl0`: the RTT estimator locked out in two ways. Every retransmission wiped all send times, and a full 32-entry timing ring dropped its oldest entry, which is the next one to be ACKed. Late ACKs therefore never raised SRTT, and every silence drew a needless tail-loss probe.
    - Now only an ACK covering resent data gives no sample (Karn by sequence range), and the ring keeps its oldest entries.
    - New test: `FipsdUstackLateAckTest`, where probes went from 14 to 0–1. `FipsdUstackTest`'s limit is unchanged.
- **Node:**
  - `ulogl`: `session_send` and `hs_session_tick` each built a 33 KB `session_ext` on the dispatcher stack just to ask whether a destination has coordinates. A new `dest_known()` makes no copy, cutting the frames (TSan Debug) from 36,176 to 288 bytes and from 36,352 to 448.
    - `session.c` is now under `-Wframe-larger-than=16384`.
    - `FipsdNodeStackBudgetTest` gained send-path legs. The peak dispatcher stack is now 47,232 bytes under ASan and 28,336 under TSan.
  - `jck95`: a control `disconnect` with no peer record answers `peer not found: <npub>` and leaves the dial running, as upstream does. Npub errors use upstream's exact wording, checked against upstream's own parser on 60,056 generated inputs. libfipsnode's `peer_remove` isn't affected.
  - `l0blp`: handlers take an optional `published` channel, pulsed after every snapshot, so `nt_await_converged` is complete on events in every build. New test: `FipsdNodeConvergedWakeTest`.
- **Nostr rendezvous:**
  - `frbjo`: before a local CONNECT, the traversal actor asks the dispatcher, in order behind the handoff, whether the peer already has a link or a pending leg. A live advert no longer replaces a handed-off session still running IK. Upstream's reconcile skips peers that are already connecting too.
  - `ka1el`: CONNECT is now answered by event id, so a queued CONNECT no longer marks the advert delivered.
    - A decline because the node is busy, or an accepted HANDOFF whose IK leg ends unlinked, arms a one-shot dispatcher watch.
    - The watch sends RECONSIDER, and the actor re-offers the cached advert only if the event id still matches and the advert is unexpired and out of cooldown.
    - No timers are involved. New tests: `FipsdNostrTraversal_handoff` and `_handoff_failed`.
  - `q9vyo`: a pre-existing product race. The relay delivers an injected event to every open REQ, so a copy of a traversal offer arriving on an advert REQ could overtake the armed offer on the traversal REQ. Each subscription handle now accepts only its own REQ's kind. Under 8 CPU spinners on Linux, base failed every round; the fix passed 90/90. New test: `stray_signal`.
- **Performance, `1uyih`:** measured, not kept.
  - Clock reads are now 5% of busy samples on macOS, mostly libgo's idle wait, and about 0.35% on Linux.
  - A batch "now" per dispatcher pass, over 12 alternating locked pairs per platform, didn't improve CPU per datagram, so the code was reverted.
  - The numbers and the per-call-site reasoning are in `fipsd/docs/perf.md`. The remaining Darwin idle-wait cost is tracked under `u19cz.21`.
- **Found at integration:** only the usual `VERSION_MANIFEST.md` conflicts. The first E-nostr agent's steer couldn't be delivered, so a fresh session finished ka1el and q9vyo in the same worktree.
- **New beads:** `891h5`, `jvrl9`, `om0oq` (P4) and `hxa8e`.
- **Integrated gates:**
  - macOS: ASan 328/328 and TSan 328/328 (0 warnings in our code), `fips-diff` 18/18, the repeat set ×10 (ASan 115/115; TSan halves 51/51 and 64/64, with 0 TSan reports), soak passed (657 s).
  - Linux: GCC `-Werror` 323/323 with 0 warnings, the set ×20 (104/104), privileged netns interop passed.
  - Windows ARM64: 0 warnings with a private libsoup 3.8.2, 213/213, ustack/FipsNode/IPv6/TCP/UDP/netmon/stats/Nostr/farewell/connect ×30 (69/69).

**Wave 41: libgo scheduler, a fresh design approach (merged at d70c230cb):**
- **Design:** `docs/designs/libgo-scheduler-worker-pollers-2026-12-15.md`.
  - It re-verified wave 30's design against current code. The diagnosis still holds: collapse is an absorbing state, colocation acts as flow control, and the receiver has about 1.7 ms of headroom.
  - It compared five architectures and recommends **worker-owned pollers** (each worker owns its kqueue/epoll and idles in it) over wave 30's netpoll token. The token scatters fibers and relies on backstop timers that Darwin runs 25–50% late. Spin-then-park lost on CPU in every probe.
  - Staged plan: 0, poller routing and 1 poller by default; 1, Darwin owned idle wait; 2, owned netpoll; 3, placement, only on quieter hardware; 4, dispatcher-owned UDP receive.
  - Acceptance rests on noise-robust metrics: wakes per readiness, deterministic count-based tests, microbenchmarks, and CPU per datagram as *paired* same-round differences (≥ 8 pairs, ≥ 7/8 the same sign, ≥ 2%). An A/A gate run on this Mac showed arm medians 5.2% apart between identical binaries.
  - New bead `u19cz.24`: with wave 31's `workers/4` pollers on one kqueue, every readiness woke every poller.
- **Instrumentation (`u19cz.23`):**
  - libgo: opt-in placement and wake statistics (`GOF_SCHED_STATS=1`): per role, runs per worker, migrations, longest quantum and co-location; per wake kind, signals, `sleepers_add` signals and skips, idle-wait endings and wasted wakes.
  - fipsd: fiber roles, a `sched_stats` control request, and a separate `native.drop_sink_full` counter (B2).
  - `perf_loopback.py`: stall exposure, schedstat run delay, placement traces, a scripted wake bracket and a fixed-300 point.
  - Stats-off matches base within +1% over 16 pairs. Base traces confirm the collapse on both OSes: ingress and delivery ran on the dispatcher's worker in at least 99.9% of runs. The idle wake bracket is exactly 2.0, and every macOS timed park wasted one wake on the idle worker.
- **Stage 0 (`u19cz.24`):** poller wakes route by the fiber's affinity whatever the poller index, and fipsd defaults to one poller (`cfg.pollers`, then `GOF_NPOLLERS`, then 1). In `GoFiberPollerRouteTest` the share of reads on the fiber's worker went from 1–2/200 to 200/200. Context switches per idle readiness with 4 workers went from 5.3 to 2.04.
- **Stage 1 (`u19cz.21`), opt-in `GOF_IDLE_WAIT=kqueue` (Darwin):** each worker idles in its own kqueue, with a latched `EVFILT_USER` wake and a one-shot `EVFILT_TIMER NOTE_CRITICAL` deadline. This enables the redundant-signal skip, notifies each later idle worker of an earlier deadline, and drops the REALTIME conversion.
  - Context switches per timed readiness: 3.08 → 2.16.
  - Timer lateness at 1 ms (p50): 508 → 21.5 µs.
  - Wasted wakes per datagram: about 1 → 0.
  - Fixed-100 CPU per datagram (paired, 8/8 the same sign, fresh A/A within ±1%): **−16.6% send, −29.9% receive**.
  - Fixed-500: 0/8 runs at ≥ 1% loss in either arm.
  - It stays opt-in pending a default-flip decision. New bead: `vsri2` (Linux deadline lateness on the VM, P4).
- **Integrated gates:**
  - macOS: ASan 332/332 and TSan 332/332 (0 warnings in our code), `fips-diff` 18/18, the libgo suite under TSan 62/62 with and without `GOF_IDLE_WAIT=kqueue`, FIPS under TSan with `GOF_IDLE_WAIT=kqueue` 331/331 with 0 TSan reports, the repeat set ×10 (ASan 119/119; TSan halves 54/54 and 65/65, with 0 TSan reports), soak passed (657 s).
  - Linux: GCC `-Werror` 327/327 with 0 warnings, the set ×20 (107/107), privileged netns interop passed.
  - Windows ARM64: 0 warnings, 214/214, the set ×30 (69/69).
- **Next (wave 42):** stage 2, owned netpoll (`u19cz.18`, `GOF_POLL=worker`), whose target is ≤ 1.2 context switches per idle readiness. Also decide whether `GOF_IDLE_WAIT=kqueue` becomes the Darwin default. Only processes that run the libgo fiber scheduler are affected: fipsd and libfipsnode hosts. gnostr and libnostr use `go_fiber_compat()`, which runs on OS threads. Before any flip: a second gated macOS block and an idle-node energy check, because `NOTE_CRITICAL` opts out of timer coalescing.

**Wave 42: scheduler stage 2, the Darwin default decision, bugs, and hosted CI (landed at 4b423c5ae and 8ab7f056a):**
- **B-bugs:** five fixes.
  - `891h5`: the ustack quiesce waits its full bound when an app dups and closes its loopback-TCP pair.
  - `jvrl9`: control refusals for connect, unbar, path and probe now match upstream wording.
  - `hxa8e`: the traversal actor no longer blocks on a synchronous dispatcher round trip.
  - `om0oq`: probe and rekey session removals drop the unread rekey carry.
  - `ojbrq`: the `coord_cache` bench builds under GCC 13 with `-Wpedantic`.
  - New bead: `aphkw`.
- **K-flip (`u19cz.25`): no flip.** `GOF_IDLE_WAIT=kqueue` stays opt-in.
  - A second gated block reproduced the CPU win: fixed-100 −12.7% send and −23.3% receive, 8/8 the same sign.
  - The energy rule failed at fipsd's default worker count: idle wakeups +21–35%, package-idle wakeups 4–10×, and at 1 Mbit/s +31–36% wakeups with sender CPU +6–10%.
  - A hybrid with `NOTE_CRITICAL` only for deadlines ≤ 2 ms also failed, at +8–20%.
  - Harness: `fipsd/tests/perf_energy.py`. Follow-up `u19cz.26`: every idle worker times out on the sleep heap's earliest deadline.
- **P-poll (`u19cz.18`, stage 2):** `GOF_POLL=worker` is opt-in on POSIX. Each worker owns its epoll or kqueue set and idles in it; no poller threads run.
  - Context switches per idle readiness: macOS 1.00–1.02, Linux 1.000–1.007. Starvation max 96–132 µs at W = 1, 2 and 4.
  - Kept, but `u19cz.18` stays open because macOS missed target M3: receiver CPU per readiness is 66–74% of stage 1 (`u19cz.28`).
  - New beads: `u19cz.27` (P2, more read gaps over 1 ms at fixed-100 on macOS) and `u19cz.29`. `vsri2` closed.
- **Hosted CI (epic `h3n5u`):** red on master since Dec 11; repaired.
  - **libfipsnode static archive** (`.1`): symbol isolation fixed for Apple ld under ASan, lld COMDAT handling and GCC link order; lwIP's `ip_data` built with `-fno-common`. This was breaking the core, fips, gi and hanami builds.
  - **FIPS tests on runners** (`.2`):
    - BLE FD now retires a dead carrier while its replacement is still dialing.
    - Two vendored lwIP back-pressure fixes: start the RTO and RTT sample only after the netif accepts a segment, and keep a delayed ACK when the pipe refuses it. Both are listed in `third_party/lwip/NOSTRC.md`.
    - Fixture races fixed.
  - **The rest:**
    - Perf reference keys (`.3`).
    - Shared test headers moved to `tests/common`, with no baseline growth (`.4`).
    - Signet CVE exceptions reviewed (`.5`).
    - The nip55l signer consumers were failing on a stale nostrdb patch that freed note metadata twice (`364y9`).
    - Pango dbgsym version drift (`.6`).
    - Signet relay-pool reconnect race (`9wn25`).
    - libgo owned-poll and idle-wait tests now check progress rather than host latency (`.7`, `.9`, `.10`).
    - The `packages.microsoft.com` 403 is now disabled once in `cache-apt` (`.11`).
    - The pending-FIN test was racing an 8 KB send buffer; this predated wave 42 (`.12`).
  - **Windows heap corruption (`zeewl`)**, found by the local ×30 repeat: winpthreads hands two threads the same key when both create their first TLS key at once, so libgo's worker key collided with nsync's and the runtime wrote run-queue entries into nsync's object. libgo now creates its keys at load. Regression test: `GoFiberTlsKeyRaceTest`. Upstream report: `6a41d`.
  - **Still open:** `h3n5u.8` (Windows two-node smoke loses its first echo; predates wave 42, 1 failure in 50 on master), `2sqay` (netem flake), `582ks`, `1xiod` and `u19cz.30`. `u19cz.30` covers `GOF_POLL=worker` plus `GOF_IDLE_WAIT=kqueue`, which ran in poller mode for one window of about 20 minutes and could not be reproduced afterwards.
- **CI policy change (`h3n5u.13`, user decision):** hosted CI runs only for a release, once per release.
  - `ci-selective.yml` and `fips-ci.yml` can now only be called from a release workflow.
  - `release.yml`, `groundhog-release.yml` and `fips-packaging.yml` each make the single CI call for their tags. `windows-build.yml` no longer calls CI, and signet releases run signet-ci only.
  - There are no hosted runs on push, PR, merge queue, schedule or manual dispatch.
  - Local gates before a land: one full pass per platform, plus repeats only for tests the diff touches.
- **Integrated gates (local, on dfe523c1c and 4b423c5ae):**
  - macOS ASan: 335/335, `fips-diff` 18/18, the repeat set ×10 (122/122).
  - macOS TSan: FIPS 335/335 with and without `GOF_POLL=worker`; libgo `^Go` 83/83 in the default, worker and worker+kqueue modes under both TSan and ASan, apart from the one-off `u19cz.30` failures; TSan half A ×10 (68/68).
  - Linux: GCC `-Werror` 330/330 with 0 warnings, the set ×20 (110/110), netns interop passed.
  - Windows ARM64: 0 warnings, 217/217, the set ×30 (71/71).
