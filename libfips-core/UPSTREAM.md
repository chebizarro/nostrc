# FIPS upstream compatibility baseline

Pinned commit: `6e44e88b7f89cceea36f8c02e9b4d1baa1882801`

- **Upstream:** <https://github.com/jmcorgan/fips>, Rust `master`, committed
  **2026-12-10 15:19:40 UTC**.
- **Upstream package version:** `0.6.0-dev` (workspace `Cargo.toml`);
  `git describe --tags --abbrev=0` reports `v0.5.3`, not a tag for this snapshot.
- **Selection:** wave27 advances the oracle by 209 commits from
  `64f5b4d482cfe14abad108ffc2d92128f7658311`. The workspace now places core
  in `crates/fips-core` and host in `crates/fips` (package `fips-mesh`).
- **Owning task:** `nostrc-f66sr.13` (standing procedure `nostrc-f66sr.6`);
  settlement and daemon lifecycle adoption are separate lanes.
- **Assessment:** counts in the map below are historical measurements from
  the November 14 FIPS Rust-to-C port assessment, not a recount at this pin.

The C core stays runtime/OS-independent: the host supplies entropy and time,
feeds inputs into state machines, and executes their returned actions. Root
Rust host modules belong in `fipsd`, not in `libfips-core`.

## 2026-12-10 pin-bump triage (`nostrc-f66sr.13`)

