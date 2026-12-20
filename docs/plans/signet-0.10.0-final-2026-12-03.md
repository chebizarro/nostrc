# Signet 0.10.0 final: remaining work (2026-12-03)

Base: master `a6d4bd7b6`. Latest published candidate: `signet-v0.10.0-rc.5` (`8fb9a5fcb`).
Final `signet-v0.10.0` requires the items below plus the owner's Droplet drill (nostrc-yen1w, owner-only, not delegated).

Rules for every item: one `task/<name>` branch per item from current `origin/master`. Claim the bead. Add a regression test
that fails before the fix, registered in both CMake and Meson where code changes. Push and open a PR to `master` with
`Closes <bead>`. Do not merge; the coordinator lands it. Record version decisions in the bead and commit: libnostr 2.5.x
and signet 0.10.0 are unreleased, so PATCH-class changes fold in. Run the `nostr-protocol-smells` checklist
(`~/.claude/skills/nostr-protocol-smells/SKILL.md`) for relay or protocol changes. A docs-only or `VERSION_MANIFEST.md`
change triggers broad CI selection; known unrelated failures there are nostrc-24ol0, nostrc-lnb6z, nostrc-d5348 and
nostrc-ah6d0.

## Items

- [ ] **1. nostrc-8zllr: CVE exceptions (deadline 2026-12-08).** `signet/deploy/vulnerability-exceptions.json` holds 17
  HIGH exceptions expiring 2026-12-08. After that date `check-release.py` and the Trivy gate in `signet-release.yml` refuse
  every publish. Rescan both amd64 variants (Trivy pinned as in the workflow), rebuild on the newest digest-pinned
  `debian:trixie-slim` (`signet/deploy/versions.env`). The runtime stage already runs `apt-get upgrade`. Drop fixed
  findings; re-date only those still unfixed, with specific reasons. Priority review: CVE-2026-8458 (curl connection
  reuse; GetSession uses curl), CVE-2026-95114 (libwebsockets LEJP), CVE-2026-12064 (curl SSH). Prove the gate via a
  non-publishing `signet-release.yml` dispatch (`publish_candidate=false`) on the branch.
- [ ] **2. nostrc-17ggo: durable replay marker.** Replay caches are RAM-only (`signet/src/replay_cache.c`, management
  caches in `mgmt_protocol.c`, NIP-46 in `nip46_server.c`). Today the only protection is the 270 s stop rule
  (`deploy/ops.py` quarantine, systemd `RestartSec`), which a manual `docker compose up` bypasses. Make replay protection
  survive restarts in the SQLCipher store, bounded and pruned by TTL, so a restarted daemon refuses replays without
  relying on the quarantine. A design decision the code can't settle goes back to the coordinator.
- [ ] **3. nostrc-wrssm: no silent live-event loss in libnostr.** Live EVENTs are dropped silently when a subscription or
  receive queue is full (`libnostr/src/subscription.c` ~:521, `connection.c` ~:339). Make overflow visible and
  recoverable: a counter or callback at minimum, and ideally a recovery path such as forced resubscribe with a `since`
  overlap. Signet must surface it in metrics or readiness.
- [ ] **4. nostrc-e1ipc + nostrc-4mcbw: publish acks and readiness freshness (after item 2).** Management replies, audit
  events and bootstrap delivery treat a queued send as published (`mgmt_protocol.c` ~:988,1077,1678, `nip46_server.c`
  ~:459, `bootstrap_delivery.c` ~:79,184). Use the relay `OK` (the ACK publish API exists in `relay_pool`). `/ready` and
  `/health` serve a snapshot with no freshness bound (`health_server.c` ~:111,410); bound it.
- [ ] **5. nostrc-lnb6z: sanitizer-gate inputs.** `scripts/sanitizer-gate-ci.py check-inputs` reports 69 inputs
  (libhanami, libvault-marmot, tools) outside `SANITIZER_BUILD_PATHS`, failing groundhog-selected-sanitizers on broad
  runs. Fix the path set correctly; don't weaken the check. Run `python3 scripts/test-selection-operational.py`.

