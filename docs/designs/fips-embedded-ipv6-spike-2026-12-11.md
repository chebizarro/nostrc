# Embedded FIPS IPv6 without a TUN: userspace TCP over the IPv6 shim

Spike nostrc-28k61 (lane C-spike, wave 28), 2026-12-11. Consumer: metadesk epic md-yqcl (embedded FIPS node);
follow-on library: nostrc-n64iq. Production: `fipsd/src/ustack/` (public surface `fipsd/src/ustack/ustack.h`,
nostrc-n64iq.3). What is left of the prototype in `fipsd/spike/userspace_tcp/` (off by default) is the two-process /
mixed TUN tool, `spike_peer.c` and `mixed_tun_interop.sh` (see "Where the code is now").

## Context and scope

metadesk wants a FIPS node inside its own process: no admin rights, no separately installed fipsd, no TUN. Its
stream protocol is TCP + TLS (OpenSSL `SSL_set_fd`) to the peer's `fd00::/8` address over the daemon's TUN route
(`md_stream_connect_fips`). Keeping that wire protocol keeps TLS unchanged. It also lets an embedded peer talk to a
peer running the TUN daemon, since both put identical IPv6 packets on the mesh (FSP port 256).

The question was whether fipsd's IPv6 layer (`fipsd/src/ipv6/`) can be driven by a userspace TCP/IP stack instead of
a kernel TUN, which stack fits, and what an embedded node needs from fipsd's main assembly.

**Result: yes.** Two in-process nodes, two separate unprivileged processes, and an embedded node mixed with a
regular TUN-mode fipsd all completed TCP connects and verified multi-MiB exchanges through the real IPv6 shim with
lwIP as the host stack. No production code changed.

## Answers

### 1. Can `fipsd_ipv6_shim` run without a `fipsd_tun`?

Yes. The shim uses the TUN at exactly six call sites (`fipsd/src/ipv6/shim.c`):

| Use | Call | Where |
|---|---|---|
| frame read (host → mesh) | `fipsd_tun_read()` | reader fiber, one whole IPv6 packet per call, parks in libgo |
| frame write (mesh → host) | `fipsd_tun_write()` | writer fiber, after the inbound SYN clamp |
| readiness/cancel | `fipsd_tun_fd()` + `gof_io_reset_fd`/`gof_io_cancel_fd` | start/stop, to unpark the reader |
| own address | `fipsd_tun_address()` | at start (source of hairpin/unreachable answers, fragment headers) |
| name | `fipsd_tun_name()` | log line and firewall scope warning only |
| host drop counter | `fipsd_tun_set_host_drops()` | status plumbing |

MTU never comes from the device. The shim derives its MSS ceiling and IPv6 MTU from `payload_limit` and path-MTU
notices (`fipsd_ipv6_mesh_state`), and `fipsd_tun_write()` only enforces `n <= mtu` (1280 here). Everything else
(compression, ICMPv6 answers, fragmentation below 1280, MSS clamping both ways, key learning from LINK_UP/SESSION_UP,
`fipsd_ipv6_shim_learn()` for name resolution) is host-agnostic.

**Already possible today, without code changes:** `fipsd_tun_create(cfg, ops, platform)` takes an injected
`fipsd_tun_ops`/`fipsd_tun_platform` (the seam `FipsdIpv6TwoNodesTest` uses). A platform whose `open` returns one
end of an `AF_UNIX SOCK_DGRAM` socketpair gives the shim a "device" with no kernel interface and no privilege. The
prototype drives lwIP from the other end. A first-class packet-pipe interface (below) makes this explicit, removes
the socketpair syscalls and fixes a stop-ordering gap the spike found.

### 2. Which userspace TCP/IP stack?

| | lwIP 2.2.1 | picoTCP | smoltcp | gVisor netstack | system stack via fd pair |
|---|---|---|---|---|---|
| Licence vs nostrc (MIT) | BSD-3-Clause: compatible | GPLv2/GPLv3 (+ commercial CLA): would force GPL on metadesk; **no** | 0BSD: compatible | Apache-2.0: compatible | n/a |
| IPv6 | full: ND (unused), fragmentation/reassembly, ICMPv6; route hook | yes | yes (TCP over IPv6, hop-by-hop) | yes | yes |
| C embeddability | native C, NO_SYS raw API, no OS layer | C | Rust: no C API; we would write and maintain an FFI layer and add cargo to the build | Go runtime in-process next to libgo, cgo, no C API | needs a kernel interface to inject packets: TUN/utun (root/entitlement) or a Linux user+net namespace (sockets then live in the namespace, Linux only) |
| Fit with libgo fibers | one fiber owns the stack; wake on channel/timer; **proven here** | similar to lwIP | `poll()` + `poll_delay()` maps onto the same loop | own scheduler; conflicts | n/a |
| Maintenance | upstream releases 2.2.0 (2023), 2.2.1 (2025); widely deployed | upstream effectively dormant; forks only | active | active, large | n/a |
| Size | ~97 KB text (GCC -O2 arm64, IPv6+TCP only, `size -t` on the archive) | similar | several hundred KB + Rust std pieces | ~10+ MB | 0 |

**Recommendation: lwIP**, pinned and vendored, configured IPv6 + TCP only, raw API, `NO_SYS=1`, owned by one fiber.
smoltcp is the credible alternative if nostrc ever adopts Rust in its build. Nothing found here requires it.

Integration model that fits libgo, with no polling loop (all verified in the prototype):

- **Stack fiber**: the only code that touches lwIP. It `go_select`s on one event channel plus the stop channel,
  with lwIP's next timer deadline (`sys_timeouts_sleeptime()`) as the timeout. It wakes for a packet, an
  application request or a protocol timer. TCP's 250 ms timer runs only while PCBs exist; ND6 and reassembly tick
  at 1 Hz (removable with `LWIP_TIMERS_CUSTOM`).
- **Packet path**: a reader fiber per interface parks in `gof_read()` on the pipe (production: on a channel) and
  posts frames to the stack fiber. Output is a nonblocking write from the stack fiber; a full pipe drops the segment
  and TCP retransmits, as with a full TUN queue.
- **Application path**: each TCP connection is handed to the application as an ordinary `SOCK_STREAM` descriptor
  (one end of a socketpair). Two pump fibers per connection move bytes. Up: credit-bounded (8 × 16 KiB in flight).
  Down: `tcp_recved()` only after the bytes are written into the descriptor, so TCP flow control reaches the
  application. metadesk keeps `SSL_set_fd()` and its blocking/poll code unchanged; it needs no fibers and no lwIP
  knowledge.

### 3. What an embedded node needs from fipsd's main assembly (for n64iq)

`fipsd/src/main.c::run_daemon` assembles the node in a fixed order. The embedded node needs:

- **Keep, shared with fipsd**: config from memory (`fipsd_config_parse` exists) with `go_swap` snapshots; handlers
  create/install; `fipsd_node_create`; transport registration (`fipsd_{udp,ethernet,tcp,tor,nym,ble}_register_config`);
  the Nostr rendezvous runtime (`fipsd_nostr_runtime_create` + node driver); optional mDNS; `fipsd_runtime` with
  `handle_signals=false`; `fipsd_node_handlers_dial_configured()` after start; the drain hook; ordered destroy.
  This should become one `fipsd_assembly` unit that fipsd's main and the library both call, so they cannot drift.
- **Replace**: `fipsd_tun` + TUN service with a packet pipe + shim + userspace stack subsystem, registered after
  the node and before anything that reads host addresses.