Delta: **209 commits, 1,610 files** (Git's rename-aware diff). The normalized
watch compares object IDs after resolving each tree's core directory;
relocation alone does not count. Watch exit **1**: **14 changed / 20 unchanged**. The crate-move commit
alone returns **0 changed / 34 unchanged**.
Changed: `CHANGELOG.md`, all five watched reference documents, Noise
`{mod,cipher,handshake,replay,session}.rs`, FMP `tests/wire.rs`, FSP `wire.rs`, and
`rekey/machine.rs`. The FSP tag constant now uses Noise's existing 16-byte
constant; remaining FSP changes remove obsolete dead-code annotations. FMP's
codec, FSP's wire tests, link/framing/coord, and the remaining watched codecs
and their tests are unchanged. The wire reference newly documents already
implemented path messages; it does not assign new codes.

| Area | Class | Evidence and C disposition |
| --- | --- | --- |
| Noise, FMP/FSP encoding | B/I | `a3615284` rejects oversize explicit-counter opens and ignores out-of-window accept. C already bounds both in `fips_cipher_state_open` and `fips_replay_window_mark`. Neither changes valid ciphertext. `da17304f` removes unused fips-auth-v1 and narrows the public Rust surface; the standalone C auth API is retained and differentiated against its archived Rust producer, not attributed to the current Rust API. Codec primitives are source-identical but now private; current-pinned protocol vectors still exercise the running wire encoders. |
| Rekey admission | B | `1b4dcd68`: fresh, eligible IK msg1 can displace an unadopted responder pending. C writes the answer first, then records the displaced ephemeral, retires/releases its index and emits `Displaced`. Copies and InitiatorPending refusals stay intact. Tests exercise successful replacement, failed answer preserving the pending, replay refusal and resend of the new answer. No wire or FSP change. |
| Per-frame rekey / IPv6 | I | `0b1f3ea8` caches the peer address when accepting a bond; ported with coverage at establishment and the FSP claimed-to-key transitions. `de8e7cd6` uses fixed epoch trial order, branch-local grace/tie-break, borrowed receive buffers, field accessors, narrow tag locking and a steady-frame entry with the same judge. C already uses fixed trial order and caller-owned buffers; no alternate C steady-frame judge or host-side rewrite is included. `62a10e76` removes adapter per-packet work without changing traffic policy. |
| Peering, retries, restart, redial and standby | B | `905eb452`, `5a0dc289`, `51fb3902`, `d59122aa`, `ccf2198b`: authenticated first-frame proof gates replacement; cross-redial follows direction tie-break; failed retry rounds and listener lifetime change; slow standby may learn RTT and recover. The final watch covers codecs, not these outcomes. See `nostrc-f12v2.8` and `nostrc-qtpj9`. |
| Redial-swap-loop | B | `96546e2a`/`bfbc1c4b`: fourth same-epoch split-session swap in 10 min trips: no readable session frame and directly attributable unreadable traffic after 5 s. `a1ad22cd`/`01d942b6`: sixth alternating-transport swap in 10 min also trips, even with no session frames. A trip rejects that proof, disconnects held and candidate links and bars the peer's dials and handshakes; 30 min escalating to 8 h for repeat bars. Alternation is against installed/acknowledged paths and transport, not source address. `10f1f62d`: `show_acl.barred`, `unbar`, `fipsctl acl show/unbar`; clearing an active bar retains its escalation history. No new mesh message. The model and executor/control work belong to S and Q (`nostrc-qtpj9.7`). |
| RTT, MMP, bloom, STP | B | `66649792` ports the -1 ms quantization case to C's existing sub-ms counter; -2 ms/overflow still count as bad echoes. `a5a272e8` requires the host's epoch-specific next send counter and failed-send notifications to reject overclaims and avoid classing unsent frames as path/announce losses. Ported in core and host under `nostrc-f66sr.13.2` (see below); no wire-layout change. `e0b13d9e` counts already-rejected bloom classes separately; C already reports `non_v1`. |
| Timing and routing | B | `5d78e6d5` and `3b864856` use monotonic ages/expiry for coord/rate/quorum/cache/lookup. `d585ec3e` changes host lookup retry spacing and warning/failure classification, not packets; its TreeAnnounce warning is once per peering. `c3b8d69a`/ `49ae3ed1` change silent-parent removal and declaration stamping. `773bc0ea` changes ownership when a probe ends; established probe-created sessions survive to idle expiry. Host parity is not implied by the core pin. |
| Local native/control | B | `bbf9f1e5` requires persistent test identities to be provisioned in per-node `fips.key` files. `d8b9d647` refuses malformed local JSON and unknown native parameters and bounds datagrams by path MTU. The strict parser exposes a macOS/FreeBSD client mismatch; see verification below. `5acbe047` adds `show_status.published_at_ms` from the last published snapshot (not the query time); lifecycle owns its source. `b2fbad2e` ends local sockets with RX-loop lifetime. These are host contracts, not mesh fields. |
| Nostr | W/B/I | `81aa7e67` replaces Nostr event/seal/wrap construction and SDK plumbing; conservatively wire-affecting for the Nostr signing path, not a new kind/schema or mesh encoding. FRC vectors and immutable deployed v0.44 captures remain the evidence for compatible examples, not an exhaustive cross-product. `3812720b`, `86d0ae95`, `dfa474f9`, `ef37df26`, and `6f589db1` change signature/admission policy, endpoint bounds/resolution, and traversal acceptance without changing formats. Remaining host parity is tracked separately. |
| Workspace and other transport/package changes | I/B | `994fe219` moves sources without changing their contents; `b0270aa7` changes Cargo assembly. Daemon tools are built from `-p fips-mesh`; target-root paths are unchanged. UDP receive/advert/IPv6-family, BLE, Tor, gateway, and operational packaging deltas do not redefine Noise, FMP or FSP encodings. No new shipped C component, release or tag. |

### Wave 27 residuals qualified in wave 29 (nostrc-f66sr.13.3)

Compared the individual upstream changes and the resulting files at the pin
above. “Matches” describes the stated C behavior, not all of the associated
Rust API or a claim that the entire pin was tested end to end. Scope excludes the
frozen settle core, the MMP send-accounting port (.13.2), BSD client negotiation
(.13.1), and status publication/listener lifetime (qtpj9.6/qtpj9.9).

| Upstream | Disposition | C evidence / acceptance |
| --- | --- | --- |
| `773bc0ea` probe-created established session | Ported (`236c6b29a`) | The ownership/adoption checks in `handlers/probe.c` still govern cleanup. An owned established session now retains its keys and clamp; the report says `idle_timeout` and `fipsctl` does not describe its warmup as borrowed. The existing session idle purge owns expiry. `FipsdFipsctlTest` covers the report text; the C-initiator UDP interop case sends Rust data **after** the probe ends. |
| `773bc0ea` simultaneous unfinished opening | Ported (`nostrc-o3q6v`) | The Rust pin preserves the entry while a responder candidate exists. C additionally retires the probe-owned FSP initiator cycle immediately, using the existing release/unbind outputs and leaving the responder candidates, identity, route and clamp in place. No new mesh message or change to the FMP/settle machines. `FipsdProbeCancelXkTest` covers delayed msg3 and peer traffic plus cancellation of a probe-only opening. |
| `5d78e6d5`, `3b864856` route time | Matches on elapsed time for cache, limiters, quorum and lookup | `handlers/lookup.c` uses `hs_now_ms` for pending, backoff, recent entries and limiter; verified cache writes use `hs_now`. `dataplane/reject.c` and `handlers/session.c` use the same monotonic clock for routing signal limits and PathBroken. Core clock fixtures: `FipsCoreLookupTest`, `FipsCoreCoordCacheTest`, `FipsCoreRoutingTest`, `FipsCoreRateLimitTest`. |
| `3b864856` lookup-learned MTU lifetime | P3 `nostrc-tvvyu` | Verified coordinate rows carry a monotonic MTU stamp, but `WritePathMtu` signals the node-wide host limit; it does not install or retire a distinct destination clamp with the route TTL. |
| `d585ec3e` lookup intervals and warning | Ported (`17ce4e225`); backoff/expiry P3 `nostrc-fwwvh` | Origin now uses the configured ladder and transit uses the configured forward interval; shipped ladder is 3/3/3/6 s. `FipsdConfigTest` covers equal/below-margin warning versus final-rung exemption; `FipsdNodeHandlersTest` checks a custom ladder through the live probe budget. Backoff base/max and recent expiry have separate existing defaults in the handler. |
| `d585ec3e` TreeAnnounce warning | Ported (`03cf30144`) | `hs_tree_send_announce` measures the on-wire frame against the effective link MTU after refusal, keeps the announce pending, and warns once per allocated peer record. `FipsdNodeMmpAccountingTest` checks two refusals produce one warning and neither reserves an FMP nonce. No IPv6 edit required for this warning. |
| `d585ec3e` transit routing signals | P3 `nostrc-dzg08` | `dataplane/forwarding.c` and `reject.c` still synthesize a reply for an undeliverable FSP signal and do not count `signal_undeliverable`. |
| `c3b8d69a`, `49ae3ed1` silent parent | Ported with qualified fallback (`nostrc-6d21r`) | `hs_tree_tick` checks authenticated link-frame time against the switch plus heartbeat and maximum report interval, and stamps replacements from `hs_wall_secs`. C chooses the smallest viable unshunned root; a shunned root cannot force ordinary reevaluation back onto a silent link. Recovery from a broken path may use a shunned peer only when no healthy alternative remains. `FipsCoreStpTest` covers no alternative, a wall step, a different root, recovery and later authenticated traffic. |
| `81aa7e67` signing/runtime | C implementation retained | `nostr/events.c` and `traversal.c` already implement the event/seal/wrap contract independently; FRC and deployed capture fixtures in `FipsdNostrEventsTest`. Rust SDK migration is not a C dependency change. |
| `3812720b` advert/inbox authenticity | Verification matches; ingest ordering/refetch/diagnostics P3 `nostrc-md08m` | `nostr/runtime.c` verifies before caching or choosing query candidates; `advert.c` and `inbox.c` also verify before releasing data to callers. Differing check order, forged-only refetch disposition and diagnostic counters are tracked, not claimed equivalent. |
| `86d0ae95`, `dfa474f9` endpoint admission | Literal/name/onion filtering matches; allowed hostname dial P3 `nostrc-7p3kq` | `nostr/advert.c` and `node/peering/peering.c` screen bracket/zone, unusual IPv4 notation, onion v3, mapped/NAT64 and reserved literals (`FipsdNostrEventsTest`). C open-discovery dials only admitted literals: intentionally more conservative until it can use a pinned numeric DNS answer safely. |
| `ef37df26` bounded offers/adverts | Offer session/nonce bounds match; advert limits P3 `nostrc-o8s2v` | Traversal codec bounds both at 128 bytes before admission; `FipsdNostrEventsTest` and `FipsdNostrTraversal_codecs`. Advert parser bounds bytes and lists before storage, but has 16 KiB content and 32/16/8 lists versus upstream 8 KiB and 32/32/32. |
| `6f589db1` offer admission | Startup policy ported (`45a2bd4df`); config reload P3 `nostrc-0hgjo` | `nostr/runtime.c` separates traversal-enabled peers from the advert tracking set and refuses unauthorized signed offers before session reservation. `FipsdNostrRuntimeTest` uses an EOSE barrier and signed relay delivery to verify ordinary configured peer refusal, UDP `nat` acceptance and `via_nostr` acceptance with discovery disabled; open-mode coverage remains. |
| `1730b54a`, `b6ce7187` subscription/sweep | Equivalent shutdown and duplicate-effect protection; startup delay P3 `nostrc-d78re` | `subscribe_main` stops the previous pool before replacement, instead of reusing Rust SDK ids on partial retries. Runtime explicitly closes relays at shutdown; `FipsdNostrRuntimeTest` covers reconnect and dedupe. Startup catch-up is driven by EOSE but lacks the configured post-start delay. |
| `b714c8ac` native pending flow age | Matches | `native/api.c` uses monotonic stamps for flow intake, acceptance and expiry, translating at publication only. `FipsdNativeRegistryTest` checks the exact expiry threshold. |
| `d8b9d647` native admission | Strict JSON matches; field-set and native path MTU P3 `nostrc-eoh6r` | `native/api.c` uses duplicate-key-rejecting JSON parsing; `FipsdNativeProtocolTest` covers command parsing. C has a supported framing extension, but does not refuse all other unknown fields or apply session-path MTU at the source on immediate and held native sends. |
| `a0f3c5e9` session cap | Total cap matches; half-open share/diagnostics P3 `nostrc-i4em0` | `handlers/session.c` funnels native and probe opens through the bounded `fips_session_table_open` (core `FipsCoreSessionTest`); no separate opening budget or corresponding probe/native denial reporting. Probe tree distance already uses JSON null when absent. |
| `0d090467` held IPv6 packets and path MTU | C-lib handoff, P3 `nostrc-3231q` | Do not edit `fipsd/src/ipv6/**` in A-parity. Carry failed established-session host sends behind rediscovery in FIFO order; at release apply the current destination limit and signal Packet Too Big or Destination Unreachable rather than losing packets silently. |
| `bbf9f1e5` persistent identity | Ported with C migration (wave 31, `nostrc-z5fxs`) | `config/key_file.c` resolves the identity from `fips.key` beside the loaded config (`fipsd_config_source`: highest-priority file, else first search path): persistent reads or generates it (0600, `O_EXCL|O_NOFOLLOW`) and writes `fips.pub`; ephemeral starts refuse beside a key (dangling symlink included). A loaded file (each search-path layer) setting `node.identity.nsec` is refused with upstream's migration text; fips-gateway shares the loader. Divergences: fail-closed where upstream warns or degrades — group/other access or a foreign owner refuses the key, and an unwritable generated key refuses the start instead of running ephemeral; a configuration parsed from memory (embedding hosts, in-process tests) keeps `nsec` as the host-supplied identity (upstream `Node::with_identity`). Not ported: legacy `/etc/fips` key fallback for macOS/FreeBSD and the generated-over-previous-pub warning. `FipsdKeyFileTest`; script fixtures provision per-node keys (`fixture_key_config`). |
| `e25e8611`, `5b72f943`, `cc54849d` UDP | Family selection, absent-interface recovery and truncated receive match in scope | `transport/udp/dns.c` asks for socket family (C explicitly uses V6ONLY rather than Rust's potential dual-stack fallback); `udp.c` uses the presence watcher; `connected.c` rejects MSG_TRUNC. Coverage: `FipsdUdpTest` and watcher transition tests `FipsdTransportWatcherTest`; these are not a live DNS64/USB qualification. |
| `9e3f0e30`, `cc54849d` LAN adverts | Ported (wave 31, `nostrc-ai6eh`) | `mdns/mdns.c` advertises the lowest-id bound UDP transport that accepts inbound handshakes, with A/AAAA records only of the families its socket receives (`fipsd_mdns_socket_families`, upstream `AdvertFamilies::of_socket`; `fipsd_udp_only_v6` reads `IPV6_V6ONLY` back). Bound UDP with none accepting browses only (upstream `browse_only`), dialling from the lowest-id binding. UDP bind observers are also signalled on unbind; losing the advertised binding or a change of its families sends goodbyes and withdraws (`fipsd_mdns_responder_set_port(0)`) before the next advert probes, where upstream restarts its runtime. `FipsdMdnsAdvertTest` (outbound-only/refusing before accepting, V6ONLY AAAA-only, turnover both ways, no accepting binding from start and after withdrawal), `FipsdMdnsTest` responder withdrawal. |
| `e6774d9f`, `b542834a`, `1396405e` BLE | Ported (wave 31, `nostrc-5vu81` for `1396405e`) | `transport/ble/ble.c` prunes unverified channels with no completed handshake, and holds the ownership lock across dial reservation and spawn (entry inserted first). `pool.c` keeps a per-address failed-dial book: 1 s doubling to 60 s, a refusal timed from the dial's start and a timeout or failed exchange from its end, a failure after a quiet spell over the cap restarting at 1 s, and a successful dial clearing the address; `connect_async` refuses a dial still backing off (the node's `dial_lost` handles it as a failed connection). The book is bounded at 256 addresses as upstream (expired, then soonest-retry entries evicted); scan probes keep their own retry book. `FipsdBleTest` `dial_backoff`. No hardware claim. |
| `0aab98ca`, `307937c2` Tor control | Ported (wave 31, `nostrc-5xicx`) | `transport/tor/control.c` authenticates a cookie only by SAFECOOKIE (fresh nonce, SERVERHASH verified with `sodium_memcmp` before the HMAC proof is sent; no raw-cookie fallback), refuses CR/LF passwords at init and before building AUTHENTICATE, wipes cookie/proof/command buffers, keeps `control_auth` out of logs and warns once for a password over non-loopback TCP. Replies: 8 KiB lines, 64 KiB per reply (650 events read meanwhile charged), 1024 data lines, one absolute 30 s deadline, NUL/framing refusal, 650+ bodies skipped; any failure retires the connection. `FipsdTorControlTest` (fixture SAFECOOKIE, malformed/oversized/stalled/trickling replies; opt-in real tor 0.4.9.17 offline). C keeps a 10 s connect bound (upstream 30 s). |
| `338bce8a`, `381f1f8d`, `61e94307`, `cf3eade6` gateway | Ported (`nostrc-qhl4n`, `nostrc-gztaj`) | Link timestamp comes from `peer/data.c` to `handlers/provider.c`. `show_mappings` no longer emits `node_addr` (338bce8a). 381f1f8d/cf3eade6: `gateway.conntrack` is an optional section with no defaults, warned per key at start and never serialized; forwards routed out of the TUN (`ip -6 route get`) are warned by name. 61e94307: a present pool route is taken over, in-pool proxy NDP entries are swept at start and cleanup (a cut listing is re-read), and each `.fips` query runs on its own task, 64 at most, `SERVFAIL` at the cap; stop waits for queries in flight and the 1 s abort cancels every upstream socket. The DNS answer waits up to 2 s on the mapping's shared NAT/NDP readiness latch, including after a refused NAT rebuild; NDP changes run up to eight at a time with per-address ordering and subprocess cancellation before the sweep. Tests use injectable NAT and `ip` runners and a held fake upstream. The upstream OpenWrt init-script changes do not have a shipped C OpenWrt init script to patch. |

Lane gates: macOS ASan/UBSan (22 fuzz executables built) and vendored-nsync
TSan each passed 58 focused tests, 11 differential tests and all five selected
interop entries (Python harness fixture plus IPv4/IPv6 UDP in both role orders,
TCP, and mixed line/star/ring/mesh against pinned Rust). Linux arm64 GCC 13.3
Release/Werror built the daemon test target and core tests. The first focused
run passed 57/58; the MTU check left a pending announce ahead of an existing MMP
assertion. Moving the MTU checks after the MMP checks preserved both scenarios;
the affected test then passed, as did all 11 Linux differential tests. This is
lane evidence, not a full-suite, live-relay, long soak, Windows or hardware gate.

### Oracle and perf evidence

- Locked Release Rust 1.94.1: `cargo +1.94.1 build --locked --release -p
  fips-mesh --bin fips --bin fipsctl --example native-echo` from a clean
  detached upstream workspace. Cache:
  `~/.cache/nostrc/fips/6e44e88b7f89cceea36f8c02e9b4d1baa1882801/Darwin-arm64/release/`.
  Both binaries report the clean new revision. The previous cache is kept.
  The native-echo example is still gated off on macOS.
- Two independent non-settle exports agree; no binary sidecars changed. Identity
  carries the old producer explicitly for the retired auth API, and the codec
  manifest documents its old producer. Legacy capture via the relocated
  reviewed patch: 12 traces and 285 sidecars, identical between two captures,
  and identical to old captures after removing only pin metadata. The rehearsal
  exited 1 because the checked-in legacy provenance had not yet been replaced;
  after copying, the generated and checked-in non-settle trees matched.
  `cargo +1.94.1 test --locked --no-default-features`: 5/5; settle export and
  differential evidence at the new pin belong to the sibling settlement lane.
- Perf: unchanged C Release/Werror reference
  `ffca1748e48b87267105189e515619a600a686fd`; Darwin 27.0.0 arm64,
  Apple M4 Max, 14 logical CPUs. Three complete runs, 39 micro workloads,
  three rotated C/C, C/Rust and Rust/Rust loopback pairings per run;
  1,000 iterations, 5 seconds and 1,000 latency samples. Median delivered
  goodput: **633.992 / 640.141 / 1203.732 Mbit/s** respectively. Config,
  C revision, metric set and 10% tolerance are unchanged. All 66 refreshed
  metrics compare with no regressions against their own dataset (aggregation
  check only), and `--check-perf-baseline` passes. Not a candidate or hosted
  comparison. Raw hash:
  `3bdf298ebfffd243d0a3c57e5a7407724c4d00556757e1b927b0653318c66169`.
  Retained in the pin cache at `Darwin-arm64/qualification/perf-baseline/`.
- Mixed native interop with the **real** BSD C client is blocked separately
  from peering: `libfipsnative` sends `params.framing="stream"`, required to
  opt into fipsd's BSD stream backpressure. Rust's strict `ListenParams`
  takes only `local_port` (`d8b9d647`) and returns `EINVAL` before IK or
  topology converge. Against the real new daemon the same test request
  without the extension returns success and passes an fd. This is
  `nostrc-f66sr.13.1`, not evidence of a settlement or codec defect.
  The CI gate is unchanged; it has not been excluded or softened.

### Initial pin-bump qualification

| Local qualification | Result |
| --- | --- |
| macOS ASan/UBSan, `ctest -L fips-diff` | **11 pass**, including legacy captures and the old settle oracle. Only S can qualify settle at the new pin. |
| macOS TSan with instrumented vendored nsync, `ctest -L fips-diff` | **11 pass**, same scope. |
| macOS ASan/UBSan, `ctest -R '^Fips'` | **226 pass / 2 fail / 5 skip**, 185.56 s. |
| macOS TSan with instrumented vendored nsync, `ctest -R '^Fips'` | **225 pass / 2 fail / 5 skip**, 310.05 s. |
| Linux arm64 GCC 13.3 Release, `GO_WARNINGS_AS_ERRORS=ON` | Daemon, diff runners, rekey and MMP targets built; **11** differential and **2** core tests passed. |
| Fuzzer builds, `FIPS_ENABLE_FUZZERS=ON` | **22** linked on macOS Homebrew Clang 23.1.5 + ASan/UBSan, **22** on Linux Clang 18.1.3. This is build evidence, not a fuzz campaign. |
| Static checks | `check-unsequenced-args.py`, `check-errno-after-park.py`, `actionlint`, `git diff --check` passed. Perf preflight refused an old-pin baseline in a disposable copy (exit 2). |

On both final macOS runs, the real pinned Rust daemon passed the UDP v4/v6
(both roles), TCP smoke and both saturated rekey cases, Rust fipsctl/control,
Tor (both dial directions), and advert-over-Tor tests. Mixed topology failed
in **line**, before the first edge, at `rust2-receiver`; the star/ring/mesh
cases in that run did not execute. The opt-in soak independently failed at
ring startup (`rust1-receiver`), before the ten-minute soak. Both reported
`listen: Invalid argument` for the native contract described above. No
lifecycle attribution is made for those failures. Nym was skipped without
the operator-started fixture, and four privileged TUN/IPv6/Ethernet/BPF tests
were skipped. Windows, BlueZ hardware and hosted CI were not run. An earlier,
superseded system-nsync TSan run was manually stopped in its live Tor C-dial
wait; the final instrumented-nsync run completed both Tor tests.

Reproduction (from the absolute nostrc worktree; `UPSTREAM` is a disposable
clean upstream checkout, `S` the worktree-local scratch directory):

```bash
ROOT=/absolute/nostrc-worktree
S="$ROOT/build-pin-bump"
UPSTREAM="$S/upstream"
NEW=6e44e88b7f89cceea36f8c02e9b4d1baa1882801
OLD=64f5b4d482cfe14abad108ffc2d92128f7658311
"$ROOT/scripts/fips-upstream-diff.sh" -C "$UPSTREAM" "$OLD" "$NEW"
"$ROOT/scripts/fips-upstream-bump.sh" -C "$UPSTREAM" "$NEW" --non-settle --keep
"$ROOT/scripts/fips-upstream-bump.sh" --check-perf-baseline
CARGO_TARGET_DIR="$S/vector-target" cargo +1.94.1 test \
  --manifest-path "$ROOT/tools/fips-vectors/Cargo.toml" --locked --no-default-features -j4

# Shared settings, in addition to per-build sanitizer/Release flags.
opts=(-DGO_WARNINGS_AS_ERRORS=ON -DBUILD_FIPS=ON -DBUILD_APPS=OFF
      -DBUILD_RELAYD=OFF -DBUILD_LIBHANAMI=OFF -DBUILD_LIBMARMOT=OFF
      -DBUILD_MARMOT_GOBJECT=OFF -DBUILD_NOSTR_GOBJECT=OFF -DBUILD_NOSTR_GTK=OFF
      -DSIGNET_ENABLE=OFF -DWITH_NOSTRDB=OFF -DLIBNOSTR_WITH_NOSTRDB=OFF)
export CC=/opt/homebrew/opt/llvm/bin/clang CXX=/opt/homebrew/opt/llvm/bin/clang++
export ASAN_OPTIONS=detect_leaks=0:strict_string_checks=1:halt_on_error=1
export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 TSAN_OPTIONS=halt_on_error=1
for mode in asan-final tsan-final; do
  if [[ "$mode" == asan-final ]]; then
    san=(-DGO_ENABLE_ASAN=ON -DGO_ENABLE_UBSAN=ON -DFIPS_ENABLE_FUZZERS=ON)
  else
    san=(-DGO_ENABLE_TSAN=ON -DNOSTR_USE_SYSTEM_NSYNC=OFF)
  fi
  cmake -S "$ROOT" -B "$S/$mode" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
    "${opts[@]}" "${san[@]}" -DFIPSD_TOR_BINARY=/opt/homebrew/bin/tor \
    -DFIPSD_ENABLE_INTEROP_SOAK=ON
  ninja -C "$S/$mode" -t targets all |
    awk -F: '$2 ~ /C_EXECUTABLE_LINKER/ && $1 ~ /^(libfips-core\/(tests|fuzz)|fipsd\/fuzz)\// { print $1 }' |
    xargs cmake --build "$S/$mode" -j 7 --target fipsd_tests
  ctest --test-dir "$S/$mode" -L fips-diff --output-on-failure
  ctest --test-dir "$S/$mode" -R '^Fips' -j 4 --output-on-failure
done
# Linux VM (inside ~/w27-pin with src a copy of ROOT; under the build lock):
CC=gcc cmake -S src -B gcc-release -G Ninja -DCMAKE_BUILD_TYPE=Release "${opts[@]}"
cmake --build gcc-release -j4 --target fipsd fips_diff fips_diff_settle fips_core_rekey_test fips_core_mmp_test
ctest --test-dir gcc-release -L fips-diff --output-on-failure
ctest --test-dir gcc-release -R '^FipsCore(Rekey|Mmp)Test$' --output-on-failure
CC=clang cmake -S src -B fuzz -G Ninja -DCMAKE_BUILD_TYPE=Debug "${opts[@]}" -DFIPS_ENABLE_FUZZERS=ON
ninja -C fuzz -t targets all |
  awk -F: '$2 ~ /C_EXECUTABLE_LINKER/ && $1 ~ /^(libfips-core|fipsd)\/fuzz\// { print $1 }' |
  xargs cmake --build fuzz -j4 --target
```

Build/test logs are retained beside the daemon in
`Darwin-arm64/qualification/pin-tests/`. The outstanding parity/qualification
work is tracked in `nostrc-f66sr.13.1`–`.3`, `nostrc-f12v2.8` and
`nostrc-qtpj9`, not marked as a green gate.

### MMP send accounting (`nostrc-f66sr.13.2`)

The host bounds a ReceiverReport by the current send epoch's next nonce,
not its lifetime packet or byte totals. Stale and overclaim reports do not
replace the baseline used for loss, ETX, Bloom or STP. Authenticated
deliveries carry their epoch and counter; a draining epoch does not update
the current epoch's receiver.

A local send refusal after nonce reservation is recorded on the dispatcher.
Worker sends reuse their existing completion and each UDP datagram's result
(including partial batches). Locally originated session frames carry their
session reservation into the outer link send, so its failure can charge
both layers independently. Already-retired epochs do not affect current
metrics. Pre-reservation refusal and inbound kernel drops are not unsent
frames. The bounded ledger holds up to 4,096 counters per MMP state, as in
Rust; late or excess entries increment `show_mmp.unsent_frames` but are not
subtracted retroactively. Rekey clears the ledger, not the lifetime total.
Bloom continues to commit its own delivery tracking only on successful
transport completion; a failed send remains pending. STP tracks submitted
announcements and marks its own failed nonce before the next check.

No oracle vector regeneration: the differential MMP cases exercise the
unchanged report encodings. The pinned Rust generator revision is unchanged.
Version decision: **libfips-core 0.1.0 Unreleased** (host API and layout),
**fipsd 0.1.1** (parity fix and additive metric, folded into the pending
patch); no new tag.

### Native framing follow-up (`nostrc-f66sr.13.1`)

The mixed/soak blocker above is fixed at `a64d78624`. The Rust pin has no
native framing negotiation. Its per-connection command loop returns a
descriptor-free `EINVAL` for the unknown parameter before dispatch and
continues reading. On BSD, libfipsnative still asks for fipsd's stream
framing first. Only that precise refusal for the command in flight lets
the library issue the same command once without the extension, on the
same setup socket. Generic errors, descriptor-bearing refusals and a
second refusal are not retried. Tests cover connect/listen serialization,
fallback identity, no broad retry, real bidirectional C-client datagrams
and replies on both daemons, and existing fipsd lossless burst behaviour.

| Local follow-up gate | ASan/UBSan | TSan (vendored instrumented nsync) |
| --- | --- | --- |
| Full `^Fips` selection | 227 pass / 0 fail / 5 skip | 227 pass / 0 fail / 5 skip |
| `fips-diff` | 11 pass | 11 pass |
| Mixed UDP topologies | Line, star, ring, full mesh passed | Same |
| Opt-in ten-minute mixed ring | 5,382 observations; stable root/links, monotonic counters, two parent optimizations | 5,301 observations; same invariants |
| Native both directions | C client on either daemon successfully connects, listens and exchanges datagrams/replies; UDP v4/v6, both initiator roles | Same |

The five skips are live Nym and four privileged TUN/IPv6/Ethernet/BPF
tests. Settlement's differential row still covers the older oracle until
S's changes land; none of this claims hosted CI, Windows or hardware
qualification. On Linux arm64, GCC 13.3 Release/Werror built the native
tests; seqpacket and burst passed. Real IPv4 interop also passed both
initiator roles with upstream's unmodified Rust `native-echo` on fipsd,
plus the new C-client exchanges. The macOS upstream example remains
platform-gated; its absence there is not a Rust-client pass.

Use the macOS setup above with scratch `$ROOT/build-native-framing`,
mode directories `asan` and `tsan`, no fuzzer targets, and build `-j5`.
Both builds configured Tor and `-DFIPSD_ENABLE_INTEROP_SOAK=ON`; TSan used
`-DNOSTR_USE_SYSTEM_NSYNC=OFF`. Commands (with sanitizer options as above):

```bash
for mode in asan tsan; do
  ctest --test-dir "$ROOT/build-native-framing/$mode" -R '^Fips' -j 4 --output-on-failure
  ctest --test-dir "$ROOT/build-native-framing/$mode" -L fips-diff --output-on-failure
done
# Under ~/w27-pin in the Linux VM; configure GCC Release/Werror as above.
cmake --build gcc -j4 --target fipsd_native_seqpacket_test fipsd_native_burst_test
ctest --test-dir gcc -R '^FipsdNative(Seqpacket|Burst)Test$' --output-on-failure
# From the clean Rust checkout, with CARGO_TARGET_DIR set to the VM's rust-target:
cargo +1.94.1 build --locked --release -p fips-mesh --bin fips --example native-echo -j3
# Configure the existing GCC build with FIPSD_UDP_INTEROP_RUST_BINARY and
# FIPSD_UDP_INTEROP_RUST_ECHO pointing to the resulting Release artifacts.
cmake --build gcc -j4 --target fipsd fipsd_test_tmpdir_run fipsd_native_client_tool
ctest --test-dir gcc -R '^FipsdInteropUdpTest$' -V
```

Raw evidence: `Darwin-arm64/qualification/native-framing/` in the same
pin cache. No hosted workflow was triggered. `nostrc-f66sr.13.2` remains
filed: MMP accounting needs the host's send counter and epoch-attributed
failure notifications in Q's node handlers, not a standalone core edit.

### Per-commit ledger

**W** changes a peer-facing encoder or cryptographic construction, whether or
not existing fixtures change. **B** changes admission, timing, operator or
embedder contracts, or which traffic is sent/acted on without a new encoding.
**I** is source moves, tests, docs, build-only changes, or behaviour-preserving
implementation/performance changes. A merge carrying external changes is
classified by the change it brings, not counted as a second independent wire
change. This inventory is the exact reachable old..new range, not just the
first-parent log. Totals: **1 W / 96 B / 112 I**.

<details>
<summary>All 209 upstream commits (old to new)</summary>

| Commit | Class | Upstream subject |
| --- | --- | --- |
| `e25e8611` | B | Resolve a UDP peer's hostname in the socket's own address family |
| `4acde33a` | I | Name the packages a local CI guard needs on Debian, Fedora and Arch, and check fips.nft without an interactive sudo |
| `79fd298f` | B | List the peer's session index beside ours in the peer listing |
| `d9fff3d3` | B | Hold a redialed TCP link as the peer's dial once it adopts the rekey answer |
| `e7a99c2f` | I | Judge each chaos edge from both ends, and make edges dialed from both ends cross |
| `9f8803a0` | I | Show the edge agreement assertion red under a break in local CI |
| `f075a009` | I | Note the peer's session index and the redialed TCP link's direction in the changelog |
| `0aab98ca` | B | Read Tor control replies as bytes, with a size cap and a deadline, so a malformed or silent control port fails the transport instead of the daemon |
| `307937c2` | B | Authenticate to the Tor control port without exposing the cookie, refuse a password with a line break, and keep the auth setting out of errors |
| `c234254e` | B | Make fipsctl and fipstop refuse a control socket run by another account, keep root off /tmp and XDG socket paths, and strip terminal escapes from daemon replies |
| `800c5b32` | B | Warn when the daemon or gateway runs as root without --config and reads a config from the user config directory, HOME or the working directory |
| `ef37df26` | B | Refuse Nostr traversal offers and adverts that carry oversized strings or lists before anything is cached |
| `2128a04b` | B | Stop the WireGuard example from publishing a root ssh server, and drop the empty root password from the test and example images |
| `850ee1a7` | B | Seed the NixOS module's config and hosts files without following anything planted in their group-writable directories |
| `c3b8d69a` | B | Drop a new spanning-tree parent that has sent nothing within a heartbeat and a report interval of the switch, and keep it out of parent candidacy until it is heard from |
| `a34731dd` | I | Add the changelog entries for the security and routing fixes |
| `3b1216fe` | B | Merge maint into master |
| `49ae3ed1` | B | Stamp the declaration after dropping a silent parent from the node wall clock |
| `f18ff252` | I | Rewrap a paragraph in the config tests README |
| `ff7e4a9c` | I | Put the settlement table's handshake classification behind a flow trait |
| `ab84c919` | B | Let a shell that times its own handshakes use the legs and table parts |
| `93f3c639` | B | Give a three-message handshake flow the table operations it needs |
| `67c4c60e` | I | Build the settlement table's hold of an answer only where tests can reach it |
| `dcf278a3` | B | Keep the held link when a redial is proven on it from another transport |
| `f3b38b07` | I | Retire the real-node explorer's check against the reference model |
| `8339b5f0` | I | Pin start 9's node defects and bring the real-node explorer up to date |
| `82e5fb47` | I | Walk start 26 on real nodes in a world with UDP and TCP side by side |
| `1e145ab7` | I | Run the real-node walks at tier 2, never on GitHub |
| `773bc0ea` | B | Leave an established session a probe opened to the idle timeout |
| `9b1edfac` | I | Add the changelog entry for the probe's session cleanup |
| `965edf4a` | I | Move the Nostr protocol decisions into a machine module behind a fence |
| `172c0a3a` | I | Route Nostr relay calls through one adapter and pin what the shell reads |
| `81aa7e67` | W | Move the Nostr client to nostr 0.45.7 and nostr-sdk 0.45.6 |
| `4cb87489` | I | Name the real blockers of the OpenWrt MIPS builds |
| `e9799de5` | I | Move the advert assembly and ingest checks into the Nostr machine |
| `dacb4c6a` | B | Run the Nostr advert half in one task that owns the machine |
| `1730b54a` | B | Retry a Nostr subscription under its first ids and close relays at shutdown |
| `20070900` | I | Move the Nostr traversal's pure parts into the machine module |
| `212c5c38` | I | Give the node's Nostr traversal calls the shape the engine will serve |
| `37f999e2` | B | Run the Nostr traversal half in the machine |
| `77304691` | I | Keep Nostr's types out of the node's link hand-over and discovery reconciler |
| `3812720b` | B | Check the signatures of peer adverts and inbox relay lists in the node |
| `86d0ae95` | B | Restrict the endpoints a node accepts in a peer's Nostr advert |
| `fecab183` | I | Note the Nostr client, engine and advert check changes in the changelog |
| `39a63fa1` | B | Merge maint into master |
| `890a7074` | I | Correct the mesh-layer design's account of link rekey messages |
| `ccb93555` | I | Remove the tree-announce carry-over that never ran on promotion |
| `905eb452` | B | Keep a heard peering against a restart handshake until link-dead |
| `e6774d9f` | B | Close BLE channels that never carry a handshake |
| `945beff0` | I | Add the changelog entries for the restart replay and BLE channel fixes |
| `3dc441f6` | I | Run fips-core's rekey explorers with the slow suites |
| `983ef66f` | I | Retire fips-core's settlement explorers and the slow-explorers feature |
| `14a7081d` | I | Merge maint into master |
| `77832af0` | I | Freeze the clock in two rekey tests that run past timed lengths |
| `7e6de9f2` | I | Show the settlement audit's one-sided and fresh-heartbeat checks fire |
| `e03f00c8` | I | Correct the harness's line references and markers, and describe stated cells |
| `75a4e9d4` | I | Drop the dial's unused first-resend deadline parameter |
| `fbb944e3` | I | Say which peers the rekey floors serve and when an off-link msg1 is a rekey |
| `5a0dc289` | B | Settle crossed redials by the dial tie-break at the leg's first frame |
| `90290d09` | I | Document fipsctl's exit code 2 for usage errors |
| `1b4dcd68` | B | Let a peer's fresh rekey replace a responder pending it never adopted |
| `51fb3902` | B | Hold a restart beside the live peering until its first frame authenticates |
| `6177c90c` | B | Clear a peer's traversal cooldown when its traversal to this node succeeds |
| `b6ce7187` | B | Measure the Nostr startup sweep's delay on the monotonic clock |
| `9835d281` | I | Add the changelog entries for the crossed redial, stray rekey pending, restart replay and Nostr fixes |
| `61e4a482` | I | Merge branch 'maint' into merge/maint-into-batch |
| `e972bd31` | B | Keep the OpenWrt upgrade marker out of /tmp |
| `f597a253` | I | Changelog: the OpenWrt upgrade marker fix |
| `0d2b74fc` | I | Merge maint into master |
| `be229a33` | I | Correct the SIMD paths named in the CipherState doc comment |
| `d4d25c9f` | B | Bound control socket reads at the request cap, and cut fipstop hex fields on a character |
| `46b5cbe8` | B | Size fipstop's Bloom seq column for random-origin sequences |
| `068d1ab6` | I | CI key handling and build-input pins |
| `eae02577` | I | Record the v0.5.4 control socket and fipstop fixes in the changelog |
| `b3680b1f` | B | Merge maint into master |
| `be8d3d2c` | I | Give every directory a README and check that each one has it |
| `f77bc492` | I | Correct stale comments and docs that describe past states of the code |
| `85a8d6c2` | I | Give test harness and example nodes their identity from key files |
| `bbf9f1e5` | B | Keep the node's identity only in its key file |
| `af1c243f` | B | Stop reading anything under \etc\fips on Windows |
| `92bd44ff` | B | Read only root's own system config in a root start without --config |
| `f4dcb27a` | I | Define each config default once and test it against an empty parse |
| `6f589db1` | B | Answer Nostr traversal offers only from configured peers unless open |
| `40076903` | B | Give each core type one public home and guide embedders through v0.6.0 |
| `38738e5f` | I | Record the v0.6.0 removals and tightenings in the changelog |
| `1645e2ba` | I | Freeze the explorer world's clock on every transport |
| `0f3e21ac` | B | Keep fipstop's selection on its entry and fit its columns to real counters |
| `b253a2b1` | B | RPM: leave a failed mirror out of every repository, and close budget gaps |
| `b4d6c57c` | I | build.rs: watch the checkout's git metadata when git cannot name HEAD |
| `28dccc1f` | I | Examples: pin and fix the Nostr relay builds, bind strfry to loopback |
| `2393e37e` | B | Export the host clock and its instant from the library |
| `5d78e6d5` | B | Measure the coordinate cache, routing-error limits and PathBroken quorum on the monotonic clock |
| `3b864856` | B | Measure lookups and the path MTUs they learn on the monotonic clock |
| `b714c8ac` | B | Expire pending native flows on the monotonic clock |
| `a84a8b64` | B | Fix fipstop's MMP field joins, narrow-terminal clipping, Gateway detail and LQI width |
| `e06ebd16` | I | Record the v0.6.0 master fixes in the changelog |
| `5f48a58c` | I | Give the FreeBSD package VM 10 GiB so the test build is not killed |
| `0757fa97` | I | Merge maint into master |
| `10af336f` | I | Age route clock test stamps by advancing the clock, not by stepping back |
| `66649792` | B | Count a -1 ms RTT sample from timestamp truncation as sub-millisecond |
| `b5daadcf` | I | Record the sub-millisecond probe verdict fix in the changelog |
| `4c148396` | B | Merge the sub-millisecond RTT sample fix into master |
| `9e3f0e30` | B | Advertise over mDNS only the address families the UDP socket receives |
| `994fe219` | I | Move the fips-mesh and fips-core crates under crates/ |
| `b0270aa7` | I | Make the top-level manifest a virtual workspace over crates/ |
| `832aca08` | I | Require Facts to be Sync so the rx loop stays Send |
| `ca9fb41d` | B | Merge the mDNS advert family fix into master |
| `381f1f8d` | B | Warn about gateway forwards into the mesh and the dead conntrack keys |
| `61e94307` | B | Fix gateway leftovers after a crash and DNS answers that stall or race |
| `d585ec3e` | B | Fix TreeAnnounce size warnings, signal replies and lookup retries |
| `cc54849d` | B | Advertise an accepting UDP binding over mDNS and drop truncated receives |
| `a0f3c5e9` | B | Hold native and probe sessions to the cap and publish null distances |
| `a3615284` | B | Guard the Noise replay window and explicit-counter decrypts |
| `b4da918b` | B | Delete the OpenWrt gateway LAN prefix on a disable straight after a stop |
| `2e2a68c0` | I | Add the gateway, lookup, UDP, API, Noise and OpenWrt fixes to CHANGELOG |
| `9d7473b2` | B | Merge the gateway, lookup, UDP, local API, Noise and OpenWrt fixes into master |
| `a5a272e8` | B | Keep MMP receiver-report accounting to frames that were sent |
| `0d090467` | B | Hold host packets whose session send fails and bound them by the path |
| `d8b9d647` | B | Bound native datagrams by path MTU and refuse malformed local requests |
| `338bce8a` | B | Fix link creation time, gateway mappings and counters in control output |
| `e0b13d9e` | B | Count non-v1 bloom size classes as non_v1 and remove unused bloom state |
| `cf3eade6` | B | Remove the gateway.conntrack settings |
| `e88308f0` | I | Flag split paths, macro-built mods and extern blocks in the Nostr machine guard |
| `dfa474f9` | B | Dial an open-discovery advert's host name only at a routable address |
| `5b72f943` | B | Wait for a UDP instance's interface instead of failing it at start |
| `e585b5a4` | I | Add the MMP, held-packet, local API, control output, gateway, Nostr dial and UDP interface fixes to CHANGELOG |
| `1396405e` | B | Back off BLE node dials to an address that keeps failing |
| `b542834a` | B | Keep a BLE dial from ending before its connecting entry is inserted |
| `2a382330` | I | Add the BLE dial backoff and stuck-dial fixes to CHANGELOG |
| `f5b6bbdc` | B | Merge the BLE dial backoff and stuck-dial fixes from maint |
| `c79689ff` | I | Write the gateway tests' ip stand-ins from a child process |
| `d86f886d` | I | Merge the gateway event test fix from maint |
| `e4e40ce3` | I | nextest: run settle and path_control in a serial group of their own |
| `70b8e7ec` | I | mutations: run the lane's tests several at a time |
| `24f0b983` | I | ci-local: run the package suites beside the lab suites in stage 3 |
| `26641a9b` | I | ci-local: split stage 3 into six lanes and a build lane |
| `06975bc8` | I | Move the macOS BLE unit tests into their own files |
| `1fccc233` | I | Bound and test image pulls |
| `bf66ee6f` | I | Add recipes and pins for the RPM suite's images |
| `bec0ade8` | I | Run the RPM suite's scenarios offline from the pinned runtime images |
| `f137d582` | I | Package RPMs in the pinned tools image and retire the network budget |
| `839973de` | I | Collect a job bash's wait -n dropped instead of aborting the mutation pool |
| `74315a15` | I | Build the redial and legacy-dialer test pairs from two identities in the wanted order |
| `b63116d2` | I | Count the five images the RPM install suite pulls |
| `804c352b` | I | Run fmt and the node-context guard among the guards |
| `85008a17` | I | Build the workspace with the profiler only at tier 2 and above |
| `07e2fb43` | I | Add a helper for build stage steps that run beside each other |
| `a3716432` | I | Run the workspace clippy passes and the core fences in pairs |
| `1c044fb5` | I | Build the package beside the build stage lints |
| `819719ae` | I | Tighten the OpenWrt init scenarios' prefix wait check |
| `16be19bd` | B | Stop writing the dhcp route6 section the gateway pool never used |
| `b8a954d7` | I | Pin how the gateway config reads boolean spellings |
| `0d13b206` | B | Read the gateway's fips.yaml values the way the daemon does |
| `1160ee1d` | B | Remove an older package's gateway prefix from network.lan |
| `202a47a2` | B | Keep the withdrawn gateway prefix routed so stale addresses fail at once |
| `c53d5d8d` | I | Note the OpenWrt gateway prefix fixes in the changelog |
| `a6d4d069` | B | Bound the native-api flow hold and the GitHub CI chaos step for a stalled host |
| `0ffb0dff` | I | Keep the TCP heartbeat-only link test from failing on a stalled host |
| `e6413488` | B | Correct where a DNS reply routed back to the node ends up |
| `da17304f` | B | Narrow fips-core's identity and noise surface |
| `df79fcd2` | B | Narrow fips-core's cache, time, transport, utils, node and faults surface |
| `841dee8b` | B | Narrow fips-core's proto primitives, bloom and rate limit surface |
| `a24076f9` | B | Narrow fips-core's FMP and FSP surface |
| `67e9c180` | B | Narrow fips-core's lookup, MMP, probe and path surface |
| `754bf73c` | B | Narrow fips-core's rekey, routing, settlement and spanning-tree surface |
| `ff3a8935` | I | State fips-core's two tiers of public items and record the narrowing |
| `1aa8ef15` | I | Shut down socket halves before dropping them in close tests |
| `7302618f` | B | Merge maint into master: shut socket halves down in the native close tests |
| `a53c6ce6` | B | Give up on a peer without auto_reconnect after max_retries |
| `d59122aa` | B | Merge maint into master: give up on a peer without auto_reconnect after max_retries |
| `3131092c` | I | Test that the stale-connection sweep's retry counts a failed dial round |
| `d923f3de` | I | Correct the retry docs on wrappers, the connected guard and round size |
| `4e167867` | I | Make closed-port tests independent of sibling tests' child processes |
| `d24bd061` | I | Merge the closed-port test fix from maint |
| `561ca4dd` | B | Make fips-core publishable on crates.io with fips-mesh |
| `e58f8fa3` | I | Check and publish both crates from the Crate workflow |
| `c4a8daae` | B | Prepare the changelog, release notes and README for 0.5.4 |
| `de0fd3be` | I | Complete the configuration and security references |
| `7cfe6bb8` | I | Add the multipath path messages to the wire formats reference |
| `de34dd54` | I | Add a v0.6 upgrade guide and a package reference for operators |
| `b4e423d3` | I | Complete the CLI, control socket and native API references |
| `32a04811` | I | Add a roaming tutorial and how-tos for multipath and interface binding |
| `a7ff1113` | I | Bring the design docs up to date for one link per peer and multipath |
| `439f01dc` | I | Extend the Bluetooth and reachability how-tos and index the new ones |
| `f106944b` | I | Update the front page, getting started and embedder guide for v0.6.0 |
| `6508ad6c` | I | Describe building and installing the fips-mesh crate |
| `9053abae` | I | Correct the stated reason for refusing static pfSense aarch64 builds |
| `fad8e3bf` | I | Correct stale comments left after the peering and lifecycle rework |
| `a82f46bb` | I | Merge maint into master |
| `bfbc1c4b` | I | Add the redial-loop rule to the settlement reference model |
| `96546e2a` | B | Detect a redial swap loop, disconnect the peer and refuse its connections |
| `10f1f62d` | B | Show and clear redial-loop bars from the control socket and fipsctl |
| `900c2d75` | I | Fix the redial-loop doc link and a mutation line no break can hold |
| `90a3a67a` | B | Sign every release asset with the project's release key |
| `3a2519f6` | B | Merge maint into master |
| `ccf2198b` | B | Let a slow standby learn its round trip and come back in time |
| `5acbe047` | B | Report in show_status when the node last published its state |
| `01d942b6` | I | Add the alternating-transport trigger to the redial-loop rule of the settlement reference model |
| `a1ad22cd` | B | Bar a peer whose redials keep alternating between transports |
| `0b1f3ea8` | I | Derive the rekey peer address once per bond, not on every frame |
| `de8e7cd6` | I | Take steady-state frames through both rekey machines without per-frame overhead |
| `62a10e76` | I | Do less per-packet work in the IPv6 adapter's delivery and send paths |
| `11080622` | I | Give the test image a fips group with a fixed gid |
| `5d53ea9f` | B | Bump mdns-sd to 0.22 so LAN mDNS survives a network change on macOS |
| `c16be1f8` | I | Qualify the BLE-only Duration use in the timeout handler |
| `b2fbad2e` | B | End a node's local sockets with its receive loop |
| `b27c38c9` | I | Keep the control socket stop test and reference true now sockets end with the loop |
| `abad2f1b` | B | Merge maint into master |
| `6e44e88b` | I | Gate two Linux-only test imports so clippy passes on macOS |

</details>

## 2026-11-21 pin-bump triage (`nostrc-f66sr.11`)

Candidate: `64f5b4d482cfe14abad108ffc2d92128f7658311`, committed
2026-11-20 19:36:55 UTC, package `0.6.0-dev`, nearest release ancestor `v0.5.3`.
Compared committed trees in the read-only reference repository, then built a
separate clean detached clone. Delta: **75 commits, 380 files**. Categories:
**wire-affecting** changes an encoding/cryptographic transcript; **behaviour-only**
changes admission, state, traffic policy or a host-visible API without changing
those encodings; **internal-only** has no external semantics.

### Complete changed watch set

`fips-upstream-diff.sh` exits **1** (review required): **3 changed / 24 unchanged**.

| Changed watched path | Classification | Evidence and disposition |
| --- | --- | --- |
| `CHANGELOG.md` | behaviour-only (mixed internal/performance notes) | Multipath now defaults on; fresh off-link redials are answered/staged until proof, quiet-link and crossed TCP dials settle differently; 8-refused-read IK rekey cap; new decrypt-queue counter; smaller worker queues; FreeBSD restart fix. No codec change. See runtime triage below. |
| `docs/reference/configuration.md` | behaviour-only | `node.path.enabled` default false -> true. Existing message formats/capability negotiation unchanged; a default upstream node now emits/answers path probes. C daemon still defaults off: deliberate transitional divergence, tracked below. |
| `docs/reference/control-socket.md` | behaviour-only | `show_metrics.dataplane` gains `decrypt_queue_full` (the runtime also gains `redial_unopened`); JSON command/envelope unchanged. C host metric/lifecycle adoption remains follow-up. |

All **24 unchanged** watched paths: `core/src/noise/{mod,cipher}.rs`,
`core/src/proto/{coord,framing,link}.rs`; each `wire.rs` and `tests/wire.rs`
under `proto/{bloom,fmp,fsp,lookup,mmp,path,routing,stp}`; and
`docs/reference/{native-api,nostr-events,wire-formats}.md`. No changed watched
path is wire-affecting. This watch set does not cover every state-machine rule;
the full delta was reviewed as follows.

### Runtime delta outside the watch set

| Upstream area | Classification | C disposition |
| --- | --- | --- |
| `proto/rekey/{cycle,machine,params,profile,reason}`, `fmp/rekey/ik`, `fsp/rekey/xk` (5ecedddb) | behaviour-only/security | Ported `reads=8`, per-attempt saturating refused-read count and `ReplyUnread`. Only IK profiles opt in; after 8 refused reads off-link msg2 is rejected **before** profile/DH read, while on-link genuine replies always remain admissible. FSP/first-dial reads unchanged. Node passes actual transport/address/path attribution and counts unread replies as `handshake.off_link`. Test counters prove unread replies never call the crypto profile, budget reset/saturation, session exemption and genuine completion; production-node test covers metric exposure and alternate-address refusal. |
| `proto/rekey` redial decisions (0fd52228) | behaviour-only/handshake admission | Core now accepts `heard`, emits `RedialRequested` without recording/tearing down, and records the ephemeral only on explicit `note_redial` after host arming. Core tests cover young/mature heard peers, repeated unarmed request, explicit record and replay refusal. **Not wired into fipsd**: existing host omits `heard` and retains its former replacement/admission flow until settlement adoption. |
| `proto/fmp/{core,mod,silent,state}` deletions/moves; `proto/settle/**`; `src/node/{settle,handlers,lifecycle}`, deleted `src/peer/machine.rs` | behaviour-only architecture with internal ownership changes | Upstream decides every handshake/removal and connection-use rule through `Node.core`. D2 ports settlement core separately. C keeps existing FMP establish/resend/silent APIs and peer machine until host cutover; deleting them at pin bump would break current callers. New host epic `nostrc-qtpj9` with ordered children `.1`–`.6` is blocked on `nostrc-f12v2.7` (and requires full table/gates/join beyond D2's initial params/links/legs subset). No node rewiring performed here. |
| `proto/path/{capable,live,machine,mod,set}` | internal-only diagnostic/API metadata | Ported sent timeout `wait` and optional state-output timeout, preserved even when a verdict is deferred or later RTTs change. No scheduling, probe bytes or state thresholds change. Rust test-only `deactivate` is not a missing C production feature (C tests can set its caller-owned set directly). |
| `utils/onlink::read_suspect` | behaviour-only diagnostic | Ported: a failed system read, or considered addresses with no survivors, is suspect. Discarded /0 entries beside usable prefixes no longer warn (macOS VPN case). Failed read with zero considered addresses now warns. |
| `rekey/hooks`, `faults`, private `testutil`, legacy models/tests | internal-only/test | Backdate failures now panic rather than silently leave a test's clock unchanged; new mutation/explorer guards. Exporter's deterministic entropy/clock/key adapters unchanged. Legacy model algorithms unchanged (added test hooks only); bridge rebased for `Arrival.heard` and IK `Arrived.on_link`, preserving all 12 release-model cases. |
| node receive tick/time helpers, identity-cache debug guard; decrypt queue/registration representation | internal-only/performance, plus behaviour-only overload limit | Clock access centralized; registration moved out of queue slots; decrypt queue 32768 -> 16384; `decrypt_queue_full`/`redial_unopened` metrics. Not a wire change; host dataplane outside D1 ownership. |
| config/control/CLI | behaviour-only | Multipath default-on (56166e93), metrics above, `fipsctl path pin` warning when requested pin is not enforced (adc46736). Control command framing unchanged. These host changes are explicitly not claimed by the C core pin. |
| native API | internal-only/test | No `src/native/**` or native reference change; integration flow-report hold teardown changed only in tests. Rust daemon and client module support macOS through SOCK_DGRAM; only the optional `native-echo` example still has a stale Linux/FreeBSD-only gate. macOS harness native flows remain testable; no reference-example echo is claimed. |
| macOS interface medium/Ethernet and FreeBSD rc restart | behaviour-only/platform | Correct Apple ifmediareq layout, avoid receiving own Ethernet frames, warn only when no prefix usable; wait for pidfiles on stop. No codec change. Platform host ports are outside this D1 core bump. |
| remaining CI, packaging, chaos, test clock/backdate, docs | internal-only/test/build | No additional encoding/transcript/native protocol changes found. No inferred wire parity from these tests. |

After the host cutover, nostrc-qtpj9.14 retires the C port of the upstream
`proto/fmp/core.rs` establish, resend/timeout and promotion decisions,
`proto/fmp/state.rs` pending-connection bookkeeping, and
`proto/fmp/silent.rs` refusal/backoff decisions. The corresponding behaviors
now live under `proto/settle` and are covered by its model/gates/table tests
and vectors. FMP framing, ingress, setup digests, shared backoff and rekey stay
intact, including the inbound decision type consumed by the rekey adapter;
the FMP protocol and legacy-rekey differential fixtures exercise
those live surfaces, not the old pending-leg APIs. The crossing-dial helper
remains for the host integration test, and the silent-session initializer
and storage remain for the host's current startup call; frozen settlement
parameters still verify the shared silent/replay limits.
This public API removal advances unreleased libfips-core to **0.2.0**.

### Regenerated oracle and compatibility limits

Rehearsal command (old baseline still in place):

```sh
ROOT=/Users/bizarro/Documents/Projects/nostrc-wt/w26-pin
"$ROOT/scripts/fips-upstream-diff.sh" -C /tmp/fipsup.wFB4/fips 64f5b4d482cf
"$ROOT/scripts/fips-upstream-bump.sh" -C /tmp/fipsup.wFB4/fips 64f5b4d482cf --keep
```

Wrapper exit **1**, not an operational error: watch changes and provenance differ.
Both ordinary exports and both legacy captures were byte-identical to each other.
Regenerated **all eight families**: entropy, identity, codec, noise, proto, rekey,
nostr, rekey-legacy (12 traces, V050/V051, V052, V053; both protocols/roles).
**All 408 binary sidecars are unchanged**. Across 19 JSON documents only pin
provenance changes, plus `reads: 8` appended to the 13 rekey/legacy
`params_debug` strings. No action, state, message, ciphertext, error, seed, or
case was removed or changed. The C differential config formatter now checks the
new field; it was not relaxed. Original Nostr capture provenance and historical
upstream analysis notes retain their original pins intentionally.

The exporter scaffolding change is **only the pin constant/dependency lock**;
no family module/dispatch restructuring collides with D2's new `settle` family.
The new per-kind rekey scratch ownership/wipe audit is addendum R-2 in
`docs/reviews/libfips-core-noise-audit-2026-11-15.md`; the stale
`hs_outputs_clear` comment is corrected (`nostrc-u19cz.5/.6`).

Version decision: libfips-core remains **0.1.0 Unreleased**; fipsd remains
**0.1.1 Unreleased** (the manifest already advances it past released 0.1.0).
No published release/tag is rewritten. Consistent with the initial-core-port
decisions, the core input/config/output layout additions and path expiry
API extension are MINOR-class within that unreleased initial port. Source callers
of `fips_path_liveness_expire` now pass the optional final `wait` output pointer
(`NULL` discards diagnostic metadata); this is a source-signature change, not a
claim of binary ABI compatibility. The read cap and
scratch performance correction are security/PATCH-class. Test exporter/fixtures
and CI alone require no component release or tag. No libgo/libfipsnative change.

Verification receipts below distinguish the default host TSan lane from an
additional core-library-instrumented run. The normal CMake lane opts the shipped
`fips_core` archive out of TSan, while rekey/differential test executables also
compile core source directly with instrumentation. The extra qualification
removes the archive opt-out through a local CMake overlay; no shipped build
policy or sanitizer suppression was changed. Vector parity is not a claim of
settlement-host behavioural parity.

### Local qualification receipts (macOS arm64)

All following results use the **new pin**, not the old daemon. Clean Rust build:

```bash
ROOT=/Users/bizarro/Documents/Projects/nostrc-wt/w26-pin
# Task-owned clean detached source clone; removed after qualification.
UPSTREAM=/tmp/w26-pin-upstream
CARGO_TARGET_DIR="$ROOT/build-pin-bump/rust-target" cargo +1.94.1 build \
  --manifest-path "$UPSTREAM/Cargo.toml" --locked --release \
  --bin fips --bin fipsctl --example native-echo
"$ROOT/build-pin-bump/rust-target/release/fips" --version
# fips 0.6.0-dev (rev 64f5b4d482), target aarch64-apple-darwin; NOT dirty
```

C builds use Ninja, Debug, `GO_WARNINGS_AS_ERRORS=ON`, `BUILD_FIPS=ON`,
`BUILD_APPS=OFF`, `BUILD_RELAYD=OFF`, `BUILD_LIBHANAMI=OFF`,
`BUILD_LIBMARMOT=OFF`, `BUILD_MARMOT_GOBJECT=OFF`, `BUILD_NOSTR_GOBJECT=OFF`,
`BUILD_NOSTR_GTK=OFF`, `SIGNET_ENABLE=OFF`, `WITH_NOSTRDB=OFF`,
`LIBNOSTR_WITH_NOSTRDB=OFF`. ASan sets `GO_ENABLE_ASAN=ON` and
`GO_ENABLE_UBSAN=ON`; TSan sets `GO_ENABLE_TSAN=ON` in a separate build.
Both `FIPSD_UDP_INTEROP_RUST_BINARY` **and** `FIPSD_TCP_INTEROP_RUST_BINARY`
point to the clean `rust-target/release/fips` above;
`FIPSD_FIPSCTL_EXECUTABLE` points to its sibling `fipsctl`.
`FIPSD_UDP_INTEROP_RUST_ECHO` is empty on macOS for the example-gate reason above.
The Fips target closure is built with `--parallel 4`; retained
`rust-target/qualification/fips-targets.txt` records its executable targets,
with `fipsd_native_client_tool` and `fips-ble-agent` additionally built.
No unrelated NIP suite is part of these receipts.

Exact final test invocations:

```bash
ASAN_OPTIONS=detect_leaks=0:strict_string_checks=1:halt_on_error=1 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
ctest --test-dir "$ROOT/build-pin-bump/asan" -R '^Fips' --parallel 2 --output-on-failure
ASAN_OPTIONS=detect_leaks=0:strict_string_checks=1:halt_on_error=1 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
ctest --test-dir "$ROOT/build-pin-bump/asan" -L fips-diff -V
TSAN_OPTIONS=halt_on_error=1 \
ctest --test-dir "$ROOT/build-pin-bump/tsan" -R '^Fips' --parallel 2 --output-on-failure
TSAN_OPTIONS=halt_on_error=1 \
ctest --test-dir "$ROOT/build-pin-bump/tsan" -L fips-diff -V
TSAN_OPTIONS=halt_on_error=1 \
ctest --test-dir "$ROOT/build-pin-bump/tsan-core" -R '^(FipsCore|FipsDiff|FipsProtoSweep)' --output-on-failure
TSAN_OPTIONS=halt_on_error=1 \
ctest --test-dir "$ROOT/build-pin-bump/tsan-core" -L fips-diff -V
```

The `tsan-core` build additionally sets `CMAKE_EXPORT_COMPILE_COMMANDS=ON` and
`CMAKE_PROJECT_INCLUDE` to the retained `qualification/instrument-core.cmake`.
That deferred qualification-only overlay removes `-fno-sanitize=thread` from
`fips_core`'s target options (appending a duplicate `-fsanitize=thread` would be
CMake-de-duplicated). Checked compiler commands confirm both the archive and
the directly-compiled test sources are instrumented. Its closure explicitly
builds `fips_core_host_test` **and** `fips_core_skeleton_test`.

| Check | Actual result |
| --- | --- |
| ASan/UBSan `^Fips` | **219 passed, 0 failed, 6 skipped, 1 disabled**; 403.72 s |
| TSan `^Fips` | **219 passed, 0 failed, 6 skipped, 1 disabled**; 464.58 s |
| `fips-diff` in ASan, normal TSan, archive-instrumented TSan | **10/10 passed in each**, no skipped family |
| Archive-instrumented TSan core/diff/sweep | **49/49 passed**, 0 skipped; 52.16 s |
| Shared rekey scenario binary | **95 scenarios passed** (including the new cap/redial tests) |
| Rust exporter `cargo +1.94.1 test --locked` | **5 integration tests passed**, 0 ignored; real CLI deterministic and matches new fixtures |
| Rust `cargo +1.94.1 fmt --check`; `clippy --locked --all-targets -- -D warnings` | passed |
| `python3 scripts/test-selection-operational.py` | **486 passed**; refreshed only six fips-ci workflow hash bindings and the interop coverage-gap description, not coverage/profile assertions |
| `check-unsequenced-args.py --root "$ROOT" --self-test`; `check-errno-after-park.py --root "$ROOT" --self-test`; `actionlint "$ROOT/.github/workflows/fips-ci.yml"`; `git -C "$ROOT" diff --check` | passed |

The six skipped tests in each full lane are `FipsdTunPrivilegedSmokeTest`,
`FipsdIpv6PrivilegedSmokeTest`, `FipsdEthernetPrivilegedSmokeTest`,
`FipsdEthernetBpfSmokeTest`, `FipsdTorInteropTest`, and
`FipsdAdvertTorInteropTest` (unavailable privilege/platform/Tor routes).
`FipsdInteropSoakTest` remains intentionally disabled. These are **not** passing
runs. No requested UDP/TCP/multi-node/fipsctl interop test skipped.
Initial fixture-pin/config assertions were updated to the reviewed new pin and
`reads` field, not loosened. Initial TSan build-closure Not Runs (missing BLE
agent / isolated core skeleton) were fixed by building their prerequisites,
then rerunning the complete affected selection. No sanitizer finding was hidden.

| New-pin interop | ASan/UBSan | TSan |
| --- | --- | --- |
| UDP IPv4, both initiator roles (`FipsdInteropUdpTest`) | pass | pass |
| UDP IPv6, both initiator roles (`FipsdInteropUdpV6Test`) | pass | pass |
| TCP (`FipsdTcpInteropTest`) | pass | pass |
| Saturated TCP rekey, C smaller / Rust smaller | both pass | both pass |
| Multi-node (`FipsdInteropMultiTest`, all topologies) | pass | pass |
| Rust fipsctl -> C control / C fipsctl -> Rust (`FipsdControlInteropTest`, `FipsdFipsctlInteropTest`) | both pass | both pass |
| Native data paths (C libfipsnative, Python -> Rust native API, overlay roundtrips) and C native suite | pass | pass |
| Optional Rust reference-client-on-C echo example | unavailable: stale example platform gate | unavailable: same |

No peer/handshake interoperability failure was observed in this matrix against
`64f5b4d4`. That does **not** prove unimplemented redial/settlement-host scenarios
match; those remain `nostrc-qtpj9` and `.1`–`.6`. The stale native example gate is
`nostrc-f66sr.12`; neither its source gate nor daemon/protocol behaviour was
patched to manufacture a pass. Linux CI is configured to run that example;
**no hosted CI or Linux VM execution is claimed** by this local result.

Task-owned C build directories, rehearsal/export Cargo trees, capture scratch and
`/tmp/w26-pin-upstream` are removed after qualification. The clean pinned Rust
binaries and raw receipts were initially retained under
`$ROOT/build-pin-bump/rust-target/{release,qualification}`. The follow-up below
moves that bundle outside the worktree; the commands above remain historical
receipts of the original qualification. No VM directory or
container was created. The read-only reference/user checkouts and sibling-owned
source areas were not edited. Local commit only; no push or merge.
**Tracker-hook exception:** the first local commit's existing pre-commit hook
exported shared Beads data to the main checkout's `.beads/issues.jsonl`.
That automatic export was not staged here or reverted (it may contain sibling
tracker updates). The final message/receipt amendment disables hooks for that
one invocation to prevent repeating the cross-checkout export; all required
static checks were run explicitly. No main-checkout source was edited.

## Durable local Rust interop oracle

The accepted daemon, `fipsctl`, optional example and raw qualification receipts
now live outside any Git worktree at:

```text
/Users/bizarro/.cache/nostrc/fips/64f5b4d482cfe14abad108ffc2d92128f7658311/Darwin-arm64/
  release/fips
  release/fipsctl
  release/examples/native-echo
  qualification/
```

The convention is `${XDG_CACHE_HOME:-$HOME/.cache}/nostrc/fips/<full-pin>/`
`<CMAKE_HOST_SYSTEM_NAME>-<CMAKE_HOST_SYSTEM_PROCESSOR>/`. On this host those
platform values are `Darwin-arm64`. This is a **user-owned local cache**, not
an installed daemon, source checkout or shipped artifact. Keep older pins;
there is no mutable `latest` pointer and no fallback to a different pin.
The previous builds `/tmp/fips-rust-target-harness` and
`/tmp/fips-rust-target-perffix` still report `6aa80504ba` and were left intact.
Those old scratch builds had no automatic CMake discovery convention.

A fresh CMake build uses `fipsd/tests/PinnedRustInterop.cmake` to discover
`release/fips` for both `FIPSD_UDP_INTEROP_RUST_BINARY` and
`FIPSD_TCP_INTEROP_RUST_BINARY`, and `release/fipsctl` for
`FIPSD_FIPSCTL_EXECUTABLE`. Cache-discovered programs must report the clean
current revision in `--version`; wrong, dirty or non-executable cached programs
fail configuration visibly. Missing programs leave the optional tests unconfigured
and explicitly skipped, not falsely passing. Precedence is **explicit CMake
value (including empty) > corresponding environment variable (including empty)
> current-pin/platform cache > empty**. An explicit `FIPSD_UPSTREAM_CONTROL_DIR`
keeps the legacy `fipsctl` source-build route unless its executable is also
explicitly selected. Existing CMake cache values are retained;
use a fresh build directory after changing the upstream pin.
`FIPSD_UDP_INTEROP_RUST_ECHO` is auto-discovered only on Linux because of the
known stale example gate on macOS (`nostrc-f66sr.12`). This does not disable
native API data-path coverage on macOS.

Build a future accepted pin directly into its own durable directory, using a
clean disposable source checkout at exactly `NEW` (not the user's checkout):

```bash
NEW=<full-accepted-40-character-pin>
SOURCE=/absolute/task-owned/clean-pinned-fips
RUST_TARGET="${XDG_CACHE_HOME:-$HOME/.cache}/nostrc/fips/$NEW/$(uname -s)-$(uname -m)"
CARGO_TARGET_DIR="$RUST_TARGET" cargo +1.94.1 build \
  --manifest-path "$SOURCE/Cargo.toml" --locked --release --bin fips --bin fipsctl
# Optional on Linux: also build --example native-echo from the same clean pin.
# Configure a fresh nostrc C build with the normal BUILD_* switches, but no
# FIPSD_*RUST* or FIPSD_FIPSCTL_EXECUTABLE options/env overrides are required.
```

Follow-up verification used a genuinely fresh external build directory,
`/tmp/w26-pin-default-interop.LrOoAf`, with all four Rust/fipsctl environment
variables unset and no corresponding CMake overrides. Its cache and nine
registered interop/harness command lines point to the durable new-pin bundle.
ASan/UBSan `ctest -R '^(FipsdPinnedRustDiscoveryTest|FipsdControlInteropTest|FipsdTcpInteropTest|FipsdInteropUdpTest)$'`
passed **4/4, zero skipped** (117.96 s); the discovery contract test contains
**nine passing cases**. This is fresh default-discovery/control/TCP/UDP-v4
proof, not a rerun of the entire original qualification matrix above. The old
binaries' SHA-256 hashes were checked unchanged after relocation. Raw follow-up
receipts join the original bundle in `qualification/pin-followup/`.

Do not remove these accepted-pin binary bundles when removing task worktrees.
Source clones, C builds and candidate/rehearsal targets remain disposable.
Version decision: discovery, its contract tests and CI wiring are test-only;
no shipped component version, release tag or runtime default is changed.

## Wire and host-interface invariants

Treat the pinned source and its `docs/reference/` corpus as the oracle. In
particular, reproduce these bytes and semantics, not merely equivalent APIs:

- **Noise patterns:** `Noise_IK_secp256k1_ChaChaPoly_SHA256` for FMP link setup;
  `Noise_XK_secp256k1_ChaChaPoly_SHA256` for FSP end-to-end sessions.
- **DH:** SHA-256 of the **32-byte x-coordinate** of the secp256k1 ECDH shared
  point; discard y/parity. Do not use libsecp256k1's default ECDH hash. A custom
  x-copy callback followed by SHA-256 matches `core/src/noise/handshake.rs`.
- **IK msg1:** 33-byte compressed ephemeral public key, then 49-byte encrypted
  static key (33 + 16-byte tag), then 24-byte encrypted startup epoch
  (8 + 16-byte tag): **106 bytes total**, excluding outer framing. Constants
  in `core/src/noise/mod.rs` and the FMP codec must agree.
- **Replay/counters/rekey:** preserve replay-window behavior, counters, K-bit
  epochs and session indices. Use `core/src/proto/rekey/README.md`,
  `docs/reference/wire-formats.md` and the deployed-0.5.x models under
  `core/src/proto/rekey/tests/legacy` as compatibility evidence. Zeroize secrets
  and preserve authenticated-failure behavior as well as successful output.
- **Nostr kinds:** **37195** is the parameterized-replaceable overlay advert
  (`d=fips-overlay-v1`, NIP-40 expiration, JSON `OverlayAdvert` with
  `endpoints`, `signalRelays`, `stunServers`); **21059** is ephemeral traversal
  signalling (`TraversalOffer`/`TraversalAnswer`, NIP-44 encryption inside a
  NIP-59 gift wrap); **10050** is the NIP-17 inbox relay list. The same
  secp256k1 key is the FIPS identity and the Nostr identity. Follow
  `docs/reference/nostr-events.md`. Kind 21059 is the ephemeral gift wrap
  that NIP-59 section 4 defines, shared with other applications, not a kind
  of FIPS's own; do not send signalling in the stored kind 1059.
- **Addressing:** `fd || SHA-256(xonly_pubkey)[0..15]` gives the 16-byte IPv6
  address in `fd00::/8`; `.fips` names resolve through the daemon's DNS.
  **IPv6 overhead is 77 bytes** (`FIPS_IPV6_OVERHEAD`): 110-byte base
  DataPacket overhead minus 33 bytes saved by compressing the IPv6 header
  from 40 to 7 bytes. This is the pinned constant's accounting, not every
  packet's size; explicit coordinates and outer transport headers add bytes.
- **Control socket:** line-delimited JSON on a Unix socket. Default path order
  from `docs/reference/control-socket.md` is:
  1. `/run/fips/control.sock` if `/run/fips` exists;
  2. on macOS/FreeBSD, `/var/run/fips/control.sock` if its private directory
     exists (a privileged macOS daemon selects it even before that directory
     exists and creates it at bind time);
  3. `$XDG_RUNTIME_DIR/fips/control.sock` when available;
  4. `/tmp/fips-control.sock` as fallback.
  Explicit `node.control.socket_path` and client `-s PATH` override defaults.
  Windows uses loopback TCP `127.0.0.1:21210` instead. Do not confuse this with
  the separate native datagram API (`docs/reference/native-api.md`), whose
  Unix `SOCK_SEQPACKET` setup passes a datagram FD with `SCM_RIGHTS`.

## Module ownership map at the pin

Paths below are **planned C homes**, not claims of an implemented port. A
Rust directory row covers every nested module, including inline tests; test
behavior becomes differential fixtures/simulations rather than a literal Rust
source translation. Explicit test-only rows have no shipped runtime role.

Counts reproduce assessment section 2.2: physical Rust lines after its path-based
exclusions, not statement counts (inline test blocks can remain). Shared totals
are printed as **shares**, not invented per-module measurements; do not add
those shares together. Modules omitted from the assessment's table are marked
**not itemized**, rather than silently omitted from this inventory.

### Sans-IO core (`crates/fips-core/src/*` → `libfips-core/src/`)

| Rust module(s) at pin | Assessment non-test LoC | Planned C home(s) | Owning bead epic/task |
|---|---:|---|---|
| `crates/fips-core/src/proto/path/**` | 6,783 | `libfips-core/src/proto/path/{wire,set,params,rules,candidate,capable,select,live,machine}.c`, matching public headers | `nostrc-f12v2.6`: bounded PathSet, codecs and runtime-gated Bundle; daemon integration and simulator vector export remain separate |
| `crates/fips-core/src/proto/rekey/**` | 6,575 | `libfips-core/src/proto/rekey/…` + `include/fips/proto/rekey/…` (shared machine/params/profile hooks implemented; [API and ownership](src/proto/rekey/README.md), [test mapping](tests/REKEY.md); twelve legacy-model compatibility traces captured/replayed) | `nostrc-f12v2.1` shared core; `nostrc-f12v2.3` legacy; `nostrc-f66sr` verification |
| `crates/fips-core/src/proto/settle/**` | 5,493 | `libfips-core/src/proto/settle/…` (upstream wired into the node; C sans-IO port: `nostrc-f12v2.7`, host wiring deferred) | `nostrc-f12v2` A4 |
| `crates/fips-core/src/proto/mmp/**` | 4,160 | `libfips-core/src/proto/mmp/…` | `nostrc-f12v2` A4 |
| `crates/fips-core/src/proto/fmp/**` | 2,186 | `libfips-core/src/proto/fmp/…` | `nostrc-82g9n` A3; real IK/XK profiles and bounded session binding implemented: `nostrc-f12v2.2` A4 |
| `crates/fips-core/src/proto/lookup/**` | 1,752 | `libfips-core/src/proto/lookup/…` | `nostrc-82g9n` A3 |
| `crates/fips-core/src/proto/stp/**` | 1,574 | `libfips-core/src/proto/stp/…` | `nostrc-82g9n` A3 |
| `crates/fips-core/src/proto/probe/**` | 1,220 | `libfips-core/src/proto/probe/{core,state}.c`, `include/fips/proto/probe/{mod,core,state,limits}.h` | `nostrc-f12v2.5`: 30 upstream tests ported; no wire codec/differential family; host owns job registry |
| `crates/fips-core/src/proto/fsp/**` | 1,461 | `libfips-core/src/proto/fsp/…` | `nostrc-82g9n` A3; real IK/XK profiles and bounded session binding implemented: `nostrc-f12v2.2` A4 |
| `crates/fips-core/src/proto/probe/**` | 1,220 | `libfips-core/src/proto/probe/…` | `nostrc-f12v2` A4 |
| `crates/fips-core/src/proto/bloom/**` | 1,162 | `libfips-core/src/proto/bloom/…` | `nostrc-82g9n` A3 |
| `crates/fips-core/src/proto/routing/**` | 969 | `libfips-core/src/proto/routing/…` | `nostrc-82g9n` A3 |
| `crates/fips-core/src/proto/{codec,error,math}.rs` | share of 1,105 (`proto/*.rs`) | `libfips-core/src/proto/{codec,error,math}.c` | `nostrc-u50yr` A1 primitives |
| `crates/fips-core/src/proto/{coord,link,framing,rate_limit}.rs` | share of 1,105 | `libfips-core/src/proto/{coord,link,framing,rate_limit}.c` | `nostrc-82g9n` A3 |
| `crates/fips-core/src/proto/mod.rs` | share of 1,105 | `libfips-core/src/proto/…` (module/API glue) | `nostrc-s50dj` foundations |
| `crates/fips-core/src/noise/**` | 2,322 | `libfips-core/src/noise/…` | `nostrc-pwo3h` A2 Noise |
| `crates/fips-core/src/identity/**` | share of ≈4,600 | `libfips-core/src/identity/…` | `nostrc-u50yr` A1 |
| `crates/fips-core/src/entropy.rs` | share of ≈4,600 | `libfips-core/src/entropy/…` | `nostrc-u50yr` A1 |
| `crates/fips-core/src/time/**` | share of ≈4,600 | `libfips-core/src/time/…` | `nostrc-u50yr` A1 |
| `crates/fips-core/src/utils/**` | share of ≈4,600 | `libfips-core/src/utils/…` | `nostrc-u50yr` A1 |
| `crates/fips-core/src/cache/**` | share of ≈4,600 | `libfips-core/src/cache/…` | `nostrc-82g9n` A3 |
| `crates/fips-core/src/node/**` | share of ≈4,600 | `libfips-core/src/node/…` (rate limits/stats, not host I/O) | `nostrc-82g9n` A3 |
| `crates/fips-core/src/transport/**` | share of ≈4,600 | `libfips-core/src/transport/…` (types/on-link prefixes only) | `nostrc-u50yr` A1; host use: `nostrc-gfi8h` B2 |
| `crates/fips-core/src/lib.rs` | not itemized | `libfips-core/src/core/…` (library assembly) | `nostrc-s50dj` foundations |
| `crates/fips-core/src/{faults.rs,testutil.rs,tests/**,proto/tests/**}` | excluded test-only support | `libfips-core/src/test_support/…` (test builds only) | `nostrc-f66sr` verification |

Assessment totals: `proto` ≈34,400; whole core ≈41,400 non-test / 128,298 total.
Directory-level test exclusions also apply inside all rows above.

### Host (`crates/fips/src/*` → `fipsd/src/`)

| Rust module(s) at pin | Assessment non-test LoC | Planned C home(s) | Owning bead epic/task |
|---|---:|---|---|
| `crates/fips/src/node/**` | 50,186 | `fipsd/src/node/…` (lifecycle, handlers, dataplane, workers, snapshots) | `nostrc-9keoz` B1 host |
| `crates/fips/src/transport/**` | 45,991 | `fipsd/src/transport/…` (UDP/TCP, Tor/SOCKS5, Nym, Ethernet, BLE and shared adapters) | `nostrc-gfi8h` B2 transports |
| `crates/fips/src/bin/**` | 13,616 | `fipsd/src/bin/…` (`fips`, `fipsctl`, gateway CLI, `fipstop`) | daemon: `nostrc-9keoz` B1; tools: `nostrc-iq1n9` B5; gateway: `nostrc-9nxwk` B4 |
| `crates/fips/src/ipv6tun/**` | 12,014 | `fipsd/src/ipv6tun/…` | `nostrc-9nxwk` B4 upper layers |
| `crates/fips/src/gateway/**` | 11,129 | `fipsd/src/gateway/…` (optional separate parity work) | `nostrc-9nxwk` B4 |
| `crates/fips/src/config/**` | 10,386 | `fipsd/src/config/…` | `nostrc-9keoz` B1 |
| `crates/fips/src/native/**` | 8,708 | `fipsd/src/native/…` | `nostrc-9nxwk` B4 |
| `crates/fips/src/nostr/**` | 6,554 | `fipsd/src/nostr/…` | `nostrc-8hvs6` B3 Nostr |
| `crates/fips/src/control/**` | 6,119 | `fipsd/src/control/…` | `nostrc-9keoz` B1 |
| `crates/fips/src/peer/**` | 5,996 | `fipsd/src/peer/…` | `nostrc-9keoz` B1 |
| `crates/fips/src/instr/**` | 1,629 | `fipsd/src/instr/…` (optional profiler) | `nostrc-iq1n9` B5 tools |
| `crates/fips/src/utils/**` | share of ≈3,900 | `fipsd/src/utils/…` | `nostrc-9keoz` B1 |
| `crates/fips/src/mdns/**` | share of ≈3,900 | `fipsd/src/mdns/…` | `nostrc-gfi8h` B2 |
| `crates/fips/src/time/**` | share of ≈3,900 | `fipsd/src/time/…` (host clock adapter) | `nostrc-9keoz` B1 |
| `crates/fips/src/dnsmsg.rs`, `crates/fips/src/hosts.rs` | share of ≈3,900 | `fipsd/src/dns/dnsmsg.c`, `fipsd/src/hosts/…` | `nostrc-9nxwk` B4 |
| `crates/fips/src/cache.rs`, `crates/fips/src/noise.rs` | share of ≈3,900 | `fipsd/src/{cache,noise}/…` (core adapters/re-exports, not duplicate engines) | `nostrc-9keoz` B1 |
| `crates/fips/src/identity/**` | not itemized | `fipsd/src/identity/…` (core adapter) | `nostrc-9keoz` B1 |
| `crates/fips/src/perf_profile.rs` | not itemized | `fipsd/src/perf_profile/…` | `nostrc-iq1n9` B5 |
| `crates/fips/src/version.rs`, `crates/fips/src/lib.rs` | not itemized | `fipsd/src/version/…`, `fipsd/src/host/…` (host assembly) | `nostrc-s50dj` foundations; `nostrc-9keoz` B1 |
| `crates/fips/src/{testutil.rs,packaging_tests.rs}` | excluded test-only support | `fipsd/src/test_support/…` (test builds only) | `nostrc-f66sr` verification |

Root total: ≈176,800 non-test / 306,157 total. Within `transport`, the assessment
breaks out BLE 16,837; UDP 6,281; Ethernet 5,623; TCP 4,918; Tor 4,149; Nym 1,652;
SOCKS5 1,343; shared ≈5,200. These are included in 45,991, not extra work counts.
Verification `nostrc-f66sr` owns the cross-cutting differential/interop gates for
all rows, even where only the implementation epic is shown.

## Pin-bump procedure

### Executable rehearsal (no baseline edits)

Use a fresh network clone, not an assumed-current local developer checkout.
Requirements are Git/HTTPS, Python 3.11+, Rustup and the crate's pinned Rust
1.94.1 toolchain with rustfmt/clippy; see the exporter README for installation.
Set `ROOT` to the **absolute nostrc worktree**, and keep all scratch beneath it:

```sh
ROOT=/absolute/nostrc-worktree
mkdir -p "$ROOT/build-pin-bump"
git -C "$ROOT" clone --filter=blob:none https://github.com/jmcorgan/fips "$ROOT/build-pin-bump/upstream"
# For a previously created disposable clone instead: git -C "$ROOT/build-pin-bump/upstream" fetch origin --tags
NEW=$(git -C "$ROOT/build-pin-bump/upstream" rev-parse origin/master)
git -C "$ROOT/build-pin-bump/upstream" log -1 --format='%H %cI %s' "$NEW"
git -C "$ROOT/build-pin-bump/upstream" tag --sort=-creatordate
"$ROOT/scripts/fips-upstream-bump.sh" -C "$ROOT/build-pin-bump/upstream" "$NEW" --keep
```

Save the full wrapper output. It chains the watch diff, scratch-crate candidate
rev/PIN/lock update, two ordinary exports, two legacy captures, and fixture
comparison. It never commits, updates issues, or rewrites source fixtures.
Exit 0 = byte-identical; 1 = watched/fixture changes requiring review;
2 = operational failure, **not** a pass. `--keep` prints its unique scratch path;
without it scratch is removed automatically. Repeated runs use isolated paths.
Pass `--non-settle` only for split qualification: it omits the settle export
and comparison, not the legacy rekey family, and does not qualify settlement.
If the candidate changes the exporter-facing API or dependency versions, adapt
the exporter and review the dependency resolution as part of the rehearsal.
For a changed candidate, first prepare the reviewed patch below, then add
`--legacy-patch "$ROOT/tools/fips-vectors/upstream-patches/$NEW-legacy-rekey-export.patch"`.
No automatic fuzzy patch application or silent compatibility-case removal.

**Legacy patch rebase:** clone the disposable source once more into a directory
under `build-pin-bump`, detach at `NEW`, then `git apply --check --unidiff-zero`
and `git apply --unidiff-zero` the old patch there. If the check fails, port its
three test-only changes against the candidate models (new `capture.rs`, sibling
module declaration, FMP initiate visibility), resolving changed APIs explicitly.
Review the actual candidate legacy models and `testutil.rs`, update the bridge's
`const PIN` to the full `NEW`, and retain the MIT notice. Use
`git add -N crates/fips-core/src/proto/rekey/tests/legacy/capture.rs` in that disposable clone
so the new file is included, then save
`git diff --no-ext-diff --unified=0 -- crates/fips-core/src/proto/rekey/tests/legacy`
to the candidate-named patch in this crate. Check/apply the saved patch to a
second clean candidate clone before capture. The capture script now accepts
`SOURCE OUTPUT NEW PATCH`, so testing a candidate no longer requires prematurely
editing Cargo.toml or the baseline pin. Same-pin runs reuse the existing patch
unchanged. Review/rebase is an intentional human gate, not an automated claim.

For the unchanged-pin dry run, configure and replay without replacing fixtures:

```sh
git -C "$ROOT" submodule update --init --depth 1 third_party/nostrdb
cmake -S "$ROOT" -B "$ROOT/build-pin-bump/asan" -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DGO_WARNINGS_AS_ERRORS=ON \
  -DGO_ENABLE_ASAN=ON -DGO_ENABLE_UBSAN=ON -DBUILD_FIPS=ON \
  -DBUILD_APPS=OFF -DBUILD_RELAYD=OFF -DBUILD_LIBHANAMI=OFF \
  -DBUILD_LIBMARMOT=OFF -DBUILD_MARMOT_GOBJECT=OFF \
  -DBUILD_NOSTR_GOBJECT=OFF -DBUILD_NOSTR_GTK=OFF -DSIGNET_ENABLE=OFF \
  -DWITH_NOSTRDB=OFF -DLIBNOSTR_WITH_NOSTRDB=OFF
cmake --build "$ROOT/build-pin-bump/asan" --target fips_diff
# macOS (Linux supports detect_leaks=1):
export ASAN_OPTIONS=detect_leaks=0:strict_string_checks=1:halt_on_error=1
export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1
ctest --test-dir "$ROOT/build-pin-bump/asan" -R '^FipsDiff|FipsProtoSweep' -V
# Set VECTORS to the wrapper's printed Generated vector root, not the source fixtures.
for family in entropy identity codec noise proto rekey rekey-legacy; do
  "$ROOT/build-pin-bump/asan/libfips-core/tests/diff/fips_diff" "$family" "$VECTORS" || exit 1
done
```

A different candidate's provenance must match the C loader's compiled pin. Build
an isolated **source copy** with only its test baseline set to NEW to replay it;
never relax the loader or overwrite the real baseline to make a candidate pass.
Run Cargo fmt/clippy/test from the original crate (or with explicit `+1.94.1`),
and review candidate API/schema changes in scratch before baseline acceptance.
Delete the reported scratch path, disposable clones, Cargo targets (including
`tools/fips-vectors/target`, where integration tests create scratch), and C build
when finished; `git -C "$ROOT" submodule deinit -f --all` removes initialized
submodule work files. Never prune unrelated worktrees/caches.


1. **Choose and resolve a candidate.** Record its full commit, date, package
   version, release-tag ancestry and reason for selection. Keep the Rust checkout
   read-only; compare committed trees, not its working files.
2. **Run the watch-set diff before changing the pin:**
   ```sh
   /path/to/nostrc/scripts/fips-upstream-diff.sh -C /path/to/fips <candidate>
   # Or compare two explicit baselines:
   /path/to/nostrc/scripts/fips-upstream-diff.sh -C /path/to/fips <old> <candidate>
   ```
   One revision reads the old commit from this file's `Pinned commit:` line.
   Exit **0** means no watched path changed; **1** means review is required;
   **2** means invalid usage/repository/revision. Save the per-file status,
   CHANGELOG hunk and generated checklist. A CHANGELOG-only edit also requires
   review. The watch set is a tripwire, not proof that changes elsewhere cannot
   affect wire behavior; inspect the full upstream delta too.
3. **Regenerate oracle fixtures with `tools/fips-vectors`.** See
   [`tools/fips-vectors/README.md`](../tools/fips-vectors/README.md) for invocation
   and gaps; regenerate with both old and candidate trees recorded in fixture
   provenance. Regenerate every
   checklist family. A wire-formats change requires the full protocol sweep;
   retain rekey legacy-0.5.x cases, malformed/authentication-failure inputs,
   replay cases, and host golden snapshots rather than overwriting history
   without comparison. Exported vectors alone do not prove the differential/interop
   gates.
   For legacy rekey, review/rebase
   `tools/fips-vectors/upstream-patches/<full-rev>-legacy-rekey-export.patch`
   onto this exact candidate pin; retain the actual upstream models and rename
   the patch/update its PIN. Run `tools/fips-vectors/scripts/capture-legacy-rekey.sh`
   with the read-only source repository and a fresh output directory under the
   nostrc worktree. It applies only to a disposable copy, runs the ignored
   `slow-tests,test-hooks` export twice, and requires identical JSON/sidecars
   before collecting. Compare the old/new matrix (currently 12 traces: FMP/FSP,
   both initiators, V050=0.5.0/0.5.1, V052, V053). Update the C loader's required
   matrix on a deliberate model-structure change, never silently drop a case.
   Run `FipsDiffRekeyLegacy` and its integrity negatives at the candidate pin;
   remove copied upstream/target/build directories after verification.
4. **Run differential sweep and interop.** Preserve/build the accepted Rust
   daemon and `fipsctl` in the pin/platform-qualified user cache described above,
   not a task worktree or an old pin's target directory. Configure a fresh C
   build so the current-pin cache defaults are selected. Run the differential sweep:
   `ctest -R '^FipsDiff' -V` in the build directory (see `tests/diff/README.md`).
   Review checked/skipped counts; an all-SKIP family is not parity. Run all
   affected C/Rust comparisons under ASan/UBSan, then two-node C ↔ pinned-candidate Rust UDP interop covering
   FMP IK, FSP XK and at least one rekey cycle. Include the legacy rekey models.
   Do not advance to another transport on vector-only evidence. Record actual
   passes, failures, skips and unavailable environments separately.
5. **Refresh the performance baseline for the accepted Rust pin.** Follow
   [`fipsd/docs/perf.md`](../fipsd/docs/perf.md#refreshing-for-a-new-rust-pin):
   rebuild the unchanged `fipsd/tests/perf_baseline.json` **`reference_commit`**
   with the current test-only workloads, then measure it with the new pinned
   Release Rust daemon (at least three complete runs). Refresh `rust_commit`,
   all absolute metrics and actual machine/build metadata together. Keep the C
   reference, workload, metric set and 10% tolerance unchanged; never relabel old
   Rust numbers or baseline away candidate C regressions. Retain raw evidence.
   After the pin files/JSON agree, run
   `scripts/fips-upstream-bump.sh --check-perf-baseline` and the comparer tests.
   The non-mutating rehearsal checks the **current** accepted performance pin
   and prints this required acceptance step for a different candidate; it does
   not mutate the baseline. Hosted CI must still build and measure candidate
   and immutable reference on the same runner with the same new Rust daemon;
   a local refresh is not hosted qualification.
6. **Update this file and make the VERSION_MANIFEST decision together.** Change
   the machine-readable pin, date/version/rationale, invariant notes and module
   map as needed. Assess `libfips-core` and `fipsd` public API, wire, CLI,
   configuration and storage impacts under `VERSION_MANIFEST.md`; update the
   owning authoritative versions for a bump, or record the explicit no-bump
   rationale. A pin-only documentation change is not itself a shipped feature.
7. **File a child task under `nostrc-f66sr.6`** for the candidate's tracking and
   differential/interop evidence. Link the diff/checklist, fixture provenance,
   compatibility decision, version decision and any remaining work. The
   orchestrator owns issue-status changes; do not silently move the baseline
   past failing or unavailable gates.

## First executed rehearsal — 2026-11-15 (`nostrc-f66sr.6`)

Fresh HTTPS clone of the real upstream: **NEW =
`6aa80504baa0fa312b392009eea0e3e59fb6fe4c`**, commit date
**2026-11-14 03:01:39 UTC**, package **0.6.0-dev**. Newest tag by creation
(and newest stable version) is **v0.5.3**, targeting
`f4a5b4a8e61e340e6be7551608109a5c399f8353` (2026-10-16 18:30:51 UTC).
Master is **0 commits beyond the baseline**, **493 commits beyond v0.5.3**;
the full old→NEW tree diff is empty, not just the watch set.

**Decision:** successful same-pin dry run; no distinct commit exists to bump to.
Cargo rev/lock, exporter PIN/test expectations, README provenance, legacy patch
filename and all fixtures deliberately remain at the same immutable pin. No
Pending bump or port tasks are warranted: no watched-file or wire change and
no failing family. This is the first executed procedure instance, not a claim
that a newer upstream release was qualified. No issue commands were run; the
orchestrator owns tracking/status. No source/API/ABI/wire change: **libfips-core
0.1.0 no bump** in VERSION_MANIFEST; fipsd untouched.

Exact watch-script output (exit **0**):

```text
FIPS upstream diff: 6aa80504baa0fa312b392009eea0e3e59fb6fe4c -> 6aa80504baa0fa312b392009eea0e3e59fb6fe4c
Repository: /Users/bizarro/Documents/Projects/nostrc-wt/fips-pin-bump/build-pin-bump/upstream

unchanged CHANGELOG.md
unchanged core/src/noise/cipher.rs
unchanged core/src/noise/mod.rs
unchanged core/src/proto/bloom/tests/wire.rs
unchanged core/src/proto/bloom/wire.rs
unchanged core/src/proto/coord.rs
unchanged core/src/proto/fmp/tests/wire.rs
unchanged core/src/proto/fmp/wire.rs
unchanged core/src/proto/framing.rs
unchanged core/src/proto/fsp/tests/wire.rs
unchanged core/src/proto/fsp/wire.rs
unchanged core/src/proto/link.rs
unchanged core/src/proto/lookup/tests/wire.rs
unchanged core/src/proto/lookup/wire.rs
unchanged core/src/proto/mmp/tests/wire.rs
unchanged core/src/proto/mmp/wire.rs
unchanged core/src/proto/path/tests/wire.rs
unchanged core/src/proto/path/wire.rs
unchanged core/src/proto/routing/tests/wire.rs
unchanged core/src/proto/routing/wire.rs
unchanged core/src/proto/stp/tests/wire.rs
unchanged core/src/proto/stp/wire.rs
unchanged docs/reference/configuration.md
unchanged docs/reference/control-socket.md
unchanged docs/reference/native-api.md
unchanged docs/reference/nostr-events.md
unchanged docs/reference/wire-formats.md

CHANGELOG hunk:
(unchanged)

Differential-vector regeneration checklist:
(none: watch set unchanged)

Summary: 0 changed, 27 unchanged watched files.
```

The new wrapper ran against NEW using only a scratch crate. Both ordinary exports
were byte-identical; the existing exact-pin legacy patch applied without rebasing.
Two fresh legacy test processes each passed the ignored export test (1779 other
upstream tests filtered out), yielding **12 traces / 285 sidecars**, with all
hash/hex/length/pin/version descriptors verified. All seven families, JSON and
binary sidecars including provenance, were **byte-identical to checked-in fixtures**.
The compiled C runner was also invoked directly against this regenerated root:

| Family | Checked | Skipped | Failed |
| --- | ---: | ---: | ---: |
| entropy | 3 | 0 | 0 |
| identity | 3 | 0 | 0 |
| codec | 15 | 0 | 0 |
| noise | 83 (IK 31, XK 36, replay 16) | 0 | 0 |
| proto | 28 | 0 | 0 |
| rekey | 1 | 0 | 0 |
| rekey-legacy | 12 | 0 | 0 |

Local macOS arm64 verification: Debug, clang, warnings-as-errors, ASan+UBSan;
`ctest -R '^FipsDiff|FipsProtoSweep' -V` **10/10 passed**, including both integrity
negative suites and the locked `proto: 28 checked, 0 skipped, 0 failed` gate.
Original exporter `cargo +1.94.1 fmt --check`, clippy `--locked --all-targets --
-D warnings`, and `cargo test --locked` passed (**5 integration tests**, zero
unit tests). Shellcheck on the wrapper and capture script, all three requested
static Python checkers and `git diff --check` passed. These are local results,
not hosted CI, release or two-node C/Rust UDP interop qualification. Host interop
was not run in this test/tooling-only same-pin rehearsal; the existing interop
gate below remains required before advancing a changed baseline.

Procedure corrections: remove the developer-checkout default; allow explicit
candidate/patch capture without editing the baseline; scratch all Cargo sources
and targets; select Rust with `+toolchain` (manifest path does not select it);
resolve changed candidate dependencies in scratch; document prerequisites,
submodule setup, candidate patch rebasing, loader pin constraints and cleanup.
The wrapper stops visibly for missing tools/patches or fault-injection variables,
checks determinism before comparison, and retains evidence only on `--keep`.
A second full run without `--keep` also passed and removed its run directory;
invalid revision, fault switch, missing patch and omitted capture source were
separately confirmed to refuse with exit 2.

## Upstream findings to report

Carried from `docs/reviews/libfips-core-noise-audit-2026-11-15.md` (N-2, N-4,
N-11, N-14), all against **6aa80504baa0fa312b392009eea0e3e59fb6fe4c**.
These are tracking-ready notes, **not** reports already submitted upstream:

- **N-2 — bound explicit-counter decrypt inputs.** Upstream
  `core/src/noise/cipher.rs:297-315,346-365`
  (`decrypt_with_counter[_and_aad]`) checks minimum tag size but not the maximum
  message size. C `src/noise/cipher.c:64-67`, `aead.c:44` refuses >65535 bytes
  (and insufficient output capacity) as MessageTooLarge rather than attempting
  authentication/DecryptionFailed. Accepted stricter divergence; conforming
  u16-framed/UDP peers cannot send it. Report an upstream bound/error-contract
  clarification; do not alter valid-wire bytes.
- **N-4 — harden ReplayWindow::accept against out-of-window counters.**
  Upstream `core/src/noise/replay.rs:66-87` indexes `bitmap[diff / 64]` without
  checking `diff < 8192` on the older-counter branch; misuse through
  `NoiseSession::accept_replay` can panic. C `src/noise/replay.c:16-18` re-checks
  and leaves the window unchanged for old/seen/MAX counters. Report a guarded
  accept/refusal contract and regression for a counter older than the window.
- **N-11 — retain unauthenticated-msg1 DoS mitigation at the host.** Audit
  `src/noise/handshake.c:196-213` / `read_xk_message_1`: valid-point forged IK
  msg1 costs one DH before static authentication fails; XK msg1 costs one DH
  and accepts any valid point, without authentication. Same upstream design;
  `docs/reference/security.md:413-414` identifies handshake msg1 as the
  unauthenticated surface. Track host admission/rate limiting, not a C wire fix.
- **N-14 — empty handshake AAD means no transcript/channel binding.**
  Upstream `core/src/noise/handshake.rs:53-57` and
  `docs/reference/security.md:88` ("Deviation: Empty Associated Data"); audit
  C `src/noise/symmetric.c:100,123`, `include/fips/noise/handshake.h:103-105`.
  Only `h` sees parity/prologue/negotiated metadata; empty AEAD AAD does not
  authenticate it. Accepted 02↔03 parity flips demonstrate malleability.
  Do not build channel binding/exporters on `h`. Restoring Noise transcript
  binding requires a **versioned upstream interoperability change**, never an
  uncoordinated C-only correction.
- **H1 — restart replay evicts a live link before freshness is proved**
  (`docs/reviews/fips-port-security-review-2026-11-15.md`, `nostrc-f66sr.7`).
  Upstream `core/src/proto/fmp/core.rs` (`establish_inbound`) maps any known,
  *different* startup epoch to `RestartThenPromote`, and
  `src/node/handlers/handshake.rs` removes the existing connection before
  answering msg2, gated only by an idle/dampener heuristic. IK msg1 decryption
  authenticates the recorded static identity, not current possession: a captured
  msg1 from an earlier epoch displaces the healthy current link, and recordings
  from two epochs can alternate it. Epochs are opaque random values, so numeric
  ordering is not a fix. The C core decision and wire bytes are deliberately
  **unchanged**; fipsd holds the candidate (own index, msg2 answered, bounded,
  one per peer) and evicts only once a frame authenticates under the fresh
  msg2's keys. Report upstream: defer connection replacement to key
  confirmation/first authenticated frame, keep legitimate restart and
  retransmission semantics, and treat retired-epoch memory as supplementary.
- **I-1 — `show_links.created_at_ms` is always 0.** Found by the C<->Rust UDP
  interoperability gate (`fipsd/tests/udp_interop.py`, `nostrc-f66sr.1`) run
  against the pin on loopback: the Rust daemon's `show_links` reports
  `created_at_ms: 0` for the inbound and for the outbound UDP link while every
  other field is populated. `src/transport/mod.rs:603` (`Link::new`) starts
  `created_at` at 0, `set_created_at` (`:683`) is called only from a unit test
  (`:1997`), and the control snapshot (`src/node/mod.rs:2916`,
  `created_at_ms: link.created_at()`) publishes that 0;
  `docs/reference/control-socket.md:120` lists the field without
  qualification. fipsd reports the link's authenticated-at wall time
  (`fipsd/src/node/handlers/provider.c`, `show_links`) and keeps doing so; the
  gate does not compare the field. Report as a control-output defect (stamp
  `created_at` when the link is promoted); no C change.

- **I-2 — `fipsctl` exits 2 on a usage error where its reference says 1.**
  Found porting the client (`fipsd/src/fipsctl/`, `nostrc-iq1n9.1`).
  `docs/reference/cli-fipsctl.md` ("Exit Codes") documents `1` for an
  argument parse failure, but `src/bin/fipsctl.rs` parses with
  `clap::Parser::parse`, whose usage errors exit with clap's `2`
  (`fipsctl bogus` -> 2, verified on the pinned binary). The C client follows
  the documented contract and exits 1; `fipsd/tests/fipsctl_interop.py`
  prints both codes and does not compare them. Report as a doc/behaviour
  mismatch upstream (either exit code is defensible; the reference should say
  which).
- **I-3 — `show_tree` can publish a `u64::MAX` field while the tree converges.**
  Found by the same gate against the pinned Rust daemon: during the seconds
  between link establishment and convergence its `show_tree` reply carried
  `18446744073709551615` (a `u64::MAX` "no cost yet" sentinel). serde_json
  reads it as a u64, but every JSON reader limited to i64 (jansson, many
  shells' `jq` builds) refuses the whole reply. The C client carries such
  tokens through verbatim (`fipsctl_json_load`, `FIPSCTL_U64_TAG`) rather than
  failing the read; fipsd never emits them. Report as a control-output
  defect: publish `null` (or omit the field) for an unmeasured cost.
- **I-4 — probe/tree `display_name` differs between the two daemons, not the clients.**
  Not an upstream bug, recorded so the gate's output is not misread: upstream
  `Node::peer_display_name` prefers a hosts alias, then a configured peer
  alias, then the peer's short npub (`npub1fu64...4eg9`) and only then the
  short hex, while fipsd's control projections print the short hex
  (`126ef405...`) for every peer. Both clients print what their daemon sends;
  `fipsctl_interop.py` masks no names because each comparison is against one
  daemon. Likewise `path show` names a bare `transports.udp` instance `"udp"`
  in fipsd where upstream reports `transport: null` and resolves a pin only by
  the numeric id (`resolve_transport`, `src/node/handlers/path_control.rs`);
  the gate pins by id on both daemons and by name only where one is reported.
  fipsd follow-ups, outside the client port.
- **I-5 — a sub-millisecond path can report `bad_timestamp_echo`, which the docs call an anomaly.**
  Found by the loopback probe tests (`fipsd/tests/test_node_handlers.c`,
  `nostrc-jchpe`). The wire carries only whole milliseconds: the receiver
  report's `timestamp_echo` (u32) and `dwell_time` (u16)
  (`core/src/proto/mmp/wire.rs`), so no sub-millisecond RTT can be computed
  from it and fipsd cannot do better without a wire change. The sample is
  `our_timestamp_ms - (echo + dwell)` (`core/src/proto/mmp/metrics.rs`,
  `process_receiver_report`), where our time is the session clock truncated at
  receipt, the echo is the same clock truncated at send, and the dwell is the
  peer's own clock truncated at both ends; each truncation errs by under 1 ms,
  so a path whose true RTT is well under 1 ms yields -1, 0, 1 or 2 ms. Exactly
  0 is counted in `rtt_zero` (probe reason `sub_millisecond`); -1 fails the
  `checked_sub` and is counted in `rtt_arith_fail` (reason
  `bad_timestamp_echo`, which `core/src/proto/probe/core.rs`
  `classify_rtt_failure` ranks above `sub_millisecond`, so one -1 among many 0s
  decides the verdict). `docs/how-to/diagnose-reachability.md` calls
  `sub_millisecond` "every sample measured under 1 ms ... expected on
  loopback" and `bad_timestamp_echo` "an anomaly worth investigating", but
  upstream's tests only pin the exact-0 case
  (`test_report_counters_discriminate_the_rtt_outcomes`) and a far-future echo
  (`test_ignores_future_rtt_sample`); none treats -1 as sub-millisecond.
  Reproducer: two same-host nodes, `fipsctl probe <peer>` repeatedly, or one
  report with `echo + dwell == our_timestamp_ms + 1`; the verdict flips
  between `sub_millisecond` and `bad_timestamp_echo` with the clocks' phase.
  fipsd keeps byte and verdict parity (`libfips-core/src/proto/mmp/metrics.c`,
  pinned by `FipsCoreMmpTest`); it does not fold -1 into `sub_millisecond`.
  Report upstream: count an echo that lands within 1 ms ahead of our clock as
  `rtt_zero`, and keep `rtt_arith_fail` for overflow or a larger regression.
  The loopback interop harness (`fipsd/tests/udp_interop.py`
  `quantized_echo`, `nostrc-61t79`) therefore reads both reasons, with reports
  seen and no positive sample, as a quantized echo: the multi-node gate accepts
  it as it accepts `sub_millisecond`, and the two-node probes, which need a
  sample, retry it once as they retry `no_echo`.
- **I-6 — the native API drops datagrams at a slow client's full buffer on macOS and FreeBSD.**
  Found porting the native API (`nostrc-6ljk8`). Flows there are `AF_UNIX
  SOCK_DGRAM` (`src/native/seqpacket.rs` `pair`), and a full receiver refuses
  the daemon's write with `ENOBUFS` and raises no level-triggered writability
  event when it drains, so `feed()` (`src/native/mod.rs`) drops the datagram
  with a debug log even while the per-flow queue has room; on Linux
  (`SOCK_SEQPACKET`) the same client is lossless because the send waits.
  Reproducer: a flow whose client has shrunk its receive buffer to 4 KiB and
  reads nothing until a burst of `pending_per_flow` (16) datagrams has been
  dispatched; on Linux every datagram is read afterwards, on macOS all but the
  few the buffer held are gone (`fipsd/tests/test_native_burst.c`). fipsd counts the drop (`native.drop_client_buffer_full`)
  and, for clients that ask, avoids it: `connect`/`listen` accept an optional
  `"framing":"stream"` (C-only) answered on macOS/FreeBSD with an `AF_UNIX
  SOCK_STREAM` pair carrying a 4-byte big-endian length before each datagram,
  whose writer parks on writability (`fipsd/README.md`, "Lossless delivery to
  a slow client"). Older Rust daemons ignored the field. Since `d8b9d647`
  the Rust daemon rejects unknown parameters; libfipsnative retries once on
  the same setup socket only for the exact pre-dispatch unknown-framing
  rejection (`nostrc-f66sr.13.1`). Rust's client still never sends it.
  Proposal: adopt the same field and framing in the daemon and in
  `fips::native::client` (reading the kind off `SO_TYPE`, as libfipsnative
  does), defaulting to stream on macOS and FreeBSD. Also stale:
  `examples/native-echo.rs` says the client module is built on Linux and
  FreeBSD only and gates `main` accordingly, but `src/native/mod.rs` builds
  `client` on macOS too; an ungated copy runs there against fipsd.
  Since `nostrc-e3ps5` fipsd also serves unframed datagram clients on macOS
  without the drop: on `ENOBUFS` its feeder parks on `EVFILT_WRITE` with
  `NOTE_LOWAT` equal to the datagram's cost in the client's buffer (XNU
  measures a connected `AF_UNIX` writer against its peer's receive space and
  wakes it on every peer read), with a queue-overflow fallback to the counted
  drop (`fipsd/README.md`). The same change would fix upstream's `feed()` on
  macOS without a protocol change; FreeBSD offers no such wake and needs the
  framing.
- **I-7 — the daemon's receive path collapses under unpaced overload.** Found
  in the 0.1.0 optimization pass (`nostrc-u19cz`). On loopback with two
  daemons and a native-API client sending 1200-byte datagrams unpaced (CI
  `perf_loopback.py`), Rust↔Rust delivers only about 55–80 Mbit/s at about 97–98%
  loss on hosted ubuntu-24.04 runners and on an aarch64 VM. The same receiver
  delivers about 420 Mbit/s at 0.6% loss when offered just under that rate: the
  pre-optimization C sender, hosted run 44700102649 reference. Once offered
  more, goodput falls to the collapsed level rather than plateauing, with the
  Rust daemon at about 200–290 µs CPU per delivered datagram.

  This is an overload collapse, not a capacity limit: work is spent on
  datagrams that are later dropped. The C daemon under the same offered load
  plateaus, at 905–935 Mbit/s with 28% loss on the same runner.

  The likely place to look is admission when the decrypt-worker queue
  (32,768 per worker, `src/node/decrypt_worker.rs`) and the native delivery
  path are saturated: shed before decrypting rather than after. Not yet
  reported upstream.

## Node bookkeeping port (nostrc-u50yr.4)

`proto/rate_limit` and `node/{rate_limit,stats_history}` now have C homes in
`include/fips/` and `src/`. Clock-generic operations take `fips_instant now`;
none reads a clock. Protocol millisecond intervals retain their exact integer
parameters, with the construction instant representing millisecond zero;
timestamps are quantized before subtraction, including sub-millisecond inputs.

Mirrored limits: 4096 per-address entries, sweeps at max(1 ms, max_age/8),
fail-open admission for unknown addresses at capacity; 100-token/10-per-second
handshake defaults, independent established bucket with a 1-per-second floor
and shared pending count; 300-second setup/signing idle expiry; signing
defaults 256 burst / 32 per second; 3600 fast and 1440 slow stats samples,
downsample every 60 pushes, peer eviction at 86400 seconds of silence.

Rust's node BTreeMaps have **no fixed numeric entry capacity**: their host
peer table / retention policy bounds the keys. C takes caller-owned sorted
arrays with explicit capacities, never grows them, and reports FIPS_ERR_RANGE
transactionally on a new-key capacity refusal (out/state unchanged). Normal
idle eviction matches Rust's successful-admission / end-of-tick boundaries;
explicit cleanup lets the host reclaim expired keys before a capacity retry.
Sorted-array insertion moves entries but performs no allocation. Pending
handshake guards become noncopyable-by-contract C slots with explicit,
idempotent release on every exit and a borrowed limiter lifetime. Non-finite or
unrepresentable token waits return FIPS_ERR_RANGE rather than Rust's panic
for a non-finite Duration conversion. Finite waits use exact binary64
rounding to nearest nanoseconds, ties to even, like Rust. Rates must be finite and nonnegative;
lookup signing retains the zero/negative-burst unlimited convention.

Stats queries expose the same Series fields and newest-last values through
caller buffers; the walk hook marks NaN and both infinities as JSON null.
Node counter decreases saturate to zero; peer decreases/absences rebaseline
and emit NaN. Duplicate peer snapshots retain upstream slice-order pushes.
The u64 tick counter is rebased at overflow while preserving full backfill
and modulo-60 cadence (rather than wrapping/panicking as Rust would).

All 18 tests in node/tests/rate_limit.rs, 2 in rate_limit_sign.rs, and 22 in
stats_history.rs are ported by name, plus C capacity/eviction/error edges.
The proto primitive has no attached upstream unit-test module at this pin;
C adds interval, capacity, sweep and backoff boundary tests. No `ratelimit`
or stats-history differential-vector family is provided yet: public APIs
are reachable, but a trace schema/exporter/replay is a remaining gap, also
listed in tools/fips-vectors/README.md. Existing diff/cases.c is unchanged.

Version decision: additive APIs and static math linkage fold into initial
libfips-core **0.1.0 Unreleased**; no release/tag change.

## Coordinate cache port (nostrc-u50yr.5)

`core/src/cache/{coord_cache,entry,mod}.rs` now have C homes in
`include/fips/cache/coord_cache.h` and `src/cache/`. Public API takes
`fips_instant now` and converts it once against the init epoch into the
cache-relative millisecond clock the entries record; TTLs stay plain
`uint64_t` milliseconds so a host maps `node.cache.coord_ttl_secs` (or the
`test-overrides` key `node.cache.test_coord_ttl_secs`) by multiplying by 1000.

Mirrored by name: `DEFAULT_COORD_CACHE_SIZE` 50,000, `DEFAULT_COORD_CACHE_TTL_MS`
and `VERIFIED_TTL_MS` 300,000, `ADDRS_PER_ENTRY` 16, `PROBATION_SHARE_DIVISOR`
32 (probation bound `max(1, max_entries / 32)`, address bound
`max_entries * 16`), `Funding`, `Segment`, `HintOutcome`, `Placed`,
`CoordSource`, `CacheStats` and `CacheError`. Eviction order, the parked
live-verified set, lazy restamping of touched keys, the per-cache insertion
sequence as tie-breaker, probation-only eviction for unpaid writes, promotion
charges and the stated-write exceptions follow `coord_cache.rs` line for line.

Structure substitutions: the hashbrown map keyed by `KeyedHasher` becomes an
open-addressing table over caller slots hashed with libsodium SipHash-2-4 under
a 16-byte key drawn from the host `fips_entropy` at init (upstream SipHash-1-3;
the hash is not wire-visible); the three `BTreeMap<(stamp, seq)>` indexes become
binary heaps with per-slot positions. Rust's map grows for verified writes past
`max_entries`; C takes `slot_capacity >= FIPS_COORD_CACHE_SLOTS(max_entries)`
plus any headroom the host grants and returns `FIPS_ERR_RANGE` transactionally
when a verified (or funded probation) write finds no free slot. `TreeCoordinate`
is held inline as `fips_cached_coord` (entries with address, sequence and
timestamp, at most `FIPS_CACHED_COORD_MAX_ENTRIES` = 80; upstream has no depth
constant beyond the u16 wire count and a frame's roughly seventy addresses)
until `nostrc-82g9n.1` lands the proto coord codec. `iter` is a visitor walk in
slot order; upstream order is random per process and nothing may depend on it.
The test-hooks accessors (`eviction_examined`, `segment_of`, `probation_len`,
`stored_addrs`) are always compiled.

All 66 tests in `cache/tests/coord_cache.rs`, 6 in `tests/entry.rs` and 4 in
`tests/mod.rs` are ported by name, plus C storage/geometry, TTL-boundary,
epoch and deletion-chain edges. No cache differential-vector family exists;
`tests/diff/cases.c` is unchanged. `bench/coord_cache.c` ports
`benches/coord_cache.rs` behind `FIPS_ENABLE_BENCH` (not a ctest).

Version decision: additive APIs fold into initial libfips-core
**0.1.0 Unreleased**; no release/tag change.

## Coordinate primitive (nostrc-82g9n.1)

`proto/coord.{h,c}` mirrors `core/src/proto/coord.rs`: metadata entries,
self-to-root paths, equality (including metadata), address-only suffix/LCA and
ancestor routing, exact UTF-8 Debug, required/optional address-only wire fields.
Entry wire encoding is addr(16) + sequence(u64 LE) + timestamp(u64 LE), as
consumed by `proto/stp/wire.rs`; address-only fields omit both metadata words.

There is **no upstream maximum-depth constant** and Rust constructors take an
unbounded Vec. `decode_coords`/`decode_optional_coords` read a **u16 entry
count**, so the complete wire-representable range is 1..65535 entries, depths
0..65534. C's inline capacity is 65535, not the cache's guessed 80. Constructors
reject larger paths with MessageTooLong instead of Rust encode's lossy u16
cast; empty constructors report BadCoord(EmptyCoordinate). Required zero-count
wire input reports Malformed("coordinate with zero entries"), optional reports
absence; truncated fields report MessageTooShort. C preflights whole fields to
preserve outputs and Reader/Writer cursors, with cumulative codec offsets.
Objects are about 2 MiB; hosts must use heap/static storage, not small stacks.

**Cache follow-up:** `fips_cached_coord` deliberately remains the existing
80-entry compact placeholder. Blindly substituting the full inline type in
`fips_cache_entry`/`fips_coord_slot` would inflate the 50,000-entry cache from
about 140 MB to over 100 GB. Replace the placeholder in a separate storage
change: introduce caller-owned bounded coordinate-entry arena/slices, adapt
`src/cache/entry.c` copy/equality/access helpers and `src/cache/coord_cache.c`
insert/update/get/visitor ownership, and port cache tests/bench to the arena.
Define explicit capacity refusal for paths larger than host storage, rather
than truncation or treating 80 as a protocol maximum. The placeholder entry
is now named `fips_cached_coord_entry` solely to avoid collision with the real
NodeAddr-typed `fips_coord_entry`; its layout and cache behavior are unchanged.

All 13 behaviors in `core/src/proto/stp/tests/coordinate.rs` are ported;
`coord.rs` has no inline unit tests at this pin. Additional C tests cover the
u16 maximum and excess constructor lengths, every truncated byte offset,
transactional errors, metadata entry LE encoding, suffix-vs-prefix semantics,
and exact Debug formatting/capacity. Proto diff checks coords and coords-empty,
plus both common Debug strings derived from common identity seeds. Other wire
cases/catalogs remain per-owner SKIPs, not parity. Fuzz seeds are the two
unmodified coordinate vector byte strings.

Version decision: additive APIs fold into initial libfips-core **0.1.0
Unreleased**; no published version/tag change.


### Bloom port boundary (nostrc-82g9n.3)

`core/src/proto/bloom/{core,wire,state,limits}.rs` maps to
`src/proto/bloom/{core,wire,state}.c` and `include/fips/proto/bloom/`.
The bounded bloom delivery instance in `src/proto/bloom/delivery.c` follows
the `proto::mmp::delivery::Acks` dependency of upstream `state.rs`; it is not
an MMP codec or runtime. C coalesces pending retries before spending another
credit, and returns caller-buffer actions/refusal evidence instead of IO.
The estimate's private C fdlibm logarithm is translated from Rust libm
0.2.16 `src/math/log.rs` (FreeBSD/Sun e_log.c, notice retained), the version
in upstream Cargo.lock; crate checksum
`b6d2cec3eae94f9f509c767b45932f1ada8350c4bdb85af2fcab4a3c14807981`.
The IEEE evaluation order and pinned reference bits are described in README.

### Routing port boundary (nostrc-82g9n.4)

`core/src/proto/routing/{core,wire,state,limits}.rs` maps 1:1 to
`src/proto/routing/{core,wire,state,limits}.c` and public headers.
RoutingView is a borrowed active-peer snapshot plus read-only cache/congestion
callbacks; the host retains direct/greedy-tree next-hop resolution. Coordinate
and bloom types/codecs are shared with STP/bloom, not duplicated. Outputs use
caller writers instead of Vec; optional decoded PathBroken coordinates borrow
caller storage. All 49 named upstream routing tests are ported. The exporter
has no routing error wire cases; this is unit-test parity, not differential
routing evidence. Version remains **0.1.0 Unreleased**.

## MMP port (nostrc-f12v2.4)

`core/src/proto/mmp/*` maps to `src/proto/mmp/` and matching public headers,
including the pin's path-MTU notification directionality, spin restart,
reference-relative OWD trend, saturating reorder count and once-per-report
ETX smoothing fixes. No host handler/serde config is ported. Caller-owned
OWD and peer storage replaces alloc collections. Tests group the 152 upstream
MMP test cases; Rust-only introspection/serde checks are adapted as documented
in README. Python binary64 pins are independently checked against the actual
read-only Rust algorithms at the existing pin. No pin change.

Version decision: additive APIs remain **libfips-core 0.1.0 Unreleased**;
no published version/tag change. `cases.c` dispatch remains coordinator-owned.

## Rekey profiles and session binding (nostrc-f12v2.2)

| Rust source at the pin | C home / contract |
| --- | --- |
| `core/src/proto/fmp/rekey/{mod,ik}.rs` | `include/fips/proto/fmp/rekey.h`, `src/proto/fmp/rekey.c`: real IK callbacks, authenticated node-level msg1 token and setup replay record, checked IN_Rekey attachment |
| `core/src/proto/fsp/rekey/{mod,xk}.rs` | `include/fips/proto/fsp/rekey.h`, `src/proto/fsp/rekey.c`: real XK callbacks, strict envelope ingress, 12-byte AAD and CoordsWarmup prompt |
| `src/node/session/{mod.rs,README.md}` | `include/fips/node/session.h`, `src/node/session.c`: caller-owned stable slots from opening through close, peer and transport/index lookups, explicit bounds/idle eviction, ordered output executor |
| `src/peer/active.rs` link binding | Completed IK sessions may be imported/bound; no automatic FMP rotation/polling or legacy link-host replacement is enabled |
| `tools/fips-vectors/src/rekey.rs` | `tests/diff/cases.c`: one checked trace, all 16 events, before/after/initial/final views, ordered outputs and authenticated deliveries; no SKIP |

Profiles fork retained Noise state on reads and erase every temporary. The
executor wraps XK sends with current coordinates on each send/resend, seals
prompts immediately with their reserved bare key/counter, preserves output order,
returns all Release leases even on send failure, and gates plaintext delivery
for all epoch paths. No timer thread, I/O, allocation or host clock is added.
The caller polls a due existing session before admitting a Setup, executes that
batch (including teardown), then looks up/admit again. The table does not hide
that ordering behind an internal side effect. Half-open accounting counts
unproved candidates, not this node's own attempts, as upstream does.

`FipsCoreRekeyProfilesTest` covers real IK/XK cycles in both roles, crossing,
byte-identical resend ladders with loss, changing coordinates around identical
XK bytes, cutover/drain/restart erasure and ordering, failed-send cleanup,
immutable failed-read forks, msg1 replay proofs and bounded table/lookup/eviction.
`fips_fuzz_rekey_profile` drives production profiles and envelopes with real
Noise, no test hooks or stub profile. Legacy compatibility and FMP/fault/restart
differential traces remain outside this one successful XK vector.

Version decision: additive APIs fold into **libfips-core 0.1.0 Unreleased**;
no published release or tag change. No fipsd/runtime wiring is claimed.

## Coordinate-cache scan (nostrc-oetfk)

`fips_coord_cache_scan` is C-only and has no upstream counterpart. It visits
exactly what `fips_coord_cache_iter` visits, in the same storage order, and
returns `fips_coord_cache_stats`, in one pass that finds resident slots
through the three eviction heaps rather than every slot. With too little
scratch, or heaps that do not account for `len`, it falls back to the sweeps.
`FipsCoreCoordCacheTest` cross-checks it against iter and stats under random
churn. No pin change. Version decision: additive API, **libfips-core 0.1.0
Unreleased**. Superseded in nostrc-gfvud: the scan takes no scratch and walks
a residency bitmap; see below.

## Cache generation and stats-history sync (nostrc-igg4w)

All three additions are C-only host diagnostics with no upstream counterpart,
and change no upstream behaviour.

- `fips_coord_cache_generation` advances on every call that can change what
  iter, stats or scan report apart from time (inserts, a refreshing or removing
  `get_and_touch`, `remove`, `demote`, `clear_path_mtu`, the purge/invalidate
  calls, `clear`). `fips_cache_stats` gains `next_expiry_ms`, the earliest
  `expires_at` among entries live at the stats' instant. While the generation
  is unchanged and `now` has not passed it, a scan's rows and counts stand and
  every age advances by the time elapsed. `FipsCoreCoordCacheTest` checks that
  every change to resident contents moves the generation and that a reused scan
  equals a fresh one under random churn.
- `fips_peer_stats.born` records `fast_pushes` at creation, so a peer evicted
  and re-created under the same address is distinguishable.
- `fips_stats_history_sync(dst, src)` brings an earlier state of `src` current
  by copying the samples pushed since, per ring, and the peers that arrived or
  left (a dst ahead of src is copied whole). It relies on every ring advancing
  once per tick and on slow samples being pushed every 60th; `FipsCoreStatsHistoryTest`
  syncs stale copies of all ages against a live history under churn, 24-hour
  eviction and re-creation, and checks that unchanged samples are not rewritten.

No pin change. Version decision: additive API (and two additive struct fields),
**libfips-core 0.1.0 Unreleased**.
## Coordinate-cache change feed (nostrc-x345n)

This is a C-only host diagnostic with no upstream counterpart, and it changes
no existing call's results. Every call that advances `fips_coord_cache_generation` now
stamps each slot it changed (`fips_coord_slot.changed`) and that slot's
32-slot block (a 64-bit stamp per block kept in the index words:
`FIPS_COORD_CACHE_INDEX_WORDS` grows by two words per 32 slots).
`fips_coord_cache_changes(c, since, visit, ctx)` visits, in storage order,
every slot changed after generation `since`: a resident slot (expired or not)
with its key and entry, or a vacant one. It reads one stamp for each
unchanged block, O(slot_capacity / 32 + 32 per changed block), so a host view
kept per slot (the fipsd dataplane's published cache) updates without
rereading the cache. It may report a slot whose state came out the same (a
demote), and never misses one. `FipsCoreCoordCacheTest` keeps a per-slot
mirror from the feed alone through random churn (every insert flavour,
touches, removes, demotes, purges, invalidations, clears), feeding after one
or several steps. It requires the mirror to equal every slot after each feed,
a feed from the current generation to visit nothing, and the slots visited to
stay far below a sweep per feed. A touch that does not stamp its slot fails it.
No pin change. Version decision: additive API and an additive slot field,
**libfips-core 0.1.0 Unreleased**.

## Coordinate-cache expiry index and running stats (nostrc-gfvud)

Internal storage only; every call keeps upstream's results. Upstream's
`purge_expired` is a `retain` over the whole map, once per tick. The C cache
keeps a fourth binary heap (C only) holding every resident slot by
`expires_at`, so `fips_coord_cache_purge_expired` pops what has expired and
costs O(k log len) for k removed, O(1) when nothing is due, whatever the
capacity. It removes the popped slots in ascending slot order, which is what
the previous storage-order sweep removed, in its order, so the free list and
with it where later inserts land (and the storage order iteration reports) are
unchanged. `FIPS_COORD_CACHE_INDEX_WORDS` grows by one word per slot and
`fips_coord_slot` gains `expiry_pos`. `FipsCoreCoordCacheTest` runs twin caches
through a random workload, one purging through the index and one removing what
a storage-order sweep finds expired, and requires identical counts and state
(every slot, the heaps, the map and the free list) after every step; the index
invariant is checked after every mutation in the existing map/index test.
`fips_bench_coord_cache --purge` times the purge at 1,000 and 50,000 entries.

Stats without a sweep: upstream's `stats` walks the map. The C cache keeps
the residents' `created_at` sum (mod 2^64) and an upper bound on it, so for any
`now` at or after the latest creation the summed ages are `len * now - sum`
(exact whenever `len * now` fits; otherwise, or for an earlier `now`, the
upstream per-entry saturating sum is computed by walking the residents). The
expired count and the earliest live expiry come from the expiry heap's top: a
node not yet expired has no expired descendant, so the walk is O(1 + expired).
A residency bitmap (`FIPS_COORD_CACHE_INDEX_WORDS` adds one bit per slot) gives
`iter`, the invalidations, `stored_addrs` and `fips_coord_cache_scan` the
resident slots in storage order without touching free slots; the scan no
longer takes caller mark scratch (`FIPS_COORD_CACHE_MARK_WORDS` is gone) and
stops when its visitor does, its stats coming from the totals. A host that
reads the first rows of a 50k-entry cache pays for the rows.
`FipsCoreCoordCacheTest` compares stats, iter and scan with a transcription of
the slot sweep at random instants after and before the latest write under
churn, pins the saturating fallback, checks the bitmap and totals after every
mutation, and the twin purge test compares stats with the sweep at every step.

No pin change. Version decision: **libfips-core 0.1.0 Unreleased** (storage
geometry, struct layout and the scan signature of an unreleased component;
no released consumer).
## Stats-history peer storage (nostrc-gfvud)

Upstream keeps peers in a `BTreeMap<NodeAddr, PeerStats>`. The C port kept a
caller-owned array sorted by address and inserted by `memmove`, so a peer
arriving at a low address shifted every later peer (~283 KB each; up to
~72 MB at 256 retained peers), on the live history every tick and on every
view replay. Peers now sit in stable slots `peers[0, peer_count)` in no
particular order: an arrival takes the next slot, an eviction's hole is refilled
by moving one peer from above the new count. The address order is an index
spread over the slots (`fips_peer_stats.by_addr`, a `fips_peer_rank` of slot
and address copy: `peers[r].by_addr` names the r-th peer), so a dense host
copy (`memcpy`, `realloc`) keeps both valid and `fips_stats_history_init` is
unchanged. Readers that need upstream's iteration order use
`fips_stats_history_peer_at(h, rank)`; lookups binary-search the index.
`fips_stats_history_sync` updates each peer dst already holds in its own slot
and rebuilds dst's index to src's order; `FipsCoreStatsHistoryTest` adds a
property test (slots dense, index a permutation in strictly ascending address
order, lookups agree, retention and `born` follow a model of upstream's map
under arrivals, 24-hour evictions and re-creation) and compares synced copies
by rank. Sample values, queries and every Series are unchanged.
`fips_bench_stats_history` times ticks with and without an arrival.

No pin change. Version decision: **libfips-core 0.1.0 Unreleased** (struct
layout and an additive accessor of an unreleased component).
## Transport send lanes (nostrc-085xw)

Host-only; no libfips-core or wire change. Upstream `transport::Lane`
(`Data`/`Path`) becomes `fipsd_transport_lane` (`DATA`/`CONTROL`) and the
optional `send_lane` vtable entry. TCP mirrors `tcp/pool.rs` and
`tcp_send_loop`: data queue 64, control queue 8 (`PATH_QUEUE_DEPTH`),
`try_send` refusal on both, control drained first with no starvation bound.
Tor and Nym implement `send_lane` too (`nostrc-3vl7v`, upstream
`socks5/pool.rs` `ProxiedConnection::queue`): each forwards to its inner TCP
owner's lanes. BLE does not yet (upstream does, `ble/mod.rs`); it keeps one
queue (fipsd README, BLE differences, for what it would take).

Classification, narrowed by `nostrc-3vl7v`: sealed link messages take the
control lane exactly as upstream, path messages (0x52/0x53/0x54, `node/mod.rs`
`send_path`) only. The one deliberate divergence is that fipsd also sends the
link handshakes there, IK/restart msg1/msg2 and link rekey msg1/msg2, which
upstream sends on its data lane. MMP sender/receiver reports, tree
announcements and heartbeats went back to the data lane. Rekey prompts,
session datagrams, bloom filters, lookups and Disconnect were always data.

Why, from upstream's key cutover rules (`core/src/proto/rekey`, README "Frame"
and "Poll" rows, `Config::fmp`; C `machine.c` cutover and current-epoch frame
handling): epochs are told apart by receiver index; the replay window is 8192
(`noise/cipher.rs`). An initiator cuts over when msg2 arrives and keeps the
previous epoch for the retention ceiling (120 s) until a frame under the new
epoch shows that the peer moved, then 10 s more (`drain`). A responder holds
its pending epoch (hold, 120 s at defaults) and cuts over on the first frame
under it, keeping the previous epoch 10 s from that evidence. A frame that
arrives after its epoch is retired is dropped (unknown index). So:

- A handshake message is not sealed under an epoch. Overtaking up to 64 queued
  frames, it moves no replay window and is no evidence; the frames it passes
  are opened by the epoch the peer still holds (its current one until it
  adopts, its previous one during the unevidenced drain after it cuts over).
  The first frame under the new epoch from the side that overtook is a data
  frame or prompt in FIFO order behind them. Safe.
- A heartbeat, MMP report or tree announcement sealed under the new epoch and
  sent past queued old-epoch data is that evidence: it starts the peer's 10 s
  drain while up to 64 old-epoch frames still wait. Safe only while a full data
  lane drains within 10 s (64 frames of 1400 bytes: above about 9 KB/s), so not
  provably safe; they now keep FIFO order. Path messages carry the same exposure
  upstream accepts for them.

Evidence against the pinned daemon (`FipsdTcpInteropRekeySaturatedTest`,
`...RustSmallerTest`, `fipsd/tests/tcp_interop.py --scenario rekey-saturated`):
both data lanes full through a 256 KiB/s relay (C offering twice the rate, Rust
1.1 times, both refusing throughout), the link rekeyed at the 31 s link floor:
with C as the tie-break winner C initiated (msg1 on its control lane past its
full data lane; K flip 33.8-34.5 s C, 35.9-37.0 s Rust), and with Rust winning
Rust initiated and C answered (msg2 on its control lane; K flip 37.2-37.6 s C,
36.8-37.1 s Rust); 10 of 10 each under ASan, 3 of 3 each under TSan. With Rust
offering 1.3 times, upstream's own full FIFO lane refused its handshakes (its
msg1 up to 15 times, once its msg2), which delayed the rekey to 70-160 s and
once past a 90 s deadline. On both daemons, before and after narrowing: one link id, one
session, one relay connection, `packets_recv` still rising after the flip, and
through a drain window after it zero `replay_suppressed_total`,
`consecutive_decrypt_failures`, handshake `bad_state`/`unknown_connection`,
dataplane `unknown_index`/`orphaned_index` and session
`unknown_session`/`rekey_key_mismatch`, except Rust handshake increments its
own log explains: a msg2 its full data lane refused (`bad_state`) or a
duplicate/late msg2 copy (`unknown_connection`, `LateReply`/`UnknownAttempt`).
C counts the same late/duplicate link msg2 as `unknown_connection` and logs it
under the same debug text, so the harness holds both daemons to that one
explained-increment rule (nostrc-tyukg, "Handshake msg2 classification"
below). Rust's session `bad_state` (FSP rekey
`LateReply`, a second ack for a resent setup on the data lane both daemons
use) is reported, not asserted. The loopback relay cannot stage the
slow-path case: macOS keeps about 175 KiB per loopback hop whatever the socket
buffer settings, so at any rate where 64 frames outlast the drain that FIFO
already outlasts the 30 s rekey handshake and no rekey completes; it follows
from the rules above. `FipsdTcpRekeySaturatedTest` still rekeys within
`after` + jitter + `handshake` with the narrowed classification; its pumps of
never-authenticating frames now back off 1 ms per refusal, because with
heartbeats and the rekey prompt on the data lane a pump that refilled every
freed slot at once left the responder no frame to adopt or count as liveness
(link-dead at 30 s under parallel load), which real, authenticating traffic
never does; for the same reason its link-dead timeout is now 60 s, beyond the
37 s rekey deadline.
Version decision: **fipsd 0.1.0 Unreleased**; libfips-core unchanged.

### Handshake msg2 classification (nostrc-tyukg)

Upstream (`src/node/handlers/handshake.rs` at the pin) classifies an inbound msg2
that completes nothing in two places. `msg2_body` (1951-2010): no `pending_outbound`
entry and no `peers_by_index` entry for the index is handshake `unknown_connection`
(debug "No pending outbound handshake for index"; a `pending_outbound` entry whose
connection carries no handshake is `bad_state`, and the entry is forgotten); a read
that fails while the attempt's handle is back in the leg is `bad_state` and keeps
the attempt (debug), a lost handle is `bad_state` (warn); an ACL refusal and a failed
promotion are `bad_state`. An index that is a link's (a link rekey's attempt, or a
completed dial's) goes to `msg2_to_link` (1854-1905), which maps the rekey
machine's reason (`core/src/proto/rekey/machine.rs` `judge_reply`): `LateReply`
(the index is held by the pending or a current/previous epoch, or the cycle is
`PendI`), `UnknownAttempt` and `UnknownIndex` are `unknown_connection`
(debug "Rekey msg2 for no attempt in flight, dropping", with the reason), and
`ReplyUnauthenticated` is `bad_state` (debug, "keeping the rekey cycle"; the attempt
stays); anything else is `bad_state` (warn). Nothing is sent, no session, link or
index changes. C now does the same: `hs_metrics_rekey` (`node/metrics.c`) counts those
four reasons for link machines, `rekey.c` logs them at debug under upstream's
text, and `handlers/handshake.c` `msg2` also counts an unauthenticated first-dial
read, an identity mismatch and a failed promotion as `bad_state` (the dial stays
after an unauthenticated read, as before). The control field names are upstream's
(`handshake.bad_state`, `handshake.unknown_connection`), so `show_metrics` and
`fipsctl` render them unchanged. `FipsdNodeRekeyMsg2Test` covers the first dial and a
link rekey (unauthenticated, stray, duplicate before and after the cutover), and the
rekey-saturated harness applies one explained-increment rule to both daemons.

Divergences that remain on this path, none a counter C gets wrong where it
counts: (1) upstream's catch-all `bad_state` for any other reason in a msg2 step
has no C branch; no other reason is reachable from a reply (`IndexExhausted` and
`HandshakeWrite` come from the msg1 and start paths). (2) A msg2 whose frame is
malformed is `bad_state` upstream (`Msg2Header::parse`, reached after only a
payload-length check); C's `fips_fmp_receive` frame validation drops it before
`msg2` as a dispatcher decode reject, so no handshake counter moves. (3) A C leg
whose machine is not `HANDSHAKING` (still connecting, no msg1 sent) returns
without a count, where upstream's stale-entry case is `bad_state`. (4) C
resolves a rekey msg2's index per transport (`hs_index_lookup`, any transport
only for a multipath peer) where upstream's `peers_by_index` is keyed by the index
alone, so a rekey msg2 arriving on another transport is `unknown_connection` in C
and is read upstream. (5) C refuses an ACL-revoked peer's rekey msg2 before the
machine (`outbound_rekey`, `bad_state`); upstream's `msg2_to_link` has no ACL gate.
(6) Upstream counts a msg2 it failed to send (its full FIFO data lane) as
`bad_state`; C's control lane is never refused and counts a failed send only in
`send_failed`.

Version decision: **fipsd 0.1.0 Unreleased**; libfips-core unchanged.
## BLE verified-link challenge (nostrc-o14sw)

Deliberate hardening, **not** upstream behaviour; no pin change. Upstream
(`src/transport/ble/mod.rs` `arbitrate`, at the pinned commit
**6aa80504baa0fa312b392009eea0e3e59fb6fe4c**) declines every newcomer beside a
verified link, whatever its age or direction. fipsd already relaxes that for one
case (`fipsd/README.md`, BLE "Differences from upstream" 1): inside the tie
window a verified link racing a newcomer at its own device address in the
opposite direction (the two ends' crossing dials) is settled by the node-address
tie-break, because fipsd pushes discovery to the node at once and one end can
verify the race's loser before the winner arrives. That relaxation let an
unauthenticated key claim from the connected device's own address displace a
verified link before authenticating.

The divergence now adds a state upstream does not have. A newcomer that wins the
tie-break against a **verified** link does not replace it
(`fipsd/src/transport/ble/pool.c`, `BLE_CHALLENGE`). It is pooled as a
*challenger* under an address of its own (`<device address>#<link id>`, not
parseable as a peer, never announced), so the node's per-address Noise (msg1/msg2
and `peer_link`) is attributable to it and not to the verified link. The
verified link stays authoritative until the node authenticates the challenger as
the same node, which replaces every link at that device address. A different
identity, a failed channel, the node's `close_unproven` deadline
(`handshake_timeout_secs`), or the verified link ending on its own drops the
challenger. Challengers are bounded to 2 per device address and count against
`max_connections`. Behaviour against unverified incumbents, other addresses and
settled verified links is unchanged (upstream's). Re-check this divergence at
every pin bump that touches `arbitrate`, `mark_verified` or the pool.

Version decision: **fipsd stays 0.1.0 Unreleased**; libfips-core is unchanged.

### Overlay advert list capacities (nostrc-o8s2v)

At pin `6e44e88b`, both implementations reject overlay advert content larger
than 8 KiB and cap endpoint lists at 32. fipsd intentionally retains 16 relay
hints and 8 STUN hints per advert, rather than Rust's 32 each, to bound its
fixed per-peer storage without raising the separate relay or STUN runtime
capacities. Ingest rejects a list over the local cap; publication clips lists
to local capacity and suppresses an over-8-KiB body rather than cutting JSON.
Traversal messages and kind 10050 keep their independent limits.