## Progress log
- 2026-12-03: dispatched 1 (658D7638, task/signet-cve-exceptions-dec; first start refused at workspace save, retried once), 2 (47A0C4CE, task/signet-durable-replay), 3 (FA7BB080, task/libnostr-queue-overflow), 5 (78DF9CF0, task/sanitizer-gate-inputs). Item 4 waits for item 2.
- [x] 5 → PR #67 (ffe3f9aca): sanitizer path set widened (libhanami/, libvault-marmot/, Testing/, examples, tools); operational 496/496.
- [x] 2 → PR #68 (960acdc52): durable replay_markers in SQLCipher, committed before execution; SIGKILL+restart replay refused; explicit skew_seconds=0 now rejected at startup on persistent stores (coordinator decision: fail closed, no remap).
- 4 dispatched, stacked on #68 (task/signet-publish-acks-readiness).
- 3 → PR #69 (defc42a5a): overflow counted + readiness + resubscribe recovery. Steered: 24133 is ephemeral (not replayable), so add receive backpressure (lws rx flow control) instead of drop.
- [x] 3 → PR #69 (5983c4220): lws rx flow-control backpressure on full receive/subscription queue (per-socket pause, resume at half), 1 s pause bound falls back to counted overflow + resubscribe; capacity-1 burst of 12 kind-24133 delivered in order with zero overflow. CTest 12/12, Meson 3/3.
- 4 steered to move ACK helpers away from #69's insertion point in relay_pool.c (textual conflict only).
- [x] 4 → PR #70 (9d42a58da), stacked on #68: success requires relay OK true (one AUTH-then-retry), unconfirmed bootstrap delivery/NIP-46 failures recorded; stale /ready and /health → 503. CMake 62 pass, Meson 61 pass; pre-fix failures reproduced on both.
- [x] 1 → PR #66 (7d4434021): rescan found the same 17 HIGH (0 CRITICAL), no new findings; re-dated to 2026-12-15 with per-CVE reasons; non-publishing release dispatch 47043084037 passed (build, tests, smoke, Trivy, both variants).
- CI round 1: #66 green (8 pass). #67 static-checks + signet meson http_listen failing → steered 78DF9CF0. #68 fails only nostrc-lnb6z sanitizer gate (fixed by #67; rebase after #67). #69 test_list_parity (meson-only registration) → steered FA7BB080. #70 pending.
- CI round 2: #66 green. #67 own failures fixed (85e1012c1; stale shell fixture; signet http_listen flake filed nostrc-cao6h); remaining red = FipsSettleFaults macOS TSan timeout (unrelated, filed). #68/#70 red only on nostrc-lnb6z (fixed by #67). #69 regression: test_relay_teardown_leaks.c:844 leases/write queue left after teardown + 6 other jobs → agent FA7BB080 steered to fix (its prior run was cancelled externally after pushing ed0858cc6).
- #69 agent cancelled externally a second time after pushing b0228dc4d (cancel rx backpressure on relay close) + a3dfeb141; not restarted. Hosted CI on a3dfeb141 pending at time of report.
- Landing (user-approved order 66 → 67 → 68 → 70 → 69):
  - [x] #66 merged 98b48eb00 (nostrc-8zllr closed).
  - [x] #67 merged 4c78d4aaf after green rerun (nostrc-lnb6z closed).
  - #68 rebased to 7c93c7efd, CI running. #70 to be rebased --onto master from 960acdc52 after #68.
  - #69: fresh agent 1EB81438 on FipsdTcpTest macOS ASan regression.
  - #69 agent idled out during CI wait (runtime idle, not external cancel). Rebased to bcdeb2833 on 98b48eb00; FipsdTcpTest passed both macOS ASan jobs on rebased head. Core macOS ASan red on pre-existing nostr-gobject eose_order/pagination closed-WebSocket flake (master 1/20, branch 20/20). Coordinator monitoring CI.
  - [x] #68 merged 2a729d8d7 after green CI (nostrc-17ggo closed).
  - #70 rebased --onto master as 6ba84aef2 (local signet 64/65; deployment_contract = missing jsonschema locally); CI running.
  - [x] #70 merged 1263de3ce after green CI (nostrc-e1ipc, nostrc-4mcbw closed).
  - #69 CI on bcdeb2833: FipsdTcpTest now passes. Red: grotto asan LSan leak in test_nip46_signed_response_admission (lws client wsi from connection.c:1092 never freed; regression) → fresh agent; Windows ARM64 MSYS2 key unknown-trust (infra, filed); macOS gobject paginate-burst flake (pre-existing, filed).
  - #69: Claude Code agent (user-approved provider switch after Codex safety flag) fixed the LSan wsi leak: shutdown now closes socketless (EAI_AGAIN-retrying) client wsis that lws_context_destroy never frees. Pre-existing on master (16/24 slow-DNS runs), not a #69 regression. New Linux test libnostr_connection_shutdown_close (5/5 leak pre-fix, 20/20 pass). Rebased on 1263de3ce → ed6d356a3; Linux CI image LSan 112/112, macOS 111/111. Hosted CI pending.
  - [x] #69 merged 5485180e0 (owner-approved over 5 cancelled macOS jobs, no runner; all executed jobs green on attempt 2). nostrc-wrssm closed. All five items landed.
- [x] rc.6 published from 5485180e0 (release run 47417687691); verified digests/attestations/bundle; record PR opened; drill bead updated.
- [x] #72 (rc.6 record) merged 5f73bf399 with owner approval over known signer/desktop-contract (nostrc-24ol0).