- **Drop, or make host-supplied**: control socket (status comes from the in-process providers:
  `fipsd_node_handlers_provider`, `fipsd_node_status_slot`, shim counters); DNS responder (connect-by-npub uses
  `fips_peer_identity_from_npub` + `fipsd_ipv6_shim_learn`, the responder's own seam); privilege drop and umask; the
  service log file (use `fipsd_log_create(level, sink)` with a host sink); config file reload (SIGHUP).
- **Threading**: `fipsd_runtime_run()` blocks its caller, so the library runs it on a library-owned thread.
  The fiber scheduler is process-global: one runtime per process. A host that already runs libgo shares it (the
  runtime's effective worker count already reflects an earlier `gof_init`).
- **Events instead of polling**: the shim's passthrough notice channel (LINK_UP, SESSION_UP, FILTER_ACCEPTED,
  PATH_MTU, ...) is what the spike awaited for readiness. The library turns these into a host-visible event queue
  with a readable fd, which answers metadesk's "daemon ready / peer configured / route usable" without polling
  (md-yqcl.2).

## Prototype and evidence

All code is in `fipsd/spike/userspace_tcp/`, built only with `-DFIPSD_ENABLE_USERSPACE_TCP_SPIKE=ON`. The spike
originally fetched lwIP at commit 77dcd25 (STABLE-2_2_1_RELEASE); since nostrc-n64iq.2 it builds the vendored copy
(`third_party/lwip`) with fipsd's configuration (`fipsd/lwip/`) plus its route hook.

At the time of the spike the directory held `ustack.{h,c}` (lwIP on libgo fibers), `port/` (lwIP options and the
route-by-source hook) and `spike_two_nodes.c` (ctest `FipsdSpikeUserspaceTcpTest`), next to `spike_peer.c` and
`mixed_tun_interop.sh`. nostrc-n64iq.3 moved the first three into production and deleted them; the results below
were measured with them.

### Where the code is now

- `fipsd/src/ustack/`: the subsystem. `ustack.h` is its surface and documents the lifecycle, the stream semantics
  and the stop order; `stack.c` is the stack fiber (every lwIP call); `stream.c` is the application side (requests,
  stream pairs, pump fibers); `internal.h` is shared by the two.
- `fipsd/lwip/port/`: lwIP options (`fipsd_lwipopts.h`), the symbol prefix, and `fipsd_lwip_hooks.h`. The
  route-by-source hook stayed: one ustack serves up to `FIPSD_USTACK_MAX_PIPES` in-process nodes, one netif each.
- `fipsd/src/assembly.c`: `fipsd_assembly_options.userspace_stack` builds a node with a packet pipe and the ustack
  in place of the TUN (nostrc-n64iq.6).
- Tests: `FipsdUstackTest` (`fipsd/tests/test_ustack.c`) supersedes `spike_two_nodes.c`; `FipsdUstackStop*Test`
  (stop order and close races), `FipsdUstackAssemblyTest`, `FipsdUstackOrphanTest`; each also runs on the loopback
  TCP pairs (`*LoopbackTcpTest`). Loss and reordering: `FipsdUstackLossRecoveryTest`, `FipsdUstackReorderTest`,
  `FipsdUstackOrphanLossTest` (loss in the tail of a connection released at close).
- `fipsd/spike/userspace_tcp/spike_peer.c` (`fipsd_spike_userspace_peer`): one embedded node built by
  `fipsd_assembly_create_with` from a normal fipsd YAML file (identity, UDP, peers), using the `fipsd_ustack_*`
  stream calls; the peer is addressed by npub.
- `fipsd/spike/userspace_tcp/mixed_tun_interop.sh`: Linux; a TUN-mode fipsd (root) and `spike_peer` (invoking user)
  in a throwaway network namespace.

Results:

| Scenario | Platform | Result |
|---|---|---|
| In-process, A → [B]:7000, 4 MiB echoed + verified; B → [A]:7001 req/resp + FIN both ways; closed port → ECONNREFUSED | macOS arm64, ASan+UBSan, 2 workers | pass 12/12 runs; 63–102 Mbit/s each way; connect 1–3 ms; 0 drops |
| same | Linux arm64 VM, GCC Release -Werror | pass 3/3; 134–140 Mbit/s each way; connect ~1 ms |
| Two separate unprivileged processes over UDP 127.0.0.1, 4 MiB echo | macOS, ASan | pass 20/20 after the stop fixes below; 95–124 Mbit/s |
| **Mixed**: kernel TCP client → fips0 TUN → fipsd → mesh → embedded lwIP echo; embedded lwIP client → mesh → fipsd → fips0 → kernel echo server; 4 MiB each, verified | Linux VM, netns; fipsd as root, embedded as uid 1000 | pass 3/3; 11–106 Mbit/s (see risks) |

Root/TUN was not available on macOS (sudo needs a password), so the macOS evidence is TUN-less only. The VM's
passwordless sudo provided the mixed-mode run.

Findings the prototype surfaced (each was handled in the spike's `ustack.c` and is carried into `fipsd/src/ustack/`):

1. **Symbol clash**: lwIP exports ~236 unprefixed globals. `fipsd_lib` defines a global `tcp_bind`
   (`fipsd/src/transport/tcp/internal.h:63`), which collides at link time. The spike renames lwIP's with a
   define. Production should give fipsd's symbol internal linkage or a prefix, and build lwIP with a generated
   prefix header or hidden visibility.
2. **lwIP "refused data" strands bytes**: returning `ERR_MEM` from the recv callback makes lwIP hold the
   (already ACKed) segment and offer it again from `tcp_fasttmr`. A FIN arriving behind it moves the PCB to
   TIME_WAIT, which the fast timer no longer visits, so the data and EOF never arrive. Never refuse: queue in
   order on the stack side, bounded by TCP_WND because `tcp_recved()` follows consumption.
3. **Graceful stop needs TCP semantics**: a kernel stack outlives the process, an embedded stack dies with its
   node. Stopping right after `close()` aborted PCBs with queued data or an unacknowledged FIN, and the peer's
   application hung waiting for EOF. `ustack_quiesce()` waits, event-driven and bounded, until:
   - no PCB has unsent or unacked segments or a pending close (lwIP leaves a PCB in CLOSE_WAIT with
     `TF_CLOSEPEND` when `tcp_shutdown()` cannot queue the FIN behind a full send queue, so a state-based check
     is wrong);
   - no connection holds unread application bytes;
   - every TIME_WAIT is ≥ 1 s old, so the final ACK actually leaves through the shim and node.
4. **Address timing**: the node's identity, and so its fd00:: address, exists only after the node subsystem
   starts. The stack's interface address is resolved in its subsystem `start()`, as the shim does with
   `fipsd_tun_address()`.
5. **lwIP on 64-bit** needs `IPV6_FRAG_COPYHEADER=1`; otherwise reassembly asserts.

Unrelated observation: `fipsd` on macOS logs `started DEGRADED: udp` for a `127.0.0.1` UDP bind with
`public: false`. The stock daemon shows the same thing, and links still form.

## Performance measurements (nostrc-n64iq.12, 2026-12-12)

Tools: `fipsd_ustack_perf` (`fipsd/tests/perf_ustack.c`, built on demand; two in-process nodes over the loopback
transport, application bytes timed to the reader's end of stream) and `mixed_tun_interop.sh` (kernel TCP through a
TUN-mode fipsd and the embedded node in a netns; `DELAY_MS`/`LOSS_PCT` put netem on the mesh link only).
Retransmissions are counted by lwIP's own transmit path (`fipsd_ustack_counters.retransmits`, a
`LWIP_HOOK_TCP_OUT_ADD_TCPOPTS` hook that adds no option). All figures are medians; the VM
is noisy and shared with other lanes; single runs vary by several times, so only differences well outside that spread are claimed.

In-process, 32 MiB per run, 5 runs, Release, Mbit/s (retransmissions and shim `send_refused` per run for 16 streams;
1–2 streams had 1–2 retransmissions, no drops):

| lwIP options | one stream | both ways | 16 streams | 16-stream retransmits / refused |
|---|---|---|---|---|
| as shipped: TCP_WND = TCP_SND_BUF = 32 × MSS, scale 2, no SACK (macOS) | 591 | 709 | 53 | 285 / 210 |
| same (Linux VM, GCC) | 453 | 463 | 53 | 270 / 201 |
| `LWIP_TCP_SACK_OUT 1` (macOS) | 586 | 697 | 59 | 389 / 254 |
| 16 × MSS (macOS) | 570 | 632 | 53 | 150 / 99 |
| 64 × MSS (macOS) | 759 | 859 | 52 | 426 / 292 |
| `TCP_TMR_INTERVAL 100` (macOS) | 614 | 675 | 91 | 239 / 175 |

Mixed, Linux VM netns, both directions at once (each an echo), Mbit/s each way, 5 runs (3 with delay):

| lwIP options | kernel → embedded | embedded → kernel | RTT 50 ms: k → e / e → k | 1 % loss: k → e / e → k |
|---|---|---|---|---|
| as shipped | 38 | 161 | 3.9 / 3.9 | 4.8 / 3.6 |
| `LWIP_TCP_SACK_OUT 1` | 41 | 149 | 4.0 / 3.8 | 4.8 / 5.4 (1 of 5 runs stalled > 15 s) |
| 64 × MSS | 15 | 27 (1 of 5 runs stalled > 15 s) | 3.6 / 2.4 (`send_refused` 197–508 vs 0–88) | — |

Findings:

1. The drops are the shim's, not the stack's: `out_full` (the packet pipe) stayed 0 everywhere; every loss was a
   `send_refused` in `fipsd/src/ipv6/shim.c`, which drops a host packet when the node dispatcher's mailbox is full
   (upstream's reader blocks instead), nostrc-c65a5. Bursts from many streams, or from bigger windows, overflow it.
2. lwIP then recovers mostly by RTO: it leaves fast recovery on the first new ACK (Reno), its sender ignores SACK,
   and RTO runs on 500 ms ticks with backoff, so 16 streams spend most of their time waiting (a 100 ms timer
   interval gave +70 %), and 1 % random loss costs an order of magnitude with occasional stalls over 15 s
   (nostrc-o2xea; the Windows stall nostrc-r3nqp looks like the same chain).
3. Window size is not the limit while (1) stands: 64 × MSS gains 28 % in-process without loss but loses 2–6× in the
   mixed run. At 50 ms RTT a 32 × MSS window caps a stream near 6 Mbit/s (3.9 each way measured with both
   directions busy); the larger window is the right next step once the shim pushes back instead of dropping, and
   the ustack can then treat a full pipe as backpressure rather than loss (nostrc-rm89s).
4. `LWIP_TCP_SACK_OUT` (the receiver's SACK blocks, for a kernel sender) showed no difference outside the noise;
   it is left off. Window scaling (shift 2, windows up to 256 KiB) stays on for the larger window later.

Decision (superseded by 64 × MSS in wave 33, below): the options stay as shipped (TCP_MSS 1220, TCP_WND = TCP_SND_BUF = 32 × MSS, window scale 2, no SACK, 250 ms
timer). Memory per connection stays bounded: up to TCP_SND_BUF (39 KiB) in lwIP's send queue, up to TCP_WND (39 KiB)
queued toward the application, out-of-order segments within the window, and up to `USTACK_CREDITS × USTACK_CHUNK`
(128 KiB) of application bytes read ahead of lwIP; doubling the window would add about 78 KiB per connection.
A shorter timer interval was not taken: it raises the stack fiber's idle wakeups from 4/s to 10/s while any
connection is open, which an embedded (battery) host pays for.

## Back-pressure, loss recovery and held host datagrams (wave 32)

Beads nostrc-c65a5, nostrc-rm89s, nostrc-o2xea, nostrc-3231q. Parity reference: upstream `6e44e88b`.

**Where waiting is allowed.** The rule from the dispatcher beads (nostrc-gptnw, nostrc-qxcu9) holds throughout:
blocking is back-pressure toward the producer (the host, the TUN reader, the userspace stack), never a wait inside the
node dispatcher on something it must drain itself.

```
 lwIP --if_output--> packet pipe --reader--> shim --send_wait--> node mailbox --> dispatcher --> transports
      <- ERR_MEM /     (bounded,     parks      (parks on a full     (stops taking commands when a
         writable wake)  depth N)               mailbox; cancel:      transport is not send_ready
                                                stop, then runtime)   or the packet pool runs low)
```

1. **Shim → node (c65a5).** A full mailbox parks the shim's reader in `fipsd_node_handlers_send_wait`, as upstream's
   reader blocks on its channel, instead of dropping (`send_refused`). The wait is cancelled by the shim's stop; the
   stop's drain then waits again, bounded by the runtime's own cancellation, so a drain still carries the pipe into
   the node. Counted as `send_parked`; `send_refused` is now only shutdown or oversize. The dispatcher drains its
   mailbox without waiting on the shim (notices are try-send), so the park cannot close a cycle.
2. **Pipe → stack (rm89s).** The pipe is the burst buffer and the back-pressure point. `fipsd_ipv6_pipe_send`'s
   `EAGAIN` now means "not queued: hold it and send again on `fipsd_ipv6_pipe_writable()`" (a capacity-1 wake the
   shim's reader arms through `fipsd_ipv6_pipe_took()`; additive API). The stack's `if_output` returns `ERR_MEM`, so
   lwIP keeps the segment on its unsent queue, and the stack fiber waits on the writable wake and resumes every
   PCB's output from a rotating start. Two lwIP assumptions break once a segment can stay unsent, both about a
   retransmission that `tcp_rexmit` (fast retransmit, or a partial ACK) moved back to the unsent queue: `tcp_write`
   appends new bytes to the last unsent segment and `tcp_send_fin` puts the FIN on it, which is right only while it
   ends where the queued stream ends (`snd_lbb`); and the RTO appends unsent after unacked, assuming unsent follows.
   A write appended to such a segment takes its successors' sequence numbers while lwIP counts the bytes at the
   stream's end, leaving a hole the receiver waits on for ever (found as a 60 s stall in about 1 of 40
   `FipsdUstackLossRecoveryTest` runs; the dump showed a segment-sized hole at `lastack` with nothing queued for
   it). So the stack writes nothing and queues no FIN while the unsent tail ends before `snd_lbb`, and
   retransmissions are never refused by a full pipe: a refused one waits in a bounded per-pipe queue
   (`USTACK_REXMIT_HELD`, 64) and goes first on the wake.
3. **Loss recovery (o2xea).** lwIP 2.2.1 is Reno: it leaves fast recovery on the first new ACK, so every further
   loss in the window waited for the RTO. NewReno partial ACKs (RFC 6582) are added from outside lwIP's sources: an
   input hook notes the entry into recovery and `recover = snd_nxt`; the sent callback, on a partial ACK, retransmits
   the next hole and stays in recovery (`partial_acks`). The receiver acknowledges a segment that fills a gap at once
   (RFC 5681 4.2; lwIP delayed it unless an ACK was owed, so each partial step waited a 250 ms fast-timer tick, or
   past the RTO on a loaded host). The initial RTO is 1 s (RFC 6298; `LWIP_TCP_RTO_TIME`, was 3 s). The vendored
   lwIP is unmodified: hooks and `fipsd_lwipopts.h` only.

   The mixed run's stalls past the embedded peer's 15 s bound at 1% loss (about 1 run in 5, base included) came from
   three places where lwIP 2.2.1 differs from Linux against a Linux peer, found with captures on `fips0`:
   - *The RTO's queue order.* A retransmission `tcp_rexmit` moved back to the unsent queue that cannot go at once (the
     kernel, its reader behind, offered 512 bytes on the partial ACK; a segment is 1143) waits in front of segments in
     flight, and the RTO (`tcp_rexmit_rto_prepare`) puts the whole unacked queue in front of it. `tcp_output`
     measures the head from `lastack`, so it never fits; with nothing in flight persist starts, which only splits the
     head down to the window, and that never fits past the hole either: lwIP sends nothing again. The stack fiber puts
     such a queue back in sequence order after lwIP's timers (`restore_rto_order`, counted as `rto_reorders`); lwIP's
     RTO state stands.
   - *The send window.* lwIP takes the peer's window only from a segment newer than the one it last took it from
     (RFC 793's SND.WL1 rule). The kernel in its own loss recovery resends old data carrying fresh ACKs and a closing
     window; lwIP advanced `lastack` under the old window, its right edge slid past the kernel's, and it sent 11 KB
     beyond it. The input hook takes the window from any segment that acknowledges new data, as Linux's
     `tcp_may_update_window` does.
   - *Bare ACKs past the window.* lwIP puts `snd_nxt` on a bare ACK; once that is past the peer's window the kernel
     drops the segment, ACK and all (RFC 9293 3.10.7.4), and it also drops lwIP's 1-byte window probes while its
     receive queue holds data. The kernel never heard lwIP's ACKs, its sender stalled, its reader with it, and the
     window never opened. The output hook sends a bare ACK at the peer's right edge instead, as Linux's
     `tcp_acceptable_seq` does.

   `FipsdUstackLossRecoveryTest` covers the first two in process. The seam clamps the receiver's window to 64 bytes
   from the first retransmission to the second, so the partial ACK holds the second hole back (without the repair the
   transfer hangs every run); and it rewrites the receiver's ACKs to an old sequence number with a window that holds
   one edge, which the sender must not pass (without the window rule it does, 9 runs in 10). The third needs a peer
   that drops ACKs by sequence number, so the mixed run carries it: with all three, 30 of 30 runs at 1% loss passed
   (9 of 30 failed with the queue order alone).

4. **Held host datagrams (3231q).** A host datagram (port 256) for an established session goes only when routing has
   a next hop for it now (`fipsd_dp_route_probe`, the same pick as `fipsd_dp_route`); otherwise it is held in the
   destination's held queue behind a lookup, and every later one to that destination queues behind it. The queue
   goes again in order when the lookup resolves, when the peer sends, on a new datagram once the route is back, or on
   the tick; the first that still cannot go is held again at the front, the destination keeping its age. Held while a
   lookup is out or routing is converging (upstream's `RoutingHold`: no peers, or under `routing_hold_ms`, 30 s,
   since the first); otherwise refused at once. A datagram over the route's payload limit (the next hop's link MTU
   under the learned path MTUs) is refused Too Big, also at release; one that cannot be held or ages out is refused
   No Route. Each refusal is a `FIPSD_NOTICE_HOST_REFUSED` carrying the datagram, and the shim answers it with
   ICMPv6 through `fipsd_ipv6_answer` (rate-limited by the mesh receiver's own limiters). Native datagrams are
   unchanged.

   **Wave 33:** the dispatcher retains the original FIFO head through the session seal, routing, and the link
   seal/send result (`nostrc-fdv9b`). The attempt ID moves with the local job, not the wire packet. Only successful
   local transport acceptance advances the FIFO; this is not remote delivery acknowledgement. On failure the head
   stays in place, with its original ICMP quote. Full active FIFOs back-pressure the command mailbox; once
   blocked on routing rather than a completion, overflow refuses newcomers instead of evicting the head.

   **Release-time MTU qualification (`nostrc-rqzo4`):** C deliberately reports Packet Too Big when a retained
   datagram no longer fits the selected route, even if it could be split. Rust's `ipv6tun::outbound::split` can
   instead rebuild the original packet, fragment it and compress the fragments separately. C leaves the original
   intact at this late boundary: sending some fragments before a later seal/send failure would require tracking
   the whole fragment train and the original quotation rather than treating a partial train as a completed FIFO
   head. Packet Too Big feeds source PMTU discovery and quotes the original datagram; it does not silently lose
   the packet or change the shim's earlier fragmentation path. The tradeoff is that the host must react to ICMP
   rather than having its first held datagram delivered by release-time fragmentation. `FipsdIpv6HeldOrderTest`
   exercises that policy with a fragmentable datagram and verifies the quote, MTU, and surrounding FIFO order.

**Numbers.** `fipsd_ustack_perf`, 32 MiB, median of 5, base `2e9de04f1` against this work (macOS M-series,
Release; Linux arm64 VM, GCC Release):

| mode | macOS base | macOS now | Linux base | Linux now |
|---|---|---|---|---|
| streams (many flows through one shim) | 57.7 Mbit/s, 267 rexmits, 198 refused | 790.0, 16 rexmits, 0 refused | 52.0, 294 rexmits, 228 refused | 390.4, 16 rexmits, 0 refused |
| oneway | 531.2 | 524.2 | 440.3 | 441.2 |
| both | 671-705 (3 interleaved) | 655-701 | 445.9 | 452.4 |

The many-stream collapse was the shim's drops (`send_refused`) turning into lwIP retransmissions; the shim now parks
instead (`send_parked` about 1,900 per run on macOS, 1,600 on Linux) and the single-flow modes are unchanged.
`FipsdUstackLossRecoveryTest` (Release, macOS, 50 runs, 0 failures): three losses in one window recover in 0.046 s
median (0.050 max) by NewReno, no RTO; the clamped partial ACK in 2.29 s (one RTO and its backoff, by
construction); the held edge in 0.033 s with nothing sent past it. Mixed TUN/embedded run on Linux at 1% mesh loss,
4 MiB each way: base 1 of 5 rounds aborted and kernel-to-embedded took 5-10 s; now 30 of 30 pass, kernel-to-embedded
median 1.1 s (0.2-5.0 s).

Tests: `FipsdIpv6ShimBackpressureTest` (a burst into a two-slot mailbox parks the reader; every datagram arrives
once, none refused) and `...SaturateTest` (one-slot mailboxes, four-slot pipes, both hosts sending at once: no loss
and no stalled direction, so no dispatcher waits on what it drains); `FipsdUstackBackpressureTest` (streams both ways
through full pipes and mailboxes: every byte in order, nothing refused, a few retransmissions per stream, graceful
drain); `FipsdUstackLossRecoveryTest` (above); `FipsdIpv6HeldOrderTest` (six datagrams held behind a lost route
arrive in order; three aged out answered No Route in order, each quoting its packet; small/large/small across a
smaller link answered Packet Too Big for the large one at the new limit, the small ones in order).

## Window, initial sequence numbers and retransmission accounting (wave 33)

**Window (nostrc-ncqu2): 64 × MSS.** Re-measured now that a full pipe is back-pressure (c65a5, rm89s), with
TCP_SND_QUEUELEN (4 × TCP_SND_BUF / MSS), MEMP_NUM_TCP_SEG and PBUF_POOL_SIZE scaled with the window. Linux arm64
VM, GCC Release, the two configurations built side by side and interleaved run by run (the VM is shared and noisy:
only medians are compared). `fipsd_ustack_perf` (after s1dy6, below), 32 MiB, three rounds of 5-run medians, Mbit/s:

| mode | 32 × MSS (rounds) | 64 × MSS (rounds) | median of the rounds |
|---|---|---|---|
| oneway | 264 / 328 / 284 | 339 / 381 / 372 | 284 → 372 (+31 %) |
| both | 310 / 347 / 293 | 393 / 434 / 419 | 310 → 419 (+35 %) |
| streams (16) | 349 / 315 / 334 | 360 / 346 / 339 | 334 → 346 (noise) |

Every run: 0 retransmissions, 0 pipe-full holds, 0 lost between the shims, all 16 streams done within 0.04 s of
each other. `mixed_tun_interop.sh` (4 MiB each way at once, both echoes verified), medians, Mbit/s; kernel → embedded
is 4 MiB over the kernel client's time:

| mesh link | runs per config | embedded → kernel, 32 / 64 | kernel → embedded, 32 / 64 |
|---|---|---|---|
| no netem | 5 | 77 / 66 (34–78 / 54–100) | 82 / 82 |
| 50 ms RTT (`DELAY_MS=25`) | 5 | 4.1 / 5.9 (+44 %, every run) | 4.7 / 8.8 (+86 %) |
| 1 % loss (`LOSS_PCT=1`) | 12 | 23.5 / 27.7 | 66 / 76 (0.51 / 0.44 s) |

All 44 mixed runs passed, none stalled (wave 31's 64 × MSS run stalled and lost 2–6× to the shim's drops). At 1 %
loss, kernel → embedded has a slightly longer tail at 64 × MSS (5 of 12 runs over 1.7 s; at 32, 3 of 12 over
1.4 s): a larger receive window lets the kernel put more in flight, and lwIP offers it no SACK. Turning
`LWIP_TCP_SACK_OUT` on did not help that; it made it several times slower (7 runs: median 3.57 s, embedded → kernel
15 Mbit/s), so it stayed off (wave 36 found why, in lwIP's sender, and turned it on: "Reordering, SACK and D-SACK"). Memory per connection: up to 76 KiB in lwIP's send queue, up to 76 KiB toward the
application (`tcp_recved` follows consumption), out-of-order segments within the window, and the pumps' 128 KiB
read-ahead, about 280 KiB in all (+76 KiB).

**Initial sequence numbers (nostrc-nkmdx).** lwIP's own `tcp_next_iss()` is a process-wide counter (6510 plus
its timer ticks). `LWIP_HOOK_TCP_ISN` now gives RFC 6528's M + F(local, local port, remote, remote port, key):
SipHash-2-4 (libsodium `crypto_shorthash`) under a 128-bit key drawn from the CSPRNG for each stack
(`fipsd_ustack_create`), plus a 4 µs monotonic clock. `FipsdUstackIsnTest` checks that one tuple's ISN advances
with the clock, that 64 neighbouring tuples (and the same 64 after a new stack) land nowhere near each other, and
that every SYN and SYN-ACK on the wire carries the hook's value.

**Retransmission accounting (nostrc-sluuo).** The repeated closing FINs were real: a connection entering
TIME_WAIT owes the ACK of the peer's FIN, and when a full pipe refused it nothing sent it again (the pipe's wake
resumed only `tcp_active_pcbs`; lwIP's timers skip TIME_WAIT), so the peer waited out its RTO. The wake now also
sends TIME_WAIT PCBs' owed ACKs. The count also took every active open's SYN for a retransmission (lwIP numbers it
ISN − 1 with `snd_nxt` at the ISN); in SYN_SENT only an RTO's resend counts now. The back-pressure test now sees 0
retransmissions (it allowed 32, and saw 2–5 FINs plus 9 SYNs per run).

**Perf tool (nostrc-s1dy6).** Each flow now has its own listener and pattern, which the reader verifies, so a reader
cannot take another flow's connection; one unmeasured stream each way brings the sessions up first (16 SYNs into a
cold session overflowed the node's pending queue and cost a 1 s SYN RTO); counters are read after
`fipsd_ustack_quiesce`, so closing segments still crossing no longer show as losses.

**nostrc-0fqh4** (spurious fast retransmits with no loss, open at the end of wave 33): fixed in wave 34, below.

## Spurious fast retransmits without loss (wave 34, nostrc-0fqh4)

**Mechanism, measured.** A temporary classifier on every bare ACK in `FipsdUstackTest` (macOS, Release) found
700–1,400 per run arriving 1–3 bytes below the receiver's RCV.NXT, and none at the right edge or at a zero window.
They came from o2xea's bare-ACK numbering: once `snd_nxt` is past the peer's right edge it puts the ACK on the edge,
but the edge lwIP sees comes in units of 1 << `snd_scale` (4 bytes at `TCP_RCV_SCALE` 2), rounded down, so a sender
that had filled the window to the byte saw `snd_nxt` 1–3 bytes past it and numbered the ACK below data the receiver
already held. lwIP read the ACK field of each (a duplicate ACK when it carried nothing new) and answered each:
`tcp_receive` ACKs every zero-length segment outside RCV.NXT … RCV.NXT + RCV.WND − 1, after processing its ACK
field. The answer, acceptable at the other end, was another duplicate ACK there (50–300 per run). Three made a fast
retransmit of a segment the receiver held; with no hole, every cumulative ACK after it was a NewReno partial ACK and
resent the next segment (691 of base's 761 retransmissions in ten macOS runs were partial-ACK resends). Linux drops
an unacceptable segment before its ACK field and rate-limits its answer (`tcp_invalid_ratelimit`).

**Fix, three parts.**
1. *Sender* (output hook): Linux's `tcp_acceptable_seq` slop. Past the edge it sees by less than one window-scale
   unit, `snd_nxt` stands. This alone takes the in-process runs to 0.
2. *Receiver* (input hook): RFC 9293 3.10.7.4 for a bare ACK (no data, SYN, FIN or RST) in a synchronized state:
   acceptable when RCV.NXT ≤ SEG.SEQ ≤ RCV.NXT + RCV.WND. The edge is included, as BSD and Linux accept a
   zero-length segment there and Linux numbers its bare ACKs there once its data runs past the window; at a zero
   window this is RFC 9293's SEG.SEQ = RCV.NXT. An unacceptable one is dropped before lwIP reads its ACK field
   (`oow_acks`) and answered at most every 500 ms per connection, as Linux does; the time of the last answer lives
   in the PCB's one lwIP ext arg (`LWIP_TCP_PCB_NUM_EXT_ARGS 1`).
3. *lwIP, the one source change:* `tcp_receive`'s own test for answering a zero-length segment takes the same
   window, edge included (`rcv_wnd - 1` → `rcv_wnd`). It cannot be done from outside: lwIP processes the ACK field
   first and only then decides to answer, with no hook in between. The input hook can only drop the segment, which
   loses an acceptable ACK (perhaps a real duplicate ACK of loss recovery), or let it through and get the answer.
   Upstream answered every bare ACK at the right edge or at a zero window, so two lwIP ends with full windows
   answered each other, and a Linux peer's edge ACKs each drew one. Marked `fipsd (nostrc-0fqh4)` in
   `third_party/lwip/src/core/tcp_in.c`; `fipsd/lwip/FipsdLwip.cmake` says to carry it over on an lwIP update.

**The amplifier: evaluated, nothing added.** With the trigger gone, no in-process run without loss has had a
partial ACK (or any retransmission) on any platform, so NewReno has no spurious recovery to amplify; three forged
duplicate ACKs, when the drop is switched off, still make about 60 resends (the loss test's fourth phase). The
candidates measured against that:
- RFC 6582's careful variant (no fast retransmit on duplicate ACKs at or below `recover`) guards only after an RTO
  or a recovery. At 1 % loss the embedded side retransmits a median 85 segments per run with fix and base alike,
  and nothing in the counters points at spurious recoveries to take away.
- Timestamps with Eifel or F-RTO undo: lwIP's TSval is `sys_now()` in ms. In process, and on a LAN, the round trip
  is far below 1 ms, so the echo cannot tell an original from its retransmission, and RFC 7323 asks for a clock of
  1 ms to 1 s per tick.
- SACK was several times slower at 1 % loss in wave 33 (until wave 36, below).

**Numbers.** Base `1b6bd8b4d` against the fix, interleaved run by run; Linux arm64 VM (GCC Release) and macOS
M-series. The VM was shared with two other lanes and ran well below wave 33's figures throughout, so only the
interleaved pairs compare. `FipsdUstackTest` scenario 1 (4 MiB echoed both ways at once), retransmissions per run,
median (range):

| build, runs | scenario 1, base → fix | whole test, base → fix | scenario 1 Mbit/s each way, base → fix |
|---|---|---|---|
| macOS Release, 10 | 19.5 (0–288) → 0 (all) | 39 (5–307) → 0 | 138 → 138 |
| macOS ASan, 5 | 0 (0–141) → 0 | 15 (2–142) → 0 | 63 → 61 |
| Linux GCC Release, 10 | 0 (0–93) → 0 | 2 (0–133) → 0 | 59.5 → 64.5 |
| Linux, three copies at once, 15 | 0 → 0 | 0 (0–88) → 0 | 17 → 18 |

Base's retransmissions come in bursts: a handful in most runs, 40–300 once a cascade starts. Neither machine
reproduced wave 33's 1,080 in one run. The fix retransmitted nothing in any run above, nor in the gate repeats
(macOS ASan and TSan, Windows).

`FipsdUstackLossRecoveryTest` (Linux, 10 each, median s): three losses in one window 0.162 → 0.163, clamped
partial ACK 2.240 → 2.244, held edge 0.153 → 0.159. `fipsd_ustack_perf` (Linux, 32 MiB, three rounds of 5-run
medians, Mbit/s; 0 retransmissions in every run): oneway 79.3 → 107.2, both 144.7 → 146.6, streams 106.6 → 103.6
(single rounds swing 70–158, noise). `mixed_tun_interop.sh` (Linux, 4 MiB each way at once, all runs passed),
medians:

| mesh link | runs each | embedded → kernel Mbit/s | kernel → embedded s | embedded retransmissions |
|---|---|---|---|---|
| no netem | 5 | 12.8 → 12.3 | 2.26 → 2.28 | 1 → 1 |
| 1 % loss | 12 | 11.2 → 12.2 | 2.30 → 2.27 | 85.5 → 85 |
| 50 ms RTT, pooled | 59 | 5.3 → 4.8 | 4.16 → 5.37 | 75 → 131 |

At 50 ms RTT both builds lose segments inside fipsd: netem, the UDP sockets and `fips0` drop nothing, yet the
kernel's fast retransmits and the embedded side's partial ACKs show several holes per window (nostrc-9q3af). Runs
are bimodal (3.1–3.3 s clean, up to 11 s otherwise; 34 and 40 slow of 59), and the share of slow runs swung by round
from 2 in 8 to 11 in 12 for base alone. A build of the fix with all three parts switched off at run time tracked the
fix, not base, in the rounds that carried it (13, 14 and 13 slow runs of 20 for base, switched off and fix), as did
each part switched off alone. Base plus only the ext arg also matched. So no part of the change accounts for the
pooled difference.

Tests: `FipsdUstackTest` now asserts at most 8 retransmissions in scenario 1, counted after a quiesce, and prints
the scenario's rate. `FipsdUstackLossRecoveryTest` gains two phases:
- Three bare ACKs forged into duplicates one below the sender's RCV.NXT: dropped, answered once, no retransmission
  (with the drop off: about 60 retransmissions).
- Every bare ACK numbered at the sender's right edge: never answered (upstream lwIP answered some).

Its third phase now numbers the held ACKs inside the sender's window: first ahead, then at their own sequence
number, older than the one the window came from. Below RCV.NXT, as before, they would now be dropped unread and
the window rule untested; without the rule the phase fails 5 runs in 5.

## Reordering, SACK and D-SACK (wave 36, nostrc-ywdqs)

**Problem.** Kernel TCP and the embedded lwIP talked Reno to each other. lwIP offered no SACK (`LWIP_TCP_SACK_OUT`
0), so the kernel could use neither RACK nor its reordering detection, and lwIP's own sender had a
fixed threshold of three duplicate ACKs. On a path that reorders by three segments or more, each end paid for every
reorder with a spurious fast retransmit and a halved cwnd. Such paths include per-CPU loopback delivery under netem
(nostrc-9q3af) and several transports striping one session. NewReno then resent on every partial ACK of the
needless recovery.

**Why SACK was slower at 1 % loss (wave 33).** lwIP's SACK blocks were correct in every capture. The problem was
lwIP's sender. Once SACK is negotiated, a Linux receiver sends three duplicate ACKs for a hole at once and then
compresses the rest (`TCPAckCompressed`, 581 in one run), or carries them, SACK blocks and all, on its own data
(here the kernel's echo). Its advertised window also moves between them as its reader drains. lwIP counts a
duplicate ACK only when it is a pure ACK with an unchanged window (`tcp_receive`), so it seldom reached three, and
every loss waited for the RTO. Captures of a build with only `LWIP_TCP_SACK_OUT` on showed a 1 s pause before each
retransmission, after ACKs at the hole that carried data and SACK blocks. Against base in the same rounds,
kernel → embedded went from 3.4 to 28.0 s and embedded → kernel from 11.1 to 2.5 Mbit/s (medians).

**Change.** Hooks and `fipsd_lwipopts.h` only; the vendored lwIP is unchanged beyond wave 34's one line.
1. `LWIP_TCP_SACK_OUT 1`: lwIP offers SACK and sends SACK blocks. The kernel's SACK, RACK and reordering detection
   now work against it, and its ACKs to lwIP carry SACK blocks.
2. D-SACK (RFC 2883), added by the input hook. lwIP has no D-SACK, and without it a sender cannot tell a needless
   retransmission from a repair. Linux undoes a recovery, and widens RACK's reordering window, only on a D-SACK.
   When a data segment lies wholly below RCV.NXT, the hook puts its range first among lwIP's SACK blocks
   (`rcv_sacks`). The duplicate ACK lwIP sends for it at once then carries the D-SACK, and the transmit hook puts
   the blocks back as that ACK leaves (`dsacks`).
3. Loss recovery against a SACK peer moves from lwIP into the stack (`stack.c`, Reordering). It works from what the
   hooks read of each segment: its SACK and D-SACK blocks, and whether `tcp_receive` would count it as a duplicate.
   - Duplicate ACKs as RFC 6675 counts them. An ACK that SACKs new data counts even when it carries data or moves
     the window. A hole is lost once the connection's threshold of duplicate ACKs, or of segments SACKed above it,
     has come. The stack calls lwIP's `tcp_rexmit_fast` itself and keeps lwIP's own count (`pcb->dupacks`) from
     starting a recovery. During recovery it inflates cwnd by what the peer SACKs, which has left the network.
   - Undo (RFC 3708, as Linux's `tcp_try_undo_dsack`). A fast recovery whose every retransmission came back as a
     D-SACK was needless, so cwnd and ssthresh go back to their earlier values. The connection's threshold rises
     past how far the segment was overtaken (the duplicate ACKs, or segments SACKed above it, before it arrived),
     up to 32 (half the window). An RTO after three or more duplicate ACKs outside recovery resets it to 3, as
     Linux's `tcp_enter_loss` does.
   - Extended limited transmit (RFC 4653's TCP-NCR, after RFC 3042). Below the threshold, each byte the peer SACKs
     lets as much new data go. The ACK clock keeps running, and a real loss still brings the threshold's SACKs. The
     loan is repaid when the cumulative ACK moves or recovery starts. If nothing more can be sent (nothing queued,
     or the peer's window full) and the flight is too small to reach the threshold, the hole is lost once the rest
     of the flight is SACKed (never fewer than three segments).
   - NewReno's partial ACK resends the next segment only when the peer SACKs data above it (`partial_held` counts
     the others). On a path that delivers in order, everything sent before a retransmission reaches the peer before
     the ACK it causes. A partial ACK with nothing SACKed above it therefore came from an overtaken original, and
     the segments after it are still on their way. Such a hole is resent if the threshold comes after all, or by
     the RTO.

   A peer that doesn't offer SACK keeps lwIP's Reno and NewReno as before. Connections released to lwIP at close
   kept lwIP's Reno against any peer until wave 37 ("Loss recovery after the close").

The other candidates:
- Timestamps (`LWIP_TCP_TIMESTAMPS 1`), measured as separate builds over the same two rounds:
  - Alone, at 50 ms RTT with reordering, the kernel's Eifel undo cut its retransmissions from 130 to 6.5, and
    kernel → embedded went from 6.0 to 4.3 s (SACK alone: 3.9 s). But lwIP's retransmissions rose from 114 to 347.
  - Added to SACK they made no consistent difference (kernel 3 → 2, lwIP 50 → 44, 3.9 → 4.4 s) and cost 12 bytes
    a segment.
  - lwIP's TSval is `sys_now()` in ms, which is too coarse for Eifel at sub-ms round trips (wave 34).

  Not taken.
- Keeping a session's frames on one path is a property of the mesh's multipath, outside the userspace stack. With
  this change, TCP no longer needs it to perform.

**Test.** `FipsdUstackReorderTest` uses a new seam (`ustack_test_hold_out`) to make a path that reorders
deterministically: it holds back a packet that lwIP hands a pipe until n later packets have gone in.
- One 4 MiB stream with 60 data segments overtaken by 6 each, every 24th segment from the 100th.
- With SACK off (lwIP's Reno and NewReno, as before): 110 retransmissions, at least one per reorder. An
  observation build of base made 168–199 for 149 reorders.
- With this change: 5 retransmissions, every one reported back as a D-SACK. One recovery was undone, and none came
  after the 10th reorder.
- Later in the same stream one segment is lost. It is resent once, by fast retransmit, 2–12 ms after the loss across
  the three platforms (the RTO is at least 1 s).
- The seam counts the spurious retransmission as one of the six later packets, so the first overtaken segment
  arrives behind five. The learnt threshold is 6, and one more undo takes it to 7, as on a real path.

The test fails with SACK off (110 > 8). It passed every repeat on macOS (Release, ASan+UBSan and TSan, 10 each), Linux
(10) and Windows (6).

**Numbers.** Linux arm64 VM, GCC Release, base `c3900e724` against the change, interleaved run by run, 4 MiB each
way at once, all runs passed. The table gives medians (worst in brackets) over 10 runs each. Retransmissions are
the namespace's `TcpRetransSegs` and lwIP's count (1 is the SYN):

| mesh link | kernel → embedded, s | embedded → kernel, Mbit/s | kernel retransmissions | lwIP retransmissions |
|---|---|---|---|---|
| no netem | 4.14 → 3.30 | 7.1 → 8.9 | 1 → 1 | 1 → 1 |
| 50 ms RTT, steered | 3.84 → 3.77 | 6.05 → 6.2 | 1 → 1 | 1 → 1 |
| 50 ms RTT, `REORDER=1` | 7.45 (19.2) → 3.74 (8.52) | 4.8 → 5.9 | 121 → 2 | 205 → 14 |
| 1 % loss, steered | 4.57 (10.6) → 4.49 (5.68) | 7.95 → 7.15 | 74 → 80 | 74 → 78.5 |
| 1 % loss, `REORDER=1` | 4.66 → 4.66 | 7.6 → 7.0 | 73.5 → 76 | 78 → 74 |
| 1 % loss, `REORDER=1`, 12 more | 2.36 → 2.47 | 9.5 → 15.5 | 74 → 80.5 | 76.5 → 85 |

With reordering, both builds saw about 130 reordered mesh frames per run:
- The kernel's Reno recoveries fell from 5.5 per run to 0. Its SACK reordering detection fired 38.5 times per run
  and widened RACK's window.
- lwIP's partial-ACK resends fell from 186 to 9, with 81 partial ACKs that resent nothing.
- 4 of lwIP's recoveries per run were undone.

At 1 % loss both ends now recover from SACK, and the kernel's RTOs fell from 3.5 per run to 0 (6 → 0 with
reordering). Embedded → kernel steered was lower in 7 of 10 pairs, by less than the spread between runs (base
2.6–13.9, now 5.4–10.6 Mbit/s). It was higher in the second, 12-round reordering set (9.4–44.9 against
5.3–12.9 Mbit/s). One run of 10 in the first reordering set took 24.7 s kernel → embedded with no kernel RTO (lwIP
retransmitted 73, its usual count). It did not recur in 10 captured runs or the 12 above.

In process (Linux, base against the change, interleaved), nothing changed beyond noise, and no run without loss
retransmitted anything:
- `FipsdUstackLossRecoveryTest`, 10 runs each, median s: three losses in one window 0.156 → 0.150, clamped
  partial ACK 2.263 → 2.278, held edge 0.142 → 0.123.
- `FipsdUstackTest` scenario 1: 0 retransmissions in every run; 63 → 68 Mbit/s each way.
- `fipsd_ustack_perf`, 32 MiB, three rounds of 5-run medians, Mbit/s: oneway 106.5 → 126.7, both 160.1 → 152.8,
  streams 100.1 → 104.7. Single rounds swung from 56 to 162 on the shared VM.

## Loss recovery after the close (wave 37, nostrc-gvvki)

**Problem.** The stack releases a connection's PCB to lwIP at close while data is still queued (`maybe_release`), in
two ways:
- An orphan. The application closed its descriptor while the peer's side stays open (nostrc-n64iq.14). The PCB's
  callback arg is the stack.
- Detached after the peer's FIN. The peer finished first and the application then shut down, so the PCB is in
  LAST_ACK with up to `TCP_SND_BUF` (76 KiB) queued. Its callback arg is NULL. Any echo or request/response server
  whose client half-closes ends this way, including the spike's echo in `mixed_tun_interop.sh`.

Wave 36's recovery state lived on `ustack_conn`, and its hooks found it from the PCB's callback arg (`conn_of`), so a
released PCB had none. It fell back to lwIP's Reno, which against a Linux peer that negotiates SACK seldom counts
three duplicate ACKs: the window moves, or the SACK rides on data ("Reordering, SACK and D-SACK"). It also lost
NewReno's partial ACKs (no sent callback). A loss in the tail therefore waited for the RTO.

**Change.** The state moved off the connection into a `ustack_rec` per PCB. It is attached as an lwIP ext arg when
the connection is made (`LWIP_TCP_PCB_NUM_EXT_ARGS` 1 → 2) and freed by the slot's `destroy` callback. lwIP calls that
from `tcp_free`, which every end of a PCB passes through: close, RST, abort, the FIN_WAIT_2 timeout, the end of
TIME_WAIT, the stack's teardown. So the state lives exactly as long as the PCB, and a hook that reaches it from a
live PCB cannot see freed memory. lwIP also calls no sent callback on the ACK that frees a PCB in LAST_ACK. Keeping
the whole `ustack_conn` alive in a draining state until the PCB is freed was the alternative, but it would mean
holding the pair, channels and pumps open for a PCB that no longer needs them, and teaching every path that frees a
connection about it. The hooks now look up `rec_of(pcb)`. A released PCB keeps a sent callback (`on_released_sent`)
for NewReno, its error callback and arg unchanged. Vendored lwIP unchanged.

A new counter, `rtos`, counts lwIP's retransmission timeouts: a retransmission from the first unacknowledged byte,
with `TF_RTO`, sent while lwIP's timers run. Fast retransmits and partial ACKs go from input processing.

**Test.** `FipsdUstackOrphanLossTest` (two in-process nodes) covers both kinds of release. B's window edge is held
32 KiB into the stream, through the drop seam rewriting B's ACKs, until A's connection is freed. So 56 KiB is still
queued in lwIP when the release happens. The seam then loses the 8th and 12th segments of that tail and makes B's
window move as a Linux receiver's does: each pure ACK offers one unit (4 bytes) more than the last. Results:
- Before (released PCBs without the stack's recovery, the same build otherwise): both holes resent only after the
  RTO, 0.75–0.76 s after the loss, with one more go-back-N resend. The test fails on `rtos`, on macOS and Linux.
- Now: hole 1 by fast retransmit from SACK, hole 2 by a NewReno partial ACK, each 1–3 ms after its loss, once each,
  with no RTO.

Where the pair cannot show the application's close (Windows) the orphan case is skipped. The detached case runs
everywhere.

**Gates.**
- macOS Release (clang): the 26 tests labelled `ustack` pass.
- macOS ASan+UBSan and TSan, Debug: the 18 `FipsdUstack*` tests, 10 rounds each, with no failures and no sanitizer
  reports.
- Linux arm64, GCC 13.3 Release `-Werror`: 0 warnings, and the 18 tests pass 10 rounds.
- Windows ARM64 (CLANGARM64 Debug): builds with 0 warnings. The 18 tests passed in 8 rounds except one
  `FipsdUstackBackpressureTest` run, which retransmitted once. Across all Windows runs that was 1 of 78 with the change
  and 0 of 70 without it in an interleaved A/B. The difference is not attributable; it is filed as nostrc-xxptg.

**Numbers.** Linux arm64 VM, GCC Release, 4 MiB each way at once, 1 % loss on the mesh link. "Before" is the same
build with released PCBs denied the stack's recovery. The close tail runs from the embedded echo reading the kernel
client's end of stream to the kernel client reading the echo's end; `mixed_tun_interop.sh` now prints it. Runs were
interleaved. In the attributed runs, a diagnostic build logged each lwIP RTO's PCB, and the spike's counters are read
after the quiesce, so the released PCBs' RTOs are counted too.

| mesh link | runs | kernel → embedded, median s | close tail, median (worst) s | tails over 0.5 s | lwIP RTOs on released PCBs (attributed runs) | on live PCBs |
|---|---|---|---|---|---|---|
| steered | 27 → 27 | 2.34 → 2.27 | 0.004 (1.44) → 0.006 (1.46) | 6 → 3 | 2 → 2 (17 runs each) | 19 → 12 |
| `REORDER=1` | 21 → 32 | 2.15 → 2.17 | 0.005 (2.60) → 0.001 (1.42) | 4 → 1 | 6 → 1 (11 → 23 runs) | 7 → 18 |

What the RTOs on released PCBs show:
- **Before:** all 8 were detached PCBs in LAST_ACK that never started a recovery, with 2–15 KiB in flight behind the
  hole. Each was a loss that SACK could have repaired, and each cost a 1.2–2.6 s close tail.
- **Now:** 3 remain, none of that kind. Two lost the stream's last one or two segments (327 and 2314 bytes in
  flight), which leaves nothing behind the hole to SACK. One lost its own fast retransmit.

Both remaining kinds need loss detection that lwIP does not have: a tail loss probe, or lost-retransmit detection
(RACK-TLP, nostrc-w4ktp). The same lost retransmissions cause most of the RTOs on live PCBs, in both builds, during
recovery with a full window. Throughput and the kernel's counts did not move beyond the spread between runs.

One `REORDER=1` run with the change failed before any data moved. The embedded node aborted on a check before its
connect returned, and the script deleted the logs. It did not recur in 12 more runs. It is filed as nostrc-zfm86, and
the script now prints both nodes' logs on any failed exit.

## A pending FIN behind a waiting retransmission (wave 38, nostrc-46i2p)

**The lwIP behaviour, from its source.** `tcp_send_fin` (`tcp_out.c`) sets FIN on the last segment of `unsent`
whatever its sequence number, and only allocates a segment of its own when `unsent` is empty. If that allocation
fails, `tcp_close_shutdown_fin` marks the FIN pending (`TF_CLOSEPEND`), and `tcp_fasttmr` (and `tcp_alloc`'s
`tcp_handle_closepend`) tries again later on whatever `unsent` holds then. `tcp_enqueue_flags` does not check
`snd_queuelen` for a FIN, so in fipsd (`MEM_LIBC_MALLOC`, `MEMP_MEM_MALLOC`) the FIN goes pending only when
`malloc` fails. The comments in `stack.c` that blamed a full send queue were wrong. `tcp_rexmit` (fast retransmit, a
NewReno partial ACK, the stack's SACK recovery) moves the first unacknowledged segment back into `unsent` in
sequence order. When `unsent` was otherwise empty and that retransmission cannot go at once (the peer's window is
smaller than it), the retry puts the FIN on it. The FIN then sits below data already sent:
- A receiver that holds the data above it takes the stream as ended there. lwIP bins its out-of-order queue on an
  in-order FIN, and Linux's `tcp_fin` purges it. The application reads a truncated stream with a clean end.
- A receiver that already had that segment ignores the FIN as old. lwIP never sends another, and takes the FIN as
  acknowledged once the rest of the data is, so the peer never sees the end of the stream.

**Fix (stack only; lwIP unchanged).** The stack now ends a stream through `shutdown_tx`. When lwIP leaves the FIN
pending, the stack clears `TF_CLOSEPEND` and holds the FIN itself (`fin_held` in the PCB's `ustack_rec`), so lwIP's
timers never see it. After lwIP's timers on every turn, `send_held_fins` asks lwIP again for each PCB whose `unsent`
tail is the stream's end. That is the same guard `flush` already applied before its own shutdown
(`unsent_tail_behind`). Released PCBs are included. The quiesce counts a held FIN as unfinished, and a new counter
`fins_held` counts them. A hook could do it because the only way in is the stack's own `tcp_shutdown`.

**Test.** `FipsdUstackPendingFinTest` (two in-process nodes) uses a new seam, `ustack_test_fail_fins`, which makes
the FINs the stack asks for stay pending, as lwIP's own allocation failure does:
1. A sends 256 KiB, which B reads, then 12 full segments (the mesh clamps the MSS to 1143), and shuts down.
2. The drop seam loses the sixth. B's ACKs at the hole offer 512 bytes, so the fast retransmission the later
   segments' duplicate ACKs bring cannot go.
3. After 300 ms (one of lwIP's fast timer periods) the FIN may be queued, and B writes a byte whose window lets the
   retransmission go.

Every FIN from A must end at the stream's end, and B must read all 12 segments before end of stream. With the hold
disabled, the test failed 5 runs in 5: the FIN rode on the retransmission, and B read end of stream after 6 of the 12
segments. With the fix, the FIN is held once and goes at the end.

## Lost retransmissions and lost tails: RACK-TLP, lighter (wave 38, nostrc-w4ktp)

**What cost an RTO.** The stack's recovery (RFC 6675 SACK recovery with NewReno partial ACKs, wave 32–36) finds a
hole from duplicate ACKs and SACKs. Two losses still waited for lwIP's RTO. lwIP's RTO estimator counts 500 ms
ticks, so in practice the RTO fires 0.5 to 1 s after the last ACK that moved, then resends go-back-N.
- A retransmission that is itself lost: the duplicate ACKs that triggered it are used up, and nothing marks it lost
  again.
- A loss in the last one or two segments of a flight brings fewer than three duplicate ACKs, or none.

At 1% loss on the Linux VM, mixed interop took about one RTO per run in base, and a close tail of up to 1.3 s when
the RTO fell on the stream's end.

**Design (RFC 8985, on the hooks and state the stack already keeps; lwIP unchanged).**
- *Timing.* The transmit hook (renamed `fipsd_lwip_tcp_xmit_hook`) now reports every data or FIN segment lwIP
  sends, new or resent, before `snd_nxt` moves. `fipsd_lwip_now_us` gives a microsecond monotonic clock.
- *Round trip.* Each connection keeps the ends and send times of up to 32 segments sent once (`ustack_rec.sent`).
  Each ACK that moves gives one sample, from the last segment it covers, so the queueing of a burst's later segments
  behind the earlier ones is included, as RACK's per-segment times include it. A retransmission clears the ring
  (Karn). SRTT and RTTVAR follow RFC 6298; the least sample is kept for RACK's reordering window.
- *RACK for the hole's retransmission.* The recovery resends one hole at a time, the first unacknowledged segment,
  so only its latest retransmission is tracked: its start, `snd_nxt` then, and its time. The first new segment sent
  at least `reo_wnd` after it is its mark. A SACK above the mark means the retransmission was lost, and it goes again
  at once (`lost_retransmits`). `reo_wnd` is 0 until a D-SACK shows reordering, which RFC 8985 allows in recovery.
  After that it is a quarter of the least round trip (at most SRTT). A SACK above the retransmission but not above
  the mark arms RACK's reordering timer (SRTT + `reo_wnd` after the retransmission).
- *Tail loss probe.* PTO is max(2 SRTT, SRTT + 4 RTTVAR, 200 ms), at least 1.5 SRTT + 300 ms when one data
  segment is out (its ACK may be a delayed one: lwIP delays up to its 250 ms fast timer, Linux up to 200 ms). It is
  armed from the last send or the last ACK that moved anything, and fires once per silence:
  - The first unacknowledged segment is known to be a hole (it was resent, the peer SACKed above it, or it is all
    that is out): it is resent, through fast retransmit outside recovery, so a needless one is undone by D-SACK.
  - Otherwise the last segment is resent (RFC 8985 7.3). It is moved in front of `unsent` for `tcp_output`, with cwnd
    and Nagle out of its way for that segment only, and put back if the window refuses it. Its SACK, with the first
    unacknowledged segment still missing, starts fast retransmit (RFC 8985 7.4).
  A probe never carries new data: lwIP's queue would have to give up cwnd for it.
- *Guards.* Only against a SACK peer, and never during an RTO's recovery; an RTO clears all of it. Nothing fires
  while a pipe has packets waiting to come in (an ACK may be among them), is full, or holds retransmissions; the
  stack fiber's sleep is bounded by the next due probe or RACK timer.

**The PTO's floor.** Linux's floor is 10 ms, set by a kernel's timer. Here a round trip crosses fibers and threads,
and one of them stalling holds an ACK far past 2 SRTT, so probes fired in lossless tests (each one a needless
retransmission their zero-retransmit checks caught). The ustack ctest set was run with the floor set at runtime by a
temporary knob (not committed). Windows ran it with per-segment sampling and with an earlier first-segment one,
macOS with per-segment sampling only:

| platform | 10 ms | 25 ms | 50 ms | 100 ms | 200 ms |
|---|---|---|---|---|---|
| Windows Debug, `ctest -R ^FipsdUstack -j2` | 8 of 8 runs failed | 4 of 4 failed | 0 of 8 failed | | 0 of 4 failed |
| macOS TSan, `ctest -L ustack -j4` | 1 of 1 failed | 2 of 2 failed | 2 of 2 failed | 1 of 3 failed | 0 of 3 failed |

Per-segment sampling put a burst's queueing into SRTT and RTTVAR but did not remove the outliers. The floor is
200 ms (Linux's `TCP_RTO_MIN`), still well inside lwIP's 0.5 to 1 s RTO, and it does not touch RACK. RACK needs no
timer when no reordering has been seen: a SACK decides.

**Tests.** In `FipsdUstackRackTlpTest` (two in-process nodes, one connection, the drop seam losing A's segments by
their order), B must read every byte in order with no RTO in each case:
1. A fresh connection's 256 KiB loses segment 20 and then its fast retransmission. In slow start, cwnd (not B's
   window) bounds the flight, so new data follows the retransmission. Its SACK marks the retransmission lost: resent
   after 1 ms.
2. The last of 8 segments is lost: a probe resends it after 0.31 s.
3. The last two are lost: the probe resends the last, and its SACK sends the other at once, both after 0.20 s.

With RACK and the probe disabled, each case waited for the RTO: 0.75, 1.01 and 1.01 s. The lossless tests'
zero-retransmit checks (back-pressure, FipsdUstackTest scenario 1, reordering, orphan and loss recovery) all still
hold. `FipsdUstackReorderTest` now prints its probe and RACK counts.

**Mixed interop, Linux VM, 1% loss** (4 MiB each way; base is 25 runs, interleaved with the new build's 20):

| | RTOs (runs with any) | close tail mean / max | retransmissions per run | probes / RACK resends |
|---|---|---|---|---|
| base, steered | 26 (17 of 25) | 0.179 / 1.505 s | about 87 | |
| RACK-TLP, steered | 0 (0 of 20) | 0.042 / 0.245 s | 76 | 7 / 9 |
| base, `REORDER=1` | 21 (16 of 25) | 0.049 / 1.097 s | about 87 | |
| RACK-TLP, `REORDER=1` | 0 (0 of 20) | 0.011 / 0.037 s | 76 | 5 / 17 |

No run took an RTO, and no close tail reached a quarter of a second. With a 10 ms floor the same runs probed 168 and
214 times; with 200 ms they probed 7 and 5 times, with no RTO either way.

## The SYN's retransmission timeout (wave 38, nostrc-zfm86)

**The failure.** In one run of 108 of `mixed_tun_interop.sh` at 1% loss (wave 37), the embedded spike peer aborted
before `CONNECTED`. Campaigns of 1,260 runs at 1% loss on the Linux VM (64 KiB and 4 MiB, `REORDER=1`, logs kept
for every connect over 1.5 s) did not repeat it. They did show where a connect's time goes:
- 93% of connects take about 0.75 s: the first SYN goes before the mesh link is up and lwIP resends it.
- The rest take whole extra seconds (1.75, 2.75 or 3.75 s). Every run with a slow link-up has 3 transport send
  errors in the TUN daemon instead of the usual 1: a link handshake message lost, and the handshake's own 1 s
  resend.

At 35% loss the failure comes back 4 times in 6 with the same signature: `spike_peer.c:155: check failed: fd >= 0
(errno 110)`, ETIMEDOUT from `fipsd_ustack_connect`, and the script's `wait_for` timing out with rc 124.

**Root cause, from lwIP's source.** `tcp_slowtmr` backs off the RTO for every state but `SYN_SENT` ("unless we are
trying to connect to somebody"), and gives up after `TCP_SYNMAXRTX` (6) resends. With fipsd's 1 s initial RTO
(`LWIP_TCP_RTO_TIME`), a connect resent its SYN every second and failed after about 6.75 s. A kernel backs its SYN
off as RFC 6298 5.5 says (Linux: 1, 2, 4 ... s, `tcp_syn_retries` 6, about 127 s). So upstream FIPS over TUN, whose
TCP is the kernel's, waits out a mesh path that takes several seconds to come up (link or session handshakes losing
messages and waiting out their resend backoff). The embedded node's connect gave up. `fipsd_embed`'s
`fips_stream_connect` passes the caller's timeout, so with 0 an application saw the same ETIMEDOUT.

**Fix (stack only; lwIP unchanged).** After lwIP's timers on every turn, `syn_backoff` doubles the RTO of each
`SYN_SENT` PCB that has resent its SYN (initial RTO << resends, capped at 64 s), as lwIP does for every other
segment. It keeps the same 6 resends, at about 1, 3, 7, 15, 31 and 63 s, and gives up at about 63.5 s. A connect's
own timeout still bounds it sooner. On the SYN-ACK (`on_connected`), the RTO goes back to lwIP's estimate
(`(sa >> 3) + sv`). A resent SYN gives no round trip sample (Karn), and without that the backed-off value stayed the
data's RTO until the first sample. The test caught it: a lost first data segment waited 16.3 s instead of 1 s.

**Test.** In `FipsdUstackSynBackoffTest`, the drop seam loses every SYN A sends during the first 10 s of a connect
with no timeout of its own. The connect must succeed after the path comes up, with each resend's gap at least double
the one before (half a second's tick slack). The connection's first data segment is then lost, and it must be resent
within 2.5 s, so the RTO is lwIP's estimate again.
- Results: SYN gaps of 0.76, 2.03, 4.08 and 8.17 s; connected at 15.0 s; data resent after 1.02 s.
- Without the backoff: 7 SYNs one second apart, then ETIMEDOUT after 6.36 s (the zfm86 failure in-process).
- Without the reset on the SYN-ACK: data resent after 16.34 s.

Mixed interop at 35% loss (4 KiB) on Linux: base aborted at connect in 4 runs of 6. With the change, 8 of 8 connected,
in 3.8 to 16.9 s; five of them took longer than the old 6.75 s.

## The back-pressure test's lone retransmission (wave 38, nostrc-xxptg)

**The report.** In wave 37, `FipsdUstackBackpressureTest` failed its zero-retransmission check once in 78 Windows
runs (Debug, `ctest -R ^FipsdUstack -j2 --repeat until-fail:3`). Its counts were lost because stdout was fully
buffered at the abort.

**What the test now says.** stdout is unbuffered. A summary line gives the streams' and the warm-up's RTOs, tail loss
probes, RACK resends, partial ACKs, D-SACKs, undos and out-of-window ACKs. A counting-only drop seam (it drops
nothing) splits retransmissions into SYNs, bare FINs and data, and each connect is timed. A recurrence will say
which it was.

**Ruled out.**
- *A drop in the process.* The path between the two nodes parks rather than drops at every bounded queue:
  `fipsd_ipv6_pipe_write` waits for room, the shim's delivery waits on its queue, and the shims refused nothing (the
  test checks it). Only a timer can retransmit here.
- *A SYN sent before its session.* That SYN would wait in the node's pending queue past lwIP's 1 s initial RTO. Over
  300 runs on Windows Debug under load (3 tests at once plus FipsdUstackTest), warm-up connects took 2 ms (median)
  and at most 6 ms; stream connects at most 21 ms.
- *This wave's probes.* The first RACK-TLP build (10 ms PTO floor) produced exactly this failure: a probe on the
  warm-up stream in one of three `-j2` repeats on Windows. The 200 ms floor removed it (see above).

**Counts (Windows 11 ARM64, CLANGARM64 Debug).**

| build | runs | failures | retransmissions |
|---|---|---|---|
| wave 37 (reported) | 78 under `ctest -j2` | 1 | 1 (kind unknown) |
| base, 3 at once plus FipsdUstackTest, 100 rounds | 300 | 0 | 0 |
| base, `ctest -R ^FipsdUstack -E SynBackoff -j2` (only 6 of its 18 tests built in that tree) | 10 | 0 | 0 |
| wave 38, 3 at once plus FipsdUstackTest, 100 rounds | 300 | 0 | 0 of every kind |
| wave 38, `ctest -R ^FipsdUstack -j2 --repeat until-fail:3` | 3 | 0 | 0 |
| wave 38, `ctest -R ^FipsdUstack -E SynBackoff -j2` (all 20) | 10 | 0 | 0 |
| first RACK-TLP build (10 ms PTO floor), `ctest -R ^FipsdUstack -j2 --repeat until-fail:3` | 3 | 1 | 1 (a probe on the warm-up) |

**Remaining candidate (not reproduced).** The stack fiber handles one `go_select` case per turn (a batch of messages
or one pipe's packets; `go_select` starts its scan at a random case), then runs lwIP's timers. lwIP's RTO fires two
500 ms ticks after the last ACK that moved anything. If the stack's thread is descheduled for about half a second
while ACKs reach a pipe, the first turn afterwards may run the overdue tick before that pipe is read, and declare an
RTO on an ACK that has already arrived. The tail loss probes have a guard for this (no probe while a pipe has
packets in); lwIP's RTO does not. 24 runs under CPU starvation on macOS (28 busy loops on 14 cores) did not stall a
thread that long. A deterministic test would need control over `go_select`'s order and lwIP's tick parity. Without
evidence the stack loop is unchanged; nostrc-73694 tracks reading queued input before lwIP's timers.

**Wave 39: the candidate fixed, and a larger campaign.** nostrc-73694 (above, "Queued input before lwIP's timers")
showed the mechanism deterministically: with a pipe's ACK left queued while lwIP's timers ran, the RTO fired in 3 runs
of 3. It also fixed it: the stack now inputs every pipe's queued packets before the timers. The wave 37 failure came
before the tail loss probes existed, and nothing is lost or reordered in process, so its lone retransmission can only
have been lwIP's RTO. An RTO needs an ACK that has not reached lwIP for at least two slow ticks. Either the ACK sat
queued in a pipe, which is now fixed, or a stall of the node and shim fibers held it before the pipe. Since wave 38,
the second case first draws a needless tail loss probe at 200 ms, which the instrumented test would attribute. That
case is nostrc-99vl0 (below).

Counts, Windows 11 ARM64, CLANGARM64 Debug. Base `3a82eabad` (before) and wave 39 (after) were built side by side and
interleaved round by round:

| build | 3 at once plus FipsdUstackTest, 134 rounds | `ctest -R ^FipsdUstack -E SynBackoff -j2`, 15 rounds | failures | retransmissions of any kind |
|---|---|---|---|---|
| before | 402 | 15 | 0 | 0 |
| after | 402 | 15 | 0 | 0 |

With wave 38's 623, that is 1,457 Windows runs since the one failure. The campaign cannot separate the builds: base
did not fail either, so the fix is supported by the mechanism, not by the counts. FipsdUstackTest, run beside the
three, aborted once on the after build early in the campaign, before its output was captured (1 of 149 after, 0 of 149
before; 49 later runs of each with output were clean). nostrc-99vl0 has the related macOS finding.

**Needless probes under starvation (nostrc-99vl0).** While gating on macOS ASan, FipsdUstackTest's scenario 1 exceeded its
bound of 8 retransmissions in 2 of 20 runs (both variants, `ctest -R ^FipsdUstack -j4 --repeat until-fail:10`). It
passed all 20 in a second identical gate and failed 1 of 100 runs with 4 processes at once. An A/B stress then ran 8
ASan processes at once, 4 per build, for 40 rounds. It failed base 4 times and wave 39 twice, all in the first round. Each failing run had 10 to 14
retransmissions, every one a tail loss probe answered by a D-SACK, with no RTO. The probe's 200 ms floor (wave 38) is
reached when the node and shim fibers stall while no packet waits in a pipe, so the busy guard does not hold the
probe. That is not a regression of this wave. It is filed without weakening the bound.


## The quiesce and the bytes the up pump holds (wave 39, nostrc-ip5iq)

**The race.** Pump up moves an application's bytes in three steps: it peeks them on the stack end of the pair,
counts them in the connection's `up_pending`, and takes them off the descriptor; it then posts them to the stack
fiber as `USTACK_MSG_DATA`. At every instant each byte is readable on the descriptor or counted. The quiesce check
read the two in the same order as the pump changed them, count first. A chunk could fall between the samples: the
check read `up_pending` before the pump counted, and the descriptor (`FIONREAD`) after the pump took. Nothing in the
stack held the chunk yet (not `head`, not a PCB's queue), so a graceful stop quiesced and tore the stream down,
reporting success without the application's last bytes and without reaching its bound.

**Fix.** The check (`conn_busy`) now reads the descriptor first and `up_pending` second (acquire), the reverse of the
pump's count (release) and take. If the descriptor no longer shows a chunk, the pump's `recv` that took it ran before
the check's `FIONREAD`: both are syscalls on the one socket buffer, ordered by its lock. The count the pump made
before that `recv` therefore happens before the load, which sees it. Only the stack fiber subtracts it, when it queues
the chunk on `head`, which the check also reads. A per-connection in-flight flag was the alternative, but the pump's
peek blocks, so the flag could not be raised before it without holding every quiesce.

**Test.** `FipsdUstackStopInflightTest` (and its loopback-TCP variant) uses a new seam, `ustack_test_seam`, which
pauses pump up after its peek and after its take, and the quiesce check between its two samples, to run the race step
by step. The pump peeks 3000 bytes. The graceful stop's check takes its first sample. The pump counts and takes the
bytes and stops before posting them. The check takes its second sample. Its verdict must be busy, and the stop must
deliver all 3000 bytes. With the old order the verdict was "quiesced" in 4 runs of 4 (both pair kinds). With the
assertion on the verdict disabled, the stop finished in 17 ms and the reader got 0 of 3000 bytes. Now the stop takes
about 260 ms and delivers every byte.

**Left as is (nostrc-7axc8; fixed in wave 40, below).** The application's end of stream has no count. `FIONREAD` does not show it, and the
pump posts `USTACK_MSG_SHUT` only after its peek returns 0. A stop that quiesces in that gap resets a stream whose
application had just half-closed, instead of sending its FIN. No bytes are lost, and a reset reaches an ustack
application as end of stream, but a kernel peer sees ECONNRESET.

## Queued input before lwIP's timers (wave 39, nostrc-73694)

**The order.** Each turn, the stack fiber's wait takes one case: a batch of messages, room in a pipe, or one pipe's
packets (`go_select` starts its scan at a random case). It then runs lwIP's timers. lwIP's RTO fires on the slow
tick where a PCB's `rtime` reaches its `rto`, at least two 500 ms ticks after the last ACK that moved anything. lwIP
does not catch up overdue ticks: an overdue cyclic timer runs once and restarts from now (`timeouts.c`), so after a
stall a PCB's `rtime` moves by at most one. Suppose the PCB is one tick short and the stack's thread stalls past the
next tick while the answering ACK reaches a pipe. The first turn after the stall may take another case, and its
timers then declare an RTO on a segment that was delivered: a go-back-N resend and a collapsed cwnd. The tail loss
probes already waited while a pipe had packets in; lwIP's RTO had no such guard.

**Fix (stack only; lwIP unchanged).** Before lwIP's timers on every turn, the stack feeds each pipe's queued packets
into lwIP, up to `BATCH` (32) per pipe, so arrivals cannot hold off the timers. The wait's own case is unchanged, so
this adds no wakeup. When nothing is queued it costs one empty `try_receive` per pipe.

**Test.** `FipsdUstackQueuedAckTest` uses two new seams. `ustack_test_mute_in` leaves A's pipe out of the stack
fiber's wait for good, as if every turn chose another case first, which is the worst order the wait could take;
packets still queue in that pipe. `ustack_test_watch_ticks` posts each of lwIP's slow ticks. After a warm-up, A sends
one segment (under the MSS, so Nagle lets it go with nothing in flight). B reads it, and its ACK queues in A's pipe.
lwIP's slow timer then ticks 8 times (4 s, past any RTO here). There must be no retransmission, RTO or probe, and a
quiesce, which needs A's flight acknowledged, must succeed with A's pipe still left out.
- Before: 2 RTOs (the first and its backoff) in 3 runs of 3, with the ACK still in A's pipe.
- After: none, and the pipe is empty.

## A half-close, and a loopback pair's bytes, in the quiesce (wave 40, nostrc-7axc8)

**The gaps.** The quiesce check (`conn_busy`) missed two things.
- The application's end of stream. `FIONREAD` does not show it, and pump up posts `USTACK_MSG_SHUT` only after its
  peek returns 0. A graceful stop whose check fell in that gap quiesced, and the stream was reset: the peer got a RST
  where the application had just sent a FIN.
- On a loopback-TCP pair (Windows, and the fallback everywhere), what the application wrote can still be in its own
  end's send buffer or in transit to the stack end, where the stack end shows nothing. That covers bytes and the FIN.

**Fix.** The fix uses ip5iq's ordering argument: sample the upstream stage first, because each stage lets go of a byte
only after the next stage holds it.
- **The stack end:** one sample that includes the end of stream, `ustack_stream_pending()`, giving empty, data or
  end.
  - POSIX: a one-byte `recv(MSG_PEEK | MSG_DONTWAIT)`, under the same socket-buffer lock as the pump's peek and take.
    0 means the end. If it fails, a zero-timeout `poll` separates an error (readable) from nothing (not readable).
    It does this without reading errno, which other fibers on the worker thread write (TSan flagged the first
    version).
  - Windows: `FIONREAD`, then a zero-timeout `select`. Readable with nothing to read is the end.
- **The application's end of a loopback-TCP pair,** sampled before the stack end. `ustack_stream_app_unacked()`
  gives the bytes and FIN that end holds, sent or not, which the stack end has not acknowledged.
  - Linux: `SIOCOUTQ` (`write_seq - snd_una`, which counts the FIN).
  - macOS: `TCP_CONNECTION_INFO`'s `tcpi_snd_sbbytes`, plus FIN_WAIT_1, CLOSING or LAST_ACK for a FIN not yet
    acknowledged.
  - Windows: `SIO_TCP_INFO` (`TCP_INFO_v0`) `BytesInFlight`, plus the same states.
  - The application's end gives a byte up only when the stack end acknowledges it, which happens once the byte is
    queued there. So sampling the application's end first, then the stack end, misses nothing.
- **Which socket is queried.** The query goes through the connection's copy of the application's handle
  (`app_end`); the stack never reads, writes or closes it. After the query, `getsockname`/`getpeername` must still
  give the pair's two loopback ports. If they don't, the application closed its end and the number may have been
  reused, so the connection counts as busy until the end shows on the stack end.
- **The check's order:** the application's end, then the stack end, then `up_pending`.

**Tests.** Pre-fix figures are with the new samples switched off.
- **`FipsdUstackStopHalfCloseTest`** and its loopback-TCP variant.
  - A new seam point, `USTACK_SEAM_PUMP_EOF`, holds pump up after it reads the end and before it posts it. Meanwhile
    the application writes 3000 bytes, shuts down its writing side, and the stop's check runs.
  - The verdict must be busy, and the peer must read every byte, then the end of stream. An observer on A's outbound
    packets requires the FIN to come before any RST.
  - Before: "quiesced" in 4 runs of 4 for both pair kinds. With that assertion disabled, the peer got the RST and no
    FIN at all.
- **`FipsdUstackStopUnsentLoopbackTcpTest`.**
  - The application's 3000 bytes are held in its end's send buffer: `TCP_NOPUSH` on macOS, `TCP_CORK` on Linux (up to
    its 200 ms ceiling). Windows has no such hold and its loopback is effectively synchronous, so the scenario is
    skipped there.
  - Pass 1: only the application-end sample shows the bytes, and the verdict must be busy. Before: "quiesced" in 4
    runs of 4.
  - Pass 2: the bytes cross into the stack end between the two samples, and pump up is held at its peek. The verdict
    must be busy again.
  - On Linux the cork can release them before pass 2 (the stack's next turn can be lwIP's 250 ms timer away). Pump
    up is then held at its peek all the same, and the stack-end sample has to show them.
- The existing `FipsdUstackStop*` tests still pass.

**Left as is.** An application that duplicates its end of a loopback-TCP pair and closes the original fails the
identity check, while the duplicate keeps the connection open. Its stop then waits out the quiesce bound and resets
the stream. Nothing is lost; the stop just takes the bound. Follow-up: nostrc-891h5.

## Needless tail loss probes once ACKs come late (wave 40, nostrc-99vl0)

**Symptom.** Under CPU starvation, `FipsdUstackTest` scenario 1 went over its bound of 8 retransmissions. In one
8-process ASan round all 8 processes failed, with 27 to 42 retransmissions each: every one a tail loss probe, each
reported back as a D-SACK, and no RTO. Base failed the same way.

**Root cause.** A diagnostic build showed SRTT at 65–84 ms for the whole scenario while ACKs came 0.2–0.8 s after
their segments, with 107–139 packets queued in the pipe toward A. The probe logic was right:
- a PTO of `max(2 SRTT, SRTT + 4 RTTVAR, 200 ms)`;
- the delayed-ACK allowance when one segment is out;
- no probe while a pipe has input;
- one probe per silence.

The RTT estimator feeding it had two lockouts, either one enough on its own:
1. **Every retransmission cleared the whole ring of send times,** a probe included: Karn applied to everything.
   Each needless probe threw away the samples of the late ACKs that would have raised SRTT. The PTO stayed at its
   floor, and the next silence drew the next probe.
2. **When the ring was full, it dropped its oldest entry.** The ring times `RTT_RING` (32) segments, and the oldest
   is the next one to be acknowledged. With more than 32 segments out and the ACKs late, each ACK let new segments
   in, and they pushed out the entries the next ACKs covered. No sample was taken at all: in the test below, SRTT
   stayed at 1.2 ms throughout with 61–66 segments out.

**Fix.** Karn by sequence, as Linux samples:
- The ring now holds only send times. Resends extend a hull of resent sequence space not yet acknowledged.
- An ACK whose newly covered range (`lastack` to `ackno`) overlaps the hull gives no sample.
- So does an ACK that jumps over data the peer had already SACKed (the `repaired` rule): its timing belongs to the
  repair of the hole.
- An RTO still clears everything.
- When the ring is full, it keeps its oldest segments; a segment sent then goes untimed.
- A segment sent again as new after a full pipe refused it takes the later send time.

**Not done: D-SACK damping of the probe.** RFC 8985 has no rule that lengthens the PTO on a D-SACK. A D-SACK widens
RACK's reordering window, which the stack has done since wave 36, and a needless probe costs no cwnd. With the
estimator fixed, the only needless probes left come before SRTT catches up with a new delay: one in the test below. A
damping rule would also slow the repair of real tail losses afterwards.

**Test: `FipsdUstackLateAckTest`.**
- After a warm-up, the hold seam keeps each of B's pure ACKs until it has waited 200 ms (the seam's bound). A's ACKs
  then arrive in 15–16 batches, each 200 ms or more late, over 1 MB.
- B's data reply goes through at once. Held, it would draw B's own probe on Windows, where the seam's release is
  coarse.
- The test allows at most 3 probes and no RTO.
- Before: 14 probes, 14 D-SACKs and 0 RTOs in 4 runs of 4 with base's ring, the starvation failure's signature. With
  only the first lockout fixed: 13.
- After: 1 on macOS; 0–1 in 10 runs on Linux; 1 in 10 runs of 10 on Windows.

**Stress.**
- **macOS:** 100 rounds of 8 concurrent ASan `FipsdUstackTest` processes, 4 base and 4 fix, with the launch order
  alternating, under `caffeinate` and the perf lock:
  - base: 400 runs, no failures; scenario-1 retransmissions 36 in total, at most 7 in one run;
  - fix: 400 runs, no failures; 15 in total, at most 3.
- The starvation episode did not recur in that window. It didn't recur under 14 CPU hogs either: 40 runs per binary,
  plus 8 more each with `nice 20` on the tests, and no failures for either binary. It needs ACKs delayed past 200 ms, which
  time-slicing doesn't produce. The late-ACK test reproduces it on demand.
- **Windows:** 20 rounds of 3 base and 3 fix processes at once on 10 vCPUs:
  - base: 60 runs, no failures; retransmissions 0, except one run with 1 and one with 2;
  - fix: 60 runs, no failures, all 0.

## Recommended design

```
 application thread(s)          library (fibers)                                     mesh
 ---------------------          --------------------------------------------------   ----
 fd = fips_stream_connect() <-> pump fibers <-> stack fiber (lwIP) <-> packet pipe <-> IPv6 shim <-> node/handlers <-> transports
 SSL_set_fd(fd) ...                             ^ timers via select timeout              (FSP port 256, same bytes as TUN mode)
```

One lwIP instance per process. (As built, one ustack serves up to `FIPSD_USTACK_MAX_PIPES` in-process nodes, so the
route-by-source hook stayed.) The userspace stack is a `fipsd_subsystem` registered after each pipe's shim subsystem.
Stop order, as built (nostrc-n64iq.5; the authoritative text is in `fipsd/src/ustack/ustack.h`): a graceful runtime
drain runs the drain hooks in reverse registration order, so

1. stream quiesce: the stack's drain hook waits, bounded by `fipsd_ustack_config.quiesce_ms` (default 5 s), until
   nothing the applications wrote is still on its way and every acknowledged byte is in its descriptor
   (`fipsd_ustack_quiesce`);
2. stack stop: the stack fiber stops and tears down, resetting whatever is still open, closing each stream's stack
   end once its pumps have exited, answering pending connects and accepts with `ECANCELED`, and leaving its last
   segments in the pipe;
3. shim drain: the shim stops, carrying what the pipe holds into the node;
4. node drain (Disconnect), then the runtime stops everything.

An immediate shutdown skips step 1. A stop never truncates data the stack accepted or acknowledged unless the
quiesce bound expires first (counted in `quiesce_expired`).

The TUN path and fipsd's default behaviour are unchanged: fipsd keeps `.tun`.

### Proposed packet-pipe API for the shim

The shim already has a bounded queue toward the host (`fipsd_ipv6_queue`, a GoChannel of `fipsd_ipv6_packet`).
The pipe exposes it directly and adds a matching channel the other way, so neither direction needs a descriptor,
a syscall or a writer fiber.

```c
/* fipsd/src/ipv6/pipe.h */
typedef struct fipsd_ipv6_pipe fipsd_ipv6_pipe;
typedef struct fipsd_ipv6_pipe_config {
    uint16_t mtu;        /* IPv6 MTU presented to the host stack; 0: 1280 */
    size_t   depth;      /* packets per direction; 0: node.buffers.host_channel */
} fipsd_ipv6_pipe_config;
fipsd_ipv6_pipe *fipsd_ipv6_pipe_create(const fipsd_ipv6_pipe_config *);
void             fipsd_ipv6_pipe_destroy(fipsd_ipv6_pipe *);

/* Host side (the userspace stack's fiber). Never blocks. */
int        fipsd_ipv6_pipe_send(fipsd_ipv6_pipe *, const uint8_t *packet, size_t len); /* -1 EAGAIN: full, counted drop */
GoChannel *fipsd_ipv6_pipe_inbound(fipsd_ipv6_pipe *);   /* fipsd_ipv6_packet *, already SYN-clamped; a select case */
void       fipsd_ipv6_packet_free(fipsd_ipv6_packet *);
uint16_t   fipsd_ipv6_pipe_mtu(const fipsd_ipv6_pipe *);
/* Valid once the shim has started (the node's identity is loaded); the host
 * stack reads it from its own subsystem start, registered after the shim. */
fips_ipv6_address fipsd_ipv6_pipe_address(const fipsd_ipv6_pipe *);

/* Shim: exactly one of .tun / .pipe. */
typedef struct fipsd_ipv6_shim_config {
    fipsd_tun       *tun;      /* unchanged: fipsd and the TUN service */
    fipsd_ipv6_pipe *pipe;     /* new: embedded hosts */
    const fipsd_node *node;    /* with .pipe: the identity source for the address at start */
    /* ... existing fields unchanged ... */
} fipsd_ipv6_shim_config;
/* With .pipe: start spawns reader (select pipe-outbound | stop) and mesh_rx; no
 * writer fiber (the clamp moves to enqueue). Stop drains pipe-outbound into the
 * node before returning, so a host's last segments are not lost. */
```

Internally, `handle_tun_packet()` and `write_packet()` stay as they are. The reader's source becomes either
`fipsd_tun_read()` or a channel receive, and the host-drop counter attaches to the pipe instead of the TUN status.
`fipsd_tun_name()` becomes `"pipe"` in logs.

### n64iq API sketch (`<fips/node.h>`, library `libfipsnode`)

```c
typedef struct fips_node fips_node;
typedef struct fips_listener fips_listener;
typedef void (*fips_log_fn)(void *ctx, int level, const char *module, const char *message);

typedef struct fips_node_config {
    const char *yaml;            /* full fipsd YAML (identity, transports, peers, node.rendezvous.nostr...) or NULL */
    const uint8_t *secret_key;   /* 32 bytes; overrides node.identity (metadesk: its account key) */
    const char *state_dir;       /* the only place the library may write; NULL: nowhere */
    fips_log_fn log; void *log_ctx; int log_level;
    int workers;                 /* 0: default */
} fips_node_config;

fips_node *fips_node_create(const fips_node_config *, char *error, size_t error_len);
int  fips_node_start(fips_node *);                    /* returns after the node is ready or failed */
int  fips_node_stop(fips_node *, unsigned grace_ms);  /* quiesce streams, drain, join */
void fips_node_destroy(fips_node *);

typedef struct fips_node_status {
    bool ready; char npub[64]; uint8_t ipv6[16]; unsigned peers_up; unsigned sessions_up;
} fips_node_status;
typedef struct fips_peer_status {
    bool configured, link_up, session_up, route_usable; uint16_t path_mtu;
} fips_peer_status;
int fips_node_status_get(fips_node *, fips_node_status *);
int fips_node_peer_status(fips_node *, const char *npub, fips_peer_status *);

/* Event-driven readiness: the fd becomes readable when events are queued. */
typedef enum { FIPS_EVENT_READY, FIPS_EVENT_PEER_UP, FIPS_EVENT_PEER_DOWN, FIPS_EVENT_SESSION_UP,
               FIPS_EVENT_PATH_MTU, FIPS_EVENT_STOPPED } fips_event_kind;
typedef struct fips_event { fips_event_kind kind; char npub[64]; uint32_t value; } fips_event;
int fips_node_event_fd(fips_node *);
int fips_node_next_event(fips_node *, fips_event *);  /* 0, or -1 EAGAIN */

/* Streams: TCP over FIPS IPv6, interoperable with TUN-mode peers. Each
 * returns an ordinary connected SOCK_STREAM descriptor owned by the caller. */
int            fips_stream_connect(fips_node *, const char *npub, uint16_t port, unsigned timeout_ms);
fips_listener *fips_stream_listen(fips_node *, uint16_t port);
int            fips_listener_fd(fips_listener *);   /* readable when a connection is ready */
int            fips_stream_accept(fips_listener *, char npub_out[64], unsigned timeout_ms);
void           fips_listener_close(fips_listener *);
```

metadesk mapping (md-yqcl.2): `md_stream_connect_fips_embedded(npub, port)` = `fips_stream_connect` followed by
the existing `stream_from_fd(fd, ssl)` and TLS handshake. The host listens with `fips_stream_listen`.
`md_fips_control_check_peer_ready` maps to `fips_node_peer_status` plus `FIPS_EVENT_*`. Mode selection (md-yqcl.3)
compares `fips_node_status.npub` with a running daemon's `show_status`.

**Windows.** The userspace-TCP path does not use the native datagram API, which is Unix-only
(`native/api_unsupported.c`). libgo fibers do run on Windows (`gof_read`/`gof_write` over IOCP, sockets only), and
lwIP is portable. The pieces still needed on Windows are the application-facing descriptor pair: no `socketpair()`,
so use a loopback TCP pair, returned as `SOCKET` (not `AF_UNIX SOCK_STREAM`: its streams lose end-of-stream
wakeups, nostrc-r3nqp). Also not covered:
`SO_NOSIGPIPE`/`MSG_NOSIGNAL` equivalents, and a Windows build of the spike, which this spike did not run.
Position: expected to work; not yet demonstrated. Tracked as a bead below and in md-yqcl.6.

**Compared with reliability over native datagrams.** Building ordering, retransmission, flow and congestion
control over `src/native/` means writing and validating a TCP equivalent. It also changes metadesk's transport
under TLS (DTLS or a custom record layer), it only interoperates with TUN-mode peers whose daemon enables
`node.native_api` and speaks the same reliability protocol, and the native API is Unix-only. Userspace TCP reuses a
mature stack, keeps metadesk's wire protocol, and interoperates with every TUN-mode peer as demonstrated. **Recommend
userspace TCP over the IPv6 shim.**

## Risks

| Risk | Impact | Mitigation |
|---|---|---|
| Throughput variance in mixed mode (11–106 Mbit/s; `frames_out` well above the minimum, so retransmissions) on a loaded 2-vCPU VM | slow sessions under loss | the shim and the stack push back instead of dropping, and lwIP recovers several losses per window without the RTO ("Back-pressure, loss recovery and held host datagrams"); both ends SACK and tolerate reordering ("Reordering, SACK and D-SACK"), connections released at close included ("Loss recovery after the close") |
| lwIP symbol namespace | link clashes in consumers (one already) | prefixed vendored build + hidden visibility in `libfipsnode` |
| Graceful-stop correctness (findings 2–3) | truncated streams or hung peers at shutdown | quiesce semantics + pipe drain on shim stop; tests for FIN/TIME_WAIT/CLOSEPEND paths |
| Process-global fiber scheduler | a host using libgo or wanting two nodes | document one node per process; `gof_init` coexistence test |
| Signals in a library | `SIGPIPE` on stream fds | `SO_NOSIGPIPE` (Apple/BSD), `send(MSG_NOSIGNAL)` (Linux; needs a gof send-with-flags or a pump-local equivalent); never install handlers |
| An embedded node and a daemon with the same identity on one host | split brain on the mesh | md-yqcl.3 mode selection; library refuses to start when a local daemon serves the same npub (control-socket probe, optional) |
| Windows unproven | md-yqcl.6 blocked | Windows bead below |
| lwIP maintenance pace | slow upstream fixes | pin + vendored patches directory (as `third_party/patches`); smoltcp as fallback |

## Implementation breakdown (proposed beads)

| # | Bead | Size | Depends |
|---|---|---|---|
| 1 | fipsd: packet-pipe host interface for the IPv6 shim (`fipsd_ipv6_pipe`, `.tun` or `.pipe`, clamp at enqueue, drain on stop); TUN path unchanged; unit tests | M | — |
| 2 | Vendor lwIP 2.2.1 under `third_party/lwip` with a prefixed-symbol build; give fipsd's `tcp_bind` (transport/tcp) internal linkage or a prefix | S | — |
| 3 | fipsd: userspace TCP subsystem from the spike (`ustack`): stack fiber, stream-fd pumps, listen/accept/connect, quiesce, counters into the control snapshot; one instance per process, no route hook | L | 1, 2 |
| 4 | Stream-descriptor portability: no SIGPIPE (SO_NOSIGPIPE / MSG_NOSIGNAL), CLOEXEC, Windows AF_UNIX/loopback pair | S | 3 |
| 5 | Stop ordering and tests: stream quiesce → stack stop → shim drain → node drain within the stop grace; ctests for close races (refused data, CLOSEPEND, TIME_WAIT linger) | M | 3 |
| 6 | n64iq-a: extract `fipsd_assembly` from `main.c` (shared by fipsd and the library); no behaviour change | M | — |
| 7 | n64iq-b: `libfipsnode` public API + pkg-config + install + export macros (create/start/stop/status/events/streams) | L | 3, 6 |
| 8 | n64iq-c: readiness events and peer status from notices (event fd), npub ↔ address mapping, remote npub on accept | M | 7 |
| 9 | n64iq-d: example + out-of-tree pkg-config test: two processes, no root, stream exchange (the spike's `spike_peer` scenario) | S | 7 |
| 10 | Tests: in-tree two-node userspace TCP ctest (from `spike_two_nodes.c`; landed with 3 as `FipsdUstackTest`); opt-in privileged Linux netns mixed TUN/embedded interop (from `mixed_tun_interop.sh`) | M | 3 |
| 11 | Windows embedded path: build + run the two-process scenario on the Windows VM | M | 4, 9 |
| 12 | Perf: mixed-mode retransmissions, lwIP tuning (SACK, window scale), zero-copy pbuf path | M | 3 |

## How to run

```sh
ctest --test-dir build -R FipsdUstack --output-on-failure                    # in-process, no root (always built)
cmake -B build -DFIPSD_ENABLE_USERSPACE_TCP_SPIKE=ON
cmake --build build --target fipsd_spike_userspace_peer fipsd
# two processes, no root: see spike_peer.c's header; configs as in mixed_tun_interop.sh
sudo fipsd/spike/userspace_tcp/mixed_tun_interop.sh build/fipsd/fipsd \
     build/fipsd/spike/userspace_tcp/fipsd_spike_userspace_peer           # Linux, TUN daemon + embedded node
```
